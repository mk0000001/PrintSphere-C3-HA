#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace printsphere {

// A bounded, allocation-free arbiter for up to ten printer streams.
// observe() supplies readiness/event context; refreshed() records a genuinely
// changed valid raw value, including temperature/progress. tick() follows the
// latest changed printing printer first, then other ready printers, with a
// minimum 5-second rate limit. The previous
// event-only policy remains available for host regression/explicit integrators.
class AutoFocus {
 public:
  static constexpr std::size_t PRINTERS = 10;
  static constexpr uint32_t MIN_LATEST_DWELL_MS = 5000;
  enum class Event : uint8_t {
    NONE, ALREADY_ACTIVE, EXISTING_ERROR, PRINT_STARTED, PRINT_RESUMED,
    PRINT_PAUSED, PRINT_FINISHED, PRINT_STOPPED, PRINT_FAILED, ERROR_RAISED,
    ERROR_CLEARED, PRINTER_OFFLINE, PRINTER_ONLINE, STATE_CHANGED,
    STAGE_CHANGED, HOMING, HEATING, FILAMENT_LOADING, FILAMENT_UNLOADING,
    FILAMENT_CHANGED, INITIAL_DATA, DATA_UPDATED
  };
  struct Config {
    uint32_t manual_hold_ms = 3000;
    uint32_t dwell_ms = MIN_LATEST_DWELL_MS;
    uint32_t coalesce_ms = 350;
    uint32_t startup_settle_ms = 2500;
    uint32_t event_ttl_ms = 30000;
    bool error_overrides_manual = false;
    bool follow_stages = true;
    bool latest_updates = true;
  } config;
  struct Observation {
    bool ready = false;
    std::string_view status;
    std::string_view stage;
    std::string_view filament;
    int8_t error = -1;  // -1 unknown, 0 clear, 1 positive HMS/print error.
    std::string_view job;
  };
  struct Decision {
    int target = -1;
    Event event = Event::NONE;
    bool changed = false;
    bool bootstrap = false;  // Preserve the boot/HA handoff on an initial choice.
    explicit operator bool() const { return target >= 0; }
  };

  static const char *label(Event event) {
    switch (event) {
      case Event::ALREADY_ACTIVE: return "ALREADY ACTIVE";
      case Event::EXISTING_ERROR: return "EXISTING ERROR";
      case Event::PRINT_STARTED: return "PRINT STARTED";
      case Event::PRINT_RESUMED: return "PRINT RESUMED";
      case Event::PRINT_PAUSED: return "PRINT PAUSED";
      case Event::PRINT_FINISHED: return "PRINT FINISHED";
      case Event::PRINT_STOPPED: return "PRINT STOPPED";
      case Event::PRINT_FAILED: return "PRINT FAILED";
      case Event::ERROR_RAISED: return "ERROR RAISED";
      case Event::ERROR_CLEARED: return "ERROR CLEARED";
      case Event::PRINTER_OFFLINE: return "PRINTER OFFLINE";
      case Event::PRINTER_ONLINE: return "PRINTER ONLINE";
      case Event::STATE_CHANGED: return "STATE CHANGED";
      case Event::STAGE_CHANGED: return "STAGE CHANGED";
      case Event::HOMING: return "HOMING";
      case Event::HEATING: return "HEATING";
      case Event::FILAMENT_LOADING: return "FILAMENT LOADING";
      case Event::FILAMENT_UNLOADING: return "FILAMENT UNLOADING";
      case Event::FILAMENT_CHANGED: return "FILAMENT CHANGED";
      case Event::INITIAL_DATA: return "DATA RECEIVED";
      case Event::DATA_UPDATED: return "LATEST DATA UPDATE";
      default: return "NONE";
    }
  }

  bool linked() const { return linked_; }
  bool enabled() const { return enabled_; }
  bool manual_active(uint32_t now) const {
    return have_manual_ && elapsed(now, manual_at_) < bounded(config.manual_hold_ms);
  }
  uint32_t manual_remaining(uint32_t now) const {
    return manual_active(now) ? bounded(config.manual_hold_ms) - elapsed(now, manual_at_) : 0;
  }
  std::size_t pending_count() const {
    std::size_t n = 0;
    if (config.latest_updates) {
      for (const auto &r : refreshed_) if (r.pending) ++n;
      return n;
    }
    for (const auto &p : pending_) if (p.event != Event::NONE) ++n;
    return n;
  }

  // A new API session must not reinterpret its initial states as new starts.
  void link(bool connected, uint32_t now) {
    if (connected == linked_) return;
    linked_ = connected;
    reset_observations(now);
  }
  void set_enabled(bool enabled, uint32_t now) {
    if (enabled == enabled_) return;
    enabled_ = enabled;
    clear_pending();
    clear_refreshes();
    // Re-enable follows current activity after settling; no replay from OFF.
    if (enabled) {
      for (auto &s : states_) {
        s.seeded = false;
        if (s.started) s.started_at = now;
      }
    }
  }
  // Use for a deliberate HA printer choice or a touch gesture. AutoFocus's own
  // select call must not feed back into manual(). Gesture-in-progress is also
  // passed to tick(), so an action target cannot change under a held finger.
  void manual(uint32_t now) {
    manual_at_ = now;
    have_manual_ = true;
    clear_pending();
    consume_refreshes();
    reconsider_ = false;
  }
  void clear_manual() { have_manual_ = false; }
  void release_manual() { clear_manual(); }

  // Call only after set*() returned true AND the typed raw-value validator
  // accepted that value. Same-state delivery and unavailable/unknown noise
  // must not call this method. Sequence order resolves multiple callbacks in
  // the same millisecond without losing their actual arrival order.
  void refreshed(std::size_t p, uint32_t now) {
    if (p >= PRINTERS || !linked_ || !enabled_) return;
    refreshed_[p] = Refresh{now, ++refresh_sequence_, true};
  }

  void observe(std::size_t p, const Observation &o, uint32_t now) {
    if (p >= PRINTERS || !linked_) return;
    State &s = states_[p];
    State next = s;
    next.ready = o.ready;
    next.status = parse_status(o.status);
    next.status_hash = valid(o.status) ? hash(o.status) : 0;
    next.stage_hash = available_value(o.stage) ? hash(o.stage) : 0;
    next.filament_hash = available_value(o.filament) ? hash(o.filament) : 0;
    next.job_hash = available_value(o.job) ? hash(o.job) : 0;
    next.stage_active = next.stage_hash && !idle_operation(o.stage);
    next.filament_active = next.filament_hash && !idle_operation(o.filament);
    next.stage_kind = stage_event(o.stage);
    next.filament_kind = filament_event(o.filament);
    next.stage_pause = is_pause(o.stage);
    next.stage_fault = next.stage_pause && !equal(o.stage, "paused_user") &&
      !equal(o.stage, "paused_user_gcode") && !equal(o.stage, "m400_pause");
    next.error = o.error == 0 || o.error == 1 ? o.error : -1;
    // Other HA entities may retain their last state after print_status goes
    // unavailable. Do not let a stale fault hold focus on an offline printer.
    if (next.status == Status::OFFLINE) {
      next.stage_active = next.filament_active = false;
      next.stage_pause = next.stage_fault = false;
      next.error = -1;
    }

    const bool meaningful = o.ready || next.status_hash || next.stage_hash || next.error >= 0;
    if (!s.started && meaningful) {
      next.started = true;
      next.started_at = now;
    }
    // The whole initial window is baseline. Late first values of individual
    // fields are baseline too; an existing activity/error can still be focused
    // without falsely describing that first value as a just-started print.
    const bool can_emit = enabled_ && s.seeded;
    if (can_emit) {
      if (s.error >= 0 && next.error >= 0 && s.error != next.error)
        enqueue(p, next.error == 1 ? Event::ERROR_RAISED : Event::ERROR_CLEARED, now, next);
      else if (s.error < 0 && next.error == 1)
        enqueue(p, Event::EXISTING_ERROR, now, next);
      const bool failure_resolved = s.status == Status::FAILED && next.status != Status::FAILED &&
        next.status != Status::UNKNOWN && next.status != Status::OFFLINE;
      const bool fault_stage_resolved = s.stage_fault && !next.stage_fault && next.stage_hash &&
        next.status != Status::OFFLINE;
      if ((failure_resolved || fault_stage_resolved) && !has_error(next))
        enqueue(p, Event::ERROR_CLEARED, now, next);

      if (s.status_hash && next.status_hash && s.status_hash != next.status_hash) {
        Event event = Event::STATE_CHANGED;
        if (next.status == Status::FAILED) event = Event::PRINT_FAILED;
        else if (next.status == Status::PAUSED) event = Event::PRINT_PAUSED;
        else if (next.status == Status::FINISHED) event = Event::PRINT_FINISHED;
        else if (next.status == Status::OFFLINE) event = Event::PRINTER_OFFLINE;
        else if (s.status == Status::PAUSED && next.status == Status::RUNNING) event = Event::PRINT_RESUMED;
        else if (active(next.status) && !active(s.status))
          event = s.status == Status::OFFLINE ? Event::PRINTER_ONLINE : Event::PRINT_STARTED;
        else if (next.status == Status::IDLE && active(s.status)) event = Event::PRINT_STOPPED;
        else if (s.status == Status::OFFLINE) event = Event::PRINTER_ONLINE;
        else if (s.status == Status::PREPARING && next.status == Status::RUNNING) event = Event::PRINT_STARTED;
        enqueue(p, event, now, next);
      } else if (!s.status_hash && next.status_hash) {
        if (next.status == Status::FAILED) enqueue(p, Event::EXISTING_ERROR, now, next);
        else if (active(next.status)) enqueue(p, Event::ALREADY_ACTIVE, now, next);
      }
      if (next.stage_fault && !s.stage_fault)
        enqueue(p, s.stage_hash ? Event::ERROR_RAISED : Event::EXISTING_ERROR, now, next);
      else if (next.stage_pause && !s.stage_pause && s.stage_hash)
        enqueue(p, Event::PRINT_PAUSED, now, next);
      if (config.follow_stages && s.stage_hash && next.stage_hash &&
          s.stage_hash != next.stage_hash && next.stage_active)
        enqueue(p, stage_event(o.stage), now, next);
      if (config.follow_stages && s.filament_hash && next.filament_hash &&
          s.filament_hash != next.filament_hash && next.filament_active)
        enqueue(p, filament_event(o.filament), now, next);
      if (s.job_hash && next.job_hash && s.job_hash != next.job_hash && active(next.status))
        enqueue(p, Event::PRINT_STARTED, now, next);
    }
    // Losing availability must release an offline selection even though an
    // unavailable payload is intentionally NOT a fresh telemetry timestamp.
    if (enabled_ && (s.ready != next.ready || printing(s) != printing(next) ||
                     (s.status == Status::OFFLINE) != (next.status == Status::OFFLINE)))
      reconsider_ = true;
    s = next;
    // Remove stale error/start events immediately, rather than letting a
    // superseded condition sit in the queue until the dwell period expires.
    if (pending_[p].event != Event::NONE && !still_current(pending_[p].event, s))
      pending_[p] = Pending{};
  }

  Decision tick(uint32_t now, std::size_t current, bool interaction_active = false,
                bool defer_bootstrap = false) {
    if (have_manual_ && elapsed(now, manual_at_) >= bounded(config.manual_hold_ms)) have_manual_ = false;
    if (have_attention_ && elapsed(now, attention_at_) >= bounded(config.dwell_ms)) have_attention_ = false;
    if (!linked_ || !enabled_ || current >= PRINTERS) return {};
    if (config.latest_updates) return tick_latest(now, current, interaction_active, defer_bootstrap);
    for (std::size_t p = 0; p < PRINTERS; ++p) {
      State &s = states_[p];
      if (s.started && !s.seeded && elapsed(now, s.started_at) >= bounded(config.startup_settle_ms)) {
        s.seeded = true;
        if (has_error(s)) enqueue(p, Event::EXISTING_ERROR, now, s);
        else if (active(s.status)) enqueue(p, Event::ALREADY_ACTIVE, now, s);
      }
      Pending &q = pending_[p];
      if (q.event != Event::NONE) {
        const bool dwell_blocked = p != current && have_attention_ &&
          elapsed(now, attention_at_) < bounded(config.dwell_ms) && !is_error(q.event) &&
          priority(q.event) <= priority(attention_event_);
        const bool pause_expiry = manual_active(now) || interaction_active || dwell_blocked ||
          (defer_bootstrap && q.event == Event::ALREADY_ACTIVE);
        if (pause_expiry) q.expiry_paused = true;
        else if (q.expiry_paused) {
          // A deliberately deferred event receives its ordinary TTL after the
          // hold ends. updated_at remains untouched for newest-event ordering.
          q.ttl_at = now;
          q.expiry_paused = false;
        }
        if (!still_current(q.event, s) ||
            (!q.expiry_paused && elapsed(now, q.ttl_at) > bounded(config.event_ttl_ms)))
          q = Pending{};
      }
    }
    if (interaction_active) return {};

    int best = -1;
    for (std::size_t p = 0; p < PRINTERS; ++p) {
      const Pending &q = pending_[p];
      if (q.event == Event::NONE || elapsed(now, q.first_at) < bounded(config.coalesce_ms)) continue;
      // Boot/HA-connection ceremonies may keep live data hidden temporarily.
      // Preserve the initial focus choice until they finish, while genuine
      // starts and errors are still eligible to interrupt those ceremonies.
      if (defer_bootstrap && q.event == Event::ALREADY_ACTIVE) continue;
      const bool urgent = is_error(q.event);
      if (manual_active(now) && !(urgent && config.error_overrides_manual)) continue;
      // Initial snapshots should not move away from another already-active
      // selected printer. They are consumed once, with no round-robin effect.
      if (q.event == Event::ALREADY_ACTIVE && p != current && active(states_[current].status)) {
        pending_[p] = Pending{};
        continue;
      }
      if (p != current && has_error(states_[current]) && !urgent) continue;
      // A newer start may interrupt a lower-priority stage view; equal/lower
      // priority events wait for minimum dwell. Errors can preempt immediately.
      if (p != current && have_attention_ && elapsed(now, attention_at_) < bounded(config.dwell_ms) &&
          !urgent && priority(q.event) <= priority(attention_event_)) continue;
      if (best < 0 || better(q, pending_[static_cast<std::size_t>(best)], now)) best = static_cast<int>(p);
    }
    if (best < 0) return {};
    Pending &q = pending_[static_cast<std::size_t>(best)];
    Decision result{best, q.event, static_cast<std::size_t>(best) != current};
    attention_at_ = now;
    attention_event_ = q.event;
    have_attention_ = true;
    q = Pending{};
    return result;
  }

 private:
  enum class Status : uint8_t { UNKNOWN, IDLE, PREPARING, RUNNING, PAUSED, FINISHED, FAILED, OFFLINE, OTHER };
  struct State {
    bool ready = false, started = false, seeded = false;
    bool stage_active = false, filament_active = false, stage_pause = false, stage_fault = false;
    uint32_t started_at = 0;
    uint32_t status_hash = 0, stage_hash = 0, filament_hash = 0, job_hash = 0;
    Status status = Status::UNKNOWN;
    int8_t error = -1;
    Event stage_kind = Event::NONE, filament_kind = Event::NONE;
  };
  struct Pending {
    Event event = Event::NONE;
    uint32_t first_at = 0, updated_at = 0, ttl_at = 0;
    bool expiry_paused = false;
  };
  struct Refresh {
    uint32_t at = 0;
    uint64_t sequence = 0;
    bool pending = false;
  };
  std::array<State, PRINTERS> states_{};
  std::array<Pending, PRINTERS> pending_{};
  std::array<Refresh, PRINTERS> refreshed_{};
  uint64_t refresh_sequence_ = 0;
  uint32_t latest_at_ = 0;
  bool have_latest_choice_ = false;
  bool reconsider_ = false;
  bool linked_ = false, enabled_ = true, have_manual_ = false, have_attention_ = false;
  uint32_t manual_at_ = 0, attention_at_ = 0;
  Event attention_event_ = Event::NONE;

  static uint32_t elapsed(uint32_t now, uint32_t then) { return now - then; }
  // Millis intervals must stay below half the wrapping counter range.
  static uint32_t bounded(uint32_t ms) { return ms > 0x7FFFFFFFU ? 0x7FFFFFFFU : ms; }

  static bool live_event(Event e) {
    return e != Event::NONE && e != Event::ALREADY_ACTIVE && e != Event::EXISTING_ERROR;
  }
  Decision tick_latest(uint32_t now, std::size_t current, bool interaction_active,
                       bool defer_bootstrap) {
    // Baseline state comparisons remain useful for the event label and to
    // distinguish actual starts/errors from initial subscription delivery.
    for (auto &s : states_) if (s.started && !s.seeded &&
        elapsed(now, s.started_at) >= bounded(config.startup_settle_ms)) s.seeded = true;
    const uint32_t dwell = config.dwell_ms < MIN_LATEST_DWELL_MS ?
      MIN_LATEST_DWELL_MS : bounded(config.dwell_ms);
    if (interaction_active || manual_active(now) || elapsed(now, latest_at_) < dwell) return {};
    bool changed = reconsider_;
    for (const auto &r : refreshed_) changed = changed || r.pending;
    if (!changed) return {};  // No rotation or replay merely because time passed.
    int newest = states_[current].ready && states_[current].status != Status::OFFLINE ?
      static_cast<int>(current) : -1;
    for (std::size_t p = 0; p < PRINTERS; ++p) {
      if (!states_[p].ready || states_[p].status == Status::OFFLINE) continue;
      // Re-evaluate all live candidates at the decision instant, including
      // current and previously consumed ones. Pending arrival order cannot
      // displace a printing profile with an idle temperature update.
      if (newest < 0 || better_latest(p, static_cast<std::size_t>(newest), now))
        newest = static_cast<int>(p);
    }
    if (newest < 0) return {};
    const auto p = static_cast<std::size_t>(newest);
    const auto event = pending_[p].event;
    const bool actual_event = live_event(event) && still_current(event, states_[p]);
    const bool urgent_handoff = actual_event &&
      (is_error(event) || event == Event::PRINT_STARTED || event == Event::PRINT_RESUMED);
    // Keep a ready current profile's first-information handoff intact. Root
    // passes false when the selected profile has no data, so another ready
    // printer can bootstrap it instead of waiting forever on an empty slot.
    if (defer_bootstrap && !urgent_handoff) return {};
    const bool bootstrap = !have_latest_choice_ && !actual_event;
    const Event why = actual_event ? event : bootstrap ? Event::INITIAL_DATA : Event::DATA_UPDATED;
    have_latest_choice_ = true;
    latest_at_ = now;
    // Consume work, not history. Retaining each last valid update prevents a
    // stale pending peer from replacing a more recently refreshed current
    // printer. No newly changed values means no forced cyclic switching.
    consume_refreshes();
    reconsider_ = false;
    clear_pending();
    if (p == current && !actual_event) return {};
    return Decision{newest, why, p != current, bootstrap};
  }
  static char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }
  static std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
  }
  static bool equal(std::string_view a, std::string_view b) {
    a = trimmed(a);
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) if (lower(a[i]) != b[i]) return false;
    return true;
  }
  static bool prefix(std::string_view a, std::string_view b) {
    a = trimmed(a);
    if (a.size() < b.size()) return false;
    return equal(a.substr(0, b.size()), b);
  }
  static bool valid(std::string_view s) {
    return !trimmed(s).empty() && !equal(s, "unknown") && !equal(s, "none") && !equal(s, "null");
  }
  static bool available_value(std::string_view s) {
    return valid(s) && !equal(s, "unavailable") && !equal(s, "offline");
  }
  static uint32_t hash(std::string_view s) {
    uint32_t h = 2166136261U;
    for (char c : trimmed(s)) h = (h ^ static_cast<uint8_t>(lower(c))) * 16777619U;
    return h == 0 ? 1 : h;
  }
  static bool idle_operation(std::string_view s) {
    return equal(s, "idle") || equal(s, "none") || equal(s, "off") || equal(s, "0") ||
      equal(s, "unavailable") || equal(s, "offline") || equal(s, "finished") || equal(s, "complete");
  }
  static bool is_pause(std::string_view stage) { return prefix(stage, "paused_") || equal(stage, "m400_pause"); }
  static Status parse_status(std::string_view s) {
    if (!valid(s)) return Status::UNKNOWN;
    if (equal(s, "offline") || equal(s, "unavailable")) return Status::OFFLINE;
    if (equal(s, "idle")) return Status::IDLE;
    if (equal(s, "prepare") || equal(s, "preparing") || equal(s, "slicing")) return Status::PREPARING;
    if (equal(s, "running") || equal(s, "printing")) return Status::RUNNING;
    if (equal(s, "pause") || equal(s, "paused")) return Status::PAUSED;
    if (equal(s, "finish") || equal(s, "finished") || equal(s, "complete") || equal(s, "completed")) return Status::FINISHED;
    if (equal(s, "failed") || equal(s, "error")) return Status::FAILED;
    return Status::OTHER;
  }
  static bool active(Status s) { return s == Status::PREPARING || s == Status::RUNNING || s == Status::PAUSED; }
  static bool printing(const State &s) { return s.status == Status::RUNNING && !s.stage_pause; }
  bool better_latest(std::size_t a, std::size_t b, uint32_t now) const {
    if (printing(states_[a]) != printing(states_[b])) return printing(states_[a]);
    const auto &left = refreshed_[a];
    const auto &right = refreshed_[b];
    // A ready profile can have no arrival history if Auto Follow was disabled.
    // It still participates in printing priority; an observed update wins an
    // equal-priority tie against an unobserved one.
    if ((left.sequence != 0) != (right.sequence != 0)) return left.sequence != 0;
    if (left.sequence == 0) return false;
    const uint32_t age_left = elapsed(now, left.at), age_right = elapsed(now, right.at);
    if (age_left != age_right) return age_left < age_right;
    return left.sequence > right.sequence;  // Same-ms callbacks preserve receipt order.
  }
  static bool has_error(const State &s) { return s.error == 1 || s.status == Status::FAILED || s.stage_fault; }
  static bool is_error(Event e) { return e == Event::ERROR_RAISED || e == Event::PRINT_FAILED || e == Event::EXISTING_ERROR; }
  static uint8_t priority(Event e) {
    switch (e) {
      case Event::PRINT_FAILED: return 101;
      case Event::ERROR_RAISED: return 100;
      case Event::EXISTING_ERROR: return 95;
      case Event::PRINT_STARTED: return 80;
      case Event::PRINT_RESUMED: case Event::PRINT_PAUSED: return 75;
      case Event::PRINT_FINISHED: return 70;
      case Event::PRINT_STOPPED: return 65;
      case Event::PRINTER_OFFLINE: return 60;
      case Event::ERROR_CLEARED: return 55;
      case Event::FILAMENT_LOADING: case Event::FILAMENT_UNLOADING: case Event::FILAMENT_CHANGED: return 45;
      case Event::HOMING: case Event::PRINTER_ONLINE: return 40;
      case Event::HEATING: case Event::STAGE_CHANGED: return 35;
      case Event::STATE_CHANGED: return 30;
      case Event::ALREADY_ACTIVE: return 20;
      default: return 0;
    }
  }
  static Event stage_event(std::string_view s) {
    if (prefix(s, "homing_")) return Event::HOMING;
    if (prefix(s, "heating_") || equal(s, "heatbed_preheating")) return Event::HEATING;
    if (equal(s, "filament_loading")) return Event::FILAMENT_LOADING;
    if (equal(s, "filament_unloading")) return Event::FILAMENT_UNLOADING;
    if (equal(s, "changing_filament")) return Event::FILAMENT_CHANGED;
    return Event::STAGE_CHANGED;
  }
  static Event filament_event(std::string_view s) {
    if (equal(s, "loading") || equal(s, "load") || equal(s, "filament_loading")) return Event::FILAMENT_LOADING;
    if (equal(s, "unloading") || equal(s, "unload") || equal(s, "filament_unloading")) return Event::FILAMENT_UNLOADING;
    return Event::FILAMENT_CHANGED;
  }
  static bool still_current(Event e, const State &s) {
    if (!s.started) return false;
    if (is_error(e)) return has_error(s);
    switch (e) {
      case Event::PRINT_STARTED: case Event::ALREADY_ACTIVE: return active(s.status);
      case Event::PRINT_RESUMED: return s.status == Status::RUNNING;
      case Event::PRINT_PAUSED: return s.status == Status::PAUSED || s.stage_pause;
      case Event::PRINT_FINISHED: return s.status == Status::FINISHED || s.status == Status::IDLE;
      case Event::PRINT_STOPPED: return s.status == Status::IDLE;
      case Event::ERROR_CLEARED: return !has_error(s);
      case Event::PRINTER_OFFLINE: return s.status == Status::OFFLINE;
      case Event::PRINTER_ONLINE: return s.status != Status::OFFLINE && s.status != Status::UNKNOWN;
      case Event::STAGE_CHANGED: case Event::HOMING: case Event::HEATING:
        return s.stage_active && s.stage_kind == e && s.status != Status::OFFLINE;
      case Event::FILAMENT_LOADING: case Event::FILAMENT_UNLOADING: case Event::FILAMENT_CHANGED:
        return ((s.stage_active && s.stage_kind == e) || (s.filament_active && s.filament_kind == e)) &&
          s.status != Status::OFFLINE;
      case Event::STATE_CHANGED: return s.status != Status::UNKNOWN;
      default: return false;
    }
  }
  static bool better(const Pending &a, const Pending &b, uint32_t now) {
    if (priority(a.event) != priority(b.event)) return priority(a.event) > priority(b.event);
    // For equal priority the most recent event wins, with deterministic slot
    // order for simultaneous events; no growing queue or replay of all stages.
    return elapsed(now, a.updated_at) < elapsed(now, b.updated_at);
  }
  void enqueue(std::size_t p, Event event, uint32_t now, const State &next) {
    if (event == Event::NONE || !still_current(event, next)) return;
    Pending &q = pending_[p];
    if (q.event != Event::NONE && !still_current(q.event, next)) q = Pending{};
    if (q.event == Event::NONE) q = Pending{event, now, now, now, manual_active(now)};
    else if (priority(event) >= priority(q.event)) {
      q.event = event;
      q.updated_at = now;
      q.ttl_at = now;
      q.expiry_paused = manual_active(now);
      // Preserve first_at so repeated stage changes cannot postpone forever.
    }
  }
  void clear_pending() { for (auto &q : pending_) q = Pending{}; }
  void consume_refreshes() { for (auto &r : refreshed_) r.pending = false; }
  void clear_refreshes() { for (auto &r : refreshed_) r = Refresh{}; reconsider_ = false; }
  void reset_observations(uint32_t now) {
    for (auto &s : states_) s = State{};
    clear_pending();
    clear_refreshes();
    latest_at_ = now;
    have_latest_choice_ = false;
    have_attention_ = false;
    attention_event_ = Event::NONE;
    // Deliberate manual viewing remains protected through an API reconnect.
  }
};

}  // namespace printsphere
