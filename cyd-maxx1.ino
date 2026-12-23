// MAXX-1: a fantasy computer on the Cheap Yellow Display (ESP32-2432S028R).
// Boots through a BIOS POST that probes the real hardware, then runs a beat-synced VJ engine.
// The picture is full screen; the HUD (status bars) stays out of the way until asked for.
//   two taps within 5 s     -> show the HUD (it hides again 6 s after the last touch)
//   keep tapping in time    -> tap tempo (locks on the 3rd tap)
//   hold 0.7 s              -> next effect
//   hold 2.5 s              -> drop the tempo, back to free-run
// Serial console: 'n' next effect, "9g" jump to effect 9, 'f' free-run, 'h' show HUD, 'v' toggle
// refresh sync, "120<Enter>" set BPM.
#include "display.h"
#include "tempo.h"

LGFX lcd;
Tempo tempo;

#include "bios.h"
#include "engine.h"

// ---------------------------------------------------------------- HUD (drawn straight to the LCD, only on change)
constexpr uint16_t HUD_DIM = 0x4A69, HUD_LINE = 0x4010, HUD_PINK = 0xF81F, HUD_CYAN = 0x07FF;

static void hudTop() {
  lcd.fillRect(0, 0, 320, 19, TFT_BLACK);
  lcd.drawFastHLine(0, 19, 320, HUD_LINE);
  lcd.setTextColor(HUD_PINK, TFT_BLACK);
  lcd.setCursor(4, 6);
  lcd.print("MAXX-1");
  const char* name = vj::sceneName();
  lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  lcd.setCursor(160 - (int)strlen(name) * 3, 6);
  lcd.print(name);
  char b[24];
  if (tempo.locked) snprintf(b, sizeof b, "%.1f BPM %s", tempo.bpm, tempo.src);
  else snprintf(b, sizeof b, "FREE RUN");
  lcd.setTextColor(tempo.locked ? HUD_CYAN : HUD_DIM, TFT_BLACK);
  lcd.setCursor(316 - (int)strlen(b) * 6, 6);
  lcd.print(b);
}

static void hudBeat() {
  for (int i = 0; i < 4; i++) {
    bool on = tempo.locked && (int)(tempo.beatNo & 3) == i;
    lcd.fillRect(4 + i * 13, 226, 10, 9, on ? (i == 0 ? HUD_PINK : HUD_CYAN) : 0x2104);
  }
}

static void hudBottom(float fps) {
  lcd.fillRect(0, 221, 320, 19, TFT_BLACK);
  lcd.drawFastHLine(0, 220, 320, HUD_LINE);
  hudBeat();
  lcd.setTextColor(HUD_DIM, TFT_BLACK);
  lcd.setCursor(76, 227);
  lcd.print("TAP: TEMPO   HOLD: NEXT FX");
  char b[12];
  snprintf(b, sizeof b, "%2d FPS", (int)(fps + 0.5f));
  lcd.setCursor(316 - (int)strlen(b) * 6, 227);
  lcd.print(b);
}

// ---------------------------------------------------------------- HUD visibility
constexpr uint32_t HUD_SHOW_MS = 6000;    // stays up this long after the last interaction
constexpr uint32_t HUD_WAKE_MS = 5000;    // two taps within this window bring it up
static bool hudWanted = true;             // shown once at boot so the gestures are discoverable
static uint32_t hudTouchedAt = 0;
static void hudWake() { hudWanted = true; hudTouchedAt = millis(); }

// ---------------------------------------------------------------- touch: tap tempo / hold gestures
static void pollTouch(int64_t nowUs) {
  static uint32_t lastSeen = 0, downAt = 0, prevDownAt = 0;
  static bool everDown = false;
  static bool down = false, firedNext = false, firedClear = false;
  uint32_t ms = millis();
  lgfx::touch_point_t tp;
  if (lcd.getTouch(&tp)) {
    if (!down && ms - lastSeen > 90) {      // new press (after a clean release)
      down = true;
      prevDownAt = downAt;
      downAt = ms;
      firedNext = firedClear = false;
      tempo.tap(nowUs);
      if (everDown && downAt - prevDownAt < HUD_WAKE_MS) hudWake();   // second tap: bring up the HUD
      everDown = true;
    }
    lastSeen = ms;
    if (hudWanted) hudTouchedAt = ms;       // touching keeps a visible HUD alive
    if (down && !firedNext && ms - downAt > 700) { firedNext = true; vj::next(); hudWake(); }
    if (down && !firedClear && ms - downAt > 2500) { firedClear = true; tempo.clear(); hudWake(); }
  } else if (down && ms - lastSeen > 90) {
    down = false;
  }
}

void setup() {
  Serial.begin(115200);
  for (int pin : {4, 16, 17}) { pinMode(pin, OUTPUT); digitalWrite(pin, HIGH); }   // RGB LED off (active low)

  lcd.init();
  lcd.setRotation(1);   // landscape, USB on the left
  lcd.setBrightness(220);

  bios::post();

  lcd.fillScreen(TFT_BLACK);
  if (!vj::init()) {
    lcd.setTextColor(TFT_RED);
    lcd.setCursor(10, 100);
    lcd.print("VIDEO MEMORY ALLOCATION FAILED");
    Serial.println("vj::init failed (out of memory)");
    while (true) delay(1000);
  }
  Serial.printf("AV engine up: %d scenes, bus %u MHz, free heap %u\n", vj::NS,
                (unsigned)(bios::videoBusHz / 1000000), (unsigned)ESP.getFreeHeap());
  pinMode(0, INPUT_PULLUP);                       // BOOT button
  hudWake();
}

// Serial console (115200): 'n' = next effect, 'f' = free-run, a number + Enter = set BPM (e.g. "120").
// ---- RGB LED ambient glow: only the BOOT button (GPIO 0) changes it; off after every power-up.
// Each press steps off -> low -> mid -> high -> off.
constexpr int LED_PIN[3] = {4, 16, 17};          // R, G, B (active low)
constexpr int LED_LEVELS[] = {0, 60, 180, 255};  // brightness cap out of 255 for off / low / mid / high
constexpr int LED_NLEVELS = sizeof(LED_LEVELS) / sizeof(LED_LEVELS[0]);
static int ledLevel = 0;
static int ledDuty[3] = {-1, -1, -1};

static void ledSet(int level) {
  bool was = vj::ledOn, on = level > 0;
  ledLevel = level;
  vj::ledOn = on;
  if (on != was)
    for (int i = 0; i < 3; i++) {
      if (on) { ledcAttach(LED_PIN[i], 5000, 8); ledcOutputInvert(LED_PIN[i], true); ledcWrite(LED_PIN[i], 0); }
      else { ledcDetach(LED_PIN[i]); pinMode(LED_PIN[i], OUTPUT); digitalWrite(LED_PIN[i], HIGH); }
      ledDuty[i] = on ? 0 : -1;
      vj::ledRGB[i] = 0;
    }
  Serial.printf("led=%d\n", level);
}

static void pollLed(int64_t nowUs) {
  static bool was = false;
  static int64_t changedAt = 0;
  bool down = digitalRead(0) == LOW;
  if (down != was && nowUs - changedAt > 50000) {  // 50 ms debounce
    was = down; changedAt = nowUs;
    if (down) ledSet((ledLevel + 1) % LED_NLEVELS);
  }
  if (!vj::ledOn) return;
  for (int i = 0; i < 3; i++) {
    int d = (int)(vj::ledRGB[i] * LED_LEVELS[ledLevel] + 0.5f);
    if (d != ledDuty[i]) { ledDuty[i] = d; ledcWrite(LED_PIN[i], d); }   // only touch the PWM when it changes
  }
}

static void pollSerial(int64_t nowUs) {
  static int num = 0;
  while (Serial.available()) {
    int c = Serial.read();
    if (c >= '0' && c <= '9') num = num * 10 + (c - '0');
    else if (c == 'n') vj::next();
    else if (c == 'g') { vj::gotoScene(num); num = 0; }   // "9g" jumps to scene 9
    else if (c == 'h') hudWake();
    else if (c == 'v') vj::vsync = !vj::vsync;
    else if (c == 'f') tempo.clear();
    else if ((c == '\n' || c == '\r') && num) {
      if (num >= 40 && num <= 240) tempo.sync(nowUs, 60e6 / num, 0, "SER");
      num = 0;
    }
  }
}

// Called by the engine once per frame while the LCD bus is idle.
static float hudFps = 0;
static bool hudFpsDirty = false;
static void hudUpdate() {
  static bool shown = false;
  static int shownScene = -1;
  static float shownBpm = -1;
  static const char* shownSrc = nullptr;

  if (hudWanted && millis() - hudTouchedAt > HUD_SHOW_MS) hudWanted = false;
  if (!hudWanted) {
    if (shown) { shown = false; vj::inset = 0; }     // the next full-screen frame paints over the bars
    return;
  }
  float bpmShown = roundf(tempo.bpm * 10);
  if (!shown) {
    shown = true;
    vj::inset = 20;                                  // video shrinks to the middle 200 rows
    shownScene = vj::cur; shownBpm = bpmShown; shownSrc = tempo.src;
    hudTop();
    hudBottom(hudFps);
    hudFpsDirty = false;
    return;
  }
  if (vj::cur != shownScene || bpmShown != shownBpm || tempo.src != shownSrc) {
    shownScene = vj::cur; shownBpm = bpmShown; shownSrc = tempo.src;
    hudTop();
    hudBeat();
  }
  if (tempo.beat) hudBeat();
  if (hudFpsDirty) { hudFpsDirty = false; hudBottom(hudFps); }
}

void loop() {
  static int64_t last = esp_timer_get_time(), statAt = last;
  static uint32_t frames = 0;

  int64_t now = esp_timer_get_time();
  float dt = (now - last) * 1e-6f;
  last = now;
  if (dt > 0.1f) dt = 0.1f;

  pollTouch(now);
  pollSerial(now);
  pollLed(now);
  tempo.update(now, dt);

  vj::frame(dt, hudUpdate);
  frames++;

  if (now - statAt >= 2000000) {
    float fps = frames * 1e6f / (now - statAt);
    Serial.printf("scanwait=%.2fms timeouts=%u ", vj::scanWaitUs / 1000.0f / frames, (unsigned)vj::scanTimeouts);
    vj::scanWaitUs = 0;
    Serial.printf("hud=%d fps=%.1f warp+layers=%.1fms wait=%.1fms compose=%.1fms scene=%s bpm=%.1f %s heap=%u big=%u\n", vj::inset ? 1 : 0, fps,
                  vj::usLo / 1000.0f / frames, vj::usWait / 1000.0f / frames, vj::usHi / 1000.0f / frames,
                  vj::sceneName(), tempo.bpm, tempo.src, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    hudFps = fps; hudFpsDirty = true;
    frames = 0; vj::usLo = vj::usWait = vj::usHi = 0; statAt = now;
  }
}
