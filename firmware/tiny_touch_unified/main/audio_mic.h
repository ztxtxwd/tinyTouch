#pragma once

#include "esp_err.h"

// Starts the INMP441 I2S capture task that feeds the USB UAC2 microphone.
// The UAC2 function is only present in the HID-mode USB configuration because
// ESP32-S3 has four usable IN endpoints and the PIV configuration (CCID + HID
// + CDC) already consumes all of them.
esp_err_t audio_mic_start(void);

// Prints raw I2S sample statistics over the CDC console. Used to diagnose
// microphone wiring and bit alignment without a logic analyzer.
void audio_mic_debug_report(void);

// Replaces the captured audio with a known test tone so the USB audio path can
// be verified independently of the I2S microphone.
void audio_mic_toggle_test_tone(void);
