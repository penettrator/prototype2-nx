// SPDX-License-Identifier: GPL-3.0-or-later
//
// Textures for the native renderer. See native_textures.h for the design.
//
// Every image here is kept in VK_IMAGE_LAYOUT_GENERAL once written, so the
// descriptors never need to know where an image came from. On this GPU the
// layout has no cost.

#include "native_textures.h"
#include "texture_eviction.h"
#include "staging_reuse_pool.h"
#include "staging_reuse_stats.h"
#include "native_vk_extra.h"
#include "native_hash.h"
#include "composite_tile_index.h"

#include <algorithm>
#include <array>
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
#include <chrono>
#endif
#include <cstdio>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <unordered_map>
#include <mutex>
#include <thread>
#include <unordered_set>

#if defined(__SWITCH__)
extern "C" {
#include <switch/kernel/svc.h>
}
#endif

#include <fmt/format.h>
#include <xxhash.h>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/graphics/pipeline/texture/conversion.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/system/xmemory.h>
#include <rex/ui/vulkan/util.h>

namespace p2::native {

namespace xenos = rex::graphics::xenos;
namespace texture_util = rex::graphics::texture_util;
namespace texture_conversion = rex::graphics::texture_conversion;
using rex::graphics::FormatInfo;
using rex::ui::vulkan::VulkanDevice;

namespace {

// How guest texels become host texels.
enum class Conversion : uint8_t {
  kUnsupported,
  // Byte order swap only.
  kCopy,
  // 16-bit packed with red in the low bits: red and blue fields swapped into
  // the Vulkan packed layout.
  kSwapRB565,
  kSwapRB1555,
  // RGBA4 with red in the low bits into Vulkan B4G4R4A4 (blue in the high bits).
  kRGBA4ToBGRA4,
  // Unsigned 10:11:11 and 11:11:10 (red first) into RGBA16 UNORM.
  kR10G11B11ToRGBA16,
  kR11G11B10ToRGBA16,
  // 4x4 blocks decompressed into R8G8 texels.
  kCTX1,
  // 4x4 4-bit alpha blocks into BC2 blocks with black color.
  kDXT3A,
};

struct HostFormat {
  VkFormat unorm = VK_FORMAT_UNDEFINED;
  VkFormat snorm = VK_FORMAT_UNDEFINED;
  Conversion conversion = Conversion::kUnsupported;
  // The host components for the guest components XYZW, in the xenos swizzle
  // encoding. From ReXGlue's VulkanTextureCache::kBestHostFormats.
  uint32_t swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  // The host image is block-compressed with the same 4x4 blocks as the guest.
  bool compressed = false;
  // Host bytes per guest block for the uncompressed conversions that change
  // the size (0 = same as the guest).
  uint32_t host_bytes_per_texel = 0;
};

constexpr uint32_t kSwizzleRRRR = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
constexpr uint32_t kSwizzleRGGG = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
constexpr uint32_t kSwizzleRGBB = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBB;
constexpr uint32_t kSwizzleRGBA = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;

HostFormat GetHostFormat(xenos::TextureFormat format) {
  using F = xenos::TextureFormat;
  HostFormat h;
  switch (format) {
    case F::k_8:
    case F::k_8_A:
    case F::k_8_B:
      h = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, Conversion::kCopy, kSwizzleRRRR};
      break;
    case F::k_1_5_5_5:
      h = {VK_FORMAT_A1R5G5B5_UNORM_PACK16, VK_FORMAT_UNDEFINED, Conversion::kSwapRB1555,
           kSwizzleRGBA};
      break;
    case F::k_5_6_5:
      h = {VK_FORMAT_R5G6B5_UNORM_PACK16, VK_FORMAT_UNDEFINED, Conversion::kSwapRB565,
           kSwizzleRGBB};
      break;
    case F::k_8_8_8_8:
    case F::k_8_8_8_8_A:
    case F::k_8_8_8_8_AS_16_16_16_16:
      h = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, Conversion::kCopy, kSwizzleRGBA};
      break;
    case F::k_2_10_10_10:
    case F::k_2_10_10_10_AS_16_16_16_16:
      h = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_UNDEFINED, Conversion::kCopy,
           kSwizzleRGBA};
      break;
    case F::k_8_8:
      h = {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, Conversion::kCopy, kSwizzleRGGG};
      break;
    case F::k_4_4_4_4:
      h = {VK_FORMAT_B4G4R4A4_UNORM_PACK16, VK_FORMAT_UNDEFINED, Conversion::kRGBA4ToBGRA4,
           kSwizzleRGBA};
      break;
    case F::k_10_11_11:
    case F::k_10_11_11_AS_16_16_16_16:
      h = {VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_UNDEFINED, Conversion::kR10G11B11ToRGBA16,
           kSwizzleRGBB, false, 8};
      break;
    case F::k_11_11_10:
    case F::k_11_11_10_AS_16_16_16_16:
      h = {VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_UNDEFINED, Conversion::kR11G11B10ToRGBA16,
           kSwizzleRGBB, false, 8};
      break;
    case F::k_DXT1:
    case F::k_DXT1_AS_16_16_16_16:
      h = {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGBA,
           true};
      break;
    case F::k_DXT2_3:
    case F::k_DXT2_3_AS_16_16_16_16:
      h = {VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGBA, true};
      break;
    case F::k_DXT4_5:
    case F::k_DXT4_5_AS_16_16_16_16:
      h = {VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGBA, true};
      break;
    case F::k_DXN:
      h = {VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC5_SNORM_BLOCK, Conversion::kCopy, kSwizzleRGGG,
           true};
      break;
    case F::k_DXT5A:
      h = {VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC4_SNORM_BLOCK, Conversion::kCopy, kSwizzleRRRR,
           true};
      break;
    case F::k_DXT3A:
      // The alpha of a BC2 block: all four components read it.
      h = {VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_UNDEFINED, Conversion::kDXT3A,
           XE_GPU_MAKE_TEXTURE_SWIZZLE(A, A, A, A), true};
      break;
    case F::k_CTX1:
      h = {VK_FORMAT_R8G8_UNORM, VK_FORMAT_UNDEFINED, Conversion::kCTX1, kSwizzleRGGG, false, 2};
      break;
    case F::k_16:
      h = {VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, Conversion::kCopy, kSwizzleRRRR};
      break;
    case F::k_16_16:
      h = {VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, Conversion::kCopy, kSwizzleRGGG};
      break;
    case F::k_16_16_16_16:
      h = {VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, Conversion::kCopy,
           kSwizzleRGBA};
      break;
    case F::k_16_EXPAND:
    case F::k_16_FLOAT:
      h = {VK_FORMAT_R16_SFLOAT, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRRRR};
      break;
    case F::k_16_16_EXPAND:
    case F::k_16_16_FLOAT:
      h = {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGGG};
      break;
    case F::k_16_16_16_16_EXPAND:
    case F::k_16_16_16_16_FLOAT:
      h = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGBA};
      break;
    case F::k_32_FLOAT:
      h = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRRRR};
      break;
    case F::k_32_32_FLOAT:
      h = {VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGGG};
      break;
    case F::k_32_32_32_32_FLOAT:
      h = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_UNDEFINED, Conversion::kCopy, kSwizzleRGBA};
      break;
    default:
      break;
  }
  return h;
}

VkComponentSwizzle ComponentSwizzle(uint32_t swizzle, uint32_t component) {
  switch ((swizzle >> (3 * component)) & 0b111) {
    case 0:
      return VK_COMPONENT_SWIZZLE_R;
    case 1:
      return VK_COMPONENT_SWIZZLE_G;
    case 2:
      return VK_COMPONENT_SWIZZLE_B;
    case 3:
      return VK_COMPONENT_SWIZZLE_A;
    case 5:
      return VK_COMPONENT_SWIZZLE_ONE;
    default:
      return VK_COMPONENT_SWIZZLE_ZERO;
  }
}

// TextureCache::GuestToHostSwizzle in ReXGlue.
uint32_t GuestToHostSwizzle(uint32_t guest_swizzle, uint32_t host_format_swizzle) {
  uint32_t host_swizzle = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    uint32_t guest_component = (guest_swizzle >> (3 * i)) & 0b111;
    uint32_t host_component;
    if (guest_component >= xenos::XE_GPU_TEXTURE_SWIZZLE_0) {
      host_component = guest_component & 0b101;
    } else {
      host_component = (host_format_swizzle >> (3 * guest_component)) & 0b111;
    }
    host_swizzle |= host_component << (3 * i);
  }
  return host_swizzle;
}

// The part of a fetch constant that decides the texture's layout, hashed with
// the guest data to identify an image.
struct TextureLayoutKey {
  uint32_t base_page;
  uint32_t mip_page;
  uint32_t width_minus_1;
  uint32_t height_minus_1;
  uint32_t depth_or_array_size_minus_1;
  uint32_t pitch;
  uint32_t mip_max_level;
  uint32_t format;
  uint32_t dimension;
  uint32_t endianness;
  uint32_t tiled;
  uint32_t packed_mips;
};

// The byte at logical address a of swapped guest memory is at physical
// address a ^ SwapXor(endian): the swaps exchange bytes within aligned 16- or
// 32-bit words.
inline uint32_t SwapXor(xenos::Endian endian) {
  switch (endian) {
    case xenos::Endian::k8in16:
      return 1;
    case xenos::Endian::k8in32:
      return 3;
    case xenos::Endian::k16in32:
      return 2;
    default:
      return 0;
  }
}

void ConvertBlock(Conversion conversion, xenos::Endian endian, uint8_t* out, const uint8_t* in,
                  uint32_t guest_bytes, uint32_t out_row_pitch) {
  switch (conversion) {
    case Conversion::kCopy:
      if (guest_bytes < 4 && endian != xenos::Endian::kNone) {
        // Smaller than the swap unit: CopySwapBlock swaps whole units and
        // copied nothing, leaving these texels as whatever the staging
        // memory held. Gather each byte from where the swap puts it; `in`
        // is at a guest_bytes-aligned offset from the 4 KB-aligned base.
        const uintptr_t x = SwapXor(endian);
        for (uint32_t i = 0; i < guest_bytes; ++i) {
          out[i] = *reinterpret_cast<const uint8_t*>((reinterpret_cast<uintptr_t>(in) + i) ^ x);
        }
      } else {
        texture_conversion::CopySwapBlock(endian, out, in, guest_bytes);
      }
      break;
    case Conversion::kSwapRB565: {
      uint16_t v;
      texture_conversion::CopySwapBlock(endian, &v, in, 2);
      v = uint16_t(((v & 0x1F) << 11) | (v & 0x7E0) | (v >> 11));
      std::memcpy(out, &v, 2);
    } break;
    case Conversion::kSwapRB1555: {
      uint16_t v;
      texture_conversion::CopySwapBlock(endian, &v, in, 2);
      v = uint16_t((v & 0x83E0) | ((v & 0x1F) << 10) | ((v >> 10) & 0x1F));
      std::memcpy(out, &v, 2);
    } break;
    case Conversion::kRGBA4ToBGRA4: {
      uint16_t v;
      texture_conversion::CopySwapBlock(endian, &v, in, 2);
      uint32_t r = v & 0xF, g = (v >> 4) & 0xF, b = (v >> 8) & 0xF, a = v >> 12;
      v = uint16_t((b << 12) | (g << 8) | (r << 4) | a);
      std::memcpy(out, &v, 2);
    } break;
    case Conversion::kR10G11B11ToRGBA16:
    case Conversion::kR11G11B10ToRGBA16: {
      uint32_t v;
      texture_conversion::CopySwapBlock(endian, &v, in, 4);
      uint32_t r, g, b;
      uint16_t o[4];
      if (conversion == Conversion::kR10G11B11ToRGBA16) {
        r = v & 0x3FF;
        g = (v >> 10) & 0x7FF;
        b = v >> 21;
        o[0] = uint16_t(r * 65535 / 0x3FF);
        o[1] = uint16_t(g * 65535 / 0x7FF);
        o[2] = uint16_t(b * 65535 / 0x7FF);
      } else {
        r = v & 0x7FF;
        g = (v >> 11) & 0x7FF;
        b = v >> 22;
        o[0] = uint16_t(r * 65535 / 0x7FF);
        o[1] = uint16_t(g * 65535 / 0x7FF);
        o[2] = uint16_t(b * 65535 / 0x3FF);
      }
      o[3] = 0xFFFF;
      std::memcpy(out, o, 8);
    } break;
    case Conversion::kCTX1:
      texture_conversion::ConvertTexelCTX1ToR8G8(endian, out, in, out_row_pitch);
      break;
    case Conversion::kDXT3A:
      texture_conversion::ConvertTexelDXT3AToDXT3(endian, out, in, 16);
      break;
    default:
      break;
  }
}

}  // namespace

// Host layout of one level: every layer tightly packed, rows in whole blocks.
struct LevelLayout {
  uint32_t width, height;       // texels
  uint32_t blocks_x, blocks_y;  // guest blocks
  uint32_t host_row_bytes;      // one row of host blocks or texels
  uint32_t host_rows;           // rows of host blocks or texels
  VkDeviceSize offset;          // of layer 0
  VkDeviceSize layer_bytes;
  uint32_t slices;              // array layers, or (3D) depth of this level
};

// The base address of a 32x32 tile of 16-byte blocks occupies bits above
// the in-tile swizzle. Reuse the reference offsets for every such tile.
void UntileBC16Row(uint8_t* out, const uint8_t* src, uint32_t x, uint32_t y,
                   uint32_t pitch, uint32_t blocks, xenos::Endian endian) {
  static const auto offsets = [] {
    std::array<std::array<uint16_t, 32>, 32> table{};
    for (uint32_t row = 0; row < 32; ++row) {
      for (uint32_t col = 0; col < 32; ++col) {
        table[row][col] = uint16_t(texture_util::GetTiledOffset2D(col, row, 32, 4));
      }
    }
    return table;
  }();
  const auto& row = offsets[y & 31];
  const size_t pitch_tiles = (size_t(pitch) + 31) >> 5;
  size_t tile_base = ((x >> 5) + (y >> 5) * pitch_tiles) << 14;
  uint32_t column = x & 31;
  while (blocks) {
    const uint32_t count = std::min(blocks, 32u - column);
    for (uint32_t i = 0; i < count; ++i) {
      texture_conversion::CopySwapBlock(endian, out + size_t(i) * 16,
                                        src + tile_base + row[column + i], 16);
    }
    out += size_t(count) * 16;
    blocks -= count;
    tile_base += 1u << 14;
    column = 0;
  }
}

REXCVAR_DEFINE_BOOL(p2_native_untile_bc16_table, false, "Prototype2",
                    "Use a tile offset table for plain 2D textures with 16-byte BC blocks")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// Everything the untiling of one texture needs, so it can run on a worker.
struct UntileJob {
  LevelLayout levels[xenos::kTextureMaxMips];
  uint32_t level_count, layers, width, height;
  texture_util::TextureGuestLayout layout;
  const uint8_t* base_data;
  const uint8_t* mip_data;
  uint8_t* staging;
  bool tiled, host_blocks;
  bool is_3d;  // Prototype 2: 3D textures (the 32x32x32 colour grading LUT)
  xenos::Endian endianness;
  xenos::TextureFormat format;
  Conversion conversion;
  uint32_t block_width, block_height, guest_bytes_per_block, bpb_log2, host_texel_bytes;
};

void RunUntile(const UntileJob& j) {
    const auto* levels = j.levels;
    const uint32_t level_count = j.level_count, layers = j.layers, width = j.width,
                   height = j.height;
    const texture_util::TextureGuestLayout& layout = j.layout;
    const uint8_t* base_data = j.base_data;
    const uint8_t* mip_data = j.mip_data;
    uint8_t* staging = j.staging;
    const bool host_blocks = j.host_blocks;
    static const bool use_bc16_table = REXCVAR_GET(p2_native_untile_bc16_table);
    const bool untile_bc16 = use_bc16_table && j.tiled && !j.is_3d && host_blocks &&
                            j.conversion == Conversion::kCopy &&
                            j.bpb_log2 == 4 && j.guest_bytes_per_block == 16;
    if (untile_bc16) {
      [[maybe_unused]] static const bool logged = [] {
        REXLOG_WARN("[native] tiled 2D BC16 offset table active");
        return true;
      }();
    }
    const xenos::TextureFormat format = j.format;
    const uint32_t block_width = j.block_width, block_height = j.block_height,
                   guest_bytes_per_block = j.guest_bytes_per_block, bpb_log2 = j.bpb_log2,
                   host_texel_bytes = j.host_texel_bytes;
    for (uint32_t level = 0; level < level_count; ++level) {
      const LevelLayout& l = levels[level];
      // Which storage holds this level, and where in it.
      const uint8_t* level_source;
      const texture_util::TextureGuestLayout::Level* guest_level;
      bool is_packed = layout.packed_level != UINT32_MAX && level >= layout.packed_level;
      if (level == 0) {
        level_source = base_data;
        guest_level = &layout.base;
      } else {
        uint32_t stored = is_packed ? layout.packed_level : level;
        level_source = mip_data ? mip_data + layout.mip_offsets_bytes[stored] : nullptr;
        guest_level = &layout.mips[stored];
      }
      uint32_t offset_x_blocks = 0, offset_y_blocks = 0, offset_z = 0;
      if (is_packed) {
        texture_util::GetPackedMipOffset(width, height, j.is_3d ? layers : 1, format, level,
                                         offset_x_blocks, offset_y_blocks, offset_z);
      }
      uint32_t row_pitch_bytes = guest_level->row_pitch_bytes;
      uint32_t pitch_blocks = row_pitch_bytes >> bpb_log2;
      // Tiled memory keeps aligned runs of blocks contiguous: 16 bytes, or 8
      // blocks of one byte. A plain copy moves a whole run per tiled-offset
      // computation instead of one block, 4 times fewer for 32-bit texels,
      // which was most of the time untiling a texture that changes every
      // frame. A run is 8 or 16 bytes at an offset aligned to its size, so it
      // is made of whole swap units and swapping it is swapping the memory
      // it came from, whatever the size of a texel.
      const uint32_t run_blocks = bpb_log2 == 0 ? 8 : (16u >> std::min(bpb_log2, 4u));
      const bool run_copy =
          !j.is_3d && j.tiled && j.conversion == Conversion::kCopy && run_blocks > 1 &&
          guest_bytes_per_block == (1u << bpb_log2) &&
          (host_blocks || block_width * host_texel_bytes == guest_bytes_per_block);
      for (uint32_t layer = 0; layer < l.slices; ++layer) {
        uint8_t* out = staging + l.offset + l.layer_bytes * layer;
        if (!level_source) {
          std::memset(out, 0, size_t(l.layer_bytes));
          continue;
        }
        // 3D: Z slices of one level. Tiled ones are addressed by GetTiledOffset3D from the level
        // start; linear ones are z_slice_stride_block_rows rows apart.
        const uint32_t gz = layer + offset_z;
        const uint8_t* src =
            j.is_3d ? (j.tiled ? level_source
                               : level_source + size_t(gz) * guest_level->z_slice_stride_block_rows *
                                                    row_pitch_bytes)
                    : level_source + size_t(guest_level->array_slice_stride_bytes) * layer;
        for (uint32_t by = 0; by < l.blocks_y; ++by) {
          uint32_t gy = by + offset_y_blocks;
          uint8_t* out_row = out + size_t(by) * (host_blocks ? l.host_row_bytes
                                                             : l.host_row_bytes * block_height);
          if (untile_bc16) {
            UntileBC16Row(out_row, src, offset_x_blocks, gy, pitch_blocks, l.blocks_x,
                          j.endianness);
            continue;
          }
          // Linear: the row is contiguous, one copy (and swap) does it. The
          // video planes of the cutscenes (1280x720 and two 640x360, 8-bit,
          // every frame) took 15 ms a frame one texel at a time.
          if (!j.tiled && j.conversion == Conversion::kCopy &&
              (host_blocks || block_width * host_texel_bytes == guest_bytes_per_block)) {
            const size_t row_bytes = size_t(l.blocks_x) * guest_bytes_per_block;
            const uint8_t* src_row = src + size_t(gy) * row_pitch_bytes +
                                     size_t(offset_x_blocks) * guest_bytes_per_block;
            const uintptr_t start = reinterpret_cast<uintptr_t>(src_row);
            if (j.endianness == xenos::Endian::kNone ||
                (!(start & 3) && !(row_bytes & 3))) {
              texture_conversion::CopySwapBlock(j.endianness, out_row, src_row, row_bytes);
              continue;
            }
          }
          for (uint32_t bx = 0; bx < l.blocks_x; ++bx) {
            uint32_t gx = bx + offset_x_blocks;
            if (run_copy && !(gx & (run_blocks - 1)) && bx + run_blocks <= l.blocks_x) {
              size_t run_offset = size_t(texture_util::GetTiledOffset2D(
                  int32_t(gx), int32_t(gy), pitch_blocks, bpb_log2));
              texture_conversion::CopySwapBlock(j.endianness,
                                                out_row + size_t(bx) * guest_bytes_per_block,
                                                src + run_offset,
                                                run_blocks * guest_bytes_per_block);
              bx += run_blocks - 1;
              continue;
            }
            size_t src_offset;
            if (j.tiled && j.is_3d) {
              src_offset = size_t(texture_util::GetTiledOffset3D(
                  int32_t(gx), int32_t(gy), int32_t(gz), pitch_blocks,
                  guest_level->z_slice_stride_block_rows, bpb_log2));
            } else if (j.tiled) {
              src_offset = size_t(texture_util::GetTiledOffset2D(int32_t(gx), int32_t(gy),
                                                                 pitch_blocks, bpb_log2));
            } else {
              src_offset = size_t(gy) * row_pitch_bytes + size_t(gx) * guest_bytes_per_block;
            }
            uint8_t* out_block;
            if (host_blocks) {
              out_block = out_row + size_t(bx) * guest_bytes_per_block;
            } else {
              out_block = out_row + size_t(bx) * block_width * host_texel_bytes;
            }
            ConvertBlock(j.conversion, j.endianness, out_block, src + src_offset,
                         guest_bytes_per_block, l.host_row_bytes);
          }
        }
      }
    }
}

// A texture created off the renderer thread: the image, and staging memory of
// its own with the untiled data, which a later submission copies in.
struct StreamJob {
  UntileJob untile;
  VkImageCreateInfo info = {};
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkBuffer staging_buffer = VK_NULL_HANDLE;
  VkDeviceMemory staging_memory = VK_NULL_HANDLE;
  VkDeviceSize staging_size = 0;
  VkDeviceSize staging_capacity = 0;
  VkDeviceSize staging_bytes = 0;
  void* staging_mapping = nullptr;
  uint32_t staging_memory_type = 0;
  std::atomic<bool> done{false};
  bool ok = false;
};

REXCVAR_DEFINE_BOOL(p2_native_resolve_format_alternates, true, "Prototype2",
                    "An address resolved in two formats in a frame keeps an image per format (was: "
                    "the image was destroyed and remade twice a frame, sampled half-filled)");
REXCVAR_DEFINE_BOOL(p2_native_resolve_composites, true, "Prototype2",
                    "A tiled texture whose memory several resolves wrote into at the tiled addresses "
                    "of their corners (shadow cascades in quadrants) is assembled from all of them. "
                    "false = only the resolve at its base address, top-left corner");
REXCVAR_DEFINE_BOOL(p2_native_targeted_memo, true, "Prototype2",
                    "A resolve destination made, grown or swapped (format alternates, twice a frame "
                    "for several addresses) forgets only the fetch answers whose memory range holds "
                    "its address. false = the whole answer memo is dropped (every texture of the "
                    "frame looked up again in full after it)");
REXCVAR_DEFINE_BOOL(p2_native_sync_color_lut, true, "Prototype2",
                    "Upload small RGBA 3D grading LUTs immediately after a long menu, "
                    "instead of drawing a black scene while ordinary textures stream");
REXCVAR_DEFINE_BOOL(p2_native_sync_video_planes, false, "Prototype2",
                    "Create the cutscene video planes (linear 8-bit, one mip) immediately instead of streaming "
                    "them: streamed, the first video frame was drawn with empty planes (a green flash)");
// B-017 (2026-11-20, second console: colours flicker during the first moments of a video): the planes sit unchanged
// before a video, so the change detector trusts them (checked one frame in 8-16, sampled); when the video starts
// (often out of black, where the samples see no change) Y, U and V are each picked up on a different frame, and a
// new luma plane was drawn with old chroma. With this flag the video planes (IsVideoPlane) are hashed in full every
// frame and never trusted (~1.4 MB a frame while a video is on screen).
REXCVAR_DEFINE_BOOL(p2_native_exact_video_planes, false, "Prototype2",
                    "Check the cutscene video planes in full every frame (no sampled/trusted skips)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(p2_native_3d_textures, true, "Prototype2",
                    "Upload 3D (volume) textures as Vulkan 3D images (Prototype 2 colour grading LUT). "
                    "false = drawn with an empty texture, as before");
REXCVAR_DEFINE_DOUBLE(p2_native_texture_lod_bias, 0.0, "Prototype2",
                      "Added to every texture's mip level choice (negative = sharper). Rendering at "
                      "960x544 for a 1280x720 screen picks mips log2(1280/960) = 0.415 blurrier than the "
                      "game was made for; -0.4 gives them back (HANDOFF B:108; restart required)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_UINT32(p2_native_max_anisotropy, 16, "Prototype2",
                      "Most anisotropic filtering any texture gets (1 turns it off); the "
                      "game asks for it on floors, where it costs the GPU the most");

// New textures made on the spot each frame, up to this many: drawn the first
// time, not a frame or more later. Beyond it they stream in, so a new screen
// loading hundreds at once does not stall a frame on their allocations (each
// a kernel round trip). Streaming everything flickered: a texture missing for
// a frame shows as a flash of the empty texture on characters.
// Kept small: six of up to 512 KB each made a level load (a thousand new
// textures) cost 37 ms of renderer time per frame.
constexpr uint32_t kSyncCreatesPerFrame = 2;
constexpr VkDeviceSize kSyncCreateMaxBytes = 32 * 1024;
// Mercenaries 2 (HANDOFF B:109): the game streams 128-512 KB textures (houses, palms) in and
// out all the time; streamed, each was drawn without its texture for a frame or two (alpha-
// tested foliage vanished: the "blinking"). The renderer waits on the GPU, not the CPU, so more
// of them can be made on the spot, within a per-frame budget that keeps level loads bounded.
REXCVAR_DEFINE_UINT32(p2_native_sync_texture_creates, kSyncCreatesPerFrame, "Prototype2",
                      "New textures made on the spot per frame (the rest stream in and are "
                      "missing for a frame or two)");
REXCVAR_DEFINE_UINT32(p2_native_sync_texture_kb, 32, "Prototype2",
                      "Largest new texture (KB of host data) made on the spot");
REXCVAR_DEFINE_BOOL(p2_frame_pacing_report, false, "Prototype2",
    "Optional 10-second frame-interval and staging-reuse CSV report; no stack sampling");
extern "C" bool P2DevTelemetry();  // switch_quality.cpp
extern "C" bool P2LightFrameReportEnabled() { return staging_reuse_counters.report_enabled.load(std::memory_order_acquire); }
REXCVAR_DEFINE_UINT32(p2_native_staging_pool_mb, 0, "Prototype2",
    "MiB of GPU-complete texture upload buffers retained for reuse; 0 = old allocation path. "
    "Restart required; active uploads are additional")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(p2_native_texture_pool, false, "Prototype2",
                    "HANDOFF B:131: guest textures share 64 MB device memory blocks instead of one "
                    "allocation each (an allocation is several kernel round trips, ~3 ms per new "
                    "texture in explosions); restart required");
REXCVAR_DEFINE_UINT32(p2_native_sync_texture_frame_kb, 0, "Prototype2",
                      "Per-frame budget (KB) of new textures made on the spot; 0 = creates x size");

// New textures with at least this much host data stream in asynchronously.
// Nearly all of them: the cost that hitched was not the data but creating the
// image (memory allocation and GPU mapping are each a kernel round trip), and
// that is the same for a small texture as for a big one.
// Every one beyond the per-frame budget, however small: under 1 KB they were
// all made on the spot, and a level load made 116 in one frame (180 ms).
constexpr VkDeviceSize kStreamBytes = 0;

REXCVAR_DEFINE_BOOL(p2_native_reap_unused_streams, true, "Prototype2",
    "Release completed, never-submitted texture uploads unused for 600 frames; rollback=false");

REXCVAR_DEFINE_UINT32(p2_native_texture_cache_mb, 128, "Prototype2",
    "Keep idle material textures while the cached host payload is below this many MiB; "
    "0 restores age-only eviction. Driver overhead and in-flight images are additional");

REXCVAR_DEFINE_BOOL(p2_native_texture_trim_sort_guard, false, "Prototype2",
    "Skip sorting idle texture eviction candidates while payload is within budget; rollback=false")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

struct TextureCache::Texture {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkFormat format_unorm = VK_FORMAT_UNDEFINED;
  VkFormat format_snorm = VK_FORMAT_UNDEFINED;
  xenos::DataDimension dimension = xenos::DataDimension::k2DOrStacked;
  uint32_t host_format_swizzle = kSwizzleRGBA;
  // Views by (host swizzle << 1 | signed).
  std::unordered_map<uint32_t, VkImageView> views;
  uint64_t last_used_frame = 0;
  // Host mip payload, including layers; excludes driver allocation overhead.
  uint64_t payload_bytes = 0;
  // Submission that last sampled it: the image can be rewritten in place only
  // before the first use in a submission, since uploads run ahead of it.
  uint64_t last_used_submission = 0;
  uint64_t key_hash = 0;
  uint64_t content_hash = 0;
  // Still being created by the streaming worker.
  std::shared_ptr<StreamJob> stream;
  uint32_t level_count = 0;
  uint32_t layers = 0;
};

struct TextureCache::Impl {
  const VulkanDevice* device = nullptr;
  rex::memory::Memory* memory = nullptr;

  // Layout key hash -> texture. When the content changes, the image is
  // uploaded again in place: allocating a new image each time was a kernel
  // round trip (memory map) per changed texture, about 50 a second in play.
  std::unordered_map<uint64_t, std::unique_ptr<Texture>> textures;
  uint64_t cached_payload_bytes = 0, cache_evictions = 0;
  bool trim_sort_guard = false;
  uint64_t trim_sorts = 0, trim_sorts_skipped = 0, trim_candidates_skipped = 0;
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
  uint64_t trim_sort_ns[2] = {}, trim_sort_candidates[2] = {};
#endif
  // Layout key hash -> content hash of the last check, per frame, so the data
  // of a texture used by many draws is hashed once per frame.
  struct Checked {
    uint64_t frame = UINT64_MAX;
    uint64_t texture_hash = 0;
    ChangeDetector base;
    ChangeDetector mips;
  };
  FlatMap64<Checked> checked;
  struct UploadStat {
    uint32_t address = 0, format = 0, width = 0, height = 0, count = 0;
    uint64_t bytes = 0, last_hash = 0;
  };
  std::unordered_map<uint64_t, UploadStat> upload_stats;
  void CountUpload(uint64_t key_hash, uint32_t address, uint32_t format, uint32_t width,
                   uint32_t height, uint64_t bytes, uint64_t content_hash) {
    if (upload_stats.size() > 4096) return;
    UploadStat& u = upload_stats[key_hash];
    u.address = address;
    u.format = format;
    u.width = width;
    u.height = height;
    ++u.count;
    u.bytes += bytes;
    u.last_hash = content_hash;
  }
  std::unordered_set<uint32_t> depth_words_wanted;

  std::unordered_map<uint32_t, std::unique_ptr<ResolveDestination>> resolve_destinations;
  // Prototype 2: the same address resolved in other formats in the same frame (0B714000 and
  // 0BEF6000 are written as 8-bit colour and as 16-bit HDR every frame). Keyed by
  // address << 32 | VkFormat. resolve_destinations holds the one written last.
  std::unordered_map<uint64_t, std::unique_ptr<ResolveDestination>> resolve_alternates;
  // Prototype 2: textures made of several resolve destinations (GetCompositeView).
  struct Composite {
    uint32_t base = 0, width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t host_swizzle = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView storage_view = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, VkImageView> views;
    struct Member { uint32_t address, x, y; };
    std::vector<Member> members;
    CompositeTileIndex tile_index;
    bool tile_index_ready = false;
    uint64_t epoch = UINT64_MAX;  // answers_epoch its members were found at
    bool none = false;            // no destination inside: not a composite
    // run20: the layout depends only on the key and the format; computed once.
    uint32_t layout_format = UINT32_MAX, extent = 0, pitch_blocks = 0, bpb_log2 = 0, block_width = 1;
  };
  std::unordered_map<uint64_t, std::unique_ptr<Composite>> composites;
  // run20 (ring thread profile: CopyToSized 21%, composite rescans): resolve destinations sorted by
  // address, rebuilt once per answers_epoch, and the live composites by member address.
  uint64_t sorted_epoch = 0;
  std::vector<std::pair<uint32_t, ResolveDestination*>> sorted_dests;
  bool composite_index_dirty = true;
  std::unordered_map<uint32_t, std::vector<Composite*>> composites_by_member;
  const std::vector<std::pair<uint32_t, ResolveDestination*>>& SortedDests() {
    if (sorted_epoch != answers_epoch) {
      sorted_epoch = answers_epoch;
      sorted_dests.clear();
      for (auto& [address, dest] : resolve_destinations) sorted_dests.emplace_back(address, dest.get());
      std::sort(sorted_dests.begin(), sorted_dests.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    return sorted_dests;
  }

  // This frame's answers by the raw fetch constant, so a texture bound by many
  // draws is looked up once: the layout computation and the hashing are then
  // skipped for the rest of the frame.
  struct Memo {
    uint64_t frame;
    VkImageView view;
    Texture* texture;
    // Reused through this frame: the content checks would not look at the
    // texture's data before then (see ChangeDetector::TrustedUntil).
    uint64_t valid_until;
    // Guest addresses [lo, hi) a resolve destination at which could change
    // this answer (the fetch's base and a bound on its extent).
    uint32_t lo = 0;
    uint32_t hi = 0;
  };
  // A resolve destination at `address` was made, grown or swapped: the answers
  // that could depend on it are forgotten, and answers_epoch moves (bindings,
  // composites and the sorted destinations recheck on it).
  void ForgetAnswersAt(uint32_t address, TextureCacheStats& stats) {
    ++answers_epoch;
    if (!REXCVAR_GET(p2_native_targeted_memo)) {
      full_epoch = answers_epoch;
      ClearMemo();
      ++stats.memo_full_clears;
      return;
    }
    ++stats.memo_targeted;
    const uint32_t a = address & ~0xFFFu;
    forget_ring[forget_count++ % kForgetRing] = {answers_epoch, a};
    if (memo_ranges_valid) {
      // PERF pass 49: the ranges recorded at every store (see RecordMemoRange) instead of walking the whole
      // table (profile pass 48: 3.5 % of the ring thread over up to 32k slots). Every entry holding a view
      // had its current range recorded when it was stored, so the same entries are dropped; stale records
      // are filtered by the entry's own range.
      for (const MemoRange& r : memo_ranges) {
        if (a < r.lo || a >= r.hi) continue;
        Memo* m = memo.find(r.key);
        if (m && m->view && a >= m->lo && a < m->hi) {
          m->view = VK_NULL_HANDLE;
          ++stats.memo_dropped;
        }
      }
      return;
    }
    memo.for_each_value([&](Memo& m) {
      if (m.view && a >= m.lo && a < m.hi) {
        m.view = VK_NULL_HANDLE;
        ++stats.memo_dropped;
      }
    });
  }
  // PERF pass 49: compact record of memo stores for ForgetAnswersAt.
  struct MemoRange { uint64_t key; uint32_t lo, hi; };
  std::vector<MemoRange> memo_ranges;
  bool memo_ranges_valid = true;
  void ClearMemo() {
    memo.clear();
    memo_ranges.clear();
    memo_ranges_valid = true;
  }
  void RecordMemoRange(uint64_t key, const Memo& m) {
    if (!memo_ranges_valid || !m.view) return;
    if (memo_ranges.size() >= 32768) {
      // Keep only the records that still describe their entry.
      std::vector<MemoRange> kept;
      kept.reserve(memo_ranges.size() / 2);
      for (const MemoRange& r : memo_ranges) {
        const Memo* e = memo.find(r.key);
        if (e && e->view && e->lo == r.lo && e->hi == r.hi) kept.push_back(r);
      }
      memo_ranges.swap(kept);
      if (memo_ranges.size() >= 24576) {
        memo_ranges.clear();
        memo_ranges_valid = false;  // full scans until the next clear
        return;
      }
    }
    memo_ranges.push_back({key, m.lo, m.hi});
  }
  // Set by GetViewUncached for the memo.
  uint64_t last_valid_until = 0;
  // What the last GetView answered from (last_texture(), last_valid_until()).
  Texture* out_texture = nullptr;
  uint64_t out_valid_until = 0;
  // PERF pass 33 (p2_binding_targeted): the last answer's range, the last epoch that moved for a reason other
  // than a targeted forget, and the recent targeted forgets.
  uint32_t out_lo = 0, out_hi = 0;
  uint64_t full_epoch = 0;
  static constexpr uint32_t kForgetRing = 256;
  struct ForgetEvent { uint64_t epoch; uint32_t address; };
  ForgetEvent forget_ring[kForgetRing] = {};
  uint64_t forget_count = 0;
  uint32_t sync_creates_left = 0;
  VkDeviceSize sync_bytes_left = 0;
  uint32_t sync_creates_per_frame = kSyncCreatesPerFrame;
  VkDeviceSize sync_create_max_bytes = kSyncCreateMaxBytes;
  VkDeviceSize sync_frame_bytes = 2 * kSyncCreateMaxBytes;
  FlatMap64<Memo> memo;
  uint64_t memo_frame = UINT64_MAX;
  // The texture GetViewUncached returned a view of (null for resolve
  // destinations and null views).
  Texture* last_texture = nullptr;

  std::unordered_map<uint32_t, VkSampler> samplers;

  VkImage null_images[3] = {};
  VkDeviceMemory null_memory[3] = {};
  VkImageView null_views[3] = {};  // 2D array, cube, 3D

  // Destroyed once the frame that last used them is complete.
  struct Retired {
    uint64_t frame;
    VkImage image;
    VkDeviceMemory memory;
    std::vector<VkImageView> views;
  };
  std::vector<Retired> retired;

  uint64_t frame = 0;
  uint64_t completed_frame = 0;
  float max_anisotropy = 1.0f;
  float lod_bias = 0.0f;

  std::vector<uint8_t> scratch;

  // Upload worker: untiles into staging while the ring keeps recording.
  std::thread upload_thread;
  std::mutex upload_mutex;
  std::condition_variable upload_cv;
  std::condition_variable upload_done_cv;
  std::deque<std::function<void()>> upload_jobs;
  uint32_t upload_running = 0;
  bool upload_stop = false;

  void EnqueueUpload(std::function<void()> job) {
    {
      std::lock_guard<std::mutex> lock(upload_mutex);
      upload_jobs.push_back(std::move(job));
    }
    upload_cv.notify_one();
  }

  void UploadThread() {
#if defined(__SWITCH__)
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3B);
#endif
    std::unique_lock<std::mutex> lock(upload_mutex);
    while (true) {
      upload_cv.wait(lock, [&] { return upload_stop || !upload_jobs.empty(); });
      if (upload_jobs.empty() && upload_stop) {
        return;
      }
      std::function<void()> job = std::move(upload_jobs.front());
      upload_jobs.pop_front();
      ++upload_running;
      lock.unlock();
      job();
      lock.lock();
      --upload_running;
      if (upload_jobs.empty() && !upload_running) {
        upload_done_cv.notify_all();
      }
    }
  }

  // Streaming worker: creates large new textures and fills their staging.
  // Two of them, just below the game's threads in priority. Above them, a
  // cutscene loading a thousand textures had both take cores from the game,
  // which stalled; one alone at the lowest priority could leave a new screen
  // drawn with the empty texture for seconds.
  std::thread stream_threads[2];
  std::mutex stream_mutex;
  std::condition_variable stream_cv;
  std::deque<std::shared_ptr<StreamJob>> stream_jobs;
  bool stream_stop = false;

  void StreamThread() {
#if defined(__SWITCH__)
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3C);
#endif
    while (true) {
      std::shared_ptr<StreamJob> job;
      {
        std::unique_lock<std::mutex> lock(stream_mutex);
        stream_cv.wait(lock, [&] { return stream_stop || !stream_jobs.empty(); });
        if (stream_stop) return;
        job = stream_jobs.front();
        stream_jobs.pop_front();
      }
      job->ok = CreateTextureImage(job->info, job->image, job->memory);
      if (job->ok) job->ok = AcquireStreamStaging(*job);
      if (job->ok) {
        job->untile.staging = static_cast<uint8_t*>(job->staging_mapping);
        RunUntile(job->untile);
        rex::ui::vulkan::util::FlushMappedMemoryRange(device, job->staging_memory,
            job->staging_memory_type, 0, job->staging_bytes, job->staging_size);
      }
      job->done.store(true, std::memory_order_release);
    }
  }

  struct StagingBlock {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapping = nullptr;
    uint64_t capacity = 0;
    uint64_t bytes = 0;
    uint32_t memory_type = 0;
  };
  std::mutex staging_pool_mutex;
  StagingReusePool<StagingBlock> staging_pool;
  uint64_t staging_pool_budget = 0;
  bool staging_pool_stopping = false;

  bool AcquireStreamStaging(StreamJob& job) {
    StagingBlock block;
    if (staging_pool_budget) {
      std::lock_guard<std::mutex> lock(staging_pool_mutex);
      if (staging_pool.Take(job.staging_size, block)) {
        job.staging_buffer = block.buffer;
        job.staging_memory = block.memory;
        job.staging_mapping = block.mapping;
        job.staging_capacity = block.capacity;
        job.staging_bytes = block.bytes;
        job.staging_memory_type = block.memory_type;
        staging_reuse_counters.reused.fetch_add(1, std::memory_order_relaxed);
        staging_reuse_counters.idle_bytes.store(staging_pool.bytes(), std::memory_order_relaxed);
        return true;
      }
    }
    job.staging_capacity = StagingBucketSize(job.staging_size, staging_pool_budget);
    if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
            device, job.staging_capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            rex::ui::vulkan::util::MemoryPurpose::kUpload, job.staging_buffer,
            job.staging_memory, &job.staging_memory_type, &job.staging_bytes)) return false;
    void* mapping = nullptr;
    if (device->functions().vkMapMemory(device->device(), job.staging_memory, 0,
        VK_WHOLE_SIZE, 0, &mapping) != VK_SUCCESS) return false;
    job.staging_mapping = mapping;
    staging_reuse_counters.created.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  void DestroyStagingBlock(const StagingBlock& block) {
    const auto& dfn = device->functions();
    VkDevice d = device->device();
    if (block.mapping) dfn.vkUnmapMemory(d, block.memory);
    if (block.buffer) dfn.vkDestroyBuffer(d, block.buffer, nullptr);
    if (block.memory) dfn.vkFreeMemory(d, block.memory, nullptr);
  }

  // Only called after the entire upload frame has completed, on a failed
  // unsubmitted job, or after device idle during shutdown. A submitted buffer
  // must never become writable again just because its CPU untile is done.
  void DestroyStreamJob(StreamJob& job) {
    StagingBlock block{job.staging_buffer, job.staging_memory, job.staging_mapping,
                       job.staging_capacity, job.staging_bytes, job.staging_memory_type};
    job.staging_buffer = VK_NULL_HANDLE;
    job.staging_memory = VK_NULL_HANDLE;
    job.staging_mapping = nullptr;
    job.staging_capacity = job.staging_bytes = 0;
    job.untile.staging = nullptr;
    if (block.mapping && block.capacity <= 4 * 1024 * 1024 && staging_pool_budget) {
      std::lock_guard<std::mutex> lock(staging_pool_mutex);
      if (!staging_pool_stopping && staging_pool.Put(block, staging_pool_budget)) {
        staging_reuse_counters.returned.fetch_add(1, std::memory_order_relaxed);
        staging_reuse_counters.idle_bytes.store(staging_pool.bytes(), std::memory_order_relaxed);
        return;
      }
    }
    DestroyStagingBlock(block);
  }

  struct RetiredStaging {
    uint64_t frame;
    std::shared_ptr<StreamJob> job;
  };
  std::vector<RetiredStaging> retired_staging;

  // The caller runs queued jobs itself rather than sleeping: it is waiting
  // for them anyway, and the worker shares its cores with the game's threads,
  // so it can sit preempted while the renderer waits on it.
  void WaitForUploads() {
    std::unique_lock<std::mutex> lock(upload_mutex);
    while (!upload_jobs.empty()) {
      std::function<void()> job = std::move(upload_jobs.front());
      upload_jobs.pop_front();
      ++upload_running;
      lock.unlock();
      job();
      lock.lock();
      --upload_running;
    }
    upload_done_cv.wait(lock, [&] { return upload_jobs.empty() && !upload_running; });
  }

  // HANDOFF B:131 (p2_native_texture_pool): sub-allocation of guest textures from big
  // device-local blocks. A pooled image keeps memory == VK_NULL_HANDLE; its range is found by
  // the image handle and returned before the image is destroyed (so a reused handle never
  // meets a stale entry).
  bool texture_pool = false;
  static constexpr VkDeviceSize kPoolBlockSize = VkDeviceSize(64) << 20;
  struct PoolBlock {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t type = 0;
    std::map<VkDeviceSize, VkDeviceSize> free;  // offset -> size
  };
  struct PoolRange {
    size_t block;
    VkDeviceSize offset, size;
  };
  std::mutex pool_mutex;
  std::vector<PoolBlock> pool_blocks;
  std::unordered_map<uint64_t, PoolRange> pool_owned;

  static bool PoolTake(PoolBlock& b, VkDeviceSize size, VkDeviceSize alignment,
                       VkDeviceSize& out) {
    for (auto it = b.free.begin(); it != b.free.end(); ++it) {
      const VkDeviceSize start = it->first, end = it->first + it->second;
      const VkDeviceSize aligned = (start + alignment - 1) / alignment * alignment;
      if (aligned + size > end) continue;
      b.free.erase(it);
      if (aligned > start) b.free[start] = aligned - start;
      if (aligned + size < end) b.free[aligned + size] = end - (aligned + size);
      out = aligned;
      return true;
    }
    return false;
  }

  // pool_mutex held.
  void PoolGive(size_t block, VkDeviceSize offset, VkDeviceSize size) {
    auto& free = pool_blocks[block].free;
    auto next = free.lower_bound(offset);
    if (next != free.end() && offset + size == next->first) {
      size += next->second;
      next = free.erase(next);
    }
    if (next != free.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        prev->second += size;
        return;
      }
    }
    free[offset] = size;
  }

  bool CreateTextureImage(const VkImageCreateInfo& info, VkImage& image, VkDeviceMemory& memory) {
    if (CreateTextureImageRaw(info, image, memory)) return true;
    const uint64_t n = stream_lifetime_counters.image_failures.fetch_add(1, std::memory_order_relaxed) + 1;
    // Every ERROR flushes to SD: report first failures and sparse recurrences.
    if (n <= 8 || (n & 4095) == 0)
      REXLOG_ERROR("[native-memory] image creation failed count={} extent={}x{}x{} vk_format={}",
          n, info.extent.width, info.extent.height, info.extent.depth, uint32_t(info.format));
    return false;
  }

  bool CreateTextureImageRaw(const VkImageCreateInfo& info, VkImage& image, VkDeviceMemory& memory) {
    using rex::ui::vulkan::util::MemoryPurpose;
    if (!texture_pool) {
      return rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          device, info, MemoryPurpose::kDeviceLocal, image, memory);
    }
    const auto& dfn = device->functions();
    VkDevice d = device->device();
    VkImage created = VK_NULL_HANDLE;
    if (dfn.vkCreateImage(d, &info, nullptr, &created) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    dfn.vkGetImageMemoryRequirements(d, created, &req);
    const uint32_t type = rex::ui::vulkan::util::ChooseMemoryType(
        device->memory_types(), req.memoryTypeBits, MemoryPurpose::kDeviceLocal);
    if (type == UINT32_MAX || req.size > kPoolBlockSize / 4) {
      dfn.vkDestroyImage(d, created, nullptr);
      return rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          device, info, MemoryPurpose::kDeviceLocal, image, memory);
    }
    const VkDeviceSize alignment = std::max<VkDeviceSize>(req.alignment, 256);
    std::lock_guard<std::mutex> lock(pool_mutex);
    size_t block = SIZE_MAX;
    VkDeviceSize offset = 0;
    for (size_t i = 0; i < pool_blocks.size(); ++i) {
      if (pool_blocks[i].type == type && PoolTake(pool_blocks[i], req.size, alignment, offset)) {
        block = i;
        break;
      }
    }
    if (block == SIZE_MAX) {
      VkMemoryAllocateInfo alloc = {};
      alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      alloc.allocationSize = kPoolBlockSize;
      alloc.memoryTypeIndex = type;
      PoolBlock b;
      b.type = type;
      if (dfn.vkAllocateMemory(d, &alloc, nullptr, &b.memory) != VK_SUCCESS) {
        dfn.vkDestroyImage(d, created, nullptr);
        return rex::ui::vulkan::util::CreateDedicatedAllocationImage(
            device, info, MemoryPurpose::kDeviceLocal, image, memory);
      }
      b.free[0] = kPoolBlockSize;
      pool_blocks.push_back(std::move(b));
      block = pool_blocks.size() - 1;
      PoolTake(pool_blocks[block], req.size, alignment, offset);
      REXLOG_INFO("[native] texture pool: block {} ({} MB, memory type {})", block,
                  kPoolBlockSize >> 20, type);
    }
    if (dfn.vkBindImageMemory(d, created, pool_blocks[block].memory, offset) != VK_SUCCESS) {
      PoolGive(block, offset, req.size);
      dfn.vkDestroyImage(d, created, nullptr);
      return false;
    }
    pool_owned[uint64_t(reinterpret_cast<uintptr_t>(created))] = {block, offset, req.size};
    image = created;
    memory = VK_NULL_HANDLE;
    return true;
  }

  void PoolRelease(VkImage image) {
    if (!texture_pool || !image) return;
    std::lock_guard<std::mutex> lock(pool_mutex);
    auto it = pool_owned.find(uint64_t(reinterpret_cast<uintptr_t>(image)));
    if (it == pool_owned.end()) return;
    PoolGive(it->second.block, it->second.offset, it->second.size);
    pool_owned.erase(it);
  }

  void Retire(VkImage image, VkDeviceMemory memory, std::vector<VkImageView> views,
              uint64_t last_used) {
    retired.push_back({last_used, image, memory, std::move(views)});
  }

  uint64_t views_epoch = 0;

  // Destruction of what the GPU no longer uses, on a thread of its own: each
  // freed image is a kernel round trip (unmapping and freeing), and doing them
  // at the frame boundary on the ring thread showed as bursts of lost time.
  std::thread reap_thread;
  std::mutex reap_mutex;
  std::condition_variable reap_cv;
  std::deque<std::function<void()>> reap_jobs;
  bool reap_stop = false;

  void ReapThread() {
#if defined(__SWITCH__)
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3D);
#endif
    std::unique_lock<std::mutex> lock(reap_mutex);
    while (true) {
      reap_cv.wait(lock, [&] { return reap_stop || !reap_jobs.empty(); });
      if (reap_jobs.empty() && reap_stop) return;
      auto job = std::move(reap_jobs.front());
      reap_jobs.pop_front();
      lock.unlock();
      job();
      lock.lock();
    }
  }

  void Reap(std::function<void()> job) {
    if (!reap_thread.joinable()) {
      job();
      return;
    }
    {
      std::lock_guard<std::mutex> lock(reap_mutex);
      reap_jobs.push_back(std::move(job));
    }
    reap_cv.notify_one();
  }

  // Open addressing (std::unordered_map lookups were 4% of the ring thread);
  // a destroyed view's id is zeroed rather than erased, and a reused handle
  // then gets a new one.
  FlatMap64<uint64_t> view_ids;
  TextureCache::ComputeCopy compute_copy;
  std::unordered_map<uint32_t, bool> storage_capable;
  std::unordered_map<uint32_t, bool> attachment_capable;
  // Bumped whenever the memo is dropped: an answer for some fetch changed.
  uint64_t answers_epoch = 1;
  uint64_t next_view_id = 1;
  void ForgetViews(const std::vector<VkImageView>& views) {
    for (VkImageView v : views) {
      if (uint64_t* id = view_ids.find(uint64_t(reinterpret_cast<uintptr_t>(v)))) *id = 0;
    }
  }

  void DestroyLater(VkImage image, VkDeviceMemory memory, std::vector<VkImageView> views) {
    if (!views.empty()) {
      // Now, not when the reaper gets to it: before a handle can be reused.
      ++views_epoch;
      ForgetViews(views);
    }
    Reap([this, image, memory, views = std::move(views)]() {
      const auto& dfn = device->functions();
      VkDevice d = device->device();
      for (VkImageView v : views) dfn.vkDestroyImageView(d, v, nullptr);
      PoolRelease(image);
      if (image) dfn.vkDestroyImage(d, image, nullptr);
      if (memory) dfn.vkFreeMemory(d, memory, nullptr);
    });
  }

  void DestroyNow(VkImage image, VkDeviceMemory memory, const std::vector<VkImageView>& views) {
    if (!views.empty()) {
      ++views_epoch;
      ForgetViews(views);
    }
    const auto& dfn = device->functions();
    VkDevice d = device->device();
    for (VkImageView v : views) {
      dfn.vkDestroyImageView(d, v, nullptr);
    }
    PoolRelease(image);
    if (image) dfn.vkDestroyImage(d, image, nullptr);
    if (memory) dfn.vkFreeMemory(d, memory, nullptr);
  }
};

TextureCache::TextureCache() : impl_(std::make_unique<Impl>()) {}
TextureCache::~TextureCache() { Shutdown(); }

void TextureCache::WaitForUploads() { impl_->WaitForUploads(); }

bool TextureCache::Initialize(const VulkanDevice* device, rex::memory::Memory* memory) {
  Impl& im = *impl_;
  // Publish immutable pool settings before either streaming worker can use them.
  im.staging_pool_budget = uint64_t(std::min(REXCVAR_GET(p2_native_staging_pool_mb), 64u)) << 20;
  im.staging_pool_stopping = false;
  staging_reuse_counters.budget_bytes.store(im.staging_pool_budget, std::memory_order_relaxed);
  staging_reuse_counters.report_enabled.store(REXCVAR_GET(p2_frame_pacing_report) || P2DevTelemetry(),
                                              std::memory_order_release);
  im.upload_thread = std::thread([&im]() { im.UploadThread(); });
  for (std::thread& thread : im.stream_threads) {
    thread = std::thread([&im]() { im.StreamThread(); });
  }
  im.reap_thread = std::thread([&im]() { im.ReapThread(); });
  im.device = device;
  im.memory = memory;
  im.texture_pool = REXCVAR_GET(p2_native_texture_pool);
  im.trim_sort_guard = REXCVAR_GET(p2_native_texture_trim_sort_guard);
  REXLOG_INFO("[native] texture memory pool {}", im.texture_pool);
  im.max_anisotropy =
      device->properties().samplerAnisotropy
          ? std::min({16.0f, device->properties().maxSamplerAnisotropy,
                      float(std::max(REXCVAR_GET(p2_native_max_anisotropy), 1u))})
          : 1.0f;
  im.sync_creates_per_frame = REXCVAR_GET(p2_native_sync_texture_creates);
  im.sync_create_max_bytes = VkDeviceSize(REXCVAR_GET(p2_native_sync_texture_kb)) * 1024;
  im.sync_frame_bytes = REXCVAR_GET(p2_native_sync_texture_frame_kb)
                            ? VkDeviceSize(REXCVAR_GET(p2_native_sync_texture_frame_kb)) * 1024
                            : im.sync_create_max_bytes * im.sync_creates_per_frame;
  REXLOG_INFO("[native] new textures on the spot: up to {} per frame, {} KB each, {} KB per frame",
              im.sync_creates_per_frame, im.sync_create_max_bytes / 1024,
              im.sync_frame_bytes / 1024);
  {
    const float limit = 4.0f;  // well inside maxSamplerLodBias (15 on this GPU)
    im.lod_bias = std::clamp(float(REXCVAR_GET(p2_native_texture_lod_bias)), -limit, limit);
    REXLOG_INFO("[native] texture LOD bias {:.3f}, anisotropy up to {}", im.lod_bias,
                im.max_anisotropy);
  }

  const auto& dfn = device->functions();
  VkDevice d = device->device();
  for (uint32_t i = 0; i < 3; ++i) {
    VkImageCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = i == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    info.flags = i == 1 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.extent = {1, 1, 1};
    info.mipLevels = 1;
    info.arrayLayers = i == 1 ? 6 : 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
            device, info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, im.null_images[i],
            im.null_memory[i])) {
      REXLOG_ERROR("[native] Could not create the null textures");
      return false;
    }
    VkImageViewCreateInfo view = {};
    view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = im.null_images[i];
    view.viewType = i == 0 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                           : (i == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_3D);
    view.format = info.format;
    view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    if (dfn.vkCreateImageView(d, &view, nullptr, &im.null_views[i]) != VK_SUCCESS) {
      return false;
    }
  }
  return true;
}

void TextureCache::InitializeNullImages(VkCommandBuffer commands) {
  Impl& im = *impl_;
  const auto& dfn = im.device->functions();
  for (uint32_t i = 0; i < 3; ++i) {
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = im.null_images[i];
    barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    VkClearColorValue black = {};
    VkImageSubresourceRange range = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdClearColorImage(commands, im.null_images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &black, 1, &range);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    dfn.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
  }
}

void TextureCache::Shutdown() {
  if (!impl_ || !impl_->device) {
    return;
  }
  Impl& im = *impl_;
  if (im.upload_thread.joinable()) {
    {
      std::lock_guard<std::mutex> lock(im.upload_mutex);
      im.upload_stop = true;
    }
    im.upload_cv.notify_all();
    im.upload_thread.join();
  }
  {
    {
      std::lock_guard<std::mutex> lock(im.stream_mutex);
      im.stream_stop = true;
    }
    im.stream_cv.notify_all();
    for (std::thread& thread : im.stream_threads) {
      if (thread.joinable()) thread.join();
    }
  }
  if (im.reap_thread.joinable()) {
    {
      std::lock_guard<std::mutex> lock(im.reap_mutex);
      im.reap_stop = true;
    }
    im.reap_cv.notify_all();
    im.reap_thread.join();  // runs what is still queued first
  }
  // Workers have joined and the renderer waited device idle before Shutdown.
  // Remaining jobs are destroyed directly instead of refilling the idle pool.
  im.staging_pool_stopping = true;
  im.staging_pool.Clear([&im](const auto& block) { im.DestroyStagingBlock(block); });
  staging_reuse_counters.idle_bytes.store(0, std::memory_order_relaxed);
  im.stream_jobs.clear();  // remaining jobs are owned by their pending textures
  for (auto& retired : im.retired_staging) {
    im.DestroyStreamJob(*retired.job);
  }
  im.retired_staging.clear();
  const auto& dfn = im.device->functions();
  VkDevice d = im.device->device();
  for (auto& r : im.retired) {
    im.DestroyNow(r.image, r.memory, r.views);
  }
  im.retired.clear();
  for (auto& [hash, texture] : im.textures) {
    std::vector<VkImageView> views;
    for (auto& [k, v] : texture->views) views.push_back(v);
    if (texture->stream) {
      // Never finished: the job owns the image.
      im.DestroyStreamJob(*texture->stream);
      im.DestroyNow(texture->stream->image, texture->stream->memory, views);
      continue;
    }
    im.DestroyNow(texture->image, texture->memory, views);
  }
  im.textures.clear();
  for (auto& [address, dest] : im.resolve_destinations) {
    std::vector<VkImageView> views;
    if (dest->view) views.push_back(dest->view);
    for (auto& [k, v] : dest->texture_views) views.push_back(v);
    im.DestroyNow(dest->image, dest->memory, views);
    for (auto& sized : dest->sized) {
      std::vector<VkImageView> sized_views;
      for (auto& [k, v] : sized->views) sized_views.push_back(v);
      im.DestroyNow(sized->image, sized->memory, sized_views);
    }
  }
  im.resolve_destinations.clear();
  for (auto& [k, s] : im.samplers) {
    dfn.vkDestroySampler(d, s, nullptr);
  }
  im.samplers.clear();
  for (uint32_t i = 0; i < 3; ++i) {
    im.DestroyNow(im.null_images[i], im.null_memory[i],
                  im.null_views[i] ? std::vector<VkImageView>{im.null_views[i]}
                                   : std::vector<VkImageView>{});
    im.null_images[i] = VK_NULL_HANDLE;
    im.null_memory[i] = VK_NULL_HANDLE;
    im.null_views[i] = VK_NULL_HANDLE;
  }
  im.device = nullptr;
}

void TextureCache::BeginFrame(uint64_t frame, uint64_t completed_frame) {
  Impl& im = *impl_;
  im.frame = frame;
  im.completed_frame = completed_frame;
  im.sync_creates_left = im.sync_creates_per_frame;
  im.sync_bytes_left = im.sync_frame_bytes;
  // Destroy what the GPU no longer uses.
  auto it = std::remove_if(im.retired.begin(), im.retired.end(), [&](Impl::Retired& r) {
    if (r.frame > completed_frame) {
      return false;
    }
    im.DestroyLater(r.image, r.memory, std::move(r.views));
    return true;
  });
  im.retired.erase(it, im.retired.end());
  for (auto r = im.retired_staging.begin(); r != im.retired_staging.end();) {
    if (r->frame <= completed_frame) {
      std::shared_ptr<StreamJob> job = r->job;
      im.Reap([&im, job]() { im.DestroyStreamJob(*job); });
      r = im.retired_staging.erase(r);
    } else {
      ++r;
    }
  }
  // Age alone must not discard the world while the map is open. Retain a
  // bounded working set, and trim the oldest idle entries only under pressure.
  // Active and streaming images are never evicted by this policy.
  if (frame % 60 == 0) {
    uint64_t payload = 0;
    struct Candidate { uint64_t key, last_used; };
    std::vector<Candidate> candidates;
    std::unordered_set<const void*> evicted;
    uint64_t pending_count = 0, ready_count = 0, ready_staging_bytes = 0;
    const bool reap_unused = REXCVAR_GET(p2_native_reap_unused_streams);
    for (auto t = im.textures.begin(); t != im.textures.end();) {
      const uint64_t key = t->first;
      Texture& texture = *t->second;
      if (texture.stream) {
        const bool done = texture.stream->done.load(std::memory_order_acquire);
        if (reap_unused && DiscardUnusedStream(frame, texture.last_used_frame, done,
                                               bool(texture.image), !texture.views.empty())) {
          // Still owned by the worker until done/acquire. No GPU copy has been
          // recorded while stream!=null and texture.image/views are empty.
          auto job = std::move(texture.stream);
          im.Reap([&im, job]() {
            im.DestroyStreamJob(*job);
            im.DestroyNow(job->image, job->memory, {});
            job->image = VK_NULL_HANDLE;
            job->memory = VK_NULL_HANDLE;
            stream_lifetime_counters.reaped.fetch_add(1, std::memory_order_relaxed);
          });
          evicted.insert(&texture);
          t = im.textures.erase(t);
          stream_lifetime_counters.discarded.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        ++pending_count;
        if (done) {
          ++ready_count;
          ready_staging_bytes += texture.stream->staging_bytes;
        }
      }
      payload += texture.payload_bytes;
      if (IdleTextureExpired(frame, texture.last_used_frame, bool(texture.stream)))
        candidates.push_back({key, texture.last_used_frame});
      ++t;
    }
    stream_lifetime_counters.pending.store(pending_count, std::memory_order_relaxed);
    stream_lifetime_counters.ready.store(ready_count, std::memory_order_relaxed);
    stream_lifetime_counters.ready_staging_bytes.store(ready_staging_bytes, std::memory_order_relaxed);
    const uint64_t budget = uint64_t(REXCVAR_GET(p2_native_texture_cache_mb)) << 20;
    // The eviction loop cannot consume candidates at or below budget. Keep the
    // scan above (stream reaping/statistics) and the exact sort under pressure,
    // including its ordering of equal ages, unchanged.
    if (!im.trim_sort_guard || payload > budget) {
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
      const auto sort_start = std::chrono::steady_clock::now();
#endif
      std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.last_used < b.last_used;
      });
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
      const unsigned pressure = payload > budget;
      im.trim_sort_ns[pressure] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - sort_start).count());
      im.trim_sort_candidates[pressure] += candidates.size();
#endif
      ++im.trim_sorts;
    } else {
      ++im.trim_sorts_skipped;
      im.trim_candidates_skipped += candidates.size();
    }
    for (const auto& candidate : candidates) {
      if (payload <= budget) break;
      auto t = im.textures.find(candidate.key);
      Texture& texture = *t->second;
      std::vector<VkImageView> views;
      for (auto& [k, v] : texture.views) views.push_back(v);
      // The CPU caches must stop returning this view/pointer now, rather
      // than waiting until the GPU reaper destroys the old image next frame.
      evicted.insert(&texture);
      im.ForgetViews(views);
      im.Retire(texture.image, texture.memory, std::move(views), texture.last_used_frame);
      payload -= texture.payload_bytes;
      im.textures.erase(t);
    }
    im.cached_payload_bytes = payload;
    im.cache_evictions += evicted.size();
    if (!evicted.empty()) {
      ++im.views_epoch;
      ++im.answers_epoch;
      im.full_epoch = im.answers_epoch;
      im.memo.for_each_value([&](Impl::Memo& memo) {
        InvalidateEvictedTextureMemo(memo,[&](const void* texture){return evicted.contains(texture);});
      });
      if (evicted.contains(im.out_texture)) im.out_texture = nullptr;
      if (evicted.contains(im.last_texture)) im.last_texture = nullptr;
    }
    if (im.checked.size() > 16384) {
      im.checked.clear();
    }
  }
  stats_.live_textures = im.textures.size();
  // Every ~10 s at 60 fps: how the fetch answers were found.
  static uint64_t last_report_frame = 0;
  static TextureCacheStats last;
  if (frame >= last_report_frame + 600) {
    const double frames = double(frame - last_report_frame);
    if (last_report_frame) {
      REXLOG_INFO("[native] texture answers per frame: {:.0f} looked up in full, {:.1f} targeted "
                  "forgets ({:.1f} answers dropped), {:.2f} whole-memo clears",
                  double(stats_.uncached - last.uncached) / frames,
                  double(stats_.memo_targeted - last.memo_targeted) / frames,
                  double(stats_.memo_dropped - last.memo_dropped) / frames,
                  double(stats_.memo_full_clears - last.memo_full_clears) / frames);
    }
    REXLOG_INFO("[native] material cache: {} live, {} MiB payload, {} MiB retention budget, {} evicted total",
                im.textures.size(), im.cached_payload_bytes >> 20,
                REXCVAR_GET(p2_native_texture_cache_mb), im.cache_evictions);
    REXLOG_INFO("[native] texture trim sorts: {} performed, {} skipped ({} candidates), guard={}",
                im.trim_sorts, im.trim_sorts_skipped, im.trim_candidates_skipped, im.trim_sort_guard);
#if !defined(P2_RELEASE_DIAGNOSTICS_OFF)
    REXLOG_INFO("[native] texture trim sort CPU: within_budget_ns={} candidates={} over_budget_ns={} candidates={}",
                im.trim_sort_ns[0], im.trim_sort_candidates[0], im.trim_sort_ns[1], im.trim_sort_candidates[1]);
#endif
    last = stats_;
    last_report_frame = frame;
  }
}

VkImageView TextureCache::GetResolveDestinationView2D(uint32_t address, uint32_t guest_swizzle,
                                                      uint32_t* width_out, uint32_t* height_out) {
  Impl& im = *impl_;
  auto it = im.resolve_destinations.find(address);
  if (it == im.resolve_destinations.end()) {
    return VK_NULL_HANDLE;
  }
  ResolveDestination& dest = *it->second;
  *width_out = dest.width;
  *height_out = dest.height;
  uint32_t swizzle = GuestToHostSwizzle(guest_swizzle, dest.host_swizzle);
  uint32_t key = swizzle | (1u << 31);
  auto v = dest.texture_views.find(key);
  if (v != dest.texture_views.end()) {
    return v->second;
  }
  VkImageViewCreateInfo view = {};
  view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view.image = dest.image;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = dest.format;
  view.components = {ComponentSwizzle(swizzle, 0), ComponentSwizzle(swizzle, 1),
                     ComponentSwizzle(swizzle, 2), ComponentSwizzle(swizzle, 3)};
  view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  VkImageView result = VK_NULL_HANDLE;
  if (im.device->functions().vkCreateImageView(im.device->device(), &view, nullptr, &result) !=
      VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  dest.texture_views.emplace(key, result);
  return result;
}

uint64_t TextureCache::views_epoch() const { return impl_->views_epoch; }

uint64_t TextureCache::ViewId(VkImageView view) {
  Impl& im = *impl_;
  if (im.view_ids.size() > 65536) {
    // Mostly destroyed views by now: start over. Ids already handed out stop
    // matching (ViewAlive), so whatever holds them rebuilds.
    im.view_ids.clear();
  }
  uint64_t& id = im.view_ids[uint64_t(reinterpret_cast<uintptr_t>(view))];
  if (!id) id = im.next_view_id++;
  return id;
}

bool TextureCache::ViewAlive(VkImageView view, uint64_t id) const {
  const uint64_t* known = impl_->view_ids.find(uint64_t(reinterpret_cast<uintptr_t>(view)));
  return known && *known == id;
}

uint64_t TextureCache::answers_epoch() const { return impl_->answers_epoch; }

void* TextureCache::last_texture() const { return impl_->out_texture; }
bool TextureCache::DebugTextureImage(void* texture, VkImage* image, VkFormat* format) const {
  const Texture* t = static_cast<const Texture*>(texture);
  if (!t || !t->image) return false;
  *image = t->image;
  *format = t->format_unorm;
  return true;
}

uint64_t TextureCache::last_valid_until() const { return impl_->out_valid_until; }
uint32_t TextureCache::last_range_lo() const { return impl_->out_lo; }
uint32_t TextureCache::last_range_hi() const { return impl_->out_hi; }
bool TextureCache::AnswersUnchangedFor(uint64_t since, uint32_t lo, uint32_t hi) const {
  const Impl& im = *impl_;
  if (since == im.answers_epoch) return true;
  if (since > im.answers_epoch || im.full_epoch > since) return false;
  // Every move after `since` is a targeted forget (full ones are excluded above), one ring entry each.
  const uint64_t moves = im.answers_epoch - since;
  if (moves > 64 || moves > im.forget_count) return false;
  for (uint64_t i = 1; i <= moves; ++i) {
    const auto& e = im.forget_ring[(im.forget_count - i) % Impl::kForgetRing];
    if (e.epoch <= since) return false;  // the ring does not hold what we need: be safe
    if (e.address >= lo && e.address < hi) return false;
  }
  return true;
}

void TextureCache::Touch(void* texture, uint64_t submission) {
  auto* t = static_cast<Texture*>(texture);
  t->last_used_submission = submission;
  t->last_used_frame = impl_->frame;
}

std::string TextureCache::TakeUploadReport() {
  auto& stats = impl_->upload_stats;
  if (stats.empty()) return {};
  std::vector<const Impl::UploadStat*> sorted;
  for (auto& [k, u] : stats) sorted.push_back(&u);
  std::sort(sorted.begin(), sorted.end(),
            [](auto* a, auto* b) { return a->count > b->count; });
  std::string line;
  for (size_t i = 0; i < sorted.size() && i < 6; ++i) {
    const auto& u = *sorted[i];
    line += fmt::format("{}{:08X} fmt {} {}x{}: {} ({} KB, last {:04X})", i ? " | " : "",
                        u.address, u.format, u.width, u.height, u.count, u.bytes >> 10,
                        uint32_t(u.last_hash & 0xFFFF));
  }
  stats.clear();
  return line;
}

bool TextureCache::WantsDepthWords(uint32_t address) const {
  return impl_->depth_words_wanted.count(address) != 0;
}

void TextureCache::SetComputeCopy(ComputeCopy copy) { impl_->compute_copy = std::move(copy); }

bool TextureCache::ColorAttachmentCapable(VkFormat format) {
  Impl& im = *impl_;
  auto it = im.attachment_capable.find(uint32_t(format));
  if (it != im.attachment_capable.end()) return it->second;
  VkFormatProperties properties = {};
  im.device->vulkan_instance()->functions().vkGetPhysicalDeviceFormatProperties(
      im.device->physical_device(), format, &properties);
  bool capable =
      (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
  im.attachment_capable.emplace(uint32_t(format), capable);
  return capable;
}

bool TextureCache::StorageCapable(VkFormat format) {
  Impl& im = *impl_;
  auto it = im.storage_capable.find(uint32_t(format));
  if (it != im.storage_capable.end()) return it->second;
  VkFormatProperties properties = {};
  im.device->vulkan_instance()->functions().vkGetPhysicalDeviceFormatProperties(
      im.device->physical_device(), format, &properties);
  bool capable = (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
  im.storage_capable.emplace(uint32_t(format), capable);
  return capable;
}

namespace {
ResolveDestination* ReuseDestination(ResolveDestination& dest, uint32_t width, uint32_t height,
                                     VkFormat format, uint32_t swizzle, uint64_t frame) {
  if (dest.width < width || dest.height < height || dest.format != format) return nullptr;
  dest.host_swizzle = swizzle;
  dest.last_written_frame = frame;
  return &dest;
}
}  // namespace

ResolveDestination* TextureCache::FindResolveDestination(uint32_t address, uint32_t width,
                                                         uint32_t height, VkFormat format,
                                                         uint32_t host_swizzle) {
  auto& im = *impl_;
  auto it = im.resolve_destinations.find(address);
  if (it == im.resolve_destinations.end()) return nullptr;
  return ReuseDestination(*it->second, width, height, format, host_swizzle, im.frame);
}

ResolveDestination* TextureCache::ReuseForQueuedCopy(uint32_t address, uint32_t width,
                                                     uint32_t height, VkFormat format,
                                                     uint32_t host_swizzle) {
  auto& im = *impl_;
  auto it = im.resolve_destinations.find(address);
  if (it == im.resolve_destinations.end() || !it->second->sized.empty() ||
      im.composite_index_dirty || im.composites_by_member.count(address)) return nullptr;
  return ReuseDestination(*it->second, width, height, format, host_swizzle, im.frame);
}

void TextureCache::CopyToSized(ResolveDestination& dest, VkCommandBuffer commands) {
  Impl& im = *impl_;
  if (im.composite_index_dirty) {
    im.composite_index_dirty = false;
    im.composites_by_member.clear();
    for (auto& [key, comp] : im.composites) {
      if (comp->none) continue;
      for (const auto& m : comp->members) {
        auto& list = im.composites_by_member[m.address];
        if (list.empty() || list.back() != comp.get()) list.push_back(comp.get());
      }
    }
  }
  auto found = im.composites_by_member.find(dest.address);
  if (found != im.composites_by_member.end()) for (Impl::Composite* comp : found->second) {
    if (comp->none || !comp->storage_view || !dest.view || !impl_->compute_copy) continue;
    for (const auto& m : comp->members) {
      if (m.address != dest.address) continue;
      const uint32_t w = std::min(dest.width, comp->width - std::min(m.x, comp->width));
      const uint32_t hh = std::min(dest.height, comp->height - std::min(m.y, comp->height));
      if (w && hh) {
        impl_->compute_copy(commands, dest.view, comp->storage_view, 0, 0, int32_t(m.x),
                            int32_t(m.y), w, hh, VK_FORMAT_UNDEFINED);
      }
    }
  }
  if (dest.sized.empty()) {
    return;
  }
  const auto& dfn = impl_->device->functions();
  VkMemoryBarrier between = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
  dfn.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &between, 0, nullptr, 0,
                           nullptr);
  for (auto& sized : dest.sized) {
    if (sized->storage_view && dest.view && impl_->compute_copy &&
        impl_->compute_copy(commands, dest.view, sized->storage_view, 0, 0, 0, 0,
                            std::min(sized->width, dest.width),
                            std::min(sized->height, dest.height),
                            sized->color_target ? dest.format : VK_FORMAT_UNDEFINED)) {
      sized->filled = true;
      continue;
    }
    VkImageCopy region = {};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = region.srcSubresource;
    region.extent = {std::min(sized->width, dest.width), std::min(sized->height, dest.height), 1};
    Extra(impl_->device).vkCmdCopyImage(commands, dest.image, VK_IMAGE_LAYOUT_GENERAL, sized->image,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    sized->filled = true;
  }
}

ResolveDestination::Sized* TextureCache::FindAtlas(uint32_t address, uint32_t width,
                                                   uint32_t height, VkFormat format,
                                                   uint32_t* row) {
  const uint32_t row_bytes = width * 4;
  if (!row_bytes || format != VK_FORMAT_R32_SFLOAT) return nullptr;
  // The nearest one below: an atlas the game used before at a lower address may still be here.
  ResolveDestination::Sized* found = nullptr;
  uint32_t found_key = 0;
  for (auto& [key, dest] : impl_->resolve_destinations) {
    if ((key & kDepthWordsTag) || dest->format != format || key > address) continue;
    if (found && key < found_key) continue;
    const uint32_t offset = address - key;
    if (offset % (row_bytes * 32)) continue;
    const uint32_t first = offset / row_bytes;
    for (auto& sized : dest->sized) {
      if (sized->width == width && sized->storage_view && first + height <= sized->height) {
        found = sized.get();
        found_key = key;
        *row = first;
        break;
      }
    }
  }
  return found;
}

const ResolveDestination* TextureCache::FindResolveDestination(uint32_t address) const {
  auto it = impl_->resolve_destinations.find(address);
  return it == impl_->resolve_destinations.end() ? nullptr : it->second.get();
}

ResolveDestination* TextureCache::GetResolveDestination(uint32_t address, uint32_t width,
                                                        uint32_t height, VkFormat format,
                                                        uint32_t host_swizzle,
                                                        VkCommandBuffer commands) {
  Impl& im = *impl_;
  const auto& dfn = im.device->functions();
  VkDevice d = im.device->device();
  auto it = im.resolve_destinations.find(address);
  if (it != im.resolve_destinations.end() && it->second->format != format &&
      REXCVAR_GET(p2_native_resolve_format_alternates)) {
    // Keep the other format's image for its readers; take (or make) this format's.
    auto key = [address](VkFormat f) { return (uint64_t(address) << 32) | uint32_t(f); };
    auto& parked = im.resolve_alternates[key(it->second->format)];
    if (parked) {
      ResolveDestination& old = *parked;
      std::vector<VkImageView> views;
      if (old.view) views.push_back(old.view);
      for (auto& [k, v] : old.texture_views) views.push_back(v);
      im.Retire(old.image, old.memory, std::move(views), im.frame);
      for (auto& sized : old.sized) {
        std::vector<VkImageView> sized_views;
        for (auto& [k, v] : sized->views) sized_views.push_back(v);
        im.Retire(sized->image, sized->memory, std::move(sized_views), im.frame);
      }
    }
    parked = std::move(it->second);
    im.resolve_destinations.erase(it);
    auto back = im.resolve_alternates.find(key(format));
    if (back != im.resolve_alternates.end() && back->second) {
      im.resolve_destinations.emplace(address, std::move(back->second));
      im.resolve_alternates.erase(back);
    }
    im.ForgetAnswersAt(address, stats_);
    it = im.resolve_destinations.find(address);
  }
  if (it != im.resolve_destinations.end()) {
    ResolveDestination& dest = *it->second;
    if (ReuseDestination(dest, width, height, format, host_swizzle, im.frame)) return &dest;
    width = std::max(width, dest.width);
    height = std::max(height, dest.height);
    std::vector<VkImageView> views;
    if (dest.view) views.push_back(dest.view);
    for (auto& [k, v] : dest.texture_views) views.push_back(v);
    im.Retire(dest.image, dest.memory, std::move(views), im.frame);
    for (auto& sized : dest.sized) {
      std::vector<VkImageView> sized_views;
      for (auto& [k, v] : sized->views) sized_views.push_back(v);
      im.Retire(sized->image, sized->memory, std::move(sized_views), im.frame);
    }
    im.resolve_destinations.erase(it);
    im.ForgetAnswersAt(address, stats_);
  }

  // Fetches of this address that were answered from memory must now find it.
  im.ForgetAnswersAt(address, stats_);
  auto dest = std::make_unique<ResolveDestination>();
  dest->address = address;
  dest->width = width;
  dest->height = height;
  dest->format = format;
  dest->host_swizzle = host_swizzle;
  dest->last_written_frame = im.frame;
  VkImageCreateInfo info = {};
  info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = format;
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  // Depth resolves, and color ones where the format allows, are written by
  // compute passes.
  if (format == VK_FORMAT_R32_SFLOAT || StorageCapable(format)) {
    info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
  }
  if (ColorAttachmentCapable(format)) info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          im.device, info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, dest->image,
          dest->memory)) {
    REXLOG_ERROR("[native] Could not create a {}x{} resolve destination", width, height);
    return nullptr;
  }
  VkImageViewCreateInfo view = {};
  view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view.image = dest->image;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = format;
  view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  dfn.vkCreateImageView(d, &view, nullptr, &dest->view);
  // Resolve destinations stay in GENERAL: they are copied into and sampled
  // alternately, and on this GPU the layout has no cost.
  VkImageMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = dest->image;
  barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  dfn.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
  VkClearColorValue black = {};
  VkImageSubresourceRange range = rex::ui::vulkan::util::InitializeSubresourceRange();
  dfn.vkCmdClearColorImage(commands, dest->image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
  ResolveDestination* result = dest.get();
  im.resolve_destinations.emplace(address, std::move(dest));
  return result;
}

VkImageView TextureCache::GetCompositeView(const xenos::xe_gpu_texture_fetch_t& fetch,
                                           uint32_t width, uint32_t height, uint32_t base_address,
                                           UploadTarget& upload) {
  Impl& im = *impl_;
  if (!REXCVAR_GET(p2_native_resolve_composites) || !fetch.tiled) return VK_NULL_HANDLE;
  const uint64_t key = (uint64_t(base_address) << 32) ^ (uint64_t(width) << 16) ^ height ^
                       (uint64_t(fetch.pitch) << 48);
  auto& slot = im.composites[key];
  if (!slot) slot = std::make_unique<Impl::Composite>();
  Impl::Composite& comp = *slot;
  if (comp.epoch != im.answers_epoch) {
    comp.epoch = im.answers_epoch;
    const bool was_none = comp.none;
    if (comp.layout_format != uint32_t(fetch.format)) {
      comp.layout_format = uint32_t(fetch.format);
      xenos::TextureFormat format = rex::graphics::GetBaseFormat(fetch.format);
      const FormatInfo* info = FormatInfo::Get(format);
      comp.bpb_log2 = rex::log2_floor(info->bytes_per_block());
      comp.block_width = info->block_width;
      texture_util::TextureGuestLayout layout = texture_util::GetGuestTextureLayout(
          fetch.dimension, fetch.pitch, width, height, 1, fetch.tiled, format, fetch.packed_mips,
          true, 0);
      comp.extent = layout.base.level_data_extent_bytes;
      comp.pitch_blocks = layout.base.row_pitch_bytes >> comp.bpb_log2;
      comp.tile_index_ready = false;
    }
    const uint32_t extent = comp.extent;
    const uint32_t pitch_blocks = comp.pitch_blocks;
    struct { uint32_t block_width; } info_s{comp.block_width};
    const auto* info = &info_s;
    std::vector<Impl::Composite::Member> members;
    VkFormat member_format = VK_FORMAT_UNDEFINED;
    uint32_t swizzle = 0;
    bool inside = false;
    const auto& sorted = im.SortedDests();
    auto first = std::lower_bound(sorted.begin(), sorted.end(), base_address,
                                  [](const auto& e, uint32_t a) { return e.first < a; });
    for (auto sit = first; sit != sorted.end() && sit->first < base_address + extent; ++sit) {
      const uint32_t address = sit->first;
      ResolveDestination* dest = sit->second;
      if (address & kDepthWordsTag) continue;
      if (address < base_address || address >= base_address + extent) continue;
      if (member_format != VK_FORMAT_UNDEFINED && dest->format != member_format) continue;
      // Only resolves made for this texture: their destination pitch is the texture's
      // (a separate small texture that merely lies inside the range is not part of it).
      if (dest->guest_pitch != pitch_blocks * info->block_width) continue;
      const uint32_t offset = address - base_address;
      if (!comp.tile_index_ready) {
        comp.tile_index.Build(comp.pitch_blocks, height, [&](uint32_t x, uint32_t y) {
          return texture_util::GetTiledOffset2D(int32_t(x), int32_t(y), comp.pitch_blocks, comp.bpb_log2);
        });
        comp.tile_index_ready = true;
      }
      const auto* origin = comp.tile_index.Find(offset);
      if (!origin) continue;
      members.push_back({address, origin->x, origin->y});
      if (offset) inside = true;
      member_format = dest->format;
      swizzle = dest->host_swizzle;
    }
    comp.none = !inside || members.size() < 2;
    // PERF pass 48: composites_by_member depends only on which addresses non-empty composites hold, so the
    // index is rebuilt (CopyToSized) only when those change, not on every re-check (profile pass 48: 4 % of
    // the ring thread in the rebuild).
    bool member_addresses_changed = comp.members.size() != members.size();
    for (size_t i = 0; !member_addresses_changed && i < members.size(); ++i)
      member_addresses_changed = comp.members[i].address != members[i].address;
    if (comp.none != was_none || (!comp.none && member_addresses_changed)) im.composite_index_dirty = true;
    if (comp.none) return VK_NULL_HANDLE;
    const bool rebuild = !comp.image || comp.format != member_format || comp.width != width ||
                         comp.height != height;
    comp.members = std::move(members);
    comp.base = base_address;
    comp.host_swizzle = swizzle;
    if (rebuild) {
      std::vector<VkImageView> views;
      for (auto& [k, v] : comp.views) views.push_back(v);
      if (comp.storage_view) views.push_back(comp.storage_view);
      if (comp.image) im.Retire(comp.image, comp.memory, std::move(views), im.frame);
      comp.views.clear();
      comp.image = VK_NULL_HANDLE;
      comp.storage_view = VK_NULL_HANDLE;
      comp.format = member_format;
      comp.width = width;
      comp.height = height;
      if (!StorageCapable(member_format) && member_format != VK_FORMAT_R32_SFLOAT) {
        comp.none = true;
        im.composite_index_dirty = true;
        return VK_NULL_HANDLE;
      }
      VkImageCreateInfo ci = {};
      ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
      ci.imageType = VK_IMAGE_TYPE_2D;
      ci.format = member_format;
      ci.extent = {width, height, 1};
      ci.mipLevels = 1;
      ci.arrayLayers = 1;
      ci.samples = VK_SAMPLE_COUNT_1_BIT;
      ci.tiling = VK_IMAGE_TILING_OPTIMAL;
      ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
              im.device, ci, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, comp.image,
              comp.memory)) {
        comp.none = true;
        im.composite_index_dirty = true;
        return VK_NULL_HANDLE;
      }
      const auto& dfn = im.device->functions();
      VkImageViewCreateInfo plain = {};
      plain.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      plain.image = comp.image;
      plain.viewType = VK_IMAGE_VIEW_TYPE_2D;
      plain.format = member_format;
      plain.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
      dfn.vkCreateImageView(im.device->device(), &plain, nullptr, &comp.storage_view);
      VkImageMemoryBarrier barrier = {};
      barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                              VK_ACCESS_SHADER_WRITE_BIT;
      barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = comp.image;
      barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
      dfn.vkCmdPipelineBarrier(upload.setup_commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT |
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 0, nullptr, 1, &barrier);
      VkClearColorValue black = {};
      VkImageSubresourceRange range = rex::ui::vulkan::util::InitializeSubresourceRange();
      dfn.vkCmdClearColorImage(upload.setup_commands, comp.image, VK_IMAGE_LAYOUT_GENERAL, &black,
                               1, &range);
      // Last frame's contents of the members until their next resolves.
      for (const auto& m : comp.members) {
        auto it = im.resolve_destinations.find(m.address);
        if (it == im.resolve_destinations.end() || !im.compute_copy) continue;
        ResolveDestination& dest = *it->second;
        const uint32_t w = std::min(dest.width, width - std::min(m.x, width));
        const uint32_t hh = std::min(dest.height, height - std::min(m.y, height));
        if (w && hh) {
          im.compute_copy(upload.setup_commands, dest.view, comp.storage_view, 0, 0,
                          int32_t(m.x), int32_t(m.y), w, hh, VK_FORMAT_UNDEFINED);
        }
      }
      std::string where;
      for (const auto& m : comp.members) where += fmt::format(" {:08X}@{},{}", m.address, m.x, m.y);
      REXLOG_INFO("[native] Composite texture {:08X} {}x{} (pitch {} blocks, vk{}) from {} "
                  "resolves:{}", base_address, width, height, pitch_blocks,
                  uint32_t(member_format), comp.members.size(), where);
    }
  }
  if (comp.none || !comp.image) return VK_NULL_HANDLE;
  uint32_t swizzle = GuestToHostSwizzle(fetch.swizzle, comp.host_swizzle);
  auto v = comp.views.find(swizzle);
  if (v != comp.views.end()) return v->second;
  VkImageViewCreateInfo view = {};
  view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view.image = comp.image;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
  view.format = comp.format;
  view.components = {ComponentSwizzle(swizzle, 0), ComponentSwizzle(swizzle, 1),
                     ComponentSwizzle(swizzle, 2), ComponentSwizzle(swizzle, 3)};
  view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  VkImageView result = VK_NULL_HANDLE;
  if (im.device->functions().vkCreateImageView(im.device->device(), &view, nullptr, &result) !=
      VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  comp.views.emplace(swizzle, result);
  return result;
}

VkImageView TextureCache::GetView(const xenos::xe_gpu_texture_fetch_t& fetch,
                                  xenos::FetchOpDimension dimension, bool is_signed,
                                  UploadTarget& upload) {
  Impl& im = *impl_;
  im.out_texture = nullptr;
  im.out_valid_until = im.frame;
  im.out_lo = im.out_hi = 0;
  VkImageView null_view = dimension == xenos::FetchOpDimension::kCube
                              ? im.null_views[1]
                              : (dimension == xenos::FetchOpDimension::k3DOrStacked &&
                                         fetch.dimension == xenos::DataDimension::k3D
                                     ? im.null_views[2]
                                     : im.null_views[0]);
  if (fetch.type != xenos::FetchConstantType::kTexture) {
    return null_view;
  }
  // Entries are overwritten, not cleared each frame: freeing and allocating
  // map nodes every frame contended the allocator lock with the pipeline
  // compiler thread.
  if (im.memo.size() > 16384) {
    im.ClearMemo();
    ++im.answers_epoch;
    im.full_epoch = im.answers_epoch;
    ++stats_.memo_full_clears;
  }
  uint64_t memo_key = XXH3_64bits_withSeed(&fetch, sizeof(fetch),
                                           uint64_t(dimension) | (uint64_t(is_signed) << 2));
  Impl::Memo& memo = im.memo[memo_key];
  if (memo.view && (memo.frame == im.frame || memo.valid_until >= im.frame)) {
    if (memo.texture) {
      memo.texture->last_used_submission = upload.submission;
      // What frees the texture once the GPU is done with it goes by this.
      memo.texture->last_used_frame = im.frame;
    }
    im.out_texture = memo.texture;
    im.out_valid_until = memo.texture ? memo.valid_until : im.frame;
    im.out_lo = memo.lo;
    im.out_hi = memo.hi;
    return memo.view;
  }
  im.last_valid_until = im.frame;
  ++stats_.uncached;
  VkImageView result_view = GetViewUncached(fetch, dimension, is_signed, upload, null_view);
  // The memory a resolve destination could change this answer from: the base
  // address (its own destination, alternates, depth words) up to a generous
  // bound on the texture's extent (composite members inside it).
  uint32_t range_lo = 0, range_hi = 0;
  {
    uint32_t w1, h1, d1, bp, mp, mml;
    texture_util::GetSubresourcesFromFetchConstant(fetch, &w1, &h1, &d1, &bp, &mp, nullptr,
                                                   &mml);
    const uint64_t base = uint64_t(bp) << 12;
    const uint64_t row = std::max<uint64_t>(uint64_t(fetch.pitch) * 32,
                                            (uint64_t(w1) + 32) & ~uint64_t(31));
    const uint64_t rows = (uint64_t(h1) + 32) & ~uint64_t(31);
    const uint64_t bound = row * rows * 16 * (uint64_t(d1) + 1) * 2 + 0x10000;
    range_lo = uint32_t(base);
    range_hi = uint32_t(std::min<uint64_t>(base + bound, 0xFFFFFFFFull));
  }
  // GetViewUncached may have cleared the memo (a texture was replaced).
  Impl::Memo& stored = im.memo[memo_key];
  stored = Impl::Memo{im.frame, result_view, im.last_texture,
                      im.last_texture ? im.last_valid_until : im.frame};
  stored.lo = range_lo;
  stored.hi = range_hi;
  im.RecordMemoRange(memo_key, stored);
  im.out_texture = im.last_texture;
  im.out_valid_until = im.last_texture ? im.last_valid_until : im.frame;
  im.out_lo = range_lo;
  im.out_hi = range_hi;
  return result_view;
}

VkImageView TextureCache::GetViewUncached(const xenos::xe_gpu_texture_fetch_t& fetch,
                                          xenos::FetchOpDimension dimension, bool is_signed,
                                          UploadTarget& upload, VkImageView null_view) {
  Impl& im = *impl_;
  const auto& dfn = im.device->functions();
  VkDevice d = im.device->device();
  im.last_texture = nullptr;

  uint32_t width_minus_1, height_minus_1, depth_minus_1, base_page, mip_page, mip_max_level;
  texture_util::GetSubresourcesFromFetchConstant(fetch, &width_minus_1, &height_minus_1,
                                                 &depth_minus_1, &base_page, &mip_page, nullptr,
                                                 &mip_max_level);
  if (!base_page && !mip_page) {
    return null_view;
  }

  // A texture a resolve wrote: the image, not the memory.
  if (fetch.dimension != xenos::DataDimension::k3D &&
      fetch.dimension != xenos::DataDimension::kCube &&
      dimension != xenos::FetchOpDimension::kCube) {
    if (depth_minus_1 == 0) {
      if (VkImageView composite = GetCompositeView(fetch, width_minus_1 + 1, height_minus_1 + 1,
                                                   base_page << 12, upload)) {
        ++stats_.resolved_hits;
        return composite;
      }
    }
    auto it = im.resolve_destinations.find(base_page << 12);
    // Prototype 2: when the address was last resolved in a format of another size than the
    // fetch reads, the resolve in a matching size (kept as an alternate) is the one it means.
    if (it != im.resolve_destinations.end() && !im.resolve_alternates.empty()) {
      const uint32_t want = FormatInfo::Get(rex::graphics::GetBaseFormat(fetch.format))
                                ->bytes_per_block();
      auto bytes_of = [](VkFormat f) -> uint32_t {
        switch (f) {
          case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM:
          case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R32G32_SFLOAT: return 8;
          case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
          default: return 4;
        }
      };
      if (bytes_of(it->second->format) != want) {
        const uint64_t lo = uint64_t(base_page << 12) << 32;
        for (auto& [k, alt] : im.resolve_alternates) {
          if ((k & 0xFFFFFFFF00000000ull) == lo && alt && bytes_of(alt->format) == want) {
            static uint32_t logged = 0;
            if (logged < 8) {
              ++logged;
              REXLOG_INFO("[native] {:08X} sampled as {}-byte texels: the alternate resolve "
                          "image (vk{}) instead of the last one (vk{})", base_page << 12, want,
                          uint32_t(alt->format), uint32_t(it->second->format));
            }
            // Treat it as the destination for the rest of this lookup.
            ResolveDestination* alt_dest = alt.get();
            uint32_t swizzle = GuestToHostSwizzle(fetch.swizzle, alt_dest->host_swizzle);
            const uint32_t fw = width_minus_1 + 1, fh = height_minus_1 + 1;
            if (fw == alt_dest->width && fh == alt_dest->height) {
              auto v = alt_dest->texture_views.find(swizzle);
              if (v != alt_dest->texture_views.end()) return v->second;
              VkImageViewCreateInfo view = {};
              view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
              view.image = alt_dest->image;
              view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
              view.format = alt_dest->format;
              view.components = {ComponentSwizzle(swizzle, 0), ComponentSwizzle(swizzle, 1),
                                 ComponentSwizzle(swizzle, 2), ComponentSwizzle(swizzle, 3)};
              view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
              VkImageView result = VK_NULL_HANDLE;
              if (dfn.vkCreateImageView(d, &view, nullptr, &result) != VK_SUCCESS) return null_view;
              alt_dest->texture_views.emplace(swizzle, result);
              ++stats_.resolved_hits;
              return result;
            }
            break;
          }
        }
      }
    }
    if (it != im.resolve_destinations.end() && it->second->format == VK_FORMAT_R32_SFLOAT) {
      // A depth resolve: floats for depth formats, the memory words for the rest.
      xenos::TextureFormat format = rex::graphics::GetBaseFormat(fetch.format);
      bool depth_format = format == xenos::TextureFormat::k_24_8 ||
                          format == xenos::TextureFormat::k_24_8_FLOAT;
      static uint32_t logged_formats = 0;
      if (!(logged_formats & (1u << (uint32_t(format) & 31)))) {
        logged_formats |= 1u << (uint32_t(format) & 31);
        REXLOG_INFO("[native] Depth resolve at {:08X} sampled as texture format {}",
                    base_page << 12, uint32_t(format));
      }
      if (!depth_format) {
        im.depth_words_wanted.insert(base_page << 12);
        auto words = im.resolve_destinations.find((base_page << 12) | kDepthWordsTag);
        if (words != im.resolve_destinations.end()) {
          it = words;
        }
      }
    }
    if (it != im.resolve_destinations.end()) {
      ResolveDestination& dest = *it->second;
      uint32_t swizzle = GuestToHostSwizzle(fetch.swizzle, dest.host_swizzle);
      const uint32_t fetch_width = width_minus_1 + 1, fetch_height = height_minus_1 + 1;
      if ((fetch_width != dest.width || fetch_height != dest.height) && fetch_width <= 8192 &&
          fetch_height <= 8192 && depth_minus_1 == 0) {
        ResolveDestination::Sized* sized = nullptr;
        for (auto& candidate : dest.sized) {
          if (candidate->width == fetch_width && candidate->height == fetch_height) {
            sized = candidate.get();
          }
        }
        if (!sized && dest.sized.size() < 4) {
          auto created = std::make_unique<ResolveDestination::Sized>();
          created->width = fetch_width;
          created->height = fetch_height;
          VkImageCreateInfo info = {};
          info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
          info.imageType = VK_IMAGE_TYPE_2D;
          info.format = dest.format;
          info.extent = {fetch_width, fetch_height, 1};
          info.mipLevels = 1;
          info.arrayLayers = 1;
          info.samples = VK_SAMPLE_COUNT_1_BIT;
          info.tiling = VK_IMAGE_TILING_OPTIMAL;
          info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
          const bool storage = im.compute_copy && StorageCapable(dest.format);
          if (storage) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
          // R32F: the shadow atlas (B:111); others: fragment copies (B:112).
          const bool color_target = storage && ColorAttachmentCapable(dest.format);
          if (color_target) info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
          info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
          if (rex::ui::vulkan::util::CreateDedicatedAllocationImage(
                  im.device, info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal,
                  created->image, created->memory)) {
            if (storage) {
              VkImageViewCreateInfo plain = {};
              plain.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
              plain.image = created->image;
              plain.viewType = VK_IMAGE_VIEW_TYPE_2D;
              plain.format = dest.format;
              plain.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
              if (dfn.vkCreateImageView(d, &plain, nullptr, &created->storage_view) !=
                  VK_SUCCESS) {
                created->storage_view = VK_NULL_HANDLE;
              } else {
                created->views.emplace(0xFFFFFFFFu, created->storage_view);
                created->color_target = color_target;
              }
            }
            // Into GENERAL before this submission's draws; filled by the next
            // resolve to this address, which runs after them.
            VkImageMemoryBarrier barrier = {};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = created->image;
            barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
            dfn.vkCmdPipelineBarrier(upload.setup_commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT |
                                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &barrier);
            REXLOG_INFO("[native] Resolve at {:08X} ({}x{}) sampled as {}x{}: exact-size copy",
                        dest.address, dest.width, dest.height, fetch_width, fetch_height);
            sized = created.get();
            dest.sized.push_back(std::move(created));
          }
        }
        // Until the first resolve after it was made, the whole image (once).
        if (sized && sized->filled) {
          auto sv = sized->views.find(swizzle);
          if (sv != sized->views.end()) {
            ++stats_.resolved_hits;
            return sv->second;
          }
          VkImageViewCreateInfo view = {};
          view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
          view.image = sized->image;
          view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
          view.format = dest.format;
          view.components = {ComponentSwizzle(swizzle, 0), ComponentSwizzle(swizzle, 1),
                             ComponentSwizzle(swizzle, 2), ComponentSwizzle(swizzle, 3)};
          view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
          VkImageView result = VK_NULL_HANDLE;
          if (dfn.vkCreateImageView(d, &view, nullptr, &result) != VK_SUCCESS) {
            return null_view;
          }
          sized->views.emplace(swizzle, result);
          ++stats_.resolved_hits;
          return result;
        }
      }
      auto v = dest.texture_views.find(swizzle);
      if (v != dest.texture_views.end()) {
        ++stats_.resolved_hits;
        return v->second;
      }
      VkImageViewCreateInfo view = {};
      view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      view.image = dest.image;
      view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      view.format = dest.format;
      view.components = {ComponentSwizzle(swizzle, 0), ComponentSwizzle(swizzle, 1),
                         ComponentSwizzle(swizzle, 2), ComponentSwizzle(swizzle, 3)};
      view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
      VkImageView result = VK_NULL_HANDLE;
      if (dfn.vkCreateImageView(d, &view, nullptr, &result) != VK_SUCCESS) {
        return null_view;
      }
      dest.texture_views.emplace(swizzle, result);
      ++stats_.resolved_hits;
      return result;
    }
  }

  xenos::TextureFormat format = rex::graphics::GetBaseFormat(fetch.format);
  HostFormat host_format = GetHostFormat(format);
  // 1D and 3D textures are not handled. 1D ones were tried as 2D textures a
  // texel tall; the first run with them had Free Skate's world geometry
  // stretched and untextured, which it never was with them drawn empty.
  // Prototype 2: 3D textures are handled (its colour grading LUT is 32x32x32 k_8_8_8_8; without
  // it the whole 3D scene came out black on hardware, run02).
  if (host_format.conversion == Conversion::kUnsupported ||
      (fetch.dimension == xenos::DataDimension::k3D && !REXCVAR_GET(p2_native_3d_textures)) ||
      fetch.dimension == xenos::DataDimension::k1D) {
    ++stats_.unsupported;
    ++stats_.pending;
    static std::unordered_set<uint32_t> logged;
    uint32_t what = (uint32_t(format) << 4) | uint32_t(fetch.dimension);
    if (logged.insert(what).second) {
      REXLOG_WARN("[native] Texture not handled: format {}, dimension {}, {}x{}x{}",
                  uint32_t(format), uint32_t(fetch.dimension), width_minus_1 + 1,
                  height_minus_1 + 1, depth_minus_1 + 1);
    }
    return null_view;
  }
  if ((fetch.dimension == xenos::DataDimension::kCube) !=
      (dimension == xenos::FetchOpDimension::kCube)) {
    return null_view;
  }

  TextureLayoutKey key = {};
  key.base_page = base_page;
  key.mip_page = mip_page;
  key.width_minus_1 = width_minus_1;
  key.height_minus_1 = height_minus_1;
  key.depth_or_array_size_minus_1 = depth_minus_1;
  key.pitch = fetch.pitch;
  key.mip_max_level = mip_max_level;
  key.format = uint32_t(format);
  key.dimension = uint32_t(fetch.dimension);
  key.endianness = uint32_t(fetch.endianness);
  key.tiled = fetch.tiled;
  key.packed_mips = fetch.packed_mips;
  uint64_t key_hash = XXH3_64bits(&key, sizeof(key));

  uint32_t width = width_minus_1 + 1;
  uint32_t height = height_minus_1 + 1;
  uint32_t layers = depth_minus_1 + 1;
  texture_util::TextureGuestLayout layout = texture_util::GetGuestTextureLayout(
      fetch.dimension, fetch.pitch, width, height, layers, fetch.tiled, format, fetch.packed_mips,
      base_page != 0, mip_max_level);

  const uint8_t* base_data =
      base_page ? im.memory->TranslatePhysical<const uint8_t*>(base_page << 12) : nullptr;
  const uint8_t* mip_data =
      mip_page ? im.memory->TranslatePhysical<const uint8_t*>(mip_page << 12) : nullptr;
  uint32_t base_size = base_page ? layout.base.level_data_extent_bytes : 0;
  uint32_t mip_size = mip_page ? layout.mips_total_extent_bytes : 0;
  if ((base_page << 12) + uint64_t(base_size) > 0x20000000u ||
      (mip_page << 12) + uint64_t(mip_size) > 0x20000000u) {
    return null_view;
  }

  // Prototype 2 diagnostic: every distinct 3D texture once (where it lives, whether a resolve
  // wrote into its range - those would need the resolve's image, not the memory - and whether the
  // guest memory holds anything at all).
  if (fetch.dimension == xenos::DataDimension::k3D && base_data) {
    static std::unordered_set<uint64_t> logged_3d;
    if (logged_3d.insert(key_hash).second && logged_3d.size() <= 32) {
      uint64_t nonzero = 0;
      for (uint32_t i = 0; i < base_size; ++i) nonzero += base_data[i] != 0;
      uint32_t resolved_inside = 0;
      for (const auto& [address, dest] : im.resolve_destinations) {
        if (address >= (base_page << 12) && address < (base_page << 12) + base_size) ++resolved_inside;
      }
      REXLOG_INFO("[native] 3D texture {:08X}: {}x{}x{} format {} tiled {} pitch {} levels {} endian {} "
                  "bytes {} non-zero {} resolve destinations inside {}",
                  base_page << 12, width, height, layers, uint32_t(format), uint32_t(fetch.tiled),
                  uint32_t(fetch.pitch), mip_max_level + 1, uint32_t(fetch.endianness), base_size,
                  nonzero, resolved_inside);
      // The guest bytes as they are, with the fetch constant, for checking the 3D untiling
      // offline (tools/lut_check.py).
      const std::string path = fmt::format("sdmc:/switch/Prototype2/logs/tex3d_{:08X}.bin",
                                           base_page << 12);
      if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(&fetch, sizeof(fetch), 1, f);
        std::fwrite(&base_size, sizeof(base_size), 1, f);
        std::fwrite(base_data, base_size, 1, f);
        std::fclose(f);
      }
    }
  }

  // The content, hashed at most once per frame for each layout.
  Impl::Checked& checked = im.checked[key_hash];
  static const bool exact_video_planes = REXCVAR_GET(p2_native_exact_video_planes);
  const bool exact_video = exact_video_planes && base_size && !mip_size &&
                           IsVideoPlane(fetch.dimension == xenos::DataDimension::k3D, fetch.tiled,
                                        format == xenos::TextureFormat::k_8, mip_max_level + 1, layers, width,
                                        height, base_size);
  uint64_t texture_hash;
  if (checked.frame == im.frame) {
    texture_hash = checked.texture_hash;
  } else {
    uint64_t content = key_hash;
    if (base_size) {
      content ^= exact_video ? checked.base.CheckExact(base_data, base_size, stats_.hash_bytes)
                             : checked.base.Check(base_data, base_size, im.frame, key_hash, stats_.hash_bytes);
    }
    if (mip_size) {
      content ^= checked.mips.Check(mip_data, mip_size, im.frame, key_hash >> 8,
                                    stats_.hash_bytes) * 0x9E3779B97F4A7C15ull;
    }
    texture_hash = content;
    checked.frame = im.frame;
    checked.texture_hash = texture_hash;
  }
  const uint64_t valid_until = exact_video ? im.frame :
      std::min(base_size ? checked.base.TrustedUntil(im.frame, key_hash) : UINT64_MAX,
               mip_size ? checked.mips.TrustedUntil(im.frame, key_hash >> 8) : UINT64_MAX);

  Texture* texture = nullptr;
  bool reuse_image = false;
  bool force_upload_now = false;
  auto existing = im.textures.find(key_hash);
  if (existing != im.textures.end() && existing->second->stream) {
    Texture& pending = *existing->second;
    pending.last_used_frame = im.frame;  // A requested pending upload is not abandoned.
    StreamJob& job = *pending.stream;
    if (!job.done.load(std::memory_order_acquire)) {
      // Still streaming in: drawn without it for now.
      ++stats_.pending;
      return null_view;
    }
    if (!job.ok) {
      im.DestroyStreamJob(job);
      if (job.image) im.DestroyNow(job.image, job.memory, {});
      im.textures.erase(existing);
      return null_view;
    }
    // Ready: copy the staging data in with this submission.
    pending.image = job.image;
    pending.memory = job.memory;
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = pending.image;
    barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdPipelineBarrier(upload.setup_commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    const UntileJob& u = job.untile;
    VkBufferImageCopy regions[xenos::kTextureMaxMips];
    for (uint32_t level = 0; level < u.level_count; ++level) {
      const LevelLayout& l = u.levels[level];
      VkBufferImageCopy& region = regions[level];
      region = {};
      region.bufferOffset = l.offset;
      region.bufferRowLength = l.blocks_x * u.block_width;
      region.bufferImageHeight = l.blocks_y * u.block_height;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, u.is_3d ? 1u : u.layers};
      region.imageExtent = {l.width, l.height, u.is_3d ? l.slices : 1u};
    }
    dfn.vkCmdCopyBufferToImage(upload.setup_commands, job.staging_buffer, pending.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u.level_count, regions);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    dfn.vkCmdPipelineBarrier(upload.setup_commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
    // The staging memory goes once this frame has been copied.
    im.retired_staging.push_back({im.frame, pending.stream});
    pending.stream.reset();
    ++stats_.streamed;
  }
  if (existing != im.textures.end()) {
    Texture& old = *existing->second;
    if (old.content_hash == texture_hash) {
      texture = &old;
    } else if (old.last_used_submission < upload.submission) {
      texture = &old;
      reuse_image = true;
    } else {
      // Already sampled with the old content in this submission. The new
      // content goes into a new image, uploaded now rather than streamed:
      // streamed, the draws would have had no texture until it arrived, and
      // one rewritten every frame was missing most of the time.
      force_upload_now = true;
      ++stats_.replaced;
      std::vector<VkImageView> views;
      for (auto& [k, v] : old.views) views.push_back(v);
      im.Retire(old.image, old.memory, std::move(views), im.frame);
      im.textures.erase(existing);
      im.ClearMemo();
      ++im.answers_epoch;
      im.full_epoch = im.answers_epoch;
      ++stats_.memo_full_clears;
    }
  }
  if (!texture || reuse_image) {
    // Upload (into a new image, or the existing one).
    const FormatInfo* format_info = FormatInfo::Get(format);
    uint32_t block_width = format_info->block_width;
    uint32_t block_height = format_info->block_height;
    uint32_t guest_bytes_per_block = format_info->bytes_per_block();
    uint32_t bpb_log2 = rex::log2_floor(guest_bytes_per_block);
    bool host_blocks = host_format.compressed;
    // Bytes per host texel for uncompressed hosts (CTX1 decompresses 4x4).
    uint32_t host_texel_bytes = host_format.host_bytes_per_texel
                                    ? host_format.host_bytes_per_texel
                                    : guest_bytes_per_block;
    const bool is_3d = fetch.dimension == xenos::DataDimension::k3D;
    uint32_t level_count = mip_max_level + 1;
    if (!base_page) {
      // Only mips present: sample them as they are, the base is black.
      level_count = mip_max_level + 1;
    }

    // Host layout: every level and layer tightly packed, rows in whole blocks.
    level_count = std::min<uint32_t>(level_count, xenos::kTextureMaxMips);
    LevelLayout levels[xenos::kTextureMaxMips];
    VkDeviceSize total = 0;
    for (uint32_t level = 0; level < level_count; ++level) {
      LevelLayout& l = levels[level];
      l.width = std::max(width >> level, 1u);
      l.height = std::max(height >> level, 1u);
      l.blocks_x = (l.width + block_width - 1) / block_width;
      l.blocks_y = (l.height + block_height - 1) / block_height;
      if (host_blocks) {
        l.host_row_bytes = l.blocks_x * guest_bytes_per_block;
        l.host_rows = l.blocks_y;
      } else {
        // Whole guest blocks, so CTX1's 4x4 output never runs off the end.
        l.host_row_bytes = l.blocks_x * block_width * host_texel_bytes;
        l.host_rows = l.blocks_y * block_height;
      }
      l.layer_bytes = VkDeviceSize(l.host_row_bytes) * l.host_rows;
      l.slices = is_3d ? std::max(layers >> level, 1u) : layers;
      l.offset = total;
      total += rex::align(l.layer_bytes * l.slices, VkDeviceSize(16));
    }

    if (REXCVAR_GET(p2_native_sync_color_lut) &&
        IsSmallColorLut(is_3d,format==xenos::TextureFormat::k_8_8_8_8,width,height,layers,total)) {
      force_upload_now=true;
    }
    if (REXCVAR_GET(p2_native_sync_video_planes) &&
        IsVideoPlane(is_3d, fetch.tiled, format == xenos::TextureFormat::k_8, level_count, layers, width, height,
                     total)) {
      force_upload_now = true;
    }

    // New large textures are created and untiled by the streaming worker, so
    // an area coming into view does not freeze a frame on hundreds of image
    // allocations (each a kernel round trip). They appear a frame or two
    // later.
    if (!reuse_image && !force_upload_now && im.sync_creates_left &&
        total <= im.sync_create_max_bytes && total <= im.sync_bytes_left) {
      --im.sync_creates_left;
      im.sync_bytes_left -= total;
      force_upload_now = true;
    }
    if (!reuse_image && !force_upload_now && total >= kStreamBytes) {
      auto job = std::make_shared<StreamJob>();
      UntileJob& u = job->untile;
      std::copy(levels, levels + level_count, u.levels);
      u.level_count = level_count;
      u.layers = layers;
      u.width = width;
      u.height = height;
      u.layout = layout;
      u.base_data = base_data;
      u.mip_data = mip_data;
      u.staging = nullptr;
      u.tiled = fetch.tiled;
      u.is_3d = is_3d;
      u.host_blocks = host_blocks;
      u.endianness = fetch.endianness;
      u.format = format;
      u.conversion = host_format.conversion;
      u.block_width = block_width;
      u.block_height = block_height;
      u.guest_bytes_per_block = guest_bytes_per_block;
      u.bpb_log2 = bpb_log2;
      u.host_texel_bytes = host_texel_bytes;
      job->staging_size = total;
      VkImageCreateInfo& info = job->info;
      info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
      info.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
      info.format = host_format.unorm;
      info.extent = {width, height, is_3d ? layers : 1u};
      info.mipLevels = level_count;
      info.arrayLayers = is_3d ? 1u : layers;
      info.samples = VK_SAMPLE_COUNT_1_BIT;
      info.tiling = VK_IMAGE_TILING_OPTIMAL;
      info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (fetch.dimension == xenos::DataDimension::kCube) {
        info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
      }
      if (host_format.snorm != VK_FORMAT_UNDEFINED) {
        info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
      }
      auto created = std::make_unique<Texture>();
      created->dimension = fetch.dimension;
      created->format_unorm = host_format.unorm;
      created->format_snorm = host_format.snorm;
      created->host_format_swizzle = host_format.swizzle;
      created->key_hash = key_hash;
      created->content_hash = texture_hash;
      created->level_count = level_count;
      created->layers = layers;
      created->payload_bytes = total;
      created->last_used_frame = im.frame;
      created->stream = job;
      im.textures.emplace(key_hash, std::move(created));
      {
        std::lock_guard<std::mutex> lock(im.stream_mutex);
        im.stream_jobs.push_back(job);
      }
      im.stream_cv.notify_one();
      ++stats_.uploads;
      stats_.upload_bytes += total;
      im.CountUpload(key_hash, base_page << 12, uint32_t(format), width, height, total,
                     texture_hash);
      return null_view;
    }

    VkDeviceSize staging_offset = 0;
    uint8_t* staging = upload.allocate(size_t(total), 16, staging_offset);
    if (!staging) {
      return null_view;
    }

    // The untiling runs on the upload worker; the submission that copies the
    // staging data into the image waits for it (WaitForUploads).
    auto job = std::make_shared<UntileJob>();
    std::copy(levels, levels + level_count, job->levels);
    job->level_count = level_count;
    job->layers = layers;
    job->width = width;
    job->height = height;
    job->layout = layout;
    job->base_data = base_data;
    job->mip_data = mip_data;
    job->staging = staging;
    job->tiled = fetch.tiled;
    job->is_3d = is_3d;
    job->host_blocks = host_blocks;
    job->endianness = fetch.endianness;
    job->format = format;
    job->conversion = host_format.conversion;
    job->block_width = block_width;
    job->block_height = block_height;
    job->guest_bytes_per_block = guest_bytes_per_block;
    job->bpb_log2 = bpb_log2;
    job->host_texel_bytes = host_texel_bytes;
    im.EnqueueUpload([job]() { RunUntile(*job); });

    // The image.
    std::unique_ptr<Texture> created;
    if (!reuse_image) {
    created = std::make_unique<Texture>();
    created->dimension = fetch.dimension;
    created->format_unorm = host_format.unorm;
    created->format_snorm = host_format.snorm;
    created->host_format_swizzle = host_format.swizzle;
    created->key_hash = key_hash;
    VkImageCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    info.format = host_format.unorm;
    info.extent = {width, height, is_3d ? layers : 1u};
    info.mipLevels = level_count;
    info.arrayLayers = is_3d ? 1u : layers;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (fetch.dimension == xenos::DataDimension::kCube) {
      info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (host_format.snorm != VK_FORMAT_UNDEFINED) {
      info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    if (!im.CreateTextureImage(info, created->image, created->memory)) {
      return null_view;
    }
    created->level_count = level_count;
    created->layers = layers;
    }
    Texture& target = reuse_image ? *texture : *created;

    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // A reused image may still be read by earlier submissions: the barrier's
    // first scope covers everything submitted before it on the queue.
    barrier.srcAccessMask = reuse_image ? VK_ACCESS_SHADER_READ_BIT : 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = target.image;
    barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdPipelineBarrier(upload.setup_commands,
                             reuse_image ? (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
                                         : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    VkBufferImageCopy regions[xenos::kTextureMaxMips];
    level_count = std::min<uint32_t>(level_count, xenos::kTextureMaxMips);
    for (uint32_t level = 0; level < level_count; ++level) {
      const LevelLayout& l = levels[level];
      VkBufferImageCopy& r = regions[level];
      r = {};
      r.bufferOffset = staging_offset + l.offset;
      r.bufferRowLength = l.blocks_x * block_width;
      r.bufferImageHeight = l.blocks_y * block_height;
      r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      r.imageSubresource.mipLevel = level;
      r.imageSubresource.baseArrayLayer = 0;
      r.imageSubresource.layerCount = is_3d ? 1u : layers;
      r.imageExtent = {l.width, l.height, is_3d ? l.slices : 1u};
    }
    dfn.vkCmdCopyBufferToImage(upload.setup_commands, upload.buffer, target.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, level_count, regions);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    dfn.vkCmdPipelineBarrier(upload.setup_commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
    ++stats_.uploads;
    stats_.upload_bytes += total;
    im.CountUpload(key_hash, base_page << 12, uint32_t(format), width, height, total,
                   texture_hash);
    target.payload_bytes = total;
    target.content_hash = texture_hash;
    target.key_hash = key_hash;
    if (!reuse_image) {
      ++stats_.created;
      texture = created.get();
      im.textures.emplace(key_hash, std::move(created));
    }
  }

  texture->last_used_frame = im.frame;
  texture->last_used_submission = upload.submission;
  im.last_texture = texture;
  im.last_valid_until = valid_until;
  uint32_t swizzle = GuestToHostSwizzle(fetch.swizzle, texture->host_format_swizzle);
  bool use_signed = is_signed && texture->format_snorm != VK_FORMAT_UNDEFINED;
  uint32_t view_key = (swizzle << 1) | uint32_t(use_signed);
  auto view_it = texture->views.find(view_key);
  if (view_it != texture->views.end()) {
    return view_it->second;
  }
  VkImageViewCreateInfo view = {};
  view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view.image = texture->image;
  view.viewType = texture->dimension == xenos::DataDimension::kCube ? VK_IMAGE_VIEW_TYPE_CUBE
                  : texture->dimension == xenos::DataDimension::k3D ? VK_IMAGE_VIEW_TYPE_3D
                                                                    : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
  view.format = use_signed ? texture->format_snorm : texture->format_unorm;
  view.components = {ComponentSwizzle(swizzle, 0), ComponentSwizzle(swizzle, 1),
                     ComponentSwizzle(swizzle, 2), ComponentSwizzle(swizzle, 3)};
  view.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  VkImageView result = VK_NULL_HANDLE;
  if (dfn.vkCreateImageView(d, &view, nullptr, &result) != VK_SUCCESS) {
    return null_view;
  }
  texture->views.emplace(view_key, result);
  return result;
}

VkSampler TextureCache::GetSampler(const xenos::xe_gpu_texture_fetch_t& fetch,
                                   const rex::graphics::SpirvShader::SamplerBinding& binding) {
  Impl& im = *impl_;
  // VulkanTextureCache::GetSamplerParameters and UseSampler in ReXGlue.
  xenos::ClampMode clamp_x, clamp_y, clamp_z;
  texture_util::GetClampModesForDimension(fetch, clamp_x, clamp_y, clamp_z);
  auto mag = binding.mag_filter == xenos::TextureFilter::kUseFetchConst ? fetch.mag_filter
                                                                        : binding.mag_filter;
  auto min = binding.min_filter == xenos::TextureFilter::kUseFetchConst ? fetch.min_filter
                                                                        : binding.min_filter;
  auto mip = binding.mip_filter == xenos::TextureFilter::kUseFetchConst ? fetch.mip_filter
                                                                        : binding.mip_filter;
  auto aniso = binding.aniso_filter == xenos::AnisoFilter::kUseFetchConst ? fetch.aniso_filter
                                                                          : binding.aniso_filter;
  uint32_t mip_min_level = 0, mip_max_level = 0;
  texture_util::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr,
                                                 nullptr, &mip_min_level, &mip_max_level);
  bool mag_linear = mag == xenos::TextureFilter::kLinear;
  bool min_linear = min == xenos::TextureFilter::kLinear;
  bool mip_linear = mip == xenos::TextureFilter::kLinear;
  bool mip_base_map = mip == xenos::TextureFilter::kBaseMap;
  xenos::BorderColor border = xenos::ClampModeUsesBorder(clamp_x) ||
                                      xenos::ClampModeUsesBorder(clamp_y) ||
                                      xenos::ClampModeUsesBorder(clamp_z)
                                  ? fetch.border_color
                                  : xenos::BorderColor::k_ABGR_Black;
  if (aniso != xenos::AnisoFilter::kDisabled) {
    mag_linear = min_linear = mip_linear = true;
  }
  uint32_t key = uint32_t(clamp_x) | (uint32_t(clamp_y) << 3) | (uint32_t(clamp_z) << 6) |
                 (uint32_t(border) << 9) | (uint32_t(mag_linear) << 11) |
                 (uint32_t(min_linear) << 12) | (uint32_t(mip_linear) << 13) |
                 (uint32_t(aniso) << 14) | (mip_min_level << 17) | (uint32_t(mip_base_map) << 21);
  auto it = im.samplers.find(key);
  if (it != im.samplers.end()) {
    return it->second;
  }
  static const VkSamplerAddressMode kAddressModes[] = {
      VK_SAMPLER_ADDRESS_MODE_REPEAT,
      VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
  };
  VkSamplerCreateInfo info = {};
  info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  info.magFilter = mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.minFilter = min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  info.addressModeU = kAddressModes[uint32_t(clamp_x) & 7];
  info.addressModeV = kAddressModes[uint32_t(clamp_y) & 7];
  info.addressModeW = kAddressModes[uint32_t(clamp_z) & 7];
  if (aniso != xenos::AnisoFilter::kDisabled && im.max_anisotropy > 1.0f) {
    info.anisotropyEnable = VK_TRUE;
    info.maxAnisotropy = std::min(
        im.max_anisotropy,
        float(1u << (uint32_t(aniso) - uint32_t(xenos::AnisoFilter::kMax_1_1))));
  }
  info.minLod = float(mip_min_level);
  info.maxLod = mip_base_map ? info.minLod + 0.25f : VK_LOD_CLAMP_NONE;
  // HANDOFF B:108: not for the base-map-only textures (their LOD range is pinned anyway).
  if (!mip_base_map) info.mipLodBias = im.lod_bias;
  info.borderColor = border == xenos::BorderColor::k_ABGR_White
                         ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                         : (border == xenos::BorderColor::k_ABGR_Black
                                ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                                : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
  VkSampler sampler = VK_NULL_HANDLE;
  if (im.device->functions().vkCreateSampler(im.device->device(), &info, nullptr, &sampler) !=
      VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  im.samplers.emplace(key, sampler);
  return sampler;
}

}  // namespace p2::native
