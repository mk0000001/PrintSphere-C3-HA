#include "bambu_protocol.h"
#include <cctype>
#include <cstdlib>
#include <limits>

namespace printsphere { namespace bambu { namespace {

// A validated, zero-allocation JSON view. Containers are scanned in place;
// the complete MQTT frame is never copied into an unbounded JSON DOM.
struct Json {
  const char *b{nullptr}, *e{nullptr};
  bool exists() const { return b != nullptr; }
  bool object() const { return b && *b == '{'; }
  bool array() const { return b && *b == '['; }
  bool string() const { return b && *b == '"'; }
  static void ws(const char *&p, const char *end) { while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p; }
  static int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
  }
  static bool unicode(const char *&p, const char *end, uint32_t &code) {
    if (end - p < 4) return false;
    code = 0;
    for (int i = 0; i < 4; ++i) { const int n = hex(*p++); if (n < 0) return false; code = (code << 4) | unsigned(n); }
    return true;
  }
  static bool quoted(const char *&p, const char *end) {
    if (p == end || *p++ != '"') return false;
    while (p < end) {
      const unsigned char c = static_cast<unsigned char>(*p++);
      if (c == '"') return true;
      if (c < 0x20) return false;
      if (c != '\\') continue;
      if (p == end) return false;
      const char escaped = *p++;
      if (escaped == 'u') {
        uint32_t code;
        if (!unicode(p, end, code)) return false;
        if (code >= 0xD800 && code <= 0xDBFF) {
          if (end - p < 6 || *p++ != '\\' || *p++ != 'u') return false;
          uint32_t low; if (!unicode(p, end, low) || low < 0xDC00 || low > 0xDFFF) return false;
        } else if (code >= 0xDC00 && code <= 0xDFFF) return false;
      } else if (escaped != '"' && escaped != '\\' && escaped != '/' && escaped != 'b' && escaped != 'f' && escaped != 'n' && escaped != 'r' && escaped != 't') return false;
    }
    return false;
  }
  static bool scan(const char *&p, const char *end, unsigned depth = 0) {
    ws(p, end);
    if (p == end || depth > 24) return false;
    if (*p == '"') return quoted(p, end);
    if (*p == '{' || *p == '[') {
      const bool object = *p++ == '{'; const char close = object ? '}' : ']';
      ws(p, end); if (p < end && *p == close) { ++p; return true; }
      while (p < end) {
        if (object) { if (!quoted(p, end)) return false; ws(p, end); if (p == end || *p++ != ':') return false; }
        if (!scan(p, end, depth + 1)) return false;
        ws(p, end); if (p == end) return false;
        if (*p == close) { ++p; return true; }
        if (*p++ != ',') return false;
        ws(p, end);
      }
      return false;
    }
    for (const char *literal : {"true", "false", "null"}) {
      const size_t n = std::strlen(literal);
      if (size_t(end - p) >= n && std::memcmp(p, literal, n) == 0) { p += n; return true; }
    }
    if (*p == '-') ++p;
    if (p == end) return false;
    if (*p == '0') ++p;
    else { if (*p < '1' || *p > '9') return false; while (p < end && *p >= '0' && *p <= '9') ++p; }
    if (p < end && *p == '.') { ++p; const char *start = p; while (p < end && *p >= '0' && *p <= '9') ++p; if (p == start) return false; }
    if (p < end && (*p == 'e' || *p == 'E')) {
      ++p; if (p < end && (*p == '+' || *p == '-')) ++p;
      const char *start = p; while (p < end && *p >= '0' && *p <= '9') ++p; if (p == start) return false;
    }
    return true;
  }
  static Json parse(const char *data, size_t size) {
    if (!data || !size || size > MAX_FRAME_BYTES) return {};
    const char *p = data, *end = data + size; ws(p, end); const char *begin = p;
    if (!scan(p, end)) return {};
    const char *finish = p; ws(p, end);
    return p == end ? Json{begin, finish} : Json{};
  }
  Json get(const char *key) const {
    if (!object()) return {};
    const char *p = b + 1; const size_t key_size = std::strlen(key);
    while (p < e) {
      ws(p, e); if (p == e || *p == '}') return {};
      const char *start = ++p;
      while (p < e && *p != '"') { if (*p == '\\') ++p; ++p; }
      const bool match = size_t(p - start) == key_size && std::memcmp(start, key, key_size) == 0;
      ++p; ws(p, e); ++p; ws(p, e); const char *value = p;
      if (!scan(p, e)) return {};
      if (match) return {value, p};
      ws(p, e); if (p < e && *p == ',') ++p;
    }
    return {};
  }
  template<class Fn> void each(Fn fn) const {
    if (!array()) return;
    const char *p = b + 1;
    while (p < e) {
      ws(p, e); if (p == e || *p == ']') return;
      const char *start = p; if (!scan(p, e)) return;
      fn(Json{start, p}); ws(p, e); if (p < e && *p == ',') ++p;
    }
  }
  bool text(char *out, size_t size, bool lower = false) const {
    if (!string() || !size) return false;
    size_t n = 0; const char *p = b + 1;
    auto put = [&](unsigned char c) { if (n + 1 < size) out[n++] = lower && c < 128 ? char(std::tolower(c)) : char(c); };
    while (p < e - 1) {
      unsigned char c = static_cast<unsigned char>(*p++);
      if (c != '\\') {
        // Keep whole UTF-8 sequences when truncating a display string.
        const size_t width = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (n + width >= size) break;
        put(c); for (size_t i = 1; i < width && p < e - 1; ++i) put(static_cast<unsigned char>(*p++));
        continue;
      }
      c = static_cast<unsigned char>(*p++);
      if (c == 'u') {
        uint32_t code = 0; unicode(p, e, code);
        if (code >= 0xD800 && code <= 0xDBFF) { p += 2; uint32_t low = 0; unicode(p, e, low); code = 0x10000 + ((code - 0xD800) << 10) + low - 0xDC00; }
        const size_t width = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (n + width >= size) break;
        if (code < 0x20) put(' ');
        else if (width == 1) put(code);
        else if (width == 2) { put(0xC0 | (code >> 6)); put(0x80 | (code & 63)); }
        else if (width == 3) { put(0xE0 | (code >> 12)); put(0x80 | ((code >> 6) & 63)); put(0x80 | (code & 63)); }
        else { put(0xF0 | (code >> 18)); put(0x80 | ((code >> 12) & 63)); put(0x80 | ((code >> 6) & 63)); put(0x80 | (code & 63)); }
      } else put(c == 'n' || c == 'r' || c == 't' || c == 'b' || c == 'f' ? ' ' : c);
    }
    out[n] = 0; return true;
  }
  bool number(double &value) const {
    if (!b) return false;
    char buffer[64];
    if (string()) { if (e - b > 63 || !text(buffer, sizeof(buffer))) return false; }
    else { const size_t len = size_t(e - b); if (len >= sizeof(buffer)) return false; std::memcpy(buffer, b, len); buffer[len] = 0; }
    if (!buffer[0]) return false;
    char *end = nullptr; value = std::strtod(buffer, &end);
    return end != buffer && *end == 0 && std::isfinite(value);
  }
  bool integer(int64_t &value, int64_t minimum, int64_t maximum) const {
    double n;
    // INT64_MAX rounds up when converted to double. Check the exclusive
    // power-of-two bound before casting, then compare exact integers.
    if (!number(n) || std::floor(n) != n || n < -9223372036854775808.0 || n >= 9223372036854775808.0) return false;
    const int64_t parsed = static_cast<int64_t>(n);
    if (parsed < minimum || parsed > maximum) return false;
    value = parsed; return true;
  }
  bool hex_number(uint64_t &value) const {
    if (!string()) { int64_t n; if (!integer(n, 0, INT64_MAX)) return false; value = uint64_t(n); return true; }
    if (e - b < 3 || e - b > 18) return false;
    value = 0; for (const char *p = b + 1; p < e - 1; ++p) { int n = hex(*p); if (n < 0) return false; value = (value << 4) | unsigned(n); }
    return true;
  }
};

// A report commonly contains large device/AMS trees. Repeated get() calls
// used to walk those trees once per requested print field. Index only the
// known top-level fields in one pass: 30 pairs of frame pointers, no JSON DOM
// and no per-message heap allocation. Unknown keys cannot exhaust the index.
enum class PrintKey : uint8_t {
  THREE_D,
  AMS,
  AMS_STATUS,
  BED_TARGET_TEMPER,
  BED_TEMPER,
  CHAMBER_TARGET_TEMPER,
  CHAMBER_TEMPER,
  COMMAND,
  DEVICE,
  GCODE_FILE,
  GCODE_FILE_PREPARE_PERCENT,
  GCODE_START_TIME,
  GCODE_STATE,
  HMS,
  LAYER_NUM,
  LIGHTS_REPORT,
  MC_PERCENT,
  MC_REMAINING_TIME,
  MSG,
  NOZZLE_TARGET_TEMPER,
  NOZZLE_TEMPER,
  PRINT_ERROR,
  PRINT_TYPE,
  STAGE,
  STG_CUR,
  SUBTASK_ID,
  SUBTASK_NAME,
  TOTAL_LAYER_NUM,
  VIR_SLOT,
  VT_TRAY,
  COUNT
};
constexpr uint32_t key_hash(const char *value, size_t size) {
  uint32_t hash = 2166136261U;
  for (size_t i = 0; i < size; ++i) hash = (hash ^ uint8_t(value[i])) * 16777619U;
  return hash;
}
struct KeySpec { const char *name; size_t size; uint32_t hash; };
constexpr KeySpec PRINT_KEYS[] = {
  {"3D", 2, key_hash("3D", 2)},
  {"ams", 3, key_hash("ams", 3)},
  {"ams_status", 10, key_hash("ams_status", 10)},
  {"bed_target_temper", 17, key_hash("bed_target_temper", 17)},
  {"bed_temper", 10, key_hash("bed_temper", 10)},
  {"chamber_target_temper", 21, key_hash("chamber_target_temper", 21)},
  {"chamber_temper", 14, key_hash("chamber_temper", 14)},
  {"command", 7, key_hash("command", 7)},
  {"device", 6, key_hash("device", 6)},
  {"gcode_file", 10, key_hash("gcode_file", 10)},
  {"gcode_file_prepare_percent", 26, key_hash("gcode_file_prepare_percent", 26)},
  {"gcode_start_time", 16, key_hash("gcode_start_time", 16)},
  {"gcode_state", 11, key_hash("gcode_state", 11)},
  {"hms", 3, key_hash("hms", 3)},
  {"layer_num", 9, key_hash("layer_num", 9)},
  {"lights_report", 13, key_hash("lights_report", 13)},
  {"mc_percent", 10, key_hash("mc_percent", 10)},
  {"mc_remaining_time", 17, key_hash("mc_remaining_time", 17)},
  {"msg", 3, key_hash("msg", 3)},
  {"nozzle_target_temper", 20, key_hash("nozzle_target_temper", 20)},
  {"nozzle_temper", 13, key_hash("nozzle_temper", 13)},
  {"print_error", 11, key_hash("print_error", 11)},
  {"print_type", 10, key_hash("print_type", 10)},
  {"stage", 5, key_hash("stage", 5)},
  {"stg_cur", 7, key_hash("stg_cur", 7)},
  {"subtask_id", 10, key_hash("subtask_id", 10)},
  {"subtask_name", 12, key_hash("subtask_name", 12)},
  {"total_layer_num", 15, key_hash("total_layer_num", 15)},
  {"vir_slot", 8, key_hash("vir_slot", 8)},
  {"vt_tray", 7, key_hash("vt_tray", 7)},
};
static_assert(sizeof(PRINT_KEYS) / sizeof(PRINT_KEYS[0]) == size_t(PrintKey::COUNT), "Print key table mismatch");
struct PrintView {
  std::array<Json, size_t(PrintKey::COUNT)> fields{};
  explicit PrintView(Json object) {
    if (!object.object()) return;
    const char *p = object.b + 1;
    while (p < object.e) {
      Json::ws(p, object.e);
      if (p == object.e || *p == '}') return;
      const char *key = p + 1;
      if (!Json::quoted(p, object.e)) return;
      const size_t size = size_t(p - key - 1);
      const uint32_t hash = key_hash(key, size);
      Json::ws(p, object.e); ++p; Json::ws(p, object.e);
      const char *begin = p;
      if (!Json::scan(p, object.e)) return;
      for (size_t i = 0; i < fields.size(); ++i) {
        const KeySpec &spec = PRINT_KEYS[i];
        // A hash match alone is never accepted. Preserve get()'s first-key
        // semantics, including treating escaped key spellings as unknown.
        if (hash == spec.hash && size == spec.size && std::memcmp(key, spec.name, size) == 0) {
          if (!fields[i].exists()) fields[i] = {begin, p};
          break;
        }
      }
      Json::ws(p, object.e); if (p < object.e && *p == ',') ++p;
    }
  }
  Json get(PrintKey key) const { return fields[size_t(key)]; }
};

bool bounded(Json value, float &target, float low, float high) {
  double n; if (!value.number(n) || n < low || n > high) return false;
  target = static_cast<float>(n); return true;
}
void flag(Telemetry &t, uint32_t value) { t.present |= value; t.updated |= value; }

void read_tray(Json entry, Tray &tray) {
  if (!entry.object()) return;
  tray.seen = true;
  if (entry.get("tray_type").text(tray.type, sizeof(tray.type))) tray.present |= 1;
  char color[12];
  if (entry.get("tray_color").text(color, sizeof(color))) {
    const size_t n = std::strlen(color); bool valid = n == 6 || n == 8;
    for (size_t i = 0; i < n; ++i) valid = valid && Json::hex(color[i]) >= 0;
    if (valid) { std::strcpy(tray.color, color); tray.present |= 2; }
  }
  int64_t n;
  if (entry.get("remain").integer(n, 0, 100)) { tray.remain = int16_t(n); tray.present |= 4; }
  // New packed tray state: bit0 indicates spool presence. Legacy 0..3 is
  // ambiguous and is handled only when explicit tray_exist_bits is available.
  if (entry.get("state").integer(n, 4, 65535)) { tray.exists = (n & 1) ? 1 : 0; tray.present |= 8; }
}

bool update_identity(const PrintView &p, Telemetry &t) {
  bool changed = false; size_t index = 0;
  for (const auto key : {PrintKey::SUBTASK_ID, PrintKey::GCODE_START_TIME, PrintKey::GCODE_FILE}) {
    const Json v = p.get(key);
    if (v.exists()) {
      uint32_t hash = 2166136261U;
      for (const char *c = v.b; c < v.e; ++c) hash = (hash ^ uint8_t(*c)) * 16777619U;
      if (!hash) hash = 1;
      changed |= t.job_keys[index] != 0 && t.job_keys[index] != hash;
      t.job_keys[index] = hash;
    }
    ++index;
  }
  return changed;
}

bool known_status(const char *s) {
  for (const char *value : {"idle", "init", "prepare", "running", "pause", "finish", "failed", "slicing", "offline", "unknown"}) if (std::strcmp(s, value) == 0) return true;
  return false;
}

}  // namespace

void Decoder::reset(bool dual_nozzle, uint32_t epoch) {
  telemetry_ = Telemetry{};
  telemetry_.dual_nozzle = dual_nozzle;
  telemetry_.epoch = epoch ? epoch : 1;
  need_baseline_ = true;
}

DecodeResult Decoder::ingest(const char *data, size_t size) {
  const Json root = Json::parse(data, size);
  if (!root.object()) return DecodeResult::INVALID;
  const Json print = root.get("print");
  if (!print.object()) return DecodeResult::IGNORED;
  const PrintView p{print};
  char command[32];
  if (p.get(PrintKey::COMMAND).exists() && (!p.get(PrintKey::COMMAND).text(command, sizeof(command)) || std::strcmp(command, "push_status") != 0)) return DecodeResult::IGNORED;
  int64_t mode = 0;
  if (p.get(PrintKey::MSG).exists() && !p.get(PrintKey::MSG).integer(mode, 0, 1)) return DecodeResult::IGNORED;
  const bool full = mode == 0;
  if (need_baseline_ && !full) return DecodeResult::NEED_BASELINE;
  Telemetry &t = telemetry_;
  t.updated = 0; t.ams_updated = 0; t.external_updated = 0; t.trays_updated.fill(0);
  t.full_report = full; t.first_in_connection = need_baseline_;
  const bool was_prepare = std::strcmp(t.status, "prepare") == 0;
  const bool different_job = update_identity(p, t);
  char state[16];
  if (p.get(PrintKey::GCODE_STATE).text(state, sizeof(state), true)) {
    std::strcpy(t.status, known_status(state) ? state : "unknown"); flag(t, STATUS);
  }
  const bool print_type_updated = p.get(PrintKey::PRINT_TYPE).text(t.print_type, sizeof(t.print_type), true);
  if (p.get(PrintKey::SUBTASK_NAME).text(t.job, sizeof(t.job))) flag(t, JOB);
  const bool preparing = std::strcmp(t.status, "prepare") == 0;
  if (preparing && (!was_prepare || different_job || t.download_session == 0)) {
    if (++t.download_session == 0) ++t.download_session;
    t.download_percent = -1; t.download_has_sub100 = false;
  }
  if (!preparing) { t.download_percent = -1; t.download_has_sub100 = false; }
  if (preparing) {
    int64_t n;
    if (p.get(PrintKey::GCODE_FILE_PREPARE_PERCENT).integer(n, 0, 100)) {
      if (n < 100) { t.download_percent = int16_t(n); t.download_has_sub100 = true; }
      else if (t.download_has_sub100) t.download_percent = 100;
      // An initial retained 100 has no evidence of a new transfer.
    }
  }
  if ((t.updated & STATUS) || p.get(PrintKey::GCODE_FILE_PREPARE_PERCENT).exists() || different_job) flag(t, DOWNLOAD);

  int64_t n;
  Json stage = p.get(PrintKey::STG_CUR);
  if (!stage.exists()) stage = p.get(PrintKey::STAGE).get("_id");
  if (stage.integer(n, -1, 32767)) { t.stage_id = int16_t(n); flag(t, STAGE); }
  else if ((t.present & STAGE) && ((t.updated & STATUS) || print_type_updated)) flag(t, STAGE);
  if (bounded(p.get(PrintKey::MC_PERCENT), t.progress, 0, 100)) flag(t, PROGRESS);
  if (bounded(p.get(PrintKey::MC_REMAINING_TIME), t.remaining_minutes, 0, 1000000)) flag(t, REMAINING);
  Json layer = p.get(PrintKey::LAYER_NUM), layers = p.get(PrintKey::TOTAL_LAYER_NUM);
  const Json three = p.get(PrintKey::THREE_D);
  if (!layer.exists()) layer = three.get("layer_num");
  if (!layers.exists()) layers = three.get("total_layer_num");
  if (layer.integer(n, 0, 1000000)) { t.layer = int32_t(n); flag(t, LAYER); }
  if (layers.integer(n, 0, 1000000)) { t.total_layers = int32_t(n); flag(t, TOTAL_LAYERS); }

  const Json device = p.get(PrintKey::DEVICE);
  auto temperature = [&](Json packed, Json legacy, Json target, float &current, float &goal, uint32_t bit) {
    int64_t value;
    if (packed.integer(value, 0, UINT32_MAX)) {
      const unsigned c = unsigned(value) & 65535U, g = unsigned(uint64_t(value) >> 16) & 65535U;
      if (c <= 500) { current = float(c); flag(t, bit); }
      if (g <= 500) goal = float(g);
    } else {
      if (bounded(legacy, current, -40, 500)) flag(t, bit);
      bounded(target, goal, 0, 500);
    }
  };
  Json packed_bed = device.get("bed").get("info").get("temp");
  if (!packed_bed.exists()) packed_bed = device.get("bed_temp");
  temperature(packed_bed, p.get(PrintKey::BED_TEMPER), p.get(PrintKey::BED_TARGET_TEMPER), t.bed, t.bed_target, BED);
  temperature(device.get("ctc").get("info").get("temp"), p.get(PrintKey::CHAMBER_TEMPER), p.get(PrintKey::CHAMBER_TARGET_TEMPER), t.chamber, t.chamber_target, CHAMBER);
  const Json extruder = device.get("extruder");
  if (extruder.get("state").integer(n, 0, UINT32_MAX)) {
    const int index = int((uint64_t(n) >> 4) & 15U);
    t.active_nozzle = index == 0 || index == 1 ? int8_t(index) : int8_t(15); flag(t, ACTIVE_NOZZLE);
    if ((n & 15) == 2) t.dual_nozzle = true;
  }
  const Json info = extruder.get("info");
  bool slot_updated = false;
  if (info.array()) info.each([&](Json entry) {
    int64_t index; if (!entry.get("id").integer(index, 0, 1)) return;
    if (index == 1) t.dual_nozzle = true;
    if (index == 0) temperature(entry.get("temp"), {}, {}, t.right_nozzle, t.right_target, RIGHT);
    else temperature(entry.get("temp"), {}, {}, t.left_nozzle, t.left_target, LEFT);
    int64_t source;
    if (entry.get("snow").integer(source, 0, 65535)) {
      // Per-extruder source: high byte is unit id, low byte tray. 0x00ff
      // and 0xffff both mean no tray; external right/left are 255/254:0.
      t.nozzle_ams[size_t(index)] = source == 255 ? 255 : int16_t(source >> 8);
      t.nozzle_tray[size_t(index)] = int16_t(source & 255);
      t.nozzle_slots_seen |= uint8_t(1U << index); slot_updated = true;
    }
  });
  if (!t.dual_nozzle) {
    if (!info.array()) {
      if (bounded(p.get(PrintKey::NOZZLE_TEMPER), t.right_nozzle, -40, 500)) flag(t, RIGHT);
      bounded(p.get(PrintKey::NOZZLE_TARGET_TEMPER), t.right_target, 0, 500);
    }
    t.nozzle = t.right_nozzle; t.nozzle_target = t.right_target;
    if (t.updated & RIGHT) flag(t, NOZZLE);
  } else if (t.active_nozzle == 0 && (t.present & RIGHT)) {
    t.nozzle = t.right_nozzle; t.nozzle_target = t.right_target;
    if (t.updated & (RIGHT | ACTIVE_NOZZLE)) flag(t, NOZZLE);
  } else if (t.active_nozzle == 1 && (t.present & LEFT)) {
    t.nozzle = t.left_nozzle; t.nozzle_target = t.left_target;
    if (t.updated & (LEFT | ACTIVE_NOZZLE)) flag(t, NOZZLE);
  } else if (t.updated & ACTIVE_NOZZLE) { t.nozzle = NAN; t.nozzle_target = NAN; flag(t, NOZZLE); }

  if (p.get(PrintKey::PRINT_ERROR).integer(n, 0, UINT32_MAX)) { t.print_error = uint32_t(n); flag(t, PRINT_ERROR); }
  const Json hms = p.get(PrintKey::HMS);
  if (hms.array()) {
    t.hms_count = 0; for (auto &code : t.hms_codes) code.fill(0);
    hms.each([&](Json entry) {
      int64_t attr, code;
      if (!entry.get("attr").integer(attr, 0, UINT32_MAX) || !entry.get("code").integer(code, 0, UINT32_MAX)) return;
      if (attr == 0x0C000300 && code == 0x0003000B) return; // First-layer inspection is informational.
      if (t.hms_count < t.hms_codes.size()) std::snprintf(t.hms_codes[t.hms_count].data(), 24,
        "HMS_%04X_%04X_%04X_%04X", unsigned(uint64_t(attr) >> 16), unsigned(attr & 65535), unsigned(uint64_t(code) >> 16), unsigned(code & 65535));
      if (t.hms_count != UINT16_MAX) ++t.hms_count;
    });
    flag(t, HMS);
  }
  p.get(PrintKey::LIGHTS_REPORT).each([&](Json entry) {
    char node[32], mode[16];
    if (!entry.get("node").text(node, sizeof(node)) || std::strcmp(node, "chamber_light") != 0 || !entry.get("mode").text(mode, sizeof(mode))) return;
    if (std::strcmp(mode, "on") == 0 || std::strcmp(mode, "off") == 0) { t.light = std::strcmp(mode, "on") == 0 ? 1 : 0; flag(t, LIGHT); }
  });
  if (p.get(PrintKey::AMS_STATUS).integer(n, 0, 32767)) { t.ams_status = int16_t(n); flag(t, FILAMENT_STEP); }
  const Json ams = p.get(PrintKey::AMS);
  if (!t.nozzle_slots_seen && ams.get("tray_now").integer(n, 0, 255)) {
    if (n == 255) { t.active_ams = 255; t.active_tray = 255; }
    else if (n == 254) { t.active_ams = 255; t.active_tray = 0; }
    else if (n >= 80) { t.active_ams = int16_t(n); t.active_tray = 0; }
    else { t.active_ams = int16_t(n >> 2); t.active_tray = int16_t(n & 3); }
    flag(t, ACTIVE_TRAY);
  }
  if (t.nozzle_slots_seen && (slot_updated || (t.updated & ACTIVE_NOZZLE))) {
    const int index = t.dual_nozzle ? t.active_nozzle : 0;
    if (index >= 0 && index < 2 && (t.nozzle_slots_seen & (1U << index))) {
      t.active_ams = t.nozzle_ams[size_t(index)]; t.active_tray = t.nozzle_tray[size_t(index)];
    } else { t.active_ams = -1; t.active_tray = -1; }
    flag(t, ACTIVE_TRAY);
  }
  ams.get("ams").each([&](Json entry) {
    int64_t id; if (!entry.get("id").integer(id, 0, 255)) return;
    Ams *unit = nullptr;
    for (auto &candidate : t.ams) if (candidate.id == id) { unit = &candidate; break; }
    if (!unit) for (auto &candidate : t.ams) if (candidate.id == -1) { unit = &candidate; unit->id = int16_t(id); break; }
    if (!unit) return;
    const size_t u = size_t(unit - t.ams.data());
    bool header_observed = !unit->present;
    unit->present = true;
    header_observed |= bounded(entry.get("temp"), unit->temperature, 0, 150);
    if (entry.get("humidity_raw").integer(n, 0, 100)) { unit->humidity = int16_t(n); header_observed = true; }
    if (entry.get("dry_time").integer(n, 0, 1000000)) { unit->drying = n > 0 ? 1 : 0; header_observed = true; }
    if (header_observed) t.ams_updated |= uint8_t(1U << u);
    entry.get("tray").each([&](Json value) {
      int64_t id;
      if (value.get("id").integer(id, 0, MAX_TRAYS - 1)) {
        read_tray(value, unit->trays[size_t(id)]);
        t.trays_updated[u] |= uint8_t(1U << id);
      }
    });
    flag(t, AMS);
  });
  uint64_t bits;
  if (ams.get("ams_exist_bits").hex_number(bits)) for (auto &unit : t.ams) {
    if (unit.id >= 0 && unit.id < 16 && !(bits & (uint64_t(1) << unit.id))) {
      unit.present = false; for (auto &tray : unit.trays) tray = Tray{};
      const size_t u = size_t(&unit - t.ams.data());
      t.ams_updated |= uint8_t(1U << u); t.trays_updated[u] = (1U << MAX_TRAYS) - 1;
      flag(t, AMS);
    }
  }
  if (ams.get("tray_exist_bits").hex_number(bits)) for (auto &unit : t.ams) {
    if (unit.id < 0 || unit.id >= 4 || !unit.present) continue;
    for (size_t index = 0; index < MAX_TRAYS; ++index) {
      auto &tray = unit.trays[index]; tray.exists = (bits & (uint64_t(1) << (unit.id * 4 + index))) ? 1 : 0;
      tray.seen = true; tray.present |= 8;
      if (!tray.exists) { tray.type[0] = 0; tray.color[0] = 0; tray.remain = -1; }
    }
    t.trays_updated[size_t(&unit - t.ams.data())] = (1U << MAX_TRAYS) - 1;
    flag(t, AMS);
  }
  // Newer firmware publishes both external holders as vir_slot. Legacy
  // vt_tray is the only holder, even when its id is 254 (e.g. an A1).
  const Json virtual_slots = p.get(PrintKey::VIR_SLOT);
  if (virtual_slots.array()) virtual_slots.each([&](Json entry) {
    int64_t id; if (!entry.get("id").integer(id, 254, 255)) return;
    Tray &tray = t.external[size_t(255 - id)];
    read_tray(entry, tray); tray.remain = -1; tray.present &= uint8_t(~4U); flag(t, EXTERNAL);
    t.external_updated |= uint8_t(1U << (255 - id));
  });
  else {
    const Json vt = p.get(PrintKey::VT_TRAY);
    if (vt.object()) {
      read_tray(vt, t.external[0]);
      // Firmware's virtual-tray remain=0 is a placeholder; HA does not
      // expose a remaining-percent estimate for external holders either.
      t.external[0].remain = -1; t.external[0].present &= uint8_t(~4U); flag(t, EXTERNAL);
      t.external_updated |= 1;
    }
  }

  if (!t.updated) return DecodeResult::IGNORED;
  need_baseline_ = false;
  // After a rotation/reconnect, republish cached valid fields to restore an
  // expired Sources slot. A repeated field does not create an activity edge.
  if (t.first_in_connection) t.updated |= t.present;
  return DecodeResult::ACCEPTED;
}

const char *Telemetry::filament_step() const {
  if (ams_status < 0) return "unknown";
  const unsigned main = unsigned(ams_status) >> 8, sub = unsigned(ams_status) & 255;
  if (main == 0) return "idle";
  if (main == 1) {
    switch (sub) {
      case 2: return "heating_nozzle"; case 3: return "cutting_filament";
      case 4: return "pulling_back_filament"; case 5: case 6: return "pushing_new_filament";
      case 7: return "purging_old_filament"; case 8: case 11: return "checking_position";
      default: return "changing_filament";
    }
  }
  switch (main) { case 2: return "rfid_identifying"; case 3: return "filament_loaded";
    case 4: return "calibration"; case 7: return "cold_pull"; case 16: return "self_check";
    case 32: return "debug"; default: return "unknown"; }
}

std::string Telemetry::download_sample() const {
  char value[80]; const bool prepare = std::strcmp(status, "prepare") == 0;
  if (prepare && download_percent >= 0) std::snprintf(value, sizeof(value), "v1|prepare|%d|%08x-%08x", int(download_percent), unsigned(epoch), unsigned(download_session));
  else std::snprintf(value, sizeof(value), "v1|%s|-|%08x-%08x", prepare ? "prepare" : "inactive", unsigned(epoch), unsigned(download_session));
  return value;
}

const char *Telemetry::stage_name() const {
  if (stage_id == 0 && std::strcmp(print_type, "idle") == 0 && std::strcmp(status, "running") != 0) return "idle";
  switch (stage_id) {
    case -1: case 255: return "idle";
    case 0: return "printing";
    case 1: return "auto_bed_leveling";
    case 2: return "heatbed_preheating";
    case 3: return "sweeping_xy_mech_mode";
    case 4: return "changing_filament";
    case 5: return "m400_pause";
    case 6: return "paused_filament_runout";
    case 7: return "heating_hotend";
    case 8: return "calibrating_extrusion";
    case 9: return "scanning_bed_surface";
    case 10: return "inspecting_first_layer";
    case 11: return "identifying_build_plate_type";
    case 12: case 18: return "calibrating_micro_lidar";
    case 13: return "homing_toolhead";
    case 14: return "cleaning_nozzle_tip";
    case 15: return "checking_extruder_temperature";
    case 16: return "paused_user";
    case 17: return "paused_front_cover_falling";
    case 19: return "calibrating_extrusion_flow";
    case 20: return "paused_nozzle_temperature_malfunction";
    case 21: return "paused_heat_bed_temperature_malfunction";
    case 22: return "filament_unloading";
    case 23: return "paused_skipped_step";
    case 24: return "filament_loading";
    case 25: return "calibrating_motor_noise";
    case 26: return "paused_ams_lost";
    case 27: return "paused_low_fan_speed_heat_break";
    case 28: return "paused_chamber_temperature_control_error";
    case 29: return "cooling_chamber";
    case 30: return "paused_user_gcode";
    case 31: return "motor_noise_showoff";
    case 32: return "paused_nozzle_filament_covered_detected";
    case 33: return "paused_cutter_error";
    case 34: return "paused_first_layer_error";
    case 35: return "paused_nozzle_clog";
    case 36: return "check_absolute_accuracy_before_calibration";
    case 37: return "absolute_accuracy_calibration";
    case 38: return "check_absolute_accuracy_after_calibration";
    case 39: return "calibrate_nozzle_offset";
    case 40: return "bed_level_high_temperature";
    case 41: return "check_quick_release";
    case 42: return "check_door_and_cover";
    case 43: return "laser_calibration";
    case 44: return "check_plaform";
    case 45: return "check_birdeye_camera_position";
    case 46: return "calibrate_birdeye_camera";
    case 47: return "bed_level_phase_1";
    case 48: return "bed_level_phase_2";
    case 49: return "heating_chamber";
    case 50: return "heated_bedcooling";
    case 51: return "print_calibration_lines";
    case 52: return "check_material";
    case 53: return "calibrating_live_view_camera";
    case 54: return "waiting_for_heatbed_temperature";
    case 55: return "check_material_position";
    case 56: return "calibrating_cutter_model_offset";
    case 57: return "measuring_surface";
    case 58: return "thermal_preconditioning";
    case 59: return "homing_blade_holder";
    case 60: return "calibrating_camera_offset";
    case 61: return "calibrating_blade_holder_position";
    case 62: return "hotend_pick_place_test";
    case 63: return "waiting_chamber_temperature_equalize";
    case 64: return "preparing_hotend";
    case 65: return "calibrating_detection_nozzle_clumping";
    case 66: return "purifying_chamber_air";
    case 67: return "measuring_rotary_attachment";
    case 68: return "moving_toolhead_above_purge_chute";
    case 69: return "cooling_nozzle";
    case 70: return "moving_toolhead_to_center_of_heatbed";
    case 71: return "active_arc_fitting";
    case 72: return "hotend_type_detection";
    case 73: return "build_plate_alignment_detection";
    case 74: return "heatbed_surface_foreign_object_detection";
    case 75: return "heatbed_underside_foreign_object_detection";
    case 76: return "pre_extrusion_before_printing";
    case 77: return "preparing_ams";
    case 82: return "heatbed_stabilizing";
    default: return "unknown";
  }
}

}}  // namespace printsphere::bambu
