/* -*- C++ -*-
 *
 *  This file is part of RawTherapee.
 *
 *  Ported from G'MIC by Alberto Griggio <alberto.griggio@gmail.com>
 *
 *  The original implementation in G'MIC was authored by Arto Huotari, and was
 *  released under the CeCILL free software license (see
 *  http://www.cecill.info/licences/Licence_CeCILL_V2-en.html)
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  RawTherapee is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "array2D.h"
#include "gauss.h"
#include "detailcache.h"
#include "labimage.h"
#include "improcfun.h"
#include "procparams.h"
#include "settings.h"

namespace rtengine
{

void ImProcFunctions::localContrast(LabImage *lab, float **destination, const rtengine::procparams::LocalContrastParams &localContrastParams, bool fftwlc, double scale, DetailCache* cache)
{
    if (!localContrastParams.enabled) {
        return;
    }

    const int width = lab->W;
    const int height = lab->H;
    const float a = localContrastParams.amount;
    const float dark = localContrastParams.darkness;
    const float light = localContrastParams.lightness;
    const float sigma = localContrastParams.radius / scale;
    const bool reuse = cache && !fftwlc && cache->prepare({width, height, sigma}, lab->L);
    array2D<float> buf;
    if (!reuse) {
        buf(width, height);
    }
    if (fftwlc) {
        ImProcFunctions::fftw_convol_blur2(lab->L, buf, width, height, sigma, 0, 0);
    } else if (!reuse) {
#ifdef _OPENMP
        #pragma omp parallel if(multiThread)
#endif
        gaussianBlur(lab->L, buf, width, height, sigma);
    }
    const bool capture = cache && !fftwlc && !reuse;
#ifdef _OPENMP
    #pragma omp parallel for if(multiThread)
#endif

    for (int y = 0; y < height; ++y) {
        const float* const blurred = reuse ? cache->resultRow(y) : buf[y];
        if (capture) {
            cache->captureRow(y, lab->L[y], buf[y]);
        }
        for (int x = 0; x < width; ++x) {
            float bufval = (lab->L[y][x] - blurred[x]) * a;

            if (dark != 1 || light != 1) {
                bufval *= (bufval > 0.f) ? light : dark;
            }

            destination[y][x] = LIM(lab->L[y][x] + bufval, 0.0001f, 32767.f);
        }
    }
    if (capture) {
        cache->finishCapture();
    }
}

} // namespace rtengine
