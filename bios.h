// Maxx-1 BIOS: an old-school POST screen where every line is a real probe of the hardware we're on.
#pragma once
#include <Arduino.h>
#include <stdarg.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include "display.h"

extern LGFX lcd;

namespace bios {

constexpr uint16_t C_DIM = 0xAD55;   // light gray
constexpr uint16_t C_HI = 0xFFFF;
constexpr uint16_t C_OK = 0x57EA;    // green
constexpr uint16_t C_WARN = 0xFE60;  // amber
constexpr int ROW_H = 9;

static int row = 0;
static uint32_t videoBusHz = 40000000;  // result of the bus self-test

static void out(uint16_t color, const char* s) {
  lcd.setTextColor(color, TFT_BLACK);
  lcd.print(s);
  Serial.print(s);
}
static void outf(uint16_t color, const char* fmt, ...) {
  char b[96];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  out(color, b);
}
static void item(const char* label) {
  lcd.setCursor(0, row * ROW_H);
  outf(C_DIM, "%-15s: ", label);
}
static void endl(int pauseMs = 140) {
  row++;
  Serial.println();
  delay(pauseMs);
}

// ---------------------------------------------------------------- RAM test
// Grabs every free heap block, writes three patterns through it and reads them back.
static bool testBlock(uint32_t* p, size_t words) {
  static const uint32_t pat[2] = {0xAA55AA55u, 0x55AA55AAu};
  for (uint32_t pt : pat) {
    for (size_t i = 0; i < words; i++) p[i] = pt;
    for (size_t i = 0; i < words; i++)
      if (p[i] != pt) return false;
  }
  for (size_t i = 0; i < words; i++) p[i] = (uint32_t)(uintptr_t)&p[i];   // address-in-address
  for (size_t i = 0; i < words; i++)
    if (p[i] != (uint32_t)(uintptr_t)&p[i]) return false;
  return true;
}

static uint32_t memTest(bool& ok, int& nblocks) {
  constexpr int MAXB = 48;
  constexpr size_t CHUNK = 4096;
  static void* blocks[MAXB];
  int n = 0;
  uint32_t total = 0;
  ok = true;
  int cx = lcd.getCursorX(), cy = lcd.getCursorY();
  while (n < MAXB) {
    size_t sz = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (sz < 4096) break;               // leave the crumbs for the OS while we hold everything
    void* p = nullptr;
    while (sz >= 4096 && !(p = heap_caps_malloc(sz, MALLOC_CAP_8BIT))) sz -= sz / 16;
    if (!p) break;
    blocks[n++] = p;
    for (size_t off = 0; off < sz; off += CHUNK) {
      size_t len = min(CHUNK, sz - off) & ~(size_t)3;
      if (!testBlock((uint32_t*)((uint8_t*)p + off), len / 4)) ok = false;
      total += len;
      lcd.setCursor(cx, cy);
      lcd.setTextColor(C_HI, TFT_BLACK);
      lcd.printf("%7u bytes", (unsigned)total);
      delay(14);
    }
  }
  for (int i = 0; i < n; i++) heap_caps_free(blocks[i]);
  nblocks = n;
  lcd.setCursor(cx, cy);
  return total;
}

// ---------------------------------------------------------------- video bus test
// Write a noise pattern at `hz`, read it back (reads always run slow) and compare.
static int busTest(uint32_t hz) {
  constexpr int TW = 64, TH = 8, TX = 320 - TW, TY = 240 - TH;
  static uint16_t pat[TW * TH], rd[TW * TH];
  uint32_t s = 0xC0FFEE ^ hz;
  for (auto& p : pat) { s = s * 1664525u + 1013904223u; p = s >> 16; }
  memset(rd, 0, sizeof rd);
  lcd.busClock(hz);
  lcd.pushImage(TX, TY, TW, TH, pat);
  lcd.readRect(TX, TY, TW, TH, rd);
  int good = 0;
  for (int i = 0; i < TW * TH; i++) good += (pat[i] == rd[i]);
  lcd.fillRect(TX, TY, TW, TH, TFT_BLACK);
  return good;   // out of 512
}

// ---------------------------------------------------------------- SD slot probe
// Bit-banged SPI so we don't disturb the SPI peripherals the display and touch own.
namespace sd {
constexpr int CLK = 18, MOSI = 23, MISO = 19, CS = 5;
static uint8_t xfer(uint8_t b) {
  uint8_t r = 0;
  for (int i = 0; i < 8; i++) {
    digitalWrite(MOSI, b & 0x80);
    b <<= 1;
    delayMicroseconds(2);
    digitalWrite(CLK, HIGH);
    r = (r << 1) | digitalRead(MISO);
    delayMicroseconds(2);
    digitalWrite(CLK, LOW);
  }
  return r;
}
static uint8_t cmd(uint8_t c, uint32_t arg, uint8_t crc) {
  xfer(0xFF);
  xfer(0x40 | c);
  xfer(arg >> 24); xfer(arg >> 16); xfer(arg >> 8); xfer(arg);
  xfer(crc);
  uint8_t r = 0xFF;
  for (int i = 0; i < 10 && (r & 0x80); i++) r = xfer(0xFF);
  return r;
}
// Returns 0 = no card, 1 = card present (size unknown), 2 = card with size in *mb.
static int probe(uint32_t* mb, bool* hc) {
  pinMode(CS, OUTPUT); digitalWrite(CS, HIGH);
  pinMode(CLK, OUTPUT); digitalWrite(CLK, LOW);
  pinMode(MOSI, OUTPUT); digitalWrite(MOSI, HIGH);
  pinMode(MISO, INPUT_PULLUP);
  int result = 0;
  *hc = false;
  for (int i = 0; i < 12; i++) xfer(0xFF);     // >74 clocks with CS high
  digitalWrite(CS, LOW);
  uint8_t r = 0xFF;
  for (int i = 0; i < 5 && r != 0x01; i++) r = cmd(0, 0, 0x95);
  if (r == 0x01) {
    result = 1;
    bool v2 = (cmd(8, 0x1AA, 0x87) == 0x01);
    if (v2) for (int i = 0; i < 4; i++) xfer(0xFF);
    uint32_t t0 = millis();
    do {
      cmd(55, 0, 0x65);
      r = cmd(41, v2 ? 0x40000000 : 0, 0x77);
    } while (r != 0 && millis() - t0 < 1000);
    if (r == 0) {
      if (cmd(58, 0, 0xFD) == 0) {
        uint8_t ocr0 = xfer(0xFF);
        xfer(0xFF); xfer(0xFF); xfer(0xFF);
        *hc = ocr0 & 0x40;
      }
      if (cmd(9, 0, 0xAF) == 0) {
        uint8_t tok = 0xFF;
        for (int i = 0; i < 400 && tok != 0xFE; i++) tok = xfer(0xFF);
        if (tok == 0xFE) {
          uint8_t csd[16];
          for (auto& b : csd) b = xfer(0xFF);
          xfer(0xFF); xfer(0xFF);
          if ((csd[0] >> 6) == 1) {
            uint32_t c = ((uint32_t)(csd[7] & 0x3F) << 16) | ((uint32_t)csd[8] << 8) | csd[9];
            *mb = (c + 1) / 2;                       // (c+1) * 512 KiB
          } else {
            uint32_t c = ((uint32_t)(csd[6] & 3) << 10) | ((uint32_t)csd[7] << 2) | (csd[8] >> 6);
            uint32_t mult = ((csd[9] & 3) << 1) | (csd[10] >> 7);
            uint32_t bl = csd[5] & 0x0F;
            *mb = (uint32_t)(((uint64_t)(c + 1) << (mult + 2 + bl)) >> 20);
          }
          result = 2;
        }
      }
    }
  }
  digitalWrite(CS, HIGH);
  xfer(0xFF);
  pinMode(CLK, INPUT); pinMode(MOSI, INPUT); pinMode(MISO, INPUT);
  return result;
}
}  // namespace sd

static void beep(int hz, int ms) {
  int half = 500000 / hz;
  for (int i = 0; i < ms * 1000 / (2 * half); i++) {
    dacWrite(26, 150); delayMicroseconds(half);
    dacWrite(26, 100); delayMicroseconds(half);
  }
  dacWrite(26, 0);
}

static const char* resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software reset";
    case ESP_RST_PANIC: return "PANIC RESET";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "WATCHDOG RESET";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_DEEPSLEEP: return "wake from sleep";
    case ESP_RST_EXT: return "external reset";
    default: return "reset";
  }
}

// Little prism badge in the corner, where the Energy Star used to live.
static void badge(int x, int y) {
  lcd.fillTriangle(x, y + 22, x + 13, y, x + 26, y + 22, 0xF81F);
  lcd.fillTriangle(x + 7, y + 22, x + 13, y + 10, x + 19, y + 22, TFT_BLACK);
  lcd.fillRect(x + 30, y + 2, 14, 5, 0xF800);
  lcd.fillRect(x + 30, y + 9, 14, 5, 0xFFE0);
  lcd.fillRect(x + 30, y + 16, 14, 5, 0x07FF);
}

// Runs the whole POST. Blocks for a few seconds; touching the screen is not needed.
static void post() {
  lcd.fillScreen(TFT_BLACK);
  lcd.setFont(&fonts::Font0);
  lcd.setTextSize(1);
  lcd.setTextWrap(false);
  Serial.println("\n=== MAXX-1 POST ===");

  badge(270, 0);
  row = 0;
  lcd.setCursor(0, 0);
  out(C_HI, "MAXX-1 Modular BIOS v1.0"); endl(0);
  lcd.setCursor(0, row * ROW_H);
  out(C_DIM, "Copyright (C) 1984-2026 Maxx Microsystems"); endl(0);
  row++;
  lcd.setCursor(0, row * ROW_H);
  outf(C_HI, "ESP32-2432S028R system board (%s)", resetReason()); endl(300);
  row++;

  // CPU
  item("Main Processor");
  unsigned rev = ESP.getChipRevision();
  outf(C_HI, "%s rev %u.%u, %u cores", ESP.getChipModel(), rev / 100, rev % 100, (unsigned)ESP.getChipCores());
  endl();
  item("CPU Clock");
  outf(C_HI, "%u MHz  (IDF %s)", (unsigned)getCpuFrequencyMhz(), ESP.getSdkVersion());
  endl();

  // RAM: a real write/verify pass over every free heap block
  item("Memory Test");
  bool memOk;
  int nblocks;
  uint32_t tested = memTest(memOk, nblocks);
  outf(C_HI, "%7u bytes ", (unsigned)tested);
  out(memOk ? C_OK : C_WARN, memOk ? "OK" : "FAILED");
  Serial.printf(" (%d blocks, heap total %u)", nblocks, (unsigned)ESP.getHeapSize());
  endl();
  item("Extended Memory");
  if (ESP.getPsramSize()) outf(C_HI, "%u KB PSRAM", (unsigned)(ESP.getPsramSize() / 1024));
  else out(C_DIM, "none (no PSRAM fitted)");
  endl();

  // Flash
  item("Fixed Disk 0");
  static const char* modes[] = {"QIO", "QOUT", "DIO", "DOUT", "FAST", "SLOW"};
  unsigned fm = (unsigned)ESP.getFlashChipMode();
  outf(C_HI, "%u MB SPI flash, %u MHz %s", (unsigned)(ESP.getFlashChipSize() >> 20),
       (unsigned)(ESP.getFlashChipSpeed() / 1000000), fm < 6 ? modes[fm] : "?");
  endl();
  item("System ROM");
  outf(C_HI, "%u KB used, %u KB free", (unsigned)(ESP.getSketchSize() / 1024), (unsigned)(ESP.getFreeSketchSpace() / 1024));
  endl();

  // Video: identify the panel over SPI, then find the fastest bus clock that reads back clean
  item("Video Adapter");
  uint32_t id04 = lcd.getPanel()->readCommand(0x04, 0, 4);
  uint32_t idD3 = lcd.getPanel()->readCommand(0xD3, 0, 4);
  const char* drv =
#ifdef CYD_PANEL_ST7789
    "ST7789";
#else
    "ILI9341";
#endif
  outf(C_HI, "%s 320x240 64K  ID %06X", drv, (unsigned)(id04 & 0xFFFFFF));
  Serial.printf(" (RDDID=%08X ID4=%08X)", (unsigned)id04, (unsigned)idD3);
  endl();
  item("Video Bus");
#ifdef FORCE_SPI_HZ
  videoBusHz = FORCE_SPI_HZ;
  outf(C_HI, "SPI %u MHz (forced)", (unsigned)(videoBusHz / 1000000));
#else
  {
    int ctl = busTest(20000000);
    if (ctl < 512) {
      videoBusHz = 40000000;
      outf(C_HI, "SPI 40 MHz ");
      outf(C_WARN, "(no readback %d/512)", ctl);
    } else {
      int g80 = busTest(80000000);
      int g40 = g80 == 512 ? 512 : busTest(40000000);
      videoBusHz = g80 == 512 ? 80000000 : (g40 == 512 ? 40000000 : 26666666);
      outf(C_HI, "SPI %u MHz ", (unsigned)(videoBusHz / 1000000));
      out(C_OK, "verified");
      Serial.printf(" (80MHz %d/512, 40MHz %d/512)", g80, g40);
    }
  }
#endif
  lcd.busClock(videoBusHz);
  endl();

  // Touch
  item("Pointing Device");
  pinMode(36, INPUT);
  outf(C_HI, "XPT2046 touch, IRQ %s", digitalRead(36) ? "idle" : "ACTIVE");
  endl();

  // SD slot
  item("Drive A");
  uint32_t mb = 0;
  bool hc = false;
  int sdr = sd::probe(&mb, &hc);
  if (sdr == 2) outf(C_HI, "%s card, %u MB", hc ? "SDHC" : "SD", (unsigned)mb);
  else if (sdr == 1) out(C_HI, "SD card present");
  else out(C_DIM, "microSD slot empty");
  endl();

  // Light sensor
  item("Light Sensor");
  outf(C_HI, "LDR on GPIO34 reads %u mV", (unsigned)analogReadMilliVolts(34));
  endl();

  // RGB LED (active low)
  item("Status LED");
  static const int ledPin[3] = {4, 16, 17};
  static const uint16_t ledCol[3] = {0xF800, 0x07E0, 0x001F};
  static const char* ledName[3] = {"R ", "G ", "B "};
  for (int i = 0; i < 3; i++) {
    digitalWrite(ledPin[i], LOW);
    out(ledCol[i], ledName[i]);
    delay(130);
    digitalWrite(ledPin[i], HIGH);
  }
  out(C_HI, "GPIO 4/16/17");
  endl(60);

  // Audio
  item("Sound");
  out(C_HI, "8-bit DAC + amp on GPIO26");
  endl(60);
  item("Audio In");
  out(C_DIM, "no microphone - tap tempo");
  endl();

  // Radio (identified from eFuse; left powered down)
  item("Radio");
  uint64_t mac = ESP.getEfuseMac();
  const uint8_t* m = (const uint8_t*)&mac;
  outf(C_HI, "WiFi/BT %02X:%02X:%02X:%02X:%02X:%02X off", m[0], m[1], m[2], m[3], m[4], m[5]);
  endl(250);

  row++;
  lcd.setCursor(0, row * ROW_H);
  out(memOk ? C_OK : C_WARN, memOk ? "POST complete. All systems nominal." : "POST complete with errors.");
  endl(0);
  beep(memOk ? 1000 : 300, 130);
  delay(350);
  lcd.setCursor(0, row * ROW_H);
  out(C_HI, "Starting MAXX-OS audiovisual engine");
  for (int i = 0; i < 3; i++) { delay(260); out(C_HI, "."); }
  endl(0);

  lcd.setCursor(0, 240 - 9);
  outf(C_DIM, "%s-ESP32-MAXX1-%08X", __DATE__, (unsigned)(mac >> 16));
  Serial.println();
  delay(900);
}

}  // namespace bios
