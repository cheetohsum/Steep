#pragma once
#include <functional>
#include <vector>

namespace rtengine {
class Imagefloat;
struct PartnerDepth;
namespace procparams { struct LensBlurParams; }

bool renderLensPreview(const Imagefloat* src, Imagefloat* dst, const procparams::LensBlurParams& params,
                       double exposure, int fw, int fh, int x, int y, double scale, const PartnerDepth* depth,
                       bool& provisional, const std::function<bool()>& superseded,
                       std::vector<float>* field = nullptr);
}
