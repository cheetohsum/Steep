// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <new>

#include "imagefloat.h"

namespace rtengine {

// Owned by one editor. The overview and crop pipelines have distinct slots.
// Timing, dimensions or a matching edit event alone cannot establish that
// white balance, denoise, local repairs and the sampled region still agree.
class PreviewColorCache
{
public:
    explicit PreviewColorCache(std::size_t budget) : budget_(budget) {}

    void clear()
    {
        original_.reset();
        converted_.reset();
        input_ = output_ = nullptr;
        valid_ = false;
    }

    // On a miss, save the unmodified input before the in-place transform.
    // The result remains unavailable until a successful conversion calls save().
    bool restoreOrPrepare(Imagefloat& image, cmsHPROFILE input, cmsHPROFILE output)
    {
        const int w = image.getWidth();
        const int h = image.getHeight();
        if (!input || !output || w <= 0 || h <= 0
            || std::size_t(w) > budget_ / (6 * sizeof(float)) / std::size_t(h)) {
            clear();
            return false;
        }

        if (original_ && (original_->getWidth() != w || original_->getHeight() != h)) {
            clear();
        }
        if (valid_ && input == input_ && output == output_ && matches(image)) {
            converted_->copyData(&image);
            return true;
        }

        valid_ = false;
        if (!original_) {
            try {
                original_ = std::make_unique<Imagefloat>(w, h);
                converted_ = std::make_unique<Imagefloat>(w, h);
            } catch (const std::bad_alloc&) {
                clear();
                return false;
            }
            if (original_->getWidth() != w || converted_->getWidth() != w
                || original_->getHeight() != h || converted_->getHeight() != h) {
                clear();
                return false;
            }
        }
        input_ = input;
        output_ = output;
        image.copyData(original_.get());
        return false;
    }

    void save(const Imagefloat& image)
    {
        if (converted_) {
            image.copyData(converted_.get());
            valid_ = true;
        }
    }

private:
    bool matches(const Imagefloat& image) const
    {
        const std::size_t bytes = std::size_t(image.getWidth()) * sizeof(float);
        for (int y = 0; y < image.getHeight(); ++y) {
            if (std::memcmp(original_->r(y), image.r(y), bytes)
                || std::memcmp(original_->g(y), image.g(y), bytes)
                || std::memcmp(original_->b(y), image.b(y), bytes)) {
                return false;
            }
        }
        return true;
    }

    const std::size_t budget_;
    std::unique_ptr<Imagefloat> original_;
    std::unique_ptr<Imagefloat> converted_;
    cmsHPROFILE input_ = nullptr;
    cmsHPROFILE output_ = nullptr;
    bool valid_ = false;
};

} // namespace rtengine
