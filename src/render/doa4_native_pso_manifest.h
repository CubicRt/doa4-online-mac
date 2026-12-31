// Persistent Tier 2 graphics pipeline recipe manifest ('D4PM') and pure policy helpers.
// Standalone C++23 module with zero SDL or SDK dependencies; POSIX-testable.
// No C++14 digit separators are used in this file.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#include "render/doa4_native_3d.h"
#include "render/doa4_native_config.h"
#include "render/doa4_native_shader_cache.h"

namespace doa4::native_render {

struct Tier2DepthStencilKey {
  bool enable_depth_test = false;
  bool enable_depth_write = false;
  uint8_t depth_func = 7u;
  bool enable_stencil_test = false;
  uint8_t front_stencil_func = 7u;
  uint8_t front_fail_op = 0u;
  uint8_t front_pass_op = 0u;
  uint8_t front_depth_fail_op = 0u;
  uint8_t back_stencil_func = 7u;
  uint8_t back_fail_op = 0u;
  uint8_t back_pass_op = 0u;
  uint8_t back_depth_fail_op = 0u;
  uint8_t stencil_compare_mask = 0xFFu;
  uint8_t stencil_write_mask = 0xFFu;
  bool operator==(const Tier2DepthStencilKey&) const noexcept = default;
};

struct Tier2RasterizerKey {
  uint8_t cull_mode = 0u;
  bool front_face_cw = false;
  bool fill_wireframe = false;
  bool enable_depth_bias = false;
  uint32_t depth_bias_constant_bits = 0u;
  uint32_t slope_scale_depth_bias_bits = 0u;
  bool enable_depth_clip = true;
  bool operator==(const Tier2RasterizerKey&) const noexcept = default;
};

enum class PipelineShaderSource : uint8_t {
  kDiskCache = 0u,
  kDummyDepth = 1u,
  kTier1Override = 2u,
};

struct Tier2PipelineContentKey {
  PipelineShaderSource vs_source = PipelineShaderSource::kDiskCache;
  Sha256Digest vs_key{};  // variant_key for kDiskCache, ucode_hash for kTier1Override
  PipelineShaderSource ps_source = PipelineShaderSource::kDiskCache;
  Sha256Digest ps_key{};  // variant_key for kDiskCache, ucode_hash for kTier1Override, zero for kDummyDepth
  int32_t color_fmt = 0;
  bool has_color = false;
  int32_t depth_fmt = 0;
  bool has_depth = false;
  NativeBlendKey blend_key{};
  Tier2DepthStencilKey ds_key{};
  Tier2RasterizerKey rast_key{};
  NativePrimTopology topology = NativePrimTopology::kTriangleList;
  uint8_t slope_bias_scale = 1u;
  uint8_t main_depth_kind = 0u;
  bool operator==(const Tier2PipelineContentKey&) const noexcept = default;
};

struct Tier2PipelineContentKeyHash {
  size_t operator()(const Tier2PipelineContentKey& k) const noexcept;
};

inline constexpr uint32_t kPipelineManifestMagic = 0x4D503444u;  // 'D4PM' little-endian bytes.
inline constexpr uint32_t kPipelineManifestFormatVersion = 1u;
inline constexpr uint32_t kPipelineManifestHeaderBytes = 24u;
inline constexpr uint32_t kPipelineManifestRecordBytes = 108u;
inline constexpr size_t kMaxPipelineManifestEntries = 4096u;
inline constexpr uint32_t kMaxPipelineManifestFileBytes = 4u * 1024u * 1024u;
inline constexpr size_t kPipelineManifestFlushEntryThreshold = 32u;
inline constexpr uint64_t kPipelineManifestFlushIntervalMs = 15000u;

constexpr bool ShouldFlushPipelineManifest(bool dirty,
                                           size_t new_entries_since_flush,
                                           uint64_t elapsed_ms) noexcept {
  return dirty && (new_entries_since_flush >= kPipelineManifestFlushEntryThreshold ||
                   elapsed_ms >= kPipelineManifestFlushIntervalMs);
}

constexpr std::string_view PipelineManifestFilename(ShaderFormatKind format) noexcept {
  switch (format) {
    case ShaderFormatKind::kDxbc:
      return "pipelines_dxbc.bin";
    case ShaderFormatKind::kSpirv:
      return "pipelines_spv.bin";
    case ShaderFormatKind::kMsl:
      return "pipelines_msl.bin";
  }
  return "";
}

constexpr bool SupportsParallelPipelineCreation(bool is_d3d12,
                                                ShaderFormatKind format) noexcept {
  return (is_d3d12 && format == ShaderFormatKind::kDxbc) ||
         (format == ShaderFormatKind::kSpirv);
}

// Validates enum and range invariants of a Tier2PipelineContentKey before persistence.
bool IsValidTier2PipelineContentKey(const Tier2PipelineContentKey& in) noexcept;

// Canonicalizes inactive fields of a Tier2PipelineContentKey identically to
// SavePipelineManifest/LoadPipelineManifest so runtime keys always equal manifest-loaded keys.
Tier2PipelineContentKey CanonicalizeTier2PipelineContentKey(
    const Tier2PipelineContentKey& in) noexcept;

// Loads, validates, zero-normalizes, and deduplicates a persistent D4PM pipeline manifest.
// Always clears out_entries on entry and on any validation or I/O failure.
bool LoadPipelineManifest(const std::filesystem::path& path,
                          std::vector<Tier2PipelineContentKey>& out_entries);

// Atomically persists deduplicated, normalized pipeline manifest entries (capped at
// kMaxPipelineManifestEntries). Returns false on empty path, invalid entry fields, or I/O error.
bool SavePipelineManifest(const std::filesystem::path& path,
                          const std::vector<Tier2PipelineContentKey>& entries);

}  // namespace doa4::native_render
