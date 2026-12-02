#include "host_keymap.h"
#include "sdl_host.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <string>
#include <type_traits>

#include "gpu/gl_renderer.h"
#include "util/string_util.h"

namespace pal {

static_assert(std::is_same_v<SDL_Keycode, std::int32_t>,
              "SDL_Keycode must match std::int32_t");

std::uint8_t sdlk_to_xt_scancode(std::int32_t sym, bool wasd_movement,
                                 std::uint16_t mod) noexcept {
  if (wasd_movement && (mod & (KMOD_CTRL | KMOD_ALT)) == 0) {
    if (sym == SDLK_w) return 0x48u;
    if (sym == SDLK_a) return 0x4Bu;
    if (sym == SDLK_s) return 0x50u;
    if (sym == SDLK_d) return 0x4Du;
  }
  switch (sym) {
    case SDLK_ESCAPE: return 0x01u;
    case SDLK_1: return 0x02u;
    case SDLK_2: return 0x03u;
    case SDLK_3: return 0x04u;
    case SDLK_4: return 0x05u;
    case SDLK_5: return 0x06u;
    case SDLK_6: return 0x07u;
    case SDLK_7: return 0x08u;
    case SDLK_8: return 0x09u;
    case SDLK_9: return 0x0Au;
    case SDLK_0: return 0x0Bu;
    case SDLK_MINUS: return 0x0Cu;
    case SDLK_EQUALS: return 0x0Du;
    case SDLK_BACKSPACE: return 0x0Eu;
    case SDLK_q: return 0x10u;
    case SDLK_w: return 0x11u;
    case SDLK_e: return 0x12u;
    case SDLK_r: return 0x13u;
    case SDLK_t: return 0x14u;
    case SDLK_y: return 0x15u;
    case SDLK_u: return 0x16u;
    case SDLK_i: return 0x17u;
    case SDLK_o: return 0x18u;
    case SDLK_p: return 0x19u;
    case SDLK_LEFTBRACKET: return 0x1Au;
    case SDLK_RIGHTBRACKET: return 0x1Bu;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return 0x1Cu;
    case SDLK_LCTRL:
    case SDLK_RCTRL: return 0x1Du;
    case SDLK_a: return 0x1Eu;
    case SDLK_s: return 0x1Fu;
    case SDLK_d: return 0x20u;
    case SDLK_f: return 0x21u;
    case SDLK_g: return 0x22u;
    case SDLK_h: return 0x23u;
    case SDLK_j: return 0x24u;
    case SDLK_k: return 0x25u;
    case SDLK_l: return 0x26u;
    case SDLK_SEMICOLON: return 0x27u;
    case SDLK_QUOTE: return 0x28u;
    case SDLK_BACKQUOTE: return 0x29u;
    case SDLK_LSHIFT: return 0x2Au;
    case SDLK_BACKSLASH: return 0x2Bu;
    case SDLK_z: return 0x2Cu;
    case SDLK_x: return 0x2Du;
    case SDLK_c: return 0x2Eu;
    case SDLK_v: return 0x2Fu;
    case SDLK_b: return 0x30u;
    case SDLK_n: return 0x31u;
    case SDLK_m: return 0x32u;
    case SDLK_COMMA: return 0x33u;
    case SDLK_PERIOD: return 0x34u;
    case SDLK_SLASH: return 0x35u;
    case SDLK_RSHIFT: return 0x36u;
    case SDLK_LALT:
    case SDLK_RALT: return 0x38u;
    case SDLK_SPACE: return 0x39u;
    case SDLK_F1: return 0x3Bu;
    case SDLK_F2: return 0x3Cu;
    case SDLK_F3: return 0x3Du;
    case SDLK_F6: return 0x40u;
    case SDLK_F8: return 0x42u;
    case SDLK_F9: return 0x43u;
    case SDLK_F10: return 0x44u;
    case SDLK_HOME:
    case SDLK_KP_7: return 0x47u;
    case SDLK_UP:
    case SDLK_KP_8: return 0x48u;
    case SDLK_PAGEUP:
    case SDLK_KP_9: return 0x49u;
    case SDLK_LEFT:
    case SDLK_KP_4: return 0x4Bu;
    case SDLK_RIGHT:
    case SDLK_KP_6: return 0x4Du;
    case SDLK_END:
    case SDLK_KP_1: return 0x4Fu;
    case SDLK_DOWN:
    case SDLK_KP_2: return 0x50u;
    case SDLK_PAGEDOWN:
    case SDLK_KP_3: return 0x51u;
    default: return 0x00u;
  }
}

std::uint8_t headless_key_name_to_scancode(std::string_view raw) {
  const std::string k = util::ascii_lower(raw);
  if (k == "enter" || k == "return") return 0x1Cu;
  if (k == "esc" || k == "escape") return 0x01u;
  if (k == "space") return 0x39u;
  if (k == "up") return 0x48u;
  if (k == "down") return 0x50u;
  if (k == "left") return 0x4Bu;
  if (k == "right") return 0x4Du;
  if (k == "pgup") return 0x49u;
  if (k == "pgdn") return 0x51u;
  if (k == "home") return 0x47u;
  if (k == "end") return 0x4Fu;
  if (k == "lshift" || k == "shift") return 0x2Au;
  if (k == "rshift") return 0x36u;
  if (k == "ctrl") return 0x1Du;
  if (k == "alt") return 0x38u;
  if (k == "backspace") return 0x0Eu;
  if (k.size() == 1u) {
    return sdlk_to_xt_scancode(
        static_cast<std::int32_t>(static_cast<unsigned char>(k[0])), false, 0u);
  }
  return 0x00u;
}

void SdlHost::open_first_gamepad() {
  if (gamepad_ != nullptr ||
      (sdl_init_subsystems_ & SDL_INIT_GAMECONTROLLER) == 0u) {
    return;
  }
  const int n = SDL_NumJoysticks();
  for (int i = 0; i < n; ++i) {
    if (SDL_IsGameController(i)) {
      gamepad_ = SDL_GameControllerOpen(i);
      if (gamepad_ != nullptr) {
        break;
      }
    }
  }
}

void SdlHost::close_gamepad() {
  if (gamepad_ != nullptr) {
    SDL_GameControllerClose(gamepad_);
    gamepad_ = nullptr;
  }
  gamepad_axis_dirs_.fill(false);
  gamepad_dpad_dirs_.fill(false);
  for (int d = 0; d < 4; ++d) {
    set_gamepad_dir(d, false);
  }
  for (std::size_t sc = 1u; sc < gamepad_held_scancodes_.size(); ++sc) {
    if (gamepad_held_scancodes_[sc]) {
      gamepad_held_scancodes_[sc] = false;
      send(HostCmd::key_scancode(static_cast<std::uint8_t>(sc), false));
    }
  }
}

void SdlHost::drain_host_events() {
  event_queue_.drain(host_events_);
  bool cursor_changed = false;
  for (const HostEvent& ev : host_events_) {
    if (ev.type == HostEvent::Type::Warp) {
      warp_host_mouse(ev.x, ev.y);
    } else {
      cached_cursor_shape_ = ev.shape;
      cached_cursor_visible_ = ev.visible;
      cursor_changed = true;
    }
  }
  if (cursor_changed) {
    rebuild_hardware_cursor();
  }
}

void SdlHost::toggle_travel_overlay() {
  if (travel_overlay_.visible()) {
    close_travel_overlay(/*unpause=*/true);
    return;
  }
  if (!emu_thread_.running()) {
    view_status_ = session_.status();
  }
  pressed_xt_scancodes_.fill(0u);
  gamepad_axis_dirs_.fill(false);
  gamepad_dpad_dirs_.fill(false);
  gamepad_dirs_.fill(false);
  gamepad_held_scancodes_.fill(false);
  send(HostCmd::set_turbo(false));
  send(HostCmd::simple(HostCmdType::ReleaseAllKeys));
  for (int btn = 0; btn < 3; ++btn) {
    send(HostCmd::mouse_button(btn, false));
  }
  send(HostCmd::set_paused(true));
  travel_overlay_.open(view_status_);
  present_.request_redraw();
  update_window_title_inline();
}

void SdlHost::close_travel_overlay(bool unpause) {
  travel_overlay_.close();
  if (gl_renderer_) {
    gl_renderer_->set_overlay_visible(false);
  }
  if (unpause) {
    send(HostCmd::set_paused(false));
  }
  present_.request_redraw();
  update_window_title_inline();
}

void SdlHost::handle_travel_overlay_keydown(const SDL_KeyboardEvent& ev) {
  const SDL_Keycode sym = ev.keysym.sym;
  const Uint16 mod = ev.keysym.mod;
  const bool ctrl = (mod & KMOD_CTRL) != 0;
  const bool shift = (mod & KMOD_SHIFT) != 0;
  const bool alt = (mod & KMOD_ALT) != 0;
  const bool gui = (mod & KMOD_GUI) != 0;

  TravelOverlayKey key = TravelOverlayKey::None;
  char ch = '\0';
  if (sym == SDLK_ESCAPE && !ev.repeat) {
    key = TravelOverlayKey::Escape;
  } else if ((sym == SDLK_RETURN || sym == SDLK_KP_ENTER) && !alt &&
             !ev.repeat) {
    key = TravelOverlayKey::Enter;
  } else if (sym == SDLK_UP) {
    key = TravelOverlayKey::Up;
  } else if (sym == SDLK_DOWN) {
    key = TravelOverlayKey::Down;
  } else if (sym == SDLK_LEFT) {
    key = TravelOverlayKey::Left;
  } else if (sym == SDLK_RIGHT) {
    key = TravelOverlayKey::Right;
  } else if (sym == SDLK_PAGEUP) {
    key = TravelOverlayKey::PageUp;
  } else if (sym == SDLK_PAGEDOWN) {
    key = TravelOverlayKey::PageDown;
  } else if (sym == SDLK_HOME) {
    key = TravelOverlayKey::Home;
  } else if (sym == SDLK_END) {
    key = TravelOverlayKey::End;
  } else if (sym == SDLK_TAB && !alt && !ctrl && !gui && !ev.repeat) {
    key = shift ? TravelOverlayKey::ShiftTab : TravelOverlayKey::Tab;
  } else if (sym == SDLK_BACKSPACE) {
    key = TravelOverlayKey::Backspace;
  } else if (ctrl && !alt && !gui && sym == SDLK_u && !ev.repeat) {
    key = TravelOverlayKey::ClearFilter;
  } else if ((sym == SDLK_F2 || (ctrl && !alt && !gui && sym == SDLK_e)) &&
             !ev.repeat) {
    key = TravelOverlayKey::ToggleMode;
  } else if (!ctrl && !alt && !gui) {
    static_assert(SDLK_KP_9 - SDLK_KP_1 == 8,
                  "SDLK_KP_1..SDLK_KP_9 must be contiguous");
    if (sym >= SDLK_a && sym <= SDLK_z) {
      key = TravelOverlayKey::Char;
      ch = static_cast<char>('a' + (sym - SDLK_a));
    } else if (sym >= SDLK_0 && sym <= SDLK_9 && !shift) {
      key = TravelOverlayKey::Char;
      ch = static_cast<char>('0' + (sym - SDLK_0));
    } else if (sym == SDLK_KP_0) {
      key = TravelOverlayKey::Char;
      ch = '0';
    } else if (sym >= SDLK_KP_1 && sym <= SDLK_KP_9) {
      key = TravelOverlayKey::Char;
      ch = static_cast<char>('1' + (sym - SDLK_KP_1));
    } else if (sym == SDLK_MINUS) {
      key = TravelOverlayKey::Char;
      ch = shift ? '_' : '-';
    } else if (sym == SDLK_UNDERSCORE) {
      key = TravelOverlayKey::Char;
      ch = '_';
    } else if (sym == SDLK_COLON || (sym == SDLK_SEMICOLON && shift)) {
      key = TravelOverlayKey::Char;
      ch = ':';
    } else if (sym == SDLK_COMMA && !shift) {
      key = TravelOverlayKey::Char;
      ch = ',';
    } else if (sym == SDLK_SPACE) {
      key = TravelOverlayKey::Char;
      ch = ' ';
    }
  }
  if (key == TravelOverlayKey::None) {
    return;
  }
  const TravelOverlayResult res = travel_overlay_.handle_key(key, ch);
  if (res.action == TravelOverlayAction::Close) {
    close_travel_overlay(/*unpause=*/true);
  } else if (res.action == TravelOverlayAction::Warp) {
    send(HostCmd::request_warp(res.warp));
    close_travel_overlay(/*unpause=*/true);
  } else if (res.action == TravelOverlayAction::Redraw) {
    present_.request_redraw();
  }
}

void SdlHost::handle_keydown(const SDL_KeyboardEvent& ev) {
  const SDL_Keycode sym = ev.keysym.sym;
  const Uint16 mod = ev.keysym.mod;

  // Opt-in Fast-Travel overlay hotkey (`F8`, active only with --cheat-travel).
  if (opts_.cheats.travel_enabled() && sym == SDLK_F8 && !ev.repeat) {
    toggle_travel_overlay();
    return;
  }
  if (sym == SDLK_F7 && !ev.repeat) {
    aspect_mode_ = (aspect_mode_ == AspectMode::Crt4x3)
                       ? AspectMode::Square16x10
                       : AspectMode::Crt4x3;
    present_.request_redraw();
    update_window_title_inline();
    return;
  }
  if ((sym == SDLK_F11 || (sym == SDLK_RETURN && (mod & KMOD_ALT))) &&
      !ev.repeat) {
    const bool next_fs = !fullscreen_;
    if (SDL_SetWindowFullscreen(
            window_, next_fs ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) == 0) {
      fullscreen_ = next_fs;
    }
    rebuild_hardware_cursor();
    present_.request_redraw();
    return;
  }
  if (travel_overlay_.visible()) {
    handle_travel_overlay_keydown(ev);
    return;
  }

  // Engine QoL hotkeys.
  if (sym == SDLK_TAB) {
    if (!ev.repeat) {
      send(HostCmd::set_turbo(true));
      update_window_title_inline();
    }
    return;
  }
  if (sym == SDLK_F4 && !ev.repeat) {
    send(HostCmd::simple(HostCmdType::CycleSpeed));
    update_window_title_inline();
    return;
  }
  if (sym == SDLK_F5 && !ev.repeat) {
    send(HostCmd::simple(HostCmdType::CycleScale));
    update_window_title_inline();
    return;
  }

  if (ev.repeat) {
    return;  // PAL's INT 09h tracks continuous hold from make/break state
  }
  const std::uint8_t sc = sdlk_to_xt_scancode(sym, opts_.wasd_movement, mod);
  if (sc != 0u) {
    const SDL_Scancode sdl_sc = (ev.keysym.scancode != SDL_SCANCODE_UNKNOWN)
                                    ? ev.keysym.scancode
                                    : SDL_GetScancodeFromKey(sym);
    const auto idx = static_cast<std::size_t>(sdl_sc);
    if (sdl_sc > SDL_SCANCODE_UNKNOWN && idx < pressed_xt_scancodes_.size()) {
      pressed_xt_scancodes_[idx] = sc;
    }
    send(HostCmd::key_scancode(sc, true));
  }
}

void SdlHost::handle_keyup(const SDL_KeyboardEvent& ev) {
  const SDL_Keycode sym = ev.keysym.sym;
  if (travel_overlay_.visible()) {
    const SDL_Scancode sdl_sc = (ev.keysym.scancode != SDL_SCANCODE_UNKNOWN)
                                    ? ev.keysym.scancode
                                    : SDL_GetScancodeFromKey(sym);
    const auto idx = static_cast<std::size_t>(sdl_sc);
    if (sdl_sc > SDL_SCANCODE_UNKNOWN && idx < pressed_xt_scancodes_.size()) {
      pressed_xt_scancodes_[idx] = 0u;
    }
    return;
  }
  if (sym == SDLK_TAB) {
    send(HostCmd::set_turbo(false));
    update_window_title_inline();
    return;
  }
  std::uint8_t sc = 0u;
  const SDL_Scancode sdl_sc = (ev.keysym.scancode != SDL_SCANCODE_UNKNOWN)
                                  ? ev.keysym.scancode
                                  : SDL_GetScancodeFromKey(sym);
  const auto idx = static_cast<std::size_t>(sdl_sc);
  if (sdl_sc > SDL_SCANCODE_UNKNOWN && idx < pressed_xt_scancodes_.size() &&
      pressed_xt_scancodes_[idx] != 0u) {
    sc = pressed_xt_scancodes_[idx];
    pressed_xt_scancodes_[idx] = 0u;
  } else {
    sc = sdlk_to_xt_scancode(sym, opts_.wasd_movement, ev.keysym.mod);
  }
  if (sc != 0u) {
    send(HostCmd::key_scancode(sc, false));
  }
}

void SdlHost::set_gamepad_dir(int dir_idx, bool down) {
  if (dir_idx < 0 || dir_idx >= 4) {
    return;
  }
  if (gamepad_dirs_[static_cast<std::size_t>(dir_idx)] == down) {
    return;
  }
  gamepad_dirs_[static_cast<std::size_t>(dir_idx)] = down;
  send(HostCmd::key_scancode(kDirScancodes[static_cast<std::size_t>(dir_idx)],
                             down));
}

void SdlHost::handle_gamepad_axis(std::uint8_t axis, std::int16_t value) {
  if (travel_overlay_.visible()) {
    return;
  }
  constexpr int kDeadzone = 12000;
  if (axis == SDL_CONTROLLER_AXIS_LEFTX) {
    gamepad_axis_dirs_[2] = (value < -kDeadzone);
    gamepad_axis_dirs_[3] = (value > kDeadzone);
    set_gamepad_dir(2, gamepad_axis_dirs_[2] || gamepad_dpad_dirs_[2]);
    set_gamepad_dir(3, gamepad_axis_dirs_[3] || gamepad_dpad_dirs_[3]);
  } else if (axis == SDL_CONTROLLER_AXIS_LEFTY) {
    gamepad_axis_dirs_[0] = (value < -kDeadzone);
    gamepad_axis_dirs_[1] = (value > kDeadzone);
    set_gamepad_dir(0, gamepad_axis_dirs_[0] || gamepad_dpad_dirs_[0]);
    set_gamepad_dir(1, gamepad_axis_dirs_[1] || gamepad_dpad_dirs_[1]);
  }
}

void SdlHost::handle_gamepad_button(std::uint8_t button, bool pressed) {
  if (travel_overlay_.visible()) {
    if (!pressed) {
      return;
    }
    TravelOverlayKey key = TravelOverlayKey::None;
    switch (button) {
      case SDL_CONTROLLER_BUTTON_DPAD_UP: key = TravelOverlayKey::Up; break;
      case SDL_CONTROLLER_BUTTON_DPAD_DOWN: key = TravelOverlayKey::Down; break;
      case SDL_CONTROLLER_BUTTON_DPAD_LEFT: key = TravelOverlayKey::Left; break;
      case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        key = TravelOverlayKey::Right;
        break;
      case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        key = TravelOverlayKey::ShiftTab;
        break;
      case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
        key = TravelOverlayKey::Tab;
        break;
      case SDL_CONTROLLER_BUTTON_A:
      case SDL_CONTROLLER_BUTTON_START: key = TravelOverlayKey::Enter; break;
      case SDL_CONTROLLER_BUTTON_B: key = TravelOverlayKey::Escape; break;
      case SDL_CONTROLLER_BUTTON_Y: key = TravelOverlayKey::ToggleMode; break;
      default: break;
    }
    if (key != TravelOverlayKey::None) {
      const TravelOverlayResult res = travel_overlay_.handle_key(key);
      if (res.action == TravelOverlayAction::Close) {
        close_travel_overlay(/*unpause=*/true);
      } else if (res.action == TravelOverlayAction::Warp) {
        send(HostCmd::request_warp(res.warp));
        close_travel_overlay(/*unpause=*/true);
      } else if (res.action == TravelOverlayAction::Redraw) {
        present_.request_redraw();
      }
    }
    return;
  }
  auto send_button_key = [&](std::uint8_t sc) {
    if (sc < gamepad_held_scancodes_.size()) {
      gamepad_held_scancodes_[sc] = pressed;
    }
    send(HostCmd::key_scancode(sc, pressed));
  };
  switch (button) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
      gamepad_dpad_dirs_[0] = pressed;
      set_gamepad_dir(0, gamepad_axis_dirs_[0] || gamepad_dpad_dirs_[0]);
      return;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
      gamepad_dpad_dirs_[1] = pressed;
      set_gamepad_dir(1, gamepad_axis_dirs_[1] || gamepad_dpad_dirs_[1]);
      return;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
      gamepad_dpad_dirs_[2] = pressed;
      set_gamepad_dir(2, gamepad_axis_dirs_[2] || gamepad_dpad_dirs_[2]);
      return;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
      gamepad_dpad_dirs_[3] = pressed;
      set_gamepad_dir(3, gamepad_axis_dirs_[3] || gamepad_dpad_dirs_[3]);
      return;
    case SDL_CONTROLLER_BUTTON_A:
      send_button_key(0x39u);  // Space (Confirm/Search)
      return;
    case SDL_CONTROLLER_BUTTON_B:
      send_button_key(0x01u);  // Esc (Menu/Cancel)
      return;
    case SDL_CONTROLLER_BUTTON_X:
      send_button_key(0x13u);  // R (Repeat battle)
      return;
    case SDL_CONTROLLER_BUTTON_Y:
      send_button_key(0x12u);  // E (Use item)
      return;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
      send_button_key(0x1Eu);  // A (Auto-battle)
      return;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
      send_button_key(0x21u);  // F (Flee / Throw)
      return;
    case SDL_CONTROLLER_BUTTON_START:
      send_button_key(0x1Cu);  // Enter
      return;
    case SDL_CONTROLLER_BUTTON_BACK:
      if (pressed) {
        send(HostCmd::simple(HostCmdType::CycleSpeed));
        update_window_title_inline();
      }
      return;
    default:
      return;
  }
}

void SdlHost::process_sdl_events(bool& running) {
  if (!emu_thread_.running()) {
    view_status_ = session_.status();
  }
  const bool headless = !opts_.headless_script.empty();
  SDL_Event ev;
  while (SDL_PollEvent(&ev)) {
    if (ev.type == SDL_RENDER_TARGETS_RESET ||
        ev.type == SDL_RENDER_DEVICE_RESET) {
      handle_render_reset(ev.type == SDL_RENDER_DEVICE_RESET);
      continue;
    }
    if (headless) {
      if (ev.type == SDL_WINDOWEVENT) {
        present_.request_redraw();
      }
      continue;
    }
    switch (ev.type) {
      case SDL_QUIT:
        running = false;
        break;

      case SDL_WINDOWEVENT:
        present_.request_redraw();
        if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
            ev.window.event == SDL_WINDOWEVENT_RESIZED ||
            ev.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED) {
          if (ev.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED) {
            refresh_display_hz();
          }
          const ViewportRect vp = compute_window_viewport();
          const int next_scale = std::clamp(
              (vp.h + VgaMode13Video::kHeight / 2) / VgaMode13Video::kHeight, 1,
              4);
          if (next_scale != cached_cursor_scale_) {
            rebuild_hardware_cursor();
          }
        } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
          pressed_xt_scancodes_.fill(0u);
          gamepad_axis_dirs_.fill(false);
          gamepad_dpad_dirs_.fill(false);
          gamepad_dirs_.fill(false);
          gamepad_held_scancodes_.fill(false);
          send(HostCmd::set_turbo(false));
          send(HostCmd::simple(HostCmdType::ReleaseAllKeys));
          for (int btn = 0; btn < 3; ++btn) {
            send(HostCmd::mouse_button(btn, false));
          }
          update_window_title_inline();
        }
        break;

#if SDL_VERSION_ATLEAST(2, 0, 9)
      case SDL_DISPLAYEVENT:
        refresh_display_hz();
        break;
#endif

      case SDL_AUDIODEVICEREMOVED:
        if (ev.adevice.iscapture == 0) {
          handle_audio_device_removed(ev.adevice.which);
        }
        break;

      case SDL_AUDIODEVICEADDED:
        if (ev.adevice.iscapture == 0) {
          handle_audio_device_added();
        }
        break;

      case SDL_CONTROLLERDEVICEADDED:
        open_first_gamepad();
        break;

      case SDL_CONTROLLERDEVICEREMOVED:
        if (gamepad_ != nullptr) {
          const SDL_Joystick* joy = SDL_GameControllerGetJoystick(gamepad_);
          if (joy != nullptr &&
              SDL_JoystickInstanceID(const_cast<SDL_Joystick*>(joy)) ==
                  ev.cdevice.which) {
            close_gamepad();
            open_first_gamepad();
          }
        }
        break;

      case SDL_CONTROLLERAXISMOTION:
        handle_gamepad_axis(ev.caxis.axis, ev.caxis.value);
        break;

      case SDL_CONTROLLERBUTTONDOWN:
      case SDL_CONTROLLERBUTTONUP:
        handle_gamepad_button(ev.cbutton.button,
                              ev.type == SDL_CONTROLLERBUTTONDOWN);
        break;

      case SDL_MOUSEMOTION: {
        if (travel_overlay_.visible()) {
          break;
        }
        int sx = 0, sy = 0;
        window_to_screen_coords(ev.motion.x, ev.motion.y, sx, sy);
        send(HostCmd::mouse_pos(sx, sy));
        break;
      }

      case SDL_MOUSEBUTTONDOWN:
      case SDL_MOUSEBUTTONUP: {
        if (travel_overlay_.visible()) {
          break;
        }
        const bool pressed = (ev.type == SDL_MOUSEBUTTONDOWN);
        int sx = 0, sy = 0;
        window_to_screen_coords(ev.button.x, ev.button.y, sx, sy);
        send(HostCmd::mouse_pos(sx, sy));
        if (ev.button.button == SDL_BUTTON_LEFT) {
          send(HostCmd::mouse_button(0, pressed));
        } else if (ev.button.button == SDL_BUTTON_RIGHT) {
          send(HostCmd::mouse_button(1, pressed));
        } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
          send(HostCmd::mouse_button(2, pressed));
        }
        break;
      }

      case SDL_KEYDOWN:
        handle_keydown(ev.key);
        break;

      case SDL_KEYUP:
        handle_keyup(ev.key);
        break;

      default:
        break;
    }
  }
}

}  // namespace pal
