// UI-thread SDL_GPU 2D/video resource manager, command executor, and swapchain blit backend.
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "render/doa4_native_2d.h"

struct SDL_GPUBuffer;
struct SDL_GPUCommandBuffer;
struct SDL_GPUDevice;
struct SDL_GPUGraphicsPipeline;
struct SDL_GPUSampler;
struct SDL_GPUShader;
struct SDL_GPUTexture;
struct SDL_GPUTransferBuffer;

namespace doa4::native_render {

class Doa4NativeBackend {
 public:
  struct Stats {
    uint64_t frames_executed = 0;
    uint64_t draws_executed = 0;
    uint64_t yuv_draws_executed = 0;
    uint64_t textures_uploaded = 0;
    uint64_t textures_unique = 0;
    uint64_t textures_failed = 0;
    uint64_t resolves_executed = 0;
    uint64_t rt_aliases = 0;
    uint64_t offscreen_rts = 0;
    uint64_t pipeline_count = 0;
  };

  Doa4NativeBackend() = default;
  ~Doa4NativeBackend();

  Doa4NativeBackend(const Doa4NativeBackend&) = delete;
  Doa4NativeBackend& operator=(const Doa4NativeBackend&) = delete;

  bool Initialize(SDL_GPUDevice* device, uint32_t render_w, uint32_t render_h);
  void Shutdown();
  bool HasExecutedFrame() const noexcept;
  void ExecuteFrame(SDL_GPUCommandBuffer* cmd,
                    const NativeFrameCommands& frame,
                    std::vector<TextureUploadCmd>& uploads);
  bool BlitToSwapchain(SDL_GPUCommandBuffer* cmd,
                       SDL_GPUTexture* swapchain,
                       uint32_t swap_w,
                       uint32_t swap_h,
                       bool letterbox);
  Stats GetStats() const noexcept;

 private:
  struct CachedTexture {
    SDL_GPUTexture* texture = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t format = 0;  // SDL_GPUTextureFormat
  };

  struct PipelineKey {
    NativeShaderKind shader_kind = NativeShaderKind::kUnknown;
    NativeBlendKey blend_key{};
    int32_t format = 0;  // SDL_GPUTextureFormat
    bool operator==(const PipelineKey&) const noexcept = default;
  };

  struct SamplerKeyHash {
    size_t operator()(const NativeSamplerKey& k) const noexcept;
  };

  struct PipelineKeyHash {
    size_t operator()(const PipelineKey& k) const noexcept;
  };

  SDL_GPUShader* CreateShaderFromBytecode(const struct ShaderBytecode& bc, bool is_vertex);
  SDL_GPUShader* SelectFragmentShader(NativeShaderKind kind) const noexcept;
  SDL_GPUSampler* GetOrCreateSampler(const NativeSamplerKey& key);
  SDL_GPUGraphicsPipeline* GetOrCreatePipeline(NativeShaderKind kind,
                                               const NativeBlendKey& blend_key,
                                               int32_t sdl_format);
  SDL_GPUTexture* GetOrCreateRenderTarget(std::unordered_map<uint32_t, CachedTexture>& cache,
                                          uint32_t key,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t* out_w,
                                          uint32_t* out_h);
  bool EnsureTextureTransferBuffer(uint32_t needed_bytes);
  bool EnsureVertexBuffers(uint32_t needed_bytes);

  SDL_GPUDevice* device_ = nullptr;
  uint32_t render_w_ = 0;
  uint32_t render_h_ = 0;

  SDL_GPUTexture* main_color_ = nullptr;
  SDL_GPUTexture* main_depth_ = nullptr;
  SDL_GPUTexture* white_tex_ = nullptr;
  bool white_tex_uploaded_ = false;

  SDL_GPUShader* vs_blit_ = nullptr;
  SDL_GPUShader* ps_untextured_ = nullptr;
  SDL_GPUShader* ps_textured_ = nullptr;
  SDL_GPUShader* ps_paletted_ = nullptr;
  SDL_GPUShader* ps_yuv_ = nullptr;
  bool logged_missing_shaders_ = false;
  bool logged_pipeline_failure_ = false;

  SDL_GPUBuffer* vertex_buf_ = nullptr;
  uint32_t vertex_buf_capacity_ = 0;
  SDL_GPUTransferBuffer* vertex_transfer_buf_ = nullptr;
  uint32_t vertex_transfer_capacity_ = 0;
  SDL_GPUTransferBuffer* tex_transfer_buf_ = nullptr;
  uint32_t tex_transfer_capacity_ = 0;

  std::unordered_map<uint64_t, CachedTexture> texture_cache_;
  std::unordered_map<uint32_t, CachedTexture> offscreen_rts_;
  std::unordered_map<uint32_t, CachedTexture> rt_aliases_;
  std::unordered_map<NativeSamplerKey, SDL_GPUSampler*, SamplerKeyHash> sampler_cache_;
  std::unordered_map<PipelineKey, SDL_GPUGraphicsPipeline*, PipelineKeyHash> pipeline_cache_;

  Stats stats_{};
};

}  // namespace doa4::native_render
