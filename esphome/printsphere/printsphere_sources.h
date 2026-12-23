#pragma once
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "printsphere_download.h"

namespace printsphere {

// Core telemetry subscribes to each printer's raw Home Assistant entities.
// Optional file-download progress uses the companion's atomic display_state.
// There is no synthetic heartbeat or timeout on an unchanged valid value.
// All imports are bounded. Native API subscription callbacks own no UI objects.
class DirectSources {
 public:
  static constexpr size_t PRINTERS = 10;
  static constexpr size_t AMS_UNITS = 4;
  static constexpr size_t TRAYS = 4;
  static constexpr size_t EXTERNALS = 3;
  enum class Field : uint8_t {
    STATUS, STAGE, PROGRESS, REMAINING, REMAINING_UNIT, NOZZLE,
    LEFT_NOZZLE, RIGHT_NOZZLE, BED, CHAMBER, LAYER, TOTAL_LAYERS,
    JOB, HMS, PRINT_ERROR, ACTIVE_NOZZLE, LIGHT, ACTIVE_TRAY,
    FILAMENT_STEP, HMS_ERRORS, HMS_ERRORS_CAPS, HMS_ERROR, HMS_ERROR_CAPS,
    HOTEND_RACK, PAUSE_STATE, PAUSE_NAME, RESUME_STATE, RESUME_NAME,
    STOP_STATE, STOP_NAME, HMS_COUNT, HMS_CODE_1, HMS_MESSAGE_1,
    HMS_CODE_2, HMS_MESSAGE_2, HMS_CODE_3, HMS_MESSAGE_3,
    PRINT_ERROR_CODE, PRINT_ERROR_MESSAGE, COVER_URL, CAMERA_URL, COVER_STAMP, DOWNLOAD,
    COVER_NATIVE_URL, COUNT
  };
  enum class AmsField : uint8_t { TEMPERATURE, HUMIDITY, DRYING, COUNT };
  enum class TrayField : uint8_t { STATE, TYPE, COLOR, REMAIN, ACTIVE, EMPTY, NAME, COUNT };
  struct PrinterConfig {
    std::string prefix;
    std::array<std::string, AMS_UNITS> ams;
    std::array<std::string, EXTERNALS> external;
    // Full entity IDs; empty uses the normal prefix + pause/resume/stop suffix.
    std::array<std::string, 3> buttons;
    std::string light;
  };
  using Config = std::array<PrinterConfig, PRINTERS>;
  using Callback = std::function<void(const std::string &)>;

  static Config default_config() {
    Config c{};
    c[0].prefix = "h2c_000000000000001";
    c[1].prefix = "a1_000000000000002";
    c[2].prefix = "a1_000000000000003";
    for (size_t p = 0; p < PRINTERS; ++p) {
      if (c[p].prefix.empty()) continue;
      const size_t units = p == 0 ? 4 : 1;
      for (size_t u = 0; u < units; ++u)
        c[p].ams[u] = c[p].prefix + "_ams_" + std::to_string(u + 1);
      c[p].external[0] = "sensor." + c[p].prefix + "_externalspool_external_spool";
      if (p == 0)
        c[p].external[1] = "sensor." + c[p].prefix + "_externalspool2_external_spool";
      c[p].external[2] = "sensor." + c[p].prefix + "_external_spool";
    }
    return c;
  }

  static const char *profile_name(size_t p) {
    static constexpr const char *names[] = {"H2C", "A1-1", "A1-2", "P4", "P5", "P6", "P7", "P8", "P9", "P10"};
    return p < PRINTERS ? names[p] : "UNKNOWN";
  }
  const char *profile_name() const { return profile_name(selected_); }
  size_t selected() const { return selected_; }
  // link(bool) still represents the HA connection. Direct printers keep their
  // own freshness lifetime; a deliberate MQTT rotation need not drop a slot.
  bool linked(size_t p) const {
    return p < PRINTERS && (direct_[p] ? direct_linked_[p] : ha_linked_);
  }
  bool selected_linked() const { return linked(selected_); }
  bool linked() const {
    if (ha_linked_) return true;
    for (size_t p = 0; p < PRINTERS; ++p) if (direct_[p] && direct_linked_[p]) return true;
    return false;
  }
  bool direct(size_t p) const { return p < PRINTERS && direct_[p]; }
  uint32_t revision() const { return revision_; }
  // The broad token remains available to media/legacy consumers. Focus and
  // gauge packets have narrower tokens below, so unrelated callbacks do not
  // rebuild or reclassify data that has not changed.
  uint32_t selected_revision() const { return selected_revision_; }
  // Independent consumers observe only the domains they actually use. AMS and
  // image-token updates must not rebuild the 19-field gauge packet or rescan
  // every printer's status. Revisions are unsigned equality tokens, not clocks.
  uint32_t observation_revision(size_t p) const { return p < PRINTERS ? observation_revisions_[p] : 0; }
  uint32_t selected_status_revision() const { return selected_status_revision_; }
  uint32_t selected_filament_revision() const { return selected_filament_revision_; }
  uint32_t selected_detail_revision(size_t domain) const {
    return domain < selected_detail_revisions_.size() ? selected_detail_revisions_[domain] : 0;
  }
  uint32_t connection_generation() const { return connection_generation_; }
  size_t subscriptions() const { return subscriptions_; }
  // Matches status::OperationContext bits without coupling either portable
  // header to the other. A terminal edge invalidates retained operations until
  // their raw field actually changes from an already observed baseline value.
  uint8_t operation_context(size_t p) const {
    if (!linked(p) || !data_[p]) return 0;
    const auto &v = *data_[p];
    return static_cast<uint8_t>((v.stage_after_terminal ? 1U : 0U) |
      (v.filament_after_terminal ? 2U : 0U) | (v.terminal_seen ? 4U : 0U));
  }
  uint8_t operation_context() const { return operation_context(selected_); }

  // A changed raw value is eligible for latest-printer follow only when it is
  // actual usable telemetry. The caller also requires set*() == true, so an
  // unchanged repeated subscription delivery does not advance focus time.
  // Entity names/units and image authentication URLs are configuration, not
  // printer activity; their initial delivery must not steal selection.
  static bool valid_refresh(Field f, const std::string &raw) {
    if (f >= Field::COUNT || !refresh_text(raw)) return false;
    switch (f) {
      case Field::NOZZLE: case Field::LEFT_NOZZLE: case Field::RIGHT_NOZZLE:
      case Field::BED: case Field::CHAMBER:
        return refresh_number(raw, -40.0, 500.0);
      case Field::PROGRESS: return refresh_number(raw, 0.0, 100.0);
      case Field::DOWNLOAD: {const auto d=parse_download(raw);return d.phase==DownloadSample::Phase::PREPARE;}
      case Field::REMAINING: return refresh_number(raw, 0.0, 100000000.0);
      case Field::LAYER: case Field::TOTAL_LAYERS: case Field::HMS_COUNT:
        return refresh_number(raw, 0.0, 100000000.0);
      case Field::HMS: case Field::PRINT_ERROR: case Field::LIGHT:
        return refresh_boolean(raw);
      case Field::REMAINING_UNIT: case Field::PAUSE_STATE: case Field::RESUME_STATE:
      case Field::STOP_STATE: case Field::PAUSE_NAME: case Field::RESUME_NAME:
      case Field::STOP_NAME: case Field::COVER_URL: case Field::CAMERA_URL:
      case Field::COVER_STAMP: case Field::COVER_NATIVE_URL:
        return false;
      default: return true;
    }
  }
  static bool valid_refresh(AmsField f, const std::string &raw) {
    if (f >= AmsField::COUNT || !refresh_text(raw)) return false;
    if (f == AmsField::DRYING) return refresh_boolean(raw);
    return f == AmsField::TEMPERATURE ? refresh_number(raw, -40.0, 500.0) : refresh_number(raw, 0.0, 100.0);
  }
  static bool valid_refresh(TrayField f, const std::string &raw) {
    if (f >= TrayField::COUNT || !refresh_text(raw)) return false;
    if (f == TrayField::ACTIVE || f == TrayField::EMPTY) return refresh_boolean(raw);
    if (f == TrayField::REMAIN) return refresh_number(raw, 0.0, 100.0);
    return f != TrayField::NAME;
  }

  void configure(const Config &config) {
    static constexpr const char *commands[] = {"pause", "resume", "stop"};
    for (size_t p = 0; p < PRINTERS; ++p) {
      for (size_t b = 0; b < 3; ++b)
        targets_[p][b] = config[p].buttons[b].empty() ?
          (config[p].prefix.empty() ? std::string() : "button." + config[p].prefix + "_" + commands[b]) : config[p].buttons[b];
      targets_[p][3] = config[p].light.empty() ?
        (config[p].prefix.empty() ? std::string() : "light." + config[p].prefix + "_chamber_light") : config[p].light;
    }
  }

  bool select(size_t p) {
    if (p >= PRINTERS || p == selected_) return false;
    selected_ = p;
    ++revision_;
    ++selected_revision_;
    mark_domains_(p, CHANGE_ALL & ~CHANGE_OBSERVATION);
    return true;
  }

  // No cache is allocated for an untouched slot. Each populated printer owns
  // its core values; AMS units and external trays are allocated only on input.
  // This fixed-storage estimate excludes string heap capacities and allocator
  // overhead, so it is a cache accounting metric, not a free-heap measurement.
  size_t allocated_printers() const {
    size_t count = 0;
    for (const auto &p : data_) count += p != nullptr;
    return count;
  }
  size_t cache_storage_bytes() const {
    size_t bytes = sizeof(*this);
    for (const auto &p : data_) if (p) {
      bytes += sizeof(Printer);
      for (const auto &a : p->ams) if (a) bytes += sizeof(Ams);
      for (const auto &t : p->external) if (t) bytes += sizeof(Tray);
    }
    return bytes;
  }

  bool configure_transport(size_t p, bool use_direct) {
    if (p >= PRINTERS || direct_[p] == use_direct) return false;
    direct_[p] = use_direct;
    direct_linked_[p] = false;
    clear_printer_(p, false);
    changed_(p);
    return true;
  }

  // Call before HA callbacks and in the main loop. HA session changes cannot
  // invalidate a direct printer's core data. HA image URLs are separate data
  // and must be received again from the new authenticated HA session.
  bool link(bool connected) {
    if (connected == ha_linked_) return false;
    ha_linked_ = connected;
    ++connection_generation_;
    for (size_t p = 0; p < PRINTERS; ++p) {
      if (direct_[p]) clear_media_(p);
      else { clear_printer_(p, false); mark_domains_(p, CHANGE_ALL); }
    }
    ++revision_;
    if (!direct_[selected_] || data_[selected_]) ++selected_revision_;
    return true;
  }

  // The direct adapter decides when a slot expires. Set false on actual TTL,
  // authentication/configuration invalidation, not on routine broker rotation.
  bool link_direct(size_t p, bool connected) {
    if (p >= PRINTERS || !direct_[p] || direct_linked_[p] == connected) return false;
    direct_linked_[p] = connected;
    clear_printer_(p, ha_linked_);
    changed_(p);
    return true;
  }

  bool set(size_t p, Field f, const std::string &s) {
    if (!linked(p) || f >= Field::COUNT) return false;
    return set_core_(p, f, s);
  }
  // Optional HA image entities can accompany a direct printer even while its
  // core is not fresh. Readiness still gates the displayed image; this does not
  // let a media callback make the printer online or create operation events.
  bool set_media(size_t p, Field f, const std::string &s) {
    if (!ha_linked_ || p >= PRINTERS || !media_field_(f)) return false;
    return set_core_(p, f, s);
  }

  // A direct MQTT frame can contain both a job-terminal edge and its final
  // stage. Bracket that frame so accompanying stages establish a baseline;
  // only a later frame's actual stage change can be a manual operation.
  // Independent HA entity callbacks intentionally keep the ordinary path.
  void begin_snapshot(size_t p) {
    if (!linked(p)) return;
    auto &printer = ensure_printer_(p);
    printer.snapshot_open = true;
    printer.snapshot_terminal_edge = false;
  }
  void end_snapshot(size_t p) {
    if (p >= PRINTERS || !data_[p]) return;
    data_[p]->snapshot_open = data_[p]->snapshot_terminal_edge = false;
  }

 private:
  bool set_core_(size_t p, Field f, const std::string &s) {
    size_t limit = 48;
    if (f == Field::STAGE || f == Field::FILAMENT_STEP) limit = 80;
    if (f == Field::JOB || f == Field::HOTEND_RACK || f == Field::PAUSE_NAME ||
        f == Field::RESUME_NAME || f == Field::STOP_NAME) limit = 96;
    if (f == Field::HMS_ERRORS || f == Field::HMS_ERRORS_CAPS ||
        f == Field::HMS_ERROR || f == Field::HMS_ERROR_CAPS) limit = 192;
    if (f == Field::HMS_MESSAGE_1 || f == Field::HMS_MESSAGE_2 ||
        f == Field::HMS_MESSAGE_3 || f == Field::PRINT_ERROR_MESSAGE) limit = 96;
    if (f == Field::COVER_URL || f == Field::CAMERA_URL || f == Field::COVER_NATIVE_URL) limit = 768;
    if (f == Field::COVER_STAMP) limit = 96;
    if (f == Field::DOWNLOAD) limit = 80;
    auto &printer = ensure_printer_(p);
    // Repeated API/full-report values are the common path. Avoid numeric
    // parsing, lowercase copies and sanitization for an exact duplicate.
    // Sanitizing a boundary pipe/control can leave a space in stored text.
    // Feeding that stored string back still has to apply the normal trim.
    if (printer.core[index(f)].seen && printer.core[index(f)].text == s &&
        (s.empty() || (!std::isspace(static_cast<unsigned char>(s.front())) &&
                       !std::isspace(static_cast<unsigned char>(s.back()))))) return false;
    if (numeric_field(f) && same_number(printer.core[index(f)], s) && valid_refresh(f, s)) return false;
    const bool already_seen = printer.core[index(f)].seen && valid_refresh(f, printer.core[index(f)].text);
    const bool operation_field = f == Field::STATUS || f == Field::STAGE || f == Field::FILAMENT_STEP;
    const std::string previous_state = operation_field ? lower(printer.core[index(f)].text) : std::string();
    const bool changed = update(p, printer.core[index(f)], s, limit, core_domains_(f));
    const bool semantic_change = changed && (!operation_field || previous_state != lower(printer.core[index(f)].text));
    if (changed && f == Field::DOWNLOAD) {
      printer.download=parse_download(s);
    }
    if (semantic_change && f == Field::STATUS) {
      const auto value = lower(printer.core[index(f)].text);
      // Closing a prepare cycle fences off retained previous-job percentages.
      // A payload for a new session may arrive before or after the STATUS event.
      if((previous_state=="prepare"||previous_state=="preparing")&&
         value!="prepare"&&value!="preparing"&&
         printer.download.phase==DownloadSample::Phase::PREPARE)
        printer.closed_download_session=printer.download.session;
      const bool terminal = value == "finish" || value == "finished" || value == "complete" ||
        value == "completed" || value == "canceled" || value == "cancelled" || value == "failed" || value == "error";
      const bool printing = value == "running" || value == "printing" || value == "prepare" ||
        value == "preparing" || value == "slicing" || value == "init";
      if (terminal || printing) {
        printer.terminal_seen = terminal;
        printer.stage_after_terminal = printer.filament_after_terminal = false;
      }
      if (terminal && printer.snapshot_open) printer.snapshot_terminal_edge = true;
    }
    if (semantic_change && printer.terminal_seen) {
      const bool real_transition = already_seen && valid_refresh(f, s) && !printer.snapshot_terminal_edge;
      if (f == Field::STAGE) printer.stage_after_terminal = real_transition;
      if (f == Field::FILAMENT_STEP) printer.filament_after_terminal = real_transition;
    }
    if (changed && f == Field::HMS && boolean(printer.core[index(f)]) == 0) {
      for (Field detail : {Field::HMS_COUNT, Field::HMS_CODE_1, Field::HMS_MESSAGE_1,
          Field::HMS_CODE_2, Field::HMS_MESSAGE_2, Field::HMS_CODE_3, Field::HMS_MESSAGE_3,
          Field::HMS_ERRORS, Field::HMS_ERRORS_CAPS, Field::HMS_ERROR, Field::HMS_ERROR_CAPS})
        printer.core[index(detail)].reset();
    }
    if (changed && f == Field::PRINT_ERROR && boolean(printer.core[index(f)]) == 0) {
      printer.core[index(Field::PRINT_ERROR_CODE)].reset();
      printer.core[index(Field::PRINT_ERROR_MESSAGE)].reset();
    }
    return changed;
  }

 public:
  bool set_ams(size_t p, size_t u, AmsField f, const std::string &s) {
    if (!linked(p) || u >= AMS_UNITS || f >= AmsField::COUNT) return false;
    auto &ams = ensure_ams_(p, u);
    if (f != AmsField::DRYING && same_number(ams.info[index(f)], s) && valid_refresh(f, s)) return false;
    return update(p, ams.info[index(f)], s, 32, CHANGE_AMS0 << u);
  }
  bool set_tray(size_t p, size_t u, size_t t, TrayField f, const std::string &s) {
    if (!linked(p) || u >= AMS_UNITS || t >= TRAYS || f >= TrayField::COUNT) return false;
    auto &tray = ensure_ams_(p, u).trays[t];
    if (f == TrayField::REMAIN && same_number(tray[index(f)], s) && valid_refresh(f, s)) return false;
    return update(p, tray[index(f)], s, f == TrayField::NAME ? 64 : 32, CHANGE_AMS0 << u);
  }
  bool set_external(size_t p, size_t candidate, TrayField f, const std::string &s) {
    if (!linked(p) || candidate >= EXTERNALS || f >= TrayField::COUNT) return false;
    auto &tray = ensure_external_(p, candidate);
    if (f == TrayField::REMAIN && same_number(tray[index(f)], s) && valid_refresh(f, s)) return false;
    return update(p, tray[index(f)], s, f == TrayField::NAME ? 64 : 32, CHANGE_EXTERNAL);
  }

  const std::string &value(Field f) const { return value(selected_, f); }
  bool seen(Field f) const { return seen(selected_, f); }
  const std::string &value(size_t p, Field f) const {
    static const std::string empty;
    return p < PRINTERS && f < Field::COUNT && data_[p] ? data_[p]->core[index(f)].text : empty;
  }
  bool seen(size_t p, Field f) const {
    return p < PRINTERS && f < Field::COUNT && data_[p] && data_[p]->core[index(f)].seen;
  }
  // Slot 1 is the local H2C. Retain the raw notification in diagnostics.
  // A pause, an actual print error or any other HMS restores full priority.
  bool h2c_notice(size_t p) const {
    if(p!=0 || !direct(p) || value(p,Field::PRINT_ERROR)!="off" ||
       value(p,Field::HMS)!="on")return false;
    const auto &state=value(p,Field::STATUS);
    if(state!="running" && state!="finish" && state!="idle" && state!="prepare")return false;
    const auto advisory=[](const std::string &code){
      return code=="HMS_0500_0600_0002_0005" || code=="HMS_0500_0600_0002_0006";
    };
    const auto &count=value(p,Field::HMS_COUNT);
    return advisory(value(p,Field::HMS_CODE_1)) &&
      (count=="1" || (count=="2" && advisory(value(p,Field::HMS_CODE_2))));
  }
  int error_state(size_t p) const {
    if (!linked(p) || !data_[p] || status_unavailable(p)) return -1;
    const int hms = h2c_notice(p) ? 0 : boolean(data_[p]->core[index(Field::HMS)]);
    const int pe = boolean(data_[p]->core[index(Field::PRINT_ERROR)]);
    return hms == 1 || pe == 1 ? 1 : hms == 0 && pe == 0 ? 0 : -1;
  }

  DownloadView download_view(size_t slot) const {
    DownloadView out;
    if(!linked(slot)||!data_[slot]||!online(slot))return out;
    const auto &p=*data_[slot];
    const auto &ps=p.core[index(Field::STATUS)].text;
    // PREPARE alone guarantees preparation, not a valid transfer percentage.
    if(!refresh_equal(ps,"prepare")&&!refresh_equal(ps,"preparing"))return out;
    out.preparing=true;
    if(p.download.phase==DownloadSample::Phase::PREPARE&&
       p.download.session!=p.closed_download_session){
      out.verified=true;out.percent=p.download.percent;out.session=p.download.session;
    }
    return out;
  }
  DownloadView download_view()const{return download_view(selected_);}

  bool ready() const { return ready(selected_); }
  bool ready(size_t slot) const {
    if (!linked(slot) || !data_[slot]) return false;
    const auto &p = *data_[slot];
    // Offline is a received printer state, useful for displaying OFFLINE.
    if (known(p.core[index(Field::STATUS)])) return true;
    for (Field f : {Field::NOZZLE, Field::LEFT_NOZZLE, Field::RIGHT_NOZZLE,
                    Field::BED, Field::CHAMBER}) {
      const double n = number(p.core[index(f)]);
      if (std::isfinite(n) && n >= -40 && n <= 500) return true;
    }
    const double progress = number(p.core[index(Field::PROGRESS)]);
    if (std::isfinite(progress) && progress >= 0 && progress <= 100) return true;
    const double remaining = number(p.core[index(Field::REMAINING)]);
    return std::isfinite(remaining) && remaining >= 0;
  }
  bool online() const { return online(selected_); }
  bool online(size_t slot) const {
    if (!linked(slot) || !data_[slot]) return false;
    const auto &s = data_[slot]->core[index(Field::STATUS)];
    return known(s) && !refresh_equal(s.text,"offline");
  }
  bool status_unavailable() const { return status_unavailable(selected_); }
  bool status_unavailable(size_t slot) const {
    if (slot >= PRINTERS) return true;
    if (!data_[slot]) return false;
    const auto &s = data_[slot]->core[index(Field::STATUS)];
    return s.seen && (refresh_equal(s.text,"offline") || refresh_equal(s.text,"unavailable"));
  }
  bool can_command(const std::string &command) const {
    if (!ready() || !online()) return false;
    const std::string status = lower(value(Field::STATUS));
    const auto caps = capabilities();
    const bool running = status == "running" || status == "printing";
    const bool paused = status == "pause" || status == "paused";
    if (command == "pause") return caps[0] == '1' && running;
    if (command == "resume") return caps[1] == '1' && paused;
    if (command == "stop") return caps[2] == '1' &&
      (running || paused || status == "prepare" || status == "preparing");
    return command == "light" && caps[3] == '1';
  }
  std::string command_target(const std::string &command) const {
    const int n = command == "pause" ? 0 : command == "resume" ? 1 :
                  command == "stop" ? 2 : command == "light" ? 3 : -1;
    return n < 0 ? std::string() : targets_[selected_][static_cast<size_t>(n)];
  }

  std::vector<std::string> status_packet(bool controls_enabled) const {
    std::vector<std::string> out(19, "unknown");
    out[0] = profile_name();
    const Field fields[] = {Field::STATUS, Field::STAGE, Field::PROGRESS,
      Field::REMAINING, Field::NOZZLE, Field::LEFT_NOZZLE, Field::RIGHT_NOZZLE,
      Field::BED, Field::CHAMBER, Field::LAYER, Field::TOTAL_LAYERS, Field::JOB};
    for (size_t i = 0; i < 12; ++i) out[i + 1] = printable(core(fields[i]));
    out[1] = lower(out[1]);
    out[2] = lower(out[2]);
    const double remaining = number(core(Field::REMAINING));
    if (std::isfinite(remaining) && remaining >= 0) {
      const std::string unit = lower(value(Field::REMAINING_UNIT));
      const double minutes = remaining * ((unit == "h" || unit == "hr" || unit == "hours" || unit == "hour") ? 60.0 :
        (unit == "s" || unit == "sec" || unit == "seconds" || unit == "second") ? 1.0 / 60.0 : 1.0);
      if (std::isfinite(minutes) && minutes <= 100000000.0)
        out[4] = std::to_string(static_cast<long>(std::lround(minutes)));
    }
    const int hms = h2c_notice(selected_) ? 0 : boolean(core(Field::HMS)), error = boolean(core(Field::PRINT_ERROR));
    out[13] = hms == 1 || error == 1 ? "1" : hms == 0 && error == 0 ? "0" : "?";
    out[14] = lower(printable(core(Field::ACTIVE_NOZZLE)));
    out[15] = capabilities();
    out[16] = lower(printable(core(Field::LIGHT)));
    out[17] = printable(core(Field::ACTIVE_TRAY));
    out[18] = controls_enabled ? "1" : "0";
    if (status_unavailable() || !selected_linked()) {
      // The printer explicitly went unavailable: do not show last known numbers
      // as current merely because some HA entities retained their old state.
      for (size_t i = 2; i < 13; ++i) out[i] = "unknown";
      out[13] = "?";
      out[14] = "unknown";
      out[15] = "0000";
      out[16] = out[17] = "unknown";
    }
    return out;
  }

  std::vector<std::string> ams_packet(size_t unit) const {
    if (unit >= AMS_UNITS || !selected_linked() || status_unavailable() || !data_[selected_] || !data_[selected_]->ams[unit]) return {};
    const auto &a = *data_[selected_]->ams[unit];
    bool present = false;
    for (const auto &v : a.info) present = present || known(v);
    for (const auto &t : a.trays) present = present || known(t[index(TrayField::STATE)]);
    std::vector<std::string> out;
    out.reserve(21);
    out.emplace_back(profile_name());
    out.emplace_back(present ? "1" : "0");
    out.push_back(printable(a.info[index(AmsField::TEMPERATURE)]));
    out.push_back(printable(a.info[index(AmsField::HUMIDITY)]));
    out.push_back(bool_text(a.info[index(AmsField::DRYING)]));
    for (const auto &t : a.trays) {
      const bool available = known(t[index(TrayField::STATE)]);
      out.push_back(available ? material(t) : "unknown");
      out.push_back(available ? printable(t[index(TrayField::COLOR)]) : "unknown");
      double remain = available ? number(t[index(TrayField::REMAIN)]) : NAN;
      out.push_back(std::isfinite(remain) && remain >= 0 && remain <= 100 ?
        std::to_string(static_cast<int>(std::lround(remain))) : "-1");
      out.push_back(available ? bool_text(t[index(TrayField::ACTIVE)]) : "?");
    }
    return out;
  }

  std::vector<std::string> external_packet() const {
    if (!selected_linked() || status_unavailable() || !data_[selected_]) return {};
    const Tray *chosen = nullptr;
    for (const auto &slot : data_[selected_]->external) {
      if (!slot) continue;
      const auto &t = *slot;
      if (!known(t[index(TrayField::STATE)])) continue;
      if (chosen == nullptr) chosen = &t;
      if (boolean(t[index(TrayField::ACTIVE)]) == 1) { chosen = &t; break; }
    }
    if (chosen == nullptr) return {};
    const auto &t = *chosen;
    return {profile_name(), material(t), printable(t[index(TrayField::COLOR)]),
      bool_text(t[index(TrayField::ACTIVE)]), printable(t[index(TrayField::NAME)]),
      printable(core(Field::HOTEND_RACK))};
  }

  std::vector<std::string> errors_packet() const {
    if (!selected_linked() || status_unavailable()) return {profile_name(), "Error data unavailable"};
    std::string codes, descriptions;
    auto append = [](std::string &dst, const std::string &part) {
      if (part.empty()) return;
      if (!dst.empty()) dst += "; ";
      dst += part;
    };
    const bool print_error = boolean(core(Field::PRINT_ERROR)) == 1;
    const bool hms = boolean(core(Field::HMS)) == 1;
    if (print_error) {
      append(codes, "PRINT " + (known(core(Field::PRINT_ERROR_CODE)) ? clean(value(Field::PRINT_ERROR_CODE), 24) : "ERROR"));
      if (known(core(Field::PRINT_ERROR_MESSAGE))) append(descriptions, clean(value(Field::PRINT_ERROR_MESSAGE), 64));
    }
    if (hms) {
      const double raw_count = number(core(Field::HMS_COUNT));
      const int count = std::isfinite(raw_count) && raw_count >= 0 && raw_count <= 1000000 ?
        static_cast<int>(raw_count) : -1;
      const Field code_fields[] = {Field::HMS_CODE_1, Field::HMS_CODE_2, Field::HMS_CODE_3};
      const Field message_fields[] = {Field::HMS_MESSAGE_1, Field::HMS_MESSAGE_2, Field::HMS_MESSAGE_3};
      bool have_flat = false;
      for (int i = 0; i < std::min(count, 3); ++i) {
        const auto &c = core(code_fields[i]);
        const auto &m = core(message_fields[i]);
        append(codes, "HMS" + std::to_string(i + 1) + " " + (known(c) ? clean(c.text, 24) : "?"));
        if (known(m)) append(descriptions, clean(m.text, 48));
        have_flat = true;
      }
      if (count > 3) append(codes, "+" + std::to_string(count - 3) + " more HMS");
      if (!have_flat) {
        // Optional compatibility for older integration versions. Main bindings
        // use the current Count / 1-Code / 1-Error flat attribute layout.
        bool legacy = false;
        if (count < 0) for (Field f : {Field::HMS_ERRORS, Field::HMS_ERRORS_CAPS, Field::HMS_ERROR, Field::HMS_ERROR_CAPS}) {
          const auto &v = core(f);
          if (known(v) && v.text != "{}" && v.text != "[]") {
            append(descriptions, v.text); legacy = true; break;
          }
        }
        append(codes, legacy ? "HMS" : "HMS ACTIVE - see HA");
      }
    }
    if (!hms && !print_error)
      return {profile_name(), boolean(core(Field::HMS)) == 0 && boolean(core(Field::PRINT_ERROR)) == 0 ?
        "No reported errors" : "Error data unavailable"};
    // Put all sampled codes and the omitted-count note before descriptions, so
    // long messages cannot hide a second code. The screen currently shows 150.
    if (!descriptions.empty()) codes += ": " + descriptions;
    return {profile_name(), clean(codes, 192)};
  }
  std::vector<std::string> filament_packet() const {
    return {profile_name(), lower(printable(core(Field::FILAMENT_STEP)))};
  }

  // register_fn(entity string, attribute string, Callback). The ESPHome adapter
  // must copy entity/attribute names into its subscription; callbacks receive an
  // owning temporary string so no RX buffer reference survives the callback.
  template<class Register, class Probe>
  size_t bind(Register register_fn, Probe probe, const Config &config) {
    if (bound_) return subscriptions_;
    bound_ = true;
    struct Spec { Field field; const char *domain; const char *suffix; const char *attribute; bool dual; };
    static constexpr Spec specs[] = {
      {Field::STATUS,"sensor","print_status","",false},
      {Field::STAGE,"sensor","current_stage","",false},
      {Field::PROGRESS,"sensor","print_progress","",false},
      {Field::DOWNLOAD,"sensor","print_file_download","display_state",false},
      {Field::REMAINING,"sensor","remaining_time","",false},
      {Field::REMAINING_UNIT,"sensor","remaining_time","unit_of_measurement",false},
      {Field::NOZZLE,"sensor","nozzle_temperature","",false},
      {Field::LEFT_NOZZLE,"sensor","left_nozzle_temperature","",true},
      {Field::RIGHT_NOZZLE,"sensor","right_nozzle_temperature","",true},
      {Field::BED,"sensor","bed_temperature","",false},
      {Field::CHAMBER,"sensor","chamber_temperature","",true},
      {Field::LAYER,"sensor","current_layer","",false},
      {Field::TOTAL_LAYERS,"sensor","total_layer_count","",false},
      {Field::JOB,"sensor","task_name","",false},
      {Field::HMS,"binary_sensor","hms_errors","",false},
      {Field::PRINT_ERROR,"binary_sensor","print_error","",false},
      {Field::ACTIVE_NOZZLE,"sensor","active_nozzle","",true},
      {Field::ACTIVE_TRAY,"sensor","active_tray","",false},
      {Field::FILAMENT_STEP,"sensor","filament_change_status","",false},
      {Field::HMS_COUNT,"binary_sensor","hms_errors","Count",false},
      {Field::HMS_CODE_1,"binary_sensor","hms_errors","1-Code",false},
      {Field::HMS_MESSAGE_1,"binary_sensor","hms_errors","1-Error",false},
      {Field::HMS_CODE_2,"binary_sensor","hms_errors","2-Code",false},
      {Field::HMS_MESSAGE_2,"binary_sensor","hms_errors","2-Error",false},
      {Field::HMS_CODE_3,"binary_sensor","hms_errors","3-Code",false},
      {Field::HMS_MESSAGE_3,"binary_sensor","hms_errors","3-Error",false},
      {Field::PRINT_ERROR_CODE,"binary_sensor","print_error","code",false},
      {Field::PRINT_ERROR_MESSAGE,"binary_sensor","print_error","error",false},
      {Field::HOTEND_RACK,"sensor","hotend_rack","",true}
    };
    static constexpr const char *commands[] = {"pause", "resume", "stop"};
    static constexpr Field button_states[] = {Field::PAUSE_STATE, Field::RESUME_STATE, Field::STOP_STATE};
    static constexpr Field button_names[] = {Field::PAUSE_NAME, Field::RESUME_NAME, Field::STOP_NAME};
    static constexpr const char *tray_attributes[] = {"", "type", "color", "remain", "active", "empty", "name"};
    for (size_t p = 0; p < PRINTERS; ++p) {
      if (config[p].prefix.empty()) continue;
      auto add_core = [&](Field f, const std::string &entity, const std::string &attr) {
        if (entity.empty()) return;
        register_fn(entity, attr, Callback([this, probe, p, f](const std::string &s) {
          link(probe()); set(p, f, s);
        }));
        ++subscriptions_;
      };
      for (const auto &spec : specs) {
        if (p != 0 && spec.dual) continue;
        add_core(spec.field, std::string(spec.domain) + "." + config[p].prefix + "_" + spec.suffix, spec.attribute);
      }
      for (size_t b = 0; b < 3; ++b) {
        targets_[p][b] = config[p].buttons[b].empty() ?
          "button." + config[p].prefix + "_" + commands[b] : config[p].buttons[b];
        add_core(button_states[b], targets_[p][b], "");
        add_core(button_names[b], targets_[p][b], "friendly_name");
      }
      targets_[p][3] = config[p].light.empty() ? "light." + config[p].prefix + "_chamber_light" : config[p].light;
      add_core(Field::LIGHT, targets_[p][3], "");
      for (size_t u = 0; u < AMS_UNITS; ++u) {
        const auto &prefix = config[p].ams[u];
        if (prefix.empty()) continue;
        const char *suffixes[] = {"temperature", "humidity", "drying"};
        for (size_t f = 0; f < index(AmsField::COUNT); ++f) {
          const std::string entity = std::string(f == index(AmsField::DRYING) ? "binary_sensor." : "sensor.") + prefix + "_" + suffixes[f];
          register_fn(entity, std::string(), Callback([this, probe, p, u, f](const std::string &s) {
            link(probe()); set_ams(p, u, static_cast<AmsField>(f), s);
          }));
          ++subscriptions_;
        }
        for (size_t t = 0; t < TRAYS; ++t) {
          const std::string entity = "sensor." + prefix + "_tray_" + std::to_string(t + 1);
          // No NAME import: the AMS screen never displays it.
          for (size_t f = 0; f < index(TrayField::NAME); ++f) {
            register_fn(entity, std::string(tray_attributes[f]), Callback([this, probe, p, u, t, f](const std::string &s) {
              link(probe()); set_tray(p, u, t, static_cast<TrayField>(f), s);
            }));
            ++subscriptions_;
          }
        }
      }
      for (size_t e = 0; e < EXTERNALS; ++e) {
        const auto &entity = config[p].external[e];
        if (entity.empty()) continue;
        for (size_t f = 0; f < index(TrayField::COUNT); ++f) {
          if (f == index(TrayField::REMAIN)) continue;
          register_fn(entity, std::string(tray_attributes[f]), Callback([this, probe, p, e, f](const std::string &s) {
            link(probe()); set_external(p, e, static_cast<TrayField>(f), s);
          }));
          ++subscriptions_;
        }
      }
    }
    return subscriptions_;
  }

 private:
  static std::string_view refresh_trim(const std::string &raw) {
    std::string_view v(raw);
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.remove_prefix(1);
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.remove_suffix(1);
    return v;
  }
  static bool refresh_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
      if (static_cast<char>(std::tolower(static_cast<unsigned char>(a[i]))) != b[i]) return false;
    return true;
  }
  static bool refresh_text(const std::string &raw) {
    const auto v = refresh_trim(raw);
    for (unsigned char c : v) if (c == 0 || c == 127 || (c < 32 && !std::isspace(c))) return false;
    return !v.empty() && !refresh_equal(v, "unknown") && !refresh_equal(v, "unavailable") &&
      !refresh_equal(v, "none") && !refresh_equal(v, "null") && !refresh_equal(v, "nan") &&
      !refresh_equal(v, "inf") && !refresh_equal(v, "+inf") && !refresh_equal(v, "-inf");
  }
  static bool refresh_boolean(const std::string &raw) {
    const auto v = refresh_trim(raw);
    return refresh_equal(v, "on") || refresh_equal(v, "off") || refresh_equal(v, "true") ||
      refresh_equal(v, "false") || v == "0" || v == "1";
  }
  static bool refresh_number(const std::string &raw, double minimum, double maximum) {
    char *end = nullptr;
    const double value = std::strtod(raw.c_str(), &end);
    if (end == raw.c_str() || !std::isfinite(value) || value < minimum || value > maximum) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    return end == raw.c_str() + raw.size();
  }
  template<class E> static constexpr size_t index(E e) { return static_cast<size_t>(e); }
  struct Value {
    std::string text;
    bool seen{false};
    void reset() { text.clear(); seen = false; }
  };
  static bool numeric_field(Field f) {
    return f == Field::PROGRESS || f == Field::REMAINING || f == Field::NOZZLE ||
      f == Field::LEFT_NOZZLE || f == Field::RIGHT_NOZZLE || f == Field::BED || f == Field::CHAMBER ||
      f == Field::LAYER || f == Field::TOTAL_LAYERS || f == Field::HMS_COUNT;
  }
  static bool same_number(const Value &old, const std::string &raw) {
    if (!old.seen) return false;
    const double previous = number(old);
    if (!std::isfinite(previous)) return false;
    char *end = nullptr;
    const double next = std::strtod(raw.c_str(), &end);
    if (end == raw.c_str() || !std::isfinite(next)) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    return end == raw.c_str() + raw.size() && next == previous;
  }
  using Tray = std::array<Value, static_cast<size_t>(TrayField::COUNT)>;
  struct Ams {
    std::array<Value, static_cast<size_t>(AmsField::COUNT)> info;
    std::array<Tray, TRAYS> trays;
  };
  struct Printer {
    DownloadSample download{};
    uint32_t closed_download_session{0};
    std::array<Value, static_cast<size_t>(Field::COUNT)> core;
    std::array<std::unique_ptr<Ams>, AMS_UNITS> ams;
    std::array<std::unique_ptr<Tray>, EXTERNALS> external;
    bool terminal_seen = false, stage_after_terminal = false, filament_after_terminal = false;
    bool snapshot_open = false, snapshot_terminal_edge = false;
  };
  const Value &core(Field f) const {
    static const Value empty;
    return f < Field::COUNT && data_[selected_] ? data_[selected_]->core[index(f)] : empty;
  }
  Printer &ensure_printer_(size_t p) {
    if (!data_[p]) data_[p] = std::make_unique<Printer>();
    return *data_[p];
  }
  Ams &ensure_ams_(size_t p, size_t u) {
    auto &slot = ensure_printer_(p).ams[u];
    if (!slot) slot = std::make_unique<Ams>();
    return *slot;
  }
  Tray &ensure_external_(size_t p, size_t t) {
    auto &slot = ensure_printer_(p).external[t];
    if (!slot) slot = std::make_unique<Tray>();
    return *slot;
  }
  static bool media_field_(Field f) {
    return f == Field::COVER_URL || f == Field::CAMERA_URL ||
      f == Field::COVER_STAMP || f == Field::COVER_NATIVE_URL;
  }
  void clear_media_(size_t p) {
    if (!data_[p]) return;
    for (Field f : {Field::COVER_URL, Field::CAMERA_URL, Field::COVER_STAMP, Field::COVER_NATIVE_URL})
      data_[p]->core[index(f)].reset();
  }
  void clear_printer_(size_t p, bool keep_media) {
    if (!data_[p]) return;
    auto &printer = *data_[p];
    printer.terminal_seen = printer.stage_after_terminal = printer.filament_after_terminal = false;
    printer.snapshot_open = printer.snapshot_terminal_edge = false;
    printer.download = {}; printer.closed_download_session = 0;
    for (size_t f = 0; f < printer.core.size(); ++f)
      if (!keep_media || !media_field_(static_cast<Field>(f))) printer.core[f].reset();
    for (auto &unit : printer.ams) if (unit) {
      for (auto &value : unit->info) value.reset();
      for (auto &tray : unit->trays) for (auto &value : tray) value.reset();
    }
    for (auto &tray : printer.external) if (tray) for (auto &value : *tray) value.reset();
  }
  enum Change : uint16_t {
    CHANGE_STATUS = 1U << 0, CHANGE_FILAMENT = 1U << 1,
    CHANGE_ERRORS = 1U << 2, CHANGE_EXTERNAL = 1U << 3,
    CHANGE_AMS0 = 1U << 4, CHANGE_OBSERVATION = 1U << 8,
    CHANGE_ALL = (1U << 9) - 1U
  };
  static uint16_t core_domains_(Field f) {
    switch (f) {
      case Field::COVER_URL: case Field::CAMERA_URL: case Field::COVER_STAMP:
      case Field::COVER_NATIVE_URL: return 0;
      case Field::FILAMENT_STEP: return CHANGE_FILAMENT | CHANGE_OBSERVATION;
      case Field::HMS_ERRORS: case Field::HMS_ERRORS_CAPS: case Field::HMS_ERROR:
      case Field::HMS_ERROR_CAPS: case Field::HMS_COUNT: case Field::HMS_CODE_1:
      case Field::HMS_MESSAGE_1: case Field::HMS_CODE_2: case Field::HMS_MESSAGE_2:
      case Field::HMS_CODE_3: case Field::HMS_MESSAGE_3: case Field::PRINT_ERROR_CODE:
      case Field::PRINT_ERROR_MESSAGE: return CHANGE_ERRORS;
      case Field::HOTEND_RACK: return CHANGE_EXTERNAL;
      case Field::STATUS: return CHANGE_ALL;
      case Field::STAGE: case Field::JOB: case Field::NOZZLE:
      case Field::LEFT_NOZZLE: case Field::RIGHT_NOZZLE: case Field::BED:
      case Field::CHAMBER: case Field::PROGRESS: case Field::REMAINING:
        return CHANGE_STATUS | CHANGE_OBSERVATION;
      case Field::HMS: case Field::PRINT_ERROR:
        return CHANGE_STATUS | CHANGE_ERRORS | CHANGE_OBSERVATION;
      default: return CHANGE_STATUS;
    }
  }
  void mark_domains_(size_t p, uint16_t domains) {
    if (domains & CHANGE_OBSERVATION) ++observation_revisions_[p];
    if (p != selected_) return;
    if (domains & CHANGE_STATUS) ++selected_status_revision_;
    if (domains & CHANGE_FILAMENT) ++selected_filament_revision_;
    for (size_t u = 0; u < AMS_UNITS; ++u)
      if (domains & (CHANGE_AMS0 << u)) ++selected_detail_revisions_[u];
    if (domains & CHANGE_EXTERNAL) ++selected_detail_revisions_[4];
    if (domains & CHANGE_ERRORS) ++selected_detail_revisions_[5];
  }
  void changed_(size_t p, uint16_t domains = CHANGE_ALL) {
    ++revision_;
    if (p == selected_) ++selected_revision_;
    mark_domains_(p, domains);
  }
  static std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  }
  static std::string clean(const std::string &s, size_t limit) {
    size_t first = 0, last = s.size();
    while (first < last && std::isspace(static_cast<unsigned char>(s[first]))) ++first;
    while (last > first && std::isspace(static_cast<unsigned char>(s[last - 1]))) --last;
    std::string out;
    out.reserve(std::min(limit, last - first));
    for (size_t i = first; i < last && out.size() < limit; ++i) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      out += c < 32 || c == 127 || c == '|' ? ' ' : static_cast<char>(c);
    }
    return out;
  }
  bool update(size_t printer, Value &v, const std::string &s, size_t limit, uint16_t domains) {
    size_t first = 0, last = s.size();
    while (first < last && std::isspace(static_cast<unsigned char>(s[first]))) ++first;
    while (last > first && std::isspace(static_cast<unsigned char>(s[last - 1]))) --last;
    const size_t length = std::min(limit, last - first);
    auto sanitized = [](unsigned char c) -> char {
      return c < 32 || c == 127 || c == '|' ? ' ' : static_cast<char>(c);
    };
    bool same = v.seen && v.text.size() == length;
    for (size_t i = 0; same && i < length; ++i) same = v.text[i] == sanitized(s[first + i]);
    if (same) return false;
    // assign(string,pos,count) permits self-aliasing and reuses existing
    // capacity. Moving a newly allocated temporary discarded it every update.
    v.text.assign(s, first, length);
    for (char &c : v.text) c = sanitized(static_cast<unsigned char>(c));
    v.seen = true;
    changed_(printer, domains);
    return true;
  }
  static bool exists(const Value &v) {
    return v.seen && !v.text.empty() && !refresh_equal(v.text,"none") && !refresh_equal(v.text,"null");
  }
  static bool known(const Value &v) {
    return exists(v) && !refresh_equal(v.text,"unknown") && !refresh_equal(v.text,"unavailable");
  }
  static std::string printable(const Value &v) {
    if (!exists(v)) return "unknown";
    if (refresh_equal(v.text,"unknown")) return "unknown";
    if (refresh_equal(v.text,"unavailable")) return "unavailable";
    return v.text;
  }
  static double number(const Value &v) {
    if (!known(v)) return NAN;
    char *end = nullptr;
    const double n = std::strtod(v.text.c_str(), &end);
    return end != v.text.c_str() && *end == '\0' && std::isfinite(n) ? n : NAN;
  }
  static int boolean(const Value &v) {
    if (!known(v)) return -1;
    if (refresh_equal(v.text,"on") || refresh_equal(v.text,"true") || v.text == "1") return 1;
    if (refresh_equal(v.text,"off") || refresh_equal(v.text,"false") || v.text == "0") return 0;
    return -1;
  }
  static std::string bool_text(const Value &v) {
    const int b = boolean(v);
    return b == 0 ? "0" : b == 1 ? "1" : "?";
  }
  static std::string material(const Tray &t) {
    if (boolean(t[index(TrayField::EMPTY)]) == 1) return "Empty";
    if (known(t[index(TrayField::TYPE)])) return t[index(TrayField::TYPE)].text;
    return printable(t[index(TrayField::STATE)]);
  }
  std::string capabilities() const {
    std::string out = "0000";
    const Field names[] = {Field::PAUSE_NAME, Field::RESUME_NAME, Field::STOP_NAME};
    const Field states[] = {Field::PAUSE_STATE, Field::RESUME_STATE, Field::STOP_STATE};
    for (size_t b = 0; b < 3; ++b) {
      const auto &state = core(states[b]);
      const auto s = lower(state.text);
      // unknown is the normal state of an existing, never-pressed HA button.
      if (known(core(names[b])) && (!state.seen || (exists(state) && s != "unavailable"))) out[b] = '1';
    }
    if (boolean(core(Field::LIGHT)) >= 0) out[3] = '1';
    return out;
  }

  std::array<std::unique_ptr<Printer>, PRINTERS> data_{};
  std::array<bool, PRINTERS> direct_{}, direct_linked_{};
  std::array<std::array<std::string, 4>, PRINTERS> targets_{};
  size_t selected_{0}, subscriptions_{0};
  uint32_t revision_{0}, selected_revision_{0}, connection_generation_{0};
  std::array<uint32_t, PRINTERS> observation_revisions_{};
  uint32_t selected_status_revision_{0}, selected_filament_revision_{0};
  std::array<uint32_t, AMS_UNITS + 2> selected_detail_revisions_{};
  bool ha_linked_{false}, bound_{false};
};

}  // namespace printsphere
