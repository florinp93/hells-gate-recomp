#include "vulkan_device.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#else
#include <dlfcn.h>
#include <SDL3/SDL.h>
#endif

#include <vulkan/vulkan_core.h>

#include "Graphics/GraphicsEngineVulkan/interface/EngineFactoryVk.h"
#include "Graphics/GraphicsEngineVulkan/interface/RenderDeviceVk.h"
#include "Graphics/GraphicsEngineVulkan/interface/SwapChainVk.h"
#include "Graphics/GraphicsEngine/interface/Buffer.h"
#include "Graphics/GraphicsTools/interface/MapHelper.hpp"
#include "Graphics/GraphicsEngine/interface/RenderDevice.h"
#include "Graphics/GraphicsEngine/interface/DeviceContext.h"
#include "Graphics/GraphicsEngine/interface/SwapChain.h"
#include "Graphics/GraphicsEngine/interface/PipelineState.h"
#include "Graphics/GraphicsEngine/interface/Shader.h"
#include "Graphics/GraphicsEngine/interface/ShaderResourceBinding.h"
#include "Graphics/GraphicsEngine/interface/ShaderResourceVariable.h"
#include "Graphics/GraphicsEngine/interface/Texture.h"
#include "Graphics/GraphicsEngine/interface/TextureView.h"
#include "Graphics/GraphicsEngine/interface/Sampler.h"
#include "Graphics/GraphicsAccessories/interface/GraphicsAccessories.hpp"
#include "Primitives/interface/DebugOutput.h"
#include "Common/interface/RefCntAutoPtr.hpp"

#include <rex/logging/macros.h>

#include <glslang/Public/ShaderLang.h>
#include <glslang/Include/ResourceLimits.h>
#include <SPIRV/GlslangToSpv.h>

#include <algorithm>
#include <cmath>
#include <vector>

// DiligentCore is built without glslang (DILIGENT_NO_GLSLANG): its vendored
// glslang/SPIRV-Tools collide with the SDK's equivalents by target name.
// Shaders are compiled to SPIR-V here with the SDK's glslang instead.
// DefaultTBuiltInResource lives in StandAlone/ResourceLimits.cpp (compiled
// into this target); glslang's public headers only declare TBuiltInResource.
namespace glslang {
extern const TBuiltInResource DefaultTBuiltInResource;
}

namespace renderer {

struct VulkanDevice::Impl {
  Diligent::IEngineFactoryVk* factory = nullptr;
  Diligent::IRenderDevice* device = nullptr;
  Diligent::IDeviceContext* context = nullptr;
  Diligent::ISwapChain* swapchain = nullptr;
  bool initialized = false;

  Diligent::IPipelineState* blit_pipeline = nullptr;
  Diligent::ISampler* blit_sampler = nullptr;

  std::function<void(Diligent::ITextureView*)> before_present;

  void* hwnd = nullptr;
  Diligent::NativeWindow native_window;

  HdrSettings hdr;
  bool hdr_active = false;
  // Frame composed in FP16, then encoded to the HDR10 back buffer.
  Diligent::RefCntAutoPtr<Diligent::ITexture> hdr_frame;
  Diligent::RefCntAutoPtr<Diligent::IPipelineState> hdr_pipeline;
  Diligent::RefCntAutoPtr<Diligent::IShaderResourceBinding> hdr_binding;
  Diligent::RefCntAutoPtr<Diligent::IBuffer> hdr_constants;
  PFN_vkSetHdrMetadataEXT set_hdr_metadata = nullptr;
  VkSwapchainKHR metadata_swapchain = VK_NULL_HANDLE;
  HdrSettings metadata_settings;

  // Where the frame and the overlays are drawn: the back buffer, or the HDR frame.
  Diligent::ITextureView* FrameTarget() {
    if (!hdr_active) return swapchain->GetCurrentBackBufferRTV();
    const auto& sc = swapchain->GetDesc();
    if (!hdr_frame || hdr_frame->GetDesc().Width != sc.Width ||
        hdr_frame->GetDesc().Height != sc.Height) {
      Diligent::TextureDesc desc;
      desc.Name = "HdrFrame";
      desc.Type = Diligent::RESOURCE_DIM_TEX_2D;
      desc.Width = sc.Width;
      desc.Height = sc.Height;
      desc.Format = Diligent::TEX_FORMAT_RGBA16_FLOAT;
      desc.BindFlags = Diligent::BIND_RENDER_TARGET | Diligent::BIND_SHADER_RESOURCE;
      hdr_frame.Release();
      device->CreateTexture(desc, nullptr, &hdr_frame);
    }
    return hdr_frame->GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
  }

  void UpdateHdrMetadata() {
    if (!set_hdr_metadata) return;
    Diligent::RefCntAutoPtr<Diligent::ISwapChainVk> sc(swapchain, Diligent::IID_SwapChainVk);
    Diligent::RefCntAutoPtr<Diligent::IRenderDeviceVk> dev(device, Diligent::IID_RenderDeviceVk);
    if (!sc || !dev) return;
    VkSwapchainKHR handle = sc->GetVkSwapChain();
    if (handle == metadata_swapchain && hdr == metadata_settings) return;
    metadata_swapchain = handle;
    metadata_settings = hdr;
    VkHdrMetadataEXT metadata{};
    metadata.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
    metadata.displayPrimaryRed = {0.708f, 0.292f};
    metadata.displayPrimaryGreen = {0.170f, 0.797f};
    metadata.displayPrimaryBlue = {0.131f, 0.046f};
    metadata.whitePoint = {0.3127f, 0.3290f};
    metadata.maxLuminance = hdr.peak_nits;
    metadata.minLuminance = 0.0f;
    metadata.maxContentLightLevel = hdr.peak_nits;
    metadata.maxFrameAverageLightLevel = std::min(hdr.paper_white_nits, hdr.peak_nits);
    set_hdr_metadata(dev->GetVkDevice(), 1, &handle, &metadata);
    REXLOG_INFO("VulkanDevice: HDR10 metadata peak={:.0f} paper white={:.0f} UI={:.0f} nits",
                hdr.peak_nits, hdr.paper_white_nits, hdr.ui_nits);
  }

  void EncodeHdr() {
    UpdateHdrMetadata();
    {
      Diligent::MapHelper<float> map(context, hdr_constants, Diligent::MAP_WRITE,
                                     Diligent::MAP_FLAG_DISCARD);
      map[0] = hdr.ui_nits;
      map[1] = hdr.peak_nits;
      map[2] = map[3] = 0.0f;
    }
    auto* rtv = swapchain->GetCurrentBackBufferRTV();
    context->SetRenderTargets(1, &rtv, nullptr,
                              Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    const auto& sc = swapchain->GetDesc();
    Diligent::Viewport viewport;
    viewport.Width = float(sc.Width);
    viewport.Height = float(sc.Height);
    context->SetViewports(1, &viewport, sc.Width, sc.Height);
    if (auto* var = hdr_binding->GetVariableByName(Diligent::SHADER_TYPE_PIXEL, "g_Frame")) {
      var->Set(hdr_frame->GetDefaultView(Diligent::TEXTURE_VIEW_SHADER_RESOURCE));
    }
    context->SetPipelineState(hdr_pipeline);
    context->CommitShaderResources(hdr_binding,
                                   Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    Diligent::DrawAttribs draw;
    draw.NumVertices = 3;
    context->Draw(draw);
  }
  double display_aspect = 0.0;
  bool letterbox = true;
  uint32_t logged_width = 0;
  uint32_t logged_height = 0;
  double logged_aspect = -1.0;
  bool logged_letterbox = false;

  void Present(uint32_t sync_interval) {
    if (before_present) before_present(FrameTarget());
    if (hdr_active) EncodeHdr();
    swapchain->Present(sync_interval);
  }

  void SetBlitViewport() {
    const auto& desc = swapchain->GetDesc();
    uint32_t width = desc.Width;
    uint32_t height = desc.Height;
    if (letterbox && std::isfinite(display_aspect) && display_aspect > 0.0) {
      if (display_aspect > double(width) / height) {
        height = uint32_t(std::clamp(std::round(width / display_aspect), 1.0, double(height)));
      } else {
        width = uint32_t(std::clamp(std::round(height * display_aspect), 1.0, double(width)));
      }
    }
    const uint32_t x = (desc.Width - width) / 2;
    const uint32_t y = (desc.Height - height) / 2;
    Diligent::Viewport viewport;
    viewport.TopLeftX = float(x);
    viewport.TopLeftY = float(y);
    viewport.Width = float(width);
    viewport.Height = float(height);
    Diligent::Rect scissor{int32_t(x), int32_t(y), int32_t(x + width), int32_t(y + height)};
    context->SetViewports(1, &viewport, desc.Width, desc.Height);
    context->SetScissorRects(1, &scissor, desc.Width, desc.Height);
    if (logged_width != desc.Width || logged_height != desc.Height ||
        logged_aspect != display_aspect || logged_letterbox != letterbox) {
      REXLOG_INFO(
          "VulkanDevice: presentation window={}x{} target_aspect={:.6f} "
          "letterbox={} viewport=({},{}) {}x{}",
          desc.Width, desc.Height, display_aspect, letterbox, x, y, width, height);
      logged_width = desc.Width;
      logged_height = desc.Height;
      logged_aspect = display_aspect;
      logged_letterbox = letterbox;
    }
  }
};

VulkanDevice::VulkanDevice() : impl_(std::make_unique<Impl>()) {}

VulkanDevice::~VulkanDevice() { Shutdown(); }

bool VulkanDevice::Initialize(void* hwnd, uint32_t width, uint32_t height) {
  Shutdown();

  Diligent::SetDebugMessageCallback([](Diligent::DEBUG_MESSAGE_SEVERITY severity,
                                       const char* message, const char*, const char*, int) {
    if (severity >= Diligent::DEBUG_MESSAGE_SEVERITY_ERROR) {
      REXLOG_ERROR("Diligent: {}", message ? message : "");
    } else if (severity == Diligent::DEBUG_MESSAGE_SEVERITY_WARNING) {
      REXLOG_WARN("Diligent: {}", message ? message : "");
    } else {
      REXLOG_INFO("Diligent: {}", message ? message : "");
    }
  });

  impl_->factory = Diligent::GetEngineFactoryVk();
  if (!impl_->factory) {
    REXLOG_ERROR("VulkanDevice: Failed to get Vulkan engine factory");
    return false;
  }

  Diligent::EngineVkCreateInfo engine_ci;
  engine_ci.GraphicsAPIVersion = Diligent::Version{1, 3};
  // Per-draw constant uploads of a full frame (renderer=dante) exceed the 8 MB default.
  engine_ci.DynamicHeapSize = 256u << 20;
#ifdef NDEBUG
  engine_ci.EnableValidation = false;
#else
  engine_ci.EnableValidation = true;
#endif

  impl_->hwnd = hwnd;
  Diligent::NativeWindow& native_window = impl_->native_window;
#if defined(_WIN32)
  native_window = Diligent::NativeWindow(hwnd);
  RECT client;
  if (GetClientRect(static_cast<HWND>(hwnd), &client) && client.right > 0 && client.bottom > 0) {
    width = uint32_t(client.right);
    height = uint32_t(client.bottom);
  }
  REXLOG_INFO("VulkanDevice: hwnd={} client={}x{} swapchain {}x{} visible={}", fmt::ptr(hwnd),
              client.right, client.bottom, width, height,
              hwnd ? IsWindowVisible(static_cast<HWND>(hwnd)) : false);
#else
  // Elsewhere hwnd is the SDL_Window*; the Vulkan surface comes from its
  // X11 or Wayland handles.
  auto* sdl_window = static_cast<SDL_Window*>(hwnd);
  SDL_PropertiesID props = SDL_GetWindowProperties(sdl_window);
  native_window = {};
  if (void* wl_surface =
          SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr)) {
    native_window.pDisplay =
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    native_window.pWaylandSurface = wl_surface;
  } else {
    native_window.pDisplay =
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
    native_window.WindowId =
        Diligent::Uint32(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
  }
  if (!native_window.pWaylandSurface && native_window.WindowId == 0) {
    REXLOG_ERROR("VulkanDevice: SDL video driver '{}' has no Wayland or X11 window",
                 SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "none");
    return false;
  }
  int pixel_w = 0, pixel_h = 0;
  if (SDL_GetWindowSizeInPixels(sdl_window, &pixel_w, &pixel_h) && pixel_w > 0 && pixel_h > 0) {
    width = uint32_t(pixel_w);
    height = uint32_t(pixel_h);
  }
  REXLOG_INFO("VulkanDevice: {} window={} swapchain {}x{}",
              native_window.pWaylandSurface ? "wayland" : "x11", fmt::ptr(hwnd), width, height);
#endif

  impl_->factory->CreateDeviceAndContextsVk(engine_ci, &impl_->device, &impl_->context);
  if (!impl_->device || !impl_->context) {
    REXLOG_ERROR("VulkanDevice: Failed to create Vulkan device/context");
    Shutdown();
    return false;
  }

  if (!CreateSwapChain(width, height) || !CreateBlitPipeline()) {
    Shutdown();
    return false;
  }

  impl_->initialized = true;
  REXLOG_INFO(
      "VulkanDevice: initialized, swap chain {}x{} {}", width, height,
      Diligent::GetTextureFormatAttribs(impl_->swapchain->GetDesc().ColorBufferFormat).Name);
  return true;
}

bool VulkanDevice::CreateSwapChain(uint32_t width, uint32_t height) {
  Diligent::SwapChainDesc sc_desc;
  sc_desc.Width = width;
  sc_desc.Height = height;
  // The format selects the color space (see patches/diligent): RGB10A2 is HDR10,
  // and comes back as RGBA8 when the surface has no HDR10.
  sc_desc.ColorBufferFormat = impl_->hdr.enabled ? Diligent::TEX_FORMAT_RGB10A2_UNORM
                                                 : Diligent::TEX_FORMAT_RGBA8_UNORM;
  sc_desc.DepthBufferFormat = Diligent::TEX_FORMAT_D32_FLOAT;
  sc_desc.BufferCount = 3;
  sc_desc.DefaultDepthValue = 1.0f;
  sc_desc.IsPrimary = true;

  impl_->factory->CreateSwapChainVk(impl_->device, impl_->context, sc_desc, impl_->native_window,
                                    &impl_->swapchain);
  if (!impl_->swapchain) {
    REXLOG_ERROR("VulkanDevice: Failed to create Vulkan swapchain");
    return false;
  }
  impl_->metadata_swapchain = VK_NULL_HANDLE;
  impl_->hdr_active =
      impl_->swapchain->GetDesc().ColorBufferFormat == Diligent::TEX_FORMAT_RGB10A2_UNORM;
  return true;
}

#if defined(_WIN32)
// What Windows says about the window's display.
static void LogDisplayHdr(HWND hwnd) {
  IDXGIFactory1* factory = nullptr;
  HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!dxgi) return;
  using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
  auto create = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
  if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) == S_OK; ++a) {
      IDXGIOutput* output = nullptr;
      for (UINT o = 0; adapter->EnumOutputs(o, &output) == S_OK; ++o) {
        IDXGIOutput6* output6 = nullptr;
        DXGI_OUTPUT_DESC1 desc;
        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                             reinterpret_cast<void**>(&output6)))) {
          if (SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor) {
            const bool on = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            REXLOG_INFO("VulkanDevice: display HDR is {}, peak {:.0f} nits, full frame {:.0f} nits",
                        on ? "on" : "off in Windows", desc.MaxLuminance,
                        desc.MaxFullFrameLuminance);
          }
          output6->Release();
        }
        output->Release();
      }
      adapter->Release();
    }
    factory->Release();
  }
  FreeLibrary(dxgi);
}
#endif

void VulkanDevice::SetHdr(const HdrSettings& settings) {
  if (!impl_->initialized || settings == impl_->hdr) return;
  const bool toggled = settings.enabled != impl_->hdr.enabled;
  impl_->hdr = settings;
  if (!toggled) return;

  const uint32_t width = impl_->swapchain->GetDesc().Width;
  const uint32_t height = impl_->swapchain->GetDesc().Height;
  // The surface belongs to the swap chain, and a window has only one.
  impl_->context->SetRenderTargets(0, nullptr, nullptr,
                                   Diligent::RESOURCE_STATE_TRANSITION_MODE_NONE);
  impl_->context->Flush();
  impl_->device->IdleGPU();
  impl_->context->FinishFrame();
  impl_->device->ReleaseStaleResources();
  impl_->swapchain->Release();
  impl_->swapchain = nullptr;
  impl_->hdr_active = false;
  impl_->hdr_frame.Release();
  if (impl_->blit_pipeline) {
    impl_->blit_pipeline->Release();
    impl_->blit_pipeline = nullptr;
  }
  bool ok = CreateSwapChain(width, height);
  if (ok && impl_->hdr_active && !CreateHdrPass()) {
    REXLOG_ERROR("VulkanDevice: no HDR output pass, back to SDR");
    impl_->hdr.enabled = false;
    impl_->swapchain->Release();
    impl_->swapchain = nullptr;
    ok = CreateSwapChain(width, height);
  }
  if (!ok || !CreateBlitPipeline()) {
    REXLOG_ERROR("VulkanDevice: the swap chain could not be recreated");
    impl_->initialized = false;
    return;
  }
#if defined(_WIN32)
  if (settings.enabled) LogDisplayHdr(static_cast<HWND>(impl_->hwnd));
#endif
  REXLOG_INFO("VulkanDevice: HDR {}, swap chain {}x{} {}",
              impl_->hdr_active    ? "on (HDR10, ST 2084 / BT.2020)"
              : settings.enabled   ? "requested but this display surface has no HDR10"
                                   : "off",
              impl_->swapchain->GetDesc().Width, impl_->swapchain->GetDesc().Height,
              Diligent::GetTextureFormatAttribs(impl_->swapchain->GetDesc().ColorBufferFormat).Name);
}

bool VulkanDevice::HdrActive() const { return impl_->hdr_active; }

void VulkanDevice::BeginFrame() {
  if (!impl_->initialized) return;

  auto* rtv = impl_->FrameTarget();
  auto* dsv = impl_->swapchain->GetDepthBufferDSV();
  impl_->context->SetRenderTargets(1, &rtv, dsv,
                                   Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
}

void VulkanDevice::Clear(float r, float g, float b, float a) {
  if (!impl_->initialized) return;

  const float clear_color[] = {r, g, b, a};
  auto* rtv = impl_->FrameTarget();
  impl_->context->ClearRenderTarget(rtv, clear_color,
                                    Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);

  auto* dsv = impl_->swapchain->GetDepthBufferDSV();
  if (dsv) {
    impl_->context->ClearDepthStencil(dsv, Diligent::CLEAR_DEPTH_FLAG, 1.0f, 0,
                                      Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  }
}

void VulkanDevice::Present(uint32_t sync_interval) {
  if (!impl_->initialized) return;
  impl_->Present(sync_interval);
}

static const char* kBlitVS = R"(
#version 450
layout(location = 0) out vec2 out_uv;
void main() {
    uint vid = uint(gl_VertexIndex);
    gl_Position = vec4(vid == 1 ? 3.0 : -1.0,
                       vid == 2 ? 3.0 : -1.0, 0.0, 1.0);
    out_uv = vec2(vid == 1 ? 2.0 : 0.0,
                  vid == 2 ? 2.0 : 0.0);
}
)";

static const char* kBlitPS = R"(
#version 450
layout(binding = 0) uniform texture2D g_Texture;
layout(binding = 1) uniform sampler g_Sampler;
layout(location = 0) in vec2 in_uv;
layout(location = 0) out vec4 out_color;
void main() {
    vec2 uv = vec2(in_uv.x, 1.0 - in_uv.y);
    // Larger than the window (6K, 8K): average every source texel the pixel covers,
    // one bilinear tap per 2x2 of them.
    vec2 footprint = vec2(dFdx(uv.x), dFdy(uv.y));
    vec2 texels = abs(footprint) * vec2(textureSize(sampler2D(g_Texture, g_Sampler), 0));
    ivec2 taps = clamp(ivec2(ceil(texels * 0.5 - 0.01)), ivec2(1), ivec2(8));
    vec4 sum = vec4(0.0);
    for (int y = 0; y < taps.y; ++y) {
        for (int x = 0; x < taps.x; ++x) {
            vec2 offset = (vec2(x, y) + 0.5) / vec2(taps) - 0.5;
            sum += textureLod(sampler2D(g_Texture, g_Sampler), uv + offset * footprint, 0.0);
        }
    }
    out_color = sum / float(taps.x * taps.y);
}
)";

// Gamma 2.2 frame (1.0 = UI white) to HDR10: BT.709 to BT.2020 primaries and the
// ST 2084 curve, with a dither of one 10-bit step.
static const char* kHdrEncodePS = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(binding = 0) uniform texture2D g_Frame;
layout(std140, binding = 1) uniform HdrConstants { vec4 g_Nits; };
layout(location = 0) out vec4 out_color;
const mat3 kBt709ToBt2020 = mat3(0.627404, 0.069097, 0.016391,
                                 0.329283, 0.919540, 0.088013,
                                 0.043313, 0.011362, 0.895595);
vec3 Pq(vec3 nits) {
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}
void main() {
    vec3 color = max(texelFetch(g_Frame, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.0));
    vec3 nits = min(pow(color, vec3(2.2)) * g_Nits.x, vec3(g_Nits.y));
    vec3 pq = Pq(kBt709ToBt2020 * nits);
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    out_color = vec4(pq + (noise - 0.5) / 1023.0 * step(vec3(1e-5), nits), 1.0);
}
)";

static bool CompileGlslToSpirv(const char* source, EShLanguage stage,
                               std::vector<uint32_t>& out_spirv) {
  static const bool glslang_ready = [] { return glslang::InitializeProcess(); }();
  if (!glslang_ready) {
    REXLOG_ERROR("VulkanDevice: glslang InitializeProcess failed");
    return false;
  }

  glslang::TShader shader(stage);
  const char* strings[] = {source};
  shader.setStrings(strings, 1);
  shader.setEntryPoint("main");
  shader.setSourceEntryPoint("main");
  shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 450);
  shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
  shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);

  const auto messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
  if (!shader.parse(&glslang::DefaultTBuiltInResource, 450, false, messages)) {
    REXLOG_ERROR("VulkanDevice: glslang parse failed: {}",
                 shader.getInfoLog() ? shader.getInfoLog() : "");
    return false;
  }
  glslang::TProgram program;
  program.addShader(&shader);
  if (!program.link(messages)) {
    REXLOG_ERROR("VulkanDevice: glslang link failed: {}",
                 program.getInfoLog() ? program.getInfoLog() : "");
    return false;
  }
  glslang::GlslangToSpv(*program.getIntermediate(stage), out_spirv);
  return !out_spirv.empty();
}

static Diligent::IShader* CreateShader(Diligent::IRenderDevice* device, const char* source,
                                       Diligent::SHADER_TYPE type, const char* name) {
  std::vector<uint32_t> spirv;
  if (!CompileGlslToSpirv(
          source, type == Diligent::SHADER_TYPE_VERTEX ? EShLangVertex : EShLangFragment, spirv)) {
    return nullptr;
  }
  Diligent::ShaderCreateInfo ci;
  ci.ByteCode = spirv.data();
  ci.ByteCodeSize = spirv.size() * sizeof(uint32_t);
  ci.EntryPoint = "main";
  ci.Desc.ShaderType = type;
  ci.Desc.Name = name;
  Diligent::IShader* shader = nullptr;
  device->CreateShader(ci, &shader);
  return shader;
}

bool VulkanDevice::CreateBlitPipeline() {
  if (!impl_->blit_pipeline) {
    Diligent::IShader* vs =
        CreateShader(impl_->device, kBlitVS, Diligent::SHADER_TYPE_VERTEX, "BlitVS");
    if (!vs) {
      REXLOG_ERROR("VulkanDevice: Failed to compile blit VS");
      return false;
    }

    Diligent::IShader* ps =
        CreateShader(impl_->device, kBlitPS, Diligent::SHADER_TYPE_PIXEL, "BlitPS");
    if (!ps) {
      REXLOG_ERROR("VulkanDevice: Failed to compile blit PS");
      vs->Release();
      return false;
    }

    Diligent::SamplerDesc sdesc;
    sdesc.MinFilter = Diligent::FILTER_TYPE_LINEAR;
    sdesc.MagFilter = Diligent::FILTER_TYPE_LINEAR;
    sdesc.MipFilter = Diligent::FILTER_TYPE_LINEAR;
    sdesc.AddressU = Diligent::TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressV = Diligent::TEXTURE_ADDRESS_CLAMP;
    sdesc.Name = "BlitSampler";
    if (!impl_->blit_sampler) impl_->device->CreateSampler(sdesc, &impl_->blit_sampler);

    const auto& sc_desc = impl_->swapchain->GetDesc();

    Diligent::GraphicsPipelineStateCreateInfo pso_ci;
    pso_ci.PSODesc.Name = "BlitPipeline";
    pso_ci.PSODesc.PipelineType = Diligent::PIPELINE_TYPE_GRAPHICS;
    pso_ci.pVS = vs;
    pso_ci.pPS = ps;
    pso_ci.GraphicsPipeline.NumRenderTargets = 1;
    pso_ci.GraphicsPipeline.RTVFormats[0] =
        impl_->hdr_active ? Diligent::TEX_FORMAT_RGBA16_FLOAT : sc_desc.ColorBufferFormat;
    pso_ci.GraphicsPipeline.DSVFormat = sc_desc.DepthBufferFormat;
    pso_ci.GraphicsPipeline.PrimitiveTopology = Diligent::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    pso_ci.GraphicsPipeline.InputLayout.NumElements = 0;
    pso_ci.GraphicsPipeline.RasterizerDesc.CullMode = Diligent::CULL_MODE_NONE;
    pso_ci.GraphicsPipeline.RasterizerDesc.ScissorEnable = Diligent::True;
    pso_ci.GraphicsPipeline.DepthStencilDesc.DepthEnable = Diligent::False;
    auto& rt0 = pso_ci.GraphicsPipeline.BlendDesc.RenderTargets[0];
    rt0.BlendEnable = Diligent::False;
    rt0.RenderTargetWriteMask = Diligent::COLOR_MASK_ALL;
    pso_ci.PSODesc.ResourceLayout.DefaultVariableType =
        Diligent::SHADER_RESOURCE_VARIABLE_TYPE_STATIC;
    Diligent::ShaderResourceVariableDesc vars[] = {
        {Diligent::SHADER_TYPE_PIXEL, "g_Texture", Diligent::SHADER_RESOURCE_VARIABLE_TYPE_MUTABLE},
    };
    pso_ci.PSODesc.ResourceLayout.NumVariables = 1;
    pso_ci.PSODesc.ResourceLayout.Variables = vars;

    impl_->device->CreateGraphicsPipelineState(pso_ci, &impl_->blit_pipeline);
    vs->Release();
    ps->Release();

    if (!impl_->blit_pipeline) {
      REXLOG_ERROR("VulkanDevice: Failed to create blit pipeline");
      return false;
    }

    auto* samp_var =
        impl_->blit_pipeline->GetStaticVariableByName(Diligent::SHADER_TYPE_PIXEL, "g_Sampler");
    if (samp_var && impl_->blit_sampler)
      samp_var->Set(impl_->blit_sampler);
    else {
      REXLOG_ERROR("VulkanDevice: blit sampler static var not found or null sampler");
      return false;
    }

    REXLOG_INFO("VulkanDevice: blit pipeline created (GLSL->SPIRV, cull=none)");
  }
  return true;
}

bool VulkanDevice::CreateHdrPass() {
  if (impl_->hdr_pipeline) return true;
  Diligent::BufferDesc constants;
  constants.Name = "HdrConstants";
  constants.Size = 16;
  constants.Usage = Diligent::USAGE_DYNAMIC;
  constants.BindFlags = Diligent::BIND_UNIFORM_BUFFER;
  constants.CPUAccessFlags = Diligent::CPU_ACCESS_WRITE;
  impl_->device->CreateBuffer(constants, nullptr, &impl_->hdr_constants);
  Diligent::RefCntAutoPtr<Diligent::IPipelineState> pipeline;
  pipeline.Attach(CreateFullscreenPipeline("HdrEncode", kHdrEncodePS,
                                           Diligent::TEX_FORMAT_RGB10A2_UNORM));
  if (!pipeline || !impl_->hdr_constants) return false;
  pipeline->CreateShaderResourceBinding(&impl_->hdr_binding, true);
  auto* var = impl_->hdr_binding
                  ? impl_->hdr_binding->GetVariableByName(Diligent::SHADER_TYPE_PIXEL,
                                                          "HdrConstants")
                  : nullptr;
  if (!var) return false;
  var->Set(impl_->hdr_constants);
  impl_->hdr_pipeline = pipeline;

  // The loader is already in the process; only the extension's entry point is missing.
  Diligent::RefCntAutoPtr<Diligent::IRenderDeviceVk> dev(impl_->device,
                                                         Diligent::IID_RenderDeviceVk);
#if defined(_WIN32)
  HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
  auto get_proc = loader ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                               GetProcAddress(loader, "vkGetDeviceProcAddr"))
                         : nullptr;
#else
  auto get_proc =
      reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(RTLD_DEFAULT, "vkGetDeviceProcAddr"));
  if (!get_proc) {
    if (void* loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL)) {
      get_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(loader, "vkGetDeviceProcAddr"));
    }
  }
#endif
  if (get_proc && dev) {
    impl_->set_hdr_metadata = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(
        get_proc(dev->GetVkDevice(), "vkSetHdrMetadataEXT"));
  }
  if (!impl_->set_hdr_metadata) {
    REXLOG_WARN("VulkanDevice: no VK_EXT_hdr_metadata; the display gets no peak brightness hint");
  }
  return true;
}

bool VulkanDevice::PresentTexture(Diligent::ITextureView* srv, uint32_t sync_interval) {
  if (!impl_->initialized || !srv) return false;
  Diligent::IShaderResourceBinding* srb = nullptr;
  impl_->blit_pipeline->CreateShaderResourceBinding(&srb, true);
  if (!srb) return false;
  if (auto* var = srb->GetVariableByName(Diligent::SHADER_TYPE_PIXEL, "g_Texture")) {
    var->Set(srv);
  }
  auto* rtv = impl_->FrameTarget();
  auto* dsv = impl_->swapchain->GetDepthBufferDSV();
  impl_->context->SetRenderTargets(1, &rtv, dsv,
                                   Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  const float clear_color[] = {0.0f, 0.0f, 0.0f, 1.0f};
  impl_->context->ClearRenderTarget(rtv, clear_color,
                                    Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  impl_->SetBlitViewport();
  impl_->context->SetPipelineState(impl_->blit_pipeline);
  impl_->context->CommitShaderResources(srb, Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  Diligent::DrawAttribs da;
  da.NumVertices = 3;
  impl_->context->Draw(da);
  srb->Release();
  impl_->Present(sync_interval);
  return true;
}

Diligent::IPipelineState* VulkanDevice::CreateFullscreenPipeline(const char* name,
                                                                 const char* pixel_source,
                                                                 Diligent::TEXTURE_FORMAT format,
                                                                 bool scissor) {
  static constexpr char kFullscreenVS[] = R"(#version 450
void main() {
  uint id = uint(gl_VertexIndex);
  gl_Position = vec4(id == 1u ? 3.0 : -1.0, id == 2u ? 3.0 : -1.0, 0.0, 1.0);
}
)";
  Diligent::RefCntAutoPtr<Diligent::IShader> vs, ps;
  vs.Attach(CreateShader(impl_->device, kFullscreenVS, Diligent::SHADER_TYPE_VERTEX, name));
  ps.Attach(CreateShader(impl_->device, pixel_source, Diligent::SHADER_TYPE_PIXEL, name));
  if (!vs || !ps) return nullptr;
  Diligent::GraphicsPipelineStateCreateInfo ci;
  ci.PSODesc.Name = name;
  ci.PSODesc.ResourceLayout.DefaultVariableType = Diligent::SHADER_RESOURCE_VARIABLE_TYPE_DYNAMIC;
  ci.pVS = vs;
  ci.pPS = ps;
  ci.GraphicsPipeline.NumRenderTargets = 1;
  ci.GraphicsPipeline.RTVFormats[0] = format;
  ci.GraphicsPipeline.PrimitiveTopology = Diligent::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  ci.GraphicsPipeline.RasterizerDesc.CullMode = Diligent::CULL_MODE_NONE;
  ci.GraphicsPipeline.RasterizerDesc.ScissorEnable = scissor ? Diligent::True : Diligent::False;
  ci.GraphicsPipeline.DepthStencilDesc.DepthEnable = Diligent::False;
  Diligent::IPipelineState* pso = nullptr;
  impl_->device->CreateGraphicsPipelineState(ci, &pso);
  return pso;
}

Diligent::IShader* VulkanDevice::CompileShader(const char* source, Diligent::SHADER_TYPE type,
                                               const char* name) {
  return CreateShader(impl_->device, source, type, name);
}

void VulkanDevice::SetBeforePresent(
    std::function<void(Diligent::ITextureView* back_buffer)> callback) {
  impl_->before_present = std::move(callback);
}

Diligent::IRenderDevice* VulkanDevice::RenderDevice() const { return impl_->device; }
Diligent::IDeviceContext* VulkanDevice::Context() const { return impl_->context; }

void VulkanDevice::SetDisplayAspect(double aspect, bool letterbox) {
  if (!impl_->initialized) return;
  impl_->display_aspect = aspect;
  impl_->letterbox = letterbox;
}

bool VulkanDevice::UpdateWindowSize() {
  if (!impl_->initialized) return false;
#if defined(_WIN32)
  const auto hwnd = static_cast<HWND>(impl_->hwnd);
  RECT client;
  if (IsIconic(hwnd) || !GetClientRect(hwnd, &client) || client.right <= 0 || client.bottom <= 0)
    return false;
  const auto& desc = impl_->swapchain->GetDesc();
  if (desc.Width != uint32_t(client.right) || desc.Height != uint32_t(client.bottom)) {
    Resize(uint32_t(client.right), uint32_t(client.bottom));
    REXLOG_INFO("VulkanDevice: client resized to {}x{}", client.right, client.bottom);
  }
#else
  auto* sdl_window = static_cast<SDL_Window*>(impl_->hwnd);
  int w = 0, h = 0;
  if ((SDL_GetWindowFlags(sdl_window) & SDL_WINDOW_MINIMIZED) ||
      !SDL_GetWindowSizeInPixels(sdl_window, &w, &h) || w <= 0 || h <= 0)
    return false;
  const auto& desc = impl_->swapchain->GetDesc();
  if (desc.Width != uint32_t(w) || desc.Height != uint32_t(h)) {
    Resize(uint32_t(w), uint32_t(h));
    REXLOG_INFO("VulkanDevice: client resized to {}x{}", w, h);
  }
#endif
  return true;
}

void VulkanDevice::Resize(uint32_t width, uint32_t height) {
  if (!impl_->initialized) return;
  if (width == 0 || height == 0) return;
  impl_->swapchain->Resize(width, height, Diligent::SURFACE_TRANSFORM_OPTIMAL);
}

void VulkanDevice::Shutdown() {
  if (impl_->context) {
    impl_->context->Flush();
    impl_->context->WaitForIdle();
    impl_->context->FinishFrame();
  }
  impl_->hdr_frame.Release();
  impl_->hdr_binding.Release();
  impl_->hdr_pipeline.Release();
  impl_->hdr_constants.Release();
  impl_->set_hdr_metadata = nullptr;
  impl_->hdr = {};
  impl_->hdr_active = false;
  if (impl_->blit_sampler) {
    impl_->blit_sampler->Release();
    impl_->blit_sampler = nullptr;
  }
  if (impl_->blit_pipeline) {
    impl_->blit_pipeline->Release();
    impl_->blit_pipeline = nullptr;
  }

  if (impl_->swapchain) {
    impl_->swapchain->Release();
    impl_->swapchain = nullptr;
  }
  if (impl_->context) {
    impl_->context->Release();
    impl_->context = nullptr;
  }
  if (impl_->device) {
    impl_->device->Release();
    impl_->device = nullptr;
  }

  impl_->initialized = false;
}

}  // namespace renderer
