#pragma once
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <string.h>
#include "jk_bms_types.h"
#include "jk_bms_parser.h"

/*
 * ESP32 NimBLE Core — Hardened & Low-Latency JK BMS Read-Only Controller
 *   - Strictly READ-ONLY JK BMS (0x97 Device Info & 0x96 Cell Info only)
 *   - Parallel Boot Direct-Connect using NVS savedMac + savedAddrType (live data ready as Boot GIF ends)
 *   - Fast Scan via onDiscovered() + onResult() (never blocks 5s on dropped SCAN_RSP, zero UAF on stop)
 *   - 1024-byte RX ring/reassembler with CRC8-first validation (zero frame loss at MTU=247)
 *   - 15-30ms conn interval + 5.0s supervision timeout + parallel exchangeMTU=true
 *   - Safe cancel-connect (ble_gap_conn_cancel), clean manual disconnect, pinned connected device in Settings
 *   - Underflow-proof elapsed timers & full mutex isolation across Core 0 / Core 1 / NimBLE Host
 */

static const NimBLEUUID JK_SVC_UUID(static_cast<uint16_t>(0xFFE0));
static const NimBLEUUID JK_CHR_UUID(static_cast<uint16_t>(0xFFE1));

static constexpr uint32_t BLE_ONESHOT_SCAN_MS        = 5000u;  // 5s one-shot manual scan in Settings
static constexpr uint32_t BLE_AUTO_SCAN_MS           = 4000u;  // 4s auto-reconnect scan on HUD
static constexpr uint32_t BLE_AUTO_SCAN_PAUSE_MS     = 1800u;  // Pause between HUD auto-reconnect scans
static constexpr uint32_t BLE_POLL_INTERVAL_MS       = 1500u;  // Request CellInfo when quiet > 1500ms
static constexpr uint32_t BLE_RSSI_POLL_MS           = 5000u;  // Live RSSI refresh interval when connected
static constexpr uint32_t BLE_STALE_TIMEOUT_MS       = 12000u; // Signal timeout watchdog
static constexpr uint32_t BLE_CONNECT_TIMEOUT_MS     = 4500u;  // Fast GAP connect timeout (no 20-60s hangs)
static constexpr uint32_t BLE_DIRECT_BOOT_TIMEOUT_MS = 2500u;  // Fast boot direct-connect timeout
static constexpr uint32_t BLE_HANDSHAKE_TIMEOUT_MS   = 6000u;  // Max wait for 0x03 + 0x02 live frame

enum class ConnectOpState : uint8_t {
  IDLE = 0,
  CONNECTING,
  SUCCESS,
  FAILED
};

class JkBleController {
public:
  SemaphoreHandle_t mutex = nullptr;

  BmsSnapshot    liveSnap;
  BleDeviceEntry scanList[MAX_SCAN_DEVICES];
  uint8_t        scanCount = 0;
  BleDeviceEntry connectedEntry;

  char           savedMac[18]   = "";
  uint8_t        savedAddrType  = BLE_ADDR_PUBLIC;
  char           savedName[28]  = "JK-BMS";
  bool           rotated180     = false;
  BacklightMode  blMode         = BacklightMode::HIGH_100;

  volatile bool           isScanningNow     = false;
  volatile bool           scanCompletedOnce = false;
  volatile bool           browseAllMode     = false; // true while user is on BLE SETTINGS tab
  volatile bool           reqManualScan     = false;
  volatile bool           reqConnectPending = false;
  volatile bool           reqCancelConnect  = false;
  volatile bool           reqDisconnect     = false;
  volatile ConnectOpState connectOpState    = ConnectOpState::IDLE;
  uint32_t                connectOpAtMs     = 0;

  // Pending manual connect target (protected by mutex)
  BleDeviceEntry          reqTarget;
  char                    connectErrMsg[32] = "";

  // Auto-reconnect instant match from async scan callback (protected by mutex)
  volatile bool           autoFoundSaved    = false;
  BleDeviceEntry          autoFoundEntry;

  // RX reassembly buffer (accessed ONLY on NimBLE host callback while connected; cleared only after deleteClient)
  uint8_t        rxBuf[JK_MAX_BUF_SIZE];
  uint8_t        rxFrameCopy[JK_FRAME_SIZE];
  size_t         rxLen             = 0;
  uint8_t        txSeq             = 0;
  uint32_t       connAtMs          = 0;
  uint32_t       lastPollMs        = 0;
  uint32_t       lastRssiPollMs    = 0;
  uint32_t       lastValidRxMs     = 0; // protected by mutex
  uint32_t       lastAutoScanEndMs = 0; // protected by mutex
  volatile bool  gotDeviceInfo     = false;
  volatile bool  needCellInfoNow   = false;
  volatile bool  bleConnected      = false;
  volatile bool  bleLinkLost       = false;
  volatile int   lastDiscReason    = 0;

  NimBLEClient* volatile      pClient     = nullptr;
  NimBLERemoteCharacteristic* pWriteChar  = nullptr;
  NimBLERemoteCharacteristic* pNotifyChar = nullptr;

  static inline uint32_t safeElapsedMs(uint32_t nowMs, uint32_t pastMs) {
    int32_t diff = static_cast<int32_t>(nowMs - pastMs);
    return (diff > 0) ? static_cast<uint32_t>(diff) : 0u;
  }

  class ClientCB : public NimBLEClientCallbacks {
    JkBleController* _owner;
  public:
    explicit ClientCB(JkBleController* o) : _owner(o) {}
    void onConnect(NimBLEClient* c) override {
      if (!_owner || c != _owner->pClient) return;
      _owner->bleConnected = true;
      _owner->bleLinkLost  = false;
    }
    void onDisconnect(NimBLEClient* c, int reason) override {
      if (!_owner || c != _owner->pClient) return;
      _owner->lastDiscReason = reason;
      _owner->bleConnected   = false;
      _owner->bleLinkLost    = true;
    }
    bool onConnParamsUpdateRequest(NimBLEClient* /*c*/, const ble_gap_upd_params* /*params*/) override {
      return true;
    }
  };

  class ScanCB : public NimBLEScanCallbacks {
    JkBleController* _owner;
  public:
    explicit ScanCB(JkBleController* o) : _owner(o) {}

    // Fires immediately on first ADV_IND (no waiting for SCAN_RSP!)
    void onDiscovered(const NimBLEAdvertisedDevice* dev) override {
      if (!_owner || !dev) return;
      _owner->handleScanResult(dev, true);
    }

    // Fires after SCAN_RSP (complete advertisement data)
    void onResult(const NimBLEAdvertisedDevice* dev) override {
      if (!_owner || !dev) return;
      _owner->handleScanResult(dev, false);
    }

    void onScanEnd(const NimBLEScanResults& /*results*/, int /*reason*/) override {
      if (!_owner) return;
      _owner->isScanningNow     = false;
      _owner->scanCompletedOnce = true;
      uint32_t nowMs = millis();
      if (_owner->mutex && xSemaphoreTake(_owner->mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
        _owner->lastAutoScanEndMs = nowMs;
        xSemaphoreGive(_owner->mutex);
      }
    }
  };

  ClientCB* _cb     = nullptr;
  ScanCB*   _scanCb = nullptr;

  static bool strStartsWithIgnoreCase(const char* s, const char* prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
      if (!*s) return false;
      char a = *s++, b = *prefix++;
      if (a >= 'a' && a <= 'z') a -= 32;
      if (b >= 'a' && b <= 'z') b -= 32;
      if (a != b) return false;
    }
    return true;
  }

  static bool strContainsIgnoreCase(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nLen = strlen(needle);
    for (size_t i = 0; haystack[i] != '\0'; ++i) {
      size_t j = 0;
      while (j < nLen && haystack[i + j] != '\0') {
        char a = haystack[i + j];
        char b = needle[j];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (b >= 'a' && b <= 'z') b -= 32;
        if (a != b) break;
        ++j;
      }
      if (j == nLen) return true;
    }
    return false;
  }

  static bool isJkBmsDevice(const char* rawName, bool hasFfe0, bool isSaved) {
    if (hasFfe0 || isSaved) return true;
    if (!rawName || !*rawName) return false;
    return strStartsWithIgnoreCase(rawName, "JK") ||
           strContainsIgnoreCase(rawName, "JKBMS") ||
           strContainsIgnoreCase(rawName, "JK-B") ||
           strContainsIgnoreCase(rawName, "JK_B") ||
           strContainsIgnoreCase(rawName, "JK_");
  }

  static void toUpperMac(const char* src, char dst[18]) {
    size_t i = 0;
    if (src) {
      for (; src[i] != '\0' && i < 17; ++i) {
        char c = src[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        dst[i] = c;
      }
    }
    dst[i] = '\0';
  }

  void begin() {
    mutex = xSemaphoreCreateMutex();
    initDefaultSnapshot(liveSnap);
    memset(scanList, 0, sizeof(scanList));
    memset(&connectedEntry, 0, sizeof(connectedEntry));
    memset(&reqTarget, 0, sizeof(reqTarget));
    memset(&autoFoundEntry, 0, sizeof(autoFoundEntry));
    loadNvs();

    if (savedName[0] != '\0') {
      strncpy(liveSnap.bmsName, savedName, sizeof(liveSnap.bmsName) - 1);
      liveSnap.bmsName[sizeof(liveSnap.bmsName) - 1] = '\0';
    }
    if (savedMac[0] != '\0') {
      liveSnap.bleState = BleConnState::CONNECTING;
    }

    NimBLEDevice::init("JK-ESP32-DISP");
    // Safe +3 dBm TX power (stable on CYD 2.4" 3.3V regulator, zero brownout)
    NimBLEDevice::setPower(ESP_PWR_LVL_P3);
    NimBLEDevice::setMTU(247);

    _scanCb = new ScanCB(this);
    NimBLEScan* pScan = NimBLEDevice::getScan();
    if (pScan) {
      pScan->setScanCallbacks(_scanCb, false);
      pScan->setActiveScan(true);
      pScan->setInterval(100);
      pScan->setWindow(80);
      pScan->setDuplicateFilter(true);
      pScan->setMaxResults(0); // Live callback mode (zero RAM wasted caching non-JK devices)
    }

    _cb = new ClientCB(this);

    xTaskCreatePinnedToCore(taskTrampoline, "jk_ble_task", 8192, this, 2, nullptr, 0);
  }

  void loadNvs() {
    Preferences prefs;
    if (!prefs.begin("jkbms", true)) return;
    String mac  = prefs.getString("mac", "");
    String name = prefs.getString("name", "JK-BMS");
    savedAddrType = static_cast<uint8_t>(prefs.getUChar("atype", BLE_ADDR_PUBLIC));
    rotated180    = prefs.getBool("rot180", false);
    uint8_t blRaw = prefs.getUChar("blmode", static_cast<uint8_t>(BacklightMode::HIGH_100));
    blMode        = (blRaw <= 3u) ? static_cast<BacklightMode>(blRaw) : BacklightMode::HIGH_100;
    prefs.end();

    if (mac.length() == 17) {
      toUpperMac(mac.c_str(), savedMac);
    } else {
      savedMac[0] = '\0';
    }
    sanitizeAsciiName(name.c_str(), savedName, sizeof(savedName));
  }

  void saveDeviceToNvs(const char* mac, uint8_t addrType, const char* name) {
    char cleanMac[18];
    char cleanName[28];
    toUpperMac(mac, cleanMac);
    sanitizeAsciiName(name, cleanName, sizeof(cleanName));

    // Preserve previous meaningful savedName if the new scan name is generic/MAC-only for same MAC
    char prevMac[18] = "";
    char prevName[28] = "";
    uint8_t prevType = BLE_ADDR_PUBLIC;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      strncpy(prevMac, savedMac, sizeof(prevMac) - 1);
      strncpy(prevName, savedName, sizeof(prevName) - 1);
      prevType = savedAddrType;
      xSemaphoreGive(mutex);
    }

    if (strcmp(prevMac, cleanMac) == 0 && isBmsNameGeneric(cleanName) && !isBmsNameGeneric(prevName)) {
      strncpy(cleanName, prevName, sizeof(cleanName) - 1);
      cleanName[sizeof(cleanName) - 1] = '\0';
    }

    bool changed = (strcmp(prevMac, cleanMac) != 0) ||
                   (prevType != addrType) ||
                   (strcmp(prevName, cleanName) != 0);

    if (changed) {
      Preferences prefs;
      if (prefs.begin("jkbms", false)) {
        prefs.putString("mac", cleanMac);
        prefs.putUChar("atype", addrType);
        prefs.putString("name", cleanName);
        prefs.end();
      }
    }

    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      strncpy(savedMac, cleanMac, sizeof(savedMac) - 1);
      savedMac[sizeof(savedMac) - 1] = '\0';
      savedAddrType = addrType;
      strncpy(savedName, cleanName, sizeof(savedName) - 1);
      savedName[sizeof(savedName) - 1] = '\0';
      if (!isBmsNameGeneric(cleanName) || isBmsNameGeneric(liveSnap.bmsName)) {
        strncpy(liveSnap.bmsName, cleanName, sizeof(liveSnap.bmsName) - 1);
        liveSnap.bmsName[sizeof(liveSnap.bmsName) - 1] = '\0';
      }
      if (connectedEntry.valid && strcmp(connectedEntry.mac, cleanMac) == 0) {
        strncpy(connectedEntry.name, liveSnap.bmsName, sizeof(connectedEntry.name) - 1);
        connectedEntry.name[sizeof(connectedEntry.name) - 1] = '\0';
      }
      xSemaphoreGive(mutex);
    }
  }

  void saveRotationToNvs(bool rot180) {
    rotated180 = rot180;
    Preferences prefs;
    if (prefs.begin("jkbms", false)) {
      prefs.putBool("rot180", rot180);
      prefs.end();
    }
  }

  void saveBacklightModeToNvs(BacklightMode mode) {
    blMode = mode;
    Preferences prefs;
    if (prefs.begin("jkbms", false)) {
      prefs.putUChar("blmode", static_cast<uint8_t>(mode));
      prefs.end();
    }
  }

  void copySavedMac(char out[18]) {
    out[0] = '\0';
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
      strncpy(out, savedMac, 17);
      out[17] = '\0';
      xSemaphoreGive(mutex);
    }
  }

  void requestConnectDevice(const BleDeviceEntry& dev) {
    if (!dev.valid || dev.mac[0] == '\0') return;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      reqTarget         = dev;
      connectErrMsg[0]  = '\0';
      connectOpState    = ConnectOpState::CONNECTING;
      connectOpAtMs     = millis();
      reqCancelConnect  = false;
      reqDisconnect     = false;
      reqConnectPending = true;
      reqManualScan     = false;
      xSemaphoreGive(mutex);
    }
  }

  void requestCancelConnect() {
    bool wasConnecting = false;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      wasConnecting     = (connectOpState == ConnectOpState::CONNECTING) || reqConnectPending;
      reqConnectPending = false;
      if (wasConnecting) reqCancelConnect = true;
      connectOpState    = ConnectOpState::IDLE;
      connectErrMsg[0]  = '\0';
      xSemaphoreGive(mutex);
    } else {
      wasConnecting     = (connectOpState == ConnectOpState::CONNECTING) || reqConnectPending;
      reqConnectPending = false;
      if (wasConnecting) reqCancelConnect = true;
      connectOpState    = ConnectOpState::IDLE;
    }
    // Safe thread-neutral NimBLE GAP abort (does NOT dereference pClient)
    if (wasConnecting) {
      ble_gap_conn_cancel();
    }
  }

  void requestDisconnect() {
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      reqConnectPending = false;
      reqCancelConnect  = true;
      reqDisconnect     = true;
      connectOpState    = ConnectOpState::IDLE;
      connectErrMsg[0]  = '\0';
      xSemaphoreGive(mutex);
    } else {
      reqDisconnect = true;
    }
    ble_gap_conn_cancel();
  }

  void clearConnectOpState() {
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      connectOpState   = ConnectOpState::IDLE;
      connectErrMsg[0] = '\0';
      xSemaphoreGive(mutex);
    } else {
      connectOpState = ConnectOpState::IDLE;
    }
  }

  void copyConnectOpInfo(ConnectOpState& st, char macOut[18], char nameOut[28], char errOut[32], uint32_t& atMs) {
    st = ConnectOpState::IDLE;
    macOut[0]  = '\0';
    nameOut[0] = '\0';
    errOut[0]  = '\0';
    atMs = 0;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
      st = connectOpState;
      strncpy(macOut, reqTarget.mac, 17);   macOut[17]  = '\0';
      strncpy(nameOut, reqTarget.name, 27); nameOut[27] = '\0';
      strncpy(errOut, connectErrMsg, 31);   errOut[31]  = '\0';
      atMs = connectOpAtMs;
      xSemaphoreGive(mutex);
    }
  }

  void requestManualScanNow() {
    reqManualScan = true;
  }

  void setBrowseAllMode(bool en) {
    browseAllMode = en;
    if (en) {
      // Auto one-shot scan ONLY once on first entry if NOT already connected and list empty
      bool alreadyConn = bleConnected;
      if (!scanCompletedOnce && !isScanningNow && !alreadyConn) {
        reqManualScan = true;
      }
    }
  }

  void copySnapshot(BmsSnapshot& out) {
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
      out = liveSnap;
      xSemaphoreGive(mutex);
    }
  }

  // Copies scanList and ALWAYS pins the currently connected BMS at slot 0 so Settings is never blank while online!
  uint8_t copyScanList(BleDeviceEntry out[MAX_SCAN_DEVICES], char connectedMacOut[18] = nullptr) {
    uint8_t cnt = 0;
    memset(out, 0, sizeof(BleDeviceEntry) * MAX_SCAN_DEVICES);
    if (connectedMacOut) connectedMacOut[0] = '\0';

    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
      bool pinConn = bleConnected && liveSnap.online && connectedEntry.valid && connectedEntry.mac[0] != '\0';
      if (pinConn) {
        out[0] = connectedEntry;
        if (liveSnap.rssi > -120 && liveSnap.rssi < 0) out[0].rssi = liveSnap.rssi;
        if (!isBmsNameGeneric(liveSnap.bmsName)) {
          strncpy(out[0].name, liveSnap.bmsName, sizeof(out[0].name) - 1);
          out[0].name[sizeof(out[0].name) - 1] = '\0';
        }
        if (connectedMacOut) {
          strncpy(connectedMacOut, connectedEntry.mac, 17);
          connectedMacOut[17] = '\0';
        }
        cnt = 1;
      }

      for (uint8_t i = 0; i < scanCount && cnt < MAX_SCAN_DEVICES; ++i) {
        if (pinConn && strcmp(scanList[i].mac, connectedEntry.mac) == 0) continue;
        out[cnt++] = scanList[i];
      }
      xSemaphoreGive(mutex);
    }
    return cnt;
  }

private:
  static void taskTrampoline(void* arg) {
    if (arg) static_cast<JkBleController*>(arg)->bleLoop();
    vTaskDelete(nullptr);
  }

  void setConnState(BleConnState st, bool onlineFlag) {
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      liveSnap.bleState = st;
      liveSnap.online   = onlineFlag;
      xSemaphoreGive(mutex);
    }
  }

  void setConnectOpResult(ConnectOpState st, const char* errMsg = nullptr) {
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      connectOpState = st;
      connectOpAtMs  = millis();
      if (errMsg && *errMsg) {
        strncpy(connectErrMsg, errMsg, sizeof(connectErrMsg) - 1);
        connectErrMsg[sizeof(connectErrMsg) - 1] = '\0';
      } else {
        connectErrMsg[0] = '\0';
      }
      xSemaphoreGive(mutex);
    } else {
      connectOpState = st;
      connectOpAtMs  = millis();
    }
  }

  // Live async scan callback (runs on NimBLE host task — NEVER calls pScan->stop() to avoid NimBLE 2.6.0 UAF!)
  void handleScanResult(const NimBLEAdvertisedDevice* dev, bool fromDiscovered) {
    if (!dev) return;

    const NimBLEAddress devAddr = dev->getAddress();
    char macBuf[18];
    toUpperMac(devAddr.toString().c_str(), macBuf);

    std::string rawName = dev->getName();
    bool hasFfe0 = dev->isAdvertisingService(JK_SVC_UUID);

    char curSavedMac[18] = "";
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      strncpy(curSavedMac, savedMac, sizeof(curSavedMac) - 1);
      xSemaphoreGive(mutex);
    }
    bool isSaved = (curSavedMac[0] != '\0' && strcmp(macBuf, curSavedMac) == 0);

    // On initial ADV_IND (fromDiscovered), only accept if it already matches JK filter or savedMac
    if (!isJkBmsDevice(rawName.c_str(), hasFfe0, isSaved)) return;

    BleDeviceEntry entry;
    memset(&entry, 0, sizeof(entry));
    strncpy(entry.mac, macBuf, sizeof(entry.mac) - 1);
    sanitizeAsciiName(rawName.empty() ? macBuf : rawName.c_str(), entry.name, sizeof(entry.name));
    entry.rssi       = static_cast<int8_t>(dev->getRSSI());
    entry.addrType   = devAddr.getType();
    memcpy(entry.addrVal, devAddr.getVal(), 6);
    entry.hasRawAddr = true;
    entry.hasFfe0    = hasFfe0;
    entry.valid      = true;

    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
      // Keep saved friendly name if ADV_IND didn't include a name yet
      if (isSaved && rawName.empty() && !isBmsNameGeneric(savedName)) {
        strncpy(entry.name, savedName, sizeof(entry.name) - 1);
        entry.name[sizeof(entry.name) - 1] = '\0';
      }

      int existing = -1;
      for (uint8_t i = 0; i < scanCount; ++i) {
        if (strcmp(scanList[i].mac, entry.mac) == 0) {
          existing = i;
          break;
        }
      }
      if (existing >= 0) {
        if (rawName.empty() && !isBmsNameGeneric(scanList[existing].name)) {
          strncpy(entry.name, scanList[existing].name, sizeof(entry.name) - 1);
          entry.name[sizeof(entry.name) - 1] = '\0';
        }
        entry.hasFfe0 = entry.hasFfe0 || scanList[existing].hasFfe0;
        scanList[existing] = entry;
      } else if (scanCount < MAX_SCAN_DEVICES) {
        scanList[scanCount++] = entry;
      } else {
        int worstIdx = -1, worstScore = 9999;
        for (uint8_t k = 0; k < MAX_SCAN_DEVICES; ++k) {
          bool kSaved = (curSavedMac[0] != '\0' && strcmp(scanList[k].mac, curSavedMac) == 0);
          int score = (kSaved ? 500 : 0) + (scanList[k].hasFfe0 ? 200 : 0) + static_cast<int>(scanList[k].rssi);
          if (score < worstScore) { worstScore = score; worstIdx = k; }
        }
        int newScore = (isSaved ? 500 : 0) + (entry.hasFfe0 ? 200 : 0) + static_cast<int>(entry.rssi);
        if (worstIdx >= 0 && newScore > worstScore) {
          scanList[worstIdx] = entry;
        }
      }

      // Sort: savedMac first, then hasFfe0, then RSSI desc
      for (uint8_t a = 0; a < scanCount; ++a) {
        for (uint8_t b = a + 1; b < scanCount; ++b) {
          bool aS = (curSavedMac[0] != '\0' && strcmp(scanList[a].mac, curSavedMac) == 0);
          bool bS = (curSavedMac[0] != '\0' && strcmp(scanList[b].mac, curSavedMac) == 0);
          int sA = (aS ? 500 : 0) + (scanList[a].hasFfe0 ? 200 : 0) + static_cast<int>(scanList[a].rssi);
          int sB = (bS ? 500 : 0) + (scanList[b].hasFfe0 ? 200 : 0) + static_cast<int>(scanList[b].rssi);
          if (sB > sA) {
            BleDeviceEntry sw = scanList[a];
            scanList[a] = scanList[b];
            scanList[b] = sw;
          }
        }
      }

      // Capture saved BMS immediately even on ADV_IND (fromDiscovered) -> bleLoop stops scan & connects!
      if (!browseAllMode && isSaved && !bleConnected && !reqConnectPending) {
        autoFoundEntry = entry;
        autoFoundSaved = true;
      }
      xSemaphoreGive(mutex);
    }
    (void)fromDiscovered;
  }

  void startOneShotScanInternal(uint32_t durationMs, bool clearOldList, bool whileConnected, bool allowDuplicates) {
    NimBLEScan* pScan = NimBLEDevice::getScan();
    if (!pScan) return;

    if (pScan->isScanning()) {
      pScan->stop();
      uint32_t t0 = millis();
      while (pScan->isScanning() && safeElapsedMs(millis(), t0) < 250u) {
        vTaskDelay(pdMS_TO_TICKS(15));
      }
    }

    if (clearOldList) {
      if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(40)) == pdTRUE) {
        scanCount = 0;
        memset(scanList, 0, sizeof(scanList));
        xSemaphoreGive(mutex);
      }
    }

    autoFoundSaved = false;
    pScan->clearResults();
    pScan->setDuplicateFilter(!allowDuplicates);
    if (whileConnected) {
      // Gentle scan duty while already connected so live GATT notifications never drop
      pScan->setInterval(160);
      pScan->setWindow(40);
    } else {
      // Low-latency scan matching Android SCAN_MODE_LOW_LATENCY
      pScan->setInterval(100);
      pScan->setWindow(80);
    }

    if (pScan->start(durationMs, false)) {
      isScanningNow = true;
      Serial.printf("[BLE] One-shot scan started (%lums)\n", static_cast<unsigned long>(durationMs));
    } else {
      isScanningNow = false;
      Serial.println("[BLE] Failed to start scan");
    }
  }

  void stopScanInternal() {
    NimBLEScan* pScan = NimBLEDevice::getScan();
    if (pScan && pScan->isScanning()) {
      pScan->stop();
      uint32_t t0 = millis();
      while (pScan->isScanning() && safeElapsedMs(millis(), t0) < 300u) {
        vTaskDelay(pdMS_TO_TICKS(15));
      }
    }
    isScanningNow = false;
  }

  static int findJkHeader(const uint8_t* buf, size_t len) {
    if (!buf || len < 4) return -1;
    for (size_t i = 0; i + 3 < len; ++i) {
      if (buf[i] == 0x55 && buf[i + 1] == 0xAA && buf[i + 2] == 0xEB && buf[i + 3] == 0x90) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  // Keep only trailing 1..3 bytes matching a prefix of 55 AA EB 90 (handles split headers across chunks)
  static size_t trailingHeaderPrefixLen(const uint8_t* buf, size_t len) {
    static const uint8_t hdr[4] = {0x55, 0xAA, 0xEB, 0x90};
    size_t maxCheck = (len < 3) ? len : 3;
    for (size_t k = maxCheck; k >= 1; --k) {
      bool match = true;
      for (size_t j = 0; j < k; ++j) {
        if (buf[len - k + j] != hdr[j]) { match = false; break; }
      }
      if (match) return k;
    }
    return 0;
  }

  // Runs inside NimBLE host callback -> fast, zero blocking HCI calls, CRC8-first validation!
  void handleNotifyBytes(NimBLERemoteCharacteristic* chr, const uint8_t* data, size_t len) {
    if (!data || len == 0 || !bleConnected) return;
    NimBLEClient* cur = pClient;
    if (!cur || !chr || !chr->getRemoteService() || chr->getRemoteService()->getClient() != cur) return;

    if (len > JK_MAX_BUF_SIZE) {
      rxLen = 0;
      return;
    }
    if (rxLen + len > JK_MAX_BUF_SIZE) {
      size_t maxKeep = JK_MAX_BUF_SIZE - len;
      size_t keep    = trailingHeaderPrefixLen(rxBuf, rxLen);
      if (keep > maxKeep) keep = maxKeep;
      if (keep > 0) memmove(rxBuf, rxBuf + (rxLen - keep), keep);
      rxLen = keep;
    }

    memcpy(rxBuf + rxLen, data, len);
    rxLen += len;

    while (rxLen >= 4) {
      int hdr = findJkHeader(rxBuf, rxLen);
      if (hdr < 0) {
        size_t keep = trailingHeaderPrefixLen(rxBuf, rxLen);
        if (keep > 0 && keep < rxLen) memmove(rxBuf, rxBuf + (rxLen - keep), keep);
        rxLen = keep;
        return;
      }
      if (hdr > 0) {
        memmove(rxBuf, rxBuf + hdr, rxLen - static_cast<size_t>(hdr));
        rxLen -= static_cast<size_t>(hdr);
      }
      if (rxLen < JK_FRAME_SIZE) return;

      // Validate CRC8 FIRST so a valid frame containing coincidental 55 AA EB 90 in payload is never discarded!
      if (jkCrc8(rxBuf, JK_FRAME_SIZE - 1) == rxBuf[JK_FRAME_SIZE - 1]) {
        memcpy(rxFrameCopy, rxBuf, JK_FRAME_SIZE);
        if (rxLen > JK_FRAME_SIZE) {
          memmove(rxBuf, rxBuf + JK_FRAME_SIZE, rxLen - JK_FRAME_SIZE);
        }
        rxLen -= JK_FRAME_SIZE;

        uint32_t nowMs = millis();
        if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
          if (jkParseFrame300(rxFrameCopy, JK_FRAME_SIZE, liveSnap, nowMs)) {
            lastValidRxMs = nowMs;
            if (rxFrameCopy[4] == 0x03) {
              gotDeviceInfo   = true;
              needCellInfoNow = true;
            }
          }
          xSemaphoreGive(mutex);
        }
      } else {
        // CRC mismatch (e.g. truncated packet): search from byte 1 for next real header
        int nextHdr = findJkHeader(rxBuf + 1, rxLen - 1);
        if (nextHdr >= 0) {
          size_t shift = static_cast<size_t>(nextHdr) + 1;
          memmove(rxBuf, rxBuf + shift, rxLen - shift);
          rxLen -= shift;
        } else {
          size_t keep = trailingHeaderPrefixLen(rxBuf, rxLen);
          if (keep > 0 && keep < rxLen) memmove(rxBuf, rxBuf + (rxLen - keep), keep);
          rxLen = keep;
          return;
        }
      }
    }
  }

  void sendReadCmd(uint8_t cmd) {
    NimBLEClient* cur = pClient;
    if (!cur || !cur->isConnected() || !pWriteChar) return;
    uint8_t pkt[20];
    if (!jkBuildReadFrame(cmd, txSeq++, pkt)) return;
    bool useResp = !pWriteChar->canWriteNoResponse();
    pWriteChar->writeValue(pkt, sizeof(pkt), useResp);
  }

  // Cleanly disconnect, delete NimBLEClient, THEN wipe rxLen & reset stale telemetry fields!
  void closeClientInternal(BleConnState nextState) {
    bleConnected    = false;
    bleLinkLost     = false;
    gotDeviceInfo   = false;
    needCellInfoNow = false;
    pWriteChar      = nullptr;
    pNotifyChar     = nullptr;

    NimBLEClient* old = pClient;
    pClient = nullptr;

    if (old) {
      if (old->isConnected()) {
        old->disconnect();
        uint32_t t0 = millis();
        while (old->isConnected() && safeElapsedMs(millis(), t0) < 450u) {
          vTaskDelay(pdMS_TO_TICKS(20));
        }
      }
      NimBLEDevice::deleteClient(old);
    }

    // Safe to clear RX buffer now that old client is completely destroyed
    rxLen = 0;

    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      resetTelemetryFields(liveSnap);
      liveSnap.bleState = nextState;
      memset(&connectedEntry, 0, sizeof(connectedEntry));
      xSemaphoreGive(mutex);
    } else {
      setConnState(nextState, false);
    }
  }

  NimBLEClient* createFreshClient(uint32_t timeoutMs, uint8_t retries) {
    NimBLEClient* c = NimBLEDevice::createClient();
    if (c) {
      c->setClientCallbacks(_cb, false);
      c->setConnectTimeout(timeoutMs);
      c->setConnectRetries(retries);
      // 15-30ms conn interval for 2x faster GATT discovery + 5.0s supervision timeout against RF dips
      c->setConnectionParams(12, 24, 0, 500);
    }
    return c;
  }

  bool connectToTarget(const BleDeviceEntry& target, bool isManualOp, bool isBootDirect = false) {
    if (strlen(target.mac) != 17) {
      if (isManualOp) setConnectOpResult(ConnectOpState::FAILED, "INVALID MAC");
      return false;
    }
    if (reqCancelConnect) {
      reqCancelConnect = false;
      return false;
    }

    // 1. Stop any active scan cleanly first (from jk_ble_task, never inside callback)
    stopScanInternal();

    // 2. Cleanly close & destroy previous client and reset stale telemetry
    closeClientInternal(BleConnState::CONNECTING);

    // Pre-seed friendly name before handshake so 0x03 doesn't overwrite adv name with numeric ID
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      if (!isBmsNameGeneric(target.name)) {
        strncpy(liveSnap.bmsName, target.name, sizeof(liveSnap.bmsName) - 1);
        liveSnap.bmsName[sizeof(liveSnap.bmsName) - 1] = '\0';
      }
      xSemaphoreGive(mutex);
    }

    NimBLEAddress primaryAddr;
    if (target.hasRawAddr) {
      ble_addr_t raw;
      raw.type = target.addrType;
      memcpy(raw.val, target.addrVal, 6);
      primaryAddr = NimBLEAddress(raw);
    } else {
      primaryAddr = NimBLEAddress(std::string(target.mac), target.addrType);
    }
    uint8_t usedAddrType = primaryAddr.getType();

    Serial.printf("[BLE] %s to %s (%s, type=%u)...\n",
                  isBootDirect ? "Direct-connecting" : "Connecting",
                  target.name, target.mac, usedAddrType);

    const uint32_t connTimeout = isBootDirect ? BLE_DIRECT_BOOT_TIMEOUT_MS : BLE_CONNECT_TIMEOUT_MS;
    const uint8_t  connRetries = isBootDirect ? 0u : 1u;

    pClient = createFreshClient(connTimeout, connRetries);
    if (!pClient) {
      if (isManualOp) setConnectOpResult(ConnectOpState::FAILED, "NO BLE CLIENT");
      setConnState(BleConnState::DISCONNECTED, false);
      return false;
    }

    // Connect with exchangeMTU=true -> runs MTU 247 in parallel during GAP establishment (saves 150ms!)
    bool connectedOk = pClient->connect(primaryAddr, true, false, true);
    int lastErr = pClient->getLastError();

    // Only retry alternate addrType when address did NOT come from a live scan (e.g. legacy NVS entry)
    if (!connectedOk && !target.hasRawAddr && !isBootDirect && !reqCancelConnect) {
      Serial.printf("[BLE] Primary connect failed (rc=%d), retrying alt addrType...\n", lastErr);
      closeClientInternal(BleConnState::CONNECTING);

      uint8_t altType = (usedAddrType == BLE_ADDR_PUBLIC) ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
      NimBLEAddress altAddr(std::string(target.mac), altType);

      pClient = createFreshClient(connTimeout, 0u);
      if (pClient) {
        connectedOk = pClient->connect(altAddr, true, false, true);
        lastErr     = pClient->getLastError();
        if (connectedOk) usedAddrType = altType;
      }
    }

    if (reqCancelConnect) {
      reqCancelConnect = false;
      closeClientInternal(BleConnState::DISCONNECTED);
      return false;
    }

    if (!connectedOk || !pClient || !pClient->isConnected()) {
      char errBuf[32];
      snprintf(errBuf, sizeof(errBuf), "CONN FAIL (rc=%d)", lastErr);
      Serial.printf("[BLE] %s\n", errBuf);
      closeClientInternal(BleConnState::DISCONNECTED);
      if (isManualOp) setConnectOpResult(ConnectOpState::FAILED, errBuf);
      return false;
    }

    // 3. Discover service 0xFFE0 & split write/notify 0xFFE1 characteristics
    NimBLERemoteService* pSvc = pClient->getService(JK_SVC_UUID);
    if (!pSvc) {
      Serial.println("[BLE] Service 0xFFE0 not found!");
      closeClientInternal(BleConnState::DISCONNECTED);
      if (isManualOp) setConnectOpResult(ConnectOpState::FAILED, "NO 0xFFE0 SVC");
      return false;
    }

    pWriteChar  = nullptr;
    pNotifyChar = nullptr;
    const auto& chars = pSvc->getCharacteristics(true);
    for (auto* ch : chars) {
      if (!ch) continue;
      if (ch->getUUID() != JK_CHR_UUID) continue;
      if (!pWriteChar && (ch->canWriteNoResponse() || ch->canWrite())) {
        pWriteChar = ch;
      }
      if (!pNotifyChar && (ch->canNotify() || ch->canIndicate())) {
        pNotifyChar = ch;
      }
    }
    if (!pNotifyChar) pNotifyChar = pWriteChar;
    if (!pWriteChar || !pNotifyChar) {
      Serial.println("[BLE] Char 0xFFE1 missing!");
      closeClientInternal(BleConnState::DISCONNECTED);
      if (isManualOp) setConnectOpResult(ConnectOpState::FAILED, "NO 0xFFE1 CHAR");
      return false;
    }

    if (!pClient || !pClient->isConnected() || bleLinkLost || reqCancelConnect) {
      Serial.println("[BLE] Link dropped before subscribe!");
      closeClientInternal(BleConnState::DISCONNECTED);
      if (isManualOp && !reqCancelConnect) setConnectOpResult(ConnectOpState::FAILED, "LINK DROPPED");
      reqCancelConnect = false;
      return false;
    }

    bool subOk = pNotifyChar->subscribe(
      true,
      [this](NimBLERemoteCharacteristic* c, uint8_t* data, size_t len, bool /*isNotify*/) {
        this->handleNotifyBytes(c, data, len);
      },
      true
    );
    if (!subOk || reqCancelConnect) {
      Serial.println("[BLE] Subscribe 0xFFE1 failed!");
      closeClientInternal(BleConnState::DISCONNECTED);
      if (isManualOp && !reqCancelConnect) setConnectOpResult(ConnectOpState::FAILED, "SUBSCRIBE FAIL");
      reqCancelConnect = false;
      return false;
    }

    connAtMs       = millis();
    lastPollMs     = connAtMs;
    lastRssiPollMs = connAtMs;
    gotDeviceInfo  = false;
    needCellInfoNow = false;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      lastValidRxMs = connAtMs;
      xSemaphoreGive(mutex);
    }

    // 4. Handshake: send 0x97 -> on 0x03 immediately send 0x96 -> wait for confirmed 0x02 telemetry
    vTaskDelay(pdMS_TO_TICKS(20));
    sendReadCmd(JK_CMD_DEVICE_INFO);

    uint32_t hsStart   = millis();
    uint32_t lastCellQ = 0;
    bool gotOnline     = false;

    while (safeElapsedMs(millis(), hsStart) < BLE_HANDSHAKE_TIMEOUT_MS) {
      if (!pClient || !pClient->isConnected() || bleLinkLost || reqCancelConnect || reqDisconnect) {
        break;
      }

      uint32_t elapsed = safeElapsedMs(millis(), hsStart);
      if (needCellInfoNow) {
        needCellInfoNow = false;
        lastCellQ = millis();
        sendReadCmd(JK_CMD_CELL_INFO);
      } else if (lastCellQ == 0 && elapsed >= 800u) {
        lastCellQ = millis();
        sendReadCmd(JK_CMD_CELL_INFO);
      } else if (lastCellQ > 0 && safeElapsedMs(millis(), lastCellQ) >= 1400u) {
        lastCellQ = millis();
        sendReadCmd(JK_CMD_CELL_INFO);
      }

      if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        // Ensure 0x03 variant detection finished (or 1.0s fallback elapsed) before accepting 0x02
        gotOnline = liveSnap.online && (gotDeviceInfo || elapsed >= 1000u);
        xSemaphoreGive(mutex);
      }
      if (gotOnline) break;
      vTaskDelay(pdMS_TO_TICKS(35));
    }

    if (reqCancelConnect || reqDisconnect) {
      reqCancelConnect = false;
      closeClientInternal(BleConnState::DISCONNECTED);
      return false;
    }

    if (!gotOnline) {
      Serial.println("[BLE] Handshake timeout: no valid 0x02 frame");
      closeClientInternal(BleConnState::DISCONNECTED);
      if (isManualOp) setConnectOpResult(ConnectOpState::FAILED, "NO BMS DATA");
      return false;
    }

    // Read initial live RSSI and record pinned connected device
    int liveRssi = pClient->getRssi();
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      if (liveRssi < 0 && liveRssi > -120) liveSnap.rssi = static_cast<int8_t>(liveRssi);
      else if (target.rssi < 0 && target.rssi > -120) liveSnap.rssi = target.rssi;

      connectedEntry          = target;
      connectedEntry.addrType = usedAddrType;
      connectedEntry.rssi     = liveSnap.rssi;
      connectedEntry.hasFfe0  = true;
      connectedEntry.valid    = true;
      xSemaphoreGive(mutex);
    }

    saveDeviceToNvs(target.mac, usedAddrType, target.name);
    Serial.printf("[BLE] Connected & live JK telemetry OK (%s, RSSI=%ddB, MTU=%u)\n",
                  target.mac, liveRssi, pClient->getMTU());
    if (isManualOp) setConnectOpResult(ConnectOpState::SUCCESS, nullptr);
    return true;
  }

  void bleLoop() {
    // Brief 250ms yield for initial backlight ramp, then run BLE in parallel with 2.30s Boot GIF!
    for (int i = 0; i < 5 && !reqConnectPending && !reqManualScan && !browseAllMode; ++i) {
      vTaskDelay(pdMS_TO_TICKS(50));
    }

    bool triedBootDirect = false;

    for (;;) {
      // 1. Explicit user disconnect request from Settings
      if (reqDisconnect) {
        reqDisconnect    = false;
        reqCancelConnect = false;
        // Preserve disconnected BMS in scanList if empty so user can tap it to reconnect immediately
        if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
          if (connectedEntry.valid && connectedEntry.mac[0] != '\0') {
            bool found = false;
            for (uint8_t i = 0; i < scanCount; ++i) {
              if (strcmp(scanList[i].mac, connectedEntry.mac) == 0) { found = true; break; }
            }
            if (!found && scanCount < MAX_SCAN_DEVICES) {
              scanList[scanCount++] = connectedEntry;
            }
          }
          xSemaphoreGive(mutex);
        }
        stopScanInternal();
        closeClientInternal(BleConnState::DISCONNECTED);
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }

      // 3. User tapped a JK device in Settings -> connect immediately!
      if (reqConnectPending) {
        BleDeviceEntry target;
        memset(&target, 0, sizeof(target));
        if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          target            = reqTarget;
          reqConnectPending = false;
          reqCancelConnect  = false;
          xSemaphoreGive(mutex);
        }
        if (target.valid && target.mac[0] != '\0') {
          connectToTarget(target, true, false);
        }
        vTaskDelay(pdMS_TO_TICKS(40));
        continue;
      }

      // 4. Manual one-shot SCAN button (from BLE SETTINGS)
      if (reqManualScan) {
        reqManualScan = false;
        bool alreadyConn = (pClient && pClient->isConnected() && !bleLinkLost);
        startOneShotScanInternal(BLE_ONESHOT_SCAN_MS, true, alreadyConn, false);
        vTaskDelay(pdMS_TO_TICKS(40));
        continue; // Never fall through with stale nowMs!
      }

      // 5. CONNECTED STATE -> zero scanning, 0x96 keep-alive, live RSSI & 12s watchdog
      if (pClient && pClient->isConnected() && !bleLinkLost) {
        if (needCellInfoNow) {
          needCellInfoNow = false;
          lastPollMs      = millis();
          sendReadCmd(JK_CMD_CELL_INFO);
        }

        uint32_t rxMs = 0;
        if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
          rxMs = lastValidRxMs;
          xSemaphoreGive(mutex);
        }
        uint32_t nowMs    = millis(); // Captured AFTER reading rxMs -> zero underflow!
        uint32_t silentMs = safeElapsedMs(nowMs, rxMs);

        if (silentMs >= BLE_STALE_TIMEOUT_MS) {
          Serial.printf("[BLE] Signal timeout (%lums) -> disconnected\n", static_cast<unsigned long>(silentMs));
          closeClientInternal(BleConnState::DISCONNECTED);
          if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            lastAutoScanEndMs = 0;
            xSemaphoreGive(mutex);
          }
          continue;
        }

        if (silentMs >= BLE_POLL_INTERVAL_MS && safeElapsedMs(nowMs, lastPollMs) >= BLE_POLL_INTERVAL_MS) {
          lastPollMs = nowMs;
          sendReadCmd(JK_CMD_CELL_INFO);
        }

        if (safeElapsedMs(nowMs, lastRssiPollMs) >= BLE_RSSI_POLL_MS) {
          lastRssiPollMs = nowMs;
          int rssi = pClient->getRssi();
          if (rssi < 0 && rssi > -120 && mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
            liveSnap.rssi = static_cast<int8_t>(rssi);
            if (connectedEntry.valid) connectedEntry.rssi = static_cast<int8_t>(rssi);
            xSemaphoreGive(mutex);
          }
        }

        vTaskDelay(pdMS_TO_TICKS(60));
        continue;
      }

      // 6. Unexpected disconnect cleanup
      if (bleLinkLost || pClient != nullptr) {
        if (bleLinkLost && lastDiscReason != 0) {
          Serial.printf("[BLE] Link lost (reason=%d)\n", lastDiscReason);
          lastDiscReason = 0;
        }
        closeClientInternal(BleConnState::DISCONNECTED);
        if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
          lastAutoScanEndMs = 0;
          xSemaphoreGive(mutex);
        }
      }

      // 7. DISCONNECTED STATE
      if (browseAllMode) {
        setConnState(isScanningNow ? BleConnState::SCANNING : BleConnState::DISCONNECTED, false);
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }

      char curSavedMac[18]  = "";
      char curSavedName[28] = "";
      uint8_t curSavedType  = BLE_ADDR_PUBLIC;
      uint32_t lastScanEnd  = 0;
      if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        strncpy(curSavedMac, savedMac, sizeof(curSavedMac) - 1);
        strncpy(curSavedName, savedName, sizeof(curSavedName) - 1);
        curSavedType = savedAddrType;
        lastScanEnd  = lastAutoScanEndMs;
        xSemaphoreGive(mutex);
      }

      if (curSavedMac[0] != '\0') {
        // 7a. Fast Boot Direct-Connect on first power-on (runs during 2.30s Boot GIF!)
        if (!triedBootDirect) {
          triedBootDirect = true;
          BleDeviceEntry direct;
          memset(&direct, 0, sizeof(direct));
          strncpy(direct.mac, curSavedMac, sizeof(direct.mac) - 1);
          strncpy(direct.name, curSavedName, sizeof(direct.name) - 1);
          direct.addrType   = curSavedType;
          direct.rssi       = -70;
          direct.hasRawAddr = false;
          direct.hasFfe0    = true;
          direct.valid      = true;
          if (connectToTarget(direct, false, true)) {
            continue;
          }
          // Fall through to fast scan if BMS wasn't immediately reachable
          if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            lastAutoScanEndMs = 0;
            xSemaphoreGive(mutex);
          }
          continue;
        }

        // 7b. Instant connect as soon as onDiscovered() / onResult() spots savedMac
        if (autoFoundSaved) {
          BleDeviceEntry found;
          memset(&found, 0, sizeof(found));
          if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
            found          = autoFoundEntry;
            autoFoundSaved = false;
            xSemaphoreGive(mutex);
          }
          if (found.valid) {
            connectToTarget(found, false, false);
            continue;
          }
        }

        // 7c. Periodic auto-reconnect scan (with allowDuplicates=true so missed SCAN_RSP never mutes BMS!)
        uint32_t nowMs = millis();
        if (!isScanningNow) {
          if (lastScanEnd == 0 || safeElapsedMs(nowMs, lastScanEnd) >= BLE_AUTO_SCAN_PAUSE_MS) {
            setConnState(BleConnState::SCANNING, false);
            startOneShotScanInternal(BLE_AUTO_SCAN_MS, false, false, true);
          } else {
            setConnState(BleConnState::SCANNING, false);
          }
        } else {
          setConnState(BleConnState::SCANNING, false);
        }
      } else {
        setConnState(BleConnState::DISCONNECTED, false);
      }

      vTaskDelay(pdMS_TO_TICKS(40));
    }
  }
};
