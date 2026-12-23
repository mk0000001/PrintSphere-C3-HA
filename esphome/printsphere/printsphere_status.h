#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

// PrintSphere C3 status classifier, 2026-12-07.
// Source of the exact stage strings (including upstream spelling "check_plaform"):
// https://github.com/greghesp/ha-bambulab/blob/main/custom_components/bambu_lab/pybambu/const.py
// Error semantics:
// https://github.com/greghesp/ha-bambulab/blob/main/custom_components/bambu_lab/definitions.py
// https://github.com/greghesp/ha-bambulab/blob/main/custom_components/bambu_lab/pybambu/models.py
// Inputs are lower-case HA enum states; error_flag is the existing packet's
// combined HMS/print-error value: "1", "0", or "?". No heap allocation here.
// A 24-character packet truncation is accepted only against a complete known
// stage. Arbitrary substrings are deliberately not accepted.

namespace printsphere {
namespace status {

enum class Material : uint8_t { NONE, LOAD, UNLOAD, CHANGE };
enum class Thermal : uint8_t { NONE, HEAT, COOL };
enum class Motion : uint8_t { NONE, HOME, LEVEL, CALIBRATE, CLEAN, INSPECT, PAUSE, CUT };
enum OperationContext : uint8_t {
  STAGE_AFTER_TERMINAL = 1U,
  FILAMENT_AFTER_TERMINAL = 2U,
  TERMINAL_BASELINE = 4U,
};

struct Flags {
  Material material = Material::NONE;
  Thermal thermal = Thermal::NONE;
  Motion motion = Motion::NONE;
  bool error = false;          // Combined error flag or explicit print failure; not HMS severity.
  bool unknown = false;        // Operation is offline, missing, or not classified.
  bool error_unknown = true;   // Error telemetry cannot be treated as "all clear".
  bool fault_pause = false;    // Named fault pause, distinct from user/G-code pause.
  bool known_stage = false;
  bool blink_material = false;
  bool blink_thermal = false;
  bool blink_motion = false;   // HOME/PAUSE: render 500 ms on, 500 ms off.
  const char *label = "WAIT DATA";
};

namespace detail {

struct Stage {
  const char *name;
  const char *label;
  Material material;
  Thermal thermal;
  Motion motion;
  bool fault_pause;
};

// All 80 distinct CURRENT_STAGE_IDS strings in the source snapshot are handled:
// 77 Bambu rows below, plus printing/idle/unknown in classify(). Two numeric IDs map
// to calibrating_micro_lidar and two map to idle in upstream.
// The two check_absolute_accuracy_* names share a 24-character prefix and the
// same classification/label, so legacy truncation does not change their meaning.
static constexpr Stage STAGES[] = {
  {"auto_bed_leveling", "BED LEVEL", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"heatbed_preheating", "BED HEAT", Material::NONE, Thermal::HEAT, Motion::NONE, false},
  {"sweeping_xy_mech_mode", "VIBRATION CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"changing_filament", "FIL CHANGE", Material::CHANGE, Thermal::NONE, Motion::NONE, false},
  {"m400_pause", "GCODE PAUSE", Material::NONE, Thermal::NONE, Motion::PAUSE, false},
  {"paused_filament_runout", "FIL RUNOUT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"heating_hotend", "NOZZLE HEAT", Material::NONE, Thermal::HEAT, Motion::NONE, false},
  {"calibrating_extrusion", "EXTRUSION CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"scanning_bed_surface", "BED SCAN", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"inspecting_first_layer", "LAYER CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"identifying_build_plate_type", "PLATE CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"calibrating_micro_lidar", "LIDAR CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"homing_toolhead", "HOMING", Material::NONE, Thermal::NONE, Motion::HOME, false},
  {"cleaning_nozzle_tip", "NOZZLE CLEAN", Material::NONE, Thermal::NONE, Motion::CLEAN, false},
  {"checking_extruder_temperature", "TEMP CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"paused_user", "USER PAUSE", Material::NONE, Thermal::NONE, Motion::PAUSE, false},
  {"paused_front_cover_falling", "COVER FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"calibrating_extrusion_flow", "FLOW CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"paused_nozzle_temperature_malfunction", "NOZZLE FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"paused_heat_bed_temperature_malfunction", "BED FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"filament_unloading", "FIL UNLOAD", Material::UNLOAD, Thermal::NONE, Motion::NONE, false},
  {"paused_skipped_step", "MOTION FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"filament_loading", "FIL LOAD", Material::LOAD, Thermal::NONE, Motion::NONE, false},
  {"calibrating_motor_noise", "MOTOR CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"paused_ams_lost", "AMS LOST", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"paused_low_fan_speed_heat_break", "FAN FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"paused_chamber_temperature_control_error", "CHAMBER FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"cooling_chamber", "CHAMBER COOL", Material::NONE, Thermal::COOL, Motion::NONE, false},
  {"paused_user_gcode", "GCODE PAUSE", Material::NONE, Thermal::NONE, Motion::PAUSE, false},
  {"motor_noise_showoff", "MOTOR TEST", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"paused_nozzle_filament_covered_detected", "NOZZLE BLOB", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"paused_cutter_error", "CUTTER FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"paused_first_layer_error", "LAYER FAULT", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"paused_nozzle_clog", "NOZZLE CLOG", Material::NONE, Thermal::NONE, Motion::PAUSE, true},
  {"check_absolute_accuracy_before_calibration", "ACCURACY CHK", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"absolute_accuracy_calibration", "ACCURACY CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"check_absolute_accuracy_after_calibration", "ACCURACY CHK", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"calibrate_nozzle_offset", "NOZZLE CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"bed_level_high_temperature", "HOT BED LEVEL", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"check_quick_release", "LATCH CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"check_door_and_cover", "DOOR CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"laser_calibration", "LASER CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"check_plaform", "PLATFORM CHK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"check_birdeye_camera_position", "CAMERA CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"calibrate_birdeye_camera", "BIRDEYE CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"bed_level_phase_1", "BED LEVEL 1", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"bed_level_phase_2", "BED LEVEL 2", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"heating_chamber", "CHAMBER HEAT", Material::NONE, Thermal::HEAT, Motion::NONE, false},
  {"heated_bedcooling", "BED COOL", Material::NONE, Thermal::COOL, Motion::NONE, false},
  {"print_calibration_lines", "CAL LINES", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"check_material", "MATERIAL CHK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"calibrating_live_view_camera", "CAMERA CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"waiting_for_heatbed_temperature", "BED TEMP WAIT", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"check_material_position", "MATERIAL POS", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"calibrating_cutter_model_offset", "CUTTER CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"measuring_surface", "SURFACE SCAN", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"thermal_preconditioning", "THERMAL PREP", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"homing_blade_holder", "BLADE HOME", Material::NONE, Thermal::NONE, Motion::HOME, false},
  {"calibrating_camera_offset", "CAM OFFSET", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"calibrating_blade_holder_position", "BLADE CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"hotend_pick_place_test", "HOTEND TEST", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"waiting_chamber_temperature_equalize", "CHAMBER WAIT", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"preparing_hotend", "HOTEND PREP", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"calibrating_detection_nozzle_clumping", "CLUMP CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"purifying_chamber_air", "AIR PURIFY", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"measuring_rotary_attachment", "ROTARY CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"moving_toolhead_above_purge_chute", "PURGE MOVE", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"cooling_nozzle", "NOZZLE COOL", Material::NONE, Thermal::COOL, Motion::NONE, false},
  {"moving_toolhead_to_center_of_heatbed", "HEAD MOVE", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"active_arc_fitting", "ARC CAL", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
  {"hotend_type_detection", "HOTEND CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"build_plate_alignment_detection", "PLATE ALIGN", Material::NONE, Thermal::NONE, Motion::LEVEL, false},
  {"heatbed_surface_foreign_object_detection", "BED TOP CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"heatbed_underside_foreign_object_detection", "BED BOT CHECK", Material::NONE, Thermal::NONE, Motion::INSPECT, false},
  {"pre_extrusion_before_printing", "PRE EXTRUDE", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"preparing_ams", "AMS PREP", Material::NONE, Thermal::NONE, Motion::NONE, false},
  {"heatbed_stabilizing", "BED STABILIZE", Material::NONE, Thermal::NONE, Motion::NONE, false},
  // Explicit PrintSphere display markers emitted by opted-in Klipper macros.
  // These are not upstream Bambu stages and never infer activity from a sensor.
  {"printsphere_heating", "HEATING", Material::NONE, Thermal::HEAT, Motion::NONE, false},
  {"printsphere_calibrating", "CALIBRATING", Material::NONE, Thermal::NONE, Motion::CALIBRATE, false},
};

inline bool stage_is(const std::string &stage, const char *complete) {
  const std::size_t length = std::strlen(complete);
  return stage == complete ||
         (stage.size() == 24U && length > 24U &&
          std::memcmp(stage.data(), complete, 24U) == 0);
}

inline bool empty_state(const std::string &state) {
  return state.empty() || state == "unknown" || state == "unavailable" || state == "none";
}

inline bool paused_status(const std::string &ps) {
  return ps == "pause" || ps == "paused";
}

inline bool has_paused_prefix(const std::string &stage) {
  return stage.size() >= 7U && stage.compare(0, 7, "paused_") == 0;
}

}  // namespace detail

inline Flags classify(const std::string &ps, const std::string &reported_stage,
                      const std::string &error_flag, bool fresh, uint8_t operation_context = 0) {
  static const std::string idle("idle");
  const bool stage_after_terminal = (operation_context & STAGE_AFTER_TERMINAL) != 0;
  const bool retained_stage = (operation_context & TERMINAL_BASELINE) != 0 && !stage_after_terminal;
  const auto &stage = retained_stage ? idle : reported_stage;
  Flags result;
  if (!fresh) {
    result.unknown = true;
    result.label = "HA OFFLINE";
    return result;  // Never show stale stage data as current activity.
  }

  result.error_unknown = error_flag != "0" && error_flag != "1";
  // "error" is a compatibility alias used by some HA wrappers; upstream's
  // own gcode enum currently uses "failed".
  result.error = error_flag == "1" || ps == "failed" || ps == "error";

  // A current positive error survives an unknown/offline print status. This is
  // a general attention indicator, not a claim about an HMS error's severity.
  if (ps == "offline" || ps == "unavailable" || stage == "offline") {
    result.unknown = true;
    result.label = result.error ? "ERROR / LINK" : "PRINTER OFF";
    return result;
  }

  if (ps == "failed" || ps == "error") {
    result.label = ps == "failed" ? "PRINT FAILED" : "PRINTER ERROR";
    return result;
  }

  // Print completion/cancellation can arrive while current_stage and the AMS
  // substage still contain the previous operation. Do not resurrect its lamps
  // after the terminal state. A positive, separately reported error survives.
  if (!stage_after_terminal && (ps == "finish" || ps == "finished" || ps == "complete" || ps == "completed" ||
      ps == "canceled" || ps == "cancelled")) {
    result.label = result.error ? "PRINTER ERROR" :
      (ps == "canceled" || ps == "cancelled") ? "CANCELED" : "COMPLETE";
    return result;
  }

  const detail::Stage *matched = nullptr;
  for (const detail::Stage &candidate : detail::STAGES) {
    if (detail::stage_is(stage, candidate.name)) {
      matched = &candidate;
      break;
    }
  }

  // A pause status overrides a stale heating/loading/homing stage. Conversely,
  // a named paused_* stage overrides a lagging "running" status.
  if (detail::paused_status(ps) || stage == "m400_pause" ||
      detail::has_paused_prefix(stage)) {
    result.motion = Motion::PAUSE;
    result.blink_motion = true;
    result.known_stage = matched != nullptr;
    if (matched != nullptr && matched->motion == Motion::PAUSE) {
      result.label = matched->label;
      result.fault_pause = matched->fault_pause;
    } else {
      result.label = "PAUSED";
    }
    if (result.error) result.label = "PRINTER ERROR";
    return result;
  }

  if (matched != nullptr) {
    result.material = matched->material;
    result.thermal = matched->thermal;
    result.motion = matched->motion;
    result.fault_pause = matched->fault_pause;
    result.known_stage = true;
    result.blink_motion = matched->motion == Motion::HOME;
    result.label = matched->label;
    // Positive errors have highest text priority, while independent lamps can
    // still show a known current operation. Render the red error lamp solid.
    if (result.error) result.label = "PRINTER ERROR";
    return result;
  }

  result.known_stage = stage == "printing" || stage == "idle" || stage == "unknown";
  if (result.error) {
    result.label = "PRINTER ERROR";
    result.unknown = detail::empty_state(ps) && detail::empty_state(stage);
  } else if (ps == "finish" || ps == "finished" || ps == "complete" || ps == "completed") {
    result.label = "COMPLETE";
  } else if (ps == "canceled" || ps == "cancelled") {
    result.label = "CANCELED";
  } else if (ps == "prepare" || ps == "preparing" || ps == "init" || ps == "slicing") {
    result.label = ps == "slicing" ? "SLICING" : "PREPARING";
  } else if (stage == "printing" ||
             ((stage == "idle" || detail::empty_state(stage)) &&
              (ps == "running" || ps == "printing"))) {
    result.label = "PRINTING";
  } else if (stage == "idle" && (ps == "idle" || detail::empty_state(ps))) {
    result.label = "READY";
  } else if (detail::empty_state(stage) && ps == "idle") {
    result.label = "READY";
  } else {
    // An unfamiliar nonempty stage is visibly unknown, even if ps==running.
    // No guessed operation lamp is lit when a firmware adds a new stage.
    result.unknown = true;
    result.label = detail::empty_state(stage) ? "WAIT DATA" : "UNKNOWN STAGE";
  }
  return result;
}

// Optional, explicit refinement for HA's filament_change_status sensor.
// This is never called implicitly: the legacy 19-field packet does not carry
// that sensor. CUT only becomes active when an actual cutting_filament value
// is supplied. Heating temperature alone is not evidence of loading.
inline Flags classify_with_filament(const std::string &ps, const std::string &stage,
                                    const std::string &error_flag, bool fresh,
                                    const std::string &filament_stage, uint8_t operation_context = 0) {
  Flags result = classify(ps, stage, error_flag, fresh, operation_context);
  const bool filament_after_terminal = (operation_context & FILAMENT_AFTER_TERMINAL) != 0;
  if ((operation_context & TERMINAL_BASELINE) != 0 && !filament_after_terminal) return result;
  if (!fresh || result.error || result.motion == Motion::PAUSE ||
      ps == "offline" || ps == "unavailable" || stage == "offline") return result;
  // Prefer the main stage's definite load/unload direction. Manual filament
  // operations may leave print_status/current_stage at idle; in that case the
  // explicitly reported active filament step is itself operation telemetry.
  // Never infer loading/heating from a temperature, nor use terminal/static
  // filament values such as "filament_loaded" as evidence of active motion.
  if (result.material == Material::LOAD || result.material == Material::UNLOAD) return result;
  const bool terminal = ps == "finish" || ps == "finished" || ps == "complete" || ps == "completed" ||
      ps == "canceled" || ps == "cancelled";
  if (terminal && !filament_after_terminal) return result;
  const bool manual_idle = ps == "idle" && (stage == "idle" || detail::empty_state(stage) || filament_after_terminal);
  const bool can_refine = result.material == Material::CHANGE || stage == "preparing_ams" ||
    manual_idle || (terminal && filament_after_terminal);
  if (!can_refine) return result;

  if (filament_stage == "pushing_new_filament") {
    result.material = Material::LOAD;
    result.label = "FIL LOAD";
  } else if (filament_stage == "pulling_back_filament") {
    result.material = Material::UNLOAD;
    result.label = "FIL UNLOAD";
  } else if (filament_stage == "cutting_filament") {
    result.material = Material::CHANGE;
    result.motion = Motion::CUT;
    result.label = "FIL CUT";
  } else if (filament_stage == "purging_old_filament") {
    result.material = Material::CHANGE;
    result.label = "FIL PURGE";
  } else if (filament_stage == "heating_nozzle") {
    result.material = Material::CHANGE;
    result.thermal = Thermal::HEAT;
    result.label = "FIL HEAT";
  } else if (filament_stage == "checking_position") {
    result.material = Material::CHANGE;
    result.motion = Motion::INSPECT;
    result.label = "FIL POSITION";
  } else if (filament_stage == "changing_filament") {
    result.material = Material::CHANGE;
    result.label = "FIL CHANGE";
  } else {
    return result;
  }
  result.unknown = false;
  return result;
}

// One hertz, 50% duty, based on elapsed device time. This helper does not
// schedule draws and cannot block touch, networking or the ESPHome main loop.
inline bool blink_visible(uint32_t now_ms) { return (now_ms % 1000U) < 500U; }

}  // namespace status
}  // namespace printsphere
