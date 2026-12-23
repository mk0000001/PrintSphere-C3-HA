#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace printsphere {

enum class InfoItem : uint8_t { PROGRESS, IMAGE, REMAINING, TEMPERATURES };
enum class InfoFont : uint8_t { VALUE, DETAIL, COMPACT, CAPTION };

// The center panel stays within the existing home text wells and the needle's
// inner edge. Text callbacks must fit these bounds; image input is native48px.
struct InfoBounds { int x, y, w, h; };
inline constexpr InfoBounds INFO_BOUNDS{80, 91, 80, 67};
inline constexpr InfoBounds INFO_IMAGE_BOUNDS{82, 94, 76, 64};

class InfoCarousel {
 public:
  static constexpr uint8_t ALL = 0x0fU;
  static constexpr uint32_t TOUCH_HOLD_MS = 10000U;
  static constexpr uint32_t MIN_INTERVAL_MS = 3000U;
  static constexpr uint32_t MAX_INTERVAL_MS = 60000U;
  struct Config {
    uint8_t mask{ALL};
    bool automatic{true};
    uint32_t interval_ms{5000U};
  } config;

  InfoItem current() const { return current_; }
  uint8_t enabled_mask() const { return sanitized_mask_(config.mask); }
  uint32_t interval() const { return std::clamp(config.interval_ms, MIN_INTERVAL_MS, MAX_INTERVAL_MS); }

  // No catch-up loop: a late pass advances at most once. Unsigned differences
  // preserve both rotation and the touch hold across the millis() wrap.
  bool tick(uint32_t now, bool hold_progress = false) {
    const InfoItem before = current_;
    if (!started_) { started_ = true; last_step_ = now; current_ = first_(enabled_mask()); }
    if (hold_progress) {
      current_ = InfoItem::PROGRESS; holding_ = true; last_step_ = now;
      return current_ != before;
    }
    if (holding_) {
      holding_ = false; last_step_ = now;
      if (!enabled_(current_)) current_ = first_(enabled_mask());
      return current_ != before;
    }
    if (!enabled_(current_)) {
      current_ = first_(enabled_mask()); last_step_ = now;
      return current_ != before;
    }
    if (touched_) {
      if (uint32_t(now - touched_at_) < TOUCH_HOLD_MS) return current_ != before;
      touched_ = false;
    }
    if (config.automatic && uint32_t(now - last_step_) >= interval()) {
      current_ = following_(current_); last_step_ = now;
    }
    return current_ != before;
  }

  void touch(uint32_t now) { touched_ = true; touched_at_ = now; }
  bool next(uint32_t now) {
    if (!started_) { started_ = true; current_ = first_(enabled_mask()); }
    const auto before = current_;
    current_ = following_(current_); last_step_ = now; holding_ = false; touch(now);
    return current_ != before;
  }
  bool select(InfoItem item, uint32_t now) {
    if (!enabled_(item)) return false;
    const bool changed = current_ != item;
    current_ = item; started_ = true; holding_ = false; last_step_ = now; touch(now);
    return changed;
  }
  void reset(uint32_t now) {
    current_ = first_(enabled_mask()); last_step_ = now;
    started_ = true; holding_ = touched_ = false;
  }

 private:
  static uint8_t sanitized_mask_(uint8_t mask) { return (mask & ALL) ? mask & ALL : 1U; }
  static InfoItem first_(uint8_t mask) {
    for (uint8_t i = 0; i < 4; ++i) if (mask & (1U << i)) return static_cast<InfoItem>(i);
    return InfoItem::PROGRESS;
  }
  bool enabled_(InfoItem item) const {
    const auto i = static_cast<uint8_t>(item);
    return i < 4 && (enabled_mask() & (1U << i));
  }
  InfoItem following_(InfoItem item) const {
    const auto start = static_cast<uint8_t>(item);
    for (uint8_t distance = 1; distance <= 4; ++distance) {
      const auto next = static_cast<InfoItem>((start + distance) % 4U);
      if (enabled_(next)) return next;
    }
    return InfoItem::PROGRESS;
  }
  InfoItem current_{InfoItem::PROGRESS};
  uint32_t last_step_{0}, touched_at_{0};
  bool started_{false}, holding_{false}, touched_{false};
};

struct InfoRenderData {
  bool ready{false};
  bool progress_available{false};
  bool preparing{false};
  bool download_verified{false};
  bool complete{false};
  bool active_job{false};
  bool dual_nozzle{false};
  bool image_available{false};
  bool image_pending{false};
  float progress{NAN};
  float remaining_minutes{NAN};
  float nozzle{NAN}, left_nozzle{NAN}, right_nozzle{NAN}, bed{NAN};
};

namespace info_detail {
inline void temperature(float value, bool ready, char *output, unsigned size) {
  if (ready && std::isfinite(value) && value >= -40.0f && value <= 500.0f)
    std::snprintf(output, size, "%.0f", value);
  else std::snprintf(output, size, "--");
}
}

// text(x, y, text, font-role, max-width, max-height) uses centered alignment.
// image(x, y, width, height) returns true only if the matching image was drawn.
// The callbacks are synchronous and never retained. Rendering performs no
// downloads, model updates, sleeps or heap allocation.
template<class Text, class Image>
inline void render_info(const InfoRenderData &data, InfoItem item, Text text, Image image) {
  char line[32], first[12], second[12];
  switch (item) {
    case InfoItem::PROGRESS: {
      const bool valid = data.ready && data.progress_available && std::isfinite(data.progress) &&
        data.progress >= 0.0f && data.progress <= 100.0f;
      if (valid) std::snprintf(line, sizeof(line), "%.0f", data.progress);
      else std::snprintf(line, sizeof(line), "--");
      // Font size38 has a45px line height in the actual ESPHome font; the
      // slot allowance must use line metrics or fitted() would reject it.
      text(120, 115, line, InfoFont::VALUE, 80, 48);
      text(120, 141, data.preparing ? (data.download_verified ? "DOWNLOAD %" : "FILE PREP") : "PRINT %",
        InfoFont::CAPTION, 80, 14);
      return;
    }
    case InfoItem::IMAGE:
      if (data.ready && data.image_available && image(INFO_IMAGE_BOUNDS.x, INFO_IMAGE_BOUNDS.y,
          INFO_IMAGE_BOUNDS.w, INFO_IMAGE_BOUNDS.h)) return;
      text(120, 113, data.ready && data.image_pending ? "LOADING" : "NO IMAGE", InfoFont::COMPACT, 80, 24);
      text(120, 139, "PREVIEW", InfoFont::CAPTION, 80, 14);
      return;
    case InfoItem::REMAINING:
      if (data.ready && data.complete) {
        text(120, 116, "DONE", InfoFont::DETAIL, 80, 24);
        text(120, 141, "COMPLETE", InfoFont::CAPTION, 80, 14);
      } else if (data.ready && data.active_job && !data.preparing && std::isfinite(data.remaining_minutes) &&
                 data.remaining_minutes >= 0.0f && data.remaining_minutes < 60000.0f) {
        const unsigned minutes = static_cast<unsigned>(std::lround(data.remaining_minutes));
        const unsigned hours = minutes / 60U;
        if (hours >= 100U) {
          std::snprintf(line, sizeof(line), "%uh", hours);
          text(120, 108, line, InfoFont::DETAIL, 80, 22);
          std::snprintf(line, sizeof(line), "%02um left", minutes % 60U);
          text(120, 133, line, InfoFont::DETAIL, 80, 22);
        } else {
          std::snprintf(line, sizeof(line), "%uh %02um", hours, minutes % 60U);
          text(120, 116, line, InfoFont::DETAIL, 80, 24);
          text(120, 141, "REMAINING", InfoFont::CAPTION, 80, 14);
        }
      } else {
        text(120, 116, "--", InfoFont::DETAIL, 80, 24);
        text(120, 141, "REMAINING", InfoFont::CAPTION, 80, 14);
      }
      return;
    case InfoItem::TEMPERATURES:
      if (data.dual_nozzle) {
        info_detail::temperature(data.left_nozzle, data.ready, first, sizeof(first));
        info_detail::temperature(data.right_nozzle, data.ready, second, sizeof(second));
        std::snprintf(line, sizeof(line), "L%s R%s", first, second);
      } else {
        info_detail::temperature(data.nozzle, data.ready, first, sizeof(first));
        std::snprintf(line, sizeof(line), "N %s C", first);
      }
      // Two independent nozzle values need the14px font: "L300 R300" is
      //85px wide at18px and must never truncate away the right nozzle.
      text(120, 108, line, data.dual_nozzle ? InfoFont::COMPACT : InfoFont::DETAIL, 80, 22);
      info_detail::temperature(data.bed, data.ready, first, sizeof(first));
      std::snprintf(line, sizeof(line), "B %s C", first);
      text(120, 133, line, InfoFont::DETAIL, 80, 22);
      return;
  }
}

}  // namespace printsphere
