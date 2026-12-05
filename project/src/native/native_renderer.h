// SPDX-License-Identifier: GPL-3.0-or-later
//
// Native renderer for the Switch port: draws the game's frames with Vulkan
// directly from the Xbox 360 GPU state the command ring leaves in the registers,
// without emulating the GPU's embedded memory (EDRAM).
//
// The design follows the native renderer of nfsmw-nx (StevensND/nfsmw-nx,
// app/src/nfsmw_nativo_*.cpp, GPL-3.0):
//   - Render targets are ordinary Vulkan images, one per EDRAM address, format,
//     pitch and sample count. Nothing is ever copied in or out of an EDRAM
//     buffer, so there are no ownership transfers.
//   - A resolve is an image copy into a texture registered at the destination
//     address. Textures fetched from that address, and the frontbuffer, use it
//     directly; the guest memory is not written.
//   - Vertex and index data are copied per submission into arenas the shaders
//     read, and deduplicated by content.
// Where nfsmw-nx uses an offline library of shaders recompiled for Need for
// Speed, this uses ReXGlue's runtime shader translator, the same one the
// emulated path uses, so the game's shaders need no preparation.
//
// Everything here runs on the thread that consumes the command ring.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include <rex/graphics/register_file.h>
#include <rex/graphics/xenos.h>

namespace rex::memory {
class Memory;
}
namespace rex::ui {
class Presenter;
}
namespace rex::ui::vulkan {
class VulkanProvider;
}

namespace p2::native {

struct RendererStats {
  // BindingReuse: hit, new, identity, descriptor generation, answers, views, expiry.
  uint64_t texture_binding_cache[7] = {};
  uint64_t texture_binding_refresh_attempts = 0, texture_binding_refresh_kept = 0;
  uint64_t draws = 0;
  uint64_t draws_skipped = 0;
  uint64_t resolves = 0;
  uint64_t pipelines_created = 0;
  uint64_t shaders_translated = 0;
  // Ring thread time spent translating shaders and creating pipelines (HANDOFF B:93).
  uint64_t translate_ns = 0;
  uint64_t pipeline_ns = 0;
  // Taken from the pipeline prewarm instead of being made on the ring.
  uint64_t prewarm_shaders = 0;
  uint64_t prewarm_pipelines = 0;
  uint64_t textures_uploaded = 0;
  uint64_t texture_bytes_uploaded = 0;
  uint64_t textures_created = 0;
  uint64_t textures_streamed = 0;
  uint64_t textures_pending = 0;
  uint64_t textures_replaced = 0;
  uint64_t vertex_bytes_copied = 0;
  uint64_t render_passes = 0;
  uint64_t submissions = 0;
  // Renderer CPU time on the ring thread (draws, resolves, swaps), and GPU
  // time of the completed submissions (raw timestamp ticks times the
  // reported period; on NVK for this GPU that reads about 1.6x low).
  uint64_t cpu_ns = 0;
  uint64_t gpu_ns = 0;
  uint64_t gpu_submissions = 0;
  // Frames (swap to swap on the ring thread) longer than 50 and 100 ms, and
  // what those frames did.
  uint64_t frames_over_50ms = 0;
  uint64_t frames_over_100ms = 0;
  uint64_t slow_frame_pipelines = 0;
  uint64_t slow_frame_shaders = 0;
  uint64_t slow_frame_uploads = 0;
  uint64_t slow_frame_render_targets = 0;
  uint64_t render_targets_created = 0;
  // How often the cached draw state and texture bindings had to be rebuilt.
  uint64_t setups_built = 0;
  uint64_t texture_bindings_built = 0;
  // Where the last frame's time went on the ring thread, for reporting slow
  // frames: waits for texture untiling, for the GPU (a submission slot or
  // stream space), for the draw recording thread, and time spent finding
  // textures; set at each swap.
  uint64_t frame_upload_wait_ns = 0;
  uint64_t frame_fence_wait_ns = 0;
  uint64_t frame_drain_wait_ns = 0;
  uint64_t frame_texture_ns = 0;
  uint64_t frame_draws = 0;
  // The part of frame_fence_wait_ns spent waiting for stream space.
  uint64_t frame_stream_wait_ns = 0;
  // Draws skipped, by reason (see SkipReason in the .cpp).
  uint64_t skipped_by_reason[16] = {};
};

// PERF pass 47: register classes for Renderer::RegisterWritten (indices below 0x4000), built at compile time from
// the comparisons the function used to make for every changed register.
inline constexpr uint8_t kRegisterState = 0, kRegisterStateHashed = 1, kRegisterIndex = 2, kRegisterIgnored = 3;
constexpr uint8_t ClassifyRegister(uint32_t index) {
  // Vertex index range and offset: system constants only.
  if (index >= 0x2100 && index <= 0x2102) return kRegisterIndex;
  // Registers written for every draw, or only read by resolves and the
  // ring, do not invalidate the render state the draws cache.
  if (index == 0x2103 || (index >= 0x21F9 && index <= 0x21FC) ||
      (index >= 0x2318 && index <= 0x231F) || index == 0x2324 || index == 0x2325 ||
      index == 0x2293 || (index >= 0x0578 && index <= 0x057F) || index == 0x01DC ||
      index == 0x01DD || (index >= 0x0A2F && index <= 0x0A31) || index == 0x0C44 ||
      index == 0x0C45 || index == 0x01C5) {
    return kRegisterIgnored;
  }
  return (index >= 0x2000 && index < 0x2400) ? kRegisterStateHashed : kRegisterState;
}
struct RegisterClassTable {
  uint8_t v[0x4000];
  constexpr RegisterClassTable() : v{} {
    for (uint32_t i = 0; i < 0x4000; ++i) v[i] = ClassifyRegister(i);
  }
};
inline constexpr RegisterClassTable kRegisterClasses{};
static_assert(kRegisterClasses.v[0x2101] == kRegisterIndex && kRegisterClasses.v[0x2103] == kRegisterIgnored &&
              kRegisterClasses.v[0x2200] == kRegisterStateHashed && kRegisterClasses.v[0x0100] == kRegisterState &&
              kRegisterClasses.v[0x0C45] == kRegisterIgnored && kRegisterClasses.v[0x2400] == kRegisterState,
              "register classes");

class Renderer {
 public:
  Renderer();
  ~Renderer();

  bool Initialize(rex::ui::vulkan::VulkanProvider* provider, rex::memory::Memory* memory,
                  rex::graphics::RegisterFile* regs);
  void Shutdown();

  // PM4_IM_LOAD / IM_LOAD_IMMEDIATE: the microcode in guest byte order.
  // guest_address is where the microcode lives (0 when it came in the packet).
  void LoadShader(rex::graphics::xenos::ShaderType type, const uint32_t* ucode_big_endian,
                  uint32_t dword_count, uint32_t guest_address);

  // A draw in the color/depth EDRAM modes. index_words holds the indices of an
  // immediate-index draw (DRAW_INDX with the indices in the packet), already in
  // host byte order; null otherwise.
  void Draw(const uint32_t* immediate_indices, uint32_t immediate_index_words);

  // A draw in the copy EDRAM mode: resolve and/or clear.
  void Resolve();

  // Asynchronous native sample queries. Guest counters complete after a GPU fence.
  bool OcclusionQueryEvent(uint32_t address, bool end);
  // Last measured samples of a query (end) address; false if none (2026-11-04, B-007).
  bool OcclusionLastSamples(uint32_t address, uint32_t& samples) const;
  // B-007: Xenos VIZ queries (PM4_VIZ_QUERY) measured like occlusion queries; draws conditional on one are dropped
  // when its last measured result was 0 samples.
  void VizBegin(uint32_t id);
  void VizEnd(uint32_t id);
  bool VizHidden(uint32_t id) const;
  void PollOcclusionQueries(bool demand = false);
  bool IsOcclusionResultAddress(uint32_t address) const;

  // PM4_XE_SWAP. Presents the texture resolved at the frontbuffer address.
  void Swap(rex::ui::Presenter* presenter, uint32_t frontbuffer_address, uint32_t width,
            uint32_t height);

  // Loads the driver's compiled pipelines saved by an earlier session, and
  // saves them there as new ones appear. Call before the guest starts.
  void InitializeDriverCache(const std::filesystem::path& cache_root, uint32_t title_id);
  // Water diagnostic (HANDOFF B:100): the command processor keeps a packet history while this is
  // on, and logs it when the water simulation draw has been dumped.
  bool water_dump_enabled() const;
  bool TakePacketTraceRequest();

  // The 256-entry gamma ramp, as the DC_LUT_30_COLOR register packs it.
  void SetGammaRamp256(const uint32_t* entries);

  const RendererStats& stats() const { return stats_; }
  // Lets the draw recording thread catch up: the ring thread is about to wait.
  void KickRecorder();
  // Submits what has been recorded so far, so the GPU works while the ring
  // thread waits (the frame rate cap holds a frame before presenting it).
  void Flush();
  // The textures uploaded most since the last call (TextureCache).
  std::string TakeTextureUploadReport();

  // Called for every register the command ring writes, so constant uploads
  // can be reused while their registers stay unchanged.
  void RegisterWritten(uint32_t index, uint32_t old_value, uint32_t new_value) {
    if (index >= 0x4000) {
      if (index < 0x4400) {
        ++vs_float_generation_;
      } else if (index < 0x4800) {
        ++ps_float_generation_;
      } else if (index < 0x48C0) {
        ++fetch_generation_;
        const uint32_t slot = (index - 0x4800) / 6;
        uint32_t slot_bit = 1u << slot;
        texture_fetch_dirty_ |= slot_bit;
        vertex_fetch_dirty_ |= slot_bit;
        tb_key_dirty_ |= slot_bit;
        ++fetch_slot_gen_[slot];
      } else if (index < 0x4928) {
        ++bool_loop_generation_;
      } else {
        ++state_generation_;
      }
      return;
    }
    // PERF pass 47: one table load instead of the range comparisons (same classes, see ClassifyRegister).
    const uint8_t register_class = kRegisterClasses.v[index];
    if (register_class == kRegisterIndex) {
      // Vertex index range and offset: system constants only.
      ++index_generation_;
      return;
    }
    if (register_class == kRegisterIgnored) return;
    ++state_generation_;
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
    ++state_change_counts_[index];
#endif
    // The render state is the context block; its hash is kept up to date one
    // register at a time (each register contributes Mix(index, value), and
    // an XOR swaps the old contribution for the new one).
    if (register_class == kRegisterStateHashed) {
      state_hash_ ^= Mix(index, old_value) ^ Mix(index, new_value);
    }
  }

  // A block of shader constant registers (0x4000-0x4927) written: the same
  // bookkeeping as RegisterWritten for each changed one, done once.
  void ConstantsWritten(bool vs_float, bool ps_float, uint32_t fetch_slots, bool bool_loop) {
    if (vs_float) ++vs_float_generation_;
    if (ps_float) ++ps_float_generation_;
    if (fetch_slots) {
      ++fetch_generation_;
      texture_fetch_dirty_ |= fetch_slots;
      vertex_fetch_dirty_ |= fetch_slots;
      tb_key_dirty_ |= fetch_slots;
      uint32_t rem = fetch_slots;
      while (rem) {
        const uint32_t s = uint32_t(__builtin_ctz(rem));
        rem &= rem - 1;
        ++fetch_slot_gen_[s];
      }
    }
    if (bool_loop) ++bool_loop_generation_;
  }

  static uint64_t Mix(uint32_t index, uint32_t value) {
    if (!value) {
      return 0;
    }
    uint64_t x = (uint64_t(index) << 32) | value;
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
  }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  RendererStats stats_;

 public:
  // Bumped by every register write that can change how a draw renders.
  uint64_t state_generation_ = 1;
  // Hash of the render state registers (all zero at the start: hash 0).
  uint64_t state_hash_ = 0;
  // Which registers changed the render state, for the report.
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
  uint32_t state_change_counts_[0x4000] = {};
#endif
  // Fetch constant slots (6 registers each) written since the renderer last
  // looked at them, for textures and for vertex buffers.
  uint32_t texture_fetch_dirty_ = ~0u;
  uint32_t vertex_fetch_dirty_ = ~0u;
  // PERF pass 53 (R-2): fetch slots written since the texture-binding key memo last read them (only that memo
  // clears bits). Set in the same places as texture_fetch_dirty_.
  uint32_t tb_key_dirty_ = ~0u;
  uint64_t fetch_slot_gen_[32] = {};
  uint64_t index_generation_ = 1;
  uint64_t vs_float_generation_ = 1;
  uint64_t ps_float_generation_ = 1;
  uint64_t fetch_generation_ = 1;
  uint64_t bool_loop_generation_ = 1;
};

}  // namespace p2::native
