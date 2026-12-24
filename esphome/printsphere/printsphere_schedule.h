#pragma once
#include <cstdint>

namespace printsphere {
// Clock differences are unsigned so wraparound is harmless. Network ownership
// still requires both workers to acknowledge idle before a transfer starts.
class DisplaySchedule {
 public:
  bool service(uint32_t now, uint32_t revision, bool urgent, bool visible) {
    if (!urgent && initialized_ && revision==revision_ &&
        now-last_service_ < (visible ? 8U : 50U)) return false;
    initialized_=true;
    revision_=revision;
    last_service_=now;
    return true;
  }
  void reset_camera() { phase_=Idle; }
  template<class Lan>
  bool allow_camera(uint32_t now, Lan *lan, uint32_t burst_ms=9000U) { return allow_camera(now,*lan,burst_ms); }
  template<class Lan>
  bool allow_camera(uint32_t now, const Lan &lan, uint32_t burst_ms=9000U) {
    if(phase_==Idle)start_burst(now);
    // Ordinary camera sessions return home at 45 s and release MQTT there.
    // For extended sessions or a stale LAN slot retain a bounded catch-up.
    bool overdue=false;
    if(phase_==Frames && now-start_>=9000U){
      for(unsigned slot=0;slot<10;++slot){
        const uint32_t age=lan.age_ms(slot);
        if(age!=UINT32_MAX && age>=145000U){overdue=true;break;}
      }
    }
    if(phase_==Frames && (now-start_>=burst_ms || overdue)){
      // Start the reconnect deadline when the last frame actually releases
      // the radio, not while a slow download is still in flight.
      phase_=Telemetry;
      start_=now;
      return false;
    }
    if(phase_==Telemetry){
      const uint32_t elapsed=now-start_;
      bool done=elapsed>=3500U;
      for(unsigned slot=0;!done&&slot<10;++slot)done=lan.age_ms(slot)<elapsed;
      if(!done)return false;
      start_burst(now);
    }
    return true;
  }
  static bool due(bool camera,bool ok,bool changed,uint32_t elapsed){
    if(!ok)return elapsed>=(camera?500U:30000U);
    return elapsed>=(camera?60U:changed?2000U:60000U);
  }
 private:
  enum Phase {Idle, Frames, Telemetry};
  void start_burst(uint32_t now){phase_=Frames;start_=now;}
  Phase phase_=Idle;
  uint32_t start_=0, revision_=0, last_service_=0;
  bool initialized_=false;
};
inline DisplaySchedule display_schedule;
}
