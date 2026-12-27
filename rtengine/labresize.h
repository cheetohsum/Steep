// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>

namespace rtengine
{

class LabImage;
namespace procparams { struct CropParams; }

// Both export pipelines limit enlargement to the selected crop, even
// when the resize factor came from the full image dimensions.
inline void limitExportResize(int sourceWidth, int sourceHeight,
                              int& width, int& height, double& scale)
{
    if (width > sourceWidth || height > sourceHeight) {
        width = sourceWidth;
        height = sourceHeight;
        scale = 1.0;
    }
}

// The caller supplies the validated export crop. Fast export resamples even
// at unit scale, while normal export can request just the crop for sharpening.
std::unique_ptr<LabImage> cropResizeLab(std::unique_ptr<LabImage> src,
                                        const procparams::CropParams& crop,
                                        int outWidth, int outHeight, float scale,
                                        bool resample);

}
