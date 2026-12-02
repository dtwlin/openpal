#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "fast_travel.h"
#include "host_channel.h"

namespace pal {

enum class TravelOverlayKey : std::uint8_t {
  None = 0,
  Up,
  Down,
  Left,
  Right,
  PageUp,
  PageDown,
  Home,
  End,
  Tab,
  ShiftTab,
  Enter,
  Escape,
  Backspace,
  ClearFilter,  // Ctrl+U
  ToggleMode,   // F2 or Ctrl+E
  Char,         // Printable ASCII char in `ch`
};

enum class TravelOverlayAction : std::uint8_t {
  None = 0,
  Redraw,
  Close,
  Warp,
};

struct TravelOverlayResult {
  TravelOverlayAction action = TravelOverlayAction::None;
  WarpRequest warp{};
};

// Pure-CPU, SDL-independent 640x400 ARGB8888 Fast-Travel destination picker
// using the clean-room 8x16 VGA bitmap font.
class FastTravelOverlay {
 public:
  static constexpr int kWidth = 640;
  static constexpr int kHeight = 400;
  static constexpr int kVisibleRows = 14;
  static constexpr std::size_t kMaxFilterLen = 28u;

  FastTravelOverlay();

  void set_catalog(std::shared_ptr<const FastTravelCatalog> catalog);

  bool visible() const noexcept { return visible_; }
  bool dirty() const noexcept { return dirty_; }
  void mark_dirty() noexcept { dirty_ = true; }
  bool run_enter_script() const noexcept { return run_enter_script_; }
  TravelCategory category() const noexcept { return category_; }
  const std::string& filter_text() const noexcept { return filter_; }
  int selected_index() const noexcept { return selected_; }
  std::size_t visible_entry_count() const noexcept { return filtered_.size(); }

  void open(const HostStatus& status);
  void close() noexcept;
  void update_status(const HostStatus& status);

  TravelOverlayResult handle_key(TravelOverlayKey key, char ch = '\0');

  // Re-renders the 640x400 ARGB8888 canvas if dirty and returns the pixel data.
  const std::vector<std::uint32_t>& pixels();

 private:
  struct DisplayEntry {
    std::uint16_t scene_id = 0u;
    std::uint16_t map_id = 0u;
    std::uint8_t tile_x = 0u;
    std::uint8_t tile_y = 0u;
    std::uint8_t half_h = 0u;
    bool has_enter_script = false;
    std::string label;
    std::string slug;
  };

  bool try_direct_jump(std::string_view flt, WarpRequest& out_direct,
                       std::string* out_err = nullptr) const;
  void rebuild_filtered();
  void render_canvas();
  void fill_rect(int x, int y, int w, int h, std::uint32_t argb) noexcept;
  void draw_rect_outline(int x, int y, int w, int h,
                         std::uint32_t argb) noexcept;
  void draw_char(int x, int y, char c, std::uint32_t fg) noexcept;
  void draw_text(int x, int y, std::string_view text, std::uint32_t fg,
                 int max_chars = 80) noexcept;

  std::shared_ptr<const FastTravelCatalog> catalog_;
  bool visible_ = false;
  bool dirty_ = true;
  bool run_enter_script_ = false;
  bool user_navigated_ = false;
  TravelCategory category_ = TravelCategory::All;
  std::string filter_;
  std::string status_msg_;
  HostStatus host_status_{};
  std::vector<DisplayEntry> filtered_;
  int selected_ = 0;
  int scroll_top_ = 0;
  std::vector<std::uint32_t> pixels_;
};

}  // namespace pal
