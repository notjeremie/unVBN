#include "crop_view.h"

#include <algorithm>
#include <cmath>

namespace vbnx {
namespace {

uint32_t blend(uint32_t under, uint32_t over, int percent) {
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8)
        out |= ((under >> shift & 255) * uint32_t(100 - percent) + (over >> shift & 255) * uint32_t(percent)) / 100 << shift;
    return out;
}

}  // namespace

vbn::Image resample(const vbn::Image& source, int width, int height, bool straight) {
    vbn::Image out;
    out.width = uint32_t(width);
    out.height = uint32_t(height);
    out.bgra.resize(size_t(width) * height * 4);
    const size_t sw = source.width, sh = source.height;
    std::vector<size_t> edges(size_t(width) + 1);
    for (size_t x = 0; x <= size_t(width); ++x) edges[x] = x * sw / width;
    std::vector<uint32_t> sums(size_t(width) * 4);
    for (size_t y = 0; y < size_t(height); ++y) {
        const size_t y0 = y * sh / height, y1 = std::max(y0 + 1, (y + 1) * sh / height);
        std::fill(sums.begin(), sums.end(), 0u);
        uint8_t* d = &out.bgra[y * width * 4];
        // Each source row is averaged before it is added (65025 at most), so 32 bits hold 66,000 rows.
        for (size_t sy = y0; sy < y1; ++sy) {
            const uint8_t* row = &source.bgra[sy * sw * 4];
            for (size_t x = 0; x < size_t(width); ++x) {
                const size_t x0 = edges[x], x1 = std::max(x0 + 1, edges[x + 1]);
                uint64_t c[4] = {};
                for (const uint8_t* p = row + x0 * 4; p != row + x1 * 4; p += 4) {
                    const uint32_t a = straight ? p[3] : 255;
                    c[0] += p[0] * a; c[1] += p[1] * a; c[2] += p[2] * a; c[3] += p[3] * 255u;
                }
                for (int k = 0; k < 4; ++k) sums[x * 4 + k] += uint32_t((c[k] + (x1 - x0) / 2) / (x1 - x0));
            }
        }
        const uint32_t n = uint32_t(y1 - y0) * 255;
        for (size_t i = 0; i < sums.size(); ++i) d[i] = uint8_t((sums[i] + n / 2) / n);
    }
    return out;
}

CropView::CropView(int fw, int fh, int vw, int vh)
    : frameWidth(fw), frameHeight(fh), viewWidth(std::max(1, vw)), viewHeight(std::max(1, vh)) {
    scale = std::min(double(viewWidth) / fw, double(viewHeight) / fh);
    width = std::clamp(int(std::lround(fw * scale)), 1, viewWidth);
    height = std::clamp(int(std::lround(fh * scale)), 1, viewHeight);
    left = (viewWidth - width) / 2;
    top = (viewHeight - height) / 2;
}

CropView::Box CropView::box(const Crop& c) const {
    auto px = [&](int v) { return left + std::min(width, int(std::lround(v * scale))); };
    auto py = [&](int v) { return top + std::min(height, int(std::lround(v * scale))); };
    return {px(c.x), py(c.y), px(c.x + c.width), py(c.y + c.height)};
}

int CropView::handleAt(const Crop& crop, int x, int y, int reach) const {
    const Box r = box(crop);
    if (x < r.l - reach || x >= r.r + reach || y < r.t - reach || y >= r.b + reach) return kNone;
    // On a small region the grab zones shrink, so its middle can still be moved.
    const int dx = std::min(reach, (r.r - r.l) / 4), dy = std::min(reach, (r.b - r.t) / 4);
    int h = kNone;
    if (x < r.l + dx) h |= kLeft;
    else if (x >= r.r - dx) h |= kRight;
    if (y < r.t + dy) h |= kTop;
    else if (y >= r.b - dy) h |= kBottom;
    if (h != kNone) return h;
    // Nothing to move while the region is the whole frame: a drag inside draws a new one.
    return crop == Crop{0, 0, frameWidth, frameHeight} ? kNone : kMove;
}

std::optional<Crop> CropView::regionAt(const std::vector<Crop>& regions, int x, int y) const {
    if (x < left || y < top || x >= left + width || y >= top + height) return std::nullopt;
    const int fx = int((x - left) / scale), fy = int((y - top) / scale);
    for (auto r = regions.rbegin(); r != regions.rend(); ++r)
        if (r->contains(fx, fy)) return *r;
    return std::nullopt;
}

Crop CropView::drag(const Crop& from, int handle, int x0, int y0, int x, int y) const {
    auto pixels = [&](int v) { return int(std::lround(v / scale)); };
    if (handle != kNone) return dragged(from, handle, pixels(x - x0), pixels(y - y0), frameWidth, frameHeight);
    return spanning(pixels(x0 - left), pixels(y0 - top), pixels(x - left), pixels(y - top), frameWidth, frameHeight);
}

std::vector<uint32_t> CropView::compose(const vbn::Image& picture, double unit) const {
    std::vector<uint32_t> out(size_t(width) * height);
    const vbn::Image scaled = picture.width ? resample(picture, width, height, false) : vbn::Image{};
    const uint8_t* p = scaled.width ? scaled.bgra.data() : nullptr;
    const int square = std::max(1, int(std::lround(8 * unit)));
    size_t i = 0;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const uint32_t under = (x / square + y / square) % 2 ? 82 : 102;
            uint32_t c[3] = {under, under, under};
            if (p) {
                for (int k = 0; k < 3; ++k) c[k] = std::min(255u, p[k] + (under * (255u - p[3]) + 127) / 255);
                p += 4;
            }
            out[i++] = c[2] << 16 | c[1] << 8 | c[0];
        }
    return out;
}

void CropView::draw(std::vector<uint32_t>& out, const std::vector<uint32_t>& composed, const Crop& crop,
                    const std::optional<Crop>& hovered, double unit, uint32_t surround, uint32_t accent) const {
    out.assign(size_t(viewWidth) * viewHeight, surround);
    const Box r = box(crop);
    const bool outline = hovered && *hovered != crop;
    const Box o = outline ? box(*hovered) : Box{0, 0, 0, 0};
    for (int y = top; y < top + height; ++y) {
        uint32_t* line = &out[size_t(y) * viewWidth];
        std::copy_n(&composed[size_t(y - top) * width], width, line + left);
        const bool inside = y >= r.t && y < r.b;
        for (int x = left; x < left + width; ++x) {
            if (inside && x == r.l) x = r.r;  // the region stays bright
            if (x < left + width) line[x] = blend(line[x], 0, 60);
        }
        if (y >= o.t && y < o.b)
            for (int x = o.l; x < o.r; ++x) line[x] = blend(line[x], accent, 20);
    }

    auto fill = [&](Box b, uint32_t colour) {
        for (int y = std::max(0, b.t); y < std::min(viewHeight, b.b); ++y)
            for (int x = std::max(0, b.l); x < std::min(viewWidth, b.r); ++x) out[size_t(y) * viewWidth + x] = colour;
    };
    auto frame = [&](Box b, int thickness, uint32_t colour) {
        const int t = std::min({thickness, std::max(1, b.r - b.l), std::max(1, b.b - b.t)});
        fill({b.l, b.t, b.r, b.t + t}, colour);
        fill({b.l, b.b - t, b.r, b.b}, colour);
        fill({b.l, b.t, b.l + t, b.b}, colour);
        fill({b.r - t, b.t, b.r, b.b}, colour);
    };
    const int line = std::max(1, int(std::lround(unit)));
    frame(r, line, 0xFFFFFF);
    if (outline) frame(o, 2 * line, accent);
    // Knobs at the corners and the middles of the edges, kept inside the frame.
    const int knob = std::max(5, int(std::lround(8 * unit)));
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            if (i == 1 && j == 1) continue;
            const int cx = r.l + (r.r - r.l) * i / 2, cy = r.t + (r.b - r.t) * j / 2;
            const int x = std::max(left, std::min(cx - knob / 2, left + width - knob));
            const int y = std::max(top, std::min(cy - knob / 2, top + height - knob));
            fill({x, y, x + knob, y + knob}, 0x505050);
            fill({x + line, y + line, x + knob - line, y + knob - line}, 0xFFFFFF);
        }
}

}  // namespace vbnx
