// LovyanGFX config for the ESP32-2432S028R "Cheap Yellow Display" (CYD).
#pragma once
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

// Some CYD batches ship an ST7789 panel instead of ILI9341. If colors look
// inverted / the image is garbled, build with:  make PANEL=st7789
#ifdef CYD_PANEL_ST7789
using PanelT = lgfx::Panel_ST7789;
constexpr bool kInvertDefault = true;
#else
using PanelT = lgfx::Panel_ILI9341;
constexpr bool kInvertDefault = false;
#endif
// Colour inversion varies between CYD batches even for the same driver chip. If black shows as white
// (a photo-negative picture), flip it with:  make upload INVERT=0  (or INVERT=1)
#ifdef CYD_INVERT
constexpr bool kInvert = CYD_INVERT;
#else
constexpr bool kInvert = kInvertDefault;
#endif

class LGFX : public lgfx::LGFX_Device {
  PanelT _panel;
  lgfx::Bus_SPI _bus;
  lgfx::Light_PWM _light;
  lgfx::Touch_XPT2046 _touch;

 public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = 14;
      cfg.pin_mosi = 13;
      cfg.pin_miso = 12;
      cfg.pin_dc = 2;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = 15;
      cfg.pin_rst = -1;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = true;
      cfg.invert = kInvert;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    {
      auto cfg = _light.config();
      cfg.pin_bl = 21;
      cfg.invert = false;
      cfg.freq = 44100;
      cfg.pwm_channel = 7;
      _light.config(cfg);
      _panel.setLight(&_light);
    }
    {
      auto cfg = _touch.config();
      cfg.x_min = 300;
      cfg.x_max = 3900;
      cfg.y_min = 200;
      cfg.y_max = 3700;
      cfg.pin_int = 36;
      cfg.bus_shared = false;
      cfg.offset_rotation = 0;
      cfg.spi_host = SPI3_HOST;
      cfg.freq = 1000000;
      cfg.pin_sclk = 25;
      cfg.pin_mosi = 32;
      cfg.pin_miso = 39;
      cfg.pin_cs = 33;
      _touch.config(cfg);
      _panel.setTouch(&_touch);
    }
    setPanel(&_panel);
  }

  // Change the display write clock at runtime (used by the BIOS bus self-test).
  void busClock(uint32_t hz) { _bus.setClock(hz); }
};
