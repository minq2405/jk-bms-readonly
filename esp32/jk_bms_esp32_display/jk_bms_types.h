#pragma once
#include <Arduino.h>

enum class BleConnState : uint8_t {
  DISCONNECTED = 0,
  SCANNING     = 1,
  CONNECTING   = 2,
  CONNECTED    = 3
};

enum class ScreenMode : uint8_t {
  BOOT      = 0,
  DASHBOARD = 1,
  CELLS     = 2,
  SETTINGS  = 3
};

enum class JkVariant : uint8_t {
  JK02_32S = 0,
  JK02_24S = 1
};

enum class BacklightMode : uint8_t {
  HIGH_100 = 0, // Default 100% brightness
  MED_60   = 1,
  LOW_25   = 2,
  AUTO     = 3
};

static constexpr uint8_t MAX_SCAN_DEVICES = 4;

struct BleDeviceEntry {
  char    mac[18];
  char    name[28];
  int8_t  rssi;
  uint8_t addrType;
  uint8_t addrVal[6]; // Exact NimBLE ble_addr_t.val bytes as scanned (no round-trip error!)
  bool    hasRawAddr;
  bool    hasFfe0;
  bool    valid;
};

struct BmsSnapshot {
  bool         online;
  bool         deviceInfoValid;
  BleConnState bleState;
  JkVariant    variant;
  char         bmsName[28];
  int8_t       rssi;

  uint8_t      soc;
  float        totalV;
  float        currentA;
  float        powerW;
  float        maxDsgA;
  float        deltaV;
  float        minCellV;
  float        maxCellV;
  uint8_t      minCellIdx; // 1-based
  uint8_t      maxCellIdx; // 1-based
  uint8_t      activeCells;
  float        cells[32];
  uint32_t     cellMask;

  bool         mosValid;
  float        mosTemp;
  bool         t1Valid;
  float        t1Temp;
  bool         t2Valid;
  float        t2Temp;
  float        remAh;
  float        nomAh;

  uint32_t     rawErrorMask;
  uint32_t     filteredErrorMask;
  uint8_t      errCount;
  uint32_t     lastRxMs;
};

inline void resetTelemetryFields(BmsSnapshot& s) {
  s.online            = false;
  s.deviceInfoValid   = false;
  s.variant           = JkVariant::JK02_32S;
  s.rssi              = -99;
  s.soc               = 0;
  s.totalV            = 0.0f;
  s.currentA          = 0.0f;
  s.powerW            = 0.0f;
  s.maxDsgA           = 60.0f;
  s.deltaV            = 0.0f;
  s.minCellV          = 0.0f;
  s.maxCellV          = 0.0f;
  s.minCellIdx        = 1;
  s.maxCellIdx        = 1;
  s.activeCells       = 0;
  memset(s.cells, 0, sizeof(s.cells));
  s.cellMask          = 0;
  s.mosValid          = false;
  s.mosTemp           = 0.0f;
  s.t1Valid           = false;
  s.t1Temp            = 0.0f;
  s.t2Valid           = false;
  s.t2Temp            = 0.0f;
  s.remAh             = 0.0f;
  s.nomAh             = 45.0f;
  s.rawErrorMask      = 0;
  s.filteredErrorMask = 0;
  s.errCount          = 0;
  s.lastRxMs          = 0;
}

inline void initDefaultSnapshot(BmsSnapshot& s) {
  memset(&s, 0, sizeof(s));
  s.bleState = BleConnState::DISCONNECTED;
  strncpy(s.bmsName, "JK-BMS", sizeof(s.bmsName) - 1);
  resetTelemetryFields(s);
}

inline bool isBmsNameGeneric(const char* name) {
  if (!name || name[0] == '\0') return true;
  if (strcmp(name, "JK-BMS") == 0) return true;
  // Detect raw MAC string "AA:BB:CC:DD:EE:FF"
  if (strlen(name) == 17 && name[2] == ':' && name[5] == ':' && name[8] == ':' && name[11] == ':' && name[14] == ':') {
    return true;
  }
  return false;
}

inline void sanitizeAsciiName(const char* src, char* dst, size_t dstSize) {
  if (!dst || dstSize == 0) return;
  size_t out = 0;
  if (src) {
    for (size_t i = 0; src[i] != '\0' && out + 1 < dstSize; ++i) {
      uint8_t c = static_cast<uint8_t>(src[i]);
      if (c >= 0x20 && c <= 0x7E) {
        dst[out++] = static_cast<char>(c);
      }
    }
  }
  while (out > 0 && dst[out - 1] == ' ') out--;
  dst[out] = '\0';
  if (out == 0 && dstSize >= 7) {
    strcpy(dst, "JK-BMS");
  }
}
