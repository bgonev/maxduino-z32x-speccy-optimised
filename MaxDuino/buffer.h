#ifndef BUFFER_H_INCLUDED
#define BUFFER_H_INCLUDED

#include "Arduino.h" // for types
#include "configs.h"

/* With latest casprocessing logic, buffsize can be any multiple of 2.
*/
#if defined(LARGEBUFFER) || (defined(USE_PCM5120_I2S) && defined(ESP32))
  // The ESP32 I2S renderer runs in its own task, so give the producer as much
  // slack as the byte-sized read/write positions allow.
  #define buffsize 254
#else
  #define buffsize 176
#endif

extern volatile bool morebuff;
extern byte readpos;
#if defined(USE_PCM5120_I2S) && defined(ESP32)
// Read by the I2S render task to decide whether the next page is complete.
extern volatile byte writepos;
#else
extern byte writepos;
#endif
extern volatile byte wbuffer[2][buffsize];
extern volatile byte * volatile writeBuffer;
extern volatile byte * readBuffer;
void clearBuffer(void);

#endif // BUFFER_H_INCLUDED
