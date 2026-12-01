/*
 * JK BMS Read-Only Display Firmware for ESP32-2432S024R (CYD 2.4" 320x240 ST7789 + XPT2046)
 *
 * v1.1.0 Hardened, Fast-Connect & UX-Optimized Build:
 *   - Strictly READ-ONLY JK BMS (0x97 Device Info & 0x96 Cell Info only)
 *   - Parallel Boot Direct-Connect via NVS savedMac + savedAddrType (live data ready as Boot GIF ends)
 *   - Hardened BLE stack: 1024B CRC8-first RX reassembler (zero MTU=247 loss), 15-30ms conn interval,
 *     5.0s supervision timeout, live RSSI poll, instant Cancel/Disconnect, pinned connected BMS in Settings
 *   - Hardware T_IRQ (GPIO 36) touch interrupt (zero idle SPI2 contention, 40Hz touch response) + NVS tcal load
 *   - Split-hash fast SDF SOC Ring (zero atan2f, ~95% less CPU during rides) + seamless HUD GIF loop
 *   - Enhanced UX: T1->T2 temp fallback, full-height pure Cells screen (up to 32S), LOCK pill beside version,
 *     BMS error counter icon on Row 5, default 100% brightness (with 60%/25%/AUTO toggle in Settings)
 */

#include <Arduino.h>
#include <AnimatedGIF.h>
#include <Preferences.h>
#include <math.h>
#include "board_lgfx.h"
#include "jk_bms_types.h"
#include "jk_bms_parser.h"
#include "jk_ble_task.h"
#include "ui_icons.h"
#include "smooth_fonts.h"
#include "boot_gif_data.h"
#include "hud_gif_data.h"

// ==================== GLOBAL OBJECTS ====================
LGFX_CYD24R        tft;
JkBleController    bleCtrl;
AnimatedGIF        gif;

LGFX_Sprite        sprHeader(&tft);
LGFX_Sprite        sprRing(&tft);
LGFX_Sprite        sprGif(&tft);
LGFX_Sprite        sprRow(&tft);

// Shared 8-bit anti-aliased VLW smooth fonts (loaded once in setup(), ~2.5 KB total RAM)
lgfx::PointerWrapper g_pwSoc32, g_pwNum22, g_pwNum17, g_pwUi12;
lgfx::VLWfont        g_fSoc32,  g_fNum22,  g_fNum17,  g_fUi12;
bool                 g_fontsOk   = false;
bool                 g_spritesOk = false;

// ==================== COLOR PALETTE (RGB565) ====================
static constexpr uint16_t C_BG       = 0x0000; // #000000
static constexpr uint16_t C_DIV      = 0x1947; // #1f2937
static constexpr uint16_t C_TRACK    = 0x1906; // #1a2230
static constexpr uint16_t C_WHITE    = 0xFFFF; // #ffffff
static constexpr uint16_t C_TEXT     = 0xE73C; // #e2e8f0
static constexpr uint16_t C_ICON     = 0xE73D; // #e5e7eb
static constexpr uint16_t C_ICON_DIM = 0x528B; // #52525b
static constexpr uint16_t C_MUTED    = 0x9517; // #94a3b8
static constexpr uint16_t C_DIM      = 0x63AC; // #64748b
static constexpr uint16_t C_DARK     = 0x428D; // #475569
static constexpr uint16_t C_GREEN    = 0x262B; // #22c55e
static constexpr uint16_t C_LGREEN   = 0x4EE0; // #4ade80
static constexpr uint16_t C_HALO_G   = 0x0B24; // soft dark green halo
static constexpr uint16_t C_HALO_R   = 0x4882; // soft dark red halo
static constexpr uint16_t C_HALO_C   = 0x0A90; // soft dark cyan halo
static constexpr uint16_t C_CYAN     = 0x269D; // #22d3ee
static constexpr uint16_t C_SKY      = 0x3DF0; // #38bdf8
static constexpr uint16_t C_PURPLE   = 0xC43F; // #c084fc
static constexpr uint16_t C_ORANGE   = 0xFC87; // #fb923c
static constexpr uint16_t C_YELLOW   = 0xFE62; // #facc15
static constexpr uint16_t C_AMBER    = 0xF4E1; // #f59e0b
static constexpr uint16_t C_RED      = 0xEA28; // #ef4444
static constexpr uint16_t C_LOCK_BG  = 0x4041; // #450a0a
static constexpr uint16_t C_LOCK_FG  = 0xFD34; // #fca5a5
static constexpr uint16_t C_CARD_BG  = 0x0883; // #0b111e
static constexpr uint16_t C_CARD_OK  = 0x0162; // #052e16
static constexpr uint16_t C_CARD_MIN = 0x0189; // #082f49
static constexpr uint16_t C_BTN_BG   = 0x08A5; // #0f172a
static constexpr uint16_t C_BORDER   = 0x320A; // #334155
static constexpr uint16_t C_BLUE_BD  = 0x1A7B; // #1d4ed8

// ==================== UI STATE ====================
#define FW_VERSION "v1.1.0"
static constexpr uint32_t BOOT_CUTOFF_MS       = 2300u; // 2.30s exact impact -> HUD
static constexpr uint32_t SOC_SWEEP_MS         = 480u;
static constexpr uint32_t TOUCH_POLL_MS        = 25u;   // 40 Hz snappy touch (0 SPI2 traffic when T_IRQ HIGH!)
static constexpr uint32_t TOUCH_POLL_BOOT_MS   = 80u;
static constexpr uint32_t LDR_POLL_MS          = 350u;

ScreenMode   g_screen          = ScreenMode::BOOT;
bool         g_touchLocked     = true; // Default LOCKED on boot (press BOOT button to unlock)
uint8_t      g_ringSubMode     = 0; // 0: A/IDLE/CHG, 1: Energy (kWh/Wh), 2: RSSI (dBm)
uint8_t      g_cellsPage       = 0; // 0: Cells 1..24, 1: Cells 25..32 (for >24S packs)
uint32_t     g_tripStartMs     = 0;
uint32_t     g_bootStartMs     = 0;
uint32_t     g_sweepStartMs    = 0;
bool         g_bootGifOpen     = false;
bool         g_hudGifOpen      = false;
uint32_t     g_nextGifFrameMs  = 0;
uint32_t     g_lastUiCheckMs   = 0;
uint32_t     g_lastSubDrawMs   = 0;
uint32_t     g_lastTouchPollMs = 0;
uint32_t     g_lastTouchTapMs  = 0;
bool         g_touchWasDown    = false;

// Dirty-check signatures (avoids redundant SPI pushes & eliminates sub-screen flicker!)
uint32_t     g_hashHeader         = 0xFFFFFFFFu;
uint32_t     g_hashRingArc        = 0xFFFFFFFFu;
uint32_t     g_hashRingCenter     = 0xFFFFFFFFu;
uint32_t     g_hashRow[5]         = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
uint32_t     g_hashSubDot         = 0xFFFFFFFFu;
uint32_t     g_hashCellsHeader    = 0xFFFFFFFFu;
uint32_t     g_hashCellCard[24];
uint32_t     g_hashSettingsBanner = 0xFFFFFFFFu;
uint32_t     g_hashSettingsCard[3]= {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
uint32_t     g_hashSettingsBtns   = 0xFFFFFFFFu;

// BOOT button debounce & short/long press tracking
bool         g_bootBtnDown     = false;
bool         g_bootLongHandled = false;
uint32_t     g_bootBtnDownMs   = 0;

// Backlight brightness (defaults to 100% = 255)
int          g_ldrFiltered     = 1200;
uint8_t      g_curBrightness   = 255;
uint8_t      g_targetBright    = 255;
uint32_t     g_lastLdrMs       = 0;

BmsSnapshot    g_uiSnap;
BleDeviceEntry g_uiScanList[MAX_SCAN_DEVICES];
uint8_t        g_uiScanCount   = 0;
char           g_uiConnMac[18] = "";

// Static line buffer for AnimatedGIF callbacks (big-endian RGB565 ready for swap565_t)
static uint16_t g_gifLineBuf[320];

// ==================== TIME, BLEND & HASH HELPERS ====================
inline bool timeReached(uint32_t nowMs, uint32_t targetMs) {
  return static_cast<int32_t>(nowMs - targetMs) >= 0;
}

inline uint32_t safeElapsedMs(uint32_t nowMs, uint32_t pastMs) {
  int32_t diff = static_cast<int32_t>(nowMs - pastMs);
  return (diff > 0) ? static_cast<uint32_t>(diff) : 0u;
}

inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a) {
  if (a >= 250) return fg;
  if (a <= 5)   return bg;
  uint32_t fg_r = (fg >> 11) & 0x1Fu, fg_g = (fg >> 5) & 0x3Fu, fg_b = fg & 0x1Fu;
  uint32_t bg_r = (bg >> 11) & 0x1Fu, bg_g = (bg >> 5) & 0x3Fu, bg_b = bg & 0x1Fu;
  uint32_t inv  = 255u - a;
  uint32_t r    = (fg_r * a + bg_r * inv + 127u) / 255u;
  uint32_t g    = (fg_g * a + bg_g * inv + 127u) / 255u;
  uint32_t b    = (fg_b * a + bg_b * inv + 127u) / 255u;
  return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

inline uint32_t fnv1a(const void* data, size_t len, uint32_t h = 2166136261u) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    h ^= p[i];
    h *= 16777619u;
  }
  return h;
}

void invalidateAllDashboardDirty() {
  g_hashHeader     = 0xFFFFFFFFu;
  g_hashRingArc    = 0xFFFFFFFFu;
  g_hashRingCenter = 0xFFFFFFFFu;
  for (int i = 0; i < 5; ++i) g_hashRow[i] = 0xFFFFFFFFu;
}

void invalidateCellsDirty() {
  g_hashSubDot      = 0xFFFFFFFFu;
  g_hashCellsHeader = 0xFFFFFFFFu;
  for (int i = 0; i < 24; ++i) g_hashCellCard[i] = 0xFFFFFFFFu;
}

void invalidateSettingsDirty() {
  g_hashSubDot         = 0xFFFFFFFFu;
  g_hashSettingsBanner = 0xFFFFFFFFu;
  g_hashSettingsBtns   = 0xFFFFFFFFu;
  for (int i = 0; i < 3; ++i) g_hashSettingsCard[i] = 0xFFFFFFFFu;
}

// ==================== GIF DRAW CALLBACKS (BIG-ENDIAN RGB565 = TRUE COLOR!) ====================
void bootGifDraw320(GIFDRAW* pDraw) {
  if (!pDraw || !pDraw->pPixels || !pDraw->pPalette) return;
  int y = pDraw->iY + pDraw->y;
  if (y < 0 || y >= 240) return;
  int w = pDraw->iWidth;
  if (w <= 0) return;
  if (pDraw->iX + w > 320) w = 320 - pDraw->iX;
  if (w <= 0) return;

  uint8_t*  s   = pDraw->pPixels;
  uint16_t* pal = pDraw->pPalette; // Already big-endian RGB565 (GIF_PALETTE_RGB565_BE)

  if (pDraw->ucHasTransparency) {
    uint8_t trans = pDraw->ucTransparent;
    int x = 0;
    while (x < w) {
      while (x < w && s[x] == trans) x++;
      int runStart = x;
      int runLen   = 0;
      while (x < w && s[x] != trans && runLen < 320) {
        g_gifLineBuf[runLen++] = pal[s[x++]];
      }
      if (runLen > 0) {
        tft.pushImage(pDraw->iX + runStart, y, runLen, 1, g_gifLineBuf);
      }
    }
  } else {
    for (int x = 0; x < w; ++x) g_gifLineBuf[x] = pal[s[x]];
    tft.pushImage(pDraw->iX, y, w, 1, g_gifLineBuf);
  }
}

void hudGifDraw(GIFDRAW* pDraw) {
  if (!pDraw || !pDraw->pPixels || !pDraw->pPalette || !g_spritesOk) return;
  int y = pDraw->iY + pDraw->y;
  if (y < 0 || y >= 64) return;
  int w = pDraw->iWidth;
  if (w <= 0) return;
  if (pDraw->iX + w > 116) w = 116 - pDraw->iX;
  if (w <= 0) return;

  uint8_t*  s   = pDraw->pPixels;
  uint16_t* pal = pDraw->pPalette;

  if (pDraw->ucHasTransparency) {
    uint8_t trans = pDraw->ucTransparent;
    int x = 0;
    while (x < w) {
      while (x < w && s[x] == trans) x++;
      int runStart = x;
      int runLen   = 0;
      while (x < w && s[x] != trans && runLen < 116) {
        g_gifLineBuf[runLen++] = pal[s[x++]];
      }
      if (runLen > 0) {
        sprGif.pushImage(pDraw->iX + runStart, y, runLen, 1, g_gifLineBuf);
      }
    }
  } else {
    for (int x = 0; x < w; ++x) g_gifLineBuf[x] = pal[s[x]];
    sprGif.pushImage(pDraw->iX, y, w, 1, g_gifLineBuf);
  }
}

void maskGifRoundedCorners() {
  static const uint8_t cut[6] = {5, 3, 2, 1, 1, 0};
  for (int row = 0; row < 6; ++row) {
    int c = cut[row];
    if (c <= 0) continue;
    sprGif.drawFastHLine(0, row, c, C_BG);
    sprGif.drawFastHLine(116 - c, row, c, C_BG);
    sprGif.drawFastHLine(0, 63 - row, c, C_BG);
    sprGif.drawFastHLine(116 - c, 63 - row, c, C_BG);
  }
}

// ==================== COLOR & FORMAT HELPERS ====================
uint16_t getCurrentColor(bool online, float cur, float maxDsg) {
  if (!online) return C_DIM;
  if (cur >= 0.1f) return C_GREEN;
  if (cur > -0.1f) return C_CYAN;
  float ratio = fabsf(cur) / fmaxf(1.0f, maxDsg);
  if (ratio < 0.50f) return C_CYAN;
  if (ratio < 0.80f) return C_YELLOW;
  if (ratio < 0.95f) return C_ORANGE;
  return C_RED;
}

uint16_t getSocColor(bool online, uint8_t soc, bool isChg) {
  if (!online) return C_DARK;
  if (isChg) return C_LGREEN;
  if (soc <= 20) return C_RED;
  if (soc <= 40) return C_AMBER;
  return C_GREEN;
}

void formatCurrentA(float cur, char* out, size_t sz) {
  float v = (fabsf(cur) < 0.05f) ? 0.0f : cur;
  snprintf(out, sz, "%.1f", v); // Positive charge shows no leading '+'; discharge keeps '-'
}

void formatTripHMS(uint32_t nowMs, char* out, size_t sz) {
  uint32_t sec = (safeElapsedMs(nowMs, g_tripStartMs) / 1000u) % 86400u;
  uint32_t h = sec / 3600u;
  uint32_t m = (sec % 3600u) / 60u;
  uint32_t s = sec % 60u;
  snprintf(out, sz, "%02lu:%02lu:%02lu", static_cast<unsigned long>(h),
           static_cast<unsigned long>(m), static_cast<unsigned long>(s));
}

void drawTruncatedAscii(lgfx::LovyanGFX& g, const char* raw, int x, int y, int maxW) {
  char buf[44];
  sanitizeAsciiName(raw, buf, sizeof(buf));
  if (g.textWidth(buf) <= maxW) {
    g.drawString(buf, x, y);
    return;
  }
  size_t len = strlen(buf);
  while (len > 1) {
    len--;
    buf[len] = '\0';
    char tmp[48];
    snprintf(tmp, sizeof(tmp), "%s...", buf);
    if (g.textWidth(tmp) <= maxW) {
      g.drawString(tmp, x, y);
      return;
    }
  }
  g.drawString("...", x, y);
}

// ==================== ANTI-ALIASED VECTOR & ICON HELPERS ====================
void drawBleHaloDot(lgfx::LovyanGFX& g, int cx, int cy, BleConnState st, uint32_t nowMs) {
  if (st == BleConnState::CONNECTED) {
    g.fillSmoothCircle(cx, cy, 6, C_HALO_G);
    g.fillSmoothCircle(cx, cy, 4, C_GREEN);
  } else if (st == BleConnState::CONNECTING) {
    bool on = ((nowMs / 260u) & 1u) == 0u;
    if (on) {
      g.fillSmoothCircle(cx, cy, 6, C_HALO_C);
      g.fillSmoothCircle(cx, cy, 4, C_CYAN);
    } else {
      g.fillSmoothCircle(cx, cy, 4, C_CARD_MIN);
    }
  } else {
    uint32_t period = (st == BleConnState::DISCONNECTED) ? 650u : 350u;
    bool on = ((nowMs / period) & 1u) == 0u;
    if (on) {
      g.fillSmoothCircle(cx, cy, 6, C_HALO_R);
      g.fillSmoothCircle(cx, cy, 4, (st == BleConnState::SCANNING) ? C_YELLOW : C_RED);
    } else {
      g.fillSmoothCircle(cx, cy, 4, 0x2081);
    }
  }
}

void drawLockPill(lgfx::LovyanGFX& g, int x, int y) {
  g.fillSmoothRoundRect(x, y, 38, 14, 3, C_LOCK_BG);
  g.drawRoundRect(x, y, 38, 14, 3, C_RED);
  g.setFont(&fonts::Font0);
  g.setTextColor(C_LOCK_FG, C_LOCK_BG);
  g.setTextDatum(lgfx::middle_center);
  g.drawString("LOCK", x + 19, y + 7);
}

void drawCellsGridIcon(lgfx::LovyanGFX& g, int cx, int cy, uint16_t col) {
  const int sz = 5;
  const int gap = 2;
  int x0 = cx - sz - gap / 2;
  int y0 = cy - sz - gap / 2;
  int x1 = cx + gap / 2;
  int y1 = cy + gap / 2;
  g.drawRoundRect(x0, y0, sz, sz, 1, col);
  g.drawRoundRect(x1, y0, sz, sz, 1, col);
  g.drawRoundRect(x0, y1, sz, sz, 1, col);
  g.drawRoundRect(x1, y1, sz, sz, 1, col);
}

void drawGearAA(lgfx::LovyanGFX& g, int cx, int cy, uint16_t col, uint16_t bg) {
  int ox = cx - (GEAR_AA_W / 2);
  int oy = cy - (GEAR_AA_H / 2);
  for (int y = 0; y < GEAR_AA_H; ++y) {
    for (int x = 0; x < GEAR_AA_W; ++x) {
      uint8_t a = pgm_read_byte(&GEAR_AA_ALPHA[y * GEAR_AA_W + x]);
      if (a > 8) {
        g.drawPixel(ox + x, oy + y, blend565(col, bg, a));
      }
    }
  }
}

void drawMiniArrowVec(lgfx::LovyanGFX& g, int x, int y, bool up, uint16_t col) {
  if (up) {
    g.fillTriangle(x + 3, y, x, y + 5, x + 6, y + 5, col);
    g.fillRect(x + 2, y + 5, 3, 4, col);
  } else {
    g.fillRect(x + 2, y, 3, 4, col);
    g.fillTriangle(x, y + 4, x + 6, y + 4, x + 3, y + 9, col);
  }
}

void drawClockIconVec(lgfx::LovyanGFX& g, int cx, int cy, uint16_t col) {
  g.fillSmoothCircle(cx, cy, 5, col);
  g.fillSmoothCircle(cx, cy, 4, C_BG);
  g.drawSmoothLine(cx, cy - 3, cx, cy, col);
  g.drawSmoothLine(cx, cy, cx + 2, cy + 1, col);
}

void drawWarningTriVec(lgfx::LovyanGFX& g, int x, int y, uint8_t errCount) {
  if (errCount == 0) return;
  g.fillTriangle(x + 7, y, x + 14, y + 12, x, y + 12, C_RED);
  g.fillRect(x + 6, y + 4, 2, 4, C_BG);
  g.fillRect(x + 6, y + 9, 2, 2, C_BG);
  if (errCount >= 2) {
    char num[4];
    snprintf(num, sizeof(num), "%u", errCount > 9 ? 9 : errCount);
    g.setFont(&g_fUi12);
    g.setTextColor(C_RED, C_BG);
    g.setTextDatum(lgfx::middle_left);
    g.drawString(num, x + 17, y + 6);
  }
}

// Fast Retina-smooth SDF Anti-Aliased SOC Ring:
// - ZERO atan2f() calls (exact half-plane + cross-product test)
// - Bounding-radius skip eliminates ~97% of cap sqrtf() calls
// - Direct swap565_t buffer writes (no per-pixel virtual dispatch!)
void drawSmoothRingSDF(LGFX_Sprite& spr, float sweepPct, uint16_t trackCol, uint16_t fgCol) {
  uint16_t* buf = static_cast<uint16_t*>(spr.getBuffer());
  if (!buf) return;

  const float cx    = 59.5f;
  const float cy    = 59.5f;
  const float rMid  = 52.0f;
  const float halfW = 5.0f; // thickness = 10px (outer 57, inner 47)
  const bool  hasArc  = (sweepPct >= 0.4f);
  const bool  fullArc = (sweepPct >= 99.6f);
  const float endRad  = (sweepPct / 100.0f) * 6.2831853f; // clockwise from 12 o'clock
  const float endSin  = sinf(endRad);
  const float endCos  = cosf(endRad);
  const bool  pastHalf = (endRad > 3.14159265f);

  const float cap0x = cx;
  const float cap0y = cy - rMid;
  const float cap1x = cx + rMid * endSin;
  const float cap1y = cy - rMid * endCos;

  const float rOuterBoundSq = (rMid + halfW + 1.5f) * (rMid + halfW + 1.5f);
  const float rInnerBoundSq = (rMid - halfW - 1.5f) * (rMid - halfW - 1.5f);
  const float capBoundSq    = (halfW + 1.5f) * (halfW + 1.5f);

  for (int y = 0; y < 120; ++y) {
    float fy  = static_cast<float>(y);
    float dy  = fy - cy;
    float dy2 = dy * dy;
    float c0y = fy - cap0y;
    float c1y = fy - cap1y;
    float c0y2 = c0y * c0y;
    float c1y2 = c1y * c1y;
    uint16_t* rowPtr = buf + y * 120;

    for (int x = 0; x < 120; ++x) {
      float fx = static_cast<float>(x);
      float dx = fx - cx;
      float d2 = dx * dx + dy2;
      if (d2 > rOuterBoundSq || d2 < rInnerBoundSq) continue;

      float dist = sqrtf(d2);
      float ringDist = fabsf(dist - rMid) - halfW; // < 0 inside ring
      if (ringDist >= 1.0f) continue;

      float trackAlphaF = constrain(0.5f - ringDist, 0.0f, 1.0f);
      uint8_t trackA    = static_cast<uint8_t>(trackAlphaF * 255.0f + 0.5f);
      uint16_t px       = blend565(trackCol, C_BG, trackA);

      if (hasArc) {
        float fgAlphaF = 0.0f;
        if (fullArc) {
          fgAlphaF = trackAlphaF;
        } else {
          // Exact clockwise-from-12-o'clock arc test without atan2f()
          float det  = endSin * dy + endCos * dx;
          bool inArc = pastHalf ? (dx >= 0.0f || det <= 0.0f) : (dx >= 0.0f && det <= 0.0f);

          if (inArc) {
            fgAlphaF = trackAlphaF;
          } else {
            float d0Sq = (fx - cap0x) * (fx - cap0x) + c0y2;
            float d1Sq = (fx - cap1x) * (fx - cap1x) + c1y2;
            float dCapSq = (d0Sq < d1Sq) ? d0Sq : d1Sq;
            if (dCapSq < capBoundSq) {
              float dCap = sqrtf(dCapSq) - halfW;
              if (dCap < 1.0f) {
                fgAlphaF = constrain(0.5f - dCap, 0.0f, 1.0f);
              }
            }
          }
        }
        if (fgAlphaF > 0.01f) {
          uint8_t fgA = static_cast<uint8_t>(fgAlphaF * 255.0f + 0.5f);
          px = blend565(fgCol, px, fgA);
        }
      }

      rowPtr[x] = static_cast<uint16_t>(lgfx::getSwap16(px));
    }
  }
}

// ==================== DASHBOARD RENDERING (DIRTY-CHECKED) ====================
void drawDashboardStaticLines() {
  tft.fillScreen(C_BG);
  tft.drawFastHLine(0, 22, 320, C_DIV);
  tft.drawFastHLine(10, 160, 116, C_DIV);
  tft.drawFastHLine(142, 67, 168, C_DIV);
  tft.drawFastHLine(142, 110, 168, C_DIV);
  tft.drawFastHLine(142, 151, 168, C_DIV);
  tft.drawFastHLine(142, 196, 168, C_DIV);
  invalidateAllDashboardDirty();
}

void renderTopHeaderIfDirty(uint32_t nowMs) {
  if (!g_spritesOk) return;

  uint8_t blinkBit = 1;
  if (g_uiSnap.bleState != BleConnState::CONNECTED) {
    uint32_t period = (g_uiSnap.bleState == BleConnState::CONNECTING) ? 260u :
                      ((g_uiSnap.bleState == BleConnState::DISCONNECTED) ? 650u : 350u);
    blinkBit = ((nowMs / period) & 1u) == 0u ? 1 : 0;
  }

  uint32_t h = fnv1a(g_uiSnap.bmsName, strlen(g_uiSnap.bmsName));
  uint8_t stateTuple[3] = { static_cast<uint8_t>(g_uiSnap.bleState), blinkBit, static_cast<uint8_t>(g_touchLocked) };
  h = fnv1a(stateTuple, sizeof(stateTuple), h);
  if (h == g_hashHeader) return;
  g_hashHeader = h;

  sprHeader.fillSprite(C_BG);
  drawBleHaloDot(sprHeader, 12, 11, g_uiSnap.bleState, nowMs);

  // Always keep FW_VERSION visible at x=214..257; when locked, show LOCK pill to the LEFT (x=172..210)
  const int rightLimit = g_touchLocked ? 168 : 210;
  const int maxW = rightLimit - 24;
  sprHeader.setFont(&g_fUi12);
  sprHeader.setTextDatum(lgfx::middle_left);

  const char* label = g_uiSnap.bmsName;
  uint16_t labelCol = C_TEXT;
  if (g_uiSnap.bleState == BleConnState::CONNECTING) {
    label = "CONNECTING...";
    labelCol = C_CYAN;
  } else if (g_uiSnap.bleState == BleConnState::SCANNING) {
    label = "SEARCHING...";
    labelCol = C_YELLOW;
  } else if (g_uiSnap.bleState == BleConnState::DISCONNECTED) {
    label = "DISCONNECTED";
    labelCol = C_DIM;
  }
  sprHeader.setTextColor(labelCol, C_BG);
  drawTruncatedAscii(sprHeader, label, 24, 11, maxW);

  if (g_touchLocked) {
    drawLockPill(sprHeader, 172, 4);
  }

  sprHeader.setFont(&g_fUi12);
  sprHeader.setTextColor(C_DIM, C_BG);
  sprHeader.setTextDatum(lgfx::middle_right);
  sprHeader.drawString(FW_VERSION, 257, 11);

  uint16_t iconCol = g_touchLocked ? C_ICON_DIM : C_ICON;
  drawCellsGridIcon(sprHeader, 272, 11, iconCol);
  drawGearAA(sprHeader, 306, 11, iconCol, C_BG);

  sprHeader.pushSprite(0, 0);
}

void renderSocRingIfDirty(uint32_t nowMs) {
  if (!g_spritesOk) return;
  const bool online = g_uiSnap.online;
  const bool isChg  = online && g_uiSnap.currentA >= 0.1f;
  const bool isDsg  = online && g_uiSnap.currentA <= -0.1f;

  float dispSoc = static_cast<float>(g_uiSnap.soc);
  if (online && g_sweepStartMs > 0 && timeReached(nowMs, g_sweepStartMs)) {
    float u = static_cast<float>(safeElapsedMs(nowMs, g_sweepStartMs)) / static_cast<float>(SOC_SWEEP_MS);
    if (u < 1.0f) {
      dispSoc *= (1.0f - powf(1.0f - u, 3.0f));
    } else {
      g_sweepStartMs = 0;
    }
  }

  char subBuf[12];
  uint16_t subCol = C_DIM;
  const uint16_t curCol = getCurrentColor(online, g_uiSnap.currentA, g_uiSnap.maxDsgA);

  if (!online) {
    strcpy(subBuf, g_ringSubMode == 1 ? "--Wh" : (g_ringSubMode == 2 ? "--dB" : "-"));
    subCol = C_DIM;
  } else if (g_ringSubMode == 0) {
    if (isChg) {
      strcpy(subBuf, "CHG");
      subCol = C_GREEN;
    } else if (fabsf(g_uiSnap.currentA) < 0.1f) {
      strcpy(subBuf, "IDLE");
      subCol = C_CYAN;
    } else {
      char aTmp[8];
      formatCurrentA(g_uiSnap.currentA, aTmp, sizeof(aTmp));
      snprintf(subBuf, sizeof(subBuf), "%sA", aTmp);
      subCol = curCol;
    }
  } else if (g_ringSubMode == 1) {
    float wh = g_uiSnap.totalV * g_uiSnap.remAh;
    if (wh >= 1000.0f) snprintf(subBuf, sizeof(subBuf), "%.2fkWh", wh * 0.001f);
    else snprintf(subBuf, sizeof(subBuf), "%dWh", static_cast<int>(roundf(wh)));
    subCol = C_SKY;
  } else {
    if (g_uiSnap.rssi < 0 && g_uiSnap.rssi > -120) {
      snprintf(subBuf, sizeof(subBuf), "%ddBm", static_cast<int>(g_uiSnap.rssi));
      subCol = C_MUTED;
    } else {
      strcpy(subBuf, "--dBm");
      subCol = C_DIM;
    }
  }

  const int      socKey = online ? static_cast<int>(roundf(dispSoc * 2.0f)) : -1;
  const int      socInt = online ? static_cast<int>(roundf(dispSoc)) : -1;
  const uint16_t socCol = getSocColor(online, g_uiSnap.soc, isChg);

  // Split dirty-check: outer SDF ring ONLY redraws when SOC or ring color changes!
  int32_t arcSig[3] = { online ? 1 : 0, socKey, static_cast<int32_t>(socCol) };
  uint32_t hArc = fnv1a(arcSig, sizeof(arcSig));

  int32_t ctrSig[5] = { online ? 1 : 0, socInt, static_cast<int32_t>(curCol),
                        static_cast<int32_t>(subCol), (isChg ? 2 : (isDsg ? 1 : 0)) };
  uint32_t hCtr = fnv1a(ctrSig, sizeof(ctrSig));
  hCtr = fnv1a(subBuf, strlen(subBuf), hCtr);

  const bool arcDirty = (hArc != g_hashRingArc);
  const bool ctrDirty = (hCtr != g_hashRingCenter);
  if (!arcDirty && !ctrDirty) return;

  const int cx = 60, cy = 60;
  if (arcDirty) {
    g_hashRingArc = hArc;
    sprRing.fillSprite(C_BG);
    if (!online) {
      drawSmoothRingSDF(sprRing, 0.0f, C_DARK, C_DARK);
    } else {
      drawSmoothRingSDF(sprRing, dispSoc, C_TRACK, socCol);
    }
  } else {
    // Ring unchanged -> clear only inner circle (r=44 < inner ring radius 47) -> saves ~95% CPU!
    sprRing.fillCircle(cx, cy, 44, C_BG);
  }

  g_hashRingCenter = hCtr;

  if (!online) {
    sprRing.fillSmoothCircle(cx, cy - 31, 3, C_DARK);
    sprRing.setFont(&g_fSoc32);
    sprRing.setTextColor(C_DIM, C_BG);
    sprRing.setTextDatum(lgfx::middle_center);
    sprRing.drawString("--%", cx, cy + 2);
    sprRing.setFont(&g_fUi12);
    sprRing.drawString(subBuf, cx, cy + 28);
  } else {
    int by = cy - 31;
    if (isChg || isDsg) {
      uint16_t bc = isChg ? C_GREEN : curCol;
      sprRing.fillTriangle(cx + 2, by - 7, cx - 5, by + 1, cx + 1, by + 1, bc);
      sprRing.fillTriangle(cx - 2, by + 7, cx + 5, by - 1, cx - 1, by - 1, bc);
    } else {
      sprRing.fillSmoothCircle(cx, by, 3, C_CYAN);
    }

    char socBuf[8];
    snprintf(socBuf, sizeof(socBuf), "%d%%", socInt);
    sprRing.setFont(socInt >= 100 ? &g_fNum22 : &g_fSoc32);
    sprRing.setTextColor(C_WHITE, C_BG);
    sprRing.setTextDatum(lgfx::middle_center);
    sprRing.drawString(socBuf, cx, cy + 2);

    sprRing.setFont(&g_fUi12);
    sprRing.setTextColor(subCol, C_BG);
    sprRing.drawString(subBuf, cx, cy + 28);
  }

  sprRing.pushSprite(8, 31);
}

void renderCol2RowsIfDirty(uint32_t nowMs) {
  if (!g_spritesOk) return;
  const bool online = g_uiSnap.online;
  const uint16_t curCol = getCurrentColor(online, g_uiSnap.currentA, g_uiSnap.maxDsgA);
  const int L = 4;
  const int R = 168;

  // --- ROW 1 (y=24..63): Pack V (white) | Current A (1 decimal, curCol) ---
  {
    char vStr[10], aStr[10];
    if (online) {
      snprintf(vStr, sizeof(vStr), "%.1f", g_uiSnap.totalV);
      formatCurrentA(g_uiSnap.currentA, aStr, sizeof(aStr));
    } else {
      strcpy(vStr, "--.-");
      strcpy(aStr, "--.-");
    }
    uint32_t h = fnv1a(vStr, strlen(vStr));
    h = fnv1a(aStr, strlen(aStr), h);
    uint16_t cols[2] = { online ? C_WHITE : C_DIM, curCol };
    h = fnv1a(cols, sizeof(cols), h);

    if (h != g_hashRow[0]) {
      g_hashRow[0] = h;
      sprRow.fillSprite(C_BG);
      sprRow.setFont(&g_fNum22);
      sprRow.setTextDatum(lgfx::baseline_left);
      sprRow.setTextColor(online ? C_WHITE : C_DIM, C_BG);
      sprRow.drawString(vStr, L, 29);
      int vW = sprRow.textWidth(vStr);
      sprRow.setFont(&g_fUi12);
      sprRow.setTextColor(online ? C_MUTED : C_DARK, C_BG);
      sprRow.drawString("V", L + vW + 2, 29);

      int uAW = sprRow.textWidth("A");
      sprRow.setTextDatum(lgfx::baseline_right);
      sprRow.drawString("A", R, 29);
      sprRow.setFont(strlen(aStr) >= 6 ? &g_fNum17 : &g_fNum22);
      sprRow.setTextColor(curCol, C_BG);
      sprRow.drawString(aStr, R - uAW - 2, 29);
      sprRow.pushSprite(140, 24);
    }
  }

  // --- ROW 2 (y=68..107): Smooth Delta V (purple) | Power W (curCol) ---
  {
    uint16_t dvCol = !online ? C_DIM : (g_uiSnap.deltaV >= 0.05f ? C_RED : (g_uiSnap.deltaV >= 0.02f ? C_YELLOW : C_PURPLE));
    char dStr[10], wStr[10];
    if (online) {
      snprintf(dStr, sizeof(dStr), "%.3f", g_uiSnap.deltaV);
      snprintf(wStr, sizeof(wStr), "%d", static_cast<int>(roundf(fabsf(g_uiSnap.powerW))));
    } else {
      strcpy(dStr, "-.---");
      strcpy(wStr, "---");
    }
    uint32_t h = fnv1a(dStr, strlen(dStr));
    h = fnv1a(wStr, strlen(wStr), h);
    uint16_t cols[2] = { dvCol, curCol };
    h = fnv1a(cols, sizeof(cols), h);

    if (h != g_hashRow[1]) {
      g_hashRow[1] = h;
      sprRow.fillSprite(C_BG);
      sprRow.drawWideLine(L + 6, 14, L + 12, 26, 0.9f, dvCol);
      sprRow.drawWideLine(L + 12, 26, L,     26, 0.9f, dvCol);
      sprRow.drawWideLine(L,     26, L + 6,  14, 0.9f, dvCol);

      sprRow.setFont(&g_fNum17);
      sprRow.setTextDatum(lgfx::baseline_left);
      sprRow.setTextColor(dvCol, C_BG);
      sprRow.drawString(dStr, L + 17, 27);
      int dW = sprRow.textWidth(dStr);
      sprRow.setFont(&g_fUi12);
      sprRow.setTextColor(online ? C_MUTED : C_DARK, C_BG);
      sprRow.drawString("V", L + 17 + dW + 2, 27);

      int uWW = sprRow.textWidth("W");
      sprRow.setTextDatum(lgfx::baseline_right);
      sprRow.drawString("W", R, 27);
      sprRow.setFont(&g_fNum17);
      sprRow.setTextColor(curCol, C_BG);
      sprRow.drawString(wStr, R - uWW - 2, 27);
      sprRow.pushSprite(140, 68);
    }
  }

  // --- ROW 3 (y=111..150): Min Cell (cyan) | Max Cell (green) ---
  {
    uint16_t minCol = !online ? C_DIM : (g_uiSnap.minCellV < 2.90f ? C_RED : (g_uiSnap.minCellV < 3.05f ? C_YELLOW : C_CYAN));
    uint16_t maxCol = !online ? C_DIM : ((g_uiSnap.maxCellV > 3.60f || g_uiSnap.deltaV > 0.04f) ? C_RED : C_LGREEN);
    char minStr[10], maxStr[10];
    if (online && g_uiSnap.activeCells > 0) {
      snprintf(minStr, sizeof(minStr), "%.3f", g_uiSnap.minCellV);
      snprintf(maxStr, sizeof(maxStr), "%.3f", g_uiSnap.maxCellV);
    } else {
      strcpy(minStr, "-.---");
      strcpy(maxStr, "-.---");
    }
    uint32_t h = fnv1a(minStr, strlen(minStr));
    h = fnv1a(maxStr, strlen(maxStr), h);
    uint16_t cols[2] = { minCol, maxCol };
    h = fnv1a(cols, sizeof(cols), h);

    if (h != g_hashRow[2]) {
      g_hashRow[2] = h;
      sprRow.fillSprite(C_BG);
      drawMiniArrowVec(sprRow, L, 15, false, online ? C_CYAN : C_DARK);
      sprRow.setFont(&g_fNum17);
      sprRow.setTextDatum(lgfx::baseline_left);
      sprRow.setTextColor(minCol, C_BG);
      sprRow.drawString(minStr, L + 10, 25);
      int minW = sprRow.textWidth(minStr);
      sprRow.setFont(&g_fUi12);
      sprRow.setTextColor(online ? C_MUTED : C_DARK, C_BG);
      sprRow.drawString("V", L + 10 + minW + 1, 25);

      int uMV = sprRow.textWidth("V");
      sprRow.setTextDatum(lgfx::baseline_right);
      sprRow.drawString("V", R, 25);
      sprRow.setFont(&g_fNum17);
      sprRow.setTextColor(maxCol, C_BG);
      int maxRight = R - uMV - 1;
      sprRow.drawString(maxStr, maxRight, 25);
      int maxW = sprRow.textWidth(maxStr);
      drawMiniArrowVec(sprRow, maxRight - maxW - 10, 15, true, online ? C_LGREEN : C_DARK);
      sprRow.pushSprite(140, 111);
    }
  }

  // --- ROW 4 (y=153..192): Clean MOS / Bat Temp (T1->T2 fallback, no ugly "-C"!) | Remain Ah ---
  {
    const bool  batValid = online && (g_uiSnap.t1Valid || g_uiSnap.t2Valid);
    const float batTemp  = g_uiSnap.t1Valid ? g_uiSnap.t1Temp : g_uiSnap.t2Temp;
    const bool  mosOk    = online && g_uiSnap.mosValid;

    uint16_t mosCol = !mosOk ? C_DIM : (g_uiSnap.mosTemp >= 60.0f ? C_RED : C_ORANGE);
    uint16_t batCol = !batValid ? C_DIM : (batTemp >= 60.0f ? C_RED : (batTemp >= 50.0f ? C_YELLOW : C_ORANGE));

    char mosStr[8] = "", batStr[8] = "", ahStr[10];
    if (mosOk)    snprintf(mosStr, sizeof(mosStr), "%d", static_cast<int>(roundf(g_uiSnap.mosTemp)));
    if (batValid) snprintf(batStr, sizeof(batStr), "%d", static_cast<int>(roundf(batTemp)));
    if (online)   snprintf(ahStr, sizeof(ahStr), "%.1f", g_uiSnap.remAh);
    else          strcpy(ahStr, "--");

    uint32_t h = fnv1a(mosStr, strlen(mosStr));
    h = fnv1a(batStr, strlen(batStr), h);
    h = fnv1a(ahStr, strlen(ahStr), h);
    uint16_t cols[4] = { mosCol, batCol, static_cast<uint16_t>(mosOk), static_cast<uint16_t>(batValid) };
    h = fnv1a(cols, sizeof(cols), h);

    if (h != g_hashRow[3]) {
      g_hashRow[3] = h;
      sprRow.fillSprite(C_BG);
      sprRow.setTextDatum(lgfx::baseline_left);

      int curX = L;
      if (mosOk && batValid) {
        sprRow.setFont(&g_fNum17);
        sprRow.setTextColor(mosCol, C_BG);
        sprRow.drawString(mosStr, curX, 28);
        curX += sprRow.textWidth(mosStr) + 1;

        // Draw '/' with g_fUi12 (g_fNum17 is numeric subset without '/')
        sprRow.setFont(&g_fUi12);
        sprRow.setTextColor(C_DIM, C_BG);
        sprRow.drawString("/", curX, 28);
        curX += sprRow.textWidth("/") + 1;

        sprRow.setFont(&g_fNum17);
        sprRow.setTextColor(batCol, C_BG);
        sprRow.drawString(batStr, curX, 28);
        curX += sprRow.textWidth(batStr);
      } else if (mosOk) {
        sprRow.setFont(&g_fNum17);
        sprRow.setTextColor(mosCol, C_BG);
        sprRow.drawString(mosStr, curX, 28);
        curX += sprRow.textWidth(mosStr);
      } else if (batValid) {
        sprRow.setFont(&g_fNum17);
        sprRow.setTextColor(batCol, C_BG);
        sprRow.drawString(batStr, curX, 28);
        curX += sprRow.textWidth(batStr);
      } else {
        sprRow.setFont(&g_fNum17);
        sprRow.setTextColor(C_DIM, C_BG);
        sprRow.drawString("--", curX, 28);
        curX += sprRow.textWidth("--");
      }

      int degX = curX + 4;
      sprRow.drawCircle(degX, 18, 2, online ? C_MUTED : C_DARK);
      sprRow.setFont(&g_fUi12);
      sprRow.setTextColor(online ? C_MUTED : C_DARK, C_BG);
      sprRow.drawString("C", degX + 4, 28);

      int uAhW = sprRow.textWidth("Ah");
      sprRow.setTextDatum(lgfx::baseline_right);
      sprRow.drawString("Ah", R, 28);
      sprRow.setFont(&g_fNum17);
      sprRow.setTextColor(online ? C_SKY : C_DIM, C_BG);
      sprRow.drawString(ahStr, R - uAhW - 2, 28);
      sprRow.pushSprite(140, 153);
    }
  }

  // --- ROW 5 (y=198..237): Ride Timer HH:MM:SS (left) | Error Warning Icon (+ count if >=2) ---
  {
    char tripStr[12];
    formatTripHMS(nowMs, tripStr, sizeof(tripStr));
    uint8_t errDisp = online ? g_uiSnap.errCount : 0;

    uint32_t h = fnv1a(tripStr, strlen(tripStr));
    h = fnv1a(&errDisp, 1, h);

    if (h != g_hashRow[4]) {
      g_hashRow[4] = h;
      sprRow.fillSprite(C_BG);
      drawClockIconVec(sprRow, L + 5, 20, C_MUTED);
      sprRow.setFont(&g_fNum17);
      sprRow.setTextDatum(lgfx::baseline_left);
      sprRow.setTextColor(C_TEXT, C_BG);
      sprRow.drawString(tripStr, L + 16, 25);

      // 1 error -> red warning triangle only; >=2 errors -> triangle + count
      if (errDisp > 0) {
        int errX = (errDisp >= 2) ? (R - 24) : (R - 14);
        drawWarningTriVec(sprRow, errX, 14, errDisp);
      }
      sprRow.pushSprite(140, 198);
    }
  }
}

// ==================== SUB-SCREEN: PURE FULL-HEIGHT CELLS (ZERO-FLICKER, UP TO 32S) ====================
void renderCellsPage(uint32_t nowMs, bool fullRedraw) {
  if (g_uiSnap.activeCells <= 24 && g_cellsPage != 0) {
    g_cellsPage = 0;
    fullRedraw  = true;
  }

  if (fullRedraw) {
    invalidateCellsDirty();
    tft.fillScreen(C_BG);
    tft.drawFastHLine(0, 22, 320, C_DIV);
  }

  // 1. Header bar via sprHeader (320x22)
  uint8_t blinkBit = 1;
  if (g_uiSnap.bleState != BleConnState::CONNECTED) {
    uint32_t period = (g_uiSnap.bleState == BleConnState::CONNECTING) ? 260u :
                      ((g_uiSnap.bleState == BleConnState::DISCONNECTED) ? 650u : 350u);
    blinkBit = ((nowMs / period) & 1u) == 0u ? 1 : 0;
  }
  int dvMv = g_uiSnap.online ? static_cast<int>(roundf(g_uiSnap.deltaV * 1000.0f)) : -1;
  int32_t hdrSig[7] = { static_cast<int32_t>(g_uiSnap.online), static_cast<int32_t>(g_uiSnap.bleState),
                        blinkBit, dvMv, static_cast<int32_t>(g_uiSnap.activeCells),
                        static_cast<int32_t>(g_cellsPage), static_cast<int32_t>(g_touchLocked) };
  uint32_t hHdr = fnv1a(hdrSig, sizeof(hdrSig));
  if (fullRedraw || hHdr != g_hashCellsHeader) {
    g_hashCellsHeader = hHdr;
    if (g_spritesOk) {
      sprHeader.fillSprite(C_BG);
      drawBleHaloDot(sprHeader, 12, 11, g_uiSnap.bleState, nowMs);
      sprHeader.setFont(&g_fUi12);
      sprHeader.setTextDatum(lgfx::middle_left);
      sprHeader.setTextColor(C_WHITE, C_BG);
      char hdr[36];
      if (g_uiSnap.online && g_uiSnap.activeCells > 24) {
        snprintf(hdr, sizeof(hdr), "%uS P%u (dV:%.3fV)", g_uiSnap.activeCells, g_cellsPage + 1, g_uiSnap.deltaV);
      } else if (g_uiSnap.online && g_uiSnap.activeCells > 0) {
        snprintf(hdr, sizeof(hdr), "%uS CELLS (dV:%.3fV)", g_uiSnap.activeCells, g_uiSnap.deltaV);
      } else {
        strcpy(hdr, "CELLS (OFFLINE)");
      }
      sprHeader.drawString(hdr, 24, 11);

      if (g_touchLocked) {
        drawLockPill(sprHeader, 222, 4);
      }

      sprHeader.fillSmoothRoundRect(266, 3, 48, 16, 3, C_BTN_BG);
      sprHeader.drawRoundRect(266, 3, 48, 16, 3, C_SKY);
      sprHeader.setFont(&g_fUi12);
      sprHeader.setTextDatum(lgfx::middle_center);
      sprHeader.setTextColor(C_SKY, C_BTN_BG);
      sprHeader.drawString("BACK", 290, 11);
      sprHeader.pushSprite(0, 0);
    }
  }

  // 2. Pure full-height per-cell dirty-checked grid (6x4 cards of 76x32px, y=27..234)
  const int cols = 4, rows = 6, cw = 76, ch = 32;
  const int baseIdx = (g_cellsPage == 1) ? 24 : 0;
  bool anyCellDrawn = false;
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      int slot = r * cols + c;
      int idx  = baseIdx + slot;
      bool inRange = (idx < 32);
      float v      = inRange ? g_uiSnap.cells[idx] : 0.0f;
      bool valid   = inRange && g_uiSnap.online && v > 0.5f;
      bool isMin   = valid && ((idx + 1) == g_uiSnap.minCellIdx);
      bool isMax   = valid && ((idx + 1) == g_uiSnap.maxCellIdx);
      int mv       = valid ? static_cast<int>(roundf(v * 1000.0f)) : (inRange ? -1 : -2);
      int32_t cSig[4] = { idx, mv, isMin ? 1 : 0, isMax ? 1 : 0 };
      uint32_t hc = fnv1a(cSig, sizeof(cSig));
      if (!fullRedraw && hc == g_hashCellCard[slot]) continue;
      g_hashCellCard[slot] = hc;

      if (!anyCellDrawn) {
        tft.startWrite();
        anyCellDrawn = true;
      }

      int x = 5 + c * (cw + 2);
      int y = 27 + r * (ch + 3);
      if (!inRange) {
        tft.fillRect(x, y, cw, ch, C_BG);
        continue;
      }

      uint16_t bg = isMin ? C_CARD_MIN : (isMax ? C_CARD_OK : C_CARD_BG);
      uint16_t bd = isMin ? C_CYAN : (isMax ? C_GREEN : C_DIV);
      tft.fillSmoothRoundRect(x, y, cw, ch, 4, bg);
      tft.drawRoundRect(x, y, cw, ch, 4, bd);

      char num[4], vTxt[8];
      snprintf(num, sizeof(num), "%02d", idx + 1);
      if (valid) snprintf(vTxt, sizeof(vTxt), "%.3f", v);
      else strcpy(vTxt, "-.---");

      tft.setFont(&fonts::Font0);
      tft.setTextDatum(lgfx::middle_left);
      tft.setTextColor(C_MUTED, bg);
      tft.drawString(num, x + 5, y + 16);

      tft.setFont(&g_fUi12);
      tft.setTextDatum(lgfx::middle_right);
      tft.setTextColor(!valid ? C_DIM : (isMin ? C_CYAN : (isMax ? C_LGREEN : C_TEXT)), bg);
      tft.drawString(vTxt, x + cw - 5, y + 16);
    }
  }
  if (anyCellDrawn) tft.endWrite();
}

// ==================== SUB-SCREEN: BLE & SETTINGS (ZERO-FLICKER + CANCEL + PINNED CONN) ====================
const char* backlightBtnLabel(BacklightMode m) {
  switch (m) {
    case BacklightMode::MED_60:   return "BL:60%";
    case BacklightMode::LOW_25:   return "BL:25%";
    case BacklightMode::AUTO:     return "BL:AUTO";
    default:                      return "BL:100%";
  }
}

void renderSettingsPage(uint32_t nowMs, bool fullRedraw) {
  bool scanning = bleCtrl.isScanningNow;

  ConnectOpState opSt = ConnectOpState::IDLE;
  char opMac[18] = "";
  char opName[28] = "";
  char opErr[32] = "";
  uint32_t opAtMs = 0;
  bleCtrl.copyConnectOpInfo(opSt, opMac, opName, opErr, opAtMs);

  // Refresh clock AFTER reading Core-0 opAtMs so cross-core underflow can NEVER clear FAILED early!
  uint32_t curMs = millis();
  if (opSt == ConnectOpState::FAILED && opAtMs > 0 && safeElapsedMs(curMs, opAtMs) > 4500u) {
    bleCtrl.clearConnectOpState();
    opSt = ConnectOpState::IDLE;
    opMac[0] = '\0';
    opErr[0] = '\0';
  }

  char savedMacBuf[18] = "";
  bleCtrl.copySavedMac(savedMacBuf);

  uint8_t loadAnim = static_cast<uint8_t>((nowMs / 350u) % 3u);
  const char* dots = (loadAnim == 0) ? "." : ((loadAnim == 1) ? ".." : "...");

  if (fullRedraw) {
    invalidateSettingsDirty();
    tft.fillScreen(C_BG);
    tft.drawFastHLine(0, 22, 320, C_DIV);
    tft.drawFastHLine(0, 174, 320, C_DIV);
  }

  // 1. Top Header Bar via sprHeader (320x22)
  uint8_t blinkBit = 1;
  if (g_uiSnap.bleState != BleConnState::CONNECTED) {
    uint32_t period = (g_uiSnap.bleState == BleConnState::CONNECTING) ? 260u :
                      ((g_uiSnap.bleState == BleConnState::DISCONNECTED) ? 650u : 350u);
    blinkBit = ((nowMs / period) & 1u) == 0u ? 1 : 0;
  }
  uint8_t dotSig[3] = { static_cast<uint8_t>(g_uiSnap.bleState), blinkBit, static_cast<uint8_t>(g_touchLocked) };
  uint32_t hDot = fnv1a(dotSig, sizeof(dotSig));
  if (fullRedraw || hDot != g_hashSubDot) {
    g_hashSubDot = hDot;
    if (g_spritesOk) {
      sprHeader.fillSprite(C_BG);
      drawBleHaloDot(sprHeader, 12, 11, g_uiSnap.bleState, nowMs);
      sprHeader.setFont(&g_fUi12);
      sprHeader.setTextDatum(lgfx::middle_left);
      sprHeader.setTextColor(C_WHITE, C_BG);
      sprHeader.drawString("BLE SETTINGS", 24, 11);

      if (g_touchLocked) {
        drawLockPill(sprHeader, 222, 4);
      }

      sprHeader.fillSmoothRoundRect(266, 3, 48, 16, 3, C_BTN_BG);
      sprHeader.drawRoundRect(266, 3, 48, 16, 3, C_SKY);
      sprHeader.setFont(&g_fUi12);
      sprHeader.setTextDatum(lgfx::middle_center);
      sprHeader.setTextColor(C_SKY, C_BTN_BG);
      sprHeader.drawString("BACK", 290, 11);
      sprHeader.pushSprite(0, 0);
    }
  }

  // 2. Subtitle banner (y=23..44) via sprHeader
  uint8_t bSig[4] = { static_cast<uint8_t>(opSt), static_cast<uint8_t>(scanning),
                      (opSt == ConnectOpState::CONNECTING) ? loadAnim : static_cast<uint8_t>(0),
                      static_cast<uint8_t>(g_uiScanCount > 0 ? 1 : 0) };
  uint32_t hBanner = fnv1a(bSig, sizeof(bSig));
  hBanner = fnv1a(opErr, strlen(opErr), hBanner);
  if (fullRedraw || hBanner != g_hashSettingsBanner) {
    g_hashSettingsBanner = hBanner;
    if (g_spritesOk) {
      sprHeader.fillSprite(C_BG);
      sprHeader.setFont(&fonts::Font0);
      sprHeader.setTextDatum(lgfx::middle_left);
      char msg[56];
      uint16_t col = C_MUTED;
      if (opSt == ConnectOpState::CONNECTING) {
        snprintf(msg, sizeof(msg), "CONNECTING TO BMS%s (TAP CANCEL TO ABORT)", dots);
        col = C_CYAN;
      } else if (opSt == ConnectOpState::SUCCESS) {
        strcpy(msg, "CONNECTED! OPENING HUD...");
        col = C_LGREEN;
      } else if (opSt == ConnectOpState::FAILED) {
        snprintf(msg, sizeof(msg), "FAILED: %s (TAP TO RETRY)", opErr[0] ? opErr : "CONNECT ERROR");
        col = C_RED;
      } else if (scanning) {
        strcpy(msg, "SCANNING JK BMS (5s ONE-SHOT)...");
        col = C_YELLOW;
      } else {
        strcpy(msg, g_uiScanCount > 0 ? "JK BMS LIST (TAP TO CONNECT / DISCONNECT):" : "TAP [SCAN] TO FIND JK BMS:");
        col = C_MUTED;
      }
      sprHeader.setTextColor(col, C_BG);
      sprHeader.drawString(msg, 8, 11);
      sprHeader.pushSprite(0, 23);
    }
  }

  // 3. Top 3 device cards (y = 46, 86, 126; height 34 — large resistive-touch friendly cards!)
  uint8_t showMax = g_uiScanCount > 3 ? 3 : g_uiScanCount;
  for (uint8_t i = 0; i < 3; ++i) {
    int y = 46 + i * 40;
    uint32_t hCard = 0;

    if (showMax == 0) {
      if (i == 0) {
        hCard = scanning ? 0xD002u : 0xD003u;
      } else {
        hCard = 0xE000u + i;
      }
    } else if (i < showMax) {
      const BleDeviceEntry& dev = g_uiScanList[i];
      bool isSaved  = (savedMacBuf[0] != '\0' && strcmp(dev.mac, savedMacBuf) == 0);
      bool isTarget = (opSt != ConnectOpState::IDLE && opMac[0] != '\0' && strcmp(dev.mac, opMac) == 0);
      bool isConn   = (g_uiConnMac[0] != '\0' && strcmp(dev.mac, g_uiConnMac) == 0) &&
                      g_uiSnap.online && !(isTarget && opSt == ConnectOpState::CONNECTING);
      int8_t rssiBucket = static_cast<int8_t>((dev.rssi / 3) * 3);
      hCard = fnv1a(dev.mac, strlen(dev.mac));
      hCard = fnv1a(dev.name, strlen(dev.name), hCard);
      int8_t meta[6] = {
        rssiBucket, static_cast<int8_t>(isSaved), static_cast<int8_t>(isConn),
        static_cast<int8_t>(dev.hasFfe0),
        isTarget ? static_cast<int8_t>(opSt) : static_cast<int8_t>(0),
        (isTarget && opSt == ConnectOpState::CONNECTING) ? static_cast<int8_t>(loadAnim) : static_cast<int8_t>(0)
      };
      hCard = fnv1a(meta, sizeof(meta), hCard);
    } else {
      hCard = 0xE000u + i;
    }

    if (!fullRedraw && hCard == g_hashSettingsCard[i]) continue;
    g_hashSettingsCard[i] = hCard;

    tft.startWrite();
    if (showMax == 0) {
      if (i == 0) {
        tft.fillSmoothRoundRect(8, y, 304, 34, 5, C_CARD_BG);
        tft.drawRoundRect(8, y, 304, 34, 5, C_DIV);
        tft.setFont(&g_fUi12);
        tft.setTextDatum(lgfx::middle_center);
        tft.setTextColor(C_DIM, C_CARD_BG);
        tft.drawString(scanning ? "SCANNING JK BMS (0xFFE0)..." : "NO JK BMS FOUND - TAP [SCAN]", 160, y + 17);
      } else {
        tft.fillRect(8, y, 304, 34, C_BG);
      }
    } else if (i < showMax) {
      const BleDeviceEntry& dev = g_uiScanList[i];
      bool isSaved  = (savedMacBuf[0] != '\0' && strcmp(dev.mac, savedMacBuf) == 0);
      bool isTarget = (opSt != ConnectOpState::IDLE && opMac[0] != '\0' && strcmp(dev.mac, opMac) == 0);
      bool isConn   = (g_uiConnMac[0] != '\0' && strcmp(dev.mac, g_uiConnMac) == 0) &&
                      g_uiSnap.online && !(isTarget && opSt == ConnectOpState::CONNECTING);

      uint16_t bg  = C_CARD_BG;
      uint16_t bd  = dev.hasFfe0 ? C_BLUE_BD : C_DIV;
      uint16_t rFg = C_YELLOW;
      char rightTxt[24];

      if (isTarget && opSt == ConnectOpState::CONNECTING) {
        bg  = C_CARD_MIN;
        bd  = C_CYAN;
        rFg = C_CYAN;
        snprintf(rightTxt, sizeof(rightTxt), "LOAD%s", dots);
      } else if (isTarget && opSt == ConnectOpState::SUCCESS) {
        bg  = C_CARD_OK;
        bd  = C_GREEN;
        rFg = C_LGREEN;
        strcpy(rightTxt, "[CONNECTED]");
      } else if (isTarget && opSt == ConnectOpState::FAILED) {
        bg  = C_LOCK_BG;
        bd  = C_RED;
        rFg = C_RED;
        snprintf(rightTxt, sizeof(rightTxt), "%ddB [FAIL]", dev.rssi);
      } else if (isConn) {
        bg  = C_CARD_OK;
        bd  = C_GREEN;
        rFg = C_LGREEN;
        if (dev.rssi < 0 && dev.rssi > -120) snprintf(rightTxt, sizeof(rightTxt), "%ddB [DISC]", dev.rssi);
        else strcpy(rightTxt, "[OK / DISC]");
      } else {
        snprintf(rightTxt, sizeof(rightTxt), "%ddB %s", dev.rssi, isSaved ? "[SAVED]" : "[TAP]");
      }

      tft.fillSmoothRoundRect(8, y, 304, 34, 5, bg);
      tft.drawRoundRect(8, y, 304, 34, 5, bd);

      tft.setFont(&g_fUi12);
      tft.setTextDatum(lgfx::middle_left);
      tft.setTextColor(C_WHITE, bg);
      drawTruncatedAscii(tft, dev.name, 14, y + 17, 172);

      tft.setTextDatum(lgfx::middle_right);
      tft.setTextColor(rFg, bg);
      tft.drawString(rightTxt, 304, y + 17);
    } else {
      tft.fillRect(8, y, 304, 34, C_BG);
    }
    tft.endWrite();
  }

  // 4. Bottom 3 Buttons: [SCAN / CANCEL] | [ROT 180] | [BL:100% / 60% / 25% / AUTO]
  bool isBusyConn = (opSt == ConnectOpState::CONNECTING);
  uint16_t blFg = (bleCtrl.blMode == BacklightMode::AUTO) ? C_SKY :
                  ((bleCtrl.blMode == BacklightMode::HIGH_100) ? C_TEXT : C_YELLOW);
  uint16_t blBd = (bleCtrl.blMode == BacklightMode::AUTO) ? C_SKY :
                  ((bleCtrl.blMode == BacklightMode::HIGH_100) ? C_BORDER : C_AMBER);
  uint8_t btnFlags[4] = {
    static_cast<uint8_t>(scanning), static_cast<uint8_t>(bleCtrl.rotated180),
    static_cast<uint8_t>(isBusyConn), static_cast<uint8_t>(bleCtrl.blMode)
  };
  uint32_t hBtns = fnv1a(btnFlags, sizeof(btnFlags));
  if (fullRedraw || hBtns != g_hashSettingsBtns) {
    g_hashSettingsBtns = hBtns;
    struct BtnDef { int x; int w; const char* lbl; uint16_t fg; uint16_t bd; };
    BtnDef btns[3] = {
      {   8, 98, isBusyConn ? "CANCEL" : (scanning ? "SCAN..." : "SCAN"),
          isBusyConn ? C_RED : (scanning ? C_YELLOW : C_CYAN),
          isBusyConn ? C_RED : (scanning ? C_YELLOW : C_BORDER) },
      { 111, 98, bleCtrl.rotated180 ? "ROT 180*" : "ROT 180",
          bleCtrl.rotated180 ? C_LGREEN : C_TEXT, bleCtrl.rotated180 ? C_GREEN : C_BORDER },
      { 214, 98, backlightBtnLabel(bleCtrl.blMode), blFg, blBd }
    };

    tft.startWrite();
    tft.setFont(&g_fUi12);
    tft.setTextDatum(lgfx::middle_center);
    for (int i = 0; i < 3; ++i) {
      tft.fillSmoothRoundRect(btns[i].x, 186, btns[i].w, 38, 5, C_BTN_BG);
      tft.drawRoundRect(btns[i].x, 186, btns[i].w, 38, 5, btns[i].bd);
      tft.setTextColor(btns[i].fg, C_BTN_BG);
      tft.drawString(btns[i].lbl, btns[i].x + btns[i].w / 2, 205);
    }
    tft.endWrite();
  }
}

// ==================== SCREEN TRANSITIONS & GIF LIFECYCLE ====================
void closeAnyGif() {
  if (g_bootGifOpen || g_hudGifOpen) {
    gif.close();
    g_bootGifOpen = false;
    g_hudGifOpen  = false;
  }
}

void openHudGif() {
  closeAnyGif();
  if (!g_spritesOk) return;
  sprGif.fillSprite(C_BG);
  if (gif.open(const_cast<uint8_t*>(HUD_GIF_DATA), static_cast<int>(HUD_GIF_DATA_LEN), hudGifDraw)) {
    g_hudGifOpen = true;
    g_nextGifFrameMs = millis();
  }
}

void enterDashboard(bool withSocSweep) {
  bleCtrl.setBrowseAllMode(false);
  g_screen = ScreenMode::DASHBOARD;
  if (withSocSweep) g_sweepStartMs = millis();
  drawDashboardStaticLines();
  openHudGif();
  uint32_t now = millis();
  renderTopHeaderIfDirty(now);
  renderSocRingIfDirty(now);
  renderCol2RowsIfDirty(now);
  g_lastUiCheckMs = now;
}

void enterScreen(ScreenMode target) {
  if (target == ScreenMode::DASHBOARD) {
    enterDashboard(false);
    return;
  }
  closeAnyGif();
  g_screen = target;
  bleCtrl.setBrowseAllMode(target == ScreenMode::SETTINGS);
  uint32_t now = millis();
  if (target == ScreenMode::CELLS) {
    g_cellsPage = 0;
    invalidateCellsDirty();
    renderCellsPage(now, true);
  } else if (target == ScreenMode::SETTINGS) {
    bleCtrl.clearConnectOpState();
    invalidateSettingsDirty();
    g_uiScanCount = bleCtrl.copyScanList(g_uiScanList, g_uiConnMac);
    renderSettingsPage(now, true);
  }
  g_lastSubDrawMs = now;
}

void applyRotation(bool rot180) {
  tft.setRotation(rot180 ? 1 : 3);
  bleCtrl.saveRotationToNvs(rot180);
  if (g_screen == ScreenMode::SETTINGS) renderSettingsPage(millis(), true);
  else if (g_screen == ScreenMode::CELLS) renderCellsPage(millis(), true);
  else if (g_screen == ScreenMode::DASHBOARD) enterDashboard(false);
}

void applyBacklightModeNow(BacklightMode mode) {
  bleCtrl.saveBacklightModeToNvs(mode);
  if (mode == BacklightMode::HIGH_100)      g_targetBright = 255;
  else if (mode == BacklightMode::MED_60)   g_targetBright = 155;
  else if (mode == BacklightMode::LOW_25)   g_targetBright = 60;
  if (mode != BacklightMode::AUTO) {
    g_curBrightness = g_targetBright;
    tft.setBrightness(g_curBrightness);
  }
}

// ==================== INPUT HANDLING (IRQ-DRIVEN TOUCH + BOOT BUTTON) ====================
void handleTouchTap(int tx, int ty, uint32_t nowMs) {
  if (g_touchLocked) return;

  if (g_screen == ScreenMode::BOOT) {
    bleCtrl.copySnapshot(g_uiSnap);
    g_tripStartMs = nowMs;
    enterDashboard(true);
    return;
  }

  if (g_screen == ScreenMode::DASHBOARD) {
    // Wider, glove-friendly top header hitboxes (ty <= 30)
    if (ty <= 30) {
      if (tx >= 286) {
        enterScreen(ScreenMode::SETTINGS);
      } else if (tx >= 206) {
        enterScreen(ScreenMode::CELLS);
      } else {
        enterScreen(ScreenMode::SETTINGS);
      }
      return;
    }

    // Tap SOC Ring -> cycle useful sub-modes (0: A/IDLE/CHG, 1: Energy Wh/kWh, 2: RSSI dBm)
    if (tx <= 134 && ty >= 31 && ty <= 156) {
      g_ringSubMode = (g_ringSubMode + 1) % 3;
      renderSocRingIfDirty(nowMs);
      return;
    }

    // Tap Row 3 (Min/Max Cell) -> open Cells page
    if (tx >= 138 && ty >= 111 && ty <= 151) {
      enterScreen(ScreenMode::CELLS);
      return;
    }

    // Row 5 has NO trip reset (timer resets on power cycle)
    return;
  }

  if (g_screen == ScreenMode::CELLS) {
    // Easy glove-friendly exit: tap anywhere on top header bar
    if (ty <= 30) {
      enterDashboard(false);
      return;
    }
    // For >24S packs, tapping grid toggles Page 1 (1..24) <-> Page 2 (25..32)
    if (g_uiSnap.activeCells > 24) {
      g_cellsPage = (g_cellsPage + 1) % 2;
      renderCellsPage(nowMs, true);
    }
    return;
  }

  if (g_screen == ScreenMode::SETTINGS) {
    if (ty <= 30 && tx >= 244) {
      bleCtrl.requestCancelConnect();
      enterDashboard(false);
      return;
    }

    bool busyConnecting = (bleCtrl.connectOpState == ConnectOpState::CONNECTING);

    uint8_t showMax = g_uiScanCount > 3 ? 3 : g_uiScanCount;
    for (uint8_t i = 0; i < showMax; ++i) {
      int y = 46 + i * 40;
      if (ty >= y && ty <= y + 34 && tx >= 8 && tx <= 312) {
        if (busyConnecting) return;
        bool isConnCard = (g_uiConnMac[0] != '\0' && strcmp(g_uiScanList[i].mac, g_uiConnMac) == 0 &&
                           g_uiSnap.online);
        if (isConnCard) {
          bleCtrl.requestDisconnect();
          g_uiConnMac[0] = '\0';
          renderSettingsPage(nowMs, false);
          return;
        }
        bleCtrl.requestConnectDevice(g_uiScanList[i]);
        renderSettingsPage(nowMs, false);
        return;
      }
    }

    if (ty >= 182 && ty <= 234) {
      if (tx >= 6 && tx <= 108) {
        if (busyConnecting) {
          // Cancel ongoing connect immediately!
          bleCtrl.requestCancelConnect();
          renderSettingsPage(nowMs, false);
          return;
        }
        bleCtrl.clearConnectOpState();
        bleCtrl.requestManualScanNow();
        renderSettingsPage(nowMs, false);
      } else if (tx >= 109 && tx <= 211) {
        applyRotation(!bleCtrl.rotated180);
      } else if (tx >= 212 && tx <= 314) {
        uint8_t nextBl = (static_cast<uint8_t>(bleCtrl.blMode) + 1u) % 4u;
        applyBacklightModeNow(static_cast<BacklightMode>(nextBl));
        renderSettingsPage(nowMs, false);
      }
    }
  }
}

void pollTouchAndBootButton(uint32_t nowMs) {
  // 1. Hardware BOOT button (GPIO 0, active-LOW): Short = Lock Touch | Long 1.2s = Settings
  bool pressed = (digitalRead(PIN_BOOT_BTN) == LOW);
  if (pressed && !g_bootBtnDown) {
    g_bootBtnDown     = true;
    g_bootLongHandled = false;
    g_bootBtnDownMs   = nowMs;
  } else if (pressed && g_bootBtnDown && !g_bootLongHandled) {
    if (safeElapsedMs(nowMs, g_bootBtnDownMs) >= 1200u) {
      g_bootLongHandled = true;
      g_touchLocked = false;
      enterScreen(ScreenMode::SETTINGS);
    }
  } else if (!pressed && g_bootBtnDown) {
    uint32_t held = safeElapsedMs(nowMs, g_bootBtnDownMs);
    g_bootBtnDown = false;
    if (!g_bootLongHandled && held >= 40u && g_screen != ScreenMode::BOOT) {
      g_touchLocked = !g_touchLocked;
      if (g_screen == ScreenMode::DASHBOARD)     renderTopHeaderIfDirty(nowMs);
      else if (g_screen == ScreenMode::CELLS)    renderCellsPage(nowMs, false);
      else if (g_screen == ScreenMode::SETTINGS) renderSettingsPage(nowMs, false);
    }
  }

  // 2. Hardware T_IRQ-gated XPT2046 Touch (0 SPI2 traffic when locked or idle; 40 Hz when unlocked)
  if (g_touchLocked) {
    g_touchWasDown = false;
    return;
  }
  if (g_screen == ScreenMode::BOOT && safeElapsedMs(nowMs, g_bootStartMs) < 450u) return;
  uint32_t pollInt = (g_screen == ScreenMode::BOOT) ? TOUCH_POLL_BOOT_MS : TOUCH_POLL_MS;
  if (safeElapsedMs(nowMs, g_lastTouchPollMs) < pollInt) return;
  g_lastTouchPollMs = nowMs;

  uint16_t tx = 0, ty = 0;
  bool touching = tft.getTouch(&tx, &ty);
  if (touching && !g_touchWasDown && safeElapsedMs(nowMs, g_lastTouchTapMs) >= 240u) {
    g_touchWasDown   = true;
    g_lastTouchTapMs = nowMs;
    if (tx < 320 && ty < 240) {
      handleTouchTap(static_cast<int>(tx), static_cast<int>(ty), nowMs);
    }
  } else if (!touching) {
    g_touchWasDown = false;
  }
}

void updateAutoBrightness(uint32_t nowMs) {
  if (g_screen == ScreenMode::BOOT) return;
  if (bleCtrl.blMode != BacklightMode::AUTO) return;
  if (safeElapsedMs(nowMs, g_lastLdrMs) < LDR_POLL_MS) return;
  g_lastLdrMs = nowMs;

  int raw = analogRead(PIN_LDR);
  g_ldrFiltered = (g_ldrFiltered * 3 + raw) / 4;

  // Wider night dimming range (40..255) for comfortable night riding
  int mapped = map(constrain(g_ldrFiltered, 150, 3200), 150, 3200, 255, 40);
  uint8_t nextTarget = static_cast<uint8_t>(constrain(mapped, 40, 255));
  if (abs(static_cast<int>(nextTarget) - static_cast<int>(g_targetBright)) >= 10) {
    g_targetBright = nextTarget;
  }

  if (g_curBrightness < g_targetBright) {
    g_curBrightness = static_cast<uint8_t>(min<int>(g_targetBright, g_curBrightness + 10));
    tft.setBrightness(g_curBrightness);
  } else if (g_curBrightness > g_targetBright) {
    g_curBrightness = static_cast<uint8_t>(max<int>(g_targetBright, g_curBrightness - 10));
    tft.setBrightness(g_curBrightness);
  }
}

void loadTouchCalibrationFromNvs() {
  uint16_t calData[8] = {0};
  const char* namespaces[2] = { "jkbms", "hwtest" };
  for (int i = 0; i < 2; ++i) {
    Preferences prefs;
    if (prefs.begin(namespaces[i], true)) {
      bool ok = (prefs.getBytesLength("tcal") == sizeof(calData) &&
                 prefs.getBytes("tcal", calData, sizeof(calData)) == sizeof(calData));
      prefs.end();
      if (ok) {
        tft.setTouchCalibrate(calData);
        Serial.printf("[CAL] Loaded touch calibration from NVS '%s'\n", namespaces[i]);
        return;
      }
    }
  }
}

// ==================== SETUP & MAIN LOOP (CORE 1) ====================
void setup() {
  Serial.begin(115200);

  // Force RGB LED OFF immediately (active-LOW -> HIGH = OFF)
  pinMode(PIN_RGB_R, OUTPUT); digitalWrite(PIN_RGB_R, HIGH);
  pinMode(PIN_RGB_G, OUTPUT); digitalWrite(PIN_RGB_G, HIGH);
  pinMode(PIN_RGB_B, OUTPUT); digitalWrite(PIN_RGB_B, HIGH);
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  pinMode(PIN_TOUCH_IRQ, INPUT);
  analogReadResolution(12);

  initDefaultSnapshot(g_uiSnap);

  // Load 8-bit anti-aliased VLW smooth fonts once into shared objects
  g_pwSoc32.set(FONT_SOC_32_VLW);
  g_pwNum22.set(FONT_NUM_22_VLW);
  g_pwNum17.set(FONT_NUM_17_VLW);
  g_pwUi12.set(FONT_UI_12_VLW);
  bool f1 = g_fSoc32.loadFont(&g_pwSoc32);
  bool f2 = g_fNum22.loadFont(&g_pwNum22);
  bool f3 = g_fNum17.loadFont(&g_pwNum17);
  bool f4 = g_fUi12.loadFont(&g_pwUi12);
  g_fontsOk = f1 && f2 && f3 && f4;

  // Start BLE controller on Core 0 (loads saved MAC, addrType, rotation & backlight mode from NVS)
  bleCtrl.begin();

  // Apply persisted backlight target (default HIGH_100 = 255)
  if (bleCtrl.blMode == BacklightMode::HIGH_100)      g_targetBright = 255;
  else if (bleCtrl.blMode == BacklightMode::MED_60)   g_targetBright = 155;
  else if (bleCtrl.blMode == BacklightMode::LOW_25)   g_targetBright = 60;
  else                                                g_targetBright = 200;

  // Initialize ST7789 + XPT2046
  tft.init();
  tft.setRotation(bleCtrl.rotated180 ? 1 : 3);
  tft.setColorDepth(16);
  tft.setBrightness(0);
  tft.fillScreen(C_BG);
  loadTouchCalibrationFromNvs();

  // Allocate reusable flicker-free sprites (~70 KB total DRAM)
  sprHeader.setColorDepth(16);
  sprRing.setColorDepth(16);
  sprGif.setColorDepth(16);
  sprRow.setColorDepth(16);
  bool ok1 = (sprHeader.createSprite(320, 22) != nullptr);
  bool ok2 = (sprRing.createSprite(120, 120)  != nullptr);
  bool ok3 = (sprGif.createSprite(116, 64)    != nullptr);
  bool ok4 = (sprRow.createSprite(174, 40)    != nullptr); // 40px height preserves divider at y=151!
  g_spritesOk = ok1 && ok2 && ok3 && ok4;

  if (!g_spritesOk || !g_fontsOk) {
    tft.setBrightness(220);
    tft.setFont(&fonts::Font2);
    tft.setTextDatum(lgfx::middle_center);
    tft.setTextColor(C_RED, C_BG);
    tft.drawString(!g_spritesOk ? "ERR: SPRITE OOM" : "ERR: FONT LOAD", 160, 120);
    Serial.printf("[SYS] Init failure: sprites=%d fonts=%d freeHeap=%lu\n",
                  g_spritesOk, g_fontsOk, static_cast<unsigned long>(ESP.getFreeHeap()));
    delay(2000);
  }

  // CRITICAL: GIF_PALETTE_RGB565_BE matches LovyanGFX default swap565_t
  gif.begin(GIF_PALETTE_RGB565_BE);
  g_bootStartMs = millis();
  g_tripStartMs = g_bootStartMs;
  g_screen      = ScreenMode::BOOT;

  if (gif.open(const_cast<uint8_t*>(BOOT_GIF_DATA), static_cast<int>(BOOT_GIF_DATA_LEN), bootGifDraw320)) {
    g_bootGifOpen    = true;
    g_nextGifFrameMs = g_bootStartMs;
  } else {
    tft.setBrightness(g_targetBright);
    enterDashboard(true);
  }
}

void loop() {
  uint32_t nowMs = millis();

  pollTouchAndBootButton(nowMs);
  updateAutoBrightness(nowMs);

  // 1. BOOT PHASE (Native 320x240 @ 25 FPS Boot GIF while Core 0 direct-connects to saved BMS!)
  if (g_screen == ScreenMode::BOOT) {
    uint32_t elapsed = safeElapsedMs(nowMs, g_bootStartMs);
    if (elapsed < 220u) {
      uint8_t bl = static_cast<uint8_t>((elapsed * g_targetBright) / 220u);
      tft.setBrightness(bl);
      g_curBrightness = bl;
    } else if (g_curBrightness != g_targetBright) {
      g_curBrightness = g_targetBright;
      tft.setBrightness(g_curBrightness);
    }

    if (elapsed >= BOOT_CUTOFF_MS) {
      bleCtrl.copySnapshot(g_uiSnap);
      g_tripStartMs = nowMs;
      enterDashboard(true);
      return;
    }

    if (g_bootGifOpen && timeReached(nowMs, g_nextGifFrameMs)) {
      int delayMs = 40;
      tft.startWrite();
      int res = gif.playFrame(false, &delayMs);
      tft.endWrite();
      if (delayMs < 20) delayMs = 40;
      g_nextGifFrameMs += static_cast<uint32_t>(delayMs);
      if (safeElapsedMs(nowMs, g_nextGifFrameMs) > 150u) {
        g_nextGifFrameMs = nowMs + static_cast<uint32_t>(delayMs);
      }
      if (res <= 0) {
        bleCtrl.copySnapshot(g_uiSnap);
        g_tripStartMs = nowMs;
        enterDashboard(true);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(2));
    return;
  }

  // 2. Refresh live telemetry from Core 0 BLE snapshot
  bleCtrl.copySnapshot(g_uiSnap);

  // 3. Render active screen (Staggered GIF + dirty-checked rows -> butter-smooth HUD!)
  if (g_screen == ScreenMode::DASHBOARD) {
    bool gifPushedThisTick = false;
    if (g_hudGifOpen && timeReached(nowMs, g_nextGifFrameMs)) {
      int delayMs = 60;
      int res = gif.playFrame(false, &delayMs);
      if (res == 0 && gif.getLastError() == GIF_EMPTY_FRAME) {
        gif.reset();
        res = gif.playFrame(false, &delayMs);
      }
      if (res >= 0) {
        maskGifRoundedCorners();
        sprGif.pushSprite(10, 168);
        gifPushedThisTick = true;
      }
      // On last real frame (res == 0, GIF_SUCCESS), display it first, then rewind for NEXT tick!
      if (res <= 0) {
        gif.reset();
      }
      if (delayMs < 50) delayMs = 60;
      g_nextGifFrameMs += static_cast<uint32_t>(delayMs);
      if (safeElapsedMs(nowMs, g_nextGifFrameMs) > 150u) {
        g_nextGifFrameMs = nowMs + static_cast<uint32_t>(delayMs);
      }
    }

    uint32_t uiCheckInterval = (g_sweepStartMs > 0) ? 40u : 110u;
    if (!gifPushedThisTick && safeElapsedMs(nowMs, g_lastUiCheckMs) >= uiCheckInterval) {
      g_lastUiCheckMs = nowMs;
      renderTopHeaderIfDirty(nowMs);
      renderSocRingIfDirty(nowMs);
      renderCol2RowsIfDirty(nowMs);
    }
  } else if (g_screen == ScreenMode::CELLS) {
    if (safeElapsedMs(nowMs, g_lastSubDrawMs) >= 250u) {
      g_lastSubDrawMs = nowMs;
      renderCellsPage(nowMs, false);
    }
  } else if (g_screen == ScreenMode::SETTINGS) {
    // Jump to HUD ONLY after manual connect succeeds & live JK 0x02 telemetry is confirmed!
    if (bleCtrl.connectOpState == ConnectOpState::SUCCESS) {
      bleCtrl.copySnapshot(g_uiSnap);
      g_uiScanCount = bleCtrl.copyScanList(g_uiScanList, g_uiConnMac);
      renderSettingsPage(nowMs, false);
      vTaskDelay(pdMS_TO_TICKS(220));
      bleCtrl.clearConnectOpState();
      g_tripStartMs = millis();
      enterDashboard(true);
      return;
    }

    uint32_t subInt = (bleCtrl.connectOpState == ConnectOpState::CONNECTING) ? 180u : 250u;
    if (safeElapsedMs(nowMs, g_lastSubDrawMs) >= subInt) {
      g_lastSubDrawMs = nowMs;
      g_uiScanCount = bleCtrl.copyScanList(g_uiScanList, g_uiConnMac);
      renderSettingsPage(nowMs, false);
    }
  }

  vTaskDelay(pdMS_TO_TICKS(4));
}
