#include "fast_travel.h"

#include <algorithm>
#include <array>

#include "util/byte_util.h"
#include "util/string_util.h"

namespace pal {
namespace {

constexpr std::uint16_t kOpEnd = 0x0000u;
constexpr std::uint16_t kOpPlayMusic = 0x0043u;
constexpr std::uint16_t kOpSetPartyPos = 0x0046u;
constexpr std::uint16_t kOpChangeScene = 0x0059u;

constexpr std::uint16_t kMinSafePx = 160u;
constexpr std::uint16_t kMaxSafePx = 1856u;  // 0x6A0 + 160
constexpr std::uint16_t kMinSafePy = 112u;
constexpr std::uint16_t kMaxSafePy = 1952u;  // 0x730 + 112

// Curated clean-room DOS PAL landmarks with verified walkable coordinates.
constexpr std::array<FastTravelLandmark, 32> kCuratedLandmarks = {{
    // Towns & Villages
    {"yuhang-inn", "Yuhang Inn", TravelCategory::Towns, 1u, 41u, 18u, 0u, 31u},
    {"yuhang", "Yuhang Village", TravelCategory::Towns, 4u, 39u, 98u, 0u, 49u},
    {"fairy-island", "Fairy Island", TravelCategory::Towns, 16u, 56u, 60u, 0u, 31u},
    {"shuiyue", "Shuiyue Palace", TravelCategory::Towns, 20u, 15u, 93u, 1u, 12u},
    {"suzhou", "Suzhou City", TravelCategory::Towns, 23u, 36u, 52u, 0u, 50u},
    {"lin-manor", "Lin Family Manor", TravelCategory::Towns, 34u, 38u, 77u, 1u, 74u},
    {"white-river", "White River Village", TravelCategory::Towns, 53u, 40u, 55u, 0u, 55u},
    {"blackwater", "Blackwater Town", TravelCategory::Towns, 60u, 42u, 95u, 1u, 78u},
    {"yangzhou", "Yangzhou City", TravelCategory::Towns, 79u, 13u, 91u, 0u, 54u},
    {"shangshu", "Shangshu Manor", TravelCategory::Towns, 100u, 13u, 21u, 0u, 53u},
    {"capital", "Jingcheng (Capital)", TravelCategory::Towns, 121u, 17u, 32u, 1u, 32u},
    {"saint-aunt", "Saint Aunt's House", TravelCategory::Towns, 173u, 22u, 34u, 1u, 24u},
    {"peach-blossom", "Peach Blossom Village", TravelCategory::Towns, 175u, 44u, 103u, 1u, 56u},
    {"dali", "Dali City", TravelCategory::Towns, 211u, 38u, 50u, 0u, 55u},

    // Dungeons & Wilds
    {"shili-slope", "Shili Slope", TravelCategory::Dungeons, 11u, 14u, 31u, 1u, 36u},
    {"hidden-lotus", "Hidden Lotus Cave", TravelCategory::Dungeons, 41u, 25u, 43u, 0u, 78u},
    {"jade-forest", "White River Path", TravelCategory::Dungeons, 52u, 13u, 79u, 0u, 12u},
    {"blood-pool", "Blood Pool", TravelCategory::Dungeons, 59u, 54u, 112u, 1u, 83u},
    {"general-tomb", "General's Tomb", TravelCategory::Dungeons, 67u, 25u, 106u, 1u, 19u},
    {"toad-mountain", "Toad Mountain", TravelCategory::Dungeons, 101u, 56u, 109u, 0u, 35u},
    {"spider-forest", "Spider Forest", TravelCategory::Dungeons, 139u, 15u, 113u, 0u, 36u},
    {"shushan", "Shushan", TravelCategory::Dungeons, 145u, 14u, 72u, 1u, 81u},
    {"lock-demon-tower", "Lock Demon Tower", TravelCategory::Dungeons, 147u, 47u, 72u, 1u, 80u},
    {"dragon-pillars", "Tower Bottom (7 Pillars)", TravelCategory::Dungeons, 144u, 37u, 17u, 0u, 36u},
    {"misty-forest", "Misty Forest", TravelCategory::Dungeons, 178u, 52u, 106u, 0u, 70u},
    {"fire-qilin", "Fire Qilin Cave", TravelCategory::Dungeons, 200u, 54u, 81u, 0u, 83u},
    {"trial-cave", "Five-Spirit Trial Cave", TravelCategory::Dungeons, 213u, 45u, 19u, 1u, 16u},

    // Story & Endgame
    {"nuwa-shrine", "Nuwa Shrine", TravelCategory::Story, 265u, 35u, 48u, 0u, 21u},
    {"nanzhao-past", "Nanzhao (10 Years Ago)", TravelCategory::Story, 228u, 17u, 51u, 1u, 16u},
    {"underwater-palace", "Underwater Palace", TravelCategory::Story, 231u, 10u, 23u, 0u, 82u},
    {"nanzhao-palace", "Nanzhao Royal Palace", TravelCategory::Story, 278u, 43u, 70u, 0u, 32u},
    {"water-demon", "Final Altar (Water Demon)", TravelCategory::Story, 281u, 37u, 83u, 0u, 34u},
}};

constexpr char normalize_slug_char(char c) noexcept {
  if (c == '_' || c == ' ') {
    return '-';
  }
  if (c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
}

constexpr bool slug_equals_normalized(std::string_view canonical_slug,
                                      std::string_view raw) noexcept {
  if (canonical_slug.size() != raw.size()) {
    return false;
  }
  for (std::size_t i = 0u; i < raw.size(); ++i) {
    if (canonical_slug[i] != normalize_slug_char(raw[i])) {
      return false;
    }
  }
  return true;
}

bool extract_mkf_chunk(std::span<const std::uint8_t> mkf, std::size_t index,
                       std::span<const std::uint8_t>& out) noexcept {
  const std::size_t hdr_need = (index + 2u) * 4u;
  if (mkf.size() < hdr_need) {
    return false;
  }
  const std::uint32_t table0 = util::read_le32(mkf.data());
  if (table0 < hdr_need || table0 > mkf.size()) {
    return false;
  }
  const std::uint32_t begin = util::read_le32(mkf.data() + index * 4u);
  const std::uint32_t end = util::read_le32(mkf.data() + (index + 1u) * 4u);
  if (begin < table0 || begin > end || end > mkf.size()) {
    return false;
  }
  out = mkf.subspan(begin, end - begin);
  return true;
}

}  // namespace

FastTravelCatalog::FastTravelCatalog()
    : by_scene_(static_cast<std::size_t>(kMaxSceneId) + 1u) {
  // Seed curated landmarks so catalog lookups work even without SSS.MKF.
  for (const FastTravelLandmark& lm : kCuratedLandmarks) {
    if (lm.scene_id >= 1u && lm.scene_id <= kMaxSceneId) {
      ResolvedSceneSpawn sp{};
      sp.scene_id = lm.scene_id;
      sp.map_id = 1u;
      sp.tile_x = lm.tile_x;
      sp.tile_y = lm.tile_y;
      sp.half_h = lm.half_h;
      sp.music_id = lm.music_id;
      sp.valid = true;
      by_scene_[lm.scene_id] = sp;
    }
  }
  for (std::uint16_t sc = 1u; sc <= kMaxSceneId; ++sc) {
    if (by_scene_[sc].valid) {
      playable_scenes_.push_back(by_scene_[sc]);
    }
  }
  playable_scene_count_ = static_cast<std::uint16_t>(playable_scenes_.size());
}

std::span<const FastTravelLandmark>
FastTravelCatalog::curated_landmarks() noexcept {
  return kCuratedLandmarks;
}

const FastTravelLandmark* FastTravelCatalog::find_landmark_by_slug(
    std::string_view slug) noexcept {
  if (slug.empty()) {
    return nullptr;
  }
  for (const FastTravelLandmark& lm : kCuratedLandmarks) {
    if (slug_equals_normalized(lm.slug, slug)) {
      return &lm;
    }
  }
  return nullptr;
}

const FastTravelLandmark* FastTravelCatalog::find_landmark_by_scene(
    std::uint16_t scene_id) noexcept {
  for (const FastTravelLandmark& lm : kCuratedLandmarks) {
    if (lm.scene_id == scene_id) {
      return &lm;
    }
  }
  return nullptr;
}

void FastTravelCatalog::tile_to_safe_world_pixels(
    std::uint8_t tile_x, std::uint8_t tile_y, std::uint8_t half_h,
    std::uint16_t& out_px, std::uint16_t& out_py) noexcept {
  const std::uint32_t h = (half_h != 0u) ? 1u : 0u;
  const std::uint32_t min_px = kMinSafePx + 16u * h;
  const std::uint32_t max_px = kMaxSafePx - 16u * h;
  const std::uint32_t min_py = kMinSafePy + 8u * h;
  const std::uint32_t max_py = kMaxSafePy - 8u * h;
  const std::uint32_t raw_px =
      (static_cast<std::uint32_t>(tile_x) * 2u + h) * 16u;
  const std::uint32_t raw_py =
      (static_cast<std::uint32_t>(tile_y) * 2u + h) * 8u;
  out_px = static_cast<std::uint16_t>(
      std::clamp<std::uint32_t>(raw_px, min_px, max_px));
  out_py = static_cast<std::uint16_t>(
      std::clamp<std::uint32_t>(raw_py, min_py, max_py));
}

void FastTravelCatalog::world_pixels_to_tile(std::uint16_t px, std::uint16_t py,
                                             std::uint8_t& out_x,
                                             std::uint8_t& out_y,
                                             std::uint8_t& out_h) noexcept {
  const std::uint32_t col = static_cast<std::uint32_t>(px) / 16u;
  const std::uint32_t row = static_cast<std::uint32_t>(py) / 8u;
  const std::uint32_t h = col & 1u;
  const std::uint32_t tx = (col >= h) ? ((col - h) / 2u) : 0u;
  const std::uint32_t ty = (row >= h) ? ((row - h) / 2u) : 0u;
  out_x = static_cast<std::uint8_t>(std::min<std::uint32_t>(tx, 63u));
  out_y = static_cast<std::uint8_t>(std::min<std::uint32_t>(ty, 127u));
  out_h = static_cast<std::uint8_t>(h);
}

bool FastTravelCatalog::parse_warp_spec(std::string_view spec, WarpRequest& out,
                                        std::string* out_error) {
  WarpRequest parsed{};
  const std::string_view trimmed = util::trim_ascii(spec);
  if (trimmed.empty()) {
    if (out_error != nullptr) {
      *out_error = "Warp destination cannot be empty.";
    }
    return false;
  }

  std::string_view dest_part = trimmed;
  std::string_view coord_part;
  const std::size_t colon = trimmed.find(':');
  if (colon != std::string_view::npos) {
    dest_part = util::trim_ascii(trimmed.substr(0u, colon));
    coord_part = util::trim_ascii(trimmed.substr(colon + 1u));
    if (dest_part.empty() || coord_part.empty()) {
      if (out_error != nullptr) {
        *out_error = "Invalid warp syntax (expected <place|scene>[:x,y[,h]]).";
      }
      return false;
    }
  }

  int parsed_scene = 0;
  if (util::parse_int_strict(dest_part, 1, static_cast<int>(kMaxSceneId),
                             parsed_scene)) {
    parsed.scene_id = static_cast<std::uint16_t>(parsed_scene);
  } else if (const FastTravelLandmark* lm = find_landmark_by_slug(dest_part)) {
    parsed.scene_id = lm->scene_id;
  } else {
    if (out_error != nullptr) {
      *out_error = "Unknown warp destination '" + std::string(dest_part) +
                   "' (expected landmark slug or scene ID 1..293).";
    }
    return false;
  }

  if (!coord_part.empty()) {
    const std::size_t c1 = coord_part.find(',');
    if (c1 == std::string_view::npos) {
      if (out_error != nullptr) {
        *out_error = "Invalid warp coordinates (expected x,y or x,y,h).";
      }
      return false;
    }
    const std::string_view x_sv = util::trim_ascii(coord_part.substr(0u, c1));
    const std::string_view rest = coord_part.substr(c1 + 1u);
    const std::size_t c2 = rest.find(',');
    const std::string_view y_sv =
        util::trim_ascii(c2 == std::string_view::npos ? rest : rest.substr(0u, c2));
    const std::string_view h_sv =
        (c2 == std::string_view::npos) ? std::string_view{}
                                       : util::trim_ascii(rest.substr(c2 + 1u));
    if (c2 != std::string_view::npos && h_sv.find(',') != std::string_view::npos) {
      if (out_error != nullptr) {
        *out_error = "Too many warp coordinate components (expected x,y[,h]).";
      }
      return false;
    }
    int tx = 0;
    int ty = 0;
    int th = 0;
    if (!util::parse_int_strict(x_sv, 0, 63, tx) ||
        !util::parse_int_strict(y_sv, 0, 127, ty) ||
        (c2 != std::string_view::npos &&
         !util::parse_int_strict(h_sv, 0, 1, th))) {
      if (out_error != nullptr) {
        *out_error =
            "Warp coordinates out of range (expected x in 0..63, y in 0..127, h in 0..1).";
      }
      return false;
    }
    parsed.tile_x = static_cast<std::uint8_t>(tx);
    parsed.tile_y = static_cast<std::uint8_t>(ty);
    parsed.half_h = static_cast<std::uint8_t>(th);
    parsed.has_explicit_pos = true;
  }
  out = parsed;
  return true;
}

std::shared_ptr<const FastTravelCatalog> FastTravelCatalog::build_from_sss(
    std::span<const std::uint8_t> sss_bytes) {
  auto cat = std::make_shared<FastTravelCatalog>();
  std::span<const std::uint8_t> ev_chunk;
  std::span<const std::uint8_t> sc_chunk;
  std::span<const std::uint8_t> scr_chunk;
  if (!extract_mkf_chunk(sss_bytes, 0u, ev_chunk) ||
      !extract_mkf_chunk(sss_bytes, 1u, sc_chunk) ||
      !extract_mkf_chunk(sss_bytes, 4u, scr_chunk)) {
    return cat;
  }
  const std::size_t sc_total = sc_chunk.size() / 8u;
  const std::size_t ev_total = ev_chunk.size() / 32u;
  const std::size_t scr_total = scr_chunk.size() / 8u;
  if (sc_total < 2u || scr_total == 0u) {
    return cat;
  }

  // Last entry in rgScene is the end-sentinel for event-object range sizing, so
  // strictly keep scene_id in [1, min(kMaxSceneId, sc_total - 1)] with wMapNum > 0.
  const std::uint16_t max_sc = static_cast<std::uint16_t>(
      std::min<std::size_t>(kMaxSceneId, sc_total - 1u));

  cat->has_sss_data_ = true;
  cat->by_scene_.assign(static_cast<std::size_t>(kMaxSceneId) + 1u,
                        ResolvedSceneSpawn{});
  cat->playable_scenes_.clear();

  struct MinedInfo {
    bool has_spawn = false;
    std::uint8_t tx = 32u;
    std::uint8_t ty = 64u;
    std::uint8_t h = 0u;
    std::uint16_t music_id = 0u;
  };
  std::vector<MinedInfo> mined(static_cast<std::size_t>(max_sc) + 1u);

  // Tier 2a: Mine EnterScript for 0x0046 (SetPartyPos) and 0x0043 (PlayMusic).
  for (std::uint16_t sc = 1u; sc <= max_sc; ++sc) {
    const std::size_t off = static_cast<std::size_t>(sc - 1u) * 8u;
    const std::uint16_t w_map = util::read_le16(sc_chunk.data() + off + 0u);
    const std::uint16_t w_enter = util::read_le16(sc_chunk.data() + off + 2u);
    if (w_map == 0u) {
      continue;
    }
    ResolvedSceneSpawn& dst = cat->by_scene_[sc];
    dst.scene_id = sc;
    dst.map_id = w_map;
    dst.has_enter_script = (w_enter != 0u);
    dst.valid = true;

    if (w_enter > 0u && static_cast<std::size_t>(w_enter) < scr_total) {
      for (std::size_t step = 0u;
           step < 24u && static_cast<std::size_t>(w_enter) + step < scr_total;
           ++step) {
        const std::uint8_t* p =
            scr_chunk.data() + (static_cast<std::size_t>(w_enter) + step) * 8u;
        const std::uint16_t op = util::read_le16(p + 0u);
        const std::uint16_t p1 = util::read_le16(p + 2u);
        const std::uint16_t p2 = util::read_le16(p + 4u);
        const std::uint16_t p3 = util::read_le16(p + 6u);
        if (op == kOpEnd) {
          break;
        }
        if (op == kOpPlayMusic && mined[sc].music_id == 0u && p1 > 0u) {
          mined[sc].music_id = p1;
        }
        if (op == kOpSetPartyPos && !mined[sc].has_spawn && p1 <= 63u &&
            p2 <= 127u && p3 <= 1u) {
          mined[sc].has_spawn = true;
          mined[sc].tx = static_cast<std::uint8_t>(p1);
          mined[sc].ty = static_cast<std::uint8_t>(p2);
          mined[sc].h = static_cast<std::uint8_t>(p3);
        }
      }
    }
  }

  // Tier 2b: Scan chunk 4 for 0x0059 (ChangeScene) paired with nearby 0x0046.
  for (std::size_t idx = 0u; idx < scr_total; ++idx) {
    const std::uint8_t* p = scr_chunk.data() + idx * 8u;
    const std::uint16_t op = util::read_le16(p + 0u);
    const std::uint16_t target_sc = util::read_le16(p + 2u);
    if (op != kOpChangeScene || target_sc < 1u || target_sc > max_sc ||
        !cat->by_scene_[target_sc].valid || mined[target_sc].has_spawn) {
      continue;
    }
    auto try_at = [&](std::size_t pos, bool allow_music) -> int {
      const std::uint8_t* q = scr_chunk.data() + pos * 8u;
      const std::uint16_t o2 = util::read_le16(q + 0u);
      if (o2 == kOpEnd || o2 == kOpChangeScene) {
        return -1;
      }
      if (allow_music && o2 == kOpPlayMusic &&
          mined[target_sc].music_id == 0u) {
        const std::uint16_t mus = util::read_le16(q + 2u);
        if (mus > 0u) {
          mined[target_sc].music_id = mus;
        }
        return 0;
      }
      if (o2 == kOpSetPartyPos && !mined[target_sc].has_spawn) {
        const std::uint16_t a1 = util::read_le16(q + 2u);
        const std::uint16_t a2 = util::read_le16(q + 4u);
        const std::uint16_t a3 = util::read_le16(q + 6u);
        if (a1 <= 63u && a2 <= 127u && a3 <= 1u) {
          mined[target_sc].has_spawn = true;
          mined[target_sc].tx = static_cast<std::uint8_t>(a1);
          mined[target_sc].ty = static_cast<std::uint8_t>(a2);
          mined[target_sc].h = static_cast<std::uint8_t>(a3);
          return 1;
        }
      }
      return 0;
    };

    bool found = false;
    for (std::size_t d = 1u; d <= 8u && idx + d < scr_total; ++d) {
      const int r = try_at(idx + d, /*allow_music=*/true);
      if (r < 0) {
        break;
      }
      if (r > 0) {
        found = true;
      }
    }
    if (!found) {
      for (std::size_t d = 1u; d <= 4u && d <= idx; ++d) {
        const int r = try_at(idx - d, /*allow_music=*/false);
        if (r != 0) {
          break;
        }
      }
    }
  }

  // Merge Tier 1 (curated), Tier 2 (script-mined), and Tier 3 (event object).
  for (std::uint16_t sc = 1u; sc <= max_sc; ++sc) {
    ResolvedSceneSpawn& dst = cat->by_scene_[sc];
    if (!dst.valid) {
      continue;
    }
    if (const FastTravelLandmark* lm = find_landmark_by_scene(sc)) {
      dst.tile_x = lm->tile_x;
      dst.tile_y = lm->tile_y;
      dst.half_h = lm->half_h;
      dst.music_id = (lm->music_id != 0u) ? lm->music_id : mined[sc].music_id;
    } else if (mined[sc].has_spawn) {
      const std::uint8_t h = (mined[sc].h != 0u) ? 1u : 0u;
      dst.tile_x = std::clamp<std::uint8_t>(
          mined[sc].tx, kSafeMinTileX,
          static_cast<std::uint8_t>(kSafeMaxTileX - h));
      dst.tile_y = std::clamp<std::uint8_t>(
          mined[sc].ty, kSafeMinTileY,
          static_cast<std::uint8_t>(kSafeMaxTileY - h));
      dst.half_h = h;
      dst.music_id = mined[sc].music_id;
    } else {
      // Tier 3: First valid event object position in this scene's slice.
      const std::size_t off = static_cast<std::size_t>(sc - 1u) * 8u;
      const std::size_t ev_begin = util::read_le16(sc_chunk.data() + off + 6u);
      const std::size_t ev_end =
          std::min<std::size_t>(ev_total,
                                util::read_le16(sc_chunk.data() + off + 8u + 6u));
      bool picked = false;
      for (std::size_t ei = ev_begin; ei < ev_end; ++ei) {
        const std::uint8_t* ep = ev_chunk.data() + ei * 32u;
        const std::uint16_t ex = util::read_le16(ep + 2u);
        const std::uint16_t ey = util::read_le16(ep + 4u);
        if (ex > 0u && ex < 2048u && ey > 0u && ey < 2048u) {
          std::uint8_t tx = 32u;
          std::uint8_t ty = 64u;
          std::uint8_t th = 0u;
          world_pixels_to_tile(ex, ey, tx, ty, th);
          const std::uint8_t h = (th != 0u) ? 1u : 0u;
          dst.tile_x = std::clamp<std::uint8_t>(
              tx, kSafeMinTileX, static_cast<std::uint8_t>(kSafeMaxTileX - h));
          dst.tile_y = std::clamp<std::uint8_t>(
              ty, kSafeMinTileY, static_cast<std::uint8_t>(kSafeMaxTileY - h));
          dst.half_h = h;
          picked = true;
          break;
        }
      }
      if (!picked) {
        dst.tile_x = 32u;
        dst.tile_y = 64u;
        dst.half_h = 0u;
      }
      dst.music_id = mined[sc].music_id;
    }
    cat->playable_scenes_.push_back(dst);
  }

  cat->playable_scene_count_ =
      static_cast<std::uint16_t>(cat->playable_scenes_.size());
  return cat;
}

bool FastTravelCatalog::is_valid_scene(std::uint16_t scene_id) const noexcept {
  return scene_id >= 1u && scene_id <= kMaxSceneId &&
         scene_id < by_scene_.size() && by_scene_[scene_id].valid;
}

ResolvedSceneSpawn FastTravelCatalog::resolve_scene(
    std::uint16_t scene_id) const noexcept {
  if (!is_valid_scene(scene_id)) {
    return ResolvedSceneSpawn{};
  }
  return by_scene_[scene_id];
}

}  // namespace pal
