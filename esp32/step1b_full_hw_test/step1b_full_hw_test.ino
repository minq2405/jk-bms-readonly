/*
 * Step 1B: Full Hardware Diagnostic for ESP32-2432S024R (ST7789 + XPT2046 + NimBLE)
 *
 * Verified hardware config:
 *   - Board: Sunton ESP32-2432S024R (single USB-C, CH340C, ESP32-D0WD-V3, 4MB Flash)
 *   - Display: ST7789 240x320, ROT=3 (USB-C left, LED right), INV=0, rgb_order=false
 *     SPI2_HOST: MOSI=13, MISO=12, SCLK=14, CS=15, DC=2, RST=-1, BL=27 (PWM)
 *   - Resistive Touch (XPT2046, verified SHARED SPI2 bus):
 *     - SPI2_HOST (14,13,12), CS=33, bus_shared=true, T_IRQ=36
 *     - Built-in 4-corner calibration ([CAL] button) saved in NVS ("hwtest"/"tcal")
 *   - Onboard Peripherals:
 *     - RGB LED (active LOW): R=4, G=16, B=17
 *     - LDR (ambient light): GPIO 34
 *     - BOOT Button (GPIO 0): Short press = Touch Lock ON/OFF | Long press (>=700ms) = BLE Rescan
 *     - NVS Flash (Preferences "hwtest") + NimBLE 3s BLE Scan (Read-Only)
 *
 * Arduino IDE settings:
 *   - Board: ESP32 Dev Module
 *   - Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)
 *   - Upload Speed: 921600 (or 460800)
 *   - Serial Monitor: 115200 baud
 */

#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <algorithm>
#include <cctype>
#include <vector>

// Display & peripheral pins
static constexpr int PIN_TFT_MISO = 12;
static constexpr int PIN_TFT_MOSI = 13;
static constexpr int PIN_TFT_SCLK = 14;
static constexpr int PIN_TFT_CS   = 15;
static constexpr int PIN_TFT_DC   = 2;
static constexpr int PIN_TFT_RST  = -1;
static constexpr int PIN_TFT_BL   = 27;

// Touch pins (verified SHARED bus on ESP32-2432S024R)
static constexpr int PIN_TOUCH_CS  = 33;
static constexpr int PIN_TOUCH_IRQ = 36;

// Onboard peripherals
static constexpr int PIN_LED_R    = 4;
static constexpr int PIN_LED_G    = 16;
static constexpr int PIN_LED_B    = 17;
static constexpr int PIN_LDR      = 34;
static constexpr int PIN_BOOT_BTN = 0;

// UI geometry (320x240 landscape)
static constexpr int16_t BTN_BL_X   = 216;
static constexpr int16_t BTN_BL_Y   = 30;
static constexpr int16_t BTN_BL_W   = 45;
static constexpr int16_t BTN_CAL_X  = 265;
static constexpr int16_t BTN_CAL_Y  = 30;
static constexpr int16_t BTN_CAL_W  = 45;
static constexpr int16_t BTN_W      = 94;
static constexpr int16_t BTN_H      = 28;
static constexpr int16_t BTN_BLE_X  = 216;
static constexpr int16_t BTN_BLE_Y  = 64;

static constexpr int16_t PAD_X      = 216;
static constexpr int16_t PAD_Y      = 108;
static constexpr int16_t PAD_W      = 94;
static constexpr int16_t PAD_H      = 94;

// Color palette (pure OLED black background)
static uint16_t colCyan()    { return 0x25FD; } // ~#22d3ee
static uint16_t colGreen()   { return 0x262B; } // ~#22c55e
static uint16_t colAmber()   { return 0xFCE0; } // ~#f59e0b
static uint16_t colRed()     { return 0xF948; } // ~#ef4444
static uint16_t colSlate()   { return 0x9517; } // ~#94a3b8
static uint16_t colMuted()   { return 0x63AD; } // ~#64748b
static uint16_t colDivider() { return 0x18E3; } // ~#1f2937
static uint16_t colBtnFill() { return 0x10A3; } // ~#111827
static uint16_t colBtnEdge() { return 0x39E7; } // ~#374151

static lgfx::Touch_XPT2046 g_touchShared;

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 _panel_instance;
  lgfx::Bus_SPI      _bus_instance;
  lgfx::Light_PWM    _light_instance;

public:
  LGFX(void) {
    {
      auto cfg = _bus_instance.config();
      cfg.spi_host    = SPI2_HOST;
      cfg.spi_mode    = 0;
      cfg.freq_write  = 40000000;
      cfg.freq_read   = 16000000;
      cfg.spi_3wire   = false;
      cfg.use_lock    = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk    = PIN_TFT_SCLK;
      cfg.pin_mosi    = PIN_TFT_MOSI;
      cfg.pin_miso    = PIN_TFT_MISO;
      cfg.pin_dc      = PIN_TFT_DC;
      _bus_instance.config(cfg);
      _panel_instance.setBus(&_bus_instance);
    }

    {
      auto cfg = _panel_instance.config();
      cfg.pin_cs           = PIN_TFT_CS;
      cfg.pin_rst          = PIN_TFT_RST;
      cfg.pin_busy         = -1;
      cfg.panel_width      = 240;
      cfg.panel_height     = 320;
      cfg.memory_width     = 240;
      cfg.memory_height    = 320;
      cfg.offset_x         = 0;
      cfg.offset_y         = 0;
      cfg.offset_rotation  = 0;
      cfg.dummy_read_pixel = 16;
      cfg.dummy_read_bits  = 1;
      cfg.readable         = true;
      cfg.invert           = false;
      cfg.rgb_order        = false;
      cfg.dlen_16bit       = false;
      cfg.bus_shared       = true;
      _panel_instance.config(cfg);
    }

    {
      auto cfg = _light_instance.config();
      cfg.pin_bl      = PIN_TFT_BL;
      cfg.invert      = false;
      cfg.freq        = 12000;
      cfg.pwm_channel = 7;
      _light_instance.config(cfg);
      _panel_instance.setLight(&_light_instance);
    }

    {
      auto cfg = g_touchShared.config();
      cfg.spi_host        = SPI2_HOST;
      cfg.pin_sclk        = PIN_TFT_SCLK;
      cfg.pin_mosi        = PIN_TFT_MOSI;
      cfg.pin_miso        = PIN_TFT_MISO;
      cfg.pin_cs          = PIN_TOUCH_CS;
      cfg.pin_int         = -1;
      cfg.bus_shared      = true;
      cfg.freq            = 2500000;
      cfg.x_min           = 3650;
      cfg.x_max           = 220;
      cfg.y_min           = 3795;
      cfg.y_max           = 330;
      cfg.offset_rotation = 1;
      g_touchShared.config(cfg);
      _panel_instance.setTouch(&g_touchShared);
    }

    setPanel(&_panel_instance);
  }
};

static LGFX tft;
static LGFX_Sprite g_rowSpr(&tft);
static LGFX_Sprite g_hdrSpr(&tft);

static uint32_t g_bootCount = 0;
static uint16_t g_calData[8] = {0};
static bool     g_hasNvsCal = false;
static bool     g_touchLocked = false;
static uint8_t  g_blLevelIdx = 0;
static constexpr uint8_t kBlValues[3]  = {255, 128, 38};
static constexpr uint8_t kBlPercents[3] = {100, 50, 15};

static bool     g_lastIrqLow = false;
static uint16_t g_lastRawX = 0;
static uint16_t g_lastRawY = 0;
static int16_t  g_lastScrX = -1;
static int16_t  g_lastScrY = -1;
static bool     g_hasTouchSample = false;
static int      g_lastLdr = 0;
static uint32_t g_lastHeapKb = 0;

static bool containsCaseInsensitive(const String& haystack, const char* needle) {
  String h = haystack;
  h.toUpperCase();
  String n(needle);
  n.toUpperCase();
  return h.indexOf(n) >= 0;
}

// Atomic sprite push eliminates black-flash flicker on live updates
static void pushRowText(int16_t screenY, const char* text, uint16_t color) {
  g_rowSpr.fillSprite(TFT_BLACK);
  g_rowSpr.setFont(&lgfx::fonts::Font2);
  g_rowSpr.setTextDatum(lgfx::top_left);
  g_rowSpr.setTextColor(color, TFT_BLACK);
  g_rowSpr.drawString(text, 2, 2);
  g_rowSpr.pushSprite(6, screenY);
}

static void drawHeaderStats() {
  char buf[32];
  uint32_t heapKb = ESP.getFreeHeap() / 1024;
  g_lastHeapKb = heapKb;
  snprintf(buf, sizeof(buf), "NVS:#%lu %luKB",
           static_cast<unsigned long>(g_bootCount),
           static_cast<unsigned long>(heapKb));

  g_hdrSpr.fillSprite(TFT_BLACK);
  g_hdrSpr.setFont(&lgfx::fonts::Font2);
  g_hdrSpr.setTextDatum(lgfx::top_right);
  g_hdrSpr.setTextColor(colCyan(), TFT_BLACK);
  g_hdrSpr.drawString(buf, 156, 2);
  g_hdrSpr.pushSprite(156, 2);
}

static void drawTouchStateRow() {
  char buf[36];
  if (g_touchLocked) {
    snprintf(buf, sizeof(buf), "TOUCH:LOCKED");
  } else {
    snprintf(buf, sizeof(buf), "TOUCH:ON [%s]", g_hasNvsCal ? "SHARED/CAL" : "SHARED");
  }
  uint16_t color = g_touchLocked ? colRed() : colGreen();
  pushRowText(27, buf, color);
}

static void drawTouchCoordsRows() {
  char rawBuf[36];
  char xyBuf[36];
  if (g_hasTouchSample) {
    snprintf(rawBuf, sizeof(rawBuf), "IRQ36:%s RAW:%u,%u",
             g_lastIrqLow ? "LO" : "HI", g_lastRawX, g_lastRawY);
    snprintf(xyBuf, sizeof(xyBuf), "XY:%d,%d  RGB:OK", g_lastScrX, g_lastScrY);
  } else {
    snprintf(rawBuf, sizeof(rawBuf), "IRQ36:%s RAW:----,----",
             g_lastIrqLow ? "LO" : "HI");
    snprintf(xyBuf, sizeof(xyBuf), "XY:---,---  RGB:OK");
  }
  pushRowText(45, rawBuf, TFT_WHITE);
  pushRowText(63, xyBuf, colCyan());
}

static void drawLdrRow() {
  char buf[32];
  snprintf(buf, sizeof(buf), "LDR(IO34): %d", g_lastLdr);
  pushRowText(81, buf, colSlate());
}

static void drawButtons(bool bleScanning) {
  char blBuf[16];
  snprintf(blBuf, sizeof(blBuf), "%u%%", kBlPercents[g_blLevelIdx]);

  tft.startWrite();
  tft.fillRoundRect(BTN_BL_X, BTN_BL_Y, BTN_BL_W, BTN_H, 4, colBtnFill());
  tft.drawRoundRect(BTN_BL_X, BTN_BL_Y, BTN_BL_W, BTN_H, 4, colBtnEdge());
  tft.setFont(&lgfx::fonts::Font2);
  tft.setTextDatum(lgfx::middle_center);
  tft.setTextColor(TFT_WHITE, colBtnFill());
  tft.drawString(blBuf, BTN_BL_X + BTN_BL_W / 2, BTN_BL_Y + BTN_H / 2);

  tft.fillRoundRect(BTN_CAL_X, BTN_CAL_Y, BTN_CAL_W, BTN_H, 4, colBtnFill());
  tft.drawRoundRect(BTN_CAL_X, BTN_CAL_Y, BTN_CAL_W, BTN_H, 4, g_hasNvsCal ? colGreen() : colAmber());
  tft.setTextColor(g_hasNvsCal ? colGreen() : colAmber(), colBtnFill());
  tft.drawString("CAL", BTN_CAL_X + BTN_CAL_W / 2, BTN_CAL_Y + BTN_H / 2);

  uint16_t bleFill = bleScanning ? colAmber() : colBtnFill();
  uint16_t bleText = bleScanning ? TFT_BLACK : colCyan();
  tft.fillRoundRect(BTN_BLE_X, BTN_BLE_Y, BTN_W, BTN_H, 4, bleFill);
  tft.drawRoundRect(BTN_BLE_X, BTN_BLE_Y, BTN_W, BTN_H, 4, bleScanning ? colAmber() : colBtnEdge());
  tft.setTextColor(bleText, bleFill);
  tft.drawString(bleScanning ? "SCANNING" : "BLE SCAN",
                 BTN_BLE_X + BTN_W / 2, BTN_BLE_Y + BTN_H / 2);
  tft.endWrite();
}

static void drawDrawPad() {
  tft.startWrite();
  tft.fillRect(PAD_X, PAD_Y, PAD_W, PAD_H, TFT_BLACK);
  tft.drawRect(PAD_X, PAD_Y, PAD_W, PAD_H, colBtnEdge());
  tft.setFont(&lgfx::fonts::Font0);
  tft.setTextDatum(lgfx::top_center);
  tft.setTextColor(colMuted(), TFT_BLACK);
  tft.drawString("DRAW PAD", PAD_X + PAD_W / 2, PAD_Y + 4);
  tft.endWrite();
}

static void drawBleStatus(const char* statusText, uint16_t color) {
  pushRowText(105, statusText, color);
}

static void clearBleRows(bool emptyNotice) {
  tft.startWrite();
  tft.fillRect(6, 125, 204, 80, TFT_BLACK);
  if (emptyNotice) {
    tft.setFont(&lgfx::fonts::Font2);
    tft.setTextDatum(lgfx::top_left);
    tft.setTextColor(colMuted(), TFT_BLACK);
    tft.drawString("No BLE devices seen", 8, 129);
  }
  tft.endWrite();
}

static void drawBleRow(int rowIdx, const char* label, int rssi, bool isJkBms) {
  String shortLabel(label);
  if (shortLabel.length() > 14) {
    shortLabel = shortLabel.substring(0, 14);
  }
  char line[36];
  snprintf(line, sizeof(line), "%d.%s %ddB", rowIdx + 1, shortLabel.c_str(), rssi);
  pushRowText(125 + rowIdx * 19, line, isJkBms ? colGreen() : TFT_WHITE);
}

static void drawStaticChrome() {
  tft.startWrite();
  tft.fillScreen(TFT_BLACK);

  // Header title & hairline
  tft.setFont(&lgfx::fonts::Font2);
  tft.setTextDatum(lgfx::top_left);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("HW TEST 024R", 8, 4);
  tft.drawFastHLine(0, 24, 320, colDivider());

  // Middle & footer dividers
  tft.drawFastHLine(0, 102, 320, colDivider());
  tft.drawFastHLine(0, 210, 320, colDivider());

  // Footer instructions
  tft.setFont(&lgfx::fonts::Font0);
  tft.setTextDatum(lgfx::middle_center);
  tft.setTextColor(colSlate(), TFT_BLACK);
  tft.drawString("BOOT short:TouchLock | long:BLE", 160, 224);
  tft.endWrite();

  drawHeaderStats();
  drawTouchStateRow();
  drawTouchCoordsRows();
  drawLdrRow();
  drawButtons(false);
  drawDrawPad();
  drawBleStatus("BLE: ready", colSlate());
}

static void runBleScan() {
  drawButtons(true);
  drawBleStatus("BLE: scanning 3s...", colAmber());
  Serial.println("[BLE] Starting 3000ms active scan...");

  NimBLEScan* pScan = NimBLEDevice::getScan();
  pScan->setActiveScan(true);
  pScan->setInterval(100);
  pScan->setWindow(99);

  NimBLEScanResults results = pScan->getResults(3000, false);
  const int count = results.getCount();

  struct BleEntry {
    String label;
    String mac;
    int rssi;
    bool isJkBms;
  };

  const NimBLEUUID jkSvcUuid(static_cast<uint16_t>(0xFFE0));
  std::vector<BleEntry> list;
  list.reserve(count);

  for (int i = 0; i < count; ++i) {
    const NimBLEAdvertisedDevice* dev = results.getDevice(i);
    if (!dev) continue;

    String mac(dev->getAddress().toString().c_str());
    String name(dev->getName().c_str());
    bool isJk = dev->isAdvertisingService(jkSvcUuid) || containsCaseInsensitive(name, "JK");

    BleEntry entry;
    entry.mac = mac;
    entry.rssi = dev->getRSSI();
    entry.isJkBms = isJk;
    if (name.length() > 0) {
      entry.label = name;
    } else if (mac.length() >= 8) {
      entry.label = mac.substring(mac.length() - 8);
    } else {
      entry.label = mac;
    }
    list.push_back(entry);
  }

  pScan->clearResults();

  std::sort(list.begin(), list.end(), [](const BleEntry& a, const BleEntry& b) {
    if (a.isJkBms != b.isJkBms) return a.isJkBms;
    return a.rssi > b.rssi;
  });

  Serial.printf("[BLE] Scan complete: %d device(s), FreeHeap=%lu KB\n",
                count, static_cast<unsigned long>(ESP.getFreeHeap() / 1024));
  for (size_t i = 0; i < list.size(); ++i) {
    const BleEntry& e = list[i];
    Serial.printf("  #%u MAC=%s RSSI=%ddB%s Name=%s\n",
                  static_cast<unsigned>(i + 1),
                  e.mac.c_str(),
                  e.rssi,
                  e.isJkBms ? " [JK/FFE0]" : "",
                  e.label.c_str());
  }

  drawButtons(false);
  char hdr[32];
  snprintf(hdr, sizeof(hdr), "BLE: %d found (top 4)", count);
  drawBleStatus(hdr, count > 0 ? colGreen() : colAmber());
  clearBleRows(list.empty());
  const int showCount = std::min<int>(4, static_cast<int>(list.size()));
  for (int i = 0; i < showCount; ++i) {
    drawBleRow(i, list[i].label.c_str(), list[i].rssi, list[i].isJkBms);
  }
  drawHeaderStats();
}

static void cycleBacklight() {
  g_blLevelIdx = (g_blLevelIdx + 1) % 3;
  tft.setBrightness(kBlValues[g_blLevelIdx]);
  Serial.printf("[BL] Brightness=%u%% (pwm=%u)\n", kBlPercents[g_blLevelIdx], kBlValues[g_blLevelIdx]);
  drawButtons(false);
}

static void blinkRgbBootCheck() {
  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT);
  pinMode(PIN_LED_B, OUTPUT);
  const int pins[3] = {PIN_LED_R, PIN_LED_G, PIN_LED_B};
  for (int i = 0; i < 3; ++i) {
    digitalWrite(PIN_LED_R, HIGH);
    digitalWrite(PIN_LED_G, HIGH);
    digitalWrite(PIN_LED_B, HIGH);
    digitalWrite(pins[i], LOW);  // Active LOW
    delay(120);
  }
  digitalWrite(PIN_LED_R, HIGH);
  digitalWrite(PIN_LED_G, HIGH);
  digitalWrite(PIN_LED_B, HIGH);
}

static uint_fast8_t readActiveTouch(lgfx::touch_point_t* tp, uint16_t* rawXOut, uint16_t* rawYOut) {
  uint_fast8_t n = tft.getTouchRaw(tp, 1);
  if (n > 0) {
    *rawXOut = static_cast<uint16_t>(tp->x);
    *rawYOut = static_cast<uint16_t>(tp->y);
    tft.convertRawXY(tp, 1);
    if (tp->x < 0) tp->x = 0;
    if (tp->x >= 320) tp->x = 319;
    if (tp->y < 0) tp->y = 0;
    if (tp->y >= 240) tp->y = 239;
  }
  return n;
}

static void runTouchCalibration() {
  Serial.println("[CAL] Starting 4-corner touch calibration...");
  tft.fillScreen(TFT_BLACK);
  tft.setFont(&lgfx::fonts::Font2);
  tft.setTextDatum(lgfx::middle_center);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("TAP 4 CORNER ARROWS", 160, 120);

  tft.calibrateTouch(g_calData, colCyan(), static_cast<uint16_t>(TFT_BLACK), 18);

  Preferences prefs;
  if (prefs.begin("hwtest", false)) {
    prefs.putBytes("tcal", g_calData, sizeof(g_calData));
    prefs.end();
  }
  g_hasNvsCal = true;

  Serial.print("[CAL] Saved 8 values:");
  for (int i = 0; i < 8; ++i) {
    Serial.printf(" %u", g_calData[i]);
  }
  Serial.println();

  g_hasTouchSample = false;
  drawStaticChrome();
}

void setup() {
  Serial.begin(115200);
  delay(250);
  Serial.println("\n=== ESP32-2432S024R Step 1B Full Hardware Test ===");

  blinkRgbBootCheck();

  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  pinMode(PIN_TOUCH_IRQ, INPUT);
  pinMode(PIN_LDR, INPUT);

  tft.init();
  tft.setRotation(3);  // Landscape with USB-C on left, LED on right
  tft.invertDisplay(false);
  tft.setBrightness(kBlValues[g_blLevelIdx]);

  // Increment boot count and restore saved 4-corner calibration from NVS Flash
  Preferences prefs;
  if (prefs.begin("hwtest", false)) {
    g_bootCount = prefs.getUInt("boot_cnt", 0) + 1;
    prefs.putUInt("boot_cnt", g_bootCount);
    if (prefs.getBytesLength("tcal") == sizeof(g_calData) &&
        prefs.getBytes("tcal", g_calData, sizeof(g_calData)) == sizeof(g_calData)) {
      tft.setTouchCalibrate(g_calData);
      g_hasNvsCal = true;
    }
    prefs.end();
  }
  Serial.printf("[NVS] boot_cnt=%lu\n", static_cast<unsigned long>(g_bootCount));
  if (g_hasNvsCal) {
    Serial.print("[CAL] Loaded from NVS:");
    for (int i = 0; i < 8; ++i) {
      Serial.printf(" %u", g_calData[i]);
    }
    Serial.println();
  } else {
    Serial.println("[CAL] Using default fallback bounds (tap CAL button to calibrate)");
  }

  g_hdrSpr.setColorDepth(16);
  g_hdrSpr.createSprite(160, 20);
  g_rowSpr.setColorDepth(16);
  g_rowSpr.createSprite(204, 20);

  g_lastIrqLow = (digitalRead(PIN_TOUCH_IRQ) == LOW);
  g_lastLdr = analogRead(PIN_LDR);

  drawStaticChrome();

  NimBLEDevice::init("JK-ESP32-TEST");
  Serial.printf("[SYS] FreeHeap after BLE init: %lu KB\n",
                static_cast<unsigned long>(ESP.getFreeHeap() / 1024));

  runBleScan();
}

void loop() {
  const uint32_t now = millis();

  // BOOT button: short release (40..699ms) = toggle Touch Lock, long hold (>=700ms) = BLE Rescan
  static bool btnDown = false;
  static bool longTriggered = false;
  static uint32_t btnDownMs = 0;
  const bool rawBtnDown = (digitalRead(PIN_BOOT_BTN) == LOW);

  if (rawBtnDown && !btnDown) {
    btnDown = true;
    longTriggered = false;
    btnDownMs = now;
  } else if (rawBtnDown && btnDown && !longTriggered && (now - btnDownMs >= 700)) {
    longTriggered = true;
    Serial.println("[BOOT] Long press -> BLE rescan");
    runBleScan();
  } else if (!rawBtnDown && btnDown) {
    const uint32_t heldMs = now - btnDownMs;
    btnDown = false;
    if (!longTriggered && heldMs >= 40) {
      g_touchLocked = !g_touchLocked;
      Serial.printf("[BOOT] Short press -> TouchLock=%s\n", g_touchLocked ? "ON" : "OFF");
      drawTouchStateRow();
    }
  }

  // Update IRQ36 state indicator cleanly when it changes even without active lock
  bool irqChanged = false;
  const bool irqNowLow = (digitalRead(PIN_TOUCH_IRQ) == LOW);
  if (irqNowLow != g_lastIrqLow) {
    g_lastIrqLow = irqNowLow;
    irqChanged = true;
  }

  // Poll XPT2046 every 30ms unless touch is locked
  static uint32_t lastTouchPollMs = 0;
  static uint32_t lastSerialTouchMs = 0;
  static uint32_t lastBtnTapMs = 0;
  bool touchUpdated = false;

  if (!g_touchLocked && (now - lastTouchPollMs >= 30)) {
    lastTouchPollMs = now;
    lgfx::touch_point_t tp;
    uint16_t rx = 0;
    uint16_t ry = 0;
    if (readActiveTouch(&tp, &rx, &ry) > 0) {
      if (!g_hasTouchSample || rx != g_lastRawX || ry != g_lastRawY ||
          tp.x != g_lastScrX || tp.y != g_lastScrY) {
        g_hasTouchSample = true;
        g_lastRawX = rx;
        g_lastRawY = ry;
        g_lastScrX = tp.x;
        g_lastScrY = tp.y;
        touchUpdated = true;
      }

      if (now - lastSerialTouchMs >= 150) {
        lastSerialTouchMs = now;
        Serial.printf("TOUCH [SHARED] raw=(%u,%u) xy=(%d,%d) IRQ36=%s\n",
                      rx, ry, tp.x, tp.y, irqNowLow ? "LO" : "HI");
      }

      // Draw pad dot (clamped strictly inside draw pad border)
      if (tp.x >= PAD_X + 2 && tp.x <= PAD_X + PAD_W - 3 &&
          tp.y >= PAD_Y + 14 && tp.y <= PAD_Y + PAD_H - 3) {
        tft.fillRect(tp.x - 1, tp.y - 1, 3, 3, colCyan());
      } else if (now - lastBtnTapMs >= 350) {
        if (tp.x >= BTN_BL_X && tp.x <= BTN_BL_X + BTN_BL_W &&
            tp.y >= BTN_BL_Y && tp.y <= BTN_BL_Y + BTN_H) {
          lastBtnTapMs = now;
          cycleBacklight();
        } else if (tp.x >= BTN_CAL_X && tp.x <= BTN_CAL_X + BTN_CAL_W &&
                   tp.y >= BTN_CAL_Y && tp.y <= BTN_CAL_Y + BTN_H) {
          runTouchCalibration();
          lastBtnTapMs = millis();
          touchUpdated = false;
        } else if (tp.x >= BTN_BLE_X && tp.x <= BTN_BLE_X + BTN_W &&
                   tp.y >= BTN_BLE_Y && tp.y <= BTN_BLE_Y + BTN_H) {
          lastBtnTapMs = now;
          runBleScan();
        }
      }
    }
  }

  if (irqChanged || touchUpdated) {
    drawTouchCoordsRows();
  }

  // Update LDR every 500ms (with >=12 ADC hysteresis to prevent noise flicker)
  static uint32_t lastLdrMs = 0;
  if (now - lastLdrMs >= 500) {
    lastLdrMs = now;
    int val = analogRead(PIN_LDR);
    if (abs(val - g_lastLdr) >= 12) {
      g_lastLdr = val;
      drawLdrRow();
    }
  }

  // Refresh free heap readout every 2000ms
  static uint32_t lastHeapMs = 0;
  if (now - lastHeapMs >= 2000) {
    lastHeapMs = now;
    uint32_t heapKb = ESP.getFreeHeap() / 1024;
    if (heapKb != g_lastHeapKb) {
      drawHeaderStats();
    }
  }
}
