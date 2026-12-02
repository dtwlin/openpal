#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pal {

enum class TravelCategory : std::uint8_t {
  All = 0,
  Towns,
  Dungeons,
  Story,
  AllScenes,
};

constexpr std::string_view travel_category_name(TravelCategory cat) noexcept {
  switch (cat) {
    case TravelCategory::All:
      return "All";
    case TravelCategory::Towns:
      return "Towns";
    case TravelCategory::Dungeons:
      return "Dungeons";
    case TravelCategory::Story:
      return "Story";
    case TravelCategory::AllScenes:
      return "All Scenes";
  }
  return "All";
}

struct WarpRequest {
  std::uint16_t scene_id = 0u;  // 1..293 (0 = unset)
  std::uint8_t tile_x = 0u;     // 0..63
  std::uint8_t tile_y = 0u;     // 0..127
  std::uint8_t half_h = 0u;     // 0..1
  std::uint8_t layer = 0u;      // 0..1
  bool has_explicit_pos = false;
  bool run_enter_script = false;

  bool valid() const noexcept {
    return scene_id >= 1u && scene_id <= 293u && tile_x <= 63u &&
           tile_y <= 127u && half_h <= 1u && layer <= 1u;
  }

  bool operator==(const WarpRequest&) const = default;
};

struct FastTravelLandmark {
  std::string_view slug;
  std::string_view name;
  TravelCategory category;
  std::uint16_t scene_id;
  std::uint8_t tile_x;
  std::uint8_t tile_y;
  std::uint8_t half_h;
  std::uint16_t music_id;
};

struct ResolvedSceneSpawn {
  std::uint16_t scene_id = 0u;
  std::uint16_t map_id = 0u;
  std::uint8_t tile_x = 32u;
  std::uint8_t tile_y = 64u;
  std::uint8_t half_h = 0u;
  std::uint16_t music_id = 0u;
  bool has_enter_script = false;
  bool valid = false;
};

// Immutable, thread-safe scene catalog combining curated clean-room landmarks
// with runtime-mined spawn coordinates and music IDs parsed from SSS.MKF.
class FastTravelCatalog {
 public:
  static constexpr std::uint16_t kMaxSceneId = 293u;
  static constexpr std::uint8_t kSafeMinTileX = 5u;
  static constexpr std::uint8_t kSafeMaxTileX = 58u;
  static constexpr std::uint8_t kSafeMinTileY = 7u;
  static constexpr std::uint8_t kSafeMaxTileY = 122u;

  FastTravelCatalog();

  // Returns the curated DOS PAL landmark table (clean-room English/Pinyin).
  static std::span<const FastTravelLandmark> curated_landmarks() noexcept;

  // Looks up a curated landmark by slug (case-insensitive; `-`/`_`/spaces
  // normalized) or returns nullptr.
  static const FastTravelLandmark* find_landmark_by_slug(
      std::string_view slug) noexcept;

  // Looks up the first curated landmark matching `scene_id` or returns nullptr.
  static const FastTravelLandmark* find_landmark_by_scene(
      std::uint16_t scene_id) noexcept;

  // Builds an immutable catalog from raw SSS.MKF bytes (chunks 0, 1, 4).
  // Falls back cleanly to the curated landmark set if `sss_bytes` is empty or
  // malformed (e.g., synthetic tests without SSS.MKF).
  static std::shared_ptr<const FastTravelCatalog> build_from_sss(
      std::span<const std::uint8_t> sss_bytes);

  // Parses `<slug|scene_id>[:x,y[,h]]` into `out`. Returns false and populates
  // `out_error` on invalid destination or out-of-range coordinates.
  static bool parse_warp_spec(std::string_view spec, WarpRequest& out,
                              std::string* out_error = nullptr);

  // Converts isometric tile `(tile_x, tile_y, half_h)` to PAL world pixels
  // `(px, py)` clamped inside `[160..1856] x [112..1952]` while preserving
  // PAL's isometric half-tile parity `((px/16)&1) == ((py/8)&1) == half_h` so
  // PAL_LoadResources keeps viewport and party screen offsets (160, 112) valid.
  static void tile_to_safe_world_pixels(std::uint8_t tile_x,
                                        std::uint8_t tile_y,
                                        std::uint8_t half_h,
                                        std::uint16_t& out_px,
                                        std::uint16_t& out_py) noexcept;

  // Converts PAL world pixels `(px, py)` to isometric `(tile_x, tile_y, half_h)`.
  static void world_pixels_to_tile(std::uint16_t px, std::uint16_t py,
                                   std::uint8_t& out_x, std::uint8_t& out_y,
                                   std::uint8_t& out_h) noexcept;

  bool has_sss_data() const noexcept { return has_sss_data_; }
  std::uint16_t playable_scene_count() const noexcept {
    return playable_scene_count_;
  }
  bool is_valid_scene(std::uint16_t scene_id) const noexcept;
  ResolvedSceneSpawn resolve_scene(std::uint16_t scene_id) const noexcept;
  const std::vector<ResolvedSceneSpawn>& all_playable_scenes() const noexcept {
    return playable_scenes_;
  }

 private:
  bool has_sss_data_ = false;
  std::uint16_t playable_scene_count_ = 0u;
  // Indexed by scene_id (1..kMaxSceneId); slot 0 unused.
  std::vector<ResolvedSceneSpawn> by_scene_;
  std::vector<ResolvedSceneSpawn> playable_scenes_;
};

}  // namespace pal
