#pragma once

#include <cstdint>
#include <memory>

namespace Diligent {
struct IBuffer;
struct ITexture;
struct ITextureView;
}  // namespace Diligent

namespace renderer {

class VulkanDevice;

// One depth prepass draw, as DrawRenderer issued it. Its position is
// float3 (offset 0) * the matrix in c0-c3.
struct MotionDraw {
  float matrix[16];              // rows c0..c3, without jitter
  float ndc_scale[3], ndc_offset[3];  // of the draw, with jitter
  uint32_t identity_a = 0, identity_b = 0;  // same for this mesh in every frame
  const uint8_t* vertices = nullptr;        // guest memory, big-endian
  uint32_t vertex_address = 0, vertex_bytes = 0, vertex_stride = 0;
  bool vertices_change = false;  // skinned on the CPU
  int32_t base_vertex = 0;
  const void* indices = nullptr;  // converted; null: not indexed
  bool index32 = false;
  uint32_t index_count = 0;
  uint64_t index_position = 0;  // bytes ever written to the index ring before it
  uint32_t topology = 0;        // Diligent::PRIMITIVE_TOPOLOGY
};

// Motion vectors for temporal upscaling. The game has none, so every depth
// prepass draw is replayed with the matrix (and CPU-skinned vertices) it had in
// the previous frame. The camera's own movement is recovered from the same
// matrices: for static meshes inverse(current) * previous is the same
// clip-to-clip transform, which then covers the sky and everything else that is
// not in the prepass. Render thread only.
class MotionPass {
 public:
  explicit MotionPass(VulkanDevice* device);
  ~MotionPass();

  void Record(const MotionDraw& draw);

  struct Target {
    Diligent::ITexture* motion = nullptr;      // RG16_FLOAT, render size
    Diligent::ITexture* depth = nullptr;       // R32_FLOAT copy of depth_view
    Diligent::ITextureView* depth_view = nullptr;  // read only use
    uint32_t depth_format = 0;                 // Diligent::TEXTURE_FORMAT
    Diligent::IBuffer* shared_memory = nullptr;
    Diligent::IBuffer* index_ring = nullptr;
    uint32_t index_ring_size = 0;
    uint64_t index_position = 0;  // now
    float jitter_x = 0.0f, jitter_y = 0.0f;  // render pixels
  };
  // Writes (previous - current) positions in pixels, y down. False: nothing to
  // relate this frame to (first frame, scene cut); the motion is then zero.
  bool Render(const Target& target);

  // The recorded draws become the previous frame's.
  void EndFrame();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace renderer
