/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2021 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*
* @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <tuple>

#include <rex/audio/audio_dump.h>
#include <rex/audio/flags.h>
#include <rex/audio/xma/context.h>
#include <rex/audio/xma/decoder.h>
#include <rex/audio/xma/helpers.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>

extern "C" {
#if REX_COMPILER_MSVC
#pragma warning(push)
#pragma warning(disable : 4101 4244 5033)
#endif
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
#if REX_COMPILER_MSVC
#pragma warning(pop)
#endif
}  // extern "C"

// Credits for most of this code goes to:
// https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c

// Fork changes (patches/rexglue-xma-decoder-fixes.patch). xma_canary_fixes is on by default (the SDK's decoder loses frames
// without it, see patches/README.md); xma_race_fixes is off.
//
// xma_race_fixes: Work() against the game writing to the context it is decoding.
//  - The context is looked at again once the lock is held (the guest's lock/disable and release can
//    run while the decoder thread waits for it): ForzaHorizon1-ReImagined, patch 0105 (MIT, Dyotson).
//  - output_buffer_read_offset is the game's: it advances it as it consumes PCM, and nothing in the
//    decoder changes it, but the merge wrote back the value read when Work() began, so a decode that
//    overlapped the game's consume rewound the game's read pointer (the same blocks were played
//    again). Xenia Canary and Edge still carry that write-back.
//  - The merge is made word by word with compare-and-swap instead of load-modify-store.
//  - The kick decodes on the kicking thread only, and returns once the decode is done (xma_decoder.cpp).
//
// xma_canary_fixes: what Xenia Canary / Xenia Edge (BSD-3-Clause, "Copyright 2024 Xenia Canary")
// changed in their XmaContextNew after taking it over from this SDK on 2026-05-11:
//  - 6bef1fbed (Herman S.) Work() does not leave its loop while a frame is only partly handed out;
//  - 7015473a7 (Herman S.) the search for the next frame follows a frameless packet's skip count;
//  - aee0871dd (Herman S.) the frame whose 15-bit header crosses a packet boundary is counted;
//  - 5dd1cdbbf (Herman S., Edge) a loop start one bit short of a frame boundary is resolved to the frame;
//  - ade7e610b (Herman S.) a decode pass that moves nothing ends the loop.
REXCVAR_DEFINE_BOOL(xma_race_fixes, false, "Audio",
                    "XMA: Work() cannot overwrite what the game writes into a context meanwhile "
                    "(read offset kept, compare-and-swap merge, context re-checked under the lock) and "
                    "a kick decodes on the kicking thread only. Off = the SDK's behaviour");
REXCVAR_DEFINE_BOOL(xma_canary_fixes, true, "Audio",
                    "XMA: the fixes Xenia Canary and Edge made to this decoder in 2026 (frames split across "
                    "packets, skip chains, unfinished frames at the end of the input, loop starts). Without them "
                    "the decoder drops a whole 512-sample frame now and then in a long stream (the radio: each "
                    "channel on its own, so left and right drift apart), which is what the SDK v0.10.0 does. "
                    "Off = the SDK's behaviour");
REXCVAR_DEFINE_BOOL(xma_use_old_decoder, true, "Audio",
                    "Use the xenia-edge old XMA decoder path. This avoids Skate 3 one-shot SFX "
                    "crackle caused by the current subframe/frame assembly path.");

namespace rex::audio {

using stream::BitStream;

namespace {

// Counts what the game wrote into a context while a Work() call on it ran: `fresh` is the context
// as it is now, `initial` as Work() found it.
void CountGameWrites(const XMA_CONTEXT_DATA& fresh, const XMA_CONTEXT_DATA& initial) {
  if (!dump::StatsEnabled()) {
    return;
  }
  dump::Counters& c = dump::C();
  if (fresh.output_buffer_read_offset != initial.output_buffer_read_offset) {
    dump::Add(c.xma_game_wrote_read_offset, 1);
  }
  if (fresh.input_buffer_0_valid != initial.input_buffer_0_valid ||
      fresh.input_buffer_1_valid != initial.input_buffer_1_valid ||
      fresh.output_buffer_valid != initial.output_buffer_valid) {
    dump::Add(c.xma_game_wrote_valid, 1);
  }
  if (fresh.input_buffer_0_ptr != initial.input_buffer_0_ptr ||
      fresh.input_buffer_1_ptr != initial.input_buffer_1_ptr ||
      fresh.input_buffer_0_packet_count != initial.input_buffer_0_packet_count ||
      fresh.input_buffer_1_packet_count != initial.input_buffer_1_packet_count ||
      fresh.output_buffer_ptr != initial.output_buffer_ptr ||
      fresh.output_buffer_block_count != initial.output_buffer_block_count ||
      fresh.loop_start != initial.loop_start || fresh.loop_end != initial.loop_end ||
      fresh.input_buffer_read_offset != initial.input_buffer_read_offset ||
      fresh.sample_rate != initial.sample_rate || fresh.is_stereo != initial.is_stereo) {
    dump::Add(c.xma_game_wrote_other, 1);
  }
}

}  // namespace

// Dev dump of one stream of one context (audio_dump_dir): what the decoder produced as a WAV, what
// it was given as the raw packets of the input buffers in the order they were first seen, and a
// .json that says which is which.
struct XmaContext::DumpState {
  dump::WavWriter pcm;
  dump::RawWriter input;
  bool opened = false;
  uint32_t session = 0;
  uint32_t rate = 0;
  uint32_t channels = 0;
  uint64_t first_us = 0;
  uint64_t in_total_packets = 0;
  uint64_t in_hash[2] = {0, 0};
  uint32_t in_ptr[2] = {0, 0};
  uint32_t in_packets[2] = {0, 0};
  std::string stem;
  std::string blocks;
  uint32_t json_flushes = 0;  // pcm.flushes() when the .json was last written
};

const uint32_t XmaContext::kBitsPerPacketHeader;
const uint32_t XmaContext::kOutputMaxSizeBytes;

XmaContext::XmaContext()
    : work_completion_event_(rex::thread::Event::CreateAutoResetEvent(false)) {}

XmaContext::~XmaContext() {
  DumpClose();
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XmaContext::Setup(uint32_t id, memory::Memory* memory, uint32_t guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  // Allocate ffmpeg stuff:
  av_packet_ = av_packet_alloc();
  assert_not_null(av_packet_);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  // find the XMA2 audio decoder
  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_ERROR("XmaContext {}: Codec not found", id);
    return 1;
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate context", id);
    return 1;
  }

  // Initialize these to 0. They'll actually be set later.
  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate frame", id);
    return 1;
  }

  // FYI: We're purposely not opening the codec here. That is done later.
  return 0;
}

bool XmaContext::Work() {
  // NOTE: do NOT decode ahead of the kick ("eager decode" on cleared
  // contexts was tried and increased mix clicks ~60%): the game commits
  // input_buffer_*_valid BEFORE writing the final input_buffer_read_offset
  // (mid-stream seek values), so decoding early uses a stale offset and
  // plays the wrong region. The kick is the only safe decode trigger.
  if (!is_allocated() || !is_enabled()) {
    return false;
  }

  const bool stats = dump::StatsEnabled();
  std::lock_guard<std::mutex> lock(lock_);
  race_fixes_ = REXCVAR_GET(xma_race_fixes);
  canary_fixes_ = REXCVAR_GET(xma_canary_fixes);
  // Again under the lock: Disable() (the guest's context lock, which then waits in Block() only until
  // the lock is free) or Release() may have run while this thread waited for it. The context is the
  // game's to rewrite after either; decoding it anyway read it half-written and merged stale values
  // back over the game's. (ForzaHorizon1-ReImagined, patch 0105.)
  if (race_fixes_ && (!is_allocated() || !is_enabled())) {
    if (stats) {
      dump::Add(dump::C().xma_recheck_abort, 1);
    }
    return false;
  }
  set_is_enabled(false);

  // Times this call and counts it as done on the kicking thread or on the XMA worker.
  struct WorkTimer {
    bool on;
    std::chrono::steady_clock::time_point t0;
    ~WorkTimer() {
      if (!on) {
        return;
      }
      const auto us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                std::chrono::steady_clock::now() - t0)
                                                .count());
      dump::Counters& c = dump::C();
      dump::Add(dump::IsXmaWorkerThread() ? c.xma_work_worker : c.xma_work_inline, 1);
      dump::Add(c.xma_work_us, us);
      dump::Max(c.xma_work_us_max, us);
      if (us > 2000) {
        dump::Add(c.xma_work_slow, 1);
      }
    }
  } work_timer{stats, stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};

  if (REXCVAR_GET(xma_use_old_decoder)) {
    return WorkOldFrameDecoder();
  }

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;
  DumpInputBuffers(data);

  if (!data.output_buffer_valid) {
    return false;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);

  // Consume-only context: no input, just drain remaining subframes.
  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return false;
    }
    Consume(&output_rb, &data);
    data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;

    if (output_rb.empty()) {
      data.output_buffer_valid = 0;
    }
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  // Minimum free blocks needed before attempting a decode.
  // Use subframe_decode_count (clamped to 1) instead of full frame size.
  const uint32_t effective_sdc = std::max(static_cast<uint32_t>(1), data.subframe_decode_count);
  const int32_t minimum_subframe_decode_count =
      static_cast<int32_t>(effective_sdc) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return false;
  }

  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    const uint32_t pre_decode_offset = data.input_buffer_read_offset;
    const uint8_t pre_remaining_subframes = current_frame_remaining_subframes_;

    Decode(&data);
    Consume(&output_rb, &data);

    if (!data.IsAnyInputBufferValid() || data.error_status == 4) {
      // Don't abandon a partially consumed frame (Xenia Canary 6bef1fbed, Herman S.): Consume() hands
      // over at most subframe_decode_count blocks per pass, so the pass that exhausts the input
      // typically leaves the rest of the frame undelivered. Work() has cleared is_enabled_ and only a
      // kick sets it again, so nothing else would ever deliver it.
      if (!canary_fixes_ || current_frame_remaining_subframes_ == 0) {
        break;
      }
    } else if (canary_fixes_ && pre_remaining_subframes == 0 &&
               data.input_buffer_read_offset == pre_decode_offset &&
               current_frame_remaining_subframes_ == 0) {
      // A pass that moved nothing and produced nothing would be repeated forever, on the thread that
      // kicked the context (Xenia Canary ade7e610b, Herman S.).
      if (stats) {
        dump::Add(dump::C().xma_stalled_loops, 1);
      }
      break;
    }
  }

  // Xenia Canary's 09dbe2cd3 also rewinds the write offset to the read offset
  // when the input is starved (NFS: Carbon uses it as a stall detector). Not
  // taken: it discards the output the title has not played yet, the end of
  // every stream included.
  data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;

  // Signal the title that the output buffer is full. An empty ring alone is
  // ambiguous (nothing written, or completely full), so invalidating on it
  // stopped the decoder after a pass that wrote nothing.
  if (remaining_subframe_blocks_in_output_buffer_ == 0 && output_rb.empty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XmaContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(true);
}

bool XmaContext::Block(bool poll) {
  if (!lock_.try_lock()) {
    if (poll) {
      return false;
    }
    lock_.lock();
  }
  lock_.unlock();
  return true;
}

void XmaContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_NOISY_DEBUG("XmaContext: reset context {}", id());

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XmaContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  // The game clears a context to rewind it or start a new sound on it (Skate 3
  // keeps all contexts allocated and multiplexes voices via clear + re-kick).
  // The XMA bitstream is overlap-add: the ffmpeg decoder carries the previous
  // frame's spectral tail, and PrepareDecoder only reopens the codec when the
  // sample rate or channel count changes. Without a flush, the first frame of
  // the next sound on this context gets overlap-added with the tail of the
  // previous one - audible as crunchy/echo-like corruption on one-shot SFX.
  if (av_context_ && avcodec_is_open(av_context_)) {
    avcodec_flush_buffers(av_context_);
  }

  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset =
      REXCVAR_GET(xma_use_old_decoder) ? 0 : kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;
  // NOTE: do NOT zero the output ring contents here. The game clears
  // contexts for reuse while the previous voice's ring tail is still being
  // played out by the mixer fetch - wiping it audibly truncates live audio
  // (measured: mix clicks doubled with a memset here).

  ResetDecoderState();
}

void XmaContext::ResetDecoderState() {
  DumpClose();
  // A freed or re-initialized context is a new logical stream, so the previous
  // wave's MDCT overlap-add tail must not survive into frame 0 of the next one.
  // avcodec_flush_buffers() cannot drop it: ff_xmaframes_decoder declares no
  // flush callback, so the call never reaches the code clearing channel[].out.
  // Invalidating the cached format makes PrepareDecoder reopen the codec on the
  // next decode, which does discard the history.
  if (av_context_) {
    av_context_->sample_rate = 0;
    av_context_->channels = 0;
  }
  raw_frame_.fill(0);
  decoded_frame_.fill(0);
  carry_frame_.fill(0);
  carry_valid_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  old_packets_skip_ = 0;
  old_is_stream_done_ = false;
  old_split_frame_len_ = 0;
  old_split_frame_len_partial_ = 0;
  old_split_frame_padding_start_ = 0;
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
  split_frame_pending_ = false;
  old_packets_skip_ = 0;
  old_is_stream_done_ = false;
  old_split_frame_len_ = 0;
  old_split_frame_len_partial_ = 0;
  old_split_frame_padding_start_ = 0;
  xma_frame_.fill(0);
}

void XmaContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(false);
}

void XmaContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  assert_true(is_allocated());

  set_is_allocated(false);
  if (REXCVAR_GET(xma_race_fixes)) {
    // A kick not yet worked must not carry over to the context's next allocation, which the game
    // sets up before kicking it. (ForzaHorizon1-ReImagined, patch 0105.)
    set_is_enabled(false);
  }
  ResetDecoderState();
  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XmaContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XmaContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (data->loop_count == 0) {
    return;
  }

  const uint32_t loop_start = std::max(kBitsPerPacketHeader, data->loop_start);
  const uint32_t loop_end = std::max(kBitsPerPacketHeader, data->loop_end);

  if (data->input_buffer_read_offset != loop_end) {
    return;
  }

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XmaContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

int16_t XmaContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    assert_always();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    assert_always();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<int16_t>(packet_number);
}

uint32_t XmaContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

uint8_t* XmaContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) {
  return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

uint32_t XmaContext::GetAmountOfBitsToRead(uint32_t remaining_stream_bits, uint32_t frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

kPacketHandle XmaContext::GetPacketHandle(XMA_CONTEXT_DATA* data, uint32_t buffer_index,
                                          uint32_t packet_index,
                                          uint32_t current_input_packet_count) {
  kPacketHandle result{};
  const bool is_packet_in_next_buffer = packet_index >= current_input_packet_count;
  if (is_packet_in_next_buffer) {
    buffer_index ^= 1;
    packet_index -= current_input_packet_count;
  }

  if (!data->IsInputBufferValid(static_cast<uint8_t>(buffer_index))) {
    return result;
  }

  const uint32_t buffer_address = data->GetInputBufferAddress(static_cast<uint8_t>(buffer_index));
  if (!buffer_address) {
    REXAPU_ERROR("XmaContext {}: Buffer marked valid but has null pointer!", id());
    return result;
  }

  const uint32_t packet_count =
      data->GetInputBufferPacketCount(static_cast<uint8_t>(buffer_index));
  if (packet_index >= packet_count) {
    REXAPU_ERROR("XmaContext {}: Packet {} is outside buffer {} packet count {}", id(),
                 packet_index, buffer_index, packet_count);
    return result;
  }

  result.buffer_index_ = buffer_index;
  result.packet_index_ = packet_index;
  result.is_valid_ = true;
  return result;
}

const uint8_t* XmaContext::GetNextPacket(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                         uint32_t current_input_packet_count) {
  const kPacketHandle packet =
      GetPacketHandle(data, data->current_buffer, next_packet_index, current_input_packet_count);
  if (!packet.is_valid_) {
    return nullptr;
  }

  const uint32_t buffer_address =
      data->GetInputBufferAddress(static_cast<uint8_t>(packet.buffer_index_));
  return memory()->TranslatePhysical(buffer_address) + packet.packet_index_ * kBytesPerPacket;
}

uint32_t XmaContext::GetNextPacketReadOffset(uint8_t* buffer, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    uint8_t* next_packet = buffer + (next_packet_index * kBytesPerPacket);
    const uint32_t packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeinBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }
    if (!canary_fixes_) {
      next_packet_index++;
      continue;
    }

    // No frame *starts* in this packet, it is entirely the continuation of a frame split across the
    // packet boundary. Follow this packet's own skip count to the next packet of the same sub-stream
    // (Xenia Canary 7015473a7, Herman S.).
    const uint8_t next_skip = xma::GetPacketSkipCount(next_packet);
    if (next_skip == 0xFF) {
      break;
    }
    next_packet_index += next_skip + 1;
  }

  return kBitsPerPacketHeader;
}

uint32_t XmaContext::GetNextPacketReadOffset(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  const kPacketHandle packet =
      GetPacketHandle(data, data->current_buffer, next_packet_index, current_input_packet_count);
  if (!packet.is_valid_) {
    return kBitsPerPacketHeader;
  }

  const uint32_t buffer_address =
      data->GetInputBufferAddress(static_cast<uint8_t>(packet.buffer_index_));
  return GetNextPacketReadOffset(memory()->TranslatePhysical(buffer_address), packet.packet_index_,
                                 data->GetInputBufferPacketCount(
                                     static_cast<uint8_t>(packet.buffer_index_)));
}

memory::RingBuffer XmaContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const uint32_t output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const uint32_t output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const uint32_t output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XmaContext {}: Output buffer exceeds expected size! "
        "(Actual: {} Max: {})",
        id(), output_capacity, kOutputMaxSizeBytes);
  }

  uint8_t* output_buffer = memory()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.set_read_offset(output_read_offset);
  output_rb.set_write_offset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<int32_t>(output_rb.write_count()) / kOutputBytesPerBlock;

  return output_rb;
}

kPacketInfo XmaContext::GetPacketInfo(uint8_t* packet, uint32_t frame_offset) {
  kPacketInfo packet_info = {};
  packet_info.current_frame_offset_ = frame_offset;

  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  // Reports the first frame starting at or after frame_offset (Xenia Edge 5dd1cdbbf), and the frame
  // at frame_offset itself as the current one.
  bool resolved = false;
  auto consider_frame = [&](uint32_t offset, uint32_t size) {
    if (!resolved && offset >= frame_offset) {
      resolved = true;
      packet_info.current_frame_offset_ = offset;
    }
    if (offset != frame_offset) {
      return;
    }
    packet_info.current_frame_ = packet_info.frame_count_;
    packet_info.current_frame_size_ = size;
  };

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame_ = 0;
    packet_info.current_frame_size_ = first_frame_offset - frame_offset;
    resolved = true;
  }

  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      // This frame's 15-bit header runs into the next packet, so its size isn't readable yet. Count
      // it anyway, or the caller takes the previous frame for the packet's last and skips straight
      // past this one. Size 0 sends it to the split-header path (Xenia Canary aee0871dd, Herman S.).
      if (canary_fixes_ && stream.BitsRemaining() > 0) {
        consider_frame(static_cast<uint32_t>(stream.offset_bits()), 0);
        packet_info.frame_count_++;
      }
      break;
    }

    const uint64_t frame_size = stream.Peek(kBitsPerFrameHeader);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      break;
    }

    consider_frame(static_cast<uint32_t>(stream.offset_bits()), static_cast<uint32_t>(frame_size));

    packet_info.frame_count_++;

    if (frame_size > stream.BitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      break;
    }
  }

  if (xma::IsPacketXma2Type(packet)) {
    const uint8_t xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count_) {
      if (packet_info.current_frame_size_ == 0) {
        packet_info.current_frame_ = packet_info.frame_count_;
      }
      packet_info.frame_count_ = xma2_frame_count;
    }
  }
  return packet_info;
}

void XmaContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, uint8_t* context_ptr) {
  if (race_fixes_) {
    StoreContextMergedAtomic(data, initial_data, context_ptr);
    return;
  }
  XMA_CONTEXT_DATA fresh(context_ptr);
  CountGameWrites(fresh, initial_data);

  // Per-dword CAS update of decoder-owned bitfields only, so game-owned
  // neighbor bits written concurrently survive (Skate 3 fix). Note:
  // output_buffer_read_offset (dword 9) is game-owned and never written here.
  const uint32_t* d = reinterpret_cast<const uint32_t*>(&data);
  const auto cas_update = [&](size_t dword_idx, uint32_t mask, uint32_t value) {
    uint32_t* p = reinterpret_cast<uint32_t*>(context_ptr) + dword_idx;
    std::atomic_ref<uint32_t> ref(*p);
    uint32_t old_be = ref.load(std::memory_order_relaxed);
    while (true) {
      const uint32_t old_host = rex::byte_swap(old_be);
      const uint32_t new_host = (old_host & ~mask) | (value & mask);
      const uint32_t new_be = rex::byte_swap(new_host);
      if (new_be == old_be) {
        return;
      }
      if (ref.compare_exchange_weak(old_be, new_be, std::memory_order_release,
                                    std::memory_order_relaxed)) {
        return;
      }
    }
  };

  // DWORD 0: loop_count (bits 12-19), output_buffer_write_offset (27-31);
  // input valid flags (20, 21) are clear-only.
  uint32_t mask0 = 0x000FF000u | 0xF8000000u;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    mask0 |= 1u << 20;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    mask0 |= 1u << 21;
  }
  cas_update(0, mask0, d[0] & mask0);

  // DWORD 1: output_buffer_valid (bit 31) is clear-only.
  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    cas_update(1, 0x80000000u, 0);
  }

  // DWORD 2: input_buffer_read_offset (0-25) + error_status (26-30).
  cas_update(2, 0x7FFFFFFFu, d[2] & 0x7FFFFFFFu);

  // DWORD 4: current_buffer (bit 31).
  cas_update(4, 0x80000000u, d[4] & 0x80000000u);
}

// The merge of StoreContextMerged() for xma_race_fixes. Differences:
//  - output_buffer_read_offset is not written. It is the game's; the value in `data` is the one Work()
//    read when it began, and the game may have advanced it since (it consumes PCM while the decoder
//    runs). Writing it back rewound the game's read pointer.
//  - each 32-bit word that changes is replaced with a compare-and-swap against the value this merge
//    was made from; when the game changed that word in the meantime the merge is made again from the
//    new value. (The game's own read-modify-write of a word cannot be made atomic from here; this
//    only closes the window on the decoder's side.)
void XmaContext::StoreContextMergedAtomic(const XMA_CONTEXT_DATA& data,
                                          const XMA_CONTEXT_DATA& initial_data,
                                          uint8_t* context_ptr) {
  constexpr int kWords = sizeof(XMA_CONTEXT_DATA) / 4;
  uint32_t* words = reinterpret_cast<uint32_t*>(context_ptr);

  auto merge = [&](XMA_CONTEXT_DATA& fresh) {
    // DWORD 0: the decoder owns loop_count and output_buffer_write_offset; it only clears valid flags
    // it actually consumed (1 when Work() began, 0 now).
    fresh.loop_count = data.loop_count;
    fresh.output_buffer_write_offset = data.output_buffer_write_offset;
    if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
      fresh.input_buffer_0_valid = 0;
    }
    if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
      fresh.input_buffer_1_valid = 0;
    }
    // DWORD 1
    if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
      fresh.output_buffer_valid = 0;
    }
    // DWORD 2 and 4: the decoder owns the input position, the error status and the current buffer.
    fresh.input_buffer_read_offset = data.input_buffer_read_offset;
    fresh.error_status = data.error_status;
    fresh.current_buffer = data.current_buffer;
    // DWORD 9: output_buffer_read_offset is the game's.
  };

  bool counted = false;
  for (int attempt = 0; attempt < 16; ++attempt) {
    uint32_t before[kWords];
    for (int i = 0; i < kWords; ++i) {
      before[i] = __atomic_load_n(&words[i], __ATOMIC_ACQUIRE);
    }
    XMA_CONTEXT_DATA fresh(before);
    if (!counted) {
      CountGameWrites(fresh, initial_data);
      counted = true;
    }
    merge(fresh);
    uint32_t after[kWords];
    fresh.Store(after);

    bool stored = true;
    for (int i = 0; i < kWords; ++i) {
      if (after[i] == before[i]) {
        continue;
      }
      uint32_t expected = before[i];
      if (!__atomic_compare_exchange_n(&words[i], &expected, after[i], false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_RELAXED)) {
        stored = false;
      }
    }
    if (stored) {
      return;
    }
    if (dump::StatsEnabled()) {
      dump::Add(dump::C().xma_cas_retries, 1);
    }
  }

  // The game kept changing the context under us for 16 passes: take the plain store.
  XMA_CONTEXT_DATA fresh(context_ptr);
  merge(fresh);
  fresh.Store(context_ptr);
}

void XmaContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return;
  }

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return;
    }
  }

  const uint8_t effective_sdc = std::max(static_cast<uint32_t>(1), data->subframe_decode_count);
  int8_t subframes_to_write = std::min(static_cast<int8_t>(current_frame_remaining_subframes_),
                                       static_cast<int8_t>(effective_sdc));

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    const int8_t remaining_until_limit = static_cast<int8_t>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const int8_t raw_frame_read_offset =
      ((kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo) -
      current_frame_remaining_subframes_;

  output_rb->Write(raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset),
                   subframes_to_write * kOutputBytesPerBlock);
  DumpPcm(raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset),
          subframes_to_write * kOutputBytesPerBlock, *data);

  const int8_t headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                              ? data->output_buffer_padding
                              : 0;

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
}

int XmaContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  uint32_t channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_NOISY_DEBUG("XmaContext {}: Codec reinit: rate {} -> {}, channels {} -> {}", id(),
                       av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);

    av_context_->sample_rate = sample_rate;
    av_context_->channels = channels;
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, NULL) < 0) {
      REXAPU_ERROR("XmaContext: Failed to reopen FFmpeg context");
      return -1;
    }
    return 1;
  }
  return 0;
}

void XmaContext::PreparePacket(uint32_t frame_size, uint32_t frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  assert_true(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XmaContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error sending packet for decoding: {} ({})", id(), errbuf, ret);
    if (dump::StatsEnabled()) {
      dump::Add(dump::C().xma_decode_errors, 1);
    }
    return false;
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error during decoding: {} ({})", id(), errbuf, ret);
    if (dump::StatsEnabled()) {
      dump::Add(dump::C().xma_decode_errors, 1);
    }
    return false;
  }
  return true;
}

void XmaContext::Decode(XMA_CONTEXT_DATA* data) {
  SCOPE_profile_cpu_f("apu");

  if (!data->IsAnyInputBufferValid()) {
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  uint8_t* current_input_buffer = GetCurrentInputBuffer(data);

  input_buffer_.fill(0);

  // Loop-end frame: decode it here (output limited to loop_subframe_end),
  // jump to loop_start afterwards in the next-offset step.
  bool is_loop_end_frame = false;
  if (data->loop_count > 0) {
    const uint32_t loop_end = std::max(kBitsPerPacketHeader, data->loop_end);
    is_loop_end_frame = (data->input_buffer_read_offset == loop_end);
  }

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XmaContext {}: Error - Received 0 for output_buffer_block_count!", id());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const uint32_t current_input_size = GetCurrentInputBufferSize(data);
  const uint32_t current_input_packet_count = current_input_size / kBytesPerPacket;

  if (split_frame_pending_) {
    DecodePendingSplitFrame(data, current_input_buffer, current_input_packet_count);
    return;
  }

  const int16_t packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XmaContext {}: Invalid packet index. Input read offset: {}", id(),
                 static_cast<uint32_t>(data->input_buffer_read_offset));
    return;
  }

  uint8_t* packet = current_input_buffer + (packet_index * kBytesPerPacket);
  const uint32_t packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  uint32_t relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const uint8_t skip_count = xma::GetPacketSkipCount(packet);

  // Full packet skip (0xFF) -- no new frames begin in this packet.
  if (skip_count == 0xFF) {
    uint32_t next_input_offset =
        GetNextPacketReadOffset(current_input_buffer, packet_index + 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  kPacketInfo packet_info = GetPacketInfo(packet, relative_offset);

  // Games can write loop_start one bit short of the frame boundary (Xenia Edge 5dd1cdbbf, Herman S.).
  if (canary_fixes_ && loop_start_skip_pending_ && packet_info.current_frame_offset_ != relative_offset) {
    relative_offset = packet_info.current_frame_offset_;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + relative_offset;
    packet_info = GetPacketInfo(packet, relative_offset);
  }

  const uint32_t packet_to_skip = skip_count + 1;
  const uint32_t next_packet_index = packet_index + packet_to_skip;

  // Frame header split across packet boundary.
  if (packet_info.current_frame_size_ == 0) {
    const uint8_t* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet && next_packet_index >= current_input_packet_count) {
      // The header continues in the other input buffer, not valid yet. Releasing
      // the buffer without the frame dropped it: decoding went on at the first
      // frame that starts in the next buffer. Broken Bond submits one packet per
      // buffer and counts the samples of every packet it submits; a stream that
      // lost a few frames this way stayed owed more than its refill window and
      // was never refilled again (music stopped, voice lines never ended). Keep
      // the packet and complete the frame from the next buffer, as a split body.
      std::memcpy(split_frame_packet_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
      split_frame_offset_ = relative_offset - kBitsPerPacketHeader;
      split_frame_size_ = 0;
      split_frame_pending_ = true;
      SwapInputBuffer(data);
      return;
    }
    if (!next_packet) {
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    BitStream combined(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    uint64_t frame_size = combined.Peek(kBitsPerFrameHeader);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
  }

  BitStream stream(current_input_buffer, (packet_index + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const uint64_t bits_to_copy = GetAmountOfBitsToRead(static_cast<uint32_t>(stream.BitsRemaining()),
                                                      packet_info.current_frame_size_);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XmaContext {}: There are no bits to copy!", id());
    SwapInputBuffer(data);
    return;
  }

  if (packet_info.isLastFrameInPacket()) {
    if (stream.BitsRemaining() < packet_info.current_frame_size_) {
      const uint8_t* next_packet =
          GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet && next_packet_index >= current_input_packet_count) {
        // The frame continues in the other input buffer, which the title has
        // not marked valid yet. Holding this buffer for it (error 4)
        // deadlocked titles that refill a buffer only once the other is
        // released, and a stream's final packet, whose last frame has no
        // continuation, kept its buffer forever: the title never saw the voice
        // end (Broken Bond's cutscenes). Keep this packet's part of the frame,
        // release the buffer and complete the frame from the next buffer's
        // first packet (DecodePendingSplitFrame).
        std::memcpy(split_frame_packet_.data(), packet + kBytesPerPacketHeader,
                    kBytesPerPacketData);
        split_frame_offset_ = relative_offset - kBitsPerPacketHeader;
        split_frame_size_ = packet_info.current_frame_size_;
        split_frame_pending_ = true;
        SwapInputBuffer(data);
        return;
      }
      if (!next_packet) {
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
  DecodeFrame(data, relative_offset - kBitsPerPacketHeader, packet_info.current_frame_size_,
              is_loop_end_frame);

  // Compute where to go next.
  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.isLastFrameInPacket()) {
    const uint32_t next_frame_offset =
        (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  uint32_t next_input_offset =
      GetNextPacketReadOffset(current_input_buffer, next_packet_index, current_input_packet_count);

  if (next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
    if (data->IsAnyInputBufferValid()) {
      next_input_offset = xma::GetPacketFrameOffset(
          memory()->TranslatePhysical(data->GetCurrentInputBufferAddress()));

      if (next_input_offset > kMaxFrameSizeinBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

void XmaContext::DecodePendingSplitFrame(XMA_CONTEXT_DATA* data, uint8_t* current_input_buffer,
                                         uint32_t current_input_packet_count) {
  split_frame_pending_ = false;
  // The frame's packet data, then the data of this buffer's first packet, which
  // begins with the frame's continuation.
  std::memcpy(input_buffer_.data(), split_frame_packet_.data(), kBytesPerPacketData);
  std::memcpy(input_buffer_.data() + kBytesPerPacketData, current_input_buffer + kBytesPerPacketHeader,
              kBytesPerPacketData);
  if (split_frame_size_ == 0) {
    // The header was split too: read it across the two packets.
    BitStream combined(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
    combined.SetOffset(split_frame_offset_);
    split_frame_size_ = static_cast<uint32_t>(combined.Peek(kBitsPerFrameHeader));
  }
  if (split_frame_size_ != 0 && split_frame_size_ != xma::kMaxFrameLength) {
    DecodeFrame(data, split_frame_offset_, split_frame_size_, false);
  }

  // Continue at the first frame that starts in this buffer.
  uint32_t next_input_offset = xma::GetPacketFrameOffset(current_input_buffer);
  if (next_input_offset > kMaxFrameSizeinBits) {
    // No frame starts in the first packet: it only holds the rest of this one.
    next_input_offset = GetNextPacketReadOffset(current_input_buffer, 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
      return;
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

void XmaContext::DecodeFrame(XMA_CONTEXT_DATA* data, uint32_t data_offset, uint32_t frame_size,
                             bool is_loop_end_frame) {
  BitStream stream(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
  stream.SetOffset(data_offset);

  xma_frame_.fill(0);

  const uint32_t padding_start =
      static_cast<uint8_t>(stream.Copy(xma_frame_.data() + 1, frame_size));

  raw_frame_.fill(0);

  // The decoded block is queued as it comes, as the hardware is assumed to: a
  // title that counts the samples of an input buffer before it submits the
  // next one (Broken Bond's streamed voices and music, one buffer valid at a
  // time) gets every frame of the buffer once it is decoded. Realigning the
  // block onto the bitstream's sample numbering held each frame back until the
  // next decode, so at a buffer boundary the title waited for a frame that
  // needed the next buffer, and queuing it early with silence for its last
  // kDecoderStartPadding samples put a gap into the stream at every boundary.
  PrepareDecoder(data->sample_rate, bool(data->is_stereo));
  PreparePacket(frame_size, padding_start);
  if (dump::StatsEnabled()) {
    dump::Add(dump::C().xma_frames, 1);
  }
  if (DecodePacket(av_context_, av_packet_, av_frame_)) {
    ConvertFrame(reinterpret_cast<const uint8_t**>(&av_frame_->data), bool(data->is_stereo),
                 raw_frame_.data());
    current_frame_remaining_subframes_ = 4 << data->is_stereo;

    // Loop end: limit output to subframes 0..loop_subframe_end.
    loop_frame_output_limit_ =
        is_loop_end_frame ? static_cast<uint8_t>((data->loop_subframe_end + 1) << data->is_stereo)
                          : 0;

    // Loop start: skip leading subframes per loop_subframe_skip. skip == 4
    // means the whole frame is a warm-up frame (frame-aligned loop start):
    // decode seeds the codec state, output is fully discarded.
    if (loop_start_skip_pending_) {
      const uint8_t skip = static_cast<uint8_t>(data->loop_subframe_skip << data->is_stereo);
      current_frame_remaining_subframes_ -= std::min(skip, current_frame_remaining_subframes_);
      loop_start_skip_pending_ = false;
    }
  }
}

bool XmaContext::WorkOldFrameDecoder() {
  set_is_enabled(false);

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;
  DumpInputBuffers(data);
  DecodeOldFrame(&data);
  // Merged store, not data.Store(): the game writes this context concurrently
  // and a whole-struct write-back clobbers its updates (see StoreContextMerged).
  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

bool XmaContext::TrySetupNextLoopOld(XMA_CONTEXT_DATA* data,
                                     bool ignore_input_buffer_offset) {
  if (data->loop_count > 0 && data->loop_start < data->loop_end &&
      (ignore_input_buffer_offset || data->input_buffer_read_offset >= data->loop_end)) {
    data->input_buffer_read_offset = data->loop_start;
    if (data->loop_count < 255) {
      data->loop_count--;
    }
    return true;
  }
  return false;
}

bool XmaContext::ValidFrameOffsetOld(uint8_t* block, size_t size_bytes,
                                     size_t frame_offset_bits) {
  const int packet_num = GetFramePacketNumberOld(block, size_bytes, frame_offset_bits);
  if (packet_num < 0) {
    return false;
  }

  uint8_t* packet = block + (packet_num * kBytesPerPacket);
  const size_t relative_offset_bits = frame_offset_bits % kBitsPerPacket;
  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  if (first_frame_offset > kBitsPerPacket) {
    return false;
  }

  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);
  while (true) {
    if (stream.offset_bits() == relative_offset_bits) {
      return true;
    }
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      return false;
    }

    const uint64_t size = stream.Read(kBitsPerFrameHeader);
    if (size == xma::kMaxFrameLength || size < kBitsPerFrameHeader + 1 ||
        (size - kBitsPerFrameHeader) > stream.BitsRemaining()) {
      return false;
    }

    stream.Advance(size - (kBitsPerFrameHeader + 1));
    if (stream.Read(1) == 0) {
      break;
    }
  }
  return false;
}

size_t XmaContext::GetNextFrameOld(uint8_t* block, size_t size_bytes, size_t bit_offset) {
  const int packet_idx = GetFramePacketNumberOld(block, size_bytes, bit_offset);
  if (packet_idx < 0) {
    return 0;
  }

  BitStream stream(block, size_bytes * 8);
  stream.SetOffset(bit_offset);
  if (stream.BitsRemaining() < kBitsPerFrameHeader) {
    return 0;
  }

  const uint64_t len = stream.Read(kBitsPerFrameHeader);
  if (len >= xma::kMaxFrameLength || len < kBitsPerFrameHeader + 1 ||
      (len - kBitsPerFrameHeader) > stream.BitsRemaining()) {
    return 0;
  }

  stream.Advance(len - (kBitsPerFrameHeader + 1));
  if (stream.Read(1) == 0) {
    return 0;
  }

  bit_offset += len;
  if (packet_idx < GetFramePacketNumberOld(block, size_bytes, bit_offset)) {
    return 0;
  }
  return bit_offset;
}

int XmaContext::GetFramePacketNumberOld(uint8_t* block, size_t size_bytes,
                                        size_t bit_offset) {
  (void)block;
  const size_t size_bits = size_bytes * 8;
  if (bit_offset >= size_bits) {
    return -1;
  }
  return static_cast<int>((bit_offset >> 3) / kBytesPerPacket);
}

std::tuple<int, int> XmaContext::GetFrameNumberOld(uint8_t* block, size_t size_bytes,
                                                   size_t bit_offset) {
  const int packet_idx = GetFramePacketNumberOld(block, size_bytes, bit_offset);
  if (packet_idx < 0 || (static_cast<size_t>(packet_idx) + 1) * kBytesPerPacket > size_bytes) {
    return {packet_idx, -2};
  }
  if (bit_offset == 0) {
    return {packet_idx, -1};
  }

  uint8_t* packet = block + (packet_idx * kBytesPerPacket);
  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  if (first_frame_offset > kBitsPerPacket) {
    return {packet_idx, -2};
  }

  BitStream stream(block, size_bytes * 8);
  stream.SetOffset(packet_idx * kBitsPerPacket + first_frame_offset);

  int frame_idx = 0;
  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader || stream.offset_bits() == bit_offset) {
      break;
    }

    const uint64_t size = stream.Read(kBitsPerFrameHeader);
    if (size == xma::kMaxFrameLength || size < kBitsPerFrameHeader + 1 ||
        (size - kBitsPerFrameHeader) > stream.BitsRemaining()) {
      break;
    }

    stream.Advance(size - (kBitsPerFrameHeader + 1));
    if (stream.Read(1) == 0) {
      break;
    }
    frame_idx++;
  }
  return {packet_idx, frame_idx};
}

std::tuple<int, bool> XmaContext::GetPacketFrameCountOld(uint8_t* packet) {
  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  if (first_frame_offset > kBitsPerPacket - kBitsPerPacketHeader) {
    return {0, false};
  }

  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);
  int frame_count = 0;
  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      return {frame_count, false};
    }

    frame_count++;
    const uint64_t size = stream.Read(kBitsPerFrameHeader);
    if (size == xma::kMaxFrameLength || size < kBitsPerFrameHeader + 1 ||
        (size - kBitsPerFrameHeader) > stream.BitsRemaining()) {
      return {frame_count, true};
    }

    stream.Advance(size - (kBitsPerFrameHeader + 1));
    if (stream.Read(1) == 0 || !stream.BitsRemaining()) {
      return {frame_count, false};
    }
  }
}

uint32_t XmaContext::GetPacketFirstFrameOffsetOld(const XMA_CONTEXT_DATA* data) {
  uint8_t* current_input_buffer =
      data->IsCurrentInputBufferValid()
          ? memory()->TranslatePhysical(data->GetCurrentInputBufferAddress())
          : nullptr;
  return current_input_buffer ? xma::GetPacketFrameOffset(current_input_buffer)
                              : kBitsPerPacketHeader;
}

void XmaContext::DecodeOldFrame(XMA_CONTEXT_DATA* data) {
  SCOPE_profile_cpu_f("apu");

  if (!data->output_buffer_valid || !data->IsAnyInputBufferValid()) {
    return;
  }

  uint8_t* in0 = data->input_buffer_0_valid
                     ? memory()->TranslatePhysical(data->input_buffer_0_ptr)
                     : nullptr;
  uint8_t* in1 = data->input_buffer_1_valid
                     ? memory()->TranslatePhysical(data->input_buffer_1_ptr)
                     : nullptr;
  uint8_t* current_input_buffer = data->current_buffer ? in1 : in0;
  if (!current_input_buffer) {
    REXAPU_ERROR("XmaContext {} old: input buffer pointer is invalid", id());
    return;
  }

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XmaContext {} old: output_buffer_block_count is 0", id());
    return;
  }

  if (old_is_stream_done_) {
    old_is_stream_done_ = false;
    old_packets_skip_ = 0;
    SwapInputBuffer(data);
    return;
  }

  const size_t input_buffer_0_size = data->input_buffer_0_packet_count * kBytesPerPacket;
  const size_t input_buffer_1_size = data->input_buffer_1_packet_count * kBytesPerPacket;
  const size_t current_input_size = data->current_buffer ? input_buffer_1_size
                                                        : input_buffer_0_size;
  const size_t current_input_packet_count = current_input_size / kBytesPerPacket;
  const bool is_streaming =
      data->input_buffer_0_packet_count == 1 && data->input_buffer_1_packet_count == 1;

  uint8_t* output_buffer = memory()->TranslatePhysical(data->output_buffer_ptr);
  const uint32_t output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const uint32_t output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const uint32_t output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.set_read_offset(output_read_offset);
  output_rb.set_write_offset(output_write_offset);

  const size_t frame_byte_count = size_t(kBytesPerFrameChannel) << data->is_stereo;
  size_t output_remaining_bytes = output_rb.write_count();
  output_remaining_bytes -= output_remaining_bytes % frame_byte_count;

  while (output_remaining_bytes > 0) {
    if (!data->IsAnyInputBufferValid()) {
      break;
    }

    bool reuse_input_buffer = TrySetupNextLoopOld(data, false);
    int packet_idx = -1;
    int frame_idx = -1;
    int frame_count = 0;
    uint8_t* packet = nullptr;
    bool frame_last_split = false;

    BitStream stream(current_input_buffer, current_input_size * 8);
    stream.SetOffset(data->input_buffer_read_offset);

    if (data->input_buffer_read_offset > current_input_size * 8) {
      REXAPU_ERROR("XmaContext {} old: input offset {} exceeds buffer size {}", id(),
                   uint32_t(data->input_buffer_read_offset), current_input_size * 8);
      SwapInputBuffer(data);
      return;
    }

    if (old_packets_skip_ > 0) {
      packet_idx =
          GetFramePacketNumberOld(current_input_buffer, current_input_size,
                                  data->input_buffer_read_offset);
      if (packet_idx < 0) {
        return;
      }
      while (old_packets_skip_ > 0) {
        old_packets_skip_--;
        packet_idx++;
        if (static_cast<size_t>(packet_idx) >= current_input_packet_count) {
          if (!reuse_input_buffer) {
            reuse_input_buffer = TrySetupNextLoopOld(data, true);
          }
          if (!reuse_input_buffer) {
            if (is_streaming) {
              SwapInputBuffer(data);
            } else {
              old_is_stream_done_ = true;
            }
          }
          return;
        }
      }
      data->input_buffer_read_offset = packet_idx * kBitsPerPacket;
    }

    if (old_split_frame_len_) {
      packet_idx =
          GetFramePacketNumberOld(current_input_buffer, current_input_size,
                                  data->input_buffer_read_offset);
      if (packet_idx < 0) {
        return;
      }
      packet = current_input_buffer + packet_idx * kBytesPerPacket;
      std::tie(frame_count, frame_last_split) = GetPacketFrameCountOld(packet);
      frame_idx = -1;

      stream = BitStream(current_input_buffer, (packet_idx + 1) * kBitsPerPacket);
      stream.SetOffset(packet_idx * kBitsPerPacket + kBitsPerPacketHeader);

      if (old_split_frame_len_ > xma::kMaxFrameLength) {
        const auto offset = stream.offset_bits();
        stream.Copy(xma_frame_.data() + 1 +
                        ((old_split_frame_len_partial_ + old_split_frame_padding_start_) / 8),
                    kBitsPerFrameHeader - old_split_frame_len_partial_);
        stream.SetOffset(offset);
        BitStream slen(xma_frame_.data() + 1,
                       kBitsPerFrameHeader + old_split_frame_padding_start_);
        slen.Advance(old_split_frame_padding_start_);
        old_split_frame_len_ = static_cast<uint32_t>(slen.Read(kBitsPerFrameHeader));
      }

      stream.Copy(xma_frame_.data() + 1 +
                      ((old_split_frame_len_partial_ + old_split_frame_padding_start_) / 8),
                  old_split_frame_len_ - old_split_frame_len_partial_);
    } else {
      if (data->input_buffer_read_offset % kBitsPerPacket == 0) {
        const int packet_number =
            GetFramePacketNumberOld(current_input_buffer, current_input_size,
                                    data->input_buffer_read_offset);
        if (packet_number < 0) {
          return;
        }

        const uint32_t first_frame_offset =
            xma::GetPacketFrameOffset(current_input_buffer + kBytesPerPacket * packet_number);
        if (first_frame_offset > kBitsPerPacket) {
          SwapInputBuffer(data);
          return;
        }
        data->input_buffer_read_offset += first_frame_offset;
      }

      if (!ValidFrameOffsetOld(current_input_buffer, current_input_size,
                               data->input_buffer_read_offset)) {
        REXAPU_NOISY_DEBUG("XmaContext {} old: invalid read offset {}", id(),
                           uint32_t(data->input_buffer_read_offset));
        SwapInputBuffer(data);
        return;
      }

      std::tie(packet_idx, frame_idx) =
          GetFrameNumberOld(current_input_buffer, current_input_size,
                            data->input_buffer_read_offset);
      if (packet_idx < 0 || frame_idx < 0) {
        return;
      }
      packet = current_input_buffer + packet_idx * kBytesPerPacket;
      std::tie(frame_count, frame_last_split) = GetPacketFrameCountOld(packet);
      if (frame_count < 0) {
        return;
      }

      PrepareDecoder(data->sample_rate, bool(data->is_stereo));

      const bool frame_is_split = frame_last_split && (frame_idx >= frame_count - 1);
      stream = BitStream(current_input_buffer, (packet_idx + 1) * kBitsPerPacket);
      stream.SetOffset(data->input_buffer_read_offset);
      old_split_frame_len_partial_ = static_cast<uint32_t>(stream.BitsRemaining());
      if (old_split_frame_len_partial_ >= kBitsPerFrameHeader) {
        old_split_frame_len_ = static_cast<uint32_t>(stream.Peek(kBitsPerFrameHeader));
      } else {
        old_split_frame_len_ = xma::kMaxFrameLength + 1;
      }

      xma_frame_.fill(0);
      const uint32_t bits_to_copy = std::min(old_split_frame_len_, old_split_frame_len_partial_);
      old_split_frame_padding_start_ =
          static_cast<uint8_t>(stream.Copy(xma_frame_.data() + 1, bits_to_copy));

      if (frame_is_split) {
        old_packets_skip_ = xma::GetPacketSkipCount(packet) + 1;
        while (old_packets_skip_ > 0) {
          old_packets_skip_--;
          packet_idx++;
          if (static_cast<size_t>(packet_idx) >= current_input_packet_count) {
            if (!reuse_input_buffer) {
              reuse_input_buffer = TrySetupNextLoopOld(data, true);
            }
            if (!reuse_input_buffer) {
              if (is_streaming) {
                SwapInputBuffer(data);
              } else {
                old_is_stream_done_ = true;
              }
            }
            return;
          }
        }
        data->input_buffer_read_offset = packet_idx * kBitsPerPacket;
        continue;
      }
    }

    av_packet_->data = xma_frame_.data();
    av_packet_->size = static_cast<int>(
        1 + ((old_split_frame_padding_start_ + old_split_frame_len_) / 8) +
        (((old_split_frame_padding_start_ + old_split_frame_len_) % 8) ? 1 : 0));
    const auto padding_end =
        av_packet_->size * 8 - (8 + old_split_frame_padding_start_ + old_split_frame_len_);
    if (padding_end >= 8) {
      return;
    }
    xma_frame_[0] =
        ((old_split_frame_padding_start_ & 7) << 5) | ((padding_end & 7) << 2);

    old_split_frame_len_ = 0;
    old_split_frame_len_partial_ = 0;
    old_split_frame_padding_start_ = 0;

    int ret = avcodec_send_packet(av_context_, av_packet_);
    if (ret < 0) {
      return;
    }
    ret = avcodec_receive_frame(av_context_, av_frame_);
    if (ret == AVERROR(EAGAIN)) {
      return;
    }
    if (ret < 0) {
      char errbuf[AV_ERROR_MAX_STRING_SIZE];
      av_strerror(ret, errbuf, sizeof(errbuf));
      REXAPU_ERROR("XmaContext {} old: decoding failed: {} ({})", id(), errbuf, ret);
      data->parser_error_status = 4;
      SwapInputBuffer(data);
      return;
    }

    ConvertFrame(reinterpret_cast<const uint8_t**>(&av_frame_->data), bool(data->is_stereo),
                 raw_frame_.data());

    output_rb.Write(raw_frame_.data(), frame_byte_count);
    output_remaining_bytes -= frame_byte_count;
    data->output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;

    uint32_t offset = std::max(kBitsPerPacketHeader, data->input_buffer_read_offset);
    offset = static_cast<uint32_t>(
        GetNextFrameOld(current_input_buffer, current_input_size, offset));

    if (frame_idx + 1 >= frame_count) {
      old_packets_skip_ = xma::GetPacketSkipCount(packet) + 1;
      while (old_packets_skip_ > 0) {
        old_packets_skip_--;
        packet_idx++;
        if (static_cast<size_t>(packet_idx) >= current_input_packet_count) {
          if (!reuse_input_buffer) {
            reuse_input_buffer = TrySetupNextLoopOld(data, true);
          }
          if (!reuse_input_buffer) {
            if (is_streaming) {
              SwapInputBuffer(data);
              data->input_buffer_read_offset = GetPacketFirstFrameOffsetOld(data);
            } else {
              old_is_stream_done_ = true;
            }
            if (output_rb.write_offset() == output_rb.read_offset()) {
              data->output_buffer_valid = 0;
            }
          }
          return;
        }
      }
      packet = current_input_buffer + packet_idx * kBytesPerPacket;
      offset = xma::GetPacketFrameOffset(packet) + packet_idx * kBitsPerPacket;
    }

    if (offset == 0 || frame_idx == -1) {
      if (static_cast<size_t>(packet_idx) >= current_input_packet_count) {
        if (!reuse_input_buffer) {
          reuse_input_buffer = TrySetupNextLoopOld(data, true);
        }
        if (!reuse_input_buffer) {
          if (is_streaming) {
            SwapInputBuffer(data);
          } else {
            old_is_stream_done_ = true;
          }
        }
        break;
      }
      offset = xma::GetPacketFrameOffset(packet) + packet_idx * kBitsPerPacket;
    }

    if (offset <= data->input_buffer_read_offset) {
      REXAPU_NOISY_DEBUG("XmaContext {} old: non-advancing offset {} <= {}", id(), offset,
                         uint32_t(data->input_buffer_read_offset));
      return;
    }
    data->input_buffer_read_offset = offset;
  }

  if (output_rb.write_offset() == output_rb.read_offset()) {
    data->output_buffer_valid = 0;
  }
}

void XmaContext::ConvertFrame(const uint8_t** samples, bool is_two_channel,
                              uint8_t* output_buffer) {
  // Loop through every sample, convert and drop it into the output array.
  // If more than one channel, we need to interleave the samples from each
  // channel next to each other. Always saturate because FFmpeg output is
  // not limited to [-1, 1] (for example 1.095 as seen in 5454082B).
  constexpr float scale = (1 << 15) - 1;
  auto out = reinterpret_cast<int16_t*>(output_buffer);

  // For testing of vectorized versions, stereo audio is common in 4D5307E6,
  // since the first menu frame; the intro cutscene also has more than 2
  // channels.
#if REX_ARCH_AMD64
  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const float*>(samples[0]);
  const __m128 scale_mm = _mm_set1_ps(scale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const float*>(samples[1]);
    const __m128i shufmask = _mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      // Load 8 samples, 4 for each channel.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_1[i]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Interleave channels and byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 4] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i * 2]), out_mm);
    }
  } else {
    const __m128i shufmask = _mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 8) {
      // Load 8 samples, as [in_channel_0 + i * 4] and
      // [in_channel_0 + i * 4 + 16] movups.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_0[i + 4]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 2] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i]), out_mm);
    }
  }
#else
  uint32_t o = 0;
  for (uint32_t i = 0; i < kSamplesPerFrame; i++) {
    for (uint32_t j = 0; j <= uint32_t(is_two_channel); j++) {
      // Select the appropriate array based on the current channel.
      auto in = reinterpret_cast<const float*>(samples[j]);

      // Raw samples sometimes aren't within [-1, 1]
      float scaled_sample = rex::clamp_float(in[i], -1.0f, 1.0f) * scale;

      // Convert the sample and output it in big endian.
      auto sample = static_cast<int16_t>(scaled_sample);
      out[o++] = rex::byte_swap(sample);
    }
  }
#endif
}

bool XmaContext::DumpOpen(uint32_t rate, uint32_t channels) {
  if (!dump_) {
    dump_ = std::make_unique<DumpState>();
  }
  DumpState& d = *dump_;
  d.session = dump::NextSession();
  d.rate = rate;
  d.channels = channels;
  d.stem = dump::Dir() + "xma_ctx" + std::to_string(id_) + "_s" + std::to_string(d.session);
  d.first_us = dump::NowUs();
  d.in_total_packets = 0;
  d.blocks.clear();
  for (int b = 0; b < 2; ++b) {
    d.in_hash[b] = 0;
    d.in_ptr[b] = 0;
    d.in_packets[b] = 0;
  }
  d.json_flushes = 0;
  d.opened = d.pcm.Open(d.stem + ".wav", 1, static_cast<uint16_t>(channels), rate, 16) &&
             d.input.Open(d.stem + ".xma");
  if (!d.opened) {
    d.pcm.Close();
    d.input.Close();
  } else {
    DumpWriteJson();
  }
  return d.opened;
}

void XmaContext::DumpInputBuffers(const XMA_CONTEXT_DATA& data) {
  if (!dump::DumpEnabled()) {
    return;
  }
  for (uint8_t b = 0; b < 2; ++b) {
    if (!data.IsInputBufferValid(b)) {
      continue;
    }
    const uint32_t ptr = data.GetInputBufferAddress(b);
    const uint32_t packets = data.GetInputBufferPacketCount(b);
    if (!ptr || !packets) {
      continue;
    }
    const uint8_t* bytes = memory()->TranslatePhysical(ptr);
    const size_t size = static_cast<size_t>(packets) * kBytesPerPacket;
    uint64_t hash = dump::Fnv1a(bytes, std::min<size_t>(size, 4096));
    if (size > 4096) {
      hash = dump::Fnv1a(bytes + size - 4096, 4096, hash);
    }
    hash ^= size;
    if (dump_ && dump_->opened && dump_->in_ptr[b] == ptr && dump_->in_packets[b] == packets &&
        dump_->in_hash[b] == hash) {
      continue;  // the same buffer as the last time
    }
    if (!(dump_ && dump_->opened) &&
        !DumpOpen(GetSampleRate(data.sample_rate), data.is_stereo ? 2 : 1)) {
      return;
    }
    DumpState& d = *dump_;
    d.in_ptr[b] = ptr;
    d.in_packets[b] = packets;
    d.in_hash[b] = hash;
    d.input.Write(bytes, size);
    d.in_total_packets += packets;
    d.blocks += "[" + std::to_string(dump::NowUs()) + "," + std::to_string(b) + "," +
                std::to_string(ptr) + "," + std::to_string(packets) + "],";
  }
}

void XmaContext::DumpPcm(const uint8_t* big_endian_samples, size_t bytes,
                         const XMA_CONTEXT_DATA& data) {
  if (!dump::DumpEnabled()) {
    return;
  }
  const uint32_t rate = GetSampleRate(data.sample_rate);
  const uint32_t channels = data.is_stereo ? 2 : 1;
  if (dump_ && dump_->opened && (dump_->rate != rate || dump_->channels != channels)) {
    DumpClose();  // the context changed format in the middle of a stream: a new file
  }
  if (!(dump_ && dump_->opened) && !DumpOpen(rate, channels)) {
    return;
  }
  uint8_t chunk[1024];
  for (size_t offset = 0; offset + 1 < bytes; offset += sizeof(chunk)) {
    const size_t n = std::min(sizeof(chunk), (bytes - offset) & ~static_cast<size_t>(1));
    for (size_t i = 0; i < n; i += 2) {
      chunk[i] = big_endian_samples[offset + i + 1];
      chunk[i + 1] = big_endian_samples[offset + i];
    }
    dump_->pcm.Write(chunk, n);
  }
  // The .json follows the .wav (which is a valid file after every block): a stream that is still
  // open when the game exits, which skips every destructor, has both.
  if (dump_->pcm.flushes() != dump_->json_flushes) {
    dump_->json_flushes = dump_->pcm.flushes();
    DumpWriteJson();
  }
}

void XmaContext::DumpWriteJson() {
  if (!dump_ || !dump_->opened) {
    return;
  }
  DumpState& d = *dump_;
  const uint64_t pcm_bytes = d.pcm.data_bytes();
  std::string blocks = d.blocks;
  if (!blocks.empty()) {
    blocks.pop_back();
  }
  const std::string json = "{\"ctx\":" + std::to_string(id_) + ",\"session\":" + std::to_string(d.session) +
                           ",\"rate\":" + std::to_string(d.rate) + ",\"channels\":" + std::to_string(d.channels) +
                           ",\"first_us\":" + std::to_string(d.first_us) + ",\"last_us\":" +
                           std::to_string(dump::NowUs()) + ",\"pcm_bytes\":" + std::to_string(pcm_bytes) +
                           ",\"in_packets\":" + std::to_string(d.in_total_packets) + ",\"blocks\":[" + blocks +
                           "]}\n";
  if (std::FILE* f = std::fopen((d.stem + ".json").c_str(), "wb")) {
    std::fwrite(json.data(), 1, json.size(), f);
    std::fclose(f);
  }
}

void XmaContext::DumpClose() {
  if (!dump_ || !dump_->opened) {
    return;
  }
  DumpState& d = *dump_;
  d.pcm.Close();
  d.input.Close();
  DumpWriteJson();
  d.opened = false;
}

}  // namespace rex::audio
