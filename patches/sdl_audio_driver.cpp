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

#include <algorithm>
#include <array>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <string>

#include <rex/assert.h>
#include <rex/audio/audio_dump.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <SDL3/SDL.h>

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_INT32(audio_device_sample_frames, 0, "Audio",
                     "Samples the output device asks for at a time (SDL's audio device sample frames); 0 = "
                     "SDL's default for the system (1,024 on macOS, 21 ms at 48 kHz, on top of the queue). 256 "
                     "is one of the game's audio frames. The SDL_AUDIO_DEVICE_SAMPLE_FRAMES environment "
                     "variable wins. Restart")
    .range(0, 4096)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(audio_adaptive_queue, false, "Audio",
                    "When the output runs dry after the first seconds of the game's audio (the mixer was late), "
                    "let the mixer run further ahead from then on: audio_adaptive_queue_step more frames of "
                    "queue (5.33 ms each) per underrun, up to audio_adaptive_queue_max. A deeper queue absorbs "
                    "a longer stall of the mixer thread without the silence (which stays in the stream as a "
                    "delay of everything after it) at the price of that much more latency. Off = the queue "
                    "stays audio_maxqframes deep. Restart")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(audio_adaptive_queue_step, 4, "Audio",
                     "With audio_adaptive_queue: frames added to the queue's depth by each underrun")
    .range(1, 32);
REXCVAR_DEFINE_INT32(audio_adaptive_queue_max, 24, "Audio",
                     "With audio_adaptive_queue: the deepest the queue gets, in frames (24 = 128 ms)")
    .range(4, 64);

namespace {
// Guest frames that must have been played before a silent frame counts as an underrun in the middle of the
// game's audio (about 1 s): before that the device is simply ahead of the game's mixer.
constexpr uint64_t kSteadyFrames = 188;
}  // namespace

REXCVAR_DEFINE_BOOL(audio_realtime_credit_pacing, true, "Audio",
                    "Limit the rate at which consumed audio frames release guest submission "
                    "credits to slightly above real time. Prevents a misbehaving audio device "
                    "(e.g. a Bluetooth headset in a broken state) from running the guest audio "
                    "clock - and anything synchronized to it, like video playback - several "
                    "times too fast.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);



namespace {

uint64_t AudioNowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

}  // namespace

namespace rex::audio::sdl {

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  assert_true(frames_queued_.empty());
  assert_true(frames_unused_.empty());
}

bool SDLAudioDriver::Initialize() {
  // Prevent SDL from interfering with timer resolution (causes FPS drops)
  SDL_SetHintWithPriority(SDL_HINT_TIMER_RESOLUTION, "0", SDL_HINT_OVERRIDE);

  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");

  // A smaller device buffer: less delay between the game's mixer and the speakers (the macOS fork,
  // patches/rexglue-macos-audio-threads.patch).
  if (const int32_t sample_frames = REXCVAR_GET(audio_device_sample_frames);
      sample_frames > 0 && !std::getenv("SDL_AUDIO_DEVICE_SAMPLE_FRAMES")) {
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(sample_frames).c_str());
  }

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError());
    return false;
  }
  sdl_initialized_ = true;

  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  desired_spec.channels = frame_channels_;
  sdl_device_channels_ = frame_channels_;
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    REXAPU_ERROR("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError());
    return false;
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}", SDL_GetError());
    return false;
  }

  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, NULL)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
  }

  // A 1-channel device gets the stereo fold too, then SDL collapses to mono.
  // Handing it a 6ch stream instead would use SDL's own downmix.
  if (obtained_spec.channels <= 6) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    desired_spec.channels = 2;
    sdl_device_channels_ = 2;
    sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                            SDLCallback, this);
    if (!sdl_stream_) {
      REXAPU_ERROR("SDL_OpenAudioDeviceStream() stereo fallback failed: {}", SDL_GetError());
      return false;
    }
    sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
    if (!sdl_device) {
      REXAPU_ERROR("SDL_GetAudioStreamDevice() failed after stereo fallback: {}", SDL_GetError());
      return false;
    }
  }

  // The endpoint layout decides which mix the callback runs, and it is the
  // first thing worth knowing when a report says the balance is wrong on one
  // speaker setup and right on another.
  const char* device_name = SDL_GetAudioDeviceName(sdl_device);
  REXAPU_INFO("audio endpoint '{}': {} ch, {} Hz, format 0x{:04X}; submitting {} ch",
              device_name ? device_name : "?", obtained_spec.channels, obtained_spec.freq,
              static_cast<uint32_t>(obtained_spec.format), static_cast<int>(sdl_device_channels_));

  if (!SDL_ResumeAudioDevice(sdl_device)) {
    REXAPU_ERROR("SDL_ResumeAudioDevice() failed: {}", SDL_GetError());
    return false;
  }

  // Same clamp as AudioSystem's queued_frames_.
  queue_depth_ = static_cast<uint32_t>(std::clamp(REXCVAR_GET(audio_maxqframes), 4, 64));
  adaptive_queue_ = REXCVAR_GET(audio_adaptive_queue);
  queue_depth_max_ = std::clamp(static_cast<uint32_t>(REXCVAR_GET(audio_adaptive_queue_max)), queue_depth_, 64u);
  queue_step_ = static_cast<uint32_t>(REXCVAR_GET(audio_adaptive_queue_step));
  if (adaptive_queue_) {
    REXAPU_INFO("audio_adaptive_queue: the queue starts {} frames deep and grows by {} per underrun up to {}",
                queue_depth_, queue_step_, queue_depth_max_);
  }

  if (dump::DumpEnabled() && !mix_dump_.is_open()) {
    // One driver per client; the game registers one. A second would overwrite the first's file.
    mix_dump_.Open(dump::Dir() + "mix.wav", 3, sdl_device_channels_, frame_frequency_, 32);
  }

  return true;
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame;
  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    if (frames_unused_.empty()) {
      output_frame = new float[frame_samples_];
    } else {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }

  std::memcpy(output_frame, input_frame, frame_samples_ * sizeof(float));

  static uint32_t sdl_submit_count = 0;
  if (sdl_submit_count < 10) {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X} queued_count={}", frame_ptr,
                 frames_queued_.size() + 1);
    sdl_submit_count++;
  }

  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    frames_queued_.push(output_frame);
    PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(frames_queued_.size()));
  }
  frames_available_cv_.notify_one();
}

void SDLAudioDriver::Shutdown() {
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  mix_dump_.Close();
  if (sdl_initialized_) {
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    sdl_initialized_ = false;
  }
  std::unique_lock<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const int sample_count =
      static_cast<int>(channel_samples_ * std::max<uint8_t>(driver->sdl_device_channels_, 1));
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  // Snapshot once. A change mid-callback would split the frame across two mixes.
  const StereoFold fold = GetStereoFold();
  const SurroundMix mix = GetSurroundMix();
  const float gain = GetOutputGain();
  const bool stats = dump::StatsEnabled();
  bool first_pass = true;
  if (stats) {
    dump::Add(dump::C().sdl_callbacks, 1);
  }
  const bool stats_enabled = REXCVAR_GET(audio_stats);
  if (stats_enabled) {
    const uint64_t now_ns = AudioNowNs();
    if (!driver->stats_window_start_ns_) {
      driver->stats_window_start_ns_ = now_ns;
    }
    if (driver->stats_last_callback_ns_) {
      driver->stats_max_callback_gap_ns_ =
          std::max(driver->stats_max_callback_gap_ns_, now_ns - driver->stats_last_callback_ns_);
    }
    driver->stats_last_callback_ns_ = now_ns;
    driver->stats_callbacks_++;
    {
      std::unique_lock<std::mutex> guard(driver->frames_mutex_);
      const size_t depth = driver->frames_queued_.size();
      driver->stats_queue_min_ = std::min(driver->stats_queue_min_, depth);
      driver->stats_queue_max_ = std::max(driver->stats_queue_max_, depth);
    }
  }
  // Bounded budget for waiting on frames the guest owes us: a large device
  // quantum (PipeWire force-quantum / Bluetooth / HDMI sinks) can request more
  // audio per callback than the credit pool depth, so the queue legitimately
  // runs dry mid-request while the guest is mixing the frames we just
  // credited. Waiting a few ms for those beats splicing silence. Scaled to
  // half the request duration so small-buffer backends never risk their own
  // deadline; only spent when credits were released this callback (an idle
  // guest - loading screens, shutdown - never engages it).
  const int64_t request_chunks = (int64_t(additional_amount) + len - 1) / len;
  int64_t wait_budget_ns =
      std::min<int64_t>(15000000, request_chunks * int64_t(channel_samples_) * 1000000000ll /
                                      int64_t(frame_frequency_) / 2);
  // Grant credits deferred by the real-time pacer once enough time has passed.
  uint64_t credits_released = driver->ReleasePacedCredits(0);
  while (additional_amount > 0) {
    static uint32_t sdl_callback_count = 0;
    float* buffer = nullptr;
    {
      std::unique_lock<std::mutex> guard(driver->frames_mutex_);
      if (driver->frames_queued_.empty() && credits_released && wait_budget_ns > 0) {
        const auto wait_start = std::chrono::steady_clock::now();
        driver->frames_available_cv_.wait_for(guard, std::chrono::nanoseconds(wait_budget_ns),
                                              [&] { return !driver->frames_queued_.empty(); });
        wait_budget_ns -= std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - wait_start)
                              .count();
      }
      if (stats && first_pass) {
        dump::Min(dump::C().sdl_queue_min, driver->frames_queued_.size());
        first_pass = false;
      }
      if (!driver->frames_queued_.empty()) {
        buffer = driver->frames_queued_.front();
        driver->frames_queued_.pop();
        PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(driver->frames_queued_.size()));
      }
    }

    if (!buffer) {
      if (sdl_callback_count < 10) {
        REXAPU_DEBUG("SDLCallback: no frames queued (silence)");
        sdl_callback_count++;
      }
      if (stats_enabled) {
        driver->stats_silence_chunks_++;
      }
      if (stats) {
        dump::Add(dump::C().sdl_underruns, 1);
        // The first few, with their time: where in the run the audio ran dry.
        if (++driver->underrun_count_ <= 20) {
          REXAPU_WARN("audio underrun #{} at t={:.3f}s: no frame queued, silence played",
                      driver->underrun_count_, static_cast<double>(dump::NowUs()) / 1e6);
        }
      }
      if (driver->frames_played_ >= kSteadyFrames) {
        // Silence in the middle of the game's audio. It stays in the stream: everything the mixer produces
        // from here on plays that much later than the picture.
        ++driver->silence_run_;
        dump::Add(dump::C().sdl_underruns_steady, 1);  // always: SteadyUnderruns() is polled by the game
        if (stats) {
          dump::Max(dump::C().sdl_silence_max, driver->silence_run_);
          if (driver->silence_run_ == 1) {
            REXAPU_WARN("audio underrun in the middle of the game's audio at t={:.3f}s (after {} frames played)",
                        static_cast<double>(dump::NowUs()) / 1e6, driver->frames_played_);
          }
        }
        if (driver->adaptive_queue_ && driver->silence_run_ == 1 &&
            driver->queue_depth_ < driver->queue_depth_max_) {
          const uint32_t add = std::min(driver->queue_step_, driver->queue_depth_max_ - driver->queue_depth_);
          if (driver->semaphore_->Release(static_cast<int32_t>(add), nullptr)) {
            driver->queue_depth_ += add;
            if (stats) {
              dump::Add(dump::C().sdl_queue_grown, add);
            }
            REXAPU_WARN("audio_adaptive_queue: the queue is now {} frames deep ({:.0f} ms)", driver->queue_depth_,
                        driver->queue_depth_ * 5.333);
          }
        }
      }
      std::memset(data, 0, len);
      if (driver->mix_dump_.is_open()) {
        driver->mix_dump_.Write(data, len);
      }
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      // Muted runs still convert when a dump is being written: the dump is the mix before the mute.
      const bool muted = REXCVAR_GET(audio_mute);
      if (muted && !driver->mix_dump_.is_open()) {
        std::memset(data, 0, len);
      } else {
        switch (driver->sdl_device_channels_) {
          case 2:
            conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_, fold,
                                                            gain);
            {
              // FaceBreaker guest frames join with a discontinuity every
              // 256 samples; decay the offset over 64 samples to hide it.
              static float prev_l = 0.0f, prev_r = 0.0f;
              static bool have_prev = false;
              if (have_prev) {
                float dl = prev_l - data[0];
                float dr = prev_r - data[1];
                for (int i = 0; i < 64; ++i) {
                  float w = 1.0f - (i + 1) / 65.0f;
                  data[2 * i] += dl * w;
                  data[2 * i + 1] += dr * w;
                }
              }
              prev_l = data[2 * (channel_samples_ - 1)];
              prev_r = data[2 * (channel_samples_ - 1) + 1];
              have_prev = true;
            }
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_, mix,
                                                            gain);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
      }
      ++driver->frames_played_;
      driver->silence_run_ = 0;
      if (stats) {
        dump::Add(dump::C().sdl_frames, 1);
      }
      if (driver->mix_dump_.is_open()) {
        driver->mix_dump_.Write(data, len);
      }
      if (muted) {
        std::memset(data, 0, len);
      }
      bool submitted = SDL_PutAudioStreamData(stream, data, len);
      {
        std::unique_lock<std::mutex> guard(driver->frames_mutex_);
        driver->frames_unused_.push(buffer);
      }
      if (!submitted) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        break;
      }

      if (stats) {
        dump::C().last_release_us.store(dump::NowUs(), std::memory_order_relaxed);
      }
      credits_released += driver->ReleasePacedCredits(1);
      if (stats_enabled) {
        driver->stats_frames_++;
      }
      additional_amount -= len;
    }
  }

  if (stats_enabled) {
    const uint64_t now_ns = AudioNowNs();
    const uint64_t window_ns = now_ns - driver->stats_window_start_ns_;
    if (window_ns >= 5000000000ull) {
      const double window_s = double(window_ns) * 1e-9;
      REXAPU_INFO(
          "Audio stats ({:.1f}s): callbacks={} frames={} ({:.1f}/s, real-time={:.1f}/s) "
          "silence_chunks={} queue_depth={}..{} deferred_credits={} allowance={:.1f} "
          "max_callback_gap={}ms",
          window_s, driver->stats_callbacks_, driver->stats_frames_,
          double(driver->stats_frames_) / window_s,
          double(frame_frequency_) / double(channel_samples_), driver->stats_silence_chunks_,
          driver->stats_queue_min_ == SIZE_MAX ? 0 : driver->stats_queue_min_,
          driver->stats_queue_max_, driver->pace_deferred_credits_,
          driver->pace_allowance_frames_, driver->stats_max_callback_gap_ns_ / 1000000ull);
      driver->stats_window_start_ns_ = now_ns;
      driver->stats_callbacks_ = 0;
      driver->stats_frames_ = 0;
      driver->stats_silence_chunks_ = 0;
      driver->stats_queue_min_ = SIZE_MAX;
      driver->stats_queue_max_ = 0;
      driver->stats_max_callback_gap_ns_ = 0;
    }
  }

  SDL_stack_free(data);
}

uint64_t SDLAudioDriver::ReleasePacedCredits(uint32_t new_credits) {
  pace_deferred_credits_ += new_credits;
  if (!pace_deferred_credits_) {
    return 0;
  }
  uint64_t releasable = pace_deferred_credits_;
  if (REXCVAR_GET(audio_realtime_credit_pacing)) {
    const uint64_t now_ns = AudioNowNs();
    if (pace_last_ns_) {
      // 1% above real time so a device clock running slightly faster than the
      // host clock can't slowly drain the pipeline; the allowance cap keeps
      // catch-up bursts after pauses or stalls to a fraction of the guest's
      // credit pool instead of an unbounded replay.
      pace_allowance_frames_ += double(now_ns - pace_last_ns_) * 1e-9 *
                                (double(frame_frequency_) / double(channel_samples_)) * 1.01;
    }
    pace_last_ns_ = now_ns;
    // The bank must cover the largest burst a HEALTHY device consumes in one
    // callback cluster, or steady-state playback is throttled below real time
    // (the guest audio clock slows down and the queue underruns into
    // interleaved 5.3ms silence chunks - reported as "robotic"/"slowed down"
    // audio). PipeWire fires the callback once per graph quantum, which
    // force-quantum / Bluetooth / HDMI sinks can raise to 8192 device frames
    // (~170ms = 32 guest frames); loaded low-spec machines can delay the
    // audio thread similarly. 64 frames covers those with margin. Runaway
    // devices are still bounded by the 1.01x real-time accrual above - the
    // bank only sizes the transient catch-up burst after a stall (<=340ms of
    // guest audio clock, and the release is further clamped by the credit
    // pool depth).
    constexpr double kMaxBankedFrames = 4.0;  // FaceBreaker: EA stream refill starves on credit bursts
    pace_allowance_frames_ = std::min(pace_allowance_frames_, kMaxBankedFrames);
    releasable = std::min(releasable, uint64_t(pace_allowance_frames_));
  }
  if (releasable) {
    auto ret = semaphore_->Release(int(releasable), nullptr);
    assert_true(ret);
    if (!ret) {
      return 0;
    }
    pace_deferred_credits_ -= releasable;
    pace_allowance_frames_ -= double(releasable);
    if (pace_allowance_frames_ < 0.0) {
      pace_allowance_frames_ = 0.0;
    }
  }
  return releasable;
}

}  // namespace rex::audio::sdl
