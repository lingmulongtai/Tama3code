#include "ble_link.h"
#include "ble_ota.h"

#include <NimBLEDevice.h>
#include <esp_mac.h>
#include <deque>

static NimBLEServer *bleServer = nullptr;
static NimBLECharacteristic *rxChar = nullptr;
static NimBLECharacteristic *txChar = nullptr;
static NimBLECharacteristic *audioChar = nullptr;
static NimBLECharacteristic *otaChar = nullptr;
static NimBLEAdvertising *bleAdv = nullptr;

static char devName[24] = "Tama3code";
static char peerAddrStr[24] = "";

static volatile bool connected = false;
static volatile bool txSubscribed = false;
static volatile bool audioSubscribed = false;
static volatile bool advEnabled = true;
static volatile bool pairingMode = false;
static volatile bool syncPending = false;
static volatile uint16_t currentMtu = 23;
static volatile uint32_t rxTotal = 0;
static volatile uint32_t txTotal = 0;

static SemaphoreHandle_t rxMtx = nullptr;
static String rxAccum;
static std::deque<String> rxLines;
static constexpr size_t RX_MAX_LINE = 12288;
static constexpr size_t RX_MAX_QUEUE = 8;

static void startAdvertisingLocked() {
  if (!bleAdv || !advEnabled || connected) return;
  bleAdv->stop();
  // Interval units are 0.625 ms. Fast pairing: 20-40 ms; normal idle: 50-80 ms for instant discovery.
  if (pairingMode) {
    bleAdv->setMinInterval(32);
    bleAdv->setMaxInterval(64);
  } else {
    bleAdv->setMinInterval(80);
    bleAdv->setMaxInterval(128);
  }
  bleAdv->start();
}

class TamaServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) override {
    connected = true;
    txSubscribed = false;
    audioSubscribed = false;
    currentMtu = connInfo.getMTU();
    strlcpy(peerAddrStr, connInfo.getAddress().toString().c_str(), sizeof peerAddrStr);
    // Request low-latency connection params (15-30 ms) for snappy state & detail sync.
    server->updateConnParams(connInfo.getConnHandle(), 12, 24, 0, 400);
    Serial.printf("ble: connected %s (mtu=%u)\n", peerAddrStr, (unsigned)currentMtu);
  }

  void onDisconnect(NimBLEServer *, NimBLEConnInfo &connInfo, int reason) override {
    connected = false;
    txSubscribed = false;
    audioSubscribed = false;
    currentMtu = 23;
    peerAddrStr[0] = 0;
    if (rxMtx && xSemaphoreTake(rxMtx, pdMS_TO_TICKS(50)) == pdTRUE) {
      rxAccum = "";
      xSemaphoreGive(rxMtx);
    }
    otaOnBleDisconnect();
    Serial.printf("ble: disconnected (%s, reason=%d)\n", connInfo.getAddress().toString().c_str(), reason);
    startAdvertisingLocked();
  }

  void onMTUChange(uint16_t mtu, NimBLEConnInfo &) override {
    currentMtu = mtu;
    Serial.printf("ble: mtu=%u\n", (unsigned)mtu);
  }
};

class TamaRxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &) override {
    std::string val = characteristic->getValue();
    if (val.empty() || !rxMtx) return;
    rxTotal += (uint32_t)val.size();
    if (xSemaphoreTake(rxMtx, pdMS_TO_TICKS(100)) != pdTRUE) return;
    for (size_t i = 0; i < val.size(); i++) {
      char c = val[i];
      if (c == '\r') continue;
      if (c == '\n') {
        if (rxAccum.length() > 0) {
          if (rxLines.size() >= RX_MAX_QUEUE) rxLines.pop_front();
          rxLines.push_back(rxAccum);
          rxAccum = "";
        }
      } else if (rxAccum.length() < RX_MAX_LINE) {
        rxAccum += c;
      } else {
        // Overflow guard: drop partial malformed line until next newline.
        rxAccum = "";
      }
    }
    xSemaphoreGive(rxMtx);
  }
};

class TamaTxCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic *, NimBLEConnInfo &, uint16_t subValue) override {
    bool sub = (subValue != 0);
    txSubscribed = sub;
    if (sub) syncPending = true;
    Serial.printf("ble: tx subscribe=%u\n", (unsigned)subValue);
  }
};

class TamaAudioCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic *, NimBLEConnInfo &, uint16_t subValue) override {
    audioSubscribed = (subValue != 0);
    Serial.printf("ble: audio subscribe=%u\n", (unsigned)subValue);
  }
};

class TamaOtaCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &) override {
    std::string val = characteristic->getValue();
    if (val.empty()) return;
    rxTotal += (uint32_t)val.size();
    otaEnqueueChunk((const uint8_t *)val.data(), val.size());
  }
};

static TamaServerCallbacks serverCb;
static TamaRxCallbacks rxCb;
static TamaTxCallbacks txCb;
static TamaAudioCallbacks audioCb;
static TamaOtaCallbacks otaCb;

void bleInit() {
  if (bleServer) return;
  rxMtx = xSemaphoreCreateMutex();
  rxAccum.reserve(2048);

  uint8_t mac[6] = {};
  esp_read_mac(mac, ESP_MAC_BT);
  snprintf(devName, sizeof devName, "Tama3code-%02X%02X", mac[4], mac[5]);

  NimBLEDevice::init(devName);
  NimBLEDevice::setMTU(517);
  NimBLEDevice::setPower(ESP_PWR_LVL_P3);

  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(&serverCb);
  bleServer->advertiseOnDisconnect(false);  // controlled explicitly via startAdvertisingLocked

  NimBLEService *svc = bleServer->createService(TAMA_BLE_SERVICE_UUID);
  rxChar = svc->createCharacteristic(
      TAMA_BLE_RX_UUID,
      NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  rxChar->setCallbacks(&rxCb);

  txChar = svc->createCharacteristic(
      TAMA_BLE_TX_UUID,
      NIMBLE_PROPERTY::NOTIFY);
  txChar->setCallbacks(&txCb);

  audioChar = svc->createCharacteristic(
      TAMA_BLE_AUDIO_UUID,
      NIMBLE_PROPERTY::NOTIFY);
  audioChar->setCallbacks(&audioCb);

  otaChar = svc->createCharacteristic(
      TAMA_BLE_OTA_UUID,
      NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  otaChar->setCallbacks(&otaCb);

  bleServer->start();

  bleAdv = NimBLEDevice::getAdvertising();
  bleAdv->enableScanResponse(true);

  // Put Complete Local Name in the primary ADV packet so Android/iOS/macOS Bluetooth lists and
  // passive BLE scanners ALWAYS see "Tama3code-XXXX" immediately.
  NimBLEAdvertisementData advData;
  advData.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  advData.setName(devName);
  advData.setAppearance(0x00C0);  // Generic Watch / Wearable
  bleAdv->setAdvertisementData(advData);

  // Put the 128-bit Tama3code service UUID in the Scan Response (requires enableScanResponse(true)).
  NimBLEAdvertisementData scanResp;
  scanResp.setCompleteServices(NimBLEUUID(TAMA_BLE_SERVICE_UUID));
  bleAdv->setScanResponseData(scanResp);

  advEnabled = true;
  startAdvertisingLocked();
  Serial.printf("ble: advertising as %s (scanResp=1)\n", devName);
}

void blePoll(const std::function<void(const String &)> &onLine) {
  if (syncPending && connected && txSubscribed) {
    syncPending = false;
    bleSendLine("@@SYNC");
    otaSendInfo();
  }
  if (!rxMtx) return;
  for (;;) {
    String line;
    if (xSemaphoreTake(rxMtx, 0) != pdTRUE) break;
    if (!rxLines.empty()) {
      line = std::move(rxLines.front());
      rxLines.pop_front();
    }
    xSemaphoreGive(rxMtx);
    if (line.isEmpty()) break;
    onLine(line);
  }
}

bool bleSendLine(const char *line) {
  if (!connected || !txSubscribed || !txChar || !line) return false;
  size_t len = strlen(line);
  uint16_t mtu = currentMtu > 23 ? currentMtu : 23;
  size_t maxChunk = mtu > 3 ? (size_t)(mtu - 3) : 20;
  if (maxChunk > 244) maxChunk = 244;

  // Send line + trailing '\n' in MTU-safe notification chunks.
  size_t total = len + 1;
  uint8_t buf[244];
  size_t off = 0;
  while (off < total) {
    size_t n = total - off;
    if (n > maxChunk) n = maxChunk;
    for (size_t i = 0; i < n; i++) {
      size_t pos = off + i;
      buf[i] = (pos < len) ? (uint8_t)line[pos] : (uint8_t)'\n';
    }
    if (!txChar->notify(buf, n)) return false;
    txTotal += (uint32_t)n;
    off += n;
    if (off < total) delay(4);
  }
  return true;
}

bool bleSendAudioPacket(const uint8_t *data, size_t len) {
  if (!connected || !audioSubscribed || !audioChar || !data || len == 0) return false;
  uint16_t mtu = currentMtu > 23 ? currentMtu : 23;
  size_t maxChunk = mtu > 3 ? (size_t)(mtu - 3) : 20;
  if (len > maxChunk) return false;
  if (!audioChar->notify(data, len)) return false;
  txTotal += (uint32_t)len;
  return true;
}

bool bleIsConnected() { return connected; }
bool bleIsSubscribed() { return connected && txSubscribed; }
bool bleIsAudioSubscribed() { return connected && audioSubscribed; }
bool bleIsAdvertising() { return bleAdv && bleAdv->isAdvertising(); }
const char *bleDeviceName() { return devName; }
const char *blePeerName() { return peerAddrStr; }
uint16_t bleMtu() { return currentMtu; }
uint32_t bleRxBytes() { return rxTotal; }
uint32_t bleTxBytes() { return txTotal; }

void bleSetPairingMode(bool on) {
  if (pairingMode == on) return;
  pairingMode = on;
  if (!connected && advEnabled) startAdvertisingLocked();
}

void bleSetAdvertisingEnabled(bool enabled) {
  if (advEnabled == enabled) return;
  advEnabled = enabled;
  if (!bleAdv) return;
  if (!enabled) {
    if (!connected && bleAdv->isAdvertising()) bleAdv->stop();
  } else if (!connected) {
    startAdvertisingLocked();
  }
}

void bleResetLink() {
  if (!bleServer) return;
  std::vector<uint16_t> peers = bleServer->getPeerDevices();
  for (uint16_t h : peers) {
    bleServer->disconnect(h);
  }
  connected = false;
  txSubscribed = false;
  audioSubscribed = false;
  peerAddrStr[0] = 0;
  advEnabled = true;
  startAdvertisingLocked();
}
