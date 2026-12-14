#include "scene_pass.h"

#include "Common/interface/RefCntAutoPtr.hpp"
#include "Graphics/GraphicsEngine/interface/Buffer.h"
#include "Graphics/GraphicsEngine/interface/DeviceContext.h"
#include "Graphics/GraphicsEngine/interface/PipelineState.h"
#include "Graphics/GraphicsEngine/interface/RenderDevice.h"
#include "Graphics/GraphicsEngine/interface/Sampler.h"
#include "Graphics/GraphicsEngine/interface/ShaderResourceBinding.h"
#include "Graphics/GraphicsEngine/interface/Texture.h"
#include "Graphics/GraphicsEngine/interface/TextureView.h"
#include "Graphics/GraphicsTools/interface/MapHelper.hpp"

#include <rex/logging/macros.h>

#include <algorithm>
#include <string>
#include <unordered_map>

namespace renderer {
namespace {

namespace dl = Diligent;

constexpr char kLinearPS[] = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(binding = 0) uniform texture2D g_Scene;
layout(location = 0) out vec4 out_color;
void main() {
  vec4 color = texelFetch(g_Scene, ivec2(gl_FragCoord.xy), 0);
  out_color = vec4(pow(max(color.rgb, vec3(0.0)), vec3(2.2)), 1.0);
}
)";

// The neural network takes SDR images: the brightest channel is compressed
// below 1 and the composite pass divides by the same factor again.
#define SCENE_PROXY_GLSL                                                      \
  "float ProxyScale(vec3 color) {\n"                                          \
  "  float m = max(max(color.r, color.g), color.b);\n"                        \
  "  return m <= 0.6 ? 1.0 : (0.6 + 0.4 * (1.0 - exp((0.6 - m) / 0.4))) / m;\n" \
  "}\n"

constexpr char kProxyPS[] = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(binding = 0) uniform texture2D g_Scene;
layout(location = 0) out vec4 out_color;
)" SCENE_PROXY_GLSL R"(
void main() {
  vec3 color = max(texelFetch(g_Scene, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.0));
  out_color = vec4(pow(color * ProxyScale(color), vec3(1.0 / 2.2)), 1.0);
}
)";

constexpr char kCompositePS[] = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(binding = 0) uniform texture2D g_Scene;
layout(binding = 1) uniform texture2D g_Neural;
layout(binding = 2) uniform sampler g_Linear;
layout(std140, binding = 3) uniform SceneConstants {
  vec4 g_Size;   // 1 / target size
  vec4 g_Hdr;    // enabled, paper white / UI brightness, peak / paper white
  ivec4 g_Mode;  // scene is linear, neural image present
};
layout(location = 0) out vec4 out_color;
)" SCENE_PROXY_GLSL R"(
// Unchanged up to `knee`, then bends towards `peak`.
vec3 Shoulder(vec3 x, float knee, float peak) {
  vec3 range = vec3(peak - knee);
  return mix(x, knee + range * (1.0 - exp((knee - x) / range)), greaterThan(x, vec3(knee)));
}
void main() {
  vec4 color = texture(sampler2D(g_Scene, g_Linear), gl_FragCoord.xy * g_Size.xy);
  if (g_Hdr.x == 0.0) {
    out_color = g_Mode.y != 0 ? vec4(texelFetch(g_Neural, ivec2(gl_FragCoord.xy), 0).rgb, color.a)
                              : color;
    return;
  }
  vec3 light = max(color.rgb, vec3(0.0));
  if (g_Mode.x == 0) light = pow(light, vec3(2.2));
  if (g_Mode.y != 0) {
    vec3 neural = clamp(texelFetch(g_Neural, ivec2(gl_FragCoord.xy), 0).rgb, 0.0, 1.0);
    light = pow(neural, vec3(2.2)) / ProxyScale(light);
  }
  // Highlights keep part of their hue, as a bright flame does to the eye.
  float peak = g_Hdr.z, knee = min(1.0, 0.5 * peak);
  float brightest = max(max(light.r, light.g), light.b);
  if (brightest > knee) {
    vec3 by_brightest = light * Shoulder(vec3(brightest), knee, peak).x / brightest;
    light = mix(Shoulder(light, knee, peak), by_brightest, 0.5);
  }
  out_color = vec4(pow(light * g_Hdr.y, vec3(1.0 / 2.2)), g_Mode.x != 0 ? 1.0 : color.a);
}
)";

struct SceneConstants {
  float size[4];
  float hdr[4];
  int32_t mode[4];
};

}  // namespace

struct ScenePass::Impl {
  VulkanDevice* device;
  struct Pass {
    dl::RefCntAutoPtr<dl::IPipelineState> pso;
    dl::RefCntAutoPtr<dl::IShaderResourceBinding> srb;
  };
  std::unordered_map<std::string, Pass> passes;  // name and target format
  dl::RefCntAutoPtr<dl::IBuffer> constants;
  dl::RefCntAutoPtr<dl::ISampler> linear;
  dl::RefCntAutoPtr<dl::ITexture> light, upscaled, proxy, neural;
  bool history_lost = true;

  Pass* Get(const char* name, const char* source, dl::TEXTURE_FORMAT format) {
    Pass& p = passes[std::string(name) + std::to_string(int(format))];
    if (p.srb) return &p;
    p.pso.Attach(device->CreateFullscreenPipeline(name, source, format));
    if (!p.pso) return nullptr;
    p.pso->CreateShaderResourceBinding(&p.srb, true);
    return p.srb ? &p : nullptr;
  }

  dl::ITexture* Texture(dl::RefCntAutoPtr<dl::ITexture>& texture, const char* name, uint32_t width,
                        uint32_t height, bool unordered_access) {
    if (texture && texture->GetDesc().Width == width && texture->GetDesc().Height == height) {
      return texture;
    }
    texture.Release();
    dl::TextureDesc desc;
    desc.Name = name;
    desc.Type = dl::RESOURCE_DIM_TEX_2D;
    desc.Width = width;
    desc.Height = height;
    desc.Format = dl::TEX_FORMAT_RGBA16_FLOAT;
    desc.BindFlags = dl::BIND_SHADER_RESOURCE | dl::BIND_RENDER_TARGET;
    if (unordered_access) desc.BindFlags |= dl::BIND_UNORDERED_ACCESS;
    device->RenderDevice()->CreateTexture(desc, nullptr, &texture);
    if (!texture) REXLOG_ERROR("DLSS: could not create a {}x{} texture ({})", width, height, name);
    return texture;
  }

  static dl::ITextureView* View(dl::ITexture* texture) {
    return texture->GetDefaultView(dl::TEXTURE_VIEW_SHADER_RESOURCE);
  }

  void Draw(Pass& pass, dl::ITexture* target) {
    auto* context = device->Context();
    dl::ITextureView* rtv = target->GetDefaultView(dl::TEXTURE_VIEW_RENDER_TARGET);
    context->SetRenderTargets(1, &rtv, nullptr, dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    context->SetPipelineState(pass.pso);
    context->CommitShaderResources(pass.srb, dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    dl::DrawAttribs draw;
    draw.NumVertices = 3;
    context->Draw(draw);
    context->SetRenderTargets(0, nullptr, nullptr, dl::RESOURCE_STATE_TRANSITION_MODE_NONE);
  }

  static void Set(Pass& pass, const char* name, dl::IDeviceObject* object) {
    if (auto* v = pass.srb->GetVariableByName(dl::SHADER_TYPE_PIXEL, name)) v->Set(object);
  }

  dl::ITexture* Convert(const char* name, const char* source, dl::ITexture* from,
                        dl::RefCntAutoPtr<dl::ITexture>& to) {
    const auto& desc = from->GetDesc();
    dl::ITexture* out = Texture(to, name, desc.Width, desc.Height, false);
    Pass* pass = out ? Get(name, source, dl::TEX_FORMAT_RGBA16_FLOAT) : nullptr;
    if (!pass) return nullptr;
    Set(*pass, "g_Scene", View(from));
    Draw(*pass, out);
    return out;
  }
};

ScenePass::ScenePass(VulkanDevice* device) : impl_(std::make_unique<Impl>()) {
  impl_->device = device;
  dl::BufferDesc constants;
  constants.Name = "SceneConstants";
  constants.Size = sizeof(SceneConstants);
  constants.BindFlags = dl::BIND_UNIFORM_BUFFER;
  constants.Usage = dl::USAGE_DYNAMIC;
  constants.CPUAccessFlags = dl::CPU_ACCESS_WRITE;
  device->RenderDevice()->CreateBuffer(constants, nullptr, &impl_->constants);
  dl::SamplerDesc linear;
  linear.MinFilter = linear.MagFilter = linear.MipFilter = dl::FILTER_TYPE_LINEAR;
  device->RenderDevice()->CreateSampler(linear, &impl_->linear);
}
ScenePass::~ScenePass() = default;

bool ScenePass::Run(Dlss& dlss, const Inputs& in) {
  Impl& m = *impl_;
  const auto& target = in.target->GetDesc();
  const bool temporal = in.depth && in.motion;
  // The scene as DLSS takes it: linear light in HDR, as displayed in SDR.
  dl::ITexture* image = in.scene;
  bool linear = false, upscaled = false;
  m.device->Context()->SetRenderTargets(0, nullptr, nullptr,
                                        dl::RESOURCE_STATE_TRANSITION_MODE_NONE);
  if (temporal && (in.mode != DlssMode::kOff || in.neural) && in.hdr.enabled) {
    if (dl::ITexture* light = m.Convert("SceneLight", kLinearPS, in.scene, m.light)) {
      image = light;
      linear = true;
    }
  }
  DlssInputs inputs;
  inputs.depth = in.depth;
  inputs.motion = in.motion;
  inputs.jitter_x = in.jitter_x;
  inputs.jitter_y = in.jitter_y;
  inputs.linear_hdr = linear;
  inputs.reset = in.reset || m.history_lost;
  if (temporal && in.mode != DlssMode::kOff && (linear || !in.hdr.enabled)) {
    inputs.color = image;
    inputs.output = m.Texture(m.upscaled, "DlssOutput", target.Width, target.Height, true);
    upscaled = inputs.output && dlss.Upscale(inputs, in.mode);
    if (upscaled) image = inputs.output;
  }
  m.history_lost = !upscaled;

  dl::ITexture* neural = nullptr;
  const auto& size = image->GetDesc();
  if (temporal && in.neural && size.Width == target.Width && size.Height == target.Height) {
    inputs.color = linear ? m.Convert("NeuralInput", kProxyPS, image, m.proxy) : image;
    inputs.output = m.Texture(m.neural, "NeuralOutput", target.Width, target.Height, true);
    inputs.linear_hdr = false;
    // The image is already resolved, free of jitter.
    inputs.jitter_x = inputs.jitter_y = 0.0f;
    inputs.reset = in.reset;
    if (inputs.color && inputs.output && dlss.Neural(inputs, in.neural_settings)) {
      neural = inputs.output;
    }
  }

  Impl::Pass* pass = m.Get("SceneComposite", kCompositePS, target.Format);
  if (!pass || !m.constants || !m.linear) return upscaled;
  {
    dl::MapHelper<SceneConstants> map(m.device->Context(), m.constants, dl::MAP_WRITE,
                                      dl::MAP_FLAG_DISCARD);
    SceneConstants c{};
    c.size[0] = 1.0f / float(target.Width);
    c.size[1] = 1.0f / float(target.Height);
    c.hdr[0] = in.hdr.enabled ? 1.0f : 0.0f;
    c.hdr[1] = in.hdr.paper_white_nits / std::max(in.hdr.ui_nits, 1.0f);
    c.hdr[2] = std::max(in.hdr.peak_nits / std::max(in.hdr.paper_white_nits, 1.0f), 1.0f);
    c.mode[0] = linear;
    c.mode[1] = neural != nullptr;
    *map = c;
  }
  Impl::Set(*pass, "g_Scene", Impl::View(image));
  Impl::Set(*pass, "g_Neural", Impl::View(neural ? neural : image));
  Impl::Set(*pass, "g_Linear", m.linear);
  Impl::Set(*pass, "SceneConstants", m.constants);
  m.Draw(*pass, in.target);
  return upscaled;
}

}  // namespace renderer
