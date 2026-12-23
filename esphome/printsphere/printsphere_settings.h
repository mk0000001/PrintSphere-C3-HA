#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <type_traits>

namespace printsphere {

// One POD preference record. Draft HA text entities are not this applied record.
// make_settings() validates every field and only assigns its output on success.
inline constexpr uint32_t SETTINGS_MAGIC = 0x50533531UL;  // PS51
inline constexpr uint16_t SETTINGS_VERSION = 3;
inline constexpr size_t SETTINGS_PRINTERS = 10;

struct ProfileSettings {
  char prefix[64];
  char name[25];
  uint8_t dual;
  uint8_t backend;  // 0: Bambu HA, 1: Klipper HA, 2: Bambu LAN from ESP32.
  char ams_prefixes[256];
  char host[64];
  char serial[33];
  char access_code[33];  // Never exposed as an entity state or diagnostic.
  char cover_entity[128];
  char camera_entity[128];
  char download_entity[128];
};
struct Settings {
  uint32_t magic;
  uint16_t version;
  uint16_t reserved;
  char ha_base_url[192];
  ProfileSettings profiles[SETTINGS_PRINTERS];
};
static_assert(std::is_trivially_copyable<Settings>::value, "Settings must be a single preference record");
static_assert(std::is_standard_layout<Settings>::value, "Settings needs a stable POD layout");

// v4.5 was already deployed with this exact 1240-byte blob at key 0x50534345.
// New Settings is stored at 0x50534346. Keep the old layout/key read-only during
// migration; loading its bytes into the larger v2 struct would lose preferences.
struct LegacyProfileSettingsV1 {
  char prefix[64];
  char name[25];
  uint8_t dual;
  char ams_prefixes[256];
};
struct LegacySettingsV1 {
  uint32_t magic;
  uint16_t version;
  uint16_t reserved;
  char ha_base_url[192];
  LegacyProfileSettingsV1 profiles[3];
};
static_assert(sizeof(LegacySettingsV1) == 1240, "Do not change the deployed v1 preference layout");
// The deployed v2 blob/key must remain readable with its original three slots.
struct LegacyProfileSettingsV2 {
  char prefix[64]; char name[25]; uint8_t dual; uint8_t backend; char ams_prefixes[256];
};
struct LegacySettingsV2 {
  uint32_t magic; uint16_t version; uint16_t reserved; char ha_base_url[192];
  LegacyProfileSettingsV2 profiles[3];
};
static_assert(sizeof(LegacySettingsV2) == 1244, "Do not change deployed v2 layout");
inline constexpr uint32_t SETTINGS_KEY = 0x50534350UL;

struct SettingsDraft {
  std::string ha_base_url;
  std::array<std::string, SETTINGS_PRINTERS> prefix{};
  std::array<std::string, SETTINGS_PRINTERS> name{};
  std::array<uint8_t, SETTINGS_PRINTERS> dual{};
  std::array<uint8_t, SETTINGS_PRINTERS> backend{};
  std::array<std::string, SETTINGS_PRINTERS> ams{};
  std::array<std::string, SETTINGS_PRINTERS> host{}, serial{}, access_code{};
  std::array<std::string, SETTINGS_PRINTERS> cover{}, camera{}, download{};
  SettingsDraft() {
    for(size_t p=0;p<SETTINGS_PRINTERS;++p) { name[p]="Printer "+std::to_string(p+1);ams[p]="AUTO"; }
  }
};
struct BuiltProfile {
  bool enabled{false};
  bool dual{false};
  uint8_t backend{0};
  std::string prefix;
  std::string name;
  std::array<std::string, 4> ams{};
  size_t ams_count{0};
  std::array<std::string, 3> buttons{};
  std::string light;
  std::string cover;
  std::string camera;
  // modern first spool, modern second (dual only), legacy first spool.
  std::array<std::string, 3> external{};
};

namespace settings_detail {
inline bool space(unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
inline std::string trim(const std::string &s) {
  size_t b = 0, e = s.size();
  while (b < e && space(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && space(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}
inline std::string lower(std::string s) {
  for (char &c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return s;
}
inline bool alpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
inline bool digit(unsigned char c) { return c >= '0' && c <= '9'; }
inline bool hex(unsigned char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
inline bool prefix_valid(const std::string &s) {
  if (s.empty() || s.size() > 63) return false;
  for (unsigned char c : s) if (!((c >= 'a' && c <= 'z') || digit(c) || c == '_')) return false;
  return true;
}
inline bool ends(const std::string &s, const char *suffix) {
  const size_t n = std::strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}
template<size_t N> inline bool read(const char (&src)[N], std::string &out) {
  const auto *end = static_cast<const char *>(std::memchr(src, '\0', N));
  if (end == nullptr) return false;
  out.assign(src, static_cast<size_t>(end - src));
  return true;
}
template<size_t N> inline void put(char (&dst)[N], const std::string &s) {
  // Internal callers have validated the length. Zero unused bytes for deterministic saves.
  std::memset(dst, 0, N);
  std::memcpy(dst, s.data(), s.size());
}
template<size_t N> inline bool same(const char (&a)[N], const char (&b)[N]) {
  const auto *ae = static_cast<const char *>(std::memchr(a, '\0', N));
  const auto *be = static_cast<const char *>(std::memchr(b, '\0', N));
  if (ae == nullptr || be == nullptr || ae - a != be - b) return false;
  return std::memcmp(a, b, static_cast<size_t>(ae - a)) == 0;
}
inline bool decimal_port(const std::string &s) {
  if (s.empty() || s.size() > 5) return false;
  uint32_t n = 0;
  for (unsigned char c : s) {
    if (!digit(c)) return false;
    n = n * 10U + static_cast<uint32_t>(c - '0');
  }
  return n >= 1 && n <= 65535;
}
inline bool ipv6_groups(const std::string &s, size_t &count) {
  if (s.empty()) return true;
  size_t begin = 0;
  while (true) {
    const size_t end = s.find(':', begin);
    const size_t length = (end == std::string::npos ? s.size() : end) - begin;
    if (length < 1 || length > 4) return false;
    for (size_t i = begin; i < begin + length; ++i) if (!hex(static_cast<unsigned char>(s[i]))) return false;
    ++count;
    if (end == std::string::npos) return true;
    begin = end + 1;
  }
}
inline bool ipv6(const std::string &host) {
  if (host.empty() || host.find(":::") != std::string::npos) return false;
  const size_t compressed = host.find("::");
  size_t count = 0;
  if (compressed == std::string::npos) return ipv6_groups(host, count) && count == 8;
  if (host.find("::", compressed + 2) != std::string::npos) return false;
  return ipv6_groups(host.substr(0, compressed), count) &&
         ipv6_groups(host.substr(compressed + 2), count) && count < 8;
}
inline bool hostname(const std::string &host) {
  if (host.empty() || host.size() > 253 || host.front() == '.' || host.back() == '.') return false;
  bool numeric = true;
  for (unsigned char c : host) if (!digit(c) && c != '.') numeric = false;
  if (numeric && host.find('.') != std::string::npos) {
    unsigned segments = 0;
    size_t begin = 0;
    while (true) {
      const size_t end = host.find('.', begin);
      const std::string part = host.substr(begin, (end == std::string::npos ? host.size() : end) - begin);
      if (part.empty() || part.size() > 3) return false;
      unsigned n = 0;
      for (char c : part) n = n * 10U + static_cast<unsigned>(c - '0');
      if (n > 255) return false;
      ++segments;
      if (end == std::string::npos) return segments == 4;
      begin = end + 1;
    }
  }
  size_t begin = 0;
  while (true) {
    const size_t end = host.find('.', begin);
    const size_t length = (end == std::string::npos ? host.size() : end) - begin;
    if (length == 0 || length > 63 || host[begin] == '-' || host[begin + length - 1] == '-') return false;
    for (size_t i = begin; i < begin + length; ++i) {
      const auto c = static_cast<unsigned char>(host[i]);
      if (!alpha(c) && !digit(c) && c != '-') return false;
    }
    if (end == std::string::npos) return true;
    begin = end + 1;
  }
  return false;
}
inline bool ams_list(const std::string &input, std::string &canonical,
                     std::array<std::string, 4> &list, size_t &count, std::string &error) {
  const std::string raw = trim(input);
  count = 0;
  list = {};
  if (raw.empty() || lower(raw) == "auto") { canonical = "AUTO"; return true; }
  if (lower(raw) == "none") { canonical = "none"; return true; }
  if (raw.size() > 255) { error = "AMS prefixes must be at most 255 bytes"; return false; }
  canonical.clear();
  size_t begin = 0;
  while (true) {
    if (count == list.size()) { error = "Use at most four AMS prefixes"; return false; }
    const size_t end = raw.find(',', begin);
    const std::string part = trim(raw.substr(begin, (end == std::string::npos ? raw.size() : end) - begin));
    if (!prefix_valid(part) || lower(part) == "auto" || lower(part) == "none") {
      error = "AMS prefix must contain only a-z, 0-9 and underscore (1-63 bytes)";
      return false;
    }
    for (size_t i = 0; i < count; ++i) if (list[i] == part) {
      error = "Duplicate AMS prefix in one printer";
      return false;
    }
    list[count++] = part;
    if (!canonical.empty()) canonical += ',';
    canonical += part;
    if (end == std::string::npos) return true;
    begin = end + 1;
  }
}
}  // namespace settings_detail

inline bool normalize_printer_prefix(const std::string &input, std::string &out, std::string &error) {
  std::string value = settings_detail::trim(input);
  if (value.empty()) { out.clear(); return true; }  // Disabled slot.
  if (value.compare(0, 7, "sensor.") == 0) {
    value.erase(0, 7);
    // Longest overlapping suffixes precede nozzle_temperature.
    static constexpr const char *suffixes[] = {
      "_left_nozzle_temperature", "_right_nozzle_temperature", "_nozzle_temperature",
      "_bed_temperature", "_chamber_temperature", "_print_status", "_current_stage",
      "_print_progress", "_remaining_time", "_aux_fan_speed", "_skipped_objects",
      "_current_layer", "_total_layer_count", "_task_name", "_active_nozzle",
      "_active_tray", "_filament_change_status", "_hotend_rack",
      "_current_print_state", "_extruder_temperature", "_print_time_left",
      "_progress", "_total_layer", "_filename"
    };
    bool found = false;
    for (const char *suffix : suffixes) if (settings_detail::ends(value, suffix)) {
      value.resize(value.size() - std::strlen(suffix));
      found = true;
      break;
    }
    if (!found) { error = "Use a printer prefix or a recognized raw printer sensor ID"; return false; }
  }
  if (!settings_detail::prefix_valid(value)) {
    error = "Printer prefix must contain only a-z, 0-9 and underscore (1-63 bytes)";
    return false;
  }
  out = value;
  return true;
}

// Origin only: scheme://host[:port]. A single trailing '/' is normalized away.
// No URL is fetched or resolved during validation. Plain bracketed IPv6 is supported;
// scoped/IPv4-embedded IPv6 and reverse-proxy base paths are deliberately rejected.
inline bool normalize_ha_base_url(const std::string &input, std::string &out, std::string &error) {
  std::string value = settings_detail::trim(input);
  if (value.empty() || value.size() > 191) { error = "HA URL must contain 1-191 ASCII bytes"; return false; }
  for (unsigned char c : value) if (c < 0x21 || c > 0x7e) {
    error = "HA URL must be ASCII without spaces or control characters";
    return false;
  }
  const size_t split = value.find("://");
  if (split == std::string::npos) { error = "HA URL must start with http:// or https://"; return false; }
  const std::string scheme = settings_detail::lower(value.substr(0, split));
  if (scheme != "https" && scheme != "http") { error = "HA URL must start with http:// or https://"; return false; }
  std::string authority = value.substr(split + 3);
  if (!authority.empty() && authority.back() == '/') authority.pop_back();
  if (authority.empty() || authority.find_first_of("/?#@\\") != std::string::npos) {
    error = "HA URL must be an origin only, without userinfo, path, query or fragment";
    return false;
  }
  std::string host, port;
  bool has_port = false, bracketed = false;
  if (authority.front() == '[') {
    bracketed = true;
    const size_t close = authority.find(']');
    if (close == std::string::npos) { error = "Invalid bracketed IPv6 host"; return false; }
    host = authority.substr(1, close - 1);
    const std::string rest = authority.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != ':') { error = "Invalid text after IPv6 host"; return false; }
      has_port = true; port = rest.substr(1);
    }
    if (!settings_detail::ipv6(host)) { error = "Invalid IPv6 host"; return false; }
  } else {
    const size_t colon = authority.find(':');
    host = authority.substr(0, colon);
    if (colon != std::string::npos) { has_port = true; port = authority.substr(colon + 1); }
    if (!settings_detail::hostname(host)) { error = "Invalid HA host name or IPv4 address"; return false; }
  }
  if (has_port && !settings_detail::decimal_port(port)) { error = "HA port must be a number from 1 to 65535"; return false; }
  host = settings_detail::lower(host);
  std::string canonical = scheme + "://" + (bracketed ? "[" + host + "]" : host);
  if (has_port) canonical += ':' + port;
  if (canonical.size() > 191) { error = "HA URL is too long"; return false; }
  out = canonical;
  return true;
}

inline bool profile_enabled(const ProfileSettings &p) {
  return p.backend==2 ? p.host[0] && p.serial[0] && p.access_code[0] : p.prefix[0];
}
inline bool entity_valid(const std::string &value, const char *domains) {
  if(value.empty())return true;
  if(value.size()>127)return false;
  const auto dot=value.find('.');
  if(dot==std::string::npos||dot==0||dot+1==value.size())return false;
  const std::string domain="|"+value.substr(0,dot)+"|";
  if(std::string(domains).find(domain)==std::string::npos)return false;
  return settings_detail::prefix_valid(value.substr(dot+1)) || [&](){
    for(size_t i=dot+1;i<value.size();++i)if(!((value[i]>='a'&&value[i]<='z')||settings_detail::digit(value[i])||value[i]=='_'))return false;
    return true;
  }();
}
inline bool make_settings(const SettingsDraft &draft, Settings &out, std::string &error) {
  std::unique_ptr<Settings> storage(new(std::nothrow) Settings{});
  if(!storage){error="Settings allocation failed";return false;}
  auto &candidate=*storage;
  candidate.magic = SETTINGS_MAGIC;
  candidate.version = SETTINGS_VERSION;
  std::string normalized;
  if (!normalize_ha_base_url(draft.ha_base_url, normalized, error)) return false;
  settings_detail::put(candidate.ha_base_url, normalized);
  std::array<std::string, SETTINGS_PRINTERS> normalized_prefixes{};
  for (size_t p = 0; p < SETTINGS_PRINTERS; ++p) {
    const std::string heading = "Printer " + std::to_string(p + 1) + ": ";
    if (!normalize_printer_prefix(draft.prefix[p], normalized, error)) { error = heading + error; return false; }
    normalized_prefixes[p] = normalized;
    for (size_t i = 0; i < p; ++i) if (!normalized.empty() && normalized == normalized_prefixes[i]) {
      error = heading + "duplicate active printer prefix";
      return false;
    }
    settings_detail::put(candidate.profiles[p].prefix, normalized);
    const std::string name = settings_detail::trim(draft.name[p]);
    if (name.empty() || name.size() > 24) { error = heading + "display name must contain 1-24 ASCII bytes"; return false; }
    for (unsigned char c : name) if (c < 0x20 || c > 0x7e) {
      error = heading + "display name must use printable ASCII supported by the fonts";
      return false;
    }
    settings_detail::put(candidate.profiles[p].name, name);
    if (draft.dual[p] > 1) { error = heading + "invalid nozzle model"; return false; }
    if (draft.backend[p] > 2) { error = heading + "invalid printer backend"; return false; }
    candidate.profiles[p].backend = draft.backend[p];
    candidate.profiles[p].dual = draft.backend[p] == 1 ? 0 : draft.dual[p];
    std::array<std::string, 4> ams{};
    size_t count = 0;
    if (!settings_detail::ams_list(draft.backend[p] == 1 ? "none" : draft.ams[p], normalized, ams, count, error)) { error = heading + error; return false; }
    // Preserve the v3 storage layout. Only Klipper accepts a light binding here.
    if(draft.backend[p]==1 && draft.ams[p].rfind("klight:",0)==0) {
      const auto entity=draft.ams[p].substr(7);
      if(entity.empty() || !entity_valid(entity,"|light||switch|")) {error=heading+"Invalid chamber light";return false;}
      normalized=draft.ams[p];
    }
    settings_detail::put(candidate.profiles[p].ams_prefixes, normalized);
    auto &profile=candidate.profiles[p];
    const auto host=settings_detail::lower(settings_detail::trim(draft.host[p]));
    std::string serial=settings_detail::trim(draft.serial[p]);
    for(char &c:serial)if(c>='a'&&c<='z')c-=32;
    const auto code=settings_detail::trim(draft.access_code[p]);
    if(host.size()>63||(!host.empty()&&!settings_detail::hostname(host))){error=heading+"Invalid printer host";return false;}
    if(serial.size()>32){error=heading+"Invalid printer serial";return false;}
    for(unsigned char c:serial)if(!settings_detail::alpha(c)&&!settings_detail::digit(c)){error=heading+"Invalid printer serial";return false;}
    if(code.size()>32){error=heading+"Invalid access code";return false;}
    for(unsigned char c:code)if(c<0x21||c>0x7e){error=heading+"Invalid access code";return false;}
    if(draft.backend[p]==2&&(!host.empty()||!serial.empty()||!code.empty())&&(host.empty()||serial.empty()||code.empty())){
      error=heading+"Direct LAN needs host, serial and access code";return false;
    }
    for(size_t i=0;i<p;++i)if(draft.backend[p]==2&&!serial.empty()&&candidate.profiles[i].backend==2&&serial==candidate.profiles[i].serial){
      error=heading+"Duplicate direct printer serial";return false;
    }
    const auto cover=settings_detail::trim(draft.cover[p]),camera=settings_detail::trim(draft.camera[p]),download=settings_detail::trim(draft.download[p]);
    if(!entity_valid(cover,"|image||camera|")||!entity_valid(camera,"|camera|")||!entity_valid(download,"|sensor|")){
      error=heading+"Invalid image/camera/download entity";return false;
    }
    settings_detail::put(profile.host,host);settings_detail::put(profile.serial,serial);settings_detail::put(profile.access_code,code);
    settings_detail::put(profile.cover_entity,cover);settings_detail::put(profile.camera_entity,camera);settings_detail::put(profile.download_entity,download);

  }
  out = candidate;
  error.clear();
  return true;
}

inline bool settings_equal(const Settings &a, const Settings &b) {
  if (a.magic != b.magic || a.version != b.version || a.reserved != b.reserved ||
      !settings_detail::same(a.ha_base_url, b.ha_base_url)) return false;
  for (size_t p = 0; p < SETTINGS_PRINTERS; ++p) {
    const auto &x = a.profiles[p]; const auto &y = b.profiles[p];
    if (x.dual != y.dual || x.backend != y.backend || !settings_detail::same(x.prefix, y.prefix) ||
        !settings_detail::same(x.name, y.name) || !settings_detail::same(x.ams_prefixes, y.ams_prefixes) ||
        !settings_detail::same(x.host,y.host)||!settings_detail::same(x.serial,y.serial)||!settings_detail::same(x.access_code,y.access_code)||
        !settings_detail::same(x.cover_entity,y.cover_entity)||!settings_detail::same(x.camera_entity,y.camera_entity)||!settings_detail::same(x.download_entity,y.download_entity)) return false;
  }
  return true;
}

inline SettingsDraft draft_from_settings(const Settings &s) {
  SettingsDraft d;
  settings_detail::read(s.ha_base_url, d.ha_base_url);
  for (size_t p = 0; p < SETTINGS_PRINTERS; ++p) {
    settings_detail::read(s.profiles[p].prefix, d.prefix[p]);
    settings_detail::read(s.profiles[p].name, d.name[p]);
    settings_detail::read(s.profiles[p].ams_prefixes, d.ams[p]);
    d.dual[p] = s.profiles[p].dual;
    d.backend[p] = s.profiles[p].backend;
    settings_detail::read(s.profiles[p].host,d.host[p]);settings_detail::read(s.profiles[p].serial,d.serial[p]);settings_detail::read(s.profiles[p].access_code,d.access_code[p]);
    settings_detail::read(s.profiles[p].cover_entity,d.cover[p]);settings_detail::read(s.profiles[p].camera_entity,d.camera[p]);settings_detail::read(s.profiles[p].download_entity,d.download[p]);
  }
  return d;
}

inline bool validate_settings(const Settings &saved, std::string &error) {
  if (saved.magic != SETTINGS_MAGIC || saved.version != SETTINGS_VERSION || saved.reserved != 0) {
    error = "Unknown settings record version";
    return false;
  }
  std::string field;
  if (!settings_detail::read(saved.ha_base_url, field)) { error = "HA URL is not terminated"; return false; }
  for (const auto &p : saved.profiles) if (!settings_detail::read(p.prefix, field) ||
      !settings_detail::read(p.name, field) || !settings_detail::read(p.ams_prefixes, field) ||
      !settings_detail::read(p.host,field)||!settings_detail::read(p.serial,field)||!settings_detail::read(p.access_code,field)||
      !settings_detail::read(p.cover_entity,field)||!settings_detail::read(p.camera_entity,field)||!settings_detail::read(p.download_entity,field)) {
    error = "Printer settings string is not terminated";
    return false;
  }
  auto normalized_storage=std::unique_ptr<Settings>(new(std::nothrow) Settings{});
  if(!normalized_storage)return false;
  auto &normalized=*normalized_storage;
  if (!make_settings(draft_from_settings(saved), normalized, error)) return false;
  if (!settings_equal(saved, normalized)) { error = "Stored settings are not canonical"; return false; }
  error.clear();
  return true;
}

struct SettingsMigration {
  bool upgraded = false;
  bool a1_pair_corrected = false;
};

// Only the exact originally shipped pair is eligible. A renamed printer,
// different model or explicit AMS configuration is the user's configuration.
// Keep those untouched even when upgrading an older record's schema version.
inline bool legacy_a1_default_pair(const Settings &s) {
  const auto &first = s.profiles[1];
  const auto &second = s.profiles[2];
  return std::strcmp(first.prefix, "a1_000000000000003") == 0 &&
    std::strcmp(second.prefix, "a1_000000000000002") == 0 &&
    std::strcmp(first.name, "A1-1") == 0 && std::strcmp(second.name, "A1-2") == 0 &&
    first.dual == 0 && second.dual == 0 && first.backend == 0 && second.backend == 0 &&
    std::strcmp(first.ams_prefixes, "AUTO") == 0 && std::strcmp(second.ams_prefixes, "AUTO") == 0;
}

// Validate before accepting a v2 record. This overload intentionally rejects
// v1: its smaller layout must use the LegacySettingsV1 overload below.
inline bool upgrade_settings(const Settings &saved, Settings &out,
                             SettingsMigration &migration, std::string &error) {
  if (!validate_settings(saved, error)) return false;
  out = saved;
  migration = SettingsMigration{};
  return true;
}

inline bool upgrade_settings(const LegacySettingsV1 &saved, Settings &out,
                             SettingsMigration &migration, std::string &error) {
  if (saved.magic != SETTINGS_MAGIC || saved.version != 1 || saved.reserved != 0) {
    error = "Unknown legacy settings record version";
    return false;
  }
  SettingsDraft draft;
  if (!settings_detail::read(saved.ha_base_url, draft.ha_base_url)) {
    error = "Legacy HA URL is not terminated"; return false;
  }
  for (size_t p = 0; p < 3; ++p) {
    if (!settings_detail::read(saved.profiles[p].prefix, draft.prefix[p]) ||
        !settings_detail::read(saved.profiles[p].name, draft.name[p]) ||
        !settings_detail::read(saved.profiles[p].ams_prefixes, draft.ams[p])) {
      error = "Legacy printer settings string is not terminated"; return false;
    }
    draft.dual[p] = saved.profiles[p].dual;
  }
  auto storage=std::unique_ptr<Settings>(new(std::nothrow) Settings{});
  if(!storage){error="Migration allocation failed";return false;}
  auto &candidate=*storage;
  if (!make_settings(draft, candidate, error)) return false;
  // A stored v1 blob must already be canonical, exactly as its writer saved it.
  if (draft.ha_base_url != candidate.ha_base_url) {
    error = "Stored legacy settings are not canonical"; return false;
  }
  for (size_t p = 0; p < 3; ++p) {
    if (draft.prefix[p] != candidate.profiles[p].prefix || draft.name[p] != candidate.profiles[p].name ||
        draft.ams[p] != candidate.profiles[p].ams_prefixes) {
      error = "Stored legacy settings are not canonical"; return false;
    }
  }
  SettingsMigration report{};
  report.upgraded = true;
  if (legacy_a1_default_pair(candidate)) {
    settings_detail::put(candidate.profiles[1].prefix, "a1_000000000000002");
    settings_detail::put(candidate.profiles[2].prefix, "a1_000000000000003");
    report.a1_pair_corrected = true;
  }
  out = candidate;
  migration = report;
  error.clear();
  return true;
}

inline bool upgrade_settings(const LegacySettingsV2 &saved, Settings &out,
                             SettingsMigration &migration, std::string &error) {
  if(saved.magic!=SETTINGS_MAGIC||saved.version!=2||saved.reserved){error="Invalid v2 record";return false;}
  SettingsDraft d;
  if(!settings_detail::read(saved.ha_base_url,d.ha_base_url)){error="Invalid legacy URL";return false;}
  for(size_t p=0;p<3;++p){
    const auto &s=saved.profiles[p];
    if(!settings_detail::read(s.prefix,d.prefix[p])||!settings_detail::read(s.name,d.name[p])||!settings_detail::read(s.ams_prefixes,d.ams[p])){
      error="Invalid legacy profile";return false;
    }
    if(s.backend>1||s.dual>1){error="Invalid legacy model";return false;}
    d.backend[p]=s.backend;d.dual[p]=s.dual;
  }
  if(!make_settings(d,out,error))return false;
  migration={};migration.upgraded=true;return true;
}

// HA text entities restore independently of the applied POD. Invoke this only
// behind the firmware's persisted, one-time v4.5.1 migration marker. A device
// that never pressed Apply in v4.5 has restored text but no settings blob.
inline bool migrate_legacy_a1_draft(SettingsDraft &draft) {
  auto normalized_storage=std::unique_ptr<Settings>(new(std::nothrow) Settings{});
  if(!normalized_storage)return false;
  auto &normalized=*normalized_storage;
  std::string error;
  if (!make_settings(draft, normalized, error) || !legacy_a1_default_pair(normalized)) return false;
  draft.prefix[1] = "a1_000000000000002";
  draft.prefix[2] = "a1_000000000000003";
  return true;
}

// The same one-time marker applies here. v4.5.1 explicitly establishes the
// newly requested 3-second follow/hold policy once. Later user edits persist
// because the boot adapter must not call this after writing its marker.
inline bool migrate_legacy_focus_defaults(float &manual_seconds, float &dwell_seconds) {
  const bool changed = manual_seconds != 3.0f || dwell_seconds != 3.0f;
  manual_seconds = dwell_seconds = 3.0f;
  return changed;
}

inline Settings default_settings() {
  SettingsDraft d;
  d.ha_base_url = "https://homeassistant.invalid";
  d.prefix = {"h2c_000000000000001", "a1_000000000000002", "a1_000000000000003"};
  d.name[0]="H2C";d.name[1]="A1-1";d.name[2]="A1-2";
  d.dual = {1, 0, 0};

  Settings s{};
  std::string error;
  (void) make_settings(d, s, error);
  return s;
}

inline BuiltProfile build_profile(const Settings &s, size_t p) {
  BuiltProfile b;
  if (p >= SETTINGS_PRINTERS) return b;
  const auto &source = s.profiles[p];
  if (!settings_detail::read(source.prefix, b.prefix) || !settings_detail::read(source.name, b.name)) return BuiltProfile{};
  b.dual = source.dual == 1;
  b.backend = source.backend;
  b.enabled = profile_enabled(source);
  if (!b.enabled) return b;
  if(b.backend==2) {
    b.cover=source.cover_entity;b.camera=source.camera_entity;
    // An optional HA prefix can supply media and explicit controls even in LAN telemetry mode.
    if(!b.prefix.empty()) {
      if(b.cover.empty())b.cover="image."+b.prefix+"_cover_image";
      if(b.camera.empty())b.camera="camera."+b.prefix+"_camera";
      b.buttons={"button."+b.prefix+"_pause","button."+b.prefix+"_resume","button."+b.prefix+"_stop"};
      b.light="light."+b.prefix+"_chamber_light";
    }
    return b;
  }
  if (b.backend == 1) {
    b.dual = false;
    b.buttons = {"button." + b.prefix + "_pause_print", "button." + b.prefix + "_resume_print",
      "button." + b.prefix + "_cancel_print"};
    b.cover = source.cover_entity[0]?source.cover_entity:"camera." + b.prefix + "_thumbnail";
    if(source.camera_entity[0])b.camera=source.camera_entity;
    const std::string binding=source.ams_prefixes;
    if(binding.rfind("klight:",0)==0)b.light=binding.substr(7);
    return b;
  }
  std::string ams_raw, canonical, error;
  if (!settings_detail::read(source.ams_prefixes, ams_raw) ||
      !settings_detail::ams_list(ams_raw, canonical, b.ams, b.ams_count, error)) return BuiltProfile{};
  if (canonical == "AUTO") {
    b.ams_count = b.dual ? 4 : 1;
    for (size_t i = 0; i < b.ams_count; ++i) b.ams[i] = b.prefix + "_ams_" + std::to_string(i + 1);
  }
  b.buttons = {"button." + b.prefix + "_pause", "button." + b.prefix + "_resume", "button." + b.prefix + "_stop"};
  b.light = "light." + b.prefix + "_chamber_light";
  b.cover = source.cover_entity[0]?source.cover_entity:"image." + b.prefix + "_cover_image";
  b.camera = source.camera_entity[0]?source.camera_entity:"camera." + b.prefix + "_camera";
  b.external[0] = "sensor." + b.prefix + "_externalspool_external_spool";
  if (b.dual) b.external[1] = "sensor." + b.prefix + "_externalspool2_external_spool";
  b.external[2] = "sensor." + b.prefix + "_external_spool";
  return b;
}

// Stable storage for boot-time API registration. Strings live in bounded,
// nonmoving 1 KiB blocks allocated only as needed, instead of a permanently
// reserved 16 KiB arena. The block budget includes padding/unused tails.
// Three maximal dual profiles use 165 IDs / 14247 logical bytes before their
// download entities; production maximum bindings are covered by host tests.
// No allocation, movement or string mutation occurs after freeze(). Retain
// prior blocks on failure: the API may already hold their registered pointers.
class EntityPool {
 public:
  static constexpr size_t CAPACITY_BYTES = 57344;
  static constexpr size_t MAX_ENTRIES = 640;
  static constexpr size_t BLOCK_BYTES = 1024;
  static constexpr size_t MAX_BLOCKS = CAPACITY_BYTES / BLOCK_BYTES;
  using Allocate = void *(*)(size_t);
  using Deallocate = void (*)(void *);

  explicit EntityPool(Allocate allocate = std::malloc, Deallocate deallocate = std::free)
      : allocate_(allocate), deallocate_(deallocate) {
    if (allocate == nullptr || deallocate == nullptr) fail_("Invalid entity storage allocator");
  }
  ~EntityPool() {
    for (size_t i = 0; i < block_count_; ++i) deallocate_(blocks_[i].data);
  }
  EntityPool(const EntityPool &) = delete;
  EntityPool &operator=(const EntityPool &) = delete;
  EntityPool(EntityPool &&) = delete;
  EntityPool &operator=(EntityPool &&) = delete;

  const char *intern(const std::string &s) { return intern_(s.data(), s.size()); }
  const char *intern(const char *s) {
    if (s == nullptr) return fail_("Null entity ID");
    return intern_(s, std::strlen(s));
  }
  bool freeze() { frozen_ = true; return !failed_; }
  bool frozen() const { return frozen_; }
  bool failed() const { return failed_; }
  size_t used_bytes() const { return used_; }
  size_t allocated_bytes() const { return allocated_; }
  size_t block_count() const { return block_count_; }
  size_t size() const { return count_; }
  const char *error() const { return error_; }

 private:
  struct Block {
    char *data{nullptr};
    uint16_t capacity{0}, used{0};
  };
  const char *intern_(const char *data, size_t length) {
    if (failed_) return nullptr;
    if (frozen_) return fail_("Entity pool is frozen");
    if (std::memchr(data, '\0', length) != nullptr) return fail_("Entity ID contains NUL");
    for (size_t i = 0; i < count_; ++i)
      if (std::strlen(entries_[i]) == length && std::memcmp(data, entries_[i], length) == 0) return entries_[i];
    if (count_ >= MAX_ENTRIES) return fail_("Too many unique entity IDs");
    if (length >= CAPACITY_BYTES || length + 1 > CAPACITY_BYTES - used_)
      return fail_("Entity ID storage is full");
    const size_t needed = length + 1;
    Block *block = nullptr;
    // Reuse available tails in all blocks before allocating another block.
    for (size_t i = 0; i < block_count_; ++i) {
      if (needed <= static_cast<size_t>(blocks_[i].capacity - blocks_[i].used)) {
        block = &blocks_[i];
        break;
      }
    }
    if (block == nullptr) {
      const size_t remaining = CAPACITY_BYTES - allocated_;
      if (block_count_ == MAX_BLOCKS || needed > remaining) return fail_("Entity ID block storage is full");
      const size_t bytes = needed > BLOCK_BYTES ? needed : std::min(BLOCK_BYTES, remaining);
      char *memory = static_cast<char *>(allocate_(bytes));
      if (memory == nullptr) return fail_("Entity ID memory allocation failed");
      block = &blocks_[block_count_++];
      *block = Block{memory, static_cast<uint16_t>(bytes), 0};
      allocated_ += bytes;
    }
    char *out = block->data + block->used;
    std::memcpy(out, data, length);
    out[length] = '\0';
    block->used = static_cast<uint16_t>(block->used + needed);
    used_ += needed;
    entries_[count_++] = out;
    return out;
  }
  const char *fail_(const char *error) { failed_ = true; error_ = error; return nullptr; }
  Allocate allocate_;
  Deallocate deallocate_;
  std::array<Block, MAX_BLOCKS> blocks_{};
  std::array<const char *, MAX_ENTRIES> entries_{};
  size_t used_{0}, count_{0}, allocated_{0}, block_count_{0};
  bool frozen_{false}, failed_{false};
  const char *error_{""};
};

}  // namespace printsphere
