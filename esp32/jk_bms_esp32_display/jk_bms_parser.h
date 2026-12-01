#pragma once
#include <Arduino.h>
#include <math.h>
#include "jk_bms_types.h"

// Strictly READ-ONLY JK BMS BLE Protocol (verified against jk-bms-readonly Jk02Parser.kt)
static constexpr uint8_t JK_CMD_CELL_INFO   = 0x96;
static constexpr uint8_t JK_CMD_DEVICE_INFO = 0x97;
static constexpr size_t  JK_FRAME_SIZE      = 300;
static constexpr size_t  JK_MAX_BUF_SIZE    = 1024; // Holds >3 full frames / multiple 244B MTU=247 notifications without overflow

inline uint8_t jkCrc8(const uint8_t* data, size_t len) {
  uint32_t sum = 0;
  for (size_t i = 0; i < len; ++i) sum += data[i];
  return static_cast<uint8_t>(sum & 0xFFu);
}

// Strictly Read-Only command builder: blocks any command other than 0x96 / 0x97
inline bool jkBuildReadFrame(uint8_t cmd, uint8_t seq, uint8_t out20[20]) {
  if (cmd != JK_CMD_CELL_INFO && cmd != JK_CMD_DEVICE_INFO) return false;
  memset(out20, 0, 20);
  out20[0]  = 0xAA;
  out20[1]  = 0x55;
  out20[2]  = 0x90;
  out20[3]  = 0xEB;
  out20[4]  = cmd;
  out20[16] = seq;
  out20[19] = jkCrc8(out20, 19);
  return true;
}

inline uint16_t rdU16LE(const uint8_t* d, size_t o) {
  return static_cast<uint16_t>(d[o]) | (static_cast<uint16_t>(d[o + 1]) << 8);
}
inline int16_t rdI16LE(const uint8_t* d, size_t o) {
  return static_cast<int16_t>(rdU16LE(d, o));
}
inline uint32_t rdU32LE(const uint8_t* d, size_t o) {
  return static_cast<uint32_t>(d[o]) |
         (static_cast<uint32_t>(d[o + 1]) << 8) |
         (static_cast<uint32_t>(d[o + 2]) << 16) |
         (static_cast<uint32_t>(d[o + 3]) << 24);
}
inline int32_t rdI32LE(const uint8_t* d, size_t o) {
  return static_cast<int32_t>(rdU32LE(d, o));
}

inline void rdCString(const uint8_t* d, size_t o, size_t maxLen, char* dst, size_t dstSize) {
  if (!dst || dstSize == 0) return;
  size_t out = 0;
  for (size_t i = 0; i < maxLen && (o + i) < JK_FRAME_SIZE && out + 1 < dstSize; ++i) {
    uint8_t c = d[o + i];
    if (c == 0) break;
    if (c >= 0x20 && c <= 0x7E) dst[out++] = static_cast<char>(c);
  }
  while (out > 0 && dst[out - 1] == ' ') out--;
  dst[out] = '\0';
}

inline int extractLeadingMajorInt(const char* s) {
  if (!s) return -1;
  while (*s && (*s < '0' || *s > '9')) s++;
  if (!*s) return -1;
  int val = 0;
  while (*s >= '0' && *s <= '9') {
    val = val * 10 + (*s - '0');
    s++;
  }
  return val;
}

inline bool sanitizeJkTemp(int16_t rawDeciC, float& outC) {
  float c = rawDeciC * 0.1f;
  if (!isfinite(c) || c <= -100.0f || c >= 200.0f) return false;
  outC = c;
  return true;
}

inline uint8_t countBits32(uint32_t v) {
  uint8_t c = 0;
  while (v) { c += (v & 1u); v >>= 1; }
  return c;
}

// Parse validated 300-byte JK frame (types 0x01, 0x02, 0x03) into BmsSnapshot
inline bool jkParseFrame300(const uint8_t* frame, size_t len, BmsSnapshot& snap, uint32_t nowMs) {
  if (!frame || len < JK_FRAME_SIZE) return false;
  if (frame[0] != 0x55 || frame[1] != 0xAA || frame[2] != 0xEB || frame[3] != 0x90) return false;
  if (jkCrc8(frame, JK_FRAME_SIZE - 1) != frame[JK_FRAME_SIZE - 1]) return false;

  const uint8_t ftype = frame[4];

  if (ftype == 0x03) {
    char hw[12], sw[12], devName[24];
    rdCString(frame, 22, 8, hw, sizeof(hw));
    rdCString(frame, 30, 8, sw, sizeof(sw));
    rdCString(frame, 46, 16, devName, sizeof(devName));

    int maj = extractLeadingMajorInt(hw);
    if (maj < 0) maj = extractLeadingMajorInt(sw);
    if (maj >= 0 && maj <= 10) snap.variant = JkVariant::JK02_24S;
    else snap.variant = JkVariant::JK02_32S;
    snap.deviceInfoValid = true;

    // Only adopt 0x03 devName if we don't already have a real BLE advertisement name
    if (devName[0] != '\0' && isBmsNameGeneric(snap.bmsName)) {
      sanitizeAsciiName(devName, snap.bmsName, sizeof(snap.bmsName));
    }
    return true;
  }

  if (ftype == 0x01) {
    float maxDsg = rdU32LE(frame, 62) * 0.001f;
    float nomAh  = rdU32LE(frame, 130) * 0.001f;
    if (isfinite(maxDsg) && maxDsg >= 5.0f && maxDsg <= 500.0f) snap.maxDsgA = maxDsg;
    if (isfinite(nomAh)  && nomAh  >= 1.0f && nomAh  <= 2000.0f) snap.nomAh  = nomAh;
    return true;
  }

  if (ftype == 0x02) {
    const bool is32s       = (snap.variant == JkVariant::JK02_32S);
    const size_t maxCells  = is32s ? 32 : 24;
    const size_t cellOff   = is32s ? 16 : 0;
    const size_t tailOff   = cellOff * 2;

    const uint32_t mask = rdU32LE(frame, 54 + cellOff);
    snap.cellMask = mask;

    float minV = 99.0f;
    float maxV = 0.0f;
    uint8_t minIdx = 1, maxIdx = 1, activeCnt = 0;

    for (size_t i = 0; i < 32; ++i) {
      snap.cells[i] = 0.0f;
      if (i >= maxCells) continue;
      float v = rdU16LE(frame, 6 + i * 2) * 0.001f;
      bool en = (mask != 0) ? (((mask >> i) & 1u) != 0u) : (v > 0.5f);
      if (en && v > 0.5f && v < 5.5f) {
        snap.cells[i] = v;
        activeCnt++;
        if (v < minV) { minV = v; minIdx = static_cast<uint8_t>(i + 1); }
        if (v > maxV) { maxV = v; maxIdx = static_cast<uint8_t>(i + 1); }
      }
    }

    if (activeCnt == 0) { minV = 0.0f; maxV = 0.0f; }

    snap.activeCells = activeCnt;
    snap.minCellV    = minV;
    snap.maxCellV    = maxV;
    snap.minCellIdx  = minIdx;
    snap.maxCellIdx  = maxIdx;
    snap.deltaV      = (maxV >= minV) ? (maxV - minV) : 0.0f;

    float totalV = rdU32LE(frame, 118 + tailOff) * 0.001f;
    float curA   = rdI32LE(frame, 126 + tailOff) * 0.001f;
    if (!isfinite(totalV) || totalV < 0.0f || totalV > 200.0f) totalV = 0.0f;
    if (!isfinite(curA)   || curA < -500.0f || curA > 500.0f) curA = 0.0f;

    snap.totalV   = totalV;
    snap.currentA = curA;
    snap.powerW   = totalV * curA;

    float t1Val = 0.0f, t2Val = 0.0f, mosVal = 0.0f;
    snap.t1Valid  = sanitizeJkTemp(rdI16LE(frame, 130 + tailOff), t1Val);
    snap.t1Temp   = snap.t1Valid ? t1Val : 0.0f;

    snap.t2Valid  = sanitizeJkTemp(rdI16LE(frame, 132 + tailOff), t2Val);
    snap.t2Temp   = snap.t2Valid ? t2Val : 0.0f;

    // Never fallback T1/T2 to T5 (T5 mirrors MOSFET on JK-BD6A24S6PD)
    const size_t mosOff = is32s ? (112 + tailOff) : (134 + tailOff);
    snap.mosValid = sanitizeJkTemp(rdI16LE(frame, mosOff), mosVal);
    snap.mosTemp  = snap.mosValid ? mosVal : 0.0f;

    uint8_t soc = frame[141 + tailOff];
    snap.soc    = (soc > 100) ? 100 : soc;

    float remAh = rdU32LE(frame, 142 + tailOff) * 0.001f;
    float nomAh = rdU32LE(frame, 146 + tailOff) * 0.001f;
    if (isfinite(remAh) && remAh >= 0.0f && remAh <= 2000.0f) snap.remAh = remAh;
    if (isfinite(nomAh) && nomAh >= 1.0f && nomAh <= 2000.0f) snap.nomAh = nomAh;

    uint32_t errMask = is32s ? rdU32LE(frame, 134 + tailOff) : static_cast<uint32_t>(rdU16LE(frame, 136 + tailOff));
    snap.rawErrorMask = errMask;

    // Mask non-fault bits: bit 4 (BATTERY_FULLY_CHARGED), bit 19 (MODIFY_PASSWORD_IN_TIME),
    // and bit 22 (NTC anomaly) when external NTC probe T1 or T2 is unplugged
    uint32_t filt = errMask & ~((1u << 4) | (1u << 19));
    if (!snap.t1Valid || !snap.t2Valid) filt &= ~(1u << 22);
    snap.filteredErrorMask = filt;
    snap.errCount          = countBits32(filt);

    snap.online   = true;
    snap.bleState = BleConnState::CONNECTED;
    snap.lastRxMs = nowMs;
    return true;
  }

  return false;
}
