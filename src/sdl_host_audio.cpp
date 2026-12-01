#include "sdl_host.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <string>

namespace pal {

void SdlHost::open_audio_device(bool verbose_log, bool start_paused) {
  if (audio_dev_ != 0) {
    return;
  }
  const char* env_driver = SDL_getenv("SDL_AUDIODRIVER");
  const bool has_explicit_driver =
      (env_driver != nullptr && *env_driver != '\0');
  if ((sdl_init_subsystems_ & SDL_INIT_AUDIO) == 0u) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
      if (verbose_log) {
        std::cout << "[pal-audio] unavailable: " << SDL_GetError() << "\n";
      }
      return;
    }
    sdl_init_subsystems_ |= SDL_INIT_AUDIO;
  } else if (SDL_GetCurrentAudioDriver() == nullptr) {
    if (SDL_AudioInit(has_explicit_driver ? env_driver : nullptr) != 0) {
      if (verbose_log) {
        std::cout << "[pal-audio] unavailable: " << SDL_GetError() << "\n";
      }
      return;
    }
  }

  SDL_AudioSpec want{};
  SDL_AudioSpec have{};
  want.freq = MixedAudio::kSampleRate;
  want.format = AUDIO_S16SYS;
  want.channels = 2;
  want.samples = 1024;
  want.callback = &SdlHost::sdl_audio_callback;
  want.userdata = this;
  audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
  if (audio_dev_ == 0 && !has_explicit_driver) {
    const std::string first_error = SDL_GetError();
    const char* failed = SDL_GetCurrentAudioDriver();
    const std::string failed_driver = failed != nullptr ? failed : "";
    const int num_drivers = SDL_GetNumAudioDrivers();
    for (int i = 0; i < num_drivers && audio_dev_ == 0; ++i) {
      const char* name = SDL_GetAudioDriver(i);
      if (name == nullptr || failed_driver == name ||
          std::strcmp(name, "disk") == 0 || std::strcmp(name, "dummy") == 0) {
        continue;
      }
      SDL_AudioQuit();
      if (SDL_AudioInit(name) == 0) {
        audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
      }
    }
    if (audio_dev_ == 0) {
      if (!failed_driver.empty()) {
        const char* cur = SDL_GetCurrentAudioDriver();
        if (cur == nullptr || failed_driver != cur) {
          SDL_AudioQuit();
          SDL_AudioInit(failed_driver.c_str());
        }
      }
      SDL_SetError("%s", first_error.c_str());
    }
  }
  SDL_FlushEvent(SDL_AUDIODEVICEADDED);

  if (audio_dev_ != 0) {
    if (!start_paused) {
      SDL_PauseAudioDevice(audio_dev_, 0);
    }
    if (verbose_log) {
      const char* audio_driver = SDL_GetCurrentAudioDriver();
      std::cout << "[pal-audio] driver="
                << (audio_driver != nullptr ? audio_driver : "unknown")
                << " freq=" << have.freq
                << " channels=" << static_cast<int>(have.channels)
                << " samples=" << have.samples << "\n";
    }
  } else if (verbose_log) {
    std::cout << "[pal-audio] unavailable: " << SDL_GetError() << "\n";
  }
}

void SdlHost::handle_audio_device_removed(SDL_AudioDeviceID which) {
  if (audio_dev_ != 0 && which == audio_dev_) {
    SDL_CloseAudioDevice(audio_dev_);
    audio_dev_ = 0;
    machine_.audio().set_output_enabled(false);
    machine_.audio().drain_consumer();
  }
}

void SdlHost::handle_audio_device_added() {
  if (audio_dev_ == 0 && opts_.headless_script.empty()) {
    open_audio_device(false, /*start_paused=*/true);
    if (audio_dev_ != 0) {
      machine_.audio().drain_consumer();
      machine_.audio().request_prefill_silence(2048u);
      machine_.audio().set_output_enabled(true);
      SDL_PauseAudioDevice(audio_dev_, 0);
    }
  }
}

void SdlHost::sdl_audio_callback(void* userdata, std::uint8_t* stream,
                                 int len) {
  if (len <= 0 || stream == nullptr || userdata == nullptr) {
    return;
  }
  auto* self = static_cast<SdlHost*>(userdata);
  constexpr std::size_t kBytesPerFrame = 2u * sizeof(std::int16_t);
  constexpr std::uint32_t kChunkFrames = 1024u;
  alignas(std::int16_t) std::int16_t chunk[kChunkFrames * 2u];

  std::size_t remaining_bytes = static_cast<std::size_t>(len);
  std::uint8_t* dst = stream;
  while (remaining_bytes >= kBytesPerFrame) {
    const auto avail_frames =
        static_cast<std::uint32_t>(remaining_bytes / kBytesPerFrame);
    const std::uint32_t pull_n = std::min(avail_frames, kChunkFrames);
    self->machine_.audio().pull_stereo_s16(chunk, pull_n);
    const std::size_t copy_bytes =
        static_cast<std::size_t>(pull_n) * kBytesPerFrame;
    std::memcpy(dst, chunk, copy_bytes);
    dst += copy_bytes;
    remaining_bytes -= copy_bytes;
  }
  if (remaining_bytes > 0u) {
    std::memset(dst, 0, remaining_bytes);
  }
}

}  // namespace pal
