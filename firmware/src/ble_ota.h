#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <stdint.h>
#include <stddef.h>

#ifndef TAMA_FW_VERSION
#define TAMA_FW_VERSION "0.2.0"
#endif

#ifndef TAMA_HW_VARIANT
#define TAMA_HW_VARIANT "amoled175"
#endif

enum OtaPhase : uint8_t {
  OTA_IDLE = 0,
  OTA_RECEIVING = 1,
  OTA_VERIFYING = 2,
  OTA_REBOOTING = 3,
  OTA_ERROR = 4,
};

struct OtaStatus {
  OtaPhase phase = OTA_IDLE;
  uint32_t received = 0;
  uint32_t total = 0;
  uint8_t percent = 0;
  char targetVersion[24] = "";
  char errorMsg[64] = "";
};

// Mark the running OTA slot valid so the ESP-IDF bootloader cancels rollback.
void otaMarkAppValid();

// True if the partition table contains a secondary OTA app slot.
bool otaIsSupported();

// Currently running partition label ("ota_0", "ota_1", "factory", etc.).
const char *otaRunningSlot();

// Send "@@INFO {...}" with firmware version, hardware variant, OTA support, MTU, and active slot.
bool otaSendInfo();

// Handle {"ota": "info"|"begin"|"sync"|"finish"|"abort", ...} from BLE RX or USB serial.
void otaHandleControl(JsonObject doc);

// Fast, non-blocking enqueue called from NimBLE OTA characteristic onWrite callback.
void otaEnqueueChunk(const uint8_t *data, size_t len);

// Drain queued OTA chunks, write flash, send windowed ACKs/NAKs, and perform reboot when done.
// Returns true when UI status changed and should be redrawn.
bool otaPoll();

// Cleanly abort any in-flight OTA transfer if BLE disconnects mid-stream.
void otaOnBleDisconnect();

// Active while receiving, verifying, or waiting to reboot.
bool otaIsActive();

// Snapshot of current OTA progress for AMOLED UI rendering.
OtaStatus otaGetStatus();
