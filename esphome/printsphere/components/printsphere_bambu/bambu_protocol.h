#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// Portable, bounded telemetry only. No network, commands or ESPHome dependency.
namespace printsphere { namespace bambu {

static constexpr size_t MAX_PROFILES = 10;
static constexpr size_t MAX_AMS = 4;
static constexpr size_t MAX_TRAYS = 4;
static constexpr size_t MAX_FRAME_BYTES = 32768;

enum Present : uint32_t {
  STATUS = 1U << 0, STAGE = 1U << 1, PROGRESS = 1U << 2,
  REMAINING = 1U << 3, NOZZLE = 1U << 4, LEFT = 1U << 5,
  RIGHT = 1U << 6, BED = 1U << 7, CHAMBER = 1U << 8,
  LAYER = 1U << 9, TOTAL_LAYERS = 1U << 10, JOB = 1U << 11,
  HMS = 1U << 12, PRINT_ERROR = 1U << 13, ACTIVE_NOZZLE = 1U << 14,
  LIGHT = 1U << 15, ACTIVE_TRAY = 1U << 16, FILAMENT_STEP = 1U << 17,
  DOWNLOAD = 1U << 18, AMS = 1U << 19, EXTERNAL = 1U << 20,
};

struct Tray {
  char type[20]{};
  char color[9]{};
  int16_t remain{-1};
  int8_t exists{-1};
  bool seen{false};
  // Retaining values is different from claiming a new observation.
  uint8_t present{0};  // type=1, color=2, remain=4, exists=8
};

struct Ams {
  int16_t id{-1};
  float temperature{NAN};
  int16_t humidity{-1};  // humidity_raw only; the 1..5 index is not percent.
  int8_t drying{-1};
  bool present{false};
  std::array<Tray, MAX_TRAYS> trays{};
};

struct Telemetry {
  uint32_t present{0};
  uint32_t updated{0};
  uint32_t epoch{1};
  uint32_t download_session{0};
  uint32_t print_error{0};
  uint32_t job_identity{0};
  std::array<uint32_t, 3> job_keys{};
  char status[16]{};
  char print_type[12]{};
  char job[97]{};
  float progress{NAN};
  float remaining_minutes{NAN};
  float nozzle{NAN}, left_nozzle{NAN}, right_nozzle{NAN};
  float bed{NAN}, chamber{NAN};
  float nozzle_target{NAN}, left_target{NAN}, right_target{NAN};
  float bed_target{NAN}, chamber_target{NAN};
  int32_t layer{-1}, total_layers{-1};
  int16_t stage_id{-2};
  int16_t download_percent{-1};
  int16_t ams_status{-1};
  int16_t active_ams{-1}, active_tray{-1};
  std::array<int16_t, 2> nozzle_ams{{-1, -1}}, nozzle_tray{{-1, -1}};
  uint8_t nozzle_slots_seen{0};
  int8_t active_nozzle{-1};  // 0=right/only, 1=left, 15=switching/unknown.
  int8_t light{-1};
  uint16_t hms_count{0};
  std::array<std::array<char, 24>, 3> hms_codes{};
  std::array<Ams, MAX_AMS> ams{};
  std::array<Tray, 2> external{};
  // Per-report observation scopes. Retained data still lives in ams/external;
  // a tray selection must not reformat every retained spool property.
  std::array<uint8_t, MAX_AMS> trays_updated{};
  uint8_t ams_updated{0}, external_updated{0};
  bool dual_nozzle{false};
  bool full_report{false};
  bool first_in_connection{false};
  bool download_has_sub100{false};

  const char *stage_name() const;
  const char *filament_step() const;
  std::string download_sample() const;
};

static_assert(sizeof(Telemetry) <= 1536, "Ten telemetry snapshots must stay below 15 KiB");

enum class DecodeResult : uint8_t { INVALID, IGNORED, NEED_BASELINE, ACCEPTED };

class Decoder {
 public:
  explicit Decoder(bool dual_nozzle = false, uint32_t epoch = 1) { reset(dual_nozzle, epoch); }
  void reset(bool dual_nozzle, uint32_t epoch);
  // Rotation retains the display snapshot, but a new stream requires a full
  // baseline before any delta can modify it.
  void begin_connection() { need_baseline_ = true; }
  void lost_frame() { need_baseline_ = true; }
  DecodeResult ingest(const char *data, size_t size);
  const Telemetry &snapshot() const { return telemetry_; }
  bool needs_baseline() const { return need_baseline_; }
 private:
  Telemetry telemetry_{};
  bool need_baseline_{true};
};

inline std::string number_text(float value) {
  if (!std::isfinite(value)) return "unknown";
  char buffer[24];
  std::snprintf(buffer, sizeof(buffer), "%.2f", static_cast<double>(value));
  return buffer;
}

// Adapter is deliberately independent of the actual Sources/Focus headers.
// Caller establishes the per-slot link before emitting this atomic snapshot.
template<class Sources, class Focus>
bool emit_snapshot(size_t slot, const Telemetry &t, Sources &sources, Focus &focus, uint32_t now) {
  using F = typename Sources::Field;
  using AF = typename Sources::AmsField;
  using TF = typename Sources::TrayField;
  bool changed = false, activity = false;
  sources.begin_snapshot(slot);
  auto core = [&](F field, const std::string &value) {
    const bool c = sources.set(slot, field, value);
    changed = changed || c;
    activity = activity || (c && Sources::valid_refresh(field, value));
  };
  const uint32_t mask = t.updated;
  // Status precedes stage so a terminal transition establishes its baseline
  // before a subsequent message can claim a new manual operation.
  if (mask & STATUS) core(F::STATUS, t.status);
  if (mask & STAGE) core(F::STAGE, t.stage_name());
  if (mask & PROGRESS) core(F::PROGRESS, number_text(t.progress));
  if (mask & REMAINING) { core(F::REMAINING, number_text(t.remaining_minutes)); core(F::REMAINING_UNIT, "min"); }
  if (mask & NOZZLE) core(F::NOZZLE, number_text(t.nozzle));
  if (mask & LEFT) core(F::LEFT_NOZZLE, number_text(t.left_nozzle));
  if (mask & RIGHT) core(F::RIGHT_NOZZLE, number_text(t.right_nozzle));
  if (mask & BED) core(F::BED, number_text(t.bed));
  if (mask & CHAMBER) core(F::CHAMBER, number_text(t.chamber));
  if (mask & LAYER) core(F::LAYER, t.layer < 0 ? "unknown" : std::to_string(t.layer));
  if (mask & TOTAL_LAYERS) core(F::TOTAL_LAYERS, t.total_layers < 0 ? "unknown" : std::to_string(t.total_layers));
  if (mask & JOB) core(F::JOB, t.job);
  if (mask & HMS) {
    core(F::HMS, t.hms_count ? "on" : "off");
    core(F::HMS_COUNT, std::to_string(t.hms_count));
    const F codes[] = {F::HMS_CODE_1, F::HMS_CODE_2, F::HMS_CODE_3};
    const F messages[] = {F::HMS_MESSAGE_1, F::HMS_MESSAGE_2, F::HMS_MESSAGE_3};
    for (size_t i = 0; i < 3; ++i) {
      core(codes[i], t.hms_codes[i][0] ? t.hms_codes[i].data() : "unknown");
      core(messages[i], "unknown");  // No invented translation/catalog message.
    }
  }
  if (mask & PRINT_ERROR) {
    core(F::PRINT_ERROR, t.print_error ? "on" : "off");
    char code[16]; std::snprintf(code, sizeof(code), "%04X-%04X", unsigned(t.print_error >> 16), unsigned(t.print_error & 65535));
    core(F::PRINT_ERROR_CODE, t.print_error ? code : "unknown");
    core(F::PRINT_ERROR_MESSAGE, "unknown");
  }
  if (mask & ACTIVE_NOZZLE) core(F::ACTIVE_NOZZLE, t.active_nozzle == 0 ? "right" : t.active_nozzle == 1 ? "left" : "unknown");
  if (mask & LIGHT) core(F::LIGHT, t.light < 0 ? "unknown" : t.light ? "on" : "off");
  if (mask & FILAMENT_STEP) core(F::FILAMENT_STEP, t.filament_step());
  if (mask & DOWNLOAD) core(F::DOWNLOAD, t.download_sample());
  if (mask & ACTIVE_TRAY) {
    std::string active = "unknown";
    if (t.active_tray == 0 && t.active_ams >= 254) active = t.active_ams == 255 ? "External right" : "External left";
    else if (t.active_ams >= 0 && t.active_ams < 254 && t.active_tray >= 0 && t.active_tray < int(MAX_TRAYS)) {
      for (size_t u = 0; u < MAX_AMS; ++u) if (t.ams[u].id == t.active_ams)
        active = std::to_string(u + 1) + ":" + std::to_string(t.active_tray + 1);
    }
    core(F::ACTIVE_TRAY, active);
  }
  auto tray = [&](size_t u, size_t index, const Tray &v, bool external, bool full) {
    auto put = [&](TF field, const std::string &value) {
      const bool c = external ? sources.set_external(slot, index, field, value) : sources.set_tray(slot, u, index, field, value);
      changed = changed || c;
      activity = activity || (c && Sources::valid_refresh(field, value));
    };
    if (full) {
      put(TF::STATE, v.seen ? (v.exists == 0 ? "empty" : v.type[0] ? v.type : "unknown") : "unavailable");
      put(TF::TYPE, v.type[0] ? v.type : "unknown");
      put(TF::COLOR, v.color[0] ? v.color : "unknown");
      put(TF::REMAIN, v.remain >= 0 ? std::to_string(v.remain) : "unknown");
      put(TF::EMPTY, v.exists < 0 ? "unknown" : v.exists ? "off" : "on");
    }
    const bool active_known = t.active_ams >= 0 && t.active_tray >= 0;
    const bool is_active = external ? t.active_ams == 255 - int(index) && t.active_tray == 0 :
      t.active_ams == t.ams[u].id && t.active_tray == int(index);
    put(TF::ACTIVE, !active_known ? "unknown" : is_active ? "on" : "off");
  };
  if (mask & (AMS | ACTIVE_TRAY)) for (size_t u = 0; u < MAX_AMS; ++u) {
    const Ams &a = t.ams[u];
    if (a.id < 0) continue;  // Do not allocate never-observed Sources AMS units.
    auto put = [&](AF field, const std::string &value) {
      const bool c = sources.set_ams(slot, u, field, value);
      changed = changed || c;
      activity = activity || (c && Sources::valid_refresh(field, value));
    };
    if (t.first_in_connection || (t.ams_updated & (1U << u))) {
      put(AF::TEMPERATURE, a.present ? number_text(a.temperature) : "unavailable");
      put(AF::HUMIDITY, a.present && a.humidity >= 0 ? std::to_string(a.humidity) : "unknown");
      put(AF::DRYING, !a.present || a.drying < 0 ? "unknown" : a.drying ? "on" : "off");
    }
    for (size_t i = 0; i < MAX_TRAYS; ++i) {
      const bool full = t.first_in_connection || (t.trays_updated[u] & (1U << i));
      if (full || (mask & ACTIVE_TRAY)) tray(u, i, a.trays[i], false, full);
    }
  }
  if (mask & (EXTERNAL | ACTIVE_TRAY)) for (size_t i = 0; i < 2; ++i) if (t.external[i].seen) {
    const bool full = t.first_in_connection || (t.external_updated & (1U << i));
    if (full || (mask & ACTIVE_TRAY)) tray(0, i, t.external[i], true, full);
  }
  sources.end_snapshot(slot);
  if (activity) focus.refreshed(slot, now);
  return changed;
}

}}  // namespace printsphere::bambu
