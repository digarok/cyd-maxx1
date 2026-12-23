// Maxx-1 beat clock. One clock, several possible sources (free-run, tap tempo, later: microphone).
#pragma once
#include <Arduino.h>
#include <math.h>

// ---- Pulse tuning: how hard the visuals hit on each beat ----
// PULSE_STRENGTH scales every beat reaction at once (zoom kick, palette flash, size/speed pulses).
//   1.0 = full punch (the original behaviour), 0.0 = no pulsing at all.
// PULSE_ATTACK is the ease-in: the fraction of a beat the pulse takes to swell to its peak
//   (0 = instant hit, 0.15 = soft swell). PULSE_RELEASE is how fast it falls away (higher = snappier).
constexpr float PULSE_STRENGTH = 0.55f;
constexpr float PULSE_ATTACK = 0.12f;
constexpr float PULSE_RELEASE = 3.5f;

struct Tempo {
  // --- state the engine reads every frame ---
  bool locked = false;     // true when we have a BPM
  float bpm = 0;
  const char* src = "FREE";
  float phase = 0;         // 0..1 position inside the current beat (or the slow free-run cycle)
  float pulse = 0;         // swells on the beat then decays (locked) / gentle sine (free-run); see PULSE_*
  bool beat = false;       // true for exactly one frame on each beat
  uint32_t beatNo = 0;     // beat counter; beatNo % 4 == 0 is the downbeat
  float mt = 0;            // "musical time": advances 1.0 per beat (locked) or per second (free-run)

  // Lock the clock: a beat happened at anchorUs, beats are periodUs apart.
  // This is the entry point a microphone beat tracker would call too.
  void sync(int64_t anchorUs, double periodUs, uint32_t beatAtAnchor, const char* source) {
    _anchor = anchorUs;
    _period = periodUs;
    _base = beatAtAnchor;
    bpm = 60e6 / periodUs;
    locked = true;
    src = source;
  }

  void clear() {
    locked = false;
    bpm = 0;
    src = "FREE";
    _ntaps = 0;
  }

  // Tap tempo: call on every touch-down. Locks after 3 taps, refines up to 8.
  void tap(int64_t now) {
    if (_ntaps > 0) {
      int64_t gap = now - _taps[_ntaps - 1];
      if (gap < 250000) return;          // bounce
      if (gap > 1100000) _ntaps = 0;     // too slow (< ~55 BPM): start a new sequence
    }
    if (_ntaps == 0) _tapCount = 0;
    if (_ntaps == 8) {
      memmove(_taps, _taps + 1, 7 * sizeof(_taps[0]));
      _ntaps = 7;
    }
    _taps[_ntaps++] = now;
    _tapCount++;
    if (_ntaps >= 3) {
      double period = double(_taps[_ntaps - 1] - _taps[0]) / (_ntaps - 1);
      if (period >= 300000 && period <= 1000000) sync(now, period, _tapCount - 1, "TAP");
    }
  }

  void update(int64_t now, float dt) {
    beat = false;
    if (locked) {
      double e = double(now - _anchor) / _period;
      if (e < 0) e = 0;
      uint32_t n = (uint32_t)e;
      phase = float(e - n);
      uint32_t b = _base + n;
      if (b != beatNo) { beatNo = b; beat = true; }
      if (phase < PULSE_ATTACK) {                      // eased rise (smoothstep) instead of an instant hit
        float x = phase / PULSE_ATTACK;
        pulse = x * x * (3 - 2 * x);
      } else {
        pulse = expf(-PULSE_RELEASE * (phase - PULSE_ATTACK) / (1 - PULSE_ATTACK));
      }
      pulse *= PULSE_STRENGTH;
      mt += dt * bpm / 60.0f;
    } else {
      _free += dt / 4.0f;                // one slow breath every 4 s
      if (_free >= 1) _free -= 1;
      phase = _free;
      pulse = (0.25f - 0.25f * cosf(phase * 6.2831853f)) * PULSE_STRENGTH;
      mt += dt;
    }
  }

 private:
  int64_t _anchor = 0;
  double _period = 500000;
  uint32_t _base = 0;
  int64_t _taps[8];
  int _ntaps = 0;
  uint32_t _tapCount = 0;
  float _free = 0;
};
