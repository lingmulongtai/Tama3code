#include "ble_ota.h"
#include "ble_link.h"

#include <esp_ota_ops.h>
#include <esp_system.h>
#include <mbedtls/sha256.h>
#include <string.h>
#include <ctype.h>

static constexpr size_t OTA_QUEUE_SLOTS = 24;
static constexpr size_t OTA_SLOT_MAX_BYTES = 516;
static constexpr uint8_t OTA_WINDOW_CHUNKS = 16;
static constexpr uint32_t OTA_IDLE_TIMEOUT_MS = 20000;
static constexpr uint32_t OTA_REBOOT_DELAY_MS = 450;
static constexpr uint32_t OTA_ERROR_DISPLAY_MS = 4000;

struct OtaPacketSlot {
  uint16_t len;
  uint8_t data[OTA_SLOT_MAX_BYTES];
};

static SemaphoreHandle_t otaQueueMtx = nullptr;
static OtaPacketSlot *otaQueue = nullptr;
static uint8_t otaHead = 0;
static uint8_t otaTail = 0;
static uint8_t otaCount = 0;

static OtaPhase phase = OTA_IDLE;
static const esp_partition_t *targetPart = nullptr;
static esp_ota_handle_t otaHandle = 0;
static bool otaHandleOpen = false;
static mbedtls_sha256_context shaCtx;
static bool shaActive = false;

static uint32_t totalBytes = 0;
static uint32_t receivedBytes = 0;
static uint8_t windowChunks = 0;
static uint32_t nakSentForOffset = 0xFFFFFFFFu;
static uint32_t lastActivityMs = 0;
static uint32_t phaseEnteredMs = 0;
static uint8_t lastReportedPct = 0;
static bool finishRequested = false;
static bool uiDirty = false;

static char expectedSha[65] = "";
static char targetVer[24] = "";
static char errorBuf[64] = "";
static char slotNameBuf[16] = "unknown";

static void ensureQueueAllocated() {
  if (!otaQueueMtx) otaQueueMtx = xSemaphoreCreateMutex();
  if (!otaQueue) {
    otaQueue = (OtaPacketSlot *)ps_malloc(OTA_QUEUE_SLOTS * sizeof(OtaPacketSlot));
    if (!otaQueue) otaQueue = (OtaPacketSlot *)malloc(OTA_QUEUE_SLOTS * sizeof(OtaPacketSlot));
  }
}

static void clearQueue() {
  if (!otaQueueMtx) return;
  if (xSemaphoreTake(otaQueueMtx, pdMS_TO_TICKS(50)) == pdTRUE) {
    otaHead = 0;
    otaTail = 0;
    otaCount = 0;
    xSemaphoreGive(otaQueueMtx);
  }
}

static void sendOtaStatus(const char *st, const char *extraJson = nullptr) {
  char buf[160];
  if (extraJson && extraJson[0]) {
    snprintf(buf, sizeof buf, "@@OTA {\"st\":\"%s\",%s}", st, extraJson);
  } else {
    snprintf(buf, sizeof buf, "@@OTA {\"st\":\"%s\"}", st);
  }
  bleSendLine(buf);
}

static void cleanupTransfer() {
  if (otaHandleOpen) {
    esp_ota_abort(otaHandle);
    otaHandle = 0;
    otaHandleOpen = false;
  }
  if (shaActive) {
    mbedtls_sha256_free(&shaCtx);
    shaActive = false;
  }
  targetPart = nullptr;
  totalBytes = 0;
  receivedBytes = 0;
  windowChunks = 0;
  nakSentForOffset = 0xFFFFFFFFu;
  finishRequested = false;
  expectedSha[0] = 0;
  clearQueue();
}

static void failOta(const char *code, const char *humanMsg) {
  cleanupTransfer();
  phase = OTA_ERROR;
  phaseEnteredMs = millis();
  strlcpy(errorBuf, humanMsg ? humanMsg : code, sizeof errorBuf);
  uiDirty = true;
  char extra[96];
  snprintf(extra, sizeof extra, "\"code\":\"%s\",\"msg\":\"%s\"", code, errorBuf);
  sendOtaStatus("err", extra);
  Serial.printf("ota: failed (%s: %s)\n", code, errorBuf);
}

static bool normalizeSha256Hex(const char *in, char out[65]) {
  if (!in) return false;
  size_t len = strlen(in);
  if (len != 64) return false;
  for (size_t i = 0; i < 64; i++) {
    unsigned char c = (unsigned char)in[i];
    if (!isxdigit(c)) return false;
    out[i] = (char)tolower(c);
  }
  out[64] = 0;
  return true;
}

void otaMarkAppValid() {
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (running) {
    strlcpy(slotNameBuf, running->label, sizeof slotNameBuf);
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
      esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
      Serial.printf("ota: verified slot %s (%s)\n", running->label, esp_err_to_name(err));
    }
  }
  ensureQueueAllocated();
}

bool otaIsSupported() {
  return esp_ota_get_next_update_partition(nullptr) != nullptr;
}

const char *otaRunningSlot() {
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (running && running->label[0]) {
    strlcpy(slotNameBuf, running->label, sizeof slotNameBuf);
  }
  return slotNameBuf;
}

bool otaSendInfo() {
  char buf[160];
  snprintf(buf, sizeof buf,
           "@@INFO {\"fw\":\"%s\",\"hw\":\"%s\",\"ota\":%d,\"mtu\":%u,\"slot\":\"%s\"}",
           TAMA_FW_VERSION,
           TAMA_HW_VARIANT,
           otaIsSupported() ? 1 : 0,
           (unsigned)bleMtu(),
           otaRunningSlot());
  return bleSendLine(buf);
}

static size_t negotiatedChunkSize() {
  uint16_t mtu = bleMtu();
  size_t maxAtt = mtu > 15 ? (size_t)(mtu - 3) : 20;
  size_t payload = maxAtt > 4 ? maxAtt - 4 : 16;
  if (payload > 480) payload = 480;
  if (payload > OTA_SLOT_MAX_BYTES - 4) payload = OTA_SLOT_MAX_BYTES - 4;
  // Align down to 4 bytes when large for tidy flash writes.
  if (payload >= 64) payload &= ~3u;
  return payload;
}

void otaHandleControl(JsonObject doc) {
  const char *op = doc["ota"] | "";
  if (!op[0]) return;

  if (!strcmp(op, "info")) {
    otaSendInfo();
    return;
  }

  if (!strcmp(op, "abort")) {
    cleanupTransfer();
    phase = OTA_IDLE;
    targetVer[0] = 0;
    errorBuf[0] = 0;
    uiDirty = true;
    sendOtaStatus("aborted");
    Serial.println("ota: aborted by client");
    return;
  }

  if (!strcmp(op, "sync")) {
    if (phase == OTA_RECEIVING) {
      lastActivityMs = millis();
      nakSentForOffset = 0xFFFFFFFFu;
      windowChunks = 0;
      char extra[48];
      snprintf(extra, sizeof extra, "\"off\":%lu", (unsigned long)receivedBytes);
      sendOtaStatus("ack", extra);
    } else {
      sendOtaStatus("idle");
    }
    return;
  }

  if (!strcmp(op, "begin")) {
    ensureQueueAllocated();
    cleanupTransfer();

    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    if (!next) {
      failOta("no_ota_partition", "USB flash needed once");
      return;
    }

    uint32_t sz = doc["size"] | 0u;
    const char *sha = doc["sha256"] | "";
    const char *ver = doc["ver"] | "";
    if (sz == 0 || sz > next->size) {
      failOta("bad_size", "Firmware too large");
      return;
    }
    if (!normalizeSha256Hex(sha, expectedSha)) {
      failOta("bad_sha256", "Invalid checksum");
      return;
    }
    if (!otaQueue) {
      failOta("oom", "Out of memory");
      return;
    }

    // OTA_WITH_SEQUENTIAL_WRITES erases sectors incrementally so BLE stays responsive.
    esp_err_t err = esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &otaHandle);
    if (err != ESP_OK) {
      failOta("begin_failed", esp_err_to_name(err));
      return;
    }

    targetPart = next;
    otaHandleOpen = true;
    totalBytes = sz;
    receivedBytes = 0;
    windowChunks = 0;
    nakSentForOffset = 0xFFFFFFFFu;
    lastReportedPct = 0;
    finishRequested = false;
    strlcpy(targetVer, ver[0] ? ver : "new", sizeof targetVer);
    errorBuf[0] = 0;

    mbedtls_sha256_init(&shaCtx);
    mbedtls_sha256_starts(&shaCtx, 0);
    shaActive = true;

    phase = OTA_RECEIVING;
    phaseEnteredMs = millis();
    lastActivityMs = phaseEnteredMs;
    uiDirty = true;

    size_t chunk = negotiatedChunkSize();
    char extra[64];
    snprintf(extra, sizeof extra, "\"chunk\":%u,\"win\":%u", (unsigned)chunk, (unsigned)OTA_WINDOW_CHUNKS);
    sendOtaStatus("ready", extra);
    Serial.printf("ota: begin ver=%s size=%lu slot=%s chunk=%u\n",
                  targetVer, (unsigned long)totalBytes, targetPart->label, (unsigned)chunk);
    return;
  }

  if (!strcmp(op, "finish")) {
    if (phase != OTA_RECEIVING) {
      failOta("not_active", "No active update");
      return;
    }
    finishRequested = true;
    lastActivityMs = millis();
    return;
  }
}

void otaEnqueueChunk(const uint8_t *data, size_t len) {
  if (phase != OTA_RECEIVING || !otaQueue || !otaQueueMtx || !data || len <= 4 || len > OTA_SLOT_MAX_BYTES) {
    return;
  }
  if (xSemaphoreTake(otaQueueMtx, pdMS_TO_TICKS(20)) != pdTRUE) return;
  if (otaCount < OTA_QUEUE_SLOTS) {
    OtaPacketSlot &slot = otaQueue[otaTail];
    slot.len = (uint16_t)len;
    memcpy(slot.data, data, len);
    otaTail = (uint8_t)((otaTail + 1) % OTA_QUEUE_SLOTS);
    otaCount++;
  }
  xSemaphoreGive(otaQueueMtx);
}

static bool popQueuedPacket(OtaPacketSlot &out) {
  if (!otaQueue || !otaQueueMtx) return false;
  bool got = false;
  if (xSemaphoreTake(otaQueueMtx, 0) == pdTRUE) {
    if (otaCount > 0) {
      out = otaQueue[otaHead];
      otaHead = (uint8_t)((otaHead + 1) % OTA_QUEUE_SLOTS);
      otaCount--;
      got = true;
    }
    xSemaphoreGive(otaQueueMtx);
  }
  return got;
}

static void completeOtaVerification() {
  phase = OTA_VERIFYING;
  uiDirty = true;

  if (receivedBytes != totalBytes) {
    failOta("size_mismatch", "Incomplete transfer");
    return;
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&shaCtx, digest);
  mbedtls_sha256_free(&shaCtx);
  shaActive = false;

  char actualHex[65];
  static const char HEX_DIGITS[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    actualHex[i * 2] = HEX_DIGITS[(digest[i] >> 4) & 0x0F];
    actualHex[i * 2 + 1] = HEX_DIGITS[digest[i] & 0x0F];
  }
  actualHex[64] = 0;

  if (strcmp(actualHex, expectedSha) != 0) {
    failOta("sha_mismatch", "Checksum mismatch");
    return;
  }

  esp_err_t err = esp_ota_end(otaHandle);
  otaHandleOpen = false;
  otaHandle = 0;
  if (err != ESP_OK) {
    failOta("validate_failed", esp_err_to_name(err));
    return;
  }

  err = esp_ota_set_boot_partition(targetPart);
  if (err != ESP_OK) {
    failOta("boot_set_failed", esp_err_to_name(err));
    return;
  }

  phase = OTA_REBOOTING;
  phaseEnteredMs = millis();
  uiDirty = true;
  sendOtaStatus("done");
  Serial.printf("ota: verified %s (%lu bytes), rebooting into %s\n",
                targetVer, (unsigned long)totalBytes, targetPart->label);
}

bool otaPoll() {
  uint32_t now = millis();

  if (phase == OTA_REBOOTING) {
    if (now - phaseEnteredMs >= OTA_REBOOT_DELAY_MS) {
      esp_restart();
    }
  } else if (phase == OTA_ERROR) {
    if (now - phaseEnteredMs >= OTA_ERROR_DISPLAY_MS) {
      phase = OTA_IDLE;
      errorBuf[0] = 0;
      uiDirty = true;
    }
  } else if (phase == OTA_RECEIVING) {
    static OtaPacketSlot pkt;
    int processed = 0;
    while (processed < 8 && popQueuedPacket(pkt)) {
      processed++;
      lastActivityMs = now;
      if (pkt.len <= 4) continue;

      uint32_t off = (uint32_t)pkt.data[0]
                   | ((uint32_t)pkt.data[1] << 8)
                   | ((uint32_t)pkt.data[2] << 16)
                   | ((uint32_t)pkt.data[3] << 24);
      const uint8_t *payload = pkt.data + 4;
      size_t payLen = (size_t)pkt.len - 4;

      if (off < receivedBytes) {
        // Duplicate chunk from a prior retransmit; ignore safely.
        continue;
      }
      if (off > receivedBytes) {
        // Packet gap detected: request rewind once per offset.
        if (nakSentForOffset != receivedBytes) {
          nakSentForOffset = receivedBytes;
          windowChunks = 0;
          char extra[48];
          snprintf(extra, sizeof extra, "\"off\":%lu", (unsigned long)receivedBytes);
          sendOtaStatus("nak", extra);
        }
        continue;
      }
      if (receivedBytes + payLen > totalBytes) {
        failOta("overflow", "Chunk past EOF");
        break;
      }

      esp_err_t err = esp_ota_write(otaHandle, payload, payLen);
      if (err != ESP_OK) {
        failOta("write_failed", esp_err_to_name(err));
        break;
      }
      mbedtls_sha256_update(&shaCtx, payload, payLen);
      receivedBytes += (uint32_t)payLen;
      nakSentForOffset = 0xFFFFFFFFu;
      windowChunks++;

      uint8_t pct = totalBytes > 0 ? (uint8_t)((uint64_t)receivedBytes * 100u / totalBytes) : 0;
      if (pct != lastReportedPct && (pct >= lastReportedPct + 2 || pct == 100)) {
        lastReportedPct = pct;
        uiDirty = true;
      }

      if (windowChunks >= OTA_WINDOW_CHUNKS || receivedBytes == totalBytes) {
        windowChunks = 0;
        char extra[48];
        snprintf(extra, sizeof extra, "\"off\":%lu", (unsigned long)receivedBytes);
        sendOtaStatus("ack", extra);
      }
    }

    if (phase == OTA_RECEIVING && finishRequested && otaCount == 0) {
      finishRequested = false;
      completeOtaVerification();
    } else if (phase == OTA_RECEIVING && (now - lastActivityMs) > OTA_IDLE_TIMEOUT_MS) {
      failOta("timeout", "Transfer timed out");
    }
  }

  bool changed = uiDirty;
  uiDirty = false;
  return changed;
}

void otaOnBleDisconnect() {
  if (phase == OTA_RECEIVING || phase == OTA_VERIFYING) {
    cleanupTransfer();
    phase = OTA_ERROR;
    phaseEnteredMs = millis();
    strlcpy(errorBuf, "BLE disconnected", sizeof errorBuf);
    uiDirty = true;
    Serial.println("ota: aborted on BLE disconnect");
  }
}

bool otaIsActive() {
  return phase == OTA_RECEIVING || phase == OTA_VERIFYING || phase == OTA_REBOOTING || phase == OTA_ERROR;
}

OtaStatus otaGetStatus() {
  OtaStatus st;
  st.phase = phase;
  st.received = receivedBytes;
  st.total = totalBytes;
  st.percent = totalBytes > 0 ? (uint8_t)((uint64_t)receivedBytes * 100u / totalBytes) : 0;
  strlcpy(st.targetVersion, targetVer, sizeof st.targetVersion);
  strlcpy(st.errorMsg, errorBuf, sizeof st.errorMsg);
  return st;
}
