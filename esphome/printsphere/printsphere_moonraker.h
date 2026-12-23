#pragma once
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "printsphere_sources.h"

namespace printsphere {

// Adapter for marcolivierarsenault/moonraker-home-assistant, inspected at
// ccb7108f7978a32bca2a11a37fc5363bcc165013 (integration manifest 1.14.0).
// Consumes existing HA entities; it neither contacts Moonraker nor fabricates
// operation stages from ordinary display text, homed_axes or temperatures.
// Only the explicit, opt-in PS:* display protocol supplies operation stages.
class MoonrakerAdapter {
 public:
  enum class Input : uint8_t {
    PRINT_STATE, PRINTER_STATE, PROGRESS, REMAINING, REMAINING_UNIT,
    NOZZLE, NOZZLE_UNIT, BED, BED_UNIT, LAYER, TOTAL_LAYERS, JOB,
    PRINT_MESSAGE, PRINTER_MESSAGE, CHAMBER, CHAMBER_UNIT, DISPLAY_MESSAGE, COUNT
  };
  struct Spec { Input input; const char *suffix; const char *attribute; };
  inline static constexpr std::array<Spec,17> sensor_specs{{
    {Input::PRINT_STATE,"current_print_state",nullptr},
    {Input::PRINTER_STATE,"printer_state",nullptr},
    {Input::PROGRESS,"progress",nullptr},
    {Input::REMAINING,"print_time_left",nullptr},
    {Input::REMAINING_UNIT,"print_time_left","unit_of_measurement"},
    {Input::NOZZLE,"extruder_temperature",nullptr},
    {Input::NOZZLE_UNIT,"extruder_temperature","unit_of_measurement"},
    {Input::BED,"bed_temperature",nullptr},
    {Input::BED_UNIT,"bed_temperature","unit_of_measurement"},
    {Input::CHAMBER,"chamber_temperature",nullptr},
    {Input::CHAMBER_UNIT,"chamber_temperature","unit_of_measurement"},
    {Input::LAYER,"current_layer",nullptr},
    {Input::TOTAL_LAYERS,"total_layer",nullptr},
    {Input::JOB,"filename",nullptr},
    {Input::PRINT_MESSAGE,"current_print_message",nullptr},
    {Input::PRINTER_MESSAGE,"printer_message",nullptr},
    {Input::DISPLAY_MESSAGE,"current_display_message",nullptr},
  }};
  inline static constexpr std::array<const char *,3> button_suffixes{{
    "pause_print","resume_print","cancel_print"
  }};
  static constexpr const char *thumbnail_suffix="thumbnail"; // camera domain

  void reset() { slots_={}; have_generation_=false; last_refresh_valid_=false; }
  // The callback should use update(...) && last_refresh_valid() for automatic
  // focus. Publishing derived cached fields is not evidence of fresh input.
  bool last_refresh_valid() const { return last_refresh_valid_; }
  static bool valid_refresh(Input input,const std::string &raw) {
    const std::string text=clean_(raw,96),lower=lower_(text);
    switch(input) {
      case Input::PRINT_STATE:return print_(lower)!=Print::UNKNOWN&&print_(lower)!=Print::UNAVAILABLE;
      case Input::PRINTER_STATE:return host_(lower)!=Host::UNKNOWN&&host_(lower)!=Host::UNAVAILABLE;
      case Input::PROGRESS:return std::isfinite(number_(text,0,100));
      case Input::REMAINING:return std::isfinite(number_(text,0,1.0e10));
      case Input::NOZZLE:case Input::BED:case Input::CHAMBER:
        return std::isfinite(number_(text,-500,1500));
      case Input::LAYER:case Input::TOTAL_LAYERS:return std::isfinite(integer_(text));
      case Input::JOB:case Input::PRINT_MESSAGE:case Input::PRINTER_MESSAGE:
        return !text.empty()&&lower!="unknown"&&lower!="unavailable"&&lower!="none"&&lower!="null";
      case Input::DISPLAY_MESSAGE:return marker_(text)!=Marker::INVALID;
      default:return false; // Units are metadata, never activity.
    }
  }

  bool update(DirectSources &sources,size_t printer,Input input,const std::string &raw) {
    last_refresh_valid_=false;
    sync_(sources);
    if(printer>=slots_.size()||!sources.linked(printer)||sources.direct(printer)||input>=Input::COUNT)return false;
    const uint32_t before=sources.revision();
    auto &s=slots_[printer];
    bool fresh_marker=false;
    const std::string text=clean_(raw,96);
    const std::string lower=lower_(text);
    switch(input) {
      case Input::PRINT_STATE: {
        const Print next=print_(lower);
        const Print old=s.print;
        if(next!=old)s.marker=Marker::READY;
        // A new job may reuse the same filename. Terminal/idle -> printing is
        // a fresh timeline; paused -> printing is the same job.
        const bool new_job=next==Print::PRINTING&&old!=Print::PRINTING&&old!=Print::PAUSED;
        if(new_job) {
          // A numeric entity can arrive before the print-state entity. Keep
          // samples received after the inactive boundary, not the previous
          // job's running cache. A late filename confirms this same edge.
          s.clear_job_metrics(true);s.await_job_name=true;
        }else if(next!=old) {
          if(next==Print::STANDBY||next==Print::UNAVAILABLE)s.clear_job_metrics();
          else if(next!=Print::PRINTING&&next!=Print::PAUSED)s.mark_boundary();
          if(next!=Print::PRINTING&&next!=Print::PAUSED)s.await_job_name=false;
        }
        s.print=next;
        if(next==Print::PRINTING&&old==Print::PAUSED) {
          s.progress.await_live=s.remaining.await_live=s.layer.await_live=s.total.await_live=true;
        }else if(next==Print::PRINTING&&old!=Print::PRINTING&&host_ready_(s))s.promote_metrics();
        break;
      }
      case Input::PRINTER_STATE: {
        const Host next=host_(lower);
        if(!s.host_seen||next!=s.host){
          s.marker=Marker::READY;
          if(next!=Host::READY)s.clear_job_metrics();
        }
        s.host=next;s.host_seen=true;
        if(next==Host::READY&&s.print==Print::PRINTING)s.promote_metrics();
        break;
      }
      case Input::PROGRESS:
        // This HA entity is already a percentage. Raw Moonraker API progress
        // is a fraction, but multiplying this entity by 100 would be wrong.
        s.progress.accept(number_(text,0,100),live_(s));break;
      case Input::REMAINING:
        s.remaining_raw=number_(text,0,1.0e10);
        s.remaining.accept(remaining_(s),live_(s));break;
      case Input::REMAINING_UNIT:
        s.minutes_per_unit=time_unit_(lower);
        s.remaining.accept(remaining_(s),live_(s),false);break;
      case Input::NOZZLE: s.nozzle.raw=number_(text,-500,1500);break;
      case Input::NOZZLE_UNIT: s.nozzle.unit=temperature_unit_(lower);break;
      case Input::BED: s.bed.raw=number_(text,-500,1500);break;
      case Input::BED_UNIT: s.bed.unit=temperature_unit_(lower);break;
      case Input::CHAMBER: s.chamber.raw=number_(text,-500,1500);break;
      case Input::CHAMBER_UNIT: s.chamber.unit=temperature_unit_(lower);break;
      case Input::LAYER: s.layer.accept(integer_(text),live_(s));break;
      case Input::TOTAL_LAYERS: s.total.accept(integer_(text),live_(s));break;
      case Input::JOB: {
        const bool known=!text.empty()&&lower!="unknown"&&lower!="unavailable"&&lower!="none"&&lower!="null";
        if(known&&!s.job.empty()&&text!=s.job){
          // State and filename are independent HA entity updates. If the
          // new-print edge already cleared the old epoch, do not clear its
          // freshly received metrics a second time when the name catches up.
          if(!(s.await_job_name&&s.print==Print::PRINTING))
            s.clear_job_metrics(s.print!=Print::PRINTING&&s.print!=Print::PAUSED);
          s.marker=Marker::READY;s.await_job_name=false;
        }
        if(known){if(s.job.empty())s.await_job_name=false;s.job=text;}
        else if(s.print==Print::STANDBY)s.job.clear();
        sources.set(printer,DirectSources::Field::JOB,text);
        sources.set(printer,DirectSources::Field::COVER_STAMP,text);
        break;
      }
      case Input::PRINT_MESSAGE:s.print_message=text;break;
      case Input::PRINTER_MESSAGE:s.host_message=text;break;
      case Input::DISPLAY_MESSAGE: {
        if(text.empty()||lower=="unknown"||lower=="unavailable"||lower=="none"||lower=="null") {
          // A recovered sensor's first valid value can still be retained.
          // Transport-invalid values cannot establish a trusted baseline.
          s.display_seen=false;s.display_message.clear();s.marker=Marker::READY;
          break;
        }
        const Marker marker=marker_(text);
        const bool changed=s.display_seen&&text!=s.display_message;
        const bool known_print=s.print!=Print::UNKNOWN&&s.print!=Print::UNAVAILABLE;
        fresh_marker=changed&&marker!=Marker::INVALID&&host_ready_(s)&&known_print&&s.print!=Print::ERROR;
        // The first value after a connection may be an old retained marker.
        // It establishes a baseline, and never turns on an operation lamp.
        if(!s.display_seen||text!=s.display_message)
          s.marker=fresh_marker?marker:Marker::READY;
        s.display_seen=true;s.display_message=text;
        break;
      }
      case Input::COUNT:return false;
    }
    last_refresh_valid_=valid_refresh(input,text);
    if(input==Input::DISPLAY_MESSAGE)last_refresh_valid_=fresh_marker;
    if(input==Input::NOZZLE)last_refresh_valid_=last_refresh_valid_&&std::isfinite(s.nozzle.value());
    if(input==Input::BED)last_refresh_valid_=last_refresh_valid_&&std::isfinite(s.bed.value());
    if(input==Input::CHAMBER)last_refresh_valid_=last_refresh_valid_&&std::isfinite(s.chamber.value());
    if(input==Input::REMAINING)last_refresh_valid_=last_refresh_valid_&&std::isfinite(remaining_(s));
    if(input==Input::PROGRESS||input==Input::REMAINING||input==Input::LAYER||input==Input::TOTAL_LAYERS)
      last_refresh_valid_=last_refresh_valid_&&live_(s);
    publish_(sources,printer,s);
    return sources.revision()!=before;
  }

 private:
  enum class Print : uint8_t { UNKNOWN,UNAVAILABLE,STANDBY,PRINTING,PAUSED,COMPLETE,CANCELLED,ERROR };
  enum class Host : uint8_t { UNKNOWN,UNAVAILABLE,READY,STARTUP,SHUTDOWN,ERROR };
  enum class TempUnit : uint8_t { UNKNOWN,CELSIUS,FAHRENHEIT,KELVIN };
  enum class Marker : uint8_t { INVALID,READY,HOME,HEAT,LOAD,UNLOAD,LEVEL,CALIBRATE };
  struct Metric {
    double raw{NAN},last_live{NAN},last_positive{NAN};
    bool await_live{false},pending_start{false};
    void accept(double value,bool live,bool sample=true) {
      raw=value;
      if(sample&&!live)pending_start=true;
      if(!std::isfinite(value)){last_live=last_positive=NAN;return;}
      if(live&&(!await_live||sample)){
        // A delayed/replayed non-printing zero can arrive after resume. It
        // cannot replace known positive progress from the same paused job.
        if(await_live&&value==0&&std::isfinite(last_positive))return;
        if(sample)await_live=false;
        last_live=value;if(value>0)last_positive=value;
      }
    }
    void clear(bool preserve_pending=false) {
      const bool pending=preserve_pending&&pending_start;
      const double candidate=pending&&std::isfinite(raw)&&raw>0?raw:NAN;
      *this={};raw=candidate;pending_start=pending;
    }
    double current()const{return await_live?paused():raw;}
    double paused()const {
      // Upstream publishes synthetic zero for every non-printing state. Keep
      // the last observed running value even if its zero callback arrives
      // before the paused-state callback. On a cold paused boot, show unknown.
      if(std::isfinite(raw)&&raw>0)return raw;
      if(std::isfinite(last_positive))return last_positive;
      return last_live;
    }
  };
  struct Temperature {
    double raw{NAN};TempUnit unit{TempUnit::UNKNOWN};
    double value()const {
      if(!std::isfinite(raw)||unit==TempUnit::UNKNOWN)return NAN;
      const double c=unit==TempUnit::FAHRENHEIT?(raw-32)*5/9:
                     unit==TempUnit::KELVIN?raw-273.15:raw;
      return std::isfinite(c)&&c>=-40&&c<=500?c:NAN;
    }
  };
  struct Slot {
    Print print{Print::UNKNOWN};Host host{Host::UNKNOWN};
    bool host_seen{false};
    Metric progress,remaining,layer,total;
    double remaining_raw{NAN},minutes_per_unit{NAN};
    Temperature nozzle,bed,chamber;
    std::string job,print_message,host_message;
    std::string display_message;
    bool display_seen{false};Marker marker{Marker::READY};
    bool await_job_name{false};
    void clear_job_metrics(bool preserve_pending=false){
      if(!preserve_pending||!remaining.pending_start)remaining_raw=NAN;
      for(Metric *metric:{&progress,&remaining,&layer,&total})metric->clear(preserve_pending);
    }
    void mark_boundary(){
      for(Metric *metric:{&progress,&remaining,&layer,&total})metric->pending_start=false;
    }
    void promote_metrics(){
      for(Metric *metric:{&progress,&remaining,&layer,&total})
        if(!metric->await_live){metric->accept(metric->raw,true);metric->pending_start=false;}
    }
  };
  static std::string clean_(const std::string &s,size_t limit) {
    size_t first=0,last=s.size();
    while(first<last&&std::isspace(static_cast<unsigned char>(s[first])))++first;
    while(last>first&&std::isspace(static_cast<unsigned char>(s[last-1])))--last;
    return s.substr(first,std::min(limit,last-first));
  }
  static std::string lower_(std::string text) {
    for(char &c:text)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
  }
  static double number_(const std::string &text,double lo,double hi) {
    if(text.empty()||text.size()>48)return NAN;
    char *end=nullptr;const double value=std::strtod(text.c_str(),&end);
    return end!=text.c_str()&&*end=='\0'&&std::isfinite(value)&&value>=lo&&value<=hi?value:NAN;
  }
  static double integer_(const std::string &text) {
    const double n=number_(text,0,10000000);
    return std::isfinite(n)&&std::floor(n)==n?n:NAN;
  }
  static Print print_(const std::string &s) {
    if(s=="printing")return Print::PRINTING;
    if(s=="paused")return Print::PAUSED;
    if(s=="complete")return Print::COMPLETE;
    if(s=="standby")return Print::STANDBY;
    if(s=="cancelled")return Print::CANCELLED;
    if(s=="error")return Print::ERROR;
    if(s=="unavailable"||s=="offline")return Print::UNAVAILABLE;
    return Print::UNKNOWN;
  }
  static Host host_(const std::string &s) {
    if(s=="ready")return Host::READY;
    if(s=="startup")return Host::STARTUP;
    if(s=="shutdown")return Host::SHUTDOWN;
    if(s=="error")return Host::ERROR;
    if(s=="unavailable"||s=="offline")return Host::UNAVAILABLE;
    return Host::UNKNOWN;
  }
  static bool host_ready_(const Slot &s){return !s.host_seen||s.host==Host::READY;}
  static bool live_(const Slot &s){return host_ready_(s)&&s.print==Print::PRINTING;}
  static Marker marker_(const std::string &s) {
    if(s=="PS:READY")return Marker::READY;
    if(s=="PS:HOME")return Marker::HOME;
    if(s=="PS:HEAT")return Marker::HEAT;
    if(s=="PS:LOAD")return Marker::LOAD;
    if(s=="PS:UNLOAD")return Marker::UNLOAD;
    if(s=="PS:LEVEL")return Marker::LEVEL;
    if(s=="PS:CALIBRATE")return Marker::CALIBRATE;
    return Marker::INVALID;
  }
  static const char *marker_stage_(Marker m) {
    switch(m) {
      case Marker::HOME:return "homing_toolhead";
      case Marker::HEAT:return "printsphere_heating";
      case Marker::LOAD:return "filament_loading";
      case Marker::UNLOAD:return "filament_unloading";
      case Marker::LEVEL:return "auto_bed_leveling";
      case Marker::CALIBRATE:return "printsphere_calibrating";
      default:return nullptr;
    }
  }
  static double time_unit_(const std::string &s) {
    if(s=="h"||s=="hr"||s=="hour"||s=="hours")return 60;
    if(s=="min"||s=="m"||s=="minute"||s=="minutes")return 1;
    if(s=="s"||s=="sec"||s=="second"||s=="seconds")return 1.0/60;
    if(s=="ms"||s=="millisecond"||s=="milliseconds")return 1.0/60000;
    if(s=="d"||s=="day"||s=="days")return 1440;
    return NAN;
  }
  static TempUnit temperature_unit_(const std::string &s) {
    if(s=="°c"||s=="c"||s=="celsius")return TempUnit::CELSIUS;
    if(s=="°f"||s=="f"||s=="fahrenheit")return TempUnit::FAHRENHEIT;
    if(s=="k"||s=="kelvin")return TempUnit::KELVIN;
    return TempUnit::UNKNOWN;
  }
  static double remaining_(const Slot &s) {
    const double value=s.remaining_raw*s.minutes_per_unit;
    return std::isfinite(value)&&value>=0&&value<=100000000?value:NAN;
  }
  static void number_to_(DirectSources &out,size_t p,DirectSources::Field field,double value) {
    if(!std::isfinite(value)){out.set(p,field,"unknown");return;}
    char text[32];std::snprintf(text,sizeof(text),"%.9g",value);out.set(p,field,text);
  }
  static void publish_(DirectSources &out,size_t p,const Slot &s) {
    using F=DirectSources::Field;
    const bool host_error=s.host_seen&&(s.host==Host::ERROR||s.host==Host::SHUTDOWN);
    const bool print_error=s.print==Print::ERROR;
    const bool blocked=!host_ready_(s);
    const char *state="unknown",*stage="unknown";
    if(s.host_seen&&s.host==Host::UNAVAILABLE)state="unavailable";
    else if(host_error)state="error";
    else if(s.host_seen&&s.host==Host::STARTUP)state="init";
    else if(!blocked)switch(s.print){
      case Print::PRINTING:state="running";stage="printing";break;
      case Print::PAUSED:state="pause";stage="idle";break;
      case Print::COMPLETE:state="finish";stage="idle";break;
      case Print::STANDBY:state="idle";stage="idle";break;
      case Print::CANCELLED:state="cancelled";stage="idle";break;
      case Print::ERROR:state="failed";stage="idle";break;
      case Print::UNAVAILABLE:state="unavailable";break;
      default:break;
    }
    const bool print_known=s.print!=Print::UNKNOWN&&s.print!=Print::UNAVAILABLE;
    const bool known=host_error||(!blocked&&print_known);
    if(!blocked&&print_known&&!print_error&&s.print!=Print::PAUSED)
      if(const char *marked=marker_stage_(s.marker))stage=marked;
    out.set(p,F::STATUS,state);out.set(p,F::STAGE,stage);
    // HMS is a Bambu concept. The unified error flag comes from the explicit
    // Klippy/print error states, with their original messages.
    out.set(p,F::HMS,known?"0":"unknown");
    out.set(p,F::PRINT_ERROR,host_error||(!blocked&&print_error)?"1":known?"0":"unknown");
    if(host_error||(!blocked&&print_error)) {
      out.set(p,F::PRINT_ERROR_CODE,"unknown");
      const auto &message=host_error?s.host_message:s.print_message;
      out.set(p,F::PRINT_ERROR_MESSAGE,message.empty()?"unknown":message);
    }
    double progress=NAN,remaining=NAN,layer=NAN,total=NAN;
    if(!blocked&&s.print==Print::PRINTING) {
      progress=s.progress.current();remaining=s.remaining.current();layer=s.layer.current();total=s.total.current();
    }else if(!blocked&&(s.print==Print::PAUSED||s.print==Print::ERROR)) {
      progress=s.progress.paused();remaining=s.remaining.paused();
      layer=s.layer.paused();total=s.total.paused();
    }else if(!blocked&&s.print==Print::COMPLETE) {
      // An explicit completed job is semantically complete. Upstream's zero
      // is a non-printing placeholder, not a report that completion became 0%.
      progress=100;remaining=0;layer=s.layer.paused();total=s.total.paused();
    }
    out.set(p,F::REMAINING_UNIT,"min");
    number_to_(out,p,F::PROGRESS,progress);number_to_(out,p,F::REMAINING,remaining);
    number_to_(out,p,F::LAYER,layer);number_to_(out,p,F::TOTAL_LAYERS,total);
    number_to_(out,p,F::NOZZLE,s.nozzle.value());number_to_(out,p,F::BED,s.bed.value());
    number_to_(out,p,F::CHAMBER,s.chamber.value());
  }
  void sync_(const DirectSources &sources) {
    if(!have_generation_||generation_!=sources.connection_generation()) {
      slots_={};generation_=sources.connection_generation();have_generation_=true;
    }
  }
  std::array<Slot,DirectSources::PRINTERS> slots_{};
  uint32_t generation_{0};bool have_generation_{false},last_refresh_valid_{false};
};

} // namespace printsphere
