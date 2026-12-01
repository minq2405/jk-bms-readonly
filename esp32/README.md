# JK BMS Read-Only Display Firmware (ESP32-2432S024R)

Strictly read-only BLE telemetry HUD for Jikong (JK) BMS on the **Sunton ESP32-2432S024R** (CYD 2.4" 320×240 ST7789 + XPT2046 resistive touch, ESP32-D0WD-V3, 4 MB Flash).

## Contents

- `jk_bms_esp32_display/` — Production firmware (`v1.1.0`):
  - Strictly read-only JK BMS protocol (`0x97` Device Info & `0x96` Cell/Telemetry Info, auto-detects `JK02_32S` / `JK02_24S`)
  - Parallel boot direct-connect using NVS `savedMac` + `savedAddrType`
  - 1024 B CRC8-first RX reassembler (MTU=247 safe), 15–30 ms connection interval, 5.0 s supervision timeout, live RSSI polling, instant Cancel/Disconnect
  - Hardware `T_IRQ` (GPIO 36) touch interrupt with default boot touch-lock (`BOOT` short-press toggles lock; long-press 1.2 s unlocks & opens Settings)
  - Fast split-hash SDF SOC ring (zero `atan2f`), 3 tap modes (`A/IDLE/CHG`, `kWh/Wh`, `RSSI`), `T1 -> T2` temperature fallback, Row 5 trip timer + BMS error badge, full-height pure Cells screen (up to 32S), Settings screen (`DISC`/`CANCEL`, `ROT 180`, `BL: 100%/60%/25%/AUTO`)
- `step1b_full_hw_test/` — Hardware diagnostic & 4-corner XPT2046 touch calibration sketch (writes NVS `"hwtest"/"tcal"` used as fallback calibration by the main firmware).

## Hardware Pinout (`ESP32-2432S024R`)

| Peripheral | GPIO | Notes |
| :--- | :--- | :--- |
| ST7789 TFT + XPT2046 Touch (`SPI2_HOST`) | `SCLK=14`, `MOSI=13`, `MISO=12` | Shared SPI2 bus |
| TFT Control | `CS=15`, `DC=2`, `RST=-1`, `BL=27` | PWM backlight |
| Touch Control | `CS=33`, `T_IRQ=36` | Active-LOW interrupt |
| BOOT Button | `GPIO 0` | Short: Touch Lock toggle / Long (1.2 s): Settings |
| Onboard RGB LED | `R=4`, `G=16`, `B=17` | Active-LOW |
| Ambient Light Sensor (LDR) | `GPIO 34` | Used in `BL: AUTO` mode |

## Build Requirements

- **Board Package:** `esp32` Arduino Core `3.2.1`
- **Libraries:**
  - `LovyanGFX` (`1.3.1`)
  - `NimBLE-Arduino` (`2.6.0`)
  - `AnimatedGIF` (`2.2.0`)
- **Arduino IDE Settings:**
  - Board: `ESP32 Dev Module`
  - Partition Scheme: `Huge APP (3MB No OTA/1MB SPIFFS)`
  - Upload Speed: `921600` (or `460800`)

### Compile with `arduino-cli`

```powershell
arduino-cli compile `
  --fqbn esp32:esp32:esp32:PartitionScheme=huge_app `
  --warnings all `
  esp32/jk_bms_esp32_display
```
