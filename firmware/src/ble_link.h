#pragma once
#include <Arduino.h>
#include <functional>

// Tama3code BLE GATT link (ESP32-S3 peripheral <-> trine mobile central).
//
// Service UUID: 7a6d0001-3c0d-4e5a-9b1f-54616d613301
//   RX (Phone -> Device, Write / Write Without Response):
//     7a6d0002-3c0d-4e5a-9b1f-54616d613301
//     UTF-8 newline-delimited JSON payloads (same schema as USB bridge).
//   TX (Device -> Phone, Notify):
//     7a6d0003-3c0d-4e5a-9b1f-54616d613301
//     UTF-8 newline-delimited commands ("@@SYNC", "@@INFO {...}", "@@OTA {...}", "@@DETAIL <id>", ...).
//   AUDIO (Device -> Phone, Notify - IMA ADPCM streaming):
//     7a6d0004-3c0d-4e5a-9b1f-54616d613301
//   OTA (Phone -> Device, Write / Write Without Response - binary [u32 LE offset][chunk]):
//     7a6d0005-3c0d-4e5a-9b1f-54616d613301

static constexpr const char *TAMA_BLE_SERVICE_UUID = "7a6d0001-3c0d-4e5a-9b1f-54616d613301";
static constexpr const char *TAMA_BLE_RX_UUID      = "7a6d0002-3c0d-4e5a-9b1f-54616d613301";
static constexpr const char *TAMA_BLE_TX_UUID      = "7a6d0003-3c0d-4e5a-9b1f-54616d613301";
static constexpr const char *TAMA_BLE_AUDIO_UUID   = "7a6d0004-3c0d-4e5a-9b1f-54616d613301";
static constexpr const char *TAMA_BLE_OTA_UUID     = "7a6d0005-3c0d-4e5a-9b1f-54616d613301";

void bleInit();
void blePoll(const std::function<void(const String &)> &onLine);
bool bleSendLine(const char *line);
bool bleSendAudioPacket(const uint8_t *data, size_t len);
bool bleIsConnected();
bool bleIsSubscribed();
bool bleIsAudioSubscribed();
bool bleIsAdvertising();
const char *bleDeviceName();
const char *blePeerName();
uint16_t bleMtu();
uint32_t bleRxBytes();
uint32_t bleTxBytes();

// Adjust advertising cadence (fast while pairing screen is open, slow in background, off in deep nap).
void bleSetPairingMode(bool on);
void bleSetAdvertisingEnabled(bool enabled);

// Disconnect current peer and restart advertising cleanly.
void bleResetLink();
