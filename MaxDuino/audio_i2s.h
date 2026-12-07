#ifndef AUDIO_I2S_H_INCLUDED
#define AUDIO_I2S_H_INCLUDED

#include "configs.h"
#include <stdint.h>

#if defined(USE_PCM5120_I2S) && defined(ESP32)
void audio_i2s_begin();
void audio_i2s_start();
void audio_i2s_stop();
void audio_i2s_apply_sample_rate();
// Block the producer until the render task releases a page (or timeout).
void audio_i2s_wait_for_refill(uint32_t timeoutMs);
// Number of times the renderer ran out of data since playback started.
uint32_t audio_i2s_underrun_count();
// True while the renderer is still playing (including the drain after EOF).
bool audio_i2s_active();
#else
static inline void audio_i2s_begin() {}
static inline void audio_i2s_start() {}
static inline void audio_i2s_stop() {}
static inline bool audio_i2s_active() { return false; }
#endif

#endif // AUDIO_I2S_H_INCLUDED
