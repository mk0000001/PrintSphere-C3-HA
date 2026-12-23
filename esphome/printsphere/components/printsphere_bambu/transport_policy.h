#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace printsphere { namespace bambu {

// One atomic state arbitrates pause versus beginning a transport session.
// A stale observation of !paused cannot acquire after a pause request. The
// worker acknowledges pause only after releasing every owned TLS resource.
class TransportGate {
 public:
  void set_paused(bool paused) {
    uint8_t before = state_.load();
    for (;;) {
      const uint8_t after = paused ? uint8_t(before | PAUSE) : uint8_t(before & ~(PAUSE | ACK));
      if (after == before || state_.compare_exchange_weak(before, after)) return;
    }
  }
  bool paused() const { return state_.load() & PAUSE; }
  bool try_acquire() {
    uint8_t expected = 0;
    return state_.compare_exchange_strong(expected, OWNED);
  }
  void release() { state_.fetch_and(uint8_t(~(OWNED | ACK))); }
  void acknowledge_pause() {
    uint8_t expected = PAUSE;
    state_.compare_exchange_strong(expected, uint8_t(PAUSE | ACK));
  }
  bool acknowledged_idle() const { return state_.load() == (PAUSE | ACK); }

 private:
  static constexpr uint8_t PAUSE = 1, OWNED = 2, ACK = 4;
  std::atomic<uint8_t> state_{0};
};

// A selection change gets the next eligible turn; subsequent turns rotate.
// Eligibility includes configuration, retry time and a fatal-auth/TLS latch.
template<size_t Count> class RoundRobin {
 public:
  template<typename Eligible> int next(int selected, Eligible eligible) {
    if (selected != last_selected_) { last_selected_ = selected; priority_pending_ = true; }
    if (priority_pending_ && selected >= 0 && selected < int(Count) && eligible(selected)) {
      priority_pending_ = false; next_ = (selected + 1) % Count; return selected;
    }
    for (size_t i = 0; i < Count; ++i) {
      const int slot = (next_ + int(i)) % Count;
      if (eligible(slot)) { next_ = (slot + 1) % Count; return slot; }
    }
    return -1;
  }

 private:
  int next_{0}, last_selected_{-2};
  bool priority_pending_{true};
};

}}  // namespace printsphere::bambu
