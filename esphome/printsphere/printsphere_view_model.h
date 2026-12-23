#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
#include "printsphere_sources.h"
#include "printsphere_focus.h"

namespace printsphere {

// The cooperative UI loop consumes immutable packets, not every raw callback.
// Separate source domains prevent background AMS/media updates from rebuilding
// the gauge, and per-printer observation tokens preserve latest-event focus
// without repeatedly classifying all ten slots. No heap is owned by this cache.
class SourceViewModel {
 public:
  struct Change {
    bool repaint{false};
    bool clear_confirmation{false};
  };

  template<class Sources, class Focus, class OnChanged>
  size_t observe(Sources &sources, Focus &focus, uint32_t now, OnChanged on_changed) {
    if (observed_ && all_revision_ == sources.revision()) return 0;
    size_t count = 0;
    using F = DirectSources::Field;
    for (size_t p = 0; p < DirectSources::PRINTERS; ++p) {
      const uint32_t revision = sources.observation_revision(p);
      if (observed_ && observation_revision_[p] == revision) continue;
      AutoFocus::Observation o;
      o.ready = sources.ready(p) && !sources.status_unavailable(p);
      o.status = sources.value(p, F::STATUS);
      o.stage = sources.value(p, F::STAGE);
      o.filament = sources.value(p, F::FILAMENT_STEP);
      o.job = sources.value(p, F::JOB);
      o.error = static_cast<int8_t>(sources.error_state(p));
      focus.observe(p, o, now);
      observation_revision_[p] = revision;
      on_changed(p);
      ++count;
    }
    all_revision_ = sources.revision();
    observed_ = true;
    return count;
  }

  template<class Sources>
  Change refresh(Sources &sources, std::vector<std::string> &status,
                 std::vector<std::string> &filament, int page, int ams_unit,
                 bool controls, const DownloadView &shown_download) {
    Change out;
    const uint8_t context = sources.operation_context();
    const bool context_changed = !packets_ready_ || context_ != context;
    if (packets_ready_ && selected_revision_ == sources.selected_revision() &&
        controls_ == controls && !context_changed) return out;

    // Operation context may change without the rendered status strings: a new
    // manual HOME after FINISH must still invalidate the warning-light region.
    out.repaint = context_changed;
    out.clear_confirmation = context_changed;
    const uint32_t status_revision = sources.selected_status_revision();
    if (!packets_ready_ || status_revision_ != status_revision || controls_ != controls) {
      auto next = sources.status_packet(controls);
      if (status.size() != 19 || next.size() != 19) {
        out.repaint = true;
        out.clear_confirmation = true;
      } else {
        auto changed = [&](size_t i) { return status[i] != next[i]; };
        out.repaint |= changed(0) || changed(1) || changed(2) || changed(13);
        if (page == 0) for (size_t i : {3U, 4U, 5U, 6U, 7U, 8U, 12U, 14U}) out.repaint |= changed(i);
        if (page == 1) for (size_t i : {5U, 6U, 7U, 8U, 9U, 10U, 11U, 12U, 14U}) out.repaint |= changed(i);
        if (page == 10) out.repaint |= changed(15) || changed(16) || changed(18);
        out.clear_confirmation |= changed(0) || changed(1) || changed(15) || changed(18);
      }
      if (page == 0 && sources.download_view() != shown_download) out.repaint = true;
      if (status != next) status = std::move(next);
      status_revision_ = status_revision;
    }

    const uint32_t filament_revision = sources.selected_filament_revision();
    if (!packets_ready_ || filament_revision_ != filament_revision) {
      auto next = sources.filament_packet();
      if (filament != next) {
        filament = std::move(next);
        // Loading/unloading also changes the heading accent on subpages.
        // A real operation event is infrequent and invalidates every page.
        out.repaint = true;
      }
      filament_revision_ = filament_revision;
    }

    // Capture builds only the visible detail packet. A tray on an unrelated AMS
    // or a new image token cannot cause a whole detail page to be transmitted.
    for (size_t domain = 0; domain < detail_revision_.size(); ++domain) {
      const uint32_t revision = sources.selected_detail_revision(domain);
      if (!packets_ready_ || detail_revision_[domain] != revision) {
        const bool visible = (page == 2 && domain == static_cast<size_t>(std::clamp(ams_unit, 0, 3))) ||
          (page == 6 && domain == 4) || (page == 9 && domain == 5);
        out.repaint |= visible;
      }
      detail_revision_[domain] = revision;
    }
    context_ = context;
    controls_ = controls;
    selected_revision_ = sources.selected_revision();
    packets_ready_ = true;
    return out;
  }

 private:
  std::array<uint32_t, DirectSources::PRINTERS> observation_revision_{};
  std::array<uint32_t, DirectSources::AMS_UNITS + 2> detail_revision_{};
  uint32_t all_revision_{0}, selected_revision_{0}, status_revision_{0}, filament_revision_{0};
  uint8_t context_{0};
  bool observed_{false}, packets_ready_{false}, controls_{false};
};

inline SourceViewModel source_view_model;

}  // namespace printsphere
