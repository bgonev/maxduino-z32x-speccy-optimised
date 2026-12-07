#ifndef WIFI_CONFIG_H_INCLUDED
#define WIFI_CONFIG_H_INCLUDED

#include "configs.h"

#if defined(WIFI_CONFIG_PORTAL) && defined(ESP32)
void wifi_config_begin();
void wifi_config_loop();
// Switch the radio off for tape playback (frees heap for the tape cache and
// removes WiFi transmit bursts while the Spectrum is loading), and bring the
// configuration AP and saved client connection back afterwards.
void wifi_config_suspend();
void wifi_config_resume();
#else
static inline void wifi_config_begin() {}
static inline void wifi_config_loop() {}
static inline void wifi_config_suspend() {}
static inline void wifi_config_resume() {}
#endif

#endif // WIFI_CONFIG_H_INCLUDED
