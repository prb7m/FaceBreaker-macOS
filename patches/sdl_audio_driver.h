/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <queue>
#include <stack>

#include <rex/audio/audio_driver.h>
#include <rex/audio/audio_dump.h>
#include <rex/thread.h>

#include <SDL3/SDL.h>

namespace rex::audio::sdl {

class SDLAudioDriver : public AudioDriver {
 public:
  SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
  ~SDLAudioDriver() override;

  bool Initialize();
  void SubmitFrame(uint32_t frame_ptr) override;
  void Shutdown();

 protected:
  static void SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                          int total_amount);

  rex::thread::Semaphore* semaphore_ = nullptr;

  SDL_AudioStream* sdl_stream_ = nullptr;
  bool sdl_initialized_ = false;
  uint8_t sdl_device_channels_ = 0;

  static const uint32_t frame_frequency_ = 48000;
  static const uint32_t frame_channels_ = 6;
  static const uint32_t channel_samples_ = 256;
  static const uint32_t frame_samples_ = frame_channels_ * channel_samples_;
  static const uint32_t frame_size_ = sizeof(float) * frame_samples_;
  std::queue<float*> frames_queued_ = {};
  std::stack<float*> frames_unused_ = {};
  std::mutex frames_mutex_ = {};
  uint64_t ReleasePacedCredits(uint32_t new_credits);
  std::condition_variable frames_available_cv_ = {};
  double pace_allowance_frames_ = 4.0;
  uint64_t pace_last_ns_ = 0;
  uint64_t pace_deferred_credits_ = 0;
  uint64_t stats_window_start_ns_ = 0;
  uint64_t stats_last_callback_ns_ = 0;
  uint64_t stats_max_callback_gap_ns_ = 0;
  uint32_t stats_callbacks_ = 0;
  uint32_t stats_frames_ = 0;
  uint32_t stats_silence_chunks_ = 0;
  size_t stats_queue_min_ = SIZE_MAX;
  size_t stats_queue_max_ = 0;

  // audio_dump_dir: what is handed to the device (mix.wav, 32-bit float, sdl_device_channels_ channels).
  dump::WavWriter mix_dump_;
  uint64_t underrun_count_ = 0;

  // Underruns after the start, and audio_adaptive_queue (read in Initialize(); the SDL callback's thread only).
  uint64_t frames_played_ = 0;   // guest frames played so far
  uint64_t silence_run_ = 0;     // consecutive silent frames (after the start) in the current run
  uint32_t queue_depth_ = 0;     // frames the mixer may run ahead (credits + queued): audio_maxqframes, plus growth
  uint32_t queue_depth_max_ = 0;
  uint32_t queue_step_ = 0;
  bool adaptive_queue_ = false;
};

}  // namespace rex::audio::sdl
