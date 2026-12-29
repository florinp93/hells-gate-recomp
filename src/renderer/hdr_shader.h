#pragma once

#include <cstdint>
#include <vector>

namespace renderer {

// Set in a pixel shader modification for the variant that draws into an FP16
// scene target (HDR). Not a translator bit: ShaderCache removes it first.
constexpr uint64_t kHdrPixelModification = 1ull << 63;

// Rewrites a translated pixel shader so that colors above 1 survive. The game
// lights in linear space and encodes in the last instruction of each material,
// mad_sat(sqrt(x), a, polynomial(x)), which clips everything brighter than
// white. The variant keeps that curve up to 1 and continues it with the 2.2
// power above. Colour grading reads its LUT at the colour scaled into the LUT's
// range and scales the result back. Alpha and negative colours are clamped as
// the UNORM target did. False: not recognised as a colour shader, unchanged.
bool PatchShaderForHdr(std::vector<uint32_t>& spirv);

}  // namespace renderer
