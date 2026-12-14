#include "hdr_shader.h"

#include <cstring>
#include <set>
#include <string>
#include <unordered_map>

namespace renderer {
namespace {

enum Op : uint32_t {
  kOpName = 5,
  kOpExtInstImport = 11,
  kOpExtInst = 12,
  kOpTypeBool = 20,
  kOpTypeFloat = 22,
  kOpTypeVector = 23,
  kOpTypePointer = 32,
  kOpConstant = 43,
  kOpConstantComposite = 44,
  kOpFunction = 54,
  kOpVariable = 59,
  kOpLoad = 61,
  kOpStore = 62,
  kOpAccessChain = 65,
  kOpVectorShuffle = 79,
  kOpCompositeConstruct = 80,
  kOpCompositeExtract = 81,
  kOpSampledImage = 86,
  kOpImageSampleImplicitLod = 87,
  kOpImageSampleExplicitLod = 88,
  kOpFAdd = 129,
  kOpFMul = 133,
  kOpFDiv = 136,
  kOpSelect = 169,
  kOpFOrdGreaterThan = 186,
};
enum Glsl : uint32_t { kPow = 26, kSqrt = 31, kNMin = 79, kNMax = 80, kNClamp = 81 };

using Instruction = std::vector<uint32_t>;

uint32_t Opcode(const Instruction& i) { return i[0] & 0xFFFF; }

Instruction Make(uint32_t opcode, std::initializer_list<uint32_t> operands) {
  Instruction i{uint32_t((operands.size() + 1) << 16) | opcode};
  i.insert(i.end(), operands);
  return i;
}

uint32_t Bits(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, 4);
  return bits;
}

// Largest encoded value kept, about 2000 times white.
constexpr float kMaxEncoded = 32.0f;

struct Module {
  uint32_t header[5];
  std::vector<Instruction> code;
  std::unordered_map<uint32_t, size_t> definition;  // result id -> index in code
  std::unordered_map<uint32_t, std::string> names;
  uint32_t glsl = 0, boolean = 0, real = 0, vec3 = 0, vec4 = 0, bvec3 = 0;
  size_t first_function = 0;
  std::vector<Instruction> globals;  // inserted before the first function

  uint32_t NewId() { return header[3]++; }

  bool Parse(const std::vector<uint32_t>& words) {
    if (words.size() < 5) return false;
    std::memcpy(header, words.data(), sizeof(header));
    for (size_t pos = 5; pos < words.size();) {
      const uint32_t count = words[pos] >> 16;
      if (!count || pos + count > words.size()) return false;
      code.emplace_back(words.begin() + pos, words.begin() + pos + count);
      pos += count;
    }
    for (size_t n = 0; n < code.size(); ++n) {
      const Instruction& i = code[n];
      switch (Opcode(i)) {
        case kOpName: {
          const char* text = reinterpret_cast<const char*>(&i[2]);
          names[i[1]] = std::string(text, strnlen(text, (i.size() - 2) * 4));
          break;
        }
        case kOpExtInstImport: glsl = i[1]; break;
        case kOpTypeBool: boolean = i[1]; break;
        case kOpTypeFloat:
          if (i[2] == 32) real = i[1];
          break;
        case kOpTypeVector:
          if (real && i[2] == real && i[3] == 3) vec3 = i[1];
          if (real && i[2] == real && i[3] == 4) vec4 = i[1];
          if (boolean && i[2] == boolean && i[3] == 3) bvec3 = i[1];
          break;
        case kOpFunction:
          if (!first_function) first_function = n;
          break;
        // Every value this pass looks up: type in word 1, result in word 2.
        case kOpExtInst: case kOpVariable: case kOpLoad: case kOpAccessChain:
        case kOpVectorShuffle: case kOpSampledImage: case kOpFAdd: case kOpFMul: case kOpSelect:
          definition[i[2]] = n;
          break;
        default: break;
      }
    }
    return glsl && boolean && real && vec3 && vec4 && first_function;
  }

  const Instruction* Def(uint32_t id, uint32_t opcode) const {
    auto it = definition.find(id);
    return it != definition.end() && Opcode(code[it->second]) == opcode ? &code[it->second]
                                                                        : nullptr;
  }

  uint32_t Constant(float value) {
    const uint32_t id = NewId();
    globals.push_back(Make(kOpConstant, {real, id, Bits(value)}));
    return id;
  }
  uint32_t Constant3(float value) {
    const uint32_t c = Constant(value), id = NewId();
    globals.push_back(Make(kOpConstantComposite, {vec3, id, c, c, c}));
    return id;
  }
  uint32_t Constant4(float rgb, float alpha) {
    const uint32_t c = Constant(rgb), a = Constant(alpha), id = NewId();
    globals.push_back(Make(kOpConstantComposite, {vec4, id, c, c, c, a}));
    return id;
  }

  std::vector<uint32_t> Write() const {
    std::vector<uint32_t> out(header, header + 5);
    for (size_t n = 0; n < code.size(); ++n) {
      if (n == first_function) {
        for (const Instruction& g : globals) out.insert(out.end(), g.begin(), g.end());
      }
      out.insert(out.end(), code[n].begin(), code[n].end());
    }
    return out;
  }
};

// Number in "xe_texture<N>_<2d|3d|cube>_<u|s>", or -1; three_d: its dimension.
int TextureIndex(const std::string& name, bool& three_d) {
  if (name.rfind("xe_texture", 0) != 0) return -1;
  three_d = name.find("_3d_") != std::string::npos;
  return std::atoi(name.c_str() + 10);
}

// Scales the colour a grading shader looked up into its LUT's range. Returns
// the Private variable with the factor to undo at the output, or 0.
uint32_t PatchGradingInput(Module& m, std::vector<std::pair<size_t, std::vector<Instruction>>>& insert) {
  std::set<int> luts;
  for (const auto& [id, name] : m.names) {
    bool three_d = false;
    const int index = TextureIndex(name, three_d);
    if (index >= 0 && three_d) luts.insert(index);
  }
  if (luts.empty()) return 0;
  std::unordered_map<uint32_t, uint32_t> image_variable;  // loaded or combined image -> variable
  size_t scene_sample = 0, lut_sample = 0;
  for (size_t n = m.first_function; n < m.code.size() && !lut_sample; ++n) {
    const Instruction& i = m.code[n];
    if (Opcode(i) == kOpLoad && m.names.count(i[3])) image_variable[i[2]] = i[3];
    if (Opcode(i) == kOpSampledImage && image_variable.count(i[3])) {
      image_variable[i[2]] = image_variable[i[3]];
    }
    if (Opcode(i) != kOpImageSampleImplicitLod && Opcode(i) != kOpImageSampleExplicitLod) continue;
    auto it = image_variable.find(i[3]);
    if (it == image_variable.end()) continue;
    bool three_d = false;
    const int index = TextureIndex(m.names[it->second], three_d);
    if (index < 0) continue;
    if (luts.count(index)) {
      lut_sample = n;
    } else {
      scene_sample = n;
    }
  }
  if (!scene_sample || !lut_sample) return 0;
  // The fetch result's register.
  size_t store = 0;
  for (size_t n = scene_sample; n < lut_sample && !store; ++n) {
    if (Opcode(m.code[n]) != kOpStore) continue;
    const Instruction* chain = m.Def(m.code[n][1], kOpAccessChain);
    if (chain && m.names[(*chain)[3]] == "xe_var_registers") store = n;
  }
  if (!store) return 0;

  const uint32_t one = m.Constant(1.0f);
  const uint32_t pointer = m.NewId(), range = m.NewId();
  constexpr uint32_t kPrivate = 6;
  m.globals.push_back(Make(kOpTypePointer, {pointer, kPrivate, m.real}));
  m.globals.push_back(Make(kOpVariable, {pointer, range, kPrivate, one}));
  const uint32_t value = m.code[store][2];
  uint32_t c[4], d[3];
  std::vector<Instruction> code;
  for (uint32_t i = 0; i < 4; ++i) {
    c[i] = m.NewId();
    code.push_back(Make(kOpCompositeExtract, {m.real, c[i], value, i}));
  }
  const uint32_t a = m.NewId(), b = m.NewId(), k = m.NewId(), scaled = m.NewId();
  code.push_back(Make(kOpExtInst, {m.real, a, m.glsl, kNMax, c[0], c[1]}));
  code.push_back(Make(kOpExtInst, {m.real, b, m.glsl, kNMax, a, c[2]}));
  code.push_back(Make(kOpExtInst, {m.real, k, m.glsl, kNMax, b, one}));
  code.push_back(Make(kOpStore, {range, k}));
  for (uint32_t i = 0; i < 3; ++i) {
    d[i] = m.NewId();
    code.push_back(Make(kOpFDiv, {m.real, d[i], c[i], k}));
  }
  code.push_back(Make(kOpCompositeConstruct, {m.vec4, scaled, d[0], d[1], d[2], c[3]}));
  insert.emplace_back(store, std::move(code));
  m.code[store][2] = scaled;
  return range;
}

// The final write of the clamped colour: lifts or extends the clamp.
void PatchOutputClamp(Module& m, uint32_t output,
                      std::vector<std::pair<size_t, std::vector<Instruction>>>& replace) {
  uint32_t square_roots = 0;
  std::set<uint32_t> written;  // values stored to the output, through one shuffle
  for (const Instruction& i : m.code) {
    if (Opcode(i) == kOpExtInst && i[4] == kSqrt) ++square_roots;
    if (Opcode(i) != kOpStore || i[1] != output) continue;
    written.insert(i[2]);
    if (const Instruction* shuffle = m.Def(i[2], kOpVectorShuffle)) written.insert((*shuffle)[4]);
  }
  for (size_t n = m.first_function; n < m.code.size(); ++n) {
    Instruction& i = m.code[n];
    if (Opcode(i) != kOpExtInst || i[4] != kNClamp || !written.count(i[2])) continue;
    if (i[1] != m.vec3 && i[1] != m.vec4) continue;
    const uint32_t type = i[1], result = i[2], value = i[5], zero = i[6];
    // mad: FAdd(Select(is zero, 0, FMul(root, scale)), polynomial).
    const Instruction* sum = m.Def(value, kOpFAdd);
    const Instruction* product = nullptr;
    if (sum) {
      const Instruction* select = m.Def((*sum)[3], kOpSelect);
      product = m.Def(select ? (*select)[5] : (*sum)[3], kOpFMul);
    }
    if (type == m.vec3 && square_roots >= 3 && product) {
      if (!m.bvec3) {
        m.bvec3 = m.NewId();
        m.globals.push_back(Make(kOpTypeVector, {m.bvec3, m.boolean, 3}));
      }
      const uint32_t root = (*product)[3];
      const uint32_t one = m.Constant3(1.0f), limit = m.Constant3(64.0f);
      const uint32_t power = m.Constant3(2.0f / 2.2f);
      const uint32_t curve = m.NewId(), base = m.NewId(), above = m.NewId(), bright = m.NewId();
      std::vector<Instruction> code;
      code.push_back(i);
      code.back()[2] = curve;
      code.push_back(Make(kOpExtInst, {m.vec3, base, m.glsl, kNClamp, root, one, limit}));
      code.push_back(Make(kOpExtInst, {m.vec3, above, m.glsl, kPow, base, power}));
      code.push_back(Make(kOpFOrdGreaterThan, {m.bvec3, bright, root, one}));
      code.push_back(Make(kOpSelect, {m.vec3, result, bright, above, curve}));
      replace.emplace_back(n, std::move(code));
    } else {
      replace.emplace_back(
          n, std::vector<Instruction>{
                 Make(kOpExtInst, {type, result, m.glsl, kNMax, value, zero})});
    }
  }
}

}  // namespace

bool PatchShaderForHdr(std::vector<uint32_t>& spirv) {
  Module m;
  if (!m.Parse(spirv)) return false;
  uint32_t output = 0;
  for (const auto& [id, name] : m.names) {
    if (name == "xe_out_fragment_data_0") output = id;
  }
  size_t final_store = 0;
  for (size_t n = m.first_function; output && n < m.code.size(); ++n) {
    if (Opcode(m.code[n]) == kOpStore && m.code[n][1] == output) final_store = n;
  }
  if (!final_store) return false;

  std::vector<std::pair<size_t, std::vector<Instruction>>> insert, replace;
  const uint32_t range = PatchGradingInput(m, insert);
  PatchOutputClamp(m, output, replace);

  std::vector<Instruction> last;
  uint32_t value = m.code[final_store][2];
  if (range) {
    const uint32_t k = m.NewId(), one = m.Constant(1.0f), scale = m.NewId(), product = m.NewId();
    last.push_back(Make(kOpLoad, {m.real, k, range}));
    last.push_back(Make(kOpCompositeConstruct, {m.vec4, scale, k, k, k, one}));
    last.push_back(Make(kOpFMul, {m.vec4, product, value, scale}));
    value = product;
  }
  const uint32_t clamped = m.NewId();
  const uint32_t low = m.Constant4(0.0f, 0.0f), high = m.Constant4(kMaxEncoded, 1.0f);
  last.push_back(Make(kOpExtInst, {m.vec4, clamped, m.glsl, kNClamp, value, low, high}));
  m.code[final_store][2] = clamped;
  insert.emplace_back(final_store, std::move(last));

  std::unordered_map<size_t, const std::vector<Instruction>*> before, instead;
  for (const auto& [n, code] : insert) before[n] = &code;
  for (const auto& [n, code] : replace) instead[n] = &code;
  std::vector<Instruction> code;
  code.reserve(m.code.size() + 64);
  size_t first_function = 0;
  for (size_t n = 0; n < m.code.size(); ++n) {
    if (n == m.first_function) first_function = code.size();
    if (auto it = before.find(n); it != before.end()) {
      code.insert(code.end(), it->second->begin(), it->second->end());
    }
    if (auto it = instead.find(n); it != instead.end()) {
      code.insert(code.end(), it->second->begin(), it->second->end());
    } else {
      code.push_back(m.code[n]);
    }
  }
  m.code = std::move(code);
  m.first_function = first_function;
  spirv = m.Write();
  return true;
}

}  // namespace renderer
