#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace printsphere {

// Portable policy: all times are unsigned differences, safe across millis wrap.
// No sleeps, spin loops, task-priority changes, or frame catch-up queues.
class Policy {
 public:
  enum class Ceremony : uint8_t { NONE, BOOT, HA_LINK };
  enum class Phase : uint8_t { IDLE, PRIMING, RUNNING };
  static constexpr uint32_t READY_DEBOUNCE_MS = 1000;
  static constexpr uint32_t REARM_DOWN_MS = 2000;
  static constexpr uint32_t CEREMONY_MS = 2200;
  static constexpr uint32_t EVENT_GAP_MS = 650;

  void begin(uint32_t now) {
    handoff_pending_ = false;
    boot_pending_ = true;
    last_end_ = now - EVENT_GAP_MS;
    began_ = true;
  }
  void observe_link(bool connected, uint32_t now) {
    if (connected == linked_) return;
    if (!connected) {
      handoff_pending_ = false;
      down_since_ = now;
      have_down_ = true;
      ha_pending_ = false;
    } else if (!ever_linked_ || (have_down_ && uint32_t(now - down_since_) >= REARM_DOWN_MS)) {
      link_armed_ = true;
    }
    if (connected) ever_linked_ = true;
    linked_ = connected;
    status_seen_ = stable_ready_ = false;
    ready_since_ = now;
  }
  void received_status(bool valid) { status_seen_ = linked_ && valid; }
  bool ready(uint32_t now) const {
    (void)now;
    // Raw HA sensors intentionally send nothing when their values do not change.
    // Native API connection liveness replaces the old helper heartbeat gate.
    return linked_ && status_seen_;
  }
  bool linked() const { return linked_; }

  // Presentation readiness is deliberately separate from source readiness.
  // A first raw value must not become a live-information frame while the HA
  // ceremony is still debouncing or waiting for the boot-to-HA event gap.
  // Feed actual readiness to tick()/error classification, then use
  // display_ready() when capturing a scene. Never feed this gate back into
  // tick(): doing so would keep the data debounce waiting forever.
  bool hold_live_data() const {
    return began_ && (active() || boot_pending_ ||
                      (linked_ && (link_armed_ || ha_pending_)));
  }
  bool display_ready(bool actual_ready, uint32_t now) const {
    (void) now;
    return actual_ready && !hold_live_data();
  }

  // Called every cooperative UI pass. Events are one-bit pending flags,
  // never a growing queue. Error/touch/OTA consume pending ceremonies.
  void tick(uint32_t now, bool current_ready, bool error, bool touch,
            bool visible, bool ota) {
    if (!began_) return;
    if (current_ready) {
      if (!stable_ready_) { stable_ready_ = true; ready_since_ = now; }
      if (link_armed_ && uint32_t(now - ready_since_) >= READY_DEBOUNCE_MS) {
        link_armed_ = false;
        ha_pending_ = true;
      }
    } else {
      stable_ready_ = false;
      // A queued handoff has not run yet. If raw data becomes temporarily
      // incomplete while waiting behind the boot sweep/gap, wait for a fresh
      // stable snapshot instead of silently admitting live data on its return.
      if (ha_pending_ && linked_) link_armed_ = true;
      ha_pending_ = false;
    }
    if (active() && kind_ == Ceremony::HA_LINK && !current_ready) finish_(now);
    if (error || touch || ota || !visible) {
      cancel(now);
      return;
    }
    if (phase_ == Phase::RUNNING && uint32_t(now - started_) >= CEREMONY_MS) {
      // Normal boot completion keeps the pending HA handoff. User/urgent
      // cancellation below consumes it, even if debounce has not completed.
      finish_(now, true);
    }
    if (!active() && uint32_t(now - last_end_) >= EVENT_GAP_MS &&
        (boot_pending_ || ha_pending_)) {
      kind_ = boot_pending_ ? Ceremony::BOOT : Ceremony::HA_LINK;
      if (boot_pending_) boot_pending_ = false; else ha_pending_ = false;
      phase_ = Phase::PRIMING;
      handoff_pending_ = false;
      start_event_ = true;
      redraw_ = true;
    }
  }
  void primed(uint32_t now) {
    if (phase_ == Phase::PRIMING) { phase_ = Phase::RUNNING; started_ = now; }
  }
  // Explicit interruption (touch, error, OTA, page change, real printer event).
  // Consume this connection's prospective handoff too, so cancelling during
  // its debounce cannot expose live data and then start a delayed ceremony.
  void cancel(uint32_t now) {
    const bool had_work = active() || boot_pending_ || ha_pending_ ||
                          (linked_ && link_armed_) || handoff_pending_;
    handoff_pending_ = false;
    boot_pending_ = ha_pending_ = link_armed_ = false;
    stable_ready_ = false;
    start_event_ = false;
    if (had_work) finish_(now);
  }
  bool consume_start() { bool r = start_event_; start_event_ = false; return r; }
  bool consume_redraw() { bool r = redraw_; redraw_ = false; return r; }
  bool active() const { return phase_ != Phase::IDLE; }
  bool running() const { return phase_ == Phase::RUNNING; }
  bool pending() const { return boot_pending_ || ha_pending_; }
  // A normal sweep completion may animate into the first live home scene.
  // Keep this intent until that scene is committed, including an intervening
  // initial-printer choice. Cancellation must never create or retain it.
  bool handoff_pending() const { return handoff_pending_; }
  void discard_handoff() { handoff_pending_ = false; }
  Ceremony kind() const { return kind_; }
  float value(uint32_t now) const {
    if (phase_ != Phase::RUNNING) return 0.0f;
    const uint32_t t = now - started_;
    if (t < 950) return 100.0f * smoother(t / 950.0f);
    if (t < 1100) return 100.0f;
    if (t < 2050) return 100.0f * (1.0f - smoother((t - 1100) / 950.0f));
    return 0.0f;
  }
  // Percentage points per millisecond, the analytic derivative of value().
  // The explicit zero-speed top hold also closes the outbound wake before
  // the return sweep grows a new one from100.
  float velocity(uint32_t now) const {
    if(phase_!=Phase::RUNNING)return 0.0f;
    const uint32_t t=now-started_;
    float u,direction;
    if(t<950){u=t/950.0f;direction=1.0f;}
    else if(t>=1100&&t<2050){u=(t-1100)/950.0f;direction=-1.0f;}
    else return 0.0f;
    const float w=1.0f-u;
    return direction*(3000.0f/950.0f)*u*u*w*w;
  }
  static float smoother(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x*x*x*(x*(x*6.0f - 15.0f) + 10.0f);
  }

 private:
  void finish_(uint32_t now, bool completed = false) {
    phase_ = Phase::IDLE;
    kind_ = Ceremony::NONE;
    last_end_ = now;
    start_event_ = false;
    redraw_ = true;
    handoff_pending_ = completed;
  }
  bool began_{false}, linked_{false}, have_down_{false}, ever_linked_{false}, link_armed_{true};
  bool status_seen_{false}, stable_ready_{false};
  bool boot_pending_{false}, ha_pending_{false}, start_event_{false}, redraw_{false};
  bool handoff_pending_{false};
  uint32_t down_since_{0}, ready_since_{0}, last_end_{0}, started_{0};
  Ceremony kind_{Ceremony::NONE};
  Phase phase_{Phase::IDLE};
};

// Converts one continuous, single-finger bezel contact into signed detents.
// This class does not queue pages, draw, perform actions, or add inertia.
// The caller owns annulus validity, wake-only gestures and release handling.
class RotaryNavigation {
 public:
  void reset(int vx, int vy, uint32_t now_ms) {
    previous_x_ = vx;
    previous_y_ = vy;
    previous_ms_ = now_ms;
    valid_ = valid_vector_(vx, vy);
    pending_degrees_ = carry_degrees_ = velocity_dps_ = 0.0f;
    last_gain_ = 1.0f;
    last_direction_ = 0;
  }

  // Coordinates are relative to the dial center. A positive result follows
  // increasing atan2(y,x), i.e. clockwise on the display. Set direction=-1
  // to reverse the mapping. Return values can contain several detents.
  int update(int vx, int vy, uint32_t now_ms, float step_degrees = 20.0f,
             int direction = 1) {
    if (!valid_ || !valid_vector_(vx, vy)) {
      reset(vx, vy, now_ms);
      return 0;
    }

    const uint32_t elapsed = now_ms - previous_ms_;
    const uint32_t dt_ms = std::clamp<uint32_t>(elapsed, 1U, 150U);
    // Coordinates are bounded before integer products, including callers with
    // malformed inputs. Actual 240px display coordinates are much smaller.
    const int cross = previous_x_ * vy - previous_y_ * vx;
    const int dot = previous_x_ * vx + previous_y_ * vy;
    float delta = std::atan2(static_cast<float>(cross), static_cast<float>(dot)) *
                  57.29577951308232f;
    if (direction < 0) delta = -delta;

    previous_x_ = vx;
    previous_y_ = vy;
    previous_ms_ = now_ms;

    // Re-seed at the new point after a teleport/lost contact. Do not turn an
    // ambiguous >100-degree jump into commands or a long catch-up sequence.
    if (!std::isfinite(delta) || std::abs(delta) > 100.0f) {
      pending_degrees_ = carry_degrees_ = velocity_dps_ = 0.0f;
      last_gain_ = 1.0f;
      last_direction_ = 0;
      return 0;
    }

    const float step = !std::isfinite(step_degrees) || step_degrees <= 0.0f
                           ? 20.0f
                           : std::clamp(step_degrees, 10.0f, 90.0f);

    // A quiet hold does not discard real angular travel or a partial detent,
    // but it must not reuse an old high velocity when motion resumes.
    if (elapsed > 150U) {
      velocity_dps_ = 0.0f;
    } else {
      const float instantaneous = std::clamp(
          delta * (1000.0f / static_cast<float>(dt_ms)), -1440.0f, 1440.0f);
      const float alpha = static_cast<float>(dt_ms) /
                          (60.0f + static_cast<float>(dt_ms));
      velocity_dps_ += alpha * (instantaneous - velocity_dps_);
    }

    // Preserve sub-degree samples rather than dropping each one. Noise that
    // reverses before reaching one degree therefore cancels in this bucket.
    pending_degrees_ += delta;
    float gain = 1.0f + std::clamp((std::abs(velocity_dps_) - 360.0f) / 360.0f,
                                 0.0f, 1.0f);
    const int pending_direction = pending_degrees_ > 0.0f ? 1 :
                                  pending_degrees_ < 0.0f ? -1 : 0;
    // Do not delay a complete detent merely because its last small sample is
    // under the jitter threshold. This also keeps slow precise motion usable.
    const bool crosses_detent = pending_direction != 0 &&
        pending_direction == last_direction_ &&
        std::abs(carry_degrees_ + pending_degrees_ * gain) + 0.001f >= step;
    if (std::abs(pending_degrees_) < 1.0f && !crosses_detent) return 0;

    const float accepted = pending_degrees_;
    pending_degrees_ = 0.0f;
    if (last_direction_ != 0 && pending_direction != last_direction_) {
      // A deliberate reversal starts a fresh detent in the new direction.
      // The user does not have to unwind an old near-complete fraction, and
      // the old fast clockwise speed cannot accelerate a slow reversal.
      carry_degrees_ = 0.0f;
      velocity_dps_ = 0.0f;
      gain = 1.0f;
    }
    last_direction_ = pending_direction;
    last_gain_ = gain;
    carry_degrees_ += accepted * gain;

    // 0.001 degrees only compensates float round-off at an exact detent;
    // it is far below the physical panel's coordinate resolution.
    const int magnitude = static_cast<int>(
        std::floor((std::abs(carry_degrees_) + 0.001f) / step));
    const int steps = carry_degrees_ < 0.0f ? -magnitude : magnitude;
    carry_degrees_ -= static_cast<float>(steps) * step;
    if (std::abs(carry_degrees_) < 0.001f) carry_degrees_ = 0.0f;
    return steps;
  }

  float velocity_dps() const { return velocity_dps_; }
  float last_gain() const { return last_gain_; }
  float remainder_degrees() const { return carry_degrees_; }
  float pending_degrees() const { return pending_degrees_; }

 private:
  static bool valid_vector_(int vx, int vy) {
    return vx >= -512 && vx <= 512 && vy >= -512 && vy <= 512 &&
           (vx != 0 || vy != 0);
  }

  int previous_x_{0}, previous_y_{0};
  uint32_t previous_ms_{0};
  float pending_degrees_{0.0f}, carry_degrees_{0.0f}, velocity_dps_{0.0f};
  float last_gain_{1.0f};
  int last_direction_{0};
  bool valid_{false};
};

// Start-to-start deadlines. Missed deadlines are dropped, not played late.
// Reserve at least 2.5 ms or one quarter of drawing cost after an animation
// commit. Above the FPS cap this is a 20% share of the complete frame period.
// The completion guard also prevents an overrun from spending deadline debt
// on back-to-back animation frames. Urgent/full-scene work retains priority.
class FrameClock {
 public:
  void reset(uint32_t now_us, unsigned fps) {
    cap_us_ = (1000000U + std::clamp(fps, 10U, 60U)-1) /
              std::clamp(fps, 10U, 60U);
    next_us_ = now_us;
    not_before_us_ = now_us;
    epoch_us_ = now_us;
    frames_ = 0;
    skipped_ = 0;
    cost_ema_us_ = 0;
    fps_ = 0;
  }
  uint32_t period() const {
    const uint64_t work_and_reserve = uint64_t(cost_ema_us_) + reserve_(cost_ema_us_);
    return std::max(cap_us_, static_cast<uint32_t>(std::min<uint64_t>(200000U, work_and_reserve)));
  }
  bool due(uint32_t now_us) {
    if (int32_t(now_us - next_us_) < 0 || int32_t(now_us - not_before_us_) < 0) return false;
    const uint32_t p = period();
    const uint32_t steps = uint32_t(now_us - next_us_) / p + 1;
    skipped_ += steps - 1;
    next_us_ += steps * p;
    return true;
  }
  void completed(uint32_t now_us, uint32_t drawing_us) {
    cost_ema_us_ = cost_ema_us_ ? static_cast<uint32_t>((7ULL*cost_ema_us_+drawing_us)/8U) : drawing_us;
    // Actual cost sets the post-commit guard; one unusually slow frame must
    // yield time even before the EMA catches up. This is wrap-safe because
    // reserve_ is always less than half the uint32_t time range.
    not_before_us_ = now_us + reserve_(drawing_us);
    ++frames_;
    const uint32_t elapsed = now_us - epoch_us_;
    if (elapsed >= 500000U) fps_ = frames_ * 1000000.0f / elapsed;
  }
  float fps() const { return fps_; }
  uint32_t skipped() const { return skipped_; }
  uint32_t draw_cost_us() const { return cost_ema_us_; }
 private:
  static uint32_t reserve_(uint32_t drawing_us) { return std::max<uint32_t>(2500U, drawing_us/4U); }
  uint32_t cap_us_{16667}, next_us_{0}, not_before_us_{0}, epoch_us_{0}, cost_ema_us_{0};
  uint32_t frames_{0}, skipped_{0};
  float fps_{0};
};
}  // namespace printsphere
