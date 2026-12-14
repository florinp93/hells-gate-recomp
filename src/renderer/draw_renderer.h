// renderer=dante draw submission: binds the translated Xenos shaders to
// DiligentCore with the translator's resource contract (shared memory,
// constant buffers, textures) and issues the draw into the host RTs.
// Render thread only.

#pragma once

#include "shader_cache.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace Diligent {
struct IRenderDevice;
struct IDeviceContext;
struct IBuffer;
struct IPipelineStateCache;
struct ITextureView;
}  // namespace Diligent

namespace rex::graphics {
class RegisterFile;
}  // namespace rex::graphics

namespace renderer {

class PipelineStorage;
class TextureCache;
struct StoredDraw;

// What a stored pipeline needs from the current device and resolution.
struct PipelineTargets {
  float frame_scale = 1.0f;   // max(scale_x, scale_y) of frame render targets
  float shadow_scale = 1.0f;  // of shadow maps
  // Guest depth format -> host Diligent::TEXTURE_FORMAT.
  std::function<uint32_t(uint32_t guest_format)> depth_format;
};

class MotionPass;

struct DrawTargets {
  Diligent::ITextureView* color[4] = {};
  uint32_t color_format[4] = {};  // Diligent::TEXTURE_FORMAT
  uint32_t color_count = 0;
  Diligent::ITextureView* depth = nullptr;
  uint32_t depth_format = 0;
  // Guest size; the textures are round(size * scale) host pixels.
  uint32_t width = 0;
  uint32_t height = 0;
  float scale_x = 1.0f;
  float scale_y = 1.0f;
  bool shadow_map = false;  // square depth-only target (ShadowMapScale)
  // Guest surface formats, for PipelineStorage.
  uint32_t guest_color_format[4] = {};
  uint32_t guest_depth_format = 0;
  bool hdr = false;  // color[0] is an FP16 target standing in for 8_8_8_8
  // Temporal anti-aliasing (DLSS): offset of depth-tested draws in host pixels,
  // and where depth prepass draws are recorded (null: not a scene target).
  float jitter_x = 0.0f, jitter_y = 0.0f;
  MotionPass* motion = nullptr;
};

// Vertex shaders of menus and the HUD.
bool IsUiVertexShader(uint64_t ucode_hash);

class DrawRenderer {
 public:
  DrawRenderer(Diligent::IRenderDevice* device, Diligent::IDeviceContext* context,
               TextureCache* textures);
  ~DrawRenderer();

  // regs must include VGT_DRAW_INITIATOR (and VGT_DMA_BASE/SIZE for indexed
  // draws). Returns false when the draw was skipped.
  // log: write one NATIVE-DRAW line describing the draw.
  // volatile_fetch: vertex fetch constant whose data may change within a frame
  // (inline vertices); other vertex data is checked once per frame.
  bool Draw(const rex::graphics::RegisterFile& regs, const TranslatedShaders& shaders,
            const DrawTargets& targets, const uint8_t* base, bool log,
            uint32_t volatile_fetch = ~0u);

  // Guest frame number (texture content checks run once per frame).
  void SetFrame(uint64_t frame);

  // Records each new pipeline (null: none).
  void SetStorage(PipelineStorage* storage);

  // Vulkan pipeline cache for every pipeline created (null: none).
  void SetPipelineCache(Diligent::IPipelineStateCache* cache);

  // Creates the stored pipelines whose shaders `shaders` has built, on
  // `threads` threads; not concurrently with Draw. `done` counts pipelines.
  void Precompile(const std::vector<StoredDraw>& draws, const ShaderCache& shaders,
                  const PipelineTargets& targets, uint32_t threads,
                  const std::atomic<bool>& cancel, std::atomic<uint32_t>& done);

  void LogStats();

  // Buffers of the recorded draws (MotionPass).
  Diligent::IBuffer* SharedMemory() const;
  Diligent::IBuffer* IndexRing(uint32_t& size, uint64_t& position) const;

  struct Counts {
    size_t pipelines = 0, uploaded_ranges = 0, missing_textures = 0;
  };
  Counts GetCounts() const;

 private:
  bool DrawUnchecked(const rex::graphics::RegisterFile& regs, const TranslatedShaders& shaders,
                     const DrawTargets& targets, const uint8_t* base, bool log,
                     uint32_t volatile_fetch);
  void RecordMotion(const rex::graphics::RegisterFile& regs, const TranslatedShaders& shaders,
                    const DrawTargets& targets, const uint8_t* base, const float ndc_scale[3],
                    const float ndc_offset[3], uint32_t topology, uint32_t count,
                    const void* indices, bool index32, uint32_t index_offset);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace renderer
