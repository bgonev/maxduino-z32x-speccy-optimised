#include "audio_i2s.h"

#if defined(USE_PCM5120_I2S) && defined(ESP32)

#include <Arduino.h>
#include <cstring>
#include <cmath>
#include <driver/i2s.h>
#include <esp_idf_version.h>
#include <soc/soc_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include "buffer.h"
#include "current_settings.h"
#include "MaxDuino.h"
#include "MaxProcessing.h"
#include "processing_state.h"

#ifndef PCM5120_I2S_SAMPLE_RATE
#define PCM5120_I2S_SAMPLE_RATE 96000
#endif

#ifndef PCM5120_I2S_BCLK_PIN
#define PCM5120_I2S_BCLK_PIN 26
#endif

#ifndef PCM5120_I2S_LRCLK_PIN
#define PCM5120_I2S_LRCLK_PIN 25
#endif

#ifndef PCM5120_I2S_DATA_PIN
#define PCM5120_I2S_DATA_PIN 27
#endif

// Frames rendered per i2s_write() call, and the DMA queue behind it.
// 12 x 128 frames is about 35 ms of audio at 44.1 kHz and 16 ms at 96 kHz.
#define I2S_RENDER_FRAMES 128
#ifndef PCM5120_I2S_DMA_BUF_COUNT
#define PCM5120_I2S_DMA_BUF_COUNT 12
#endif

// The renderer runs in its own FreeRTOS task so that SD reads, display
// updates and button handling in loop() cannot starve the DMA queue.  It is
// pinned to the same core as loop() (the core that calls audio_i2s_begin()),
// which keeps the producer/consumer hand-off as simple as the original
// timer-ISR model.  Its priority is above loopTask (1); it spends nearly all
// of its time blocked in i2s_write().
#ifndef PCM5120_I2S_TASK_PRIORITY
#define PCM5120_I2S_TASK_PRIORITY 3
#endif
#ifndef PCM5120_I2S_TASK_STACK
#define PCM5120_I2S_TASK_STACK 4096
#endif

static constexpr i2s_port_t kI2sPort = I2S_NUM_0;
static bool i2sInstalled = false;

static TaskHandle_t renderTask = nullptr;
static SemaphoreHandle_t stateLock = nullptr;   // guards all render state below
static SemaphoreHandle_t refillSignal = nullptr; // given when a page is released to the producer

static volatile bool i2sRunning = false;
static bool zeroPending = false;

static bool outputHigh = false;
static bool i2sPauseBlock = false;
static bool i2sWasPauseBlock = false;
static uint32_t directSampleLengthUs = 1;
static uint32_t remainingSamples = 0;
static int16_t currentSample = 0;
static int16_t lastSample = 0;
static uint32_t currentSegmentSamples = 1;
static uint32_t currentSegmentOffset = 0;
static bool currentSegmentCanShape = false;
// Fractional sample carry in units of (1 / 1e6) sample.  It can go negative
// when a pulse shorter than one sample is stretched to one sample; the next
// pulse is then shortened so the overall tape timing does not drift.
static int64_t sampleRemainder = 0;
static bool stopAfterDrain = false;
static uint32_t stopAfterDrainDeadline = 0;
static bool inUnderrun = false;
static bool pagesPrimed = false;            // false until the first real page is swapped in
static byte pageEnd = buffsize;             // end of valid data in readBuffer
static volatile uint32_t underrunCount = 0;

// The producer can finish the file while a final period is still queued in
// the render path.  Keep I2S alive briefly so that period is transmitted, but
// always shut it down afterwards instead of servicing stale buffers forever.
static constexpr uint32_t I2S_EOF_DRAIN_MS = 1500;

static uint32_t audio_sample_rate()
{
  return pcm5120SampleRate;
}

static uint32_t us_to_samples(uint32_t durationUs)
{
  if (durationUs == 0) return 0;

  const int64_t scaled = (int64_t)durationUs * audio_sample_rate() + sampleRemainder;
  int64_t samples = scaled > 0 ? scaled / 1000000LL : 0;
  if (samples == 0) samples = 1;
  sampleRemainder = scaled - samples * 1000000LL;
  // Never carry more than one sample of debt into the next pulse.
  if (sampleRemainder < -1000000LL) sampleRemainder = -1000000LL;
  return (uint32_t)samples;
}

static int16_t sample_for_level(bool high)
{
  const int16_t amplitude = (int16_t)pcm5120I2sAmplitude;
  return high ? amplitude : -amplitude;
}

static int16_t sample_for_output_level()
{
#ifdef Use_c64
  if (currentID == BLOCKID::C64TAP) {
    return sample_for_level(!outputHigh);
  }
#endif
  return sample_for_level(outputHigh);
}

// The producer has finished a page once it has written all of it and has
// already acknowledged the previous swap (morebuff cleared, writepos reset).
static bool write_page_ready()
{
  return !morebuff && writepos >= buffsize;
}

// Move to the next page if the producer has completed it.  On underrun the
// read position is parked at the end of the page and nothing is swapped, so
// stale data from an older page is never played.
static bool try_swap_pages()
{
  byte nextEnd = buffsize;
  if (!write_page_ready()) {
    // While draining at EOF the producer has stopped for good, so a partly
    // written final page is still valid up to writepos.
    if (stopAfterDrain && !morebuff && writepos > 0 && writepos < buffsize) {
      nextEnd = writepos;
    } else {
      readpos = pageEnd;
      return false;
    }
  }

  pagesPrimed = true;
  pageEnd = nextEnd;
  readpos = 0;
  volatile byte * tmp = readBuffer;
  readBuffer = writeBuffer;
  writeBuffer = tmp;
  morebuff = true;
  xSemaphoreGive(refillSignal);
  return true;
}

static void advance_read_pos()
{
  readpos += 2;
  if (readpos >= pageEnd) {
    try_swap_pages();
  }
}

// Decode the next buffer entry into a segment.  Returns false if no entry is
// available (the producer has not finished the next page yet).
static bool next_audio_segment(uint32_t &durationUs, int16_t &sample, bool &canShape)
{
  canShape = false;

  if (readpos >= pageEnd && !try_swap_pages()) {
    return false;
  }

  word workingPeriod = word(readBuffer[readpos], readBuffer[readpos+1]);
  bool pauseFlipBit = false;

  // TZX 0x2B level marker: update the output state without a pulse.  Like the
  // timer ISR, this takes no time on the tape.
  if ((workingPeriod & 0xF000) == LEVEL_SIGNAL_FLAG) {
    outputHigh = workingPeriod & 1;
    advance_read_pos();
    durationUs = 0;
    sample = sample_for_output_level();
    return true;
  }

  if ((workingPeriod & HOLD_SIGNAL_MASK) == HOLD_SIGNAL_FLAG) {
    durationUs = workingPeriod & HOLD_SIGNAL_MAX_US;
    if (durationUs == 0) durationUs = 1;
    sample = sample_for_output_level();
    advance_read_pos();
    return true;
  }

  if (bitRead(workingPeriod, 15)) {
    bitClear(workingPeriod, 15);

    if (bitRead(workingPeriod, 13)) {
      bitClear(workingPeriod, 13);
      outputHigh = !outputHigh;
      durationUs = workingPeriod ? workingPeriod : 1;
      sample = sample_for_output_level();
      advance_read_pos();
      return true;
    }

    i2sPauseBlock = true;
    if (!i2sWasPauseBlock) {
      pauseFlipBit = true;
    }
  }
  else if (bitRead(workingPeriod, 14)) {
    if (bitRead(workingPeriod, 13)) {
      directSampleLengthUs = workingPeriod & 0x1fff;
      if (directSampleLengthUs == 0) directSampleLengthUs = 1;
      advance_read_pos();
      if (readpos >= pageEnd) {
        // The sample data is on the next page, which is not ready yet.  The
        // header has been consumed; the data is decoded on the next call.
        durationUs = 0;
        sample = lastSample;
        return true;
      }
      workingPeriod = word(readBuffer[readpos], readBuffer[readpos+1]);
    }

    durationUs = directSampleLengthUs;
    outputHigh = bitRead(workingPeriod, 7);
    sample = sample_for_output_level();

    if (workingPeriod & 0x0700) {
      readBuffer[readpos] = (workingPeriod >> 8) - 1;
      readBuffer[readpos+1] = (workingPeriod & 0x7f) << 1;
      return true;
    }

    advance_read_pos();
    return true;
  }
  else if (workingPeriod == 0) {
    durationUs = 1000;
    sample = 0;
    advance_read_pos();
    return true;
  }

  if (pauseFlipBit || !i2sPauseBlock) {
    outputHigh = !outputHigh;
  }

  if (i2sPauseBlock) {
    if (pauseFlipBit) {
      durationUs = 1500;
      if (!speedlockTimingProfile) {
        outputHigh = compatibilityEnabled();
      }
      workingPeriod = workingPeriod - 1;
      readBuffer[readpos] = workingPeriod / 256;
      readBuffer[readpos+1] = workingPeriod % 256;
      sample = sample_for_output_level();
      return true;
    }

    durationUs = ((uint32_t)workingPeriod) * 1000UL;
    if (durationUs == 0) durationUs = 1;
    i2sPauseBlock = false;
    i2sWasPauseBlock = true;
    // A cassette pause is electrical silence after the initial edge.
    sample = 0;
    advance_read_pos();
    return true;
  }
  else {
    i2sWasPauseBlock = false;
    durationUs = workingPeriod ? workingPeriod : 1;
  }

  canShape = true;
  sample = sample_for_output_level();
  advance_read_pos();
  return true;
}

// Called with stateLock held.
static void finish_stop()
{
  stopAfterDrain = false;
  stopAfterDrainDeadline = 0;
  i2sRunning = false;
  remainingSamples = 0;
  currentSample = 0;
  lastSample = 0;
  zeroPending = true;
}

static void put_frame(int16_t *frames, uint16_t frame, int16_t sample)
{
  // In the ESP32 legacy I2S driver, RIGHT_LEFT uses the normal I2S slot
  // order: left sample first, right sample second.  Keep the cassette
  // waveform on exactly one slot so the menu selection maps to the physical
  // DAC channel as expected.
  if (pcm5120Channel == PCM5120Channel::LEFT) {
    frames[(frame * 2)] = sample;
    frames[(frame * 2) + 1] = 0;
  } else {
    frames[(frame * 2)] = 0;
    frames[(frame * 2) + 1] = sample;
  }
}

// Render one block of frames.  Called with stateLock held.
static void render_frames(int16_t *frames)
{
  uint16_t frame = 0;

  while (frame < I2S_RENDER_FRAMES) {
    if (pauseOn) {
      lastSample = 0;
      while (frame < I2S_RENDER_FRAMES) put_frame(frames, frame++, 0);
      break;
    }

    if (remainingSamples == 0) {
      uint32_t durationUs;
      int16_t nextSample;
      if (!next_audio_segment(durationUs, nextSample, currentSegmentCanShape)) {
        if (stopAfterDrain) {
          // Natural EOF and everything generated has been played.
          finish_stop();
          while (frame < I2S_RENDER_FRAMES) put_frame(frames, frame++, 0);
          break;
        }
        // Producer is behind: hold the last output level rather than replay
        // an old page.  This stretches the current pulse but keeps the bit
        // stream intact.
        if (!inUnderrun && pagesPrimed) {
          inUnderrun = true;
          underrunCount = underrunCount + 1;
        }
        while (frame < I2S_RENDER_FRAMES) put_frame(frames, frame++, lastSample);
        break;
      }
      inUnderrun = false;
      remainingSamples = us_to_samples(durationUs);
      currentSample = nextSample;
      currentSegmentSamples = remainingSamples;
      currentSegmentOffset = 0;
      if (remainingSamples == 0) continue;
    }

    uint32_t count = remainingSamples;
    const uint16_t framesLeft = I2S_RENDER_FRAMES - frame;
    if (count > framesLeft) count = framesLeft;

    for(uint32_t i = 0; i < count; ++i) {
      int16_t sample = currentSample;
      if (currentSegmentCanShape && pcm5120Waveform == PCM5120Waveform::SINE) {
        const float phase = (outputHigh ? 0.0f : 3.14159265359f) +
                            3.14159265359f * ((float)currentSegmentOffset / (float)currentSegmentSamples);
        sample = (int16_t)(std::sin(phase) * (float)pcm5120I2sAmplitude);
      } else if (currentSegmentCanShape && pcm5120Waveform == PCM5120Waveform::EDGE_RAMPED) {
        const uint32_t ramp = currentSegmentSamples / 8 > 1 ? currentSegmentSamples / 8 : 1;
        const float t = (float)currentSegmentOffset / (float)ramp;
        const float amount = t < 1.0f ? t : 1.0f;
        const float from = outputHigh ? -1.0f : 1.0f;
        const float to = outputHigh ? 1.0f : -1.0f;
        sample = (int16_t)((from + (to - from) * amount) * (float)pcm5120I2sAmplitude);
      }
      put_frame(frames, frame, sample);
      lastSample = sample;
      frame++;
      currentSegmentOffset++;
    }

    remainingSamples -= count;
  }
}

static void audio_render_task(void *)
{
  static int16_t frames[I2S_RENDER_FRAMES * 2];

  for (;;) {
    bool doWrite = false;
    bool doZero = false;

    xSemaphoreTake(stateLock, portMAX_DELAY);
    if (i2sRunning && stopAfterDrain &&
        (int32_t)(millis() - stopAfterDrainDeadline) >= 0) {
      finish_stop();
    }
    if (i2sRunning) {
      render_frames(frames);
      doWrite = true;
    }
    if (zeroPending && !i2sRunning) {
      zeroPending = false;
      doZero = true;
    }
    xSemaphoreGive(stateLock);

    if (doWrite) {
      size_t bytesWritten = 0;
      i2s_write(kI2sPort, frames, sizeof(frames), &bytesWritten, portMAX_DELAY);
    } else {
      if (doZero) i2s_zero_dma_buffer(kI2sPort);
      // Idle until audio_i2s_start() wakes us.
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    }
  }
}

void audio_i2s_begin()
{
  if (i2sInstalled) return;

  i2s_config_t config;
  std::memset(&config, 0, sizeof(config));
  config.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  config.sample_rate = pcm5120SampleRate;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
#if ESP_IDF_VERSION_MAJOR >= 5
  config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
#else
  config.communication_format = (i2s_comm_format_t)(I2S_COMM_FORMAT_I2S | I2S_COMM_FORMAT_I2S_MSB);
#endif
  config.intr_alloc_flags = 0;
  config.dma_buf_count = PCM5120_I2S_DMA_BUF_COUNT;
  config.dma_buf_len = I2S_RENDER_FRAMES;
#ifdef PCM5120_I2S_USE_APLL
  config.use_apll = true;
#else
  config.use_apll = false;
#endif
  config.tx_desc_auto_clear = true;
  config.fixed_mclk = 0;

  if (i2s_driver_install(kI2sPort, &config, 0, nullptr) != ESP_OK) {
    return;
  }

  i2s_pin_config_t pins;
  std::memset(&pins, 0, sizeof(pins));
#if defined(SOC_I2S_SUPPORTS_MCLK)
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
#endif
  pins.bck_io_num = PCM5120_I2S_BCLK_PIN;
  pins.ws_io_num = PCM5120_I2S_LRCLK_PIN;
  pins.data_out_num = PCM5120_I2S_DATA_PIN;
  pins.data_in_num = I2S_PIN_NO_CHANGE;

  if (i2s_set_pin(kI2sPort, &pins) != ESP_OK) {
    i2s_driver_uninstall(kI2sPort);
    return;
  }

#ifdef PCM5120_I2S_DEBUG
  // Large TX buffer so diagnostic prints never block the producer.
  Serial.setTxBufferSize(4096);
  Serial.begin(115200);
  Serial.println(F("MaxDuino I2S debug build"));
#endif

  stateLock = xSemaphoreCreateMutex();
  refillSignal = xSemaphoreCreateBinary();
  if (!stateLock || !refillSignal ||
      xTaskCreatePinnedToCore(audio_render_task, "i2s_audio", PCM5120_I2S_TASK_STACK,
                              nullptr, PCM5120_I2S_TASK_PRIORITY, &renderTask,
                              xPortGetCoreID()) != pdPASS) {
    if (stateLock) vSemaphoreDelete(stateLock);
    if (refillSignal) vSemaphoreDelete(refillSignal);
    stateLock = nullptr;
    refillSignal = nullptr;
    renderTask = nullptr;
    i2s_driver_uninstall(kI2sPort);
    return;
  }

  i2s_zero_dma_buffer(kI2sPort);
  i2sInstalled = true;
}

void audio_i2s_apply_sample_rate()
{
  if (!i2sInstalled) return;
  xSemaphoreTake(stateLock, portMAX_DELAY);
  i2s_set_sample_rates(kI2sPort, pcm5120SampleRate);
  xSemaphoreGive(stateLock);
}

void audio_i2s_start()
{
  audio_i2s_begin();
  if (!i2sInstalled) return;

  xSemaphoreTake(stateLock, portMAX_DELAY);
  // Start with an empty read page: output holds silence until the producer
  // completes its first page, then playback begins at the first period.
  pageEnd = buffsize;
  readpos = buffsize;
  pagesPrimed = false;
  writepos = 0;
  readBuffer = wbuffer[1];
  writeBuffer = wbuffer[0];
  morebuff = false;

  outputHigh = false;
  i2sPauseBlock = false;
  i2sWasPauseBlock = false;
  directSampleLengthUs = 1;
  remainingSamples = 0;
  currentSample = 0;
  lastSample = 0;
  currentSegmentSamples = 1;
  currentSegmentOffset = 0;
  currentSegmentCanShape = false;
  sampleRemainder = 0;
  stopAfterDrain = false;
  stopAfterDrainDeadline = 0;
  inUnderrun = false;
  underrunCount = 0;
  zeroPending = false;
  xSemaphoreTake(refillSignal, 0); // drop any stale signal
  i2sRunning = true;
  xSemaphoreGive(stateLock);

  xTaskNotifyGive(renderTask);
}

void audio_i2s_stop()
{
  if (!i2sInstalled) return;

  xSemaphoreTake(stateLock, portMAX_DELAY);
  if (i2sRunning) {
    // TZXProcess() can reach the logical end of a file while the final
    // generated periods are still queued.  At natural EOF keep rendering
    // until everything generated has played (or the deadline passes); the
    // render task then shuts down.  Manual stop remains immediate.
    if (EndOfFile) {
      stopAfterDrain = true;
      stopAfterDrainDeadline = millis() + I2S_EOF_DRAIN_MS;
    } else {
      finish_stop();
    }
  }
  xSemaphoreGive(stateLock);
}

void audio_i2s_wait_for_refill(uint32_t timeoutMs)
{
  if (!i2sInstalled) return;
  xSemaphoreTake(refillSignal, pdMS_TO_TICKS(timeoutMs));
}

uint32_t audio_i2s_underrun_count()
{
  return underrunCount;
}

bool audio_i2s_active()
{
  return i2sRunning;
}

#endif // defined(USE_PCM5120_I2S) && defined(ESP32)
