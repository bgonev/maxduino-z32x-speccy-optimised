#include "configs.h"
#include "file_utils.h"
#include "sdfat_config.h"
#include <SdFat.h>
#include <stdlib.h>

SdBaseFile entry;  // SD card file
unsigned long bytesRead=0;
unsigned long filesize;
byte lastByte;
_readout_type readout;

byte filebuffer[20]; // used for small reads from files (readfile, ReadByte, etc use this), sized for the largest header read
static unsigned long playbackCacheSize = 0;   // bytes of the file (from offset 0) held in RAM
static unsigned long sdReadCount = 0;         // SD reads since the cache was prepared

#if defined(ESP32)
// Keep as much of the tape image in RAM as the heap allows.  This removes SD
// latency from the timing-sensitive playback path.
//
// The ESP32 heap is fragmented once WiFi is running (the largest free block
// is typically ~60 KB while ~170 KB is free in total), so the image is held
// in fixed-size chunks rather than one block.  If the whole file does not
// fit, the start of the file is cached and the rest streams from SD.
#ifndef PLAYBACK_CACHE_CHUNK
#define PLAYBACK_CACHE_CHUNK (8UL * 1024UL)
#endif
#ifndef PLAYBACK_CACHE_MAX_CHUNKS
#define PLAYBACK_CACHE_MAX_CHUNKS 48          // up to 384 KB, far above what the heap can give
#endif
// Heap left free for WiFi/FTP, CSW decompression and everything else.
#ifndef PLAYBACK_CACHE_HEAP_RESERVE
#define PLAYBACK_CACHE_HEAP_RESERVE (48UL * 1024UL)
#endif

static byte *playbackChunks[PLAYBACK_CACHE_MAX_CHUNKS];
static byte playbackChunkCount = 0;

bool preparePlaybackCache()
{
  releasePlaybackCache();
  if (filesize == 0 || !entry.seekSet(0)) return false;

  unsigned long cached = 0;
  while (cached < filesize && playbackChunkCount < PLAYBACK_CACHE_MAX_CHUNKS) {
    if (ESP.getFreeHeap() < PLAYBACK_CACHE_HEAP_RESERVE + PLAYBACK_CACHE_CHUNK) break;
    const unsigned long want = filesize - cached < PLAYBACK_CACHE_CHUNK ? filesize - cached : PLAYBACK_CACHE_CHUNK;
    byte *chunk = (byte *)malloc(want);
    if (!chunk) break;
    if (entry.read(chunk, want) != (int)want) {
      free(chunk);
      break;
    }
    playbackChunks[playbackChunkCount++] = chunk;
    cached += want;
  }
  playbackCacheSize = cached;
  return cached == filesize;
}

void releasePlaybackCache()
{
  for (byte i = 0; i < playbackChunkCount; ++i) free(playbackChunks[i]);
  playbackChunkCount = 0;
  playbackCacheSize = 0;
  sdReadCount = 0;
}

static void copyFromPlaybackCache(byte *dest, unsigned long p, byte nbytes)
{
  while (nbytes) {
    const unsigned long chunk = p / PLAYBACK_CACHE_CHUNK;
    const unsigned long offset = p % PLAYBACK_CACHE_CHUNK;
    byte n = nbytes;
    if (offset + n > PLAYBACK_CACHE_CHUNK) n = PLAYBACK_CACHE_CHUNK - offset;
    memcpy(dest, playbackChunks[chunk] + offset, n);
    dest += n;
    p += n;
    nbytes -= n;
  }
}
#else
static byte *playbackCache = nullptr;

// Keep the complete tape image in RAM when it is small enough.
static const unsigned long PLAYBACK_CACHE_LIMIT = 128UL * 1024UL;

bool preparePlaybackCache()
{
  releasePlaybackCache();
  if (filesize == 0 || filesize > PLAYBACK_CACHE_LIMIT) return false;
  byte *cache = (byte *)malloc(filesize);
  if (!cache) return false;
  if (!entry.seekSet(0) || entry.read(cache, filesize) != (int)filesize) {
    free(cache);
    return false;
  }
  playbackCache = cache;
  playbackCacheSize = filesize;
  return true;
}

void releasePlaybackCache()
{
  if (playbackCache) free(playbackCache);
  playbackCache = nullptr;
  playbackCacheSize = 0;
  sdReadCount = 0;
}

static void copyFromPlaybackCache(byte *dest, unsigned long p, byte nbytes)
{
  memcpy(dest, playbackCache + p, nbytes);
}
#endif

unsigned long playbackCachedBytes()
{
  return playbackCacheSize;
}

unsigned long playbackSdReads()
{
  return sdReadCount;
}

byte readfile(byte nbytes, unsigned long p)
{
  byte i=0;
  // Never allow a malformed tape image to read past the end of the file.
  if (p <= filesize && nbytes <= (filesize - p) &&
      p <= playbackCacheSize && nbytes <= (playbackCacheSize - p)) {
    copyFromPlaybackCache(filebuffer, p, nbytes);
    i = nbytes;
  } else if (p <= filesize && nbytes <= (filesize - p) && entry.seekSet(p)) {
    i=entry.read(filebuffer, nbytes);
    sdReadCount++;
  } 
  return i;
}

byte ReadByte() {
  //Read a byte from the file, and move file position on one if successful
  //Always reads from bytesRead, which is the current position in the file
  if(readfile(1, bytesRead)==1)
  {
    bytesRead += 1;
    outByte = filebuffer[0];
    return true;
  }
  return false;
}

byte ReadWord() {
  //Read 2 bytes from the file, and move file position on two if successful
  //Always reads from bytesRead, which is the current position in the file
  if(readfile(2, bytesRead)==2)
  {
    bytesRead += 2;
    outWord = word(filebuffer[1], filebuffer[0]);
    return true;
  }
  return false;
}

byte ReadLong() {
  //Read 3 bytes from the file, and move file position on three if successful
  //Always reads from bytesRead, which is the current position in the file
  if(readfile(3, bytesRead)==3)
  {
    bytesRead += 3;
    outLong = ((unsigned long) word(filebuffer[2], filebuffer[1]) << 8) | filebuffer[0];
    return true;
  }
  return false;
}

byte ReadDword() {
  //Read 4 bytes from the file, and move file position on four if successful  
  //Always reads from bytesRead, which is the current position in the file
  if(readfile(4, bytesRead)==4)
  {
    bytesRead += 4;
    outLong = ((unsigned long)word(filebuffer[3], filebuffer[2]) << 16) | word(filebuffer[1], filebuffer[0]);
    return true;
  }
  return false;
}
