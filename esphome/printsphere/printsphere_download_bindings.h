#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

namespace printsphere {

// This is a separate preference record. The deployed Settings v2 layout and
// preference key remain unchanged. Records belong to printer prefixes, not slots.
inline constexpr uint32_t DOWNLOAD_BINDINGS_MAGIC = 0x50534442UL;  // PSDB
inline constexpr uint16_t DOWNLOAD_BINDINGS_VERSION = 1;
inline constexpr uint32_t DOWNLOAD_BINDINGS_PREFERENCE_KEY = 0x50534349UL;
inline constexpr size_t DOWNLOAD_BINDINGS_PRINTERS = 3;

struct DownloadBinding {
  char prefix[64];
  char entity[128];
};
struct DownloadBindings {
  uint32_t magic;
  uint16_t version;
  uint16_t reserved;
  DownloadBinding records[DOWNLOAD_BINDINGS_PRINTERS];
};
static_assert(std::is_trivially_copyable<DownloadBindings>::value,
              "Download bindings must be one preference record");
static_assert(std::is_standard_layout<DownloadBindings>::value,
              "Download bindings need a stable POD layout");
static_assert(sizeof(DownloadBinding) == 192, "Unexpected download binding layout");
static_assert(offsetof(DownloadBindings, records) == 8 && sizeof(DownloadBindings) == 584,
              "Do not change the deployed download binding layout without a new version");

namespace download_bindings_detail {
inline bool object_char(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}
inline bool prefix_valid(const std::string &prefix) {
  if (prefix.empty() || prefix.size() > 63) return false;
  for (unsigned char c : prefix) if (!object_char(c)) return false;
  return true;
}
inline bool entity_valid(const std::string &entity) {
  if (entity.size() <= 7 || entity.size() > 127 || entity.compare(0, 7, "sensor.") != 0)
    return false;
  for (size_t i = 7; i < entity.size(); ++i)
    if (!object_char(static_cast<unsigned char>(entity[i]))) return false;
  return true;
}
template<size_t N> inline bool read(const char (&src)[N], std::string &out) {
  const auto *end = static_cast<const char *>(std::memchr(src, '\0', N));
  if (end == nullptr) return false;
  // Every writer zero-fills the unused bytes. Nonzero data after the first NUL
  // is corruption or an embedded-NUL string, not a silently shortened binding.
  for (const char *p = end + 1; p < src + N; ++p) if (*p != '\0') return false;
  out.assign(src, static_cast<size_t>(end - src));
  return true;
}
template<size_t N> inline void put(char (&dst)[N], const std::string &value) {
  std::memset(dst, 0, N);
  if (!value.empty()) std::memcpy(dst, value.data(), value.size());
}
inline bool validate_fields(
    const std::array<std::string, DOWNLOAD_BINDINGS_PRINTERS> &prefixes,
    const std::array<std::string, DOWNLOAD_BINDINGS_PRINTERS> &entities,
    std::string &error) {
  for (size_t i = 0; i < DOWNLOAD_BINDINGS_PRINTERS; ++i) {
    if (prefixes[i].empty()) {
      if (!entities[i].empty()) {
        error = "A download entity requires a printer prefix";
        return false;
      }
      continue;
    }
    if (!prefix_valid(prefixes[i])) {
      error = "Download printer prefix must use a-z, 0-9 and underscore (1-63 bytes)";
      return false;
    }
    if (!entities[i].empty() && !entity_valid(entities[i])) {
      error = "Download entity must be sensor.<lowercase_object_id> (8-127 bytes)";
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (prefixes[i] == prefixes[j]) {
        error = "Duplicate printer prefix in download bindings";
        return false;
      }
      if (!entities[i].empty() && entities[i] == entities[j]) {
        error = "Duplicate sensor entity in download bindings";
        return false;
      }
    }
  }
  error.clear();
  return true;
}
}  // namespace download_bindings_detail

inline DownloadBindings default_download_bindings() {
  DownloadBindings result{};
  result.magic = DOWNLOAD_BINDINGS_MAGIC;
  result.version = DOWNLOAD_BINDINGS_VERSION;
  return result;
}

// Inputs are exact IDs: no trimming, lowercase conversion or partial acceptance.
// Empty entity means the Bambu conventional suffix; empty prefix disables a row.
// On failure candidate is not touched, including a failure in the final record.
inline bool make_download_bindings(
    const std::array<std::string, DOWNLOAD_BINDINGS_PRINTERS> &prefixes,
    const std::array<std::string, DOWNLOAD_BINDINGS_PRINTERS> &entities,
    DownloadBindings &candidate, std::string &error) {
  if (!download_bindings_detail::validate_fields(prefixes, entities, error)) return false;
  DownloadBindings result = default_download_bindings();
  for (size_t i = 0; i < DOWNLOAD_BINDINGS_PRINTERS; ++i) {
    download_bindings_detail::put(result.records[i].prefix, prefixes[i]);
    download_bindings_detail::put(result.records[i].entity, entities[i]);
  }
  candidate = result;
  return true;
}

inline bool validate_download_bindings(const DownloadBindings &saved, std::string &error) {
  if (saved.magic != DOWNLOAD_BINDINGS_MAGIC || saved.version != DOWNLOAD_BINDINGS_VERSION ||
      saved.reserved != 0) {
    error = "Unsupported or corrupt download binding record";
    return false;
  }
  std::array<std::string, DOWNLOAD_BINDINGS_PRINTERS> prefixes{}, entities{};
  for (size_t i = 0; i < DOWNLOAD_BINDINGS_PRINTERS; ++i) {
    if (!download_bindings_detail::read(saved.records[i].prefix, prefixes[i]) ||
        !download_bindings_detail::read(saved.records[i].entity, entities[i])) {
      error = "Download binding contains unterminated or noncanonical string data";
      return false;
    }
  }
  return download_bindings_detail::validate_fields(prefixes, entities, error);
}
inline bool validate_download_bindings(const DownloadBindings &saved) {
  std::string error;
  return validate_download_bindings(saved, error);
}

// Compare by prefix, so a printer-slot reorder does not rewrite an identical
// binding map. Corrupt records never compare equal, including to themselves.
inline bool download_bindings_equal(const DownloadBindings &a, const DownloadBindings &b) {
  if (!validate_download_bindings(a) || !validate_download_bindings(b)) return false;
  size_t count_a = 0, count_b = 0;
  for (const auto &record : a.records) if (record.prefix[0] != '\0') ++count_a;
  for (const auto &record : b.records) if (record.prefix[0] != '\0') ++count_b;
  if (count_a != count_b) return false;
  for (const auto &record : a.records) {
    if (record.prefix[0] == '\0') continue;
    bool matched = false;
    for (const auto &other : b.records) {
      if (std::strcmp(record.prefix, other.prefix) == 0) {
        if (std::strcmp(record.entity, other.entity) != 0) return false;
        matched = true;
        break;
      }
    }
    if (!matched) return false;
  }
  return true;
}

// Only Bambu callers should use the conventional fallback. Klipper must bind a
// real transfer-progress sensor explicitly, never a print-progress lookalike.
// An invalid blob/prefix returns empty: callers must report the error rather than
// quietly connecting another sensor through fallback.
inline std::string download_entity_for(const DownloadBindings &bindings, const std::string &prefix) {
  if (!download_bindings_detail::prefix_valid(prefix) || !validate_download_bindings(bindings)) return {};
  for (const auto &record : bindings.records) {
    if (prefix == record.prefix && record.entity[0] != '\0') return record.entity;
  }
  return "sensor." + prefix + "_print_file_download";
}

}  // namespace printsphere
