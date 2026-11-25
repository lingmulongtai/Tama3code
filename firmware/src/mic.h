#pragma once
#include <Arduino.h>

// Onboard microphones (ES7210 ADC over I2S) -> mono 16 kHz int16 in PSRAM.
bool micBegin();                 // init I2S + ES7210 (call once, after Wire.begin), then power them down
bool micPower(bool on);          // ES7210 + I2S on/off (micStart turns them on; false if recording)
bool micIsOn();
bool micStart();                 // start capturing (clears the buffer); false if unavailable
void micStop();                  // stop and wait for the capture task to finish
bool micRecording();
size_t micSamples();             // samples captured so far
const int16_t *micData();
uint16_t micLevel();             // recent peak, 0..32767 (for a level meter)
void micDebug();
void micLoad(const uint8_t *data, size_t bytes);
void micWriteReg(uint8_t reg, uint8_t v);
void micProbe();
static const uint32_t MIC_RATE = 16000;
