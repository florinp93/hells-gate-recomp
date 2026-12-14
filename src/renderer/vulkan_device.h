#pragma once

#include "Graphics/GraphicsEngine/interface/GraphicsTypes.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace Diligent {
struct IRenderDevice;
struct IDeviceContext;
struct ITextureView;
struct IPipelineState;
struct IShader;
}  // namespace Diligent

namespace renderer {

// HDR10 output (dante_hdr*), in nits.
struct HdrSettings {
  bool enabled = false;
  float peak_nits = 1000.0f;
  float paper_white_nits = 200.0f;
  float ui_nits = 200.0f;
  bool operator==(const HdrSettings&) const = default;
};

// DiligentCore Vulkan device and the game window's swap chain.
//
// With HDR active the swap chain is R10G10B10A2 in the HDR10 (PQ, BT.2020) color
// space. Everything up to the last pass is then composed in an FP16 target
// holding gamma 2.2 values where 1.0 is `ui_nits` and brighter pixels exceed 1.
class VulkanDevice {
 public:
  VulkanDevice();
  ~VulkanDevice();

  VulkanDevice(const VulkanDevice&) = delete;
  VulkanDevice& operator=(const VulkanDevice&) = delete;

  bool Initialize(void* hwnd, uint32_t width, uint32_t height);

  void BeginFrame();

  void Clear(float r, float g, float b, float a);

  void Present(uint32_t sync_interval = 1);

  void SetDisplayAspect(double aspect, bool letterbox);

  // Recreates the swap chain when HDR is switched on or off, and updates the
  // display metadata. Call between frames.
  void SetHdr(const HdrSettings& settings);

  // The swap chain really is HDR10 (false when the surface offers no HDR).
  bool HdrActive() const;

  // Blits a shader-resource view to the swapchain (letterboxed) and presents.
  bool PresentTexture(Diligent::ITextureView* srv, uint32_t sync_interval = 1);

  // One triangle covering the target, shaded by `pixel_source` (GLSL) into a
  // single render target, no depth; resources default to dynamic. The
  // caller owns the returned reference.
  Diligent::IPipelineState* CreateFullscreenPipeline(const char* name, const char* pixel_source,
                                                     Diligent::TEXTURE_FORMAT format,
                                                     bool scissor = false);

  // GLSL compiled to SPIR-V; the caller owns the returned reference.
  Diligent::IShader* CompileShader(const char* source, Diligent::SHADER_TYPE type,
                                   const char* name);

  // Called with the back buffer after the frame is drawn, before it is
  // presented (overlays).
  void SetBeforePresent(std::function<void(Diligent::ITextureView* back_buffer)> callback);

  Diligent::IRenderDevice* RenderDevice() const;
  Diligent::IDeviceContext* Context() const;

  // Resizes the swap chain to the window; false while the window is minimized.
  bool UpdateWindowSize();

  void Resize(uint32_t width, uint32_t height);

  void Shutdown();

 private:
  bool CreateSwapChain(uint32_t width, uint32_t height);
  bool CreateBlitPipeline();
  bool CreateHdrPass();

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace renderer
