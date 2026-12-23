// The region of the frame to export, and the search for separate pictures in a frame. Port of
// Sources/VBNExport/CropRect.swift and RegionFinder.swift. Portable.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "vbn_decode.h"

namespace vbnx {

/// Pixels from the top-left corner.
struct Crop {
    int x = 0, y = 0, width = 0, height = 0;
    bool operator==(const Crop& o) const { return x == o.x && y == o.y && width == o.width && height == o.height; }
    bool operator!=(const Crop& o) const { return !(*this == o); }

    bool fits(int w, int h) const {
        return x >= 0 && y >= 0 && width > 0 && height > 0 && x <= w - width && y <= h - height;
    }
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + width && py < y + height; }
    bool contains(const Crop& r) const {
        return r.x >= x && r.y >= y && r.x + r.width <= x + width && r.y + r.height <= y + height;
    }
    /// True when the region starts on the 4-pixel block grid of a DXT5 frame, whose blocks are stored from the
    /// bottom row up: DXV export can then keep the original blocks.
    bool isOnBlockGrid(int frameHeight) const { return x % 4 == 0 && (frameHeight - y) % 4 == 0; }
    /// True when a DXV export of this region copies the frame's blocks instead of re-encoding them.
    bool keepsBlocks(const vbn::Header& frame) const { return frame.dxt5 && isOnBlockGrid(int(frame.height)); }
};

// Editing. The results always fit a `w` x `h` frame.

/// The region with its left or top edge moved to a typed value; the size shrinks when it would leave the frame.
Crop withX(Crop c, int v, int w);
Crop withY(Crop c, int v, int h);
Crop withWidth(Crop c, int v, int w);
Crop withHeight(Crop c, int v, int h);

/// What a drag grabs: the edges it moves (combined at a corner), or the whole region.
enum Handle : int { kNone = 0, kLeft = 1, kRight = 2, kTop = 4, kBottom = 8, kMove = 16 };

/// The region after dragging `handle` by (dx, dy) pixels. Dragged edges snap to the 4-pixel block grid and to
/// the frame's edges; a move keeps the size.
Crop dragged(const Crop& c, int handle, int dx, int dy, int w, int h);
/// The region between two opposite corners, for drawing a new one.
Crop spanning(int ax, int ay, int bx, int by, int w, int h);

/// `WIDTHxHEIGHT+X+Y`, as in ImageMagick: `1920x1080+0+0`.
std::optional<Crop> parseCrop(const std::string& s);
/// "1920×1080 at 0, 0"
std::string cropLabel(const Crop& c);

/// Decodes only the region. It must lie inside the frame.
inline vbn::Image decode(const vbn::Payload& frame, const Crop& c) {
    return vbn::decode(frame, uint32_t(c.x), uint32_t(c.y), uint32_t(c.width), uint32_t(c.height));
}

/// Exact bounds of each picture surrounded by black or transparent pixels, largest first. One lying within
/// another's bounds is part of it.
std::vector<Crop> findRegions(const vbn::Image& image);

}  // namespace vbnx
