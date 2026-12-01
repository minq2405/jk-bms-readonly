#pragma once
#include <Arduino.h>
#include <LovyanGFX.hpp>

// Hardware-verified ESP32-2432S024R (CYD 2.4" 320x240 ST7789 + XPT2046 shared SPI2_HOST)
static constexpr int PIN_BOOT_BTN  = 0;
static constexpr int PIN_RGB_R     = 4;
static constexpr int PIN_RGB_G     = 16;
static constexpr int PIN_RGB_B     = 17;
static constexpr int PIN_LDR       = 34;
static constexpr int PIN_TOUCH_IRQ = 36;

class LGFX_CYD24R : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789  _panel;
  lgfx::Bus_SPI       _bus;
  lgfx::Light_PWM     _light;
  lgfx::Touch_XPT2046 _touch;

public:
  LGFX_CYD24R() {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = SPI2_HOST;
      cfg.spi_mode    = 0;
      cfg.freq_write  = 40000000;
      cfg.freq_read   = 16000000;
      cfg.spi_3wire   = false;
      cfg.use_lock    = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk    = 14;
      cfg.pin_mosi    = 13;
      cfg.pin_miso    = 12;
      cfg.pin_dc      = 2;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs           = 15;
      cfg.pin_rst          = -1;
      cfg.pin_busy         = -1;
      cfg.memory_width     = 240;
      cfg.memory_height    = 320;
      cfg.panel_width      = 240;
      cfg.panel_height     = 320;
      cfg.offset_x         = 0;
      cfg.offset_y         = 0;
      cfg.offset_rotation  = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits  = 1;
      cfg.readable         = false;
      cfg.invert           = false;
      cfg.rgb_order        = false;
      cfg.dlen_16bit       = false;
      cfg.bus_shared       = true;
      _panel.config(cfg);
    }
    {
      auto cfg = _light.config();
      cfg.pin_bl      = 27;
      cfg.invert      = false;
      cfg.freq        = 12000;
      cfg.pwm_channel = 7;
      _light.config(cfg);
      _panel.setLight(&_light);
    }
    {
      auto cfg = _touch.config();
      cfg.x_min           = 3650;
      cfg.x_max           = 220;
      cfg.y_min           = 3795;
      cfg.y_max           = 330;
      cfg.pin_int         = PIN_TOUCH_IRQ; // GPIO 36 active-LOW IRQ -> zero SPI2 bus contention when idle!
      cfg.bus_shared      = true;
      cfg.offset_rotation = 1;
      cfg.spi_host        = SPI2_HOST;
      cfg.freq            = 2500000;
      cfg.pin_sclk        = 14;
      cfg.pin_mosi        = 13;
      cfg.pin_miso        = 12;
      cfg.pin_cs          = 33;
      _touch.config(cfg);
      _panel.setTouch(&_touch);
    }
    setPanel(&_panel);
  }
};
