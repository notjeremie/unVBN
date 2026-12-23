// What the crop window's preview shows and what the mouse hits in it. Port of the preview in App/CropEditor.swift.
// Portable: the window itself is crop_window.cpp.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "export/crop.h"

namespace vbnx {

/// The image at `width` x `height`, averaged, with premultiplied alpha. `straight`: the source isn't
/// premultiplied yet. Enlarging repeats pixels.
vbn::Image resample(const vbn::Image& source, int width, int height, bool straight);

/// The frame fitted and centred in a view of `viewWidth` x `viewHeight` screen pixels.
struct CropView {
    int frameWidth = 1, frameHeight = 1, viewWidth = 1, viewHeight = 1;
    double scale = 1;  // screen pixels per frame pixel
    int left = 0, top = 0, width = 1, height = 1;  // of the frame, in the view

    CropView() = default;
    CropView(int frameWidth, int frameHeight, int viewWidth, int viewHeight);

    /// What a press at (x, y) grabs, within `reach` screen pixels; kNone outside the region.
    int handleAt(const Crop& crop, int x, int y, int reach) const;
    /// The smallest of `regions` (largest first) around (x, y).
    std::optional<Crop> regionAt(const std::vector<Crop>& regions, int x, int y) const;
    /// The region after a drag that began at (x0, y0) on `from`, grabbing `handle`.
    Crop drag(const Crop& from, int handle, int x0, int y0, int x, int y) const;

    /// Draws the view as opaque 0xRRGGBB pixels, top row first. `picture` is the frame at `width` x `height`
    /// from `resample`, or empty. `unit`: screen pixels per 1/96 inch. Colours are 0xRRGGBB.
    void draw(std::vector<uint32_t>& out, const vbn::Image& picture, const Crop& crop, const std::optional<Crop>& hovered,
              double unit, uint32_t surround, uint32_t accent) const;

private:
    struct Box { int l, t, r, b; };
    Box box(const Crop& c) const;
};

}  // namespace vbnx
