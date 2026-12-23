---
name: cyd-project
description: Scaffold a new ESP32 "Cheap Yellow Display" (CYD, ESP32-2432S028R, 2.8" 240x320 touch TFT) project that builds, uploads and monitors entirely from the CLI with arduino-cli and a Makefile (no Arduino IDE). Use when the user wants to start a new CYD / ESP32-2432S028R / ESP32 touchscreen project, or asks to build/flash/debug one.
---

# CYD project (CLI-only, arduino-cli + LovyanGFX)

Proven on the user's hardware (macOS, board at `/dev/cu.usbserial-*`). Reference project: `~/dev/cyd-hello` (rotating 3D/4D wireframes).

## Scaffold a new project

1. Pick a project name (kebab-case). Create `~/dev/<name>/` (or the cwd if the user says so). **The sketch folder name must match the `.ino` name**, so the file is `<name>.ino` directly in the project root.
2. Copy from `~/.claude/skills/cyd-project/templates/`:
   - `display.h` -> `display.h` (LovyanGFX pin config: display, backlight, touch)
   - `Makefile` -> `Makefile`
   - `sketch.yaml` -> `sketch.yaml`
   - `gitignore` -> `.gitignore`
   - `sketch.ino.tmpl` -> `<name>.ino` (replace `__NAME__`)
3. Ensure the toolchain exists (skip whatever is already present):
   - `which arduino-cli || brew install arduino-cli`
   - `make setup` (adds the espressif board URL, installs `esp32:esp32` core and `LovyanGFX`; several hundred MB, takes a few minutes; use a long Bash timeout)
4. Write the app in `<name>.ino` (+ extra headers next to it). `make build`, then with the board plugged in, `make upload`.
5. Tell the user to look at the screen; you cannot see it. Serial via `make monitor` (interactive, so if reading output yourself, use a short python/`cat` capture; macOS has no `timeout`).

## Makefile targets
`make build | upload | monitor | run | setup | clean`. Port is auto-detected from `arduino-cli board list` (override: `PORT=/dev/cu.usbserial-XXXX`). `PANEL=ili9341` or `PANEL=st7789` selects the panel driver.

## Hard-won facts

- **Panel variant**: CYD boards ship with either an ILI9341 or an ST7789 (needs color inversion). The user's board is **ST7789**, so the template Makefile defaults to `PANEL=st7789`. Symptom of the wrong one: inverted colors / garbled image. Toggle with `make upload PANEL=ili9341`. If the user's next board differs, that's the first thing to check.
- **Library choice**: LovyanGFX with the config inside `display.h`, not TFT_eSPI (which requires editing files inside the library folder, breaking per-project reproducibility). Works with esp32 core 3.x (used 3.3.12, LovyanGFX 1.2.21) using `SPI2_HOST`/`SPI3_HOST`.
- **Framebuffer**: full 16-bit 240x320 sprite (150 KB) will not allocate on the plain ESP32 heap. Use `canvas.setColorDepth(8)` (RGB332, 75 KB) in landscape, and `pushSprite` each frame for flicker-free drawing. Check the createSprite return value.
- **Pins (CYD 2432S028R)**: TFT on HSPI: SCLK 14, MOSI 13, MISO 12, DC 2, CS 15, backlight 21 (PWM). Touch XPT2046 on its own SPI: CLK 25, MOSI 32, MISO 39, CS 33, IRQ 36. RGB LED (active-low): R4, G16, B17, drive HIGH to turn off. Other useful pins: SD card CS 5 (on VSPI 18/19/23), LDR on 34, speaker amp on 26 (DAC), free GPIO: 22, 27 (P3/CN1 connectors).
- **Touch**: `lcd.getTouch(&tp)` works for tap detection without calibration. For accurate coordinates, run `lcd.calibrateTouch(...)` once, or tune `x_min/x_max/y_min/y_max` in `display.h`. Debounce taps (~300 ms).
- **Upload**: `UploadSpeed=460800` is baked into the FQBN for reliability. If upload fails to connect, hold the BOOT button while flashing or lower the speed. Board upload uses auto-reset via RTS; `Hard resetting via RTS pin...` means success.
- **Compile flags**: the Makefile overrides `build.extra_flags` to inject `-DCYD_PANEL_ST7789`; it compiled and ran fine on esp32 core 3.3.12. Compiles go to `./build` (gitignored).
- **Default partition** (1.28 MB app) is plenty for display demos; add `:PartitionScheme=huge_app` to the FQBN if a project (e.g. WiFi + BLE) needs more.
- **Animation pattern that worked**: drive motion from `millis()` (frame-rate independent), show an FPS counter while developing, and ask for a tap-to-change interaction so the touch is verified at the same time.
- macOS: no `timeout` command; for reading serial in a script use `stty -f <port> 115200` plus python `subprocess`/`cat` with a sleep.

## Ideas to offer for follow-ups
Touch-drag to rotate 3D objects, WiFi + NTP clock, weather display, LDR-driven auto brightness, SD card image viewer, BLE/HTTP dashboard, simple games (touch paddle).
