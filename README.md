# Maxx-1

A fantasy computer on the ESP32 "Cheap Yellow Display". It boots through an MS-DOS-style BIOS POST
that probes the real hardware, then runs a beat-synced VJ engine: eleven glowing-line and
smooth-field effects that cross-fade into one another, at roughly 45-60 FPS on a 320x240 screen.

Built and flashed entirely from the command line with `arduino-cli` and a Makefile. No Arduino IDE.

## Hardware

- **Board:** ESP32-2432S028R ("Cheap Yellow Display", CYD): ESP32-WROOM-32, 2.8" 320x240 TFT,
  XPT2046 resistive touch, RGB LED, light sensor, SD slot, speaker output.
  The one used here was sold as a "2 Pack ESP32 CYD Cheap Yellow Display, 2.8" Touch Screen
  Display ESP32-2432S028R": <https://www.amazon.com/dp/B0GX5X7BH6>
- **Panel variant:** these boards ship with either an ILI9341 or an ST7789. This project defaults
  to the board it was developed on: **ST7789 with colour inversion off**. See
  [Panel variants](#panel-variants) if your picture looks wrong.

No extra parts are needed. A microphone for automatic beat detection is planned but not built.

## Quick start

```sh
brew install arduino-cli          # or see https://arduino.github.io/arduino-cli/
git clone https://github.com/digarok/cyd-maxx1.git
cd cyd-maxx1
make setup                        # once: installs the esp32 core and LovyanGFX (several hundred MB)
make upload                       # build and flash; the serial port is auto-detected
```

| Target | What it does |
|---|---|
| `make build` | Compile into `./build` |
| `make upload` | Compile and flash |
| `make monitor` | Serial monitor at 115200 baud |
| `make run` | Upload, then monitor |
| `make setup` | Install the toolchain |
| `make clean` | Delete `./build` |

Options: `PORT=/dev/cu.usbserial-XXXX`, `PANEL=st7789|ili9341`, `INVERT=0|1`,
`SPI_HZ=40000000` (force the display bus speed).

Developed with esp32 core 3.3.12 and LovyanGFX 1.2.21 on macOS.

## What it does

### BIOS POST

Every line reflects a real probe, not a canned string: chip model, revision, cores and clock; a
write/verify RAM test over the free heap; flash size; panel ID read back from the display; a
video-bus self-test (noise written and read back at 80 MHz, falling back to 40 MHz); touch
controller; SD card; light sensor; RGB LED; speaker beep; MAC address.

### VJ engine

One engine, many scenes. Each frame the previous low-resolution frame is warped (zoom, rotate,
swirl, ripple) and faded to make video feedback trails; the active scenes draw into it; the result
is upscaled 2x to the screen and crisp lines are redrawn on top. Scenes cross-fade by weight, so
transitions are continuous. It always opens on the MAXX logo, then shuffles.

| # | Effect | |
|---|---|---|
| 0 | MAXX | Extruded 3D wireframe logo |
| 1 | PLASMA | Sine plasma |
| 2 | TUNNEL | Textured tunnel |
| 3 | WARP | Star field with streaks, rotates with the pulse |
| 4 | VECTOR | Spinning wireframe solids |
| 5 | LISSAJOUS | Lissajous curves |
| 6 | BLOBS | Metaballs |
| 7 | MOIRE | Interference rings |
| 8 | GRID | Wireframe landscape flyover with a ring sun |
| 9 | TESSERACT | Rotating 4D hypercube |
| 10 | NOVA | Twinkling spark bursts on the beat |

Ten palettes (neon, ice, acid, fire, vapor, cyber, miami, phosphor, ultraviolet, sunset) drift
from one to the next independently of the effects.

### Tempo

- **No tempo:** everything breathes on a slow four-second sine.
- **Tap tempo:** tap the screen in time. It locks after three taps (60-200 BPM) and the effects
  pulse, burst and change on the beat.

## Controls

| Input | Action |
|---|---|
| Tap the screen | Tap tempo |
| Two taps within 5 s | Show the status bars (they hide again after 6 s) |
| Hold 0.7 s | Next effect |
| Hold 2.5 s | Clear the tempo, back to free-run |
| BOOT button | RGB LED ambient glow: off, low, mid, high. It follows the colour of the picture and is off after every power-up |

Serial commands (115200 baud):

| Send | Action |
|---|---|
| `n` | Next effect |
| `<number>g` | Jump to an effect, e.g. `8g` for GRID |
| `<number>` + Enter | Set the BPM (40-240) |
| `f` | Free-run |
| `h` | Show the status bars |
| `v` | Toggle refresh sync |

A status line is printed every two seconds: frame rate, per-stage timings, scene, BPM, free heap.

## Tuning

| What | Where |
|---|---|
| Pulse strength, attack, release | `PULSE_STRENGTH`, `PULSE_ATTACK`, `PULSE_RELEASE` in `tempo.h` |
| Per-effect zoom, rotation, trail length (decay), beat kick | the scene table in `engine.h` |
| NOVA flicker depth | `NOVA_TWINKLE` in `engine.h` |
| Glow left behind by lines | `GLOW` in `engine.h` |
| LED brightness levels | `LED_LEVELS` in `cyd-maxx1.ino` |
| Status bar timing | `HUD_SHOW_MS`, `HUD_WAKE_MS` in `cyd-maxx1.ino` |

## Panel variants

| Symptom | Try |
|---|---|
| Photo negative (white background, dark lines) | `make upload INVERT=1`, or `INVERT=0` if you had set it |
| Garbled or wrongly coloured image | `make upload PANEL=ili9341` |
| Noise or a failed "Video bus" line in the POST | `make upload SPI_HZ=40000000` |

## Files

| File | |
|---|---|
| `cyd-maxx1.ino` | Setup, main loop, touch, serial, status bars, LED |
| `bios.h` | The POST and its hardware probes |
| `engine.h` | The VJ engine and all effects |
| `tempo.h` | Beat clock and tap tempo |
| `display.h` | LovyanGFX pin configuration for the CYD |
| `poltab.h` | Generated polar lookup tables, kept in flash (`python3 tools/gen_poltab.py > poltab.h`) |
| `skill/cyd-project/` | The Claude Code skill this project was started from |

## The CYD skill for Claude Code

`skill/cyd-project/` is a [Claude Code](https://claude.com/claude-code) skill that scaffolds a new
CYD project with this same command-line toolchain: pin configuration, Makefile, a starter sketch,
and notes on the board's quirks (panel variants, framebuffer limits, pins, upload settings).

Install it for your user account:

```sh
mkdir -p ~/.claude/skills
cp -R skill/cyd-project ~/.claude/skills/
```

Then start Claude Code and describe what you want to build:

```
/cyd-project a clock that syncs over WiFi and dims with the room light
```

Claude creates `~/dev/<name>/`, copies the templates, installs the toolchain if it is missing,
writes the sketch, and builds and flashes it. It cannot see the screen, so it will ask you what
you see.

The skill's templates default to `PANEL=st7789` with inversion on. This board needed inversion
off, which is why this project's `Makefile` and `display.h` add the `INVERT` option. If a new
project comes up as a photo negative, that is the first thing to change.

## License

MIT. See [LICENSE](LICENSE).
