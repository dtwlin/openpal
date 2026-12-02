#include "fast_travel_overlay.h"

#include <algorithm>
#include <array>
#include <cstdio>

#include "util/string_util.h"

namespace pal {
namespace {

constexpr std::array<std::uint8_t, 4096> kVgaFont8x16 = {
#include "vga_font_8x16.inc"
};

constexpr std::uint32_t kColBackdrop = 0xA8060A14u;
constexpr std::uint32_t kColPanelBg = 0xEE0D1528u;
constexpr std::uint32_t kColHeaderBg = 0xF5182644u;
constexpr std::uint32_t kColFooterBg = 0xF5121D35u;
constexpr std::uint32_t kColInputBg = 0xFA090F1Du;
constexpr std::uint32_t kColBorderOuter = 0xFFE6B84Cu;
constexpr std::uint32_t kColBorderInner = 0xFF6B5322u;
constexpr std::uint32_t kColSelectBg = 0xF8274878u;
constexpr std::uint32_t kColTabActiveBg = 0xFF2C4D7Eu;
constexpr std::uint32_t kColTabInactiveBg = 0xD0152038u;
constexpr std::uint32_t kColScrollTrack = 0xC0152038u;
constexpr std::uint32_t kColScrollThumb = 0xFFD8A842u;

constexpr std::uint32_t kColGold = 0xFFFFD86Eu;
constexpr std::uint32_t kColWhite = 0xFFF4F6FAu;
constexpr std::uint32_t kColCyan = 0xFF7AD8F5u;
constexpr std::uint32_t kColMuted = 0xFF9AA8C4u;
constexpr std::uint32_t kColGreen = 0xFF7BE88Au;
constexpr std::uint32_t kColAmber = 0xFFFFB254u;
constexpr std::uint32_t kColRed = 0xFFFF7A7Au;

bool is_ascii_alnum(char ch) noexcept {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
         (ch >= 'A' && ch <= 'Z');
}

std::string normalize_slug_ascii(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (char ch : raw) {
    if (ch == '_' || ch == ' ') {
      out.push_back('-');
    } else if (ch >= 'A' && ch <= 'Z') {
      out.push_back(static_cast<char>(ch - 'A' + 'a'));
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

bool icontains(std::string_view haystack, std::string_view needle) noexcept {
  if (needle.empty()) {
    return true;
  }
  const std::string h = util::ascii_lower(haystack);
  const std::string n = util::ascii_lower(needle);
  return h.find(n) != std::string::npos;
}

}  // namespace

FastTravelOverlay::FastTravelOverlay()
    : catalog_(std::make_shared<FastTravelCatalog>()),
      pixels_(static_cast<std::size_t>(kWidth) *
                  static_cast<std::size_t>(kHeight),
              0u) {
  rebuild_filtered();
}

void FastTravelOverlay::set_catalog(
    std::shared_ptr<const FastTravelCatalog> catalog) {
  catalog_ = catalog ? std::move(catalog) : std::make_shared<FastTravelCatalog>();
  rebuild_filtered();
  dirty_ = true;
}

void FastTravelOverlay::open(const HostStatus& status) {
  host_status_ = status;
  visible_ = true;
  user_navigated_ = false;
  status_msg_.clear();
  rebuild_filtered();
  dirty_ = true;
}

void FastTravelOverlay::close() noexcept {
  if (visible_) {
    visible_ = false;
    dirty_ = true;
  }
}

void FastTravelOverlay::update_status(const HostStatus& status) {
  if (host_status_.current_scene != status.current_scene ||
      host_status_.current_tile_x != status.current_tile_x ||
      host_status_.current_tile_y != status.current_tile_y ||
      host_status_.in_overworld != status.in_overworld ||
      host_status_.warp_pending != status.warp_pending) {
    host_status_ = status;
    if (visible_) {
      dirty_ = true;
    }
  }
}

bool FastTravelOverlay::try_direct_jump(std::string_view flt,
                                        WarpRequest& out_direct,
                                        std::string* out_err) const {
  if (flt.empty() ||
      !FastTravelCatalog::parse_warp_spec(flt, out_direct, out_err)) {
    return false;
  }
  return out_direct.has_explicit_pos || filtered_.empty() || !user_navigated_;
}

void FastTravelOverlay::rebuild_filtered() {
  filtered_.clear();
  if (!catalog_) {
    selected_ = 0;
    scroll_top_ = 0;
    return;
  }

  const std::string_view flt = util::trim_ascii(filter_);
  const std::string norm_flt =
      flt.empty() ? std::string{} : normalize_slug_ascii(flt);
  int exact_scene_id = 0;
  const bool has_exact_id =
      !flt.empty() &&
      util::parse_int_strict(
          flt, 1, static_cast<int>(FastTravelCatalog::kMaxSceneId),
          exact_scene_id);
  if (category_ == TravelCategory::AllScenes) {
    for (const ResolvedSceneSpawn& sp : catalog_->all_playable_scenes()) {
      const FastTravelLandmark* lm =
          FastTravelCatalog::find_landmark_by_scene(sp.scene_id);
      char buf[64];
      std::string label;
      std::string slug;
      if (lm != nullptr) {
        label = std::string(lm->name);
        slug = std::string(lm->slug);
      } else {
        std::snprintf(buf, sizeof(buf), "Scene %u (Map %u)", sp.scene_id,
                      sp.map_id);
        label = buf;
      }
      const std::string id_str = std::to_string(sp.scene_id);
      if (!flt.empty() && !icontains(label, flt) && !icontains(slug, flt) &&
          !icontains(slug, norm_flt) && !icontains(id_str, flt)) {
        continue;
      }
      filtered_.push_back(DisplayEntry{
          .scene_id = sp.scene_id,
          .map_id = sp.map_id,
          .tile_x = sp.tile_x,
          .tile_y = sp.tile_y,
          .half_h = sp.half_h,
          .has_enter_script = sp.has_enter_script,
          .label = std::move(label),
          .slug = std::move(slug),
      });
    }
  } else {
    for (const FastTravelLandmark& lm : FastTravelCatalog::curated_landmarks()) {
      if (category_ != TravelCategory::All && lm.category != category_) {
        continue;
      }
      if (!catalog_->is_valid_scene(lm.scene_id)) {
        continue;
      }
      const std::string id_str = std::to_string(lm.scene_id);
      if (!flt.empty() && !icontains(lm.name, flt) && !icontains(lm.slug, flt) &&
          !icontains(lm.slug, norm_flt) && !icontains(id_str, flt)) {
        continue;
      }
      const ResolvedSceneSpawn sp = catalog_->resolve_scene(lm.scene_id);
      filtered_.push_back(DisplayEntry{
          .scene_id = lm.scene_id,
          .map_id = sp.map_id,
          .tile_x = lm.tile_x,
          .tile_y = lm.tile_y,
          .half_h = lm.half_h,
          .has_enter_script = sp.has_enter_script,
          .label = std::string(lm.name),
          .slug = std::string(lm.slug),
      });
    }
  }

  if (!flt.empty()) {
    std::stable_partition(
        filtered_.begin(), filtered_.end(), [&](const DisplayEntry& e) {
          return (has_exact_id &&
                  e.scene_id == static_cast<std::uint16_t>(exact_scene_id)) ||
                 (!e.slug.empty() && e.slug == norm_flt);
        });
  }

  if (filtered_.empty()) {
    selected_ = 0;
    scroll_top_ = 0;
  } else {
    selected_ = std::clamp(selected_, 0, static_cast<int>(filtered_.size()) - 1);
    if (selected_ < scroll_top_) {
      scroll_top_ = selected_;
    } else if (selected_ >= scroll_top_ + kVisibleRows) {
      scroll_top_ = selected_ - kVisibleRows + 1;
    }
    const int max_top =
        std::max(0, static_cast<int>(filtered_.size()) - kVisibleRows);
    scroll_top_ = std::clamp(scroll_top_, 0, max_top);
  }
}

TravelOverlayResult FastTravelOverlay::handle_key(TravelOverlayKey key,
                                                  char ch) {
  if (!visible_) {
    return {};
  }
  const int count = static_cast<int>(filtered_.size());
  auto clamp_selection = [&]() {
    if (count <= 0) {
      selected_ = 0;
      scroll_top_ = 0;
      return;
    }
    selected_ = std::clamp(selected_, 0, count - 1);
    if (selected_ < scroll_top_) {
      scroll_top_ = selected_;
    } else if (selected_ >= scroll_top_ + kVisibleRows) {
      scroll_top_ = selected_ - kVisibleRows + 1;
    }
    const int max_top = std::max(0, count - kVisibleRows);
    scroll_top_ = std::clamp(scroll_top_, 0, max_top);
  };

  auto cycle_category = [&](int delta) {
    constexpr int kNumCats = 5;
    const int cur = static_cast<int>(category_);
    const int next = (cur + delta + kNumCats) % kNumCats;
    category_ = static_cast<TravelCategory>(next);
    selected_ = 0;
    scroll_top_ = 0;
    user_navigated_ = false;
    status_msg_.clear();
    rebuild_filtered();
    dirty_ = true;
  };

  auto apply_navigation = [&](int next_selected) -> TravelOverlayResult {
    if (count <= 0) {
      return {TravelOverlayAction::None, {}};
    }
    const int prev_selected = selected_;
    const int prev_scroll = scroll_top_;
    const bool prev_nav = user_navigated_;
    const bool had_status = !status_msg_.empty();
    selected_ = next_selected;
    clamp_selection();
    user_navigated_ = true;
    status_msg_.clear();
    if (selected_ == prev_selected && scroll_top_ == prev_scroll &&
        user_navigated_ == prev_nav && !had_status) {
      return {TravelOverlayAction::None, {}};
    }
    dirty_ = true;
    return {TravelOverlayAction::Redraw, {}};
  };

  switch (key) {
    case TravelOverlayKey::Escape:
      close();
      return {TravelOverlayAction::Close, {}};

    case TravelOverlayKey::Up:
      return apply_navigation((selected_ > 0) ? (selected_ - 1) : (count - 1));

    case TravelOverlayKey::Down:
      return apply_navigation((selected_ + 1 < count) ? (selected_ + 1) : 0);

    case TravelOverlayKey::PageUp:
      return apply_navigation(std::max(0, selected_ - kVisibleRows));

    case TravelOverlayKey::PageDown:
      return apply_navigation(std::min(count - 1, selected_ + kVisibleRows));

    case TravelOverlayKey::Home:
      return apply_navigation(0);

    case TravelOverlayKey::End:
      return apply_navigation(count - 1);

    case TravelOverlayKey::Left:
    case TravelOverlayKey::ShiftTab:
      cycle_category(-1);
      return {TravelOverlayAction::Redraw, {}};

    case TravelOverlayKey::Right:
    case TravelOverlayKey::Tab:
      cycle_category(+1);
      return {TravelOverlayAction::Redraw, {}};

    case TravelOverlayKey::ToggleMode:
      run_enter_script_ = !run_enter_script_;
      status_msg_.clear();
      dirty_ = true;
      return {TravelOverlayAction::Redraw, {}};

    case TravelOverlayKey::Backspace:
      if (filter_.empty()) {
        return {TravelOverlayAction::None, {}};
      }
      filter_.pop_back();
      selected_ = 0;
      scroll_top_ = 0;
      user_navigated_ = false;
      status_msg_.clear();
      rebuild_filtered();
      dirty_ = true;
      return {TravelOverlayAction::Redraw, {}};

    case TravelOverlayKey::ClearFilter:
      if (filter_.empty()) {
        return {TravelOverlayAction::None, {}};
      }
      filter_.clear();
      selected_ = 0;
      scroll_top_ = 0;
      user_navigated_ = false;
      status_msg_.clear();
      rebuild_filtered();
      dirty_ = true;
      return {TravelOverlayAction::Redraw, {}};

    case TravelOverlayKey::Char:
      if (filter_.size() >= kMaxFilterLen ||
          !(is_ascii_alnum(ch) || ch == '-' || ch == '_' || ch == ':' ||
            ch == ',' || ch == ' ')) {
        return {TravelOverlayAction::None, {}};
      }
      filter_.push_back(ch);
      selected_ = 0;
      scroll_top_ = 0;
      user_navigated_ = false;
      status_msg_.clear();
      rebuild_filtered();
      dirty_ = true;
      return {TravelOverlayAction::Redraw, {}};

    case TravelOverlayKey::Enter: {
      WarpRequest req{};
      const std::string_view flt = util::trim_ascii(filter_);
      WarpRequest direct{};
      std::string parse_err;
      if (try_direct_jump(flt, direct, &parse_err)) {
        if (!catalog_ || !catalog_->is_valid_scene(direct.scene_id)) {
          status_msg_ = "Scene " + std::to_string(direct.scene_id) +
                        " has no playable map.";
          dirty_ = true;
          return {TravelOverlayAction::Redraw, {}};
        }
        req = direct;
      } else if (!filtered_.empty() && selected_ >= 0 &&
                 selected_ < static_cast<int>(filtered_.size())) {
        const DisplayEntry& e = filtered_[static_cast<std::size_t>(selected_)];
        req.scene_id = e.scene_id;
        req.tile_x = e.tile_x;
        req.tile_y = e.tile_y;
        req.half_h = e.half_h;
        req.has_explicit_pos = false;
      } else {
        status_msg_ = parse_err.empty() ? "No matching destination." : parse_err;
        dirty_ = true;
        return {TravelOverlayAction::Redraw, {}};
      }
      req.run_enter_script = run_enter_script_;
      filter_.clear();
      selected_ = 0;
      scroll_top_ = 0;
      user_navigated_ = false;
      status_msg_.clear();
      rebuild_filtered();
      close();
      return {TravelOverlayAction::Warp, req};
    }

    case TravelOverlayKey::None:
      return {};
  }
  return {};
}

void FastTravelOverlay::fill_rect(int x, int y, int w, int h,
                                  std::uint32_t argb) noexcept {
  if (w <= 0 || h <= 0) {
    return;
  }
  const int x0 = std::max(0, x);
  const int y0 = std::max(0, y);
  const int x1 = std::min(kWidth, x + w);
  const int y1 = std::min(kHeight, y + h);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }
  for (int py = y0; py < y1; ++py) {
    std::uint32_t* row =
        pixels_.data() + static_cast<std::size_t>(py) * kWidth;
    std::fill(row + x0, row + x1, argb);
  }
}

void FastTravelOverlay::draw_rect_outline(int x, int y, int w, int h,
                                          std::uint32_t argb) noexcept {
  if (w <= 0 || h <= 0) {
    return;
  }
  fill_rect(x, y, w, 1, argb);
  fill_rect(x, y + h - 1, w, 1, argb);
  fill_rect(x, y, 1, h, argb);
  fill_rect(x + w - 1, y, 1, h, argb);
}

void FastTravelOverlay::draw_char(int x, int y, char c,
                                  std::uint32_t fg) noexcept {
  const auto uc = static_cast<std::uint8_t>(c);
  const std::uint8_t* glyph = kVgaFont8x16.data() + static_cast<std::size_t>(uc) * 16u;
  for (int gy = 0; gy < 16; ++gy) {
    const int py = y + gy;
    if (py < 0 || py >= kHeight) {
      continue;
    }
    const std::uint8_t bits = glyph[gy];
    if (bits == 0u) {
      continue;
    }
    std::uint32_t* row =
        pixels_.data() + static_cast<std::size_t>(py) * kWidth;
    for (int gx = 0; gx < 8; ++gx) {
      const int px = x + gx;
      if (px >= 0 && px < kWidth && ((bits >> (7 - gx)) & 1u) != 0u) {
        row[px] = fg;
      }
    }
  }
}

void FastTravelOverlay::draw_text(int x, int y, std::string_view text,
                                  std::uint32_t fg, int max_chars) noexcept {
  const int limit = std::min<int>(static_cast<int>(text.size()), max_chars);
  for (int i = 0; i < limit; ++i) {
    draw_char(x + i * 8, y, text[static_cast<std::size_t>(i)], fg);
  }
}

void FastTravelOverlay::render_canvas() {
  std::fill(pixels_.begin(), pixels_.end(), kColBackdrop);

  constexpr int kPanelX = 24;
  constexpr int kPanelY = 14;
  constexpr int kPanelW = 592;
  constexpr int kPanelH = 372;

  fill_rect(kPanelX, kPanelY, kPanelW, kPanelH, kColPanelBg);
  draw_rect_outline(kPanelX, kPanelY, kPanelW, kPanelH, kColBorderOuter);
  draw_rect_outline(kPanelX + 2, kPanelY + 2, kPanelW - 4, kPanelH - 4,
                    kColBorderInner);

  // Header bar
  fill_rect(kPanelX + 3, kPanelY + 3, kPanelW - 6, 26, kColHeaderBg);
  draw_text(kPanelX + 14, kPanelY + 8, "FAST TRAVEL", kColGold, 20);

  char cur_buf[64];
  if (host_status_.in_overworld && host_status_.current_scene > 0u) {
    const FastTravelLandmark* lm =
        FastTravelCatalog::find_landmark_by_scene(host_status_.current_scene);
    if (lm != nullptr) {
      std::snprintf(cur_buf, sizeof(cur_buf), "Now: #%u %s (%u,%u)",
                    host_status_.current_scene, std::string(lm->name).c_str(),
                    host_status_.current_tile_x, host_status_.current_tile_y);
    } else {
      std::snprintf(cur_buf, sizeof(cur_buf), "Now: Scene #%u (%u,%u)",
                    host_status_.current_scene, host_status_.current_tile_x,
                    host_status_.current_tile_y);
    }
    draw_text(kPanelX + 212, kPanelY + 8, cur_buf, kColCyan, 46);
  } else {
    draw_text(kPanelX + 212, kPanelY + 8,
              "Not in overworld (warp will queue)", kColAmber, 46);
  }

  // Category tabs
  constexpr std::array<TravelCategory, 5> kTabs = {
      TravelCategory::All,      TravelCategory::Towns,
      TravelCategory::Dungeons, TravelCategory::Story,
      TravelCategory::AllScenes,
  };
  int tx = kPanelX + 12;
  constexpr int kTabY = kPanelY + 35;
  for (TravelCategory cat : kTabs) {
    const std::string_view label = travel_category_name(cat);
    const int tw = static_cast<int>(label.size()) * 8 + 18;
    const bool active = (cat == category_);
    fill_rect(tx, kTabY, tw, 20, active ? kColTabActiveBg : kColTabInactiveBg);
    draw_rect_outline(tx, kTabY, tw, 20,
                      active ? kColBorderOuter : kColBorderInner);
    draw_text(tx + 9, kTabY + 2, label, active ? kColGold : kColMuted, 20);
    tx += tw + 6;
  }

  // Search / direct warp box
  constexpr int kInputX = kPanelX + 12;
  constexpr int kInputY = kPanelY + 61;
  constexpr int kInputW = kPanelW - 24;
  fill_rect(kInputX, kInputY, kInputW, 22, kColInputBg);
  draw_rect_outline(kInputX, kInputY, kInputW, 22, kColBorderInner);
  draw_text(kInputX + 8, kInputY + 3, "Filter/Jump:", kColMuted, 12);
  const std::string shown_filter = filter_ + "_";
  draw_text(kInputX + 112, kInputY + 3, shown_filter, kColWhite, 30);

  WarpRequest direct{};
  const std::string_view flt = util::trim_ascii(filter_);
  if (try_direct_jump(flt, direct) && catalog_ &&
      catalog_->is_valid_scene(direct.scene_id)) {
    char dbuf[40];
    if (direct.has_explicit_pos) {
      std::snprintf(dbuf, sizeof(dbuf), "-> #%u (%u,%u)", direct.scene_id,
                    direct.tile_x, direct.tile_y);
    } else {
      std::snprintf(dbuf, sizeof(dbuf), "-> Scene #%u", direct.scene_id);
    }
    draw_text(kInputX + 370, kInputY + 3, dbuf, kColGreen, 24);
  } else if (flt.empty()) {
    draw_text(kInputX + 356, kInputY + 3, "name | 1-293 | id:x,y", kColMuted,
              25);
  }

  // Destination list
  constexpr int kListX = kPanelX + 12;
  constexpr int kListY = kPanelY + 90;
  constexpr int kListW = kPanelW - 34;
  constexpr int kRowH = 16;
  const int total = static_cast<int>(filtered_.size());
  if (total == 0) {
    draw_text(kListX + 16, kListY + 24,
              "No matching landmarks. Type a scene ID (1-293) or switch tab.",
              kColMuted, 66);
  } else {
    for (int row = 0; row < kVisibleRows; ++row) {
      const int idx = scroll_top_ + row;
      if (idx >= total) {
        break;
      }
      const DisplayEntry& e = filtered_[static_cast<std::size_t>(idx)];
      const int ry = kListY + row * kRowH;
      const bool sel = (idx == selected_);
      if (sel) {
        fill_rect(kListX, ry, kListW, kRowH, kColSelectBg);
      }
      draw_text(kListX + 4, ry, sel ? ">" : " ", kColGold, 1);

      char id_buf[12];
      std::snprintf(id_buf, sizeof(id_buf), "#%3u", e.scene_id);
      draw_text(kListX + 16, ry, id_buf, sel ? kColGold : kColCyan, 6);
      draw_text(kListX + 64, ry, e.label, sel ? kColWhite : 0xFFD8E0F0u, 36);

      char pos_buf[24];
      std::snprintf(pos_buf, sizeof(pos_buf), "(%2u,%3u)", e.tile_x, e.tile_y);
      draw_text(kListX + 376, ry, pos_buf, sel ? kColWhite : kColMuted, 10);

      if (e.has_enter_script) {
        draw_text(kListX + 464, ry, "[EnterScr]", kColMuted, 10);
      }
    }
  }

  // Scrollbar
  constexpr int kSbX = kListX + kListW + 4;
  constexpr int kSbH = kVisibleRows * kRowH;
  fill_rect(kSbX, kListY, 6, kSbH, kColScrollTrack);
  if (total > kVisibleRows) {
    const int thumb_h = std::max(16, (kSbH * kVisibleRows) / total);
    const int max_top = total - kVisibleRows;
    const int thumb_y = kListY + ((kSbH - thumb_h) * scroll_top_) / max_top;
    fill_rect(kSbX, thumb_y, 6, thumb_h, kColScrollThumb);
  } else {
    fill_rect(kSbX, kListY, 6, kSbH, kColBorderInner);
  }

  // Status / error strip
  constexpr int kStatusY = kPanelY + 318;
  if (!status_msg_.empty()) {
    draw_text(kPanelX + 14, kStatusY, status_msg_, kColRed, 70);
  } else {
    char sbuf[72];
    std::snprintf(sbuf, sizeof(sbuf), "%d destination(s)  |  %u playable scenes",
                  total, catalog_ ? catalog_->playable_scene_count() : 0u);
    draw_text(kPanelX + 14, kStatusY, sbuf, kColMuted, 70);
  }

  // Footer bar
  fill_rect(kPanelX + 3, kPanelY + 338, kPanelW - 6, 31, kColFooterBg);
  draw_rect_outline(kPanelX + 3, kPanelY + 338, kPanelW - 6, 1, kColBorderInner);
  const bool enter_mode = run_enter_script_;
  draw_text(kPanelX + 14, kPanelY + 346,
            enter_mode ? "[Mode: Run EnterScript]" : "[Mode: Safe Explore]",
            enter_mode ? kColAmber : kColGreen, 24);
  draw_text(kPanelX + 212, kPanelY + 346,
            "Enter:Go  F2/C-E:Mode  Tab:Cat  Esc/F8:Close", kColMuted, 46);

  dirty_ = false;
}

const std::vector<std::uint32_t>& FastTravelOverlay::pixels() {
  if (dirty_) {
    render_canvas();
  }
  return pixels_;
}

}  // namespace pal
