#pragma once

#include <cstdint>
#include <memory>

namespace Diligent {
struct IRenderDevice;
struct IDeviceContext;
struct ITexture;
}  // namespace Diligent

namespace renderer {

// dante_dlss. The factor is render size / output size.
enum class DlssMode : int32_t {
  kOff = 0,
  kDlaa = 1,
  kQuality = 2,
  kBalanced = 3,
  kPerformance = 4,
  kUltraPerformance = 5,
};
float DlssRenderFactor(DlssMode mode);

// Inputs shared by both passes, at render resolution. The motion vectors are
// (previous - current) position in render pixels, y down, without jitter.
struct DlssInputs {
  Diligent::ITexture* color = nullptr;
  Diligent::ITexture* depth = nullptr;
  Diligent::ITexture* motion = nullptr;
  Diligent::ITexture* output = nullptr;  // render target + unordered access
  float jitter_x = 0.0f, jitter_y = 0.0f;  // render pixels
  bool depth_inverted = false;
  bool linear_hdr = false;  // color holds linear values above 1
  bool reset = false;       // scene cut: ignore the history
};

// How the neural rendering pass changes the image.
struct NeuralSettings {
  uint32_t style = 0;  // 0 default, 1 natural, 2 cinematic
  float intensity = 1.0f;
  bool operator==(const NeuralSettings&) const = default;
};

// NVIDIA NGX on the Diligent Vulkan device: DLSS Super Resolution / DLAA from
// nvngx_dlss.dll and DLSS 5 neural rendering from a user-supplied
// nvngx_dlssnr.dll, both next to the exe. NGX itself (part of the driver)
// checks and loads them. Render thread only, between render passes.
class Dlss {
 public:
  Dlss(Diligent::IRenderDevice* device, Diligent::IDeviceContext* context);
  ~Dlss();

  // Super Resolution can run on this GPU and driver.
  bool Available() const;
  // nvngx_dlssnr.dll is present and has not failed.
  bool NeuralAvailable() const;

  // Anti-aliases and upscales color into output. False: output not written.
  bool Upscale(const DlssInputs& inputs, DlssMode mode);

  // Same-size pass over a display-encoded (sRGB, 0..1) image; depth and motion
  // stay at render resolution. False: output not written.
  bool Neural(const DlssInputs& inputs, const NeuralSettings& settings);

  void ReleaseNeural();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace renderer
