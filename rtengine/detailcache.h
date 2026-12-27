#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <new>

namespace rtengine {

// One entry owned by a single Crop. Only strength changes opt in. Compare
// actual input rows, since a mask or progressive preview can change pixels
// without changing any of the detail sliders.
class DetailCache
{
public:
    enum class Tool { None, Texture, Clarity, Sharpen };
    struct Amounts {
        double texture;
        double clarity;
        int sharpen;
    };
    struct Key {
        int width;
        int height;
        double sigma;
        int iterations = 0;
        int damping = 0;
    };

    void reset()
    {
        data_.reset();
        tool_ = Tool::None;
        tracking_ = false;
    }

    // Do not populate three caches on open, or recalculate cached data
    // while the user is moving a different slider.
    Tool track(Amounts amounts)
    {
        Tool changed = Tool::None;
        if (tracking_) {
            if (amounts.texture != last_.texture) {
                changed = Tool::Texture;
            } else if (amounts.clarity != last_.clarity) {
                changed = Tool::Clarity;
            } else if (amounts.sharpen != last_.sharpen) {
                changed = Tool::Sharpen;
            }
        }
        if (changed != Tool::None && changed != tool_) {
            data_.reset();
            tool_ = changed;
        }
        last_ = amounts;
        tracking_ = true;
        return changed;
    }

    // A miss reserves both planes for captureRow. On allocation failure
    // or oversized crops the original computation proceeds unchanged.
    bool prepare(Key key, float** input)
    {
        constexpr std::size_t maxPixels = (64u << 20) / (2 * sizeof(float));
        if (key.height <= 0 || key.width <= 0 ||
            std::size_t(key.width) > maxPixels / std::size_t(key.height)) {
            data_.reset();
            return false;
        }
        const std::size_t n = std::size_t(key.width) * key.height;
        if (!data_ || key.width != key_.width || key.height != key_.height) {
            data_.reset();
            data_.reset(new (std::nothrow) float[2 * n]);
        } else if (valid_ && key.sigma == key_.sigma && key.iterations == key_.iterations && key.damping == key_.damping) {
            int y = 0;
            for (; y < key.height; ++y) {
                if (std::memcmp(input[y], data_.get() + std::size_t(y) * key.width, key.width * sizeof(float))) {
                    break;
                }
            }
            if (y == key.height) {
                return true;
            }
        }
        valid_ = false;
        key_ = key;
        return false;
    }

    // On a hit the blend reads this plane directly. No temporary copy or
    // allocation is needed, and the caller never modifies the cached pixels.
    const float* resultRow(int y) const
    {
        return data_.get() + (std::size_t(key_.height) + y) * key_.width;
    }

    void captureRow(int y, const float* input, const float* result)
    {
        if (data_) {
            float* row = data_.get() + std::size_t(y) * key_.width;
            std::memcpy(row, input, key_.width * sizeof(float));
            std::memcpy(row + std::size_t(key_.height) * key_.width, result, key_.width * sizeof(float));
        }
    }

    void finishCapture() { valid_ = bool(data_); }

private:
    bool valid_ = false;
    Tool tool_ = Tool::None;
    Amounts last_{};
    Key key_{};
    bool tracking_ = false;
    std::unique_ptr<float[]> data_;
};

} // namespace rtengine
