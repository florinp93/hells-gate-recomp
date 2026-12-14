#include "motion_pass.h"

#include "vulkan_device.h"

#include "Common/interface/RefCntAutoPtr.hpp"
#include "Graphics/GraphicsEngine/interface/Buffer.h"
#include "Graphics/GraphicsEngine/interface/BufferView.h"
#include "Graphics/GraphicsEngine/interface/DeviceContext.h"
#include "Graphics/GraphicsEngine/interface/PipelineState.h"
#include "Graphics/GraphicsEngine/interface/RenderDevice.h"
#include "Graphics/GraphicsEngine/interface/ShaderResourceBinding.h"
#include "Graphics/GraphicsEngine/interface/Texture.h"
#include "Graphics/GraphicsEngine/interface/TextureView.h"
#include "Graphics/GraphicsTools/interface/MapHelper.hpp"

#include <rex/logging/macros.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>

namespace renderer {
namespace {

namespace dl = Diligent;

constexpr char kFillPS[] = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(binding = 0) uniform texture2D g_Depth;
layout(std140, binding = 1) uniform MotionFill {
  mat4 g_Reproject;  // row vector convention, rows stored as columns
  vec4 g_Size;       // width, height, jitter
};
layout(location = 0) out vec2 out_motion;
void main() {
  vec2 ndc = (gl_FragCoord.xy - g_Size.zw) / g_Size.xy * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
  float z = texelFetch(g_Depth, ivec2(gl_FragCoord.xy), 0).r;
  vec4 previous = g_Reproject * vec4(ndc, z, 1.0);
  vec2 motion = (previous.xy / max(previous.w, 1e-6) - ndc) * vec2(0.5, -0.5) * g_Size.xy;
  out_motion = previous.w > 0.0 ? clamp(motion, vec2(-16384.0), vec2(16384.0)) : vec2(0.0);
}
)";

constexpr char kDrawVS[] = R"(#version 450
layout(std430, binding = 0) readonly buffer MotionMemory { uint g_Memory[]; };
layout(std430, binding = 1) readonly buffer MotionVertices { uint g_Vertices[]; };
layout(std140, binding = 2) uniform MotionConstants {
  mat4 g_Current;
  mat4 g_Previous;
  vec4 g_NdcScale;
  vec4 g_NdcOffset;
  ivec4 g_Source;  // first word, words per vertex, first vertex of the copies, in shared memory
  ivec4 g_Copies;  // first words of the current and previous copies
};
layout(location = 0) out vec4 out_current;
layout(location = 1) out vec4 out_previous;
uint Swap(uint v) {
  return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}
vec3 Shared(int word) {
  return uintBitsToFloat(uvec3(Swap(g_Memory[word]), Swap(g_Memory[word + 1]),
                               Swap(g_Memory[word + 2])));
}
vec3 Copy(int word) {
  return uintBitsToFloat(uvec3(g_Vertices[word], g_Vertices[word + 1], g_Vertices[word + 2]));
}
void main() {
  vec3 current, previous;
  if (g_Source.w != 0) {
    current = previous = Shared(g_Source.x + gl_VertexIndex * g_Source.y);
  } else {
    int vertex = (gl_VertexIndex - g_Source.z) * 3;
    current = Copy(g_Copies.x + vertex);
    previous = Copy(g_Copies.y + vertex);
  }
  out_current = g_Current * vec4(current, 1.0);
  out_previous = g_Previous * vec4(previous, 1.0);
  gl_Position = vec4(out_current.xyz * g_NdcScale.xyz + g_NdcOffset.xyz * out_current.w,
                     out_current.w);
}
)";

constexpr char kDrawPS[] = R"(#version 450
layout(location = 0) in vec4 in_current;
layout(location = 1) in vec4 in_previous;
layout(std140, binding = 0) uniform MotionFill { mat4 g_Reproject; vec4 g_Size; };
layout(location = 0) out vec2 out_motion;
void main() {
  vec2 current = in_current.xy / in_current.w;
  vec2 motion = (in_previous.xy / max(in_previous.w, 1e-6) - current) * vec2(0.5, -0.5) * g_Size.xy;
  out_motion = in_previous.w > 0.0 ? clamp(motion, vec2(-16384.0), vec2(16384.0)) : vec2(0.0);
}
)";

struct FillConstants {
  float reproject[16];
  float size[4];
};
struct DrawConstants {
  float current[16];
  float previous[16];
  float ndc_scale[4];
  float ndc_offset[4];
  int32_t source[4];
  int32_t copies[4];
};

using Matrix = double[16];  // row-major, row vectors

void Multiply(const Matrix& a, const Matrix& b, Matrix& out) {
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      double sum = 0.0;
      for (int i = 0; i < 4; ++i) sum += a[r * 4 + i] * b[i * 4 + c];
      out[r * 4 + c] = sum;
    }
  }
}

bool Invert(const Matrix& in, Matrix& out) {
  double m[4][8];
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      m[r][c] = in[r * 4 + c];
      m[r][c + 4] = r == c ? 1.0 : 0.0;
    }
  }
  for (int c = 0; c < 4; ++c) {
    int pivot = c;
    for (int r = c + 1; r < 4; ++r) {
      if (std::abs(m[r][c]) > std::abs(m[pivot][c])) pivot = r;
    }
    if (std::abs(m[pivot][c]) < 1e-12) return false;
    if (pivot != c) std::swap_ranges(m[c], m[c] + 8, m[pivot]);
    const double inverse = 1.0 / m[c][c];
    for (double& v : m[c]) v *= inverse;
    for (int r = 0; r < 4; ++r) {
      if (r == c || m[r][c] == 0.0) continue;
      const double f = m[r][c];
      for (int i = c; i < 8; ++i) m[r][i] -= f * m[c][i];
    }
  }
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) out[r * 4 + c] = m[r][c + 4];
  }
  return true;
}

// Relative difference of two transforms.
double Difference(const Matrix& a, const Matrix& b) {
  double largest = 1e-9, difference = 0.0;
  for (int i = 0; i < 16; ++i) {
    largest = std::max(largest, std::abs(b[i]));
    difference = std::max(difference, std::abs(a[i] - b[i]));
  }
  return difference / largest;
}

struct RecordedDraw {
  Matrix matrix;
  float ndc_scale[3], ndc_offset[3];
  uint32_t vertex_word = 0, stride_words = 0;
  bool copied = false;
  uint32_t first_vertex = 0, vertex_count = 0, copy_word = 0;  // in Frame::vertices
  bool indexed = false, index32 = false;
  uint32_t index_count = 0;
  uint64_t index_position = 0;
  int32_t base_vertex = 0;
  uint32_t topology = 0;
  uint64_t identity = 0;
};

struct Frame {
  std::vector<RecordedDraw> draws;
  std::vector<uint32_t> vertices;  // positions of changing meshes, host order
  std::unordered_map<uint64_t, std::vector<uint32_t>> by_identity;
  void Clear() {
    draws.clear();
    vertices.clear();
    by_identity.clear();
  }
};

constexpr double kSameTransform = 2e-3;
constexpr size_t kMaxDraws = 4096;

}  // namespace

struct MotionPass::Impl {
  VulkanDevice* device;
  Frame current, previous;

  dl::RefCntAutoPtr<dl::IPipelineState> fill;
  dl::RefCntAutoPtr<dl::IShaderResourceBinding> fill_srb;
  dl::RefCntAutoPtr<dl::IBuffer> fill_constants, draw_constants;
  struct DrawPipeline {
    dl::RefCntAutoPtr<dl::IPipelineState> pso;
    dl::RefCntAutoPtr<dl::IShaderResourceBinding> srb;
  };
  std::unordered_map<uint64_t, DrawPipeline> draws;  // topology, depth format
  dl::RefCntAutoPtr<dl::IBuffer> vertices;
  bool failed = false;
  uint32_t logged = 0;

  dl::IBuffer* Uniform(const char* name, uint32_t size) {
    dl::BufferDesc desc;
    desc.Name = name;
    desc.Size = size;
    desc.BindFlags = dl::BIND_UNIFORM_BUFFER;
    desc.Usage = dl::USAGE_DYNAMIC;
    desc.CPUAccessFlags = dl::CPU_ACCESS_WRITE;
    dl::IBuffer* buffer = nullptr;
    device->RenderDevice()->CreateBuffer(desc, nullptr, &buffer);
    return buffer;
  }

  bool EnsureFill() {
    if (fill) return true;
    if (failed) return false;
    failed = true;
    dl::RefCntAutoPtr<dl::IPipelineState> pso;
    pso.Attach(device->CreateFullscreenPipeline("MotionFill", kFillPS, dl::TEX_FORMAT_RG16_FLOAT));
    if (!pso) return false;
    fill_constants.Attach(Uniform("MotionFill", sizeof(FillConstants)));
    draw_constants.Attach(Uniform("MotionConstants", sizeof(DrawConstants)));
    pso->CreateShaderResourceBinding(&fill_srb, true);
    if (!fill_constants || !draw_constants || !fill_srb) return false;
    fill_srb->GetVariableByName(dl::SHADER_TYPE_PIXEL, "MotionFill")->Set(fill_constants);
    fill = pso;
    failed = false;
    return true;
  }

  DrawPipeline* EnsureDraw(uint32_t topology, uint32_t depth_format) {
    DrawPipeline& p = draws[(uint64_t(depth_format) << 32) | topology];
    if (p.pso) return &p;
    dl::RefCntAutoPtr<dl::IShader> vs, ps;
    vs.Attach(device->CompileShader(kDrawVS, dl::SHADER_TYPE_VERTEX, "MotionDrawVS"));
    ps.Attach(device->CompileShader(kDrawPS, dl::SHADER_TYPE_PIXEL, "MotionDrawPS"));
    if (!vs || !ps) return nullptr;
    dl::GraphicsPipelineStateCreateInfo ci;
    ci.PSODesc.Name = "MotionDraw";
    ci.PSODesc.ResourceLayout.DefaultVariableType = dl::SHADER_RESOURCE_VARIABLE_TYPE_DYNAMIC;
    ci.pVS = vs;
    ci.pPS = ps;
    auto& gp = ci.GraphicsPipeline;
    gp.NumRenderTargets = 1;
    gp.RTVFormats[0] = dl::TEX_FORMAT_RG16_FLOAT;
    gp.DSVFormat = dl::TEXTURE_FORMAT(depth_format);
    gp.PrimitiveTopology = dl::PRIMITIVE_TOPOLOGY(topology);
    gp.RasterizerDesc.CullMode = dl::CULL_MODE_NONE;
    // The depth buffer already holds these surfaces: pass on the nearest one.
    gp.RasterizerDesc.DepthBias = -16;
    gp.RasterizerDesc.SlopeScaledDepthBias = -1.0f;
    gp.DepthStencilDesc.DepthEnable = dl::True;
    gp.DepthStencilDesc.DepthWriteEnable = dl::False;
    gp.DepthStencilDesc.DepthFunc = dl::COMPARISON_FUNC_LESS_EQUAL;
    device->RenderDevice()->CreateGraphicsPipelineState(ci, &p.pso);
    if (!p.pso) return nullptr;
    p.pso->CreateShaderResourceBinding(&p.srb, true);
    return p.srb ? &p : nullptr;
  }

  // The transform static meshes share between the two frames.
  bool SolveCamera(Matrix& reproject) const;
  // Where the mesh was: its previous record, or null.
  const RecordedDraw* FindPrevious(const RecordedDraw& draw, const Matrix& expected) const;
  dl::IBuffer* UploadVertices();
};

MotionPass::MotionPass(VulkanDevice* device) : impl_(std::make_unique<Impl>()) {
  impl_->device = device;
}
MotionPass::~MotionPass() = default;

void MotionPass::Record(const MotionDraw& d) {
  Frame& frame = impl_->current;
  if (frame.draws.size() >= kMaxDraws || d.vertex_stride < 12) return;
  RecordedDraw r{};
  for (int i = 0; i < 16; ++i) r.matrix[i] = d.matrix[i];
  std::memcpy(r.ndc_scale, d.ndc_scale, sizeof(r.ndc_scale));
  std::memcpy(r.ndc_offset, d.ndc_offset, sizeof(r.ndc_offset));
  r.vertex_word = d.vertex_address / 4;
  r.stride_words = d.vertex_stride / 4;
  r.indexed = d.indices != nullptr;
  r.index32 = d.index32;
  r.index_count = d.index_count;
  r.index_position = d.index_position;
  r.base_vertex = d.base_vertex;
  r.topology = d.topology;
  r.identity = (uint64_t(d.identity_a) << 32) ^ (uint64_t(d.index_count) << 20) ^ d.identity_b ^
               uint64_t(uint32_t(d.base_vertex)) * 0x9E3779B1u;
  if (d.vertices_change) {
    uint32_t first = 0, last = d.index_count - 1;
    if (d.indices) {
      first = ~0u;
      last = 0;
      for (uint32_t i = 0; i < d.index_count; ++i) {
        const uint32_t v = d.index32 ? static_cast<const uint32_t*>(d.indices)[i]
                                     : static_cast<const uint16_t*>(d.indices)[i];
        if (v == (d.index32 ? 0xFFFFFFFFu : 0xFFFFu)) continue;  // strip restart
        first = std::min(first, v);
        last = std::max(last, v);
      }
    }
    if (first > last) return;
    first += uint32_t(d.base_vertex);
    last += uint32_t(d.base_vertex);
    if (uint64_t(last) * d.vertex_stride + 12 > d.vertex_bytes) return;
    r.copied = true;
    r.first_vertex = first;
    r.vertex_count = last - first + 1;
    r.copy_word = uint32_t(frame.vertices.size());
    frame.vertices.resize(frame.vertices.size() + size_t(r.vertex_count) * 3);
    uint32_t* out = &frame.vertices[r.copy_word];
    for (uint32_t v = first; v <= last; ++v, out += 3) {
      std::memcpy(out, d.vertices + size_t(v) * d.vertex_stride, 12);
      for (int i = 0; i < 3; ++i) out[i] = __builtin_bswap32(out[i]);
    }
  }
  frame.by_identity[r.identity].push_back(uint32_t(frame.draws.size()));
  frame.draws.push_back(r);
}

bool MotionPass::Impl::SolveCamera(Matrix& reproject) const {
  // Meshes drawn once in both frames relate without ambiguity.
  std::vector<std::pair<const RecordedDraw*, const RecordedDraw*>> pairs;
  for (int pass = 0; pass < 2 && pairs.size() < 4; ++pass) {
    pairs.clear();
    for (const RecordedDraw& r : current.draws) {
      auto now = current.by_identity.find(r.identity), then = previous.by_identity.find(r.identity);
      if (then == previous.by_identity.end()) continue;
      const size_t count = now->second.size();
      if (count != then->second.size() || (pass == 0 && count != 1)) continue;
      const size_t index =
          size_t(std::find(now->second.begin(), now->second.end(), &r - current.draws.data()) -
                 now->second.begin());
      pairs.push_back({&r, &previous.draws[then->second[index]]});
    }
  }
  if (pairs.empty()) return false;
  const size_t candidates = std::min<size_t>(pairs.size(), 24);
  const size_t judges = std::min<size_t>(pairs.size(), 64);
  size_t best = 0;
  for (size_t c = 0; c < candidates; ++c) {
    const auto& [now, then] = pairs[c * pairs.size() / candidates];
    Matrix inverse, transform, predicted;
    if (!Invert(now->matrix, inverse)) continue;
    Multiply(inverse, then->matrix, transform);
    size_t agree = 0;
    for (size_t j = 0; j < judges; ++j) {
      const auto& [other_now, other_then] = pairs[j * pairs.size() / judges];
      Multiply(other_now->matrix, transform, predicted);
      agree += Difference(predicted, other_then->matrix) < kSameTransform;
    }
    if (agree > best) {
      best = agree;
      std::memcpy(reproject, transform, sizeof(Matrix));
    }
  }
  return best >= 2 && best * 5 >= judges;
}

const RecordedDraw* MotionPass::Impl::FindPrevious(const RecordedDraw& draw, const Matrix& expected) const {
  auto it = previous.by_identity.find(draw.identity);
  if (it == previous.by_identity.end()) return nullptr;
  const RecordedDraw* best = nullptr;
  double best_difference = std::numeric_limits<double>::max();
  for (uint32_t index : it->second) {
    const RecordedDraw& r = previous.draws[index];
    if (r.copied != draw.copied || r.vertex_count != draw.vertex_count) continue;
    const double difference = Difference(r.matrix, expected);
    if (difference < best_difference) {
      best_difference = difference;
      best = &r;
    }
  }
  return best;
}

// Copied vertices: the previous frame's, then this frame's.
dl::IBuffer* MotionPass::Impl::UploadVertices() {
  const uint64_t words = std::max<uint64_t>(previous.vertices.size() + current.vertices.size(), 4);
  if (!vertices || vertices->GetDesc().Size < words * 4) {
    vertices.Release();
    dl::BufferDesc desc;
    desc.Name = "MotionVertices";
    desc.Size = words * 4 * 3 / 2 / 16 * 16 + 4096;
    desc.BindFlags = dl::BIND_SHADER_RESOURCE;
    desc.Usage = dl::USAGE_DEFAULT;
    desc.Mode = dl::BUFFER_MODE_RAW;
    desc.ElementByteStride = 4;
    device->RenderDevice()->CreateBuffer(desc, nullptr, &vertices);
    if (!vertices) return nullptr;
  }
  auto upload = [&](const std::vector<uint32_t>& data, uint64_t offset) {
    if (data.empty()) return;
    device->Context()->UpdateBuffer(vertices, offset * 4, data.size() * 4, data.data(),
                                    dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  };
  upload(previous.vertices, 0);
  upload(current.vertices, previous.vertices.size());
  return vertices;
}

bool MotionPass::Render(const Target& t) {
  Impl& m = *impl_;
  if (!m.EnsureFill()) return false;
  auto* context = m.device->Context();
  const auto& desc = t.motion->GetDesc();

  Matrix reproject;
  const bool related = m.SolveCamera(reproject);
  if (!related) {
    for (int i = 0; i < 16; ++i) reproject[i] = i % 5 == 0 ? 1.0 : 0.0;
  }
  dl::IBuffer* copies = related ? m.UploadVertices() : nullptr;

  FillConstants fill;
  for (int i = 0; i < 16; ++i) fill.reproject[i] = float(reproject[i]);
  fill.size[0] = float(desc.Width);
  fill.size[1] = float(desc.Height);
  fill.size[2] = t.jitter_x;
  fill.size[3] = t.jitter_y;
  {
    dl::MapHelper<FillConstants> map(context, m.fill_constants, dl::MAP_WRITE,
                                     dl::MAP_FLAG_DISCARD);
    *map = fill;
  }
  dl::ITextureView* rtv = t.motion->GetDefaultView(dl::TEXTURE_VIEW_RENDER_TARGET);
  context->SetRenderTargets(1, &rtv, nullptr, dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  m.fill_srb->GetVariableByName(dl::SHADER_TYPE_PIXEL, "g_Depth")
      ->Set(t.depth->GetDefaultView(dl::TEXTURE_VIEW_SHADER_RESOURCE));
  context->SetPipelineState(m.fill);
  context->CommitShaderResources(m.fill_srb, dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  dl::DrawAttribs triangle;
  triangle.NumVertices = 3;
  context->Draw(triangle);
  if (!copies) return false;

  context->SetRenderTargets(1, &rtv, t.depth_view, dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
  uint32_t drawn = 0, moving = 0, fresh = 0;
  for (const RecordedDraw& r : m.current.draws) {
    if (r.indexed && t.index_position - r.index_position > t.index_ring_size) continue;  // reused
    Matrix expected;
    Multiply(r.matrix, reproject, expected);
    const RecordedDraw* before = m.FindPrevious(r, expected);
    const bool still =
        before && !r.copied && Difference(before->matrix, expected) < kSameTransform;
    moving += before && !still;
    fresh += !before;
    Impl::DrawPipeline* p = m.EnsureDraw(r.topology, t.depth_format);
    if (!p) break;
    DrawConstants constants{};
    for (int i = 0; i < 16; ++i) {
      constants.current[i] = float(r.matrix[i]);
      constants.previous[i] = float(before ? before->matrix[i] : expected[i]);
    }
    for (int i = 0; i < 3; ++i) {
      constants.ndc_scale[i] = r.ndc_scale[i];
      constants.ndc_offset[i] = r.ndc_offset[i];
    }
    constants.source[0] = int32_t(r.vertex_word);
    constants.source[1] = int32_t(r.stride_words);
    constants.source[2] = int32_t(r.first_vertex);
    constants.source[3] = r.copied ? 0 : 1;
    const int32_t now = int32_t(m.previous.vertices.size() + r.copy_word);
    constants.copies[0] = now;
    constants.copies[1] = before ? int32_t(before->copy_word) : now;
    {
      dl::MapHelper<DrawConstants> map(context, m.draw_constants, dl::MAP_WRITE,
                                       dl::MAP_FLAG_DISCARD);
      *map = constants;
    }
    auto set = [&](dl::SHADER_TYPE stage, const char* name, dl::IDeviceObject* object) {
      if (auto* variable = p->srb->GetVariableByName(stage, name)) variable->Set(object);
    };
    set(dl::SHADER_TYPE_VERTEX, "MotionMemory",
        t.shared_memory->GetDefaultView(dl::BUFFER_VIEW_SHADER_RESOURCE));
    set(dl::SHADER_TYPE_VERTEX, "MotionVertices",
        copies->GetDefaultView(dl::BUFFER_VIEW_SHADER_RESOURCE));
    set(dl::SHADER_TYPE_VERTEX, "MotionConstants", m.draw_constants);
    set(dl::SHADER_TYPE_PIXEL, "MotionFill", m.fill_constants);
    context->SetPipelineState(p->pso);
    context->CommitShaderResources(p->srb, dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    if (r.indexed) {
      context->SetIndexBuffer(t.index_ring, r.index_position % t.index_ring_size,
                              dl::RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
      dl::DrawIndexedAttribs draw;
      draw.NumIndices = r.index_count;
      draw.IndexType = r.index32 ? dl::VT_UINT32 : dl::VT_UINT16;
      draw.BaseVertex = r.base_vertex;
      context->DrawIndexed(draw);
    } else {
      dl::DrawAttribs draw;
      draw.NumVertices = r.index_count;
      draw.StartVertexLocation = uint32_t(r.base_vertex);
      context->Draw(draw);
    }
    ++drawn;
  }
  if (m.logged < 3 && drawn) {
    ++m.logged;
    REXLOG_INFO("DLSS: motion vectors for {} draws ({} moving, {} new), {} KB of skinned vertices",
                drawn, moving, fresh, m.current.vertices.size() * 4 / 1024);
  }
  return true;
}

void MotionPass::EndFrame() {
  std::swap(impl_->previous, impl_->current);
  impl_->current.Clear();
}

}  // namespace renderer
