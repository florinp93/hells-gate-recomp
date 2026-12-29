#pragma once

#include "dlss.h"
#include "vulkan_device.h"

#include <cstdint>
#include <memory>

namespace renderer {

// Turns the finished 3D scene (display-encoded, render resolution) into the
// image the HUD and menus are drawn on (output resolution): DLSS, DLSS 5 neural
// rendering, and for HDR the paper white and peak brightness mapping.
class ScenePass {
 public:
  explicit ScenePass(VulkanDevice* device);
  ~ScenePass();

  struct Inputs {
    Diligent::ITexture* scene = nullptr;
    Diligent::ITexture* target = nullptr;  // render target, another texture
    // This frame's depth (R32_FLOAT) and motion, null without a 3D scene.
    Diligent::ITexture* depth = nullptr;
    Diligent::ITexture* motion = nullptr;
    float jitter_x = 0.0f, jitter_y = 0.0f;
    bool reset = false;
    DlssMode mode = DlssMode::kOff;
    bool neural = false;
    NeuralSettings neural_settings;
    HdrSettings hdr;  // enabled: the scene is FP16
  };
  // True: DLSS wrote the image.
  bool Run(Dlss& dlss, const Inputs& inputs);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace renderer
