#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include "dos/mouse.h"
#include "fast_travel.h"
#include "upscale_types.h"

namespace pal {

struct HostStatus {
  UpscaleMode mode = UpscaleMode::Sharp4x;
  int speed_multiplier = 1;
  bool exited = false;
  int active_w = 320;
  int active_h = 200;
  std::uint16_t current_scene = 0u;
  std::uint8_t current_tile_x = 0u;
  std::uint8_t current_tile_y = 0u;
  bool in_overworld = false;
  bool warp_pending = false;
  std::uint32_t warp_completed_gen = 0u;

  bool operator==(const HostStatus&) const = default;
};

enum class HostCmdType : std::uint8_t {
  KeyScancode,   // a = 7-bit XT Set 1 scancode, b = pressed (1/0)
  ReleaseAllKeys,
  MousePos,      // a, b = logical 320x200 screen coords
  MouseButton,   // a = button index, b = pressed
  SetTurbo,      // a = held
  CycleSpeed,    // F4
  MarkAllDirty,
  CycleScale,    // F5
  SetScale,      // a = UpscaleMode
  SetDrainAudio, // a = discard audio on emulation thread (no audio device)
  SetPaused,     // a = paused (1/0)
  RequestWarp,   // warp = target scene/position
  Quit,
};

struct HostCmd {
  HostCmdType type = HostCmdType::Quit;
  int a = 0;
  int b = 0;
  WarpRequest warp{};

  static HostCmd key_scancode(std::uint8_t scancode_7bit, bool pressed) {
    return {HostCmdType::KeyScancode, static_cast<int>(scancode_7bit & 0x7Fu),
            pressed ? 1 : 0, {}};
  }
  static HostCmd mouse_pos(int sx, int sy) {
    return {HostCmdType::MousePos, sx, sy, {}};
  }
  static HostCmd mouse_button(int button, bool pressed) {
    return {HostCmdType::MouseButton, button, pressed ? 1 : 0, {}};
  }
  static HostCmd set_turbo(bool held) {
    return {HostCmdType::SetTurbo, held ? 1 : 0, 0, {}};
  }
  static HostCmd simple(HostCmdType type) { return {type, 0, 0, {}}; }
  static HostCmd set_scale(UpscaleMode mode) {
    return {HostCmdType::SetScale, static_cast<int>(mode), 0, {}};
  }
  static HostCmd set_drain_audio(bool drain) {
    return {HostCmdType::SetDrainAudio, drain ? 1 : 0, 0, {}};
  }
  static HostCmd set_paused(bool paused) {
    return {HostCmdType::SetPaused, paused ? 1 : 0, 0, {}};
  }
  static HostCmd request_warp(const WarpRequest& req) {
    return {HostCmdType::RequestWarp, 0, 0, req};
  }
};

struct HostEvent {
  enum class Type : std::uint8_t { Warp, Cursor };
  Type type = Type::Warp;
  int x = 0;  // Mode 13h screen X (0..319)
  int y = 0;  // Mode 13h screen Y (0..199)
  DosCursorShape shape{};
  bool visible = false;
};

template <typename T>
class HostQueue {
 public:
  void push(T item) {
    std::lock_guard<std::mutex> lock(mu_);
    pending_.push_back(std::move(item));
    has_items_.store(true, std::memory_order_release);
  }

  void drain(std::vector<T>& out) {
    out.clear();
    if (!has_items_.load(std::memory_order_acquire)) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    out.swap(pending_);
    has_items_.store(false, std::memory_order_release);
  }

 private:
  std::mutex mu_;
  std::vector<T> pending_;
  std::atomic<bool> has_items_{false};
};

using HostCommandQueue = HostQueue<HostCmd>;
using HostEventQueue = HostQueue<HostEvent>;

}  // namespace pal
