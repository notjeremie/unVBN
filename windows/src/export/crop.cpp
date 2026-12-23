#include "crop.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vbnx {
namespace {

constexpr int kGrid = 4;

int roundToGrid(int v) { return int(std::lround(double(v) / kGrid)) * kGrid; }
int snapX(int v, int w) { return v >= w ? w : std::max(0, roundToGrid(v)); }
/// Vertical block lines count from the bottom of the frame (see `isOnBlockGrid`).
int snapY(int v, int h) { return v <= 0 ? 0 : std::clamp(h - roundToGrid(h - v), 0, h); }

}  // namespace

Crop withX(Crop c, int v, int w) {
    c.x = std::clamp(v, 0, w - 1);
    c.width = std::min(c.width, w - c.x);
    return c;
}

Crop withY(Crop c, int v, int h) {
    c.y = std::clamp(v, 0, h - 1);
    c.height = std::min(c.height, h - c.y);
    return c;
}

Crop withWidth(Crop c, int v, int w) {
    c.width = std::clamp(v, 1, w - c.x);
    return c;
}

Crop withHeight(Crop c, int v, int h) {
    c.height = std::clamp(v, 1, h - c.y);
    return c;
}

Crop dragged(const Crop& c, int handle, int dx, int dy, int w, int h) {
    if (handle & kMove)
        return {std::max(0, std::min(snapX(c.x + dx, w), w - c.width)), std::max(0, std::min(snapY(c.y + dy, h), h - c.height)),
                c.width, c.height};
    int l = c.x, t = c.y, r = c.x + c.width, b = c.y + c.height;
    if (handle & kLeft) l = std::max(0, std::min(snapX(c.x + dx, w), r - std::min(kGrid, r)));
    if (handle & kRight) r = std::min(w, std::max(snapX(r + dx, w), l + std::min(kGrid, w - l)));
    if (handle & kTop) t = std::max(0, std::min(snapY(c.y + dy, h), b - std::min(kGrid, b)));
    if (handle & kBottom) b = std::min(h, std::max(snapY(b + dy, h), t + std::min(kGrid, h - t)));
    return {l, t, r - l, b - t};
}

Crop spanning(int ax, int ay, int bx, int by, int w, int h) {
    const int l = std::min(snapX(std::min(ax, bx), w), w - std::min(kGrid, w));
    const int t = std::min(snapY(std::min(ay, by), h), h - std::min(kGrid, h));
    const int r = std::min(w, std::max(snapX(std::max(ax, bx), w), l + kGrid));
    const int b = std::min(h, std::max(snapY(std::max(ay, by), h), t + kGrid));
    return {l, t, r - l, b - t};
}

std::optional<Crop> parseCrop(const std::string& s) {
    int v[4] = {};
    size_t at = 0;
    const char separators[] = {'x', '+', '+'};
    for (int i = 0; i < 4; ++i) {
        const size_t start = at;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9' && at - start < 6) v[i] = v[i] * 10 + (s[at++] - '0');
        if (at == start) return std::nullopt;
        if (i == 3) break;
        const char c = at < s.size() ? (s[at] == 'X' ? 'x' : s[at]) : '\0';
        if (c != separators[i]) return std::nullopt;
        ++at;
    }
    if (at != s.size() || v[0] == 0 || v[1] == 0) return std::nullopt;
    return Crop{v[2], v[3], v[0], v[1]};
}

std::string cropLabel(const Crop& c) {
    return std::to_string(c.width) + "\xC3\x97" + std::to_string(c.height) + " at " + std::to_string(c.x) + ", " + std::to_string(c.y);
}

vbn::Image cropImage(vbn::Image image, const Crop& c) {
    if (c.width == int(image.width) && c.height == int(image.height)) return image;
    vbn::Image out;
    out.width = uint32_t(c.width);
    out.height = uint32_t(c.height);
    const size_t row = size_t(c.width) * 4;
    out.bgra.resize(row * size_t(c.height));
    for (int y = 0; y < c.height; ++y)
        std::memcpy(&out.bgra[size_t(y) * row], &image.bgra[(size_t(c.y + y) * image.width + size_t(c.x)) * 4], row);
    return out;
}

std::vector<Crop> findRegions(const vbn::Image& image) {
    // A pixel is background when it is nearly transparent or nearly black.
    constexpr uint8_t threshold = 16;
    // Works on cells of 4x4 pixels; pictures closer than `reach` cells (about 8 pixels) are one. Specks smaller
    // than `minimum` in both directions are ignored.
    constexpr int cell = 4, reach = 2, minimum = 16;
    const int w = int(image.width), h = int(image.height);
    const int cols = (w + cell - 1) / cell, rows = (h + cell - 1) / cell;
    // Per cell, the first and last column and row of its visible pixels, two bits each, plus a "used" bit.
    std::vector<uint16_t> cells(size_t(cols) * rows, 0);
    for (int cy = 0; cy < rows; ++cy)
        for (int cx = 0; cx < cols; ++cx) {
            int x0 = cell, x1 = -1, y0 = cell, y1 = -1;
            for (int y = 0; y < std::min(cell, h - cy * cell); ++y) {
                const uint8_t* p = &image.bgra[(size_t(cy * cell + y) * w + size_t(cx * cell)) * 4];
                for (int x = 0; x < std::min(cell, w - cx * cell); ++x, p += 4)
                    if (p[3] > threshold && (p[0] > threshold || p[1] > threshold || p[2] > threshold)) {
                        x0 = std::min(x0, x); x1 = std::max(x1, x);
                        y0 = std::min(y0, y); y1 = y;
                    }
            }
            if (x1 >= 0) cells[size_t(cy) * cols + cx] = uint16_t(0x100 | x0 | x1 << 2 | y0 << 4 | y1 << 6);
        }

    std::vector<Crop> found;
    std::vector<size_t> stack;
    for (size_t start = 0; start < cells.size(); ++start) {
        if (!cells[start]) continue;
        int x0 = w, y0 = h, x1 = 0, y1 = 0;
        auto take = [&](size_t i) {  // adds a cell to the bounds and takes it off the grid
            const int c = cells[i], px = int(i % cols) * cell, py = int(i / cols) * cell;
            cells[i] = 0;
            x0 = std::min(x0, px + (c & 3)); x1 = std::max(x1, px + (c >> 2 & 3));
            y0 = std::min(y0, py + (c >> 4 & 3)); y1 = std::max(y1, py + (c >> 6 & 3));
            stack.push_back(i);
        };
        take(start);
        while (!stack.empty()) {
            const size_t i = stack.back();
            stack.pop_back();
            const int cx = int(i % cols), cy = int(i / cols);
            for (int ny = std::max(0, cy - reach); ny <= std::min(rows - 1, cy + reach); ++ny)
                for (int nx = std::max(0, cx - reach); nx <= std::min(cols - 1, cx + reach); ++nx)
                    if (cells[size_t(ny) * cols + nx]) take(size_t(ny) * cols + nx);
        }
        const Crop r{x0, y0, x1 - x0 + 1, y1 - y0 + 1};
        if (r.width >= minimum || r.height >= minimum) found.push_back(r);
    }
    std::stable_sort(found.begin(), found.end(), [](const Crop& a, const Crop& b) {
        return int64_t(a.width) * a.height > int64_t(b.width) * b.height;
    });
    std::vector<Crop> out;
    for (const Crop& r : found)
        if (std::none_of(out.begin(), out.end(), [&](const Crop& o) { return o.contains(r); })) out.push_back(r);
    return out;
}

}  // namespace vbnx
