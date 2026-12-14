#include "dlss.h"

#include "path_util.h"

#include <rex/filesystem.h>
#include <rex/logging/macros.h>

#include <algorithm>

namespace renderer {

float DlssRenderFactor(DlssMode mode) {
  switch (mode) {
    case DlssMode::kQuality: return 2.0f / 3.0f;
    case DlssMode::kBalanced: return 0.58f;
    case DlssMode::kPerformance: return 0.5f;
    case DlssMode::kUltraPerformance: return 1.0f / 3.0f;
    default: return 1.0f;
  }
}

}  // namespace renderer

#if defined(DANTESINFERNO_DLSS)

#include <vulkan/vulkan_core.h>

#include "Common/interface/RefCntAutoPtr.hpp"
#include "Graphics/GraphicsEngine/interface/DeviceContext.h"
#include "Graphics/GraphicsEngine/interface/RenderDevice.h"
#include "Graphics/GraphicsEngine/interface/Texture.h"
#include "Graphics/GraphicsEngine/interface/TextureView.h"
#include "Graphics/GraphicsEngineVulkan/interface/DeviceContextVk.h"
#include "Graphics/GraphicsEngineVulkan/interface/RenderDeviceVk.h"
#include "Graphics/GraphicsEngineVulkan/interface/TextureVk.h"
#include "Graphics/GraphicsEngineVulkan/interface/TextureViewVk.h"

#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_vk.h>

#include <windows.h>

#include <filesystem>
#include <string>

namespace renderer {
namespace {

namespace dl = Diligent;

constexpr char kProjectId[] = "8f2d6c1e-5b0a-4c57-9e43-7a1c0d94e6b2";
constexpr char kEngineVersion[] = "1.0";

// DLSS 5 neural rendering: no public header yet, so the feature number and its
// parameter names are spelled out here.
constexpr auto kNeuralFeature = NVSDK_NGX_Feature_Reserved18;
constexpr wchar_t kNeuralDll[] = L"nvngx_dlssnr.dll";

std::string ResultText(NVSDK_NGX_Result result) {
  std::string text;
  if (const wchar_t* wide = GetNGXResultAsString(result)) {
    for (; *wide; ++wide) text += *wide < 128 ? char(*wide) : '?';
  }
  char code[16];
  std::snprintf(code, sizeof(code), "%08X", uint32_t(result));
  return text + " (" + code + ")";
}

void NVSDK_CONV NgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
  std::string text = message ? message : "";
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  REXLOG_INFO("NGX: {}", text);
}

VkFormat ImageFormat(dl::TEXTURE_FORMAT format) {
  switch (format) {
    case dl::TEX_FORMAT_RGBA8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case dl::TEX_FORMAT_RGB10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case dl::TEX_FORMAT_RGBA16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case dl::TEX_FORMAT_RG16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
    case dl::TEX_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
  }
}

NVSDK_NGX_Resource_VK Resource(dl::ITexture* texture, bool write) {
  NVSDK_NGX_Resource_VK resource{};
  if (!texture) return resource;
  dl::RefCntAutoPtr<dl::ITextureVk> image(texture, dl::IID_TextureVk);
  dl::RefCntAutoPtr<dl::ITextureViewVk> view(
      texture->GetDefaultView(write ? dl::TEXTURE_VIEW_UNORDERED_ACCESS
                                    : dl::TEXTURE_VIEW_SHADER_RESOURCE),
      dl::IID_TextureViewVk);
  if (!image || !view) return resource;
  const dl::TextureDesc& desc = texture->GetDesc();
  resource = NVSDK_NGX_Create_ImageView_Resource_VK(
      view->GetVulkanImageView(), image->GetVkImage(),
      VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, ImageFormat(desc.Format),
      desc.Width, desc.Height, write);
  return resource;
}

}  // namespace

struct Dlss::Impl {
  dl::IRenderDevice* device = nullptr;
  dl::IDeviceContext* context = nullptr;
  VkDevice vk_device = VK_NULL_HANDLE;
  bool initialized = false;
  bool available = false;

  NVSDK_NGX_Parameter* params = nullptr;
  NVSDK_NGX_Handle* upscaler = nullptr;
  uint32_t width = 0, height = 0, out_width = 0, out_height = 0;
  DlssMode mode = DlssMode::kOff;
  int flags = 0;
  uint32_t failures = 0;

  bool neural_present = false, neural_failed = false;
  NVSDK_NGX_Parameter* neural_params = nullptr;
  NVSDK_NGX_Handle* neural = nullptr;
  uint32_t neural_width = 0, neural_height = 0;
  NeuralSettings neural_settings;
  bool neural_fresh = false;
  bool neural_created_now = false;

  // The context's command buffer, outside a render pass, for NGX to record into.
  // NGX leaves its own pipeline and descriptors bound: Flush() afterwards, which
  // submits and forgets the bound state (InvalidateState() would drop the commands).
  VkCommandBuffer CommandBuffer() {
    context->SetRenderTargets(0, nullptr, nullptr, dl::RESOURCE_STATE_TRANSITION_MODE_NONE);
    dl::RefCntAutoPtr<dl::IDeviceContextVk> vk(context, dl::IID_DeviceContextVk);
    return vk ? vk->GetVkCommandBuffer() : VK_NULL_HANDLE;
  }

  void Transition(const DlssInputs& in) {
    dl::StateTransitionDesc barriers[4];
    uint32_t count = 0;
    for (dl::ITexture* input : {in.color, in.depth, in.motion}) {
      if (input) {
        barriers[count++] = {input, dl::RESOURCE_STATE_UNKNOWN, dl::RESOURCE_STATE_SHADER_RESOURCE,
                             dl::STATE_TRANSITION_FLAG_UPDATE_STATE};
      }
    }
    barriers[count++] = {in.output, dl::RESOURCE_STATE_UNKNOWN,
                         dl::RESOURCE_STATE_UNORDERED_ACCESS,
                         dl::STATE_TRANSITION_FLAG_UPDATE_STATE};
    context->TransitionResourceStates(count, barriers);
  }

  // The GPU may still be using a feature that is about to be replaced.
  void ReleaseFeature(NVSDK_NGX_Handle*& handle) {
    if (!handle) return;
    context->Flush();
    device->IdleGPU();
    NVSDK_NGX_VULKAN_ReleaseFeature(handle);
    handle = nullptr;
  }

  void Init() {
    if (!device->GetDeviceInfo().IsVulkanDevice()) return;
    if (device->GetAdapterInfo().Vendor != dl::ADAPTER_VENDOR_NVIDIA) {
      REXLOG_INFO("DLSS: needs an NVIDIA RTX graphics card");
      return;
    }
    dl::RefCntAutoPtr<dl::IRenderDeviceVk> vk(device, dl::IID_RenderDeviceVk);
    if (!vk) return;
    vk_device = vk->GetVkDevice();
    HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    auto instance_proc = loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                                      GetProcAddress(loader, "vkGetInstanceProcAddr"))
                                : nullptr;
    auto device_proc = loader ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                                    GetProcAddress(loader, "vkGetDeviceProcAddr"))
                              : nullptr;
    const std::filesystem::path folder = rex::filesystem::GetExecutableFolder();
    const std::wstring folder_text = folder.wstring();
    const wchar_t* paths[] = {folder_text.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;
    common.LoggingInfo.LoggingCallback = NgxLog;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    common.LoggingInfo.DisableOtherLoggingSinks = true;
    std::error_code ec;
    std::filesystem::path data = std::filesystem::temp_directory_path(ec) / L"hells-gate-ngx";
    std::filesystem::create_directories(data, ec);
    NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_Init_with_ProjectID(
        kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion, data.c_str(), vk->GetVkInstance(),
        vk->GetVkPhysicalDevice(), vk_device, instance_proc, device_proc, &common);
    if (NVSDK_NGX_FAILED(result)) {
      REXLOG_WARN("DLSS: NGX did not start: {}", ResultText(result));
      return;
    }
    initialized = true;
    result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&params);
    if (NVSDK_NGX_FAILED(result) || !params) {
      params = nullptr;
      REXLOG_WARN("DLSS: no NGX capabilities: {}", ResultText(result));
      return;
    }
    int supported = 0, needs_driver = 0;
    unsigned int major = 0, minor = 0;
    params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &supported);
    params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver);
    params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    available = supported != 0;
    if (available) {
      REXLOG_INFO("DLSS: Super Resolution is available");
    } else if (needs_driver) {
      REXLOG_WARN("DLSS: needs NVIDIA driver {}.{} or newer", major, minor);
    } else {
      REXLOG_WARN("DLSS: not available (no RTX GPU, or nvngx_dlss.dll is missing)");
    }
    neural_present = std::filesystem::is_regular_file(folder / kNeuralDll, ec);
    REXLOG_INFO("DLSS 5: {}", neural_present ? "nvngx_dlssnr.dll found"
                                             : "nvngx_dlssnr.dll is not next to the game, off");
  }

  bool EnsureUpscaler(const DlssInputs& in, DlssMode wanted) {
    const auto& color = in.color->GetDesc();
    const auto& output = in.output->GetDesc();
    int wanted_flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (in.depth_inverted) wanted_flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (in.linear_hdr) {
      wanted_flags |=
          NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    }
    if (upscaler && width == color.Width && height == color.Height && out_width == output.Width &&
        out_height == output.Height && mode == wanted && flags == wanted_flags) {
      return true;
    }
    ReleaseFeature(upscaler);
    width = color.Width;
    height = color.Height;
    out_width = output.Width;
    out_height = output.Height;
    mode = wanted;
    flags = wanted_flags;
    NVSDK_NGX_DLSS_Create_Params create{};
    create.Feature.InWidth = width;
    create.Feature.InHeight = height;
    create.Feature.InTargetWidth = out_width;
    create.Feature.InTargetHeight = out_height;
    create.Feature.InPerfQualityValue =
        mode == DlssMode::kDlaa               ? NVSDK_NGX_PerfQuality_Value_DLAA
        : mode == DlssMode::kQuality          ? NVSDK_NGX_PerfQuality_Value_MaxQuality
        : mode == DlssMode::kBalanced         ? NVSDK_NGX_PerfQuality_Value_Balanced
        : mode == DlssMode::kPerformance      ? NVSDK_NGX_PerfQuality_Value_MaxPerf
                                              : NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    create.InFeatureCreateFlags = flags;
    VkCommandBuffer commands = CommandBuffer();
    NVSDK_NGX_Result result =
        NGX_VULKAN_CREATE_DLSS_EXT1(vk_device, commands, 1, 1, &upscaler, params, &create);
    context->Flush();
    if (NVSDK_NGX_FAILED(result)) {
      upscaler = nullptr;
      available = false;
      REXLOG_WARN("DLSS: could not create {}x{} -> {}x{}: {}", width, height, out_width,
                  out_height, ResultText(result));
      return false;
    }
    REXLOG_INFO("DLSS: {}x{} -> {}x{} mode={} hdr={}", width, height, out_width, out_height,
                int(mode), in.linear_hdr);
    return true;
  }

  void NeuralFailed(const char* step, NVSDK_NGX_Result result) {
    neural_failed = true;
    REXLOG_WARN("DLSS 5: {} failed, turned off: {}", step, ResultText(result));
  }

  void SetNeuralParameters(const DlssInputs& in, const NeuralSettings& s) {
    NVSDK_NGX_Parameter* p = neural_params;
    const auto& output = in.output->GetDesc();
    const auto& depth = in.depth->GetDesc();
    p->Set("DLSSNR.Width", uint32_t(output.Width));
    p->Set("DLSSNR.Height", uint32_t(output.Height));
    p->Set("DLSSNR.Style", s.style);
    p->Set("DLSSNR.Enabled", 1);
    p->Set("DLSSNR.Hint.Render.Preset", 0);
    p->Set("DLSSNR.DepthInverted", in.depth_inverted ? 1 : 0);
    p->Set("DLSSNR.UseAutoMask", 1);
    p->Set("DLSSNR.UICorrection", 0);  // runs before the UI is drawn
    p->Set("DLSSNR.Intensity", s.intensity);
    // Motion is in render pixels; the model wants output pixels.
    p->Set("DLSSNR.MVecScaleX", float(output.Width) / float(depth.Width));
    p->Set("DLSSNR.MVecScaleY", float(output.Height) / float(depth.Height));
  }

  bool EnsureNeural(const DlssInputs& in, const NeuralSettings& settings) {
    const auto& output = in.output->GetDesc();
    if (neural && neural_width == output.Width && neural_height == output.Height &&
        neural_settings.style == settings.style) {
      return true;
    }
    ReleaseFeature(neural);
    if (!neural_params) {
      NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_AllocateParameters(&neural_params);
      if (NVSDK_NGX_FAILED(result)) {
        neural_params = nullptr;
        NeuralFailed("parameter allocation", result);
        return false;
      }
    }
    neural_width = output.Width;
    neural_height = output.Height;
    neural_settings = settings;
    neural_params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    neural_params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    neural_params->Set(NVSDK_NGX_Parameter_Width, neural_width);
    neural_params->Set(NVSDK_NGX_Parameter_Height, neural_height);
    neural_params->Set(NVSDK_NGX_Parameter_OutWidth, neural_width);
    neural_params->Set(NVSDK_NGX_Parameter_OutHeight, neural_height);
    SetNeuralParameters(in, settings);
    VkCommandBuffer commands = CommandBuffer();
    NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_CreateFeature1(vk_device, commands, kNeuralFeature,
                                                              neural_params, &neural);
    context->Flush();
    if (NVSDK_NGX_FAILED(result)) {
      neural = nullptr;
      NeuralFailed("creation (needs an RTX GPU and driver that support DLSS 5, and NVIDIA's "
                   "signed nvngx_dlssnr.dll)",
                   result);
      return false;
    }
    neural_fresh = neural_created_now = true;
    REXLOG_INFO("DLSS 5: neural rendering at {}x{}, style {}", neural_width, neural_height,
                settings.style);
    return true;
  }
};

Dlss::Dlss(dl::IRenderDevice* device, dl::IDeviceContext* context)
    : impl_(std::make_unique<Impl>()) {
  impl_->device = device;
  impl_->context = context;
  impl_->Init();
}

Dlss::~Dlss() {
  Impl& m = *impl_;
  if (!m.initialized) return;
  m.ReleaseFeature(m.neural);
  m.ReleaseFeature(m.upscaler);
  if (m.neural_params) NVSDK_NGX_VULKAN_DestroyParameters(m.neural_params);
  if (m.params) NVSDK_NGX_VULKAN_DestroyParameters(m.params);
  NVSDK_NGX_VULKAN_Shutdown1(m.vk_device);
}

bool Dlss::Available() const { return impl_->available; }

bool Dlss::NeuralAvailable() const {
  return impl_->initialized && impl_->neural_present && !impl_->neural_failed;
}

bool Dlss::Upscale(const DlssInputs& in, DlssMode mode) {
  Impl& m = *impl_;
  if (!m.available || mode == DlssMode::kOff || !in.color || !in.depth || !in.motion || !in.output)
    return false;
  if (!m.EnsureUpscaler(in, mode)) return false;
  m.Transition(in);
  NVSDK_NGX_Resource_VK color = Resource(in.color, false);
  NVSDK_NGX_Resource_VK depth = Resource(in.depth, false);
  NVSDK_NGX_Resource_VK motion = Resource(in.motion, false);
  NVSDK_NGX_Resource_VK output = Resource(in.output, true);
  NVSDK_NGX_VK_DLSS_Eval_Params eval{};
  eval.Feature.pInColor = &color;
  eval.Feature.pInOutput = &output;
  eval.pInDepth = &depth;
  eval.pInMotionVectors = &motion;
  eval.InJitterOffsetX = in.jitter_x;
  eval.InJitterOffsetY = in.jitter_y;
  eval.InRenderSubrectDimensions = {m.width, m.height};
  eval.InReset = in.reset ? 1 : 0;
  eval.InMVScaleX = 1.0f;
  eval.InMVScaleY = 1.0f;
  VkCommandBuffer commands = m.CommandBuffer();
  NVSDK_NGX_Result result = NGX_VULKAN_EVALUATE_DLSS_EXT(commands, m.upscaler, m.params, &eval);
  m.context->Flush();
  if (NVSDK_NGX_FAILED(result)) {
    if (++m.failures >= 3) m.available = false;
    REXLOG_WARN("DLSS: evaluation failed{}: {}", m.available ? "" : ", turned off",
                ResultText(result));
    return false;
  }
  m.failures = 0;
  return true;
}

bool Dlss::Neural(const DlssInputs& in, const NeuralSettings& settings) {
  Impl& m = *impl_;
  if (!NeuralAvailable() || !in.color || !in.depth || !in.motion || !in.output) return false;
  // The feature becomes usable once the command buffer that creates it has run.
  NVSDK_NGX_Handle* const before = m.neural;
  if (!m.EnsureNeural(in, settings)) return false;
  if (!before || m.neural_created_now) {
    m.neural_created_now = false;
    return false;
  }
  m.Transition(in);
  m.SetNeuralParameters(in, settings);
  NVSDK_NGX_Resource_VK color = Resource(in.color, false);
  NVSDK_NGX_Resource_VK depth = Resource(in.depth, false);
  NVSDK_NGX_Resource_VK motion = Resource(in.motion, false);
  NVSDK_NGX_Resource_VK output = Resource(in.output, true);
  auto bind = [&](const std::string& name, NVSDK_NGX_Resource_VK& resource) {
    NVSDK_NGX_Parameter* p = m.neural_params;
    p->Set(("DLSSNR." + name).c_str(), static_cast<void*>(&resource));
    p->Set(("DLSSNR." + name + "SubrectBaseX").c_str(), 0);
    p->Set(("DLSSNR." + name + "SubrectBaseY").c_str(), 0);
    p->Set(("DLSSNR." + name + "SubrectWidth").c_str(),
           int(resource.Resource.ImageViewInfo.Width));
    p->Set(("DLSSNR." + name + "SubrectHeight").c_str(),
           int(resource.Resource.ImageViewInfo.Height));
  };
  bind("Color", color);
  bind("Depth", depth);
  bind("MVec", motion);
  bind("Output", output);
  m.neural_params->Set("DLSSNR.Reset", in.reset || m.neural_fresh ? 1 : 0);
  VkCommandBuffer commands = m.CommandBuffer();
  NVSDK_NGX_Result result =
      NVSDK_NGX_VULKAN_EvaluateFeature(commands, m.neural, m.neural_params, nullptr);
  m.context->Flush();
  if (NVSDK_NGX_FAILED(result)) {
    m.NeuralFailed("evaluation", result);
    return false;
  }
  m.neural_fresh = false;
  return true;
}

void Dlss::ReleaseNeural() { impl_->ReleaseFeature(impl_->neural); }

}  // namespace renderer

#else  // built without NVIDIA's SDK, or not Windows x64

namespace renderer {

struct Dlss::Impl {};
Dlss::Dlss(Diligent::IRenderDevice*, Diligent::IDeviceContext*) {}
Dlss::~Dlss() = default;
bool Dlss::Available() const { return false; }
bool Dlss::NeuralAvailable() const { return false; }
bool Dlss::Upscale(const DlssInputs&, DlssMode) { return false; }
bool Dlss::Neural(const DlssInputs&, const NeuralSettings&) { return false; }
void Dlss::ReleaseNeural() {}

}  // namespace renderer

#endif
