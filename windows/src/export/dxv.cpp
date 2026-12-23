#include "dxv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

namespace vbnx::dxv {
namespace {

int padded(int v) { return (v + 15) & ~15; }

uint64_t readU64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

uint8_t premultiply(int v, int a) { return uint8_t((v * a + 127) / 255); }

// MARK: block encoder, for blocks that can't be copied

struct Vec {
    float x = 0, y = 0, z = 0;
    Vec operator+(Vec o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec operator-(Vec o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec operator*(float k) const { return {x * k, y * k, z * k}; }
    float dot(Vec o) const { return x * o.x + y * o.y + z * o.z; }
};

struct Rgb { int r, g, b; };

/// The four colours of a block with these RGB565 endpoints.
std::array<Rgb, 4> palette(uint16_t c0, uint16_t c1) {
    auto expand = [](int c) {
        const int r = c >> 11, g = c >> 5 & 63, b = c & 31;
        return Rgb{r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2};
    };
    const Rgb a = expand(c0), b = expand(c1);
    return {a, b, Rgb{(2 * a.r + b.r) / 3, (2 * a.g + b.g) / 3, (2 * a.b + b.b) / 3},
            Rgb{(a.r + 2 * b.r) / 3, (a.g + 2 * b.g) / 3, (a.b + 2 * b.b) / 3}};
}

/// For each 8-bit value, the 5- or 6-bit endpoints whose 2/3 + 1/3 mix comes closest: flat areas keep their
/// colour to about one level instead of the four of plain RGB565.
struct SolidTable {
    uint16_t a[256], b[256];
    explicit SolidTable(int bits) {
        const int n = 1 << bits;
        auto expand = [bits](int v) { return v << (8 - bits) | v >> (2 * bits - 8); };
        for (int target = 0; target < 256; ++target) {
            int score = std::numeric_limits<int>::max();
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    // Among equal results, prefer close endpoints.
                    const int s = std::abs((2 * expand(i) + expand(j)) / 3 - target) * 1000 + std::abs(i - j);
                    if (s < score) { score = s; a[target] = uint16_t(i); b[target] = uint16_t(j); }
                }
        }
    }
};

void writeColour(uint16_t c0, uint16_t c1, uint32_t indices, uint8_t* d) {
    if (c0 < c1) { std::swap(c0, c1); indices ^= 0x55555555u; }
    else if (c0 == c1) indices = 0;
    d[0] = uint8_t(c0); d[1] = uint8_t(c0 >> 8); d[2] = uint8_t(c1); d[3] = uint8_t(c1 >> 8);
    for (int i = 0; i < 4; ++i) d[4 + i] = uint8_t(indices >> (8 * i));
}

uint16_t quantize(Vec v) {
    auto q = [](float c, float n) { return uint16_t(std::clamp(c, 0.0f, 255.0f) * n / 255 + 0.5f); };
    return uint16_t(q(v.x, 31) << 11 | q(v.y, 63) << 5 | q(v.z, 31));
}

struct Fit { uint16_t c0, c1; uint32_t indices; float error; };

Fit fit(const Vec (&p)[16], uint16_t c0, uint16_t c1) {
    const auto colours = palette(c0, c1);
    Fit f{c0, c1, 0, 0};
    for (int i = 0; i < 16; ++i) {
        float best = std::numeric_limits<float>::infinity();
        uint32_t index = 0;
        for (uint32_t k = 0; k < 4; ++k) {
            const Vec e = p[i] - Vec{float(colours[k].r), float(colours[k].g), float(colours[k].b)};
            if (e.dot(e) < best) { best = e.dot(e); index = k; }
        }
        f.indices |= index << (2 * i);
        f.error += best;
    }
    return f;
}

/// 16 RGBA pixels (alpha ignored). Endpoint 0 >= endpoint 1, so DXT1 and DXT5 read the block alike.
void encodeColour(const uint8_t* px, uint8_t* d) {
    Vec p[16], mean;
    bool solid = true;
    for (int i = 0; i < 16; ++i) {
        p[i] = {float(px[i * 4]), float(px[i * 4 + 1]), float(px[i * 4 + 2])};
        mean = mean + p[i];
        solid = solid && std::memcmp(px + i * 4, px, 3) == 0;
    }
    if (solid) {
        static const SolidTable five(5), six(6);
        const int r = px[0], g = px[1], b = px[2];
        return writeColour(uint16_t(five.a[r] << 11 | six.a[g] << 5 | five.a[b]),
                           uint16_t(five.b[r] << 11 | six.b[g] << 5 | five.b[b]), 0xAAAAAAAAu, d);
    }

    // Endpoints: the extremes along the principal axis, then one least-squares refinement.
    mean = mean * (1.0f / 16);
    Vec cov[3];
    for (const Vec& v : p) {
        const Vec e = v - mean;
        cov[0] = cov[0] + e * e.x; cov[1] = cov[1] + e * e.y; cov[2] = cov[2] + e * e.z;
    }
    Vec axis{cov[0].x, cov[1].y, cov[2].z};
    for (const Vec& c : cov)
        if (c.dot(c) > axis.dot(axis)) axis = c;
    for (int k = 0; k < 6; ++k) {
        const Vec next{cov[0].dot(axis), cov[1].dot(axis), cov[2].dot(axis)};
        const float m = std::max({std::fabs(next.x), std::fabs(next.y), std::fabs(next.z)});
        if (m > 0) axis = next * (1 / m);
    }
    axis = axis * (1 / std::sqrt(axis.dot(axis)));
    float lo = std::numeric_limits<float>::infinity(), hi = -lo;
    for (const Vec& v : p) {
        const float t = (v - mean).dot(axis);
        lo = std::min(lo, t); hi = std::max(hi, t);
    }
    Fit best = fit(p, quantize(mean + axis * hi), quantize(mean + axis * lo));

    // Solve for the endpoints that best explain the chosen indices.
    const float weights[] = {1, 0, 2.0f / 3, 1.0f / 3};
    float aa = 0, ab = 0, bb = 0;
    Vec ax, bx;
    for (int i = 0; i < 16; ++i) {
        const float a = weights[best.indices >> (2 * i) & 3], b = 1 - a;
        aa += a * a; ab += a * b; bb += b * b;
        ax = ax + p[i] * a; bx = bx + p[i] * b;
    }
    const float det = aa * bb - ab * ab;
    if (std::fabs(det) > 1e-4f) {
        const Fit refined = fit(p, quantize((ax * bb - bx * ab) * (1 / det)), quantize((bx * aa - ax * ab) * (1 / det)));
        if (refined.error < best.error) best = refined;
    }
    writeColour(best.c0, best.c1, best.indices, d);
}

/// Eight alpha levels between the block's extremes.
void encodeAlpha(const uint8_t* px, uint8_t* d) {
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) { lo = std::min<int>(lo, px[i * 4 + 3]); hi = std::max<int>(hi, px[i * 4 + 3]); }
    d[0] = uint8_t(hi); d[1] = uint8_t(lo);
    uint64_t bits = 0;
    if (hi > lo)
        for (int i = 0; i < 16; ++i) {
            // Level 0 (hi) ... 7 (lo); index 0 is hi, 1 is lo, 2...7 the levels between.
            const int level = ((hi - px[i * 4 + 3]) * 14 + (hi - lo)) / (2 * (hi - lo));
            bits |= uint64_t(level == 0 ? 0 : level == 7 ? 1 : level + 1) << (3 * i);
        }
    for (int i = 0; i < 6; ++i) d[2 + i] = uint8_t(bits >> (8 * i));
}

// MARK: BC3 pieces

/// The usual fully opaque alpha block: every index 0, endpoint 0 = 255.
bool isSolid(const uint8_t* s) { return s[0] == 255 && !(s[2] | s[3] | s[4] | s[5] | s[6] | s[7]); }

void decodeAlpha(const uint8_t* s, uint8_t* out) {
    const int a = s[0], b = s[1];
    uint64_t bits = readU64(s) >> 16;
    for (int i = 0; i < 16; ++i, bits >>= 3) {
        const int k = int(bits & 7);
        out[i] = uint8_t(k == 0 ? a : k == 1 ? b
                         : a > b     ? ((8 - k) * a + (k - 1) * b) / 7
                         : k == 6    ? 0
                         : k == 7    ? 255
                                     : ((6 - k) * a + (k - 1) * b) / 5);
    }
}

/// Copies an alpha block with its four rows reversed.
void flipAlpha(const uint8_t* s, uint8_t* d) {
    d[0] = s[0]; d[1] = s[1];
    const uint64_t bits = readU64(s) >> 16;
    uint64_t flipped = 0;
    for (int r = 0; r < 4; ++r) flipped |= (bits >> (12 * r) & 0xFFF) << (12 * (3 - r));
    for (int i = 0; i < 6; ++i) d[2 + i] = uint8_t(flipped >> (8 * i));
}

/// Copies a colour block with its rows reversed. BC3 colours always have four levels; DXT1 reads the block so
/// only when endpoint 0 > endpoint 1, which writeColour ensures.
void copyColour(const uint8_t* s, uint8_t* d) {
    writeColour(uint16_t(s[0] | s[1] << 8), uint16_t(s[2] | s[3] << 8),
                uint32_t(s[7]) | uint32_t(s[6]) << 8 | uint32_t(s[5]) << 16 | uint32_t(s[4]) << 24, d);
}

void copyBlocks(const vbn::Payload& frame, const Crop& crop, bool alpha, int cols, int rows, int stride, Bytes& tex) {
    const size_t blocksPerRow = (size_t(frame.header.width) + 3) / 4;
    const int topRow = (int(frame.header.height) - crop.y) / 4 - 1;  // stored bottom-up
    const uint8_t* pixels = frame.pixels();
    uint8_t a[16], px[64];
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const uint8_t* s = pixels + (size_t(topRow - y) * blocksPerRow + size_t(crop.x / 4 + x)) * 16;
            uint8_t* d = &tex[(size_t(y) * stride + x) * (alpha ? 16 : 8)];
            const bool solid = isSolid(s);
            if (alpha && !solid) decodeAlpha(s, a);
            if (!alpha) {
                copyColour(s + 8, d);
            } else if (solid || std::all_of(a, a + 16, [](uint8_t v) { return v == 255; })) {
                d[0] = d[1] = 255;
                copyColour(s + 8, d + 8);
            } else if (std::any_of(a, a + 16, [](uint8_t v) { return v != 0; })) {
                flipAlpha(s, d);
                const auto colours = palette(uint16_t(s[8] | s[9] << 8), uint16_t(s[10] | s[11] << 8));
                for (int i = 0; i < 16; ++i) {
                    const Rgb& c = colours[s[12 + i / 4] >> (2 * (i % 4)) & 3];
                    uint8_t* o = px + ((3 - i / 4) * 4 + i % 4) * 4;
                    o[0] = premultiply(c.r, a[i]); o[1] = premultiply(c.g, a[i]); o[2] = premultiply(c.b, a[i]); o[3] = a[i];
                }
                encodeColour(px, d + 8);
            }  // fully transparent: all zeros
        }
}

void encodeBlocks(const vbn::Image& image, bool alpha, int cols, int rows, int stride, Bytes& tex) {
    uint8_t px[64];
    const int w = int(image.width), h = int(image.height);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            for (int i = 0; i < 16; ++i) {
                const int sx = std::min(x * 4 + i % 4, w - 1), sy = std::min(y * 4 + i / 4, h - 1);
                const uint8_t* s = &image.bgra[(size_t(sy) * w + sx) * 4];
                for (int c = 0; c < 3; ++c) px[i * 4 + c] = premultiply(s[2 - c], s[3]);
                px[i * 4 + 3] = s[3];
            }
            uint8_t* d = &tex[(size_t(y) * stride + x) * (alpha ? 16 : 8)];
            if (alpha) encodeAlpha(px, d);
            encodeColour(px, alpha ? d + 8 : d);
        }
}

// MARK: packing

/// Output of the DXV packer: 2-bit operations, sixteen to a little-endian 32-bit word that sits in the stream
/// where its first operation is read; each operation's arguments follow in line.
class Stream {
public:
    Bytes out;
    explicit Stream(size_t capacity) { out.reserve(capacity); }
    void op(int v) {
        if (used_ == 16) { word_ = out.size(); out.insert(out.end(), 4, uint8_t(0)); used_ = 0; }
        out[word_ + size_t(used_ / 4)] |= uint8_t(v << (2 * (used_ % 4)));
        ++used_;
    }
    void u8(size_t v) { out.push_back(uint8_t(v)); }
    void u16(size_t v) { u8(v); u8(v >> 8); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i))); }
    void u64(uint64_t v) { u32(uint32_t(v)); u32(uint32_t(v >> 32)); }
    /// A byte, continued by 16-bit words while they are 0xFFFF.
    void count(size_t v) {
        if (v < 255) return u8(v);
        u8(255);
        for (v -= 255; v >= 0xFFFF; v -= 0xFFFF) u16(0xFFFF);
        u16(v);
    }
    /// Operation 1-3: repeat the element `distance` blocks back. False when it is out of reach.
    bool back(size_t distance) {
        if (distance == 1) op(1);
        else if (distance >= 2 && distance <= 257) { op(2); u8(distance - 2); }
        else if (distance >= 258 && distance <= 0x102 + 0xFFFF) { op(3); u16(distance - 0x102); }
        else return false;
        return true;
    }

private:
    size_t word_ = 0;
    int used_ = 16;
};

/// Last block index at which a value was seen (one candidate per hash slot).
class LastSeen {
public:
    /// Blocks between `index` and the last block holding `v`; 0 when unknown.
    size_t distance(uint64_t v, size_t index) const {
        const Slot& s = slots_[slot(v)];
        return s.index >= 0 && s.value == v ? index - size_t(s.index) : 0;
    }
    void note(uint64_t v, size_t index) { slots_[slot(v)] = {v, int64_t(index)}; }

private:
    struct Slot { uint64_t value = 0; int64_t index = -1; };
    static size_t slot(uint64_t v) { return size_t((v * 0x9E3779B97F4A7C15ull) >> 48); }
    std::vector<Slot> slots_ = std::vector<Slot>(1 << 16);
};

/// Colour blocks: repeat a whole earlier block, or its endpoints and indices separately, or store them.
class ColourPacker {
public:
    void note(uint64_t v, size_t i) { pairs_.note(v, i); endpoints_.note(uint32_t(v), i); indices_.note(v >> 32, i); }
    void pack(uint64_t v, size_t i, Stream& w) const {
        if (w.back(pairs_.distance(v, i))) return;
        w.op(0);
        if (!w.back(endpoints_.distance(uint32_t(v), i))) { w.op(0); w.u32(uint32_t(v)); }
        if (!w.back(indices_.distance(v >> 32, i))) { w.op(0); w.u32(uint32_t(v >> 32)); }
    }

private:
    LastSeen pairs_, endpoints_, indices_;
};

}  // namespace

Bytes packDXT1(const Bytes& tex) {
    Stream w(tex.size());
    ColourPacker colours;
    for (size_t i = 0; i < tex.size() / 8; ++i) {
        const uint64_t v = readU64(&tex[i * 8]);
        if (i == 0) w.u64(v);
        else colours.pack(v, i, w);
        colours.note(v, i);
    }
    return std::move(w.out);
}

/// Each block is an alpha operation (0: repeat the previous block n times, 1: previous alpha, also for the next
/// n blocks, 2: an earlier alpha, 3: stored) then, except after 0, its colours as in DXT1.
Bytes packDXT5(const Bytes& tex) {
    const size_t n = tex.size() / 16;
    Stream w(tex.size());
    ColourPacker colours;
    LastSeen alphas;
    auto alphaAt = [&](size_t i) { return readU64(&tex[i * 16]); };
    auto colourAt = [&](size_t i) { return readU64(&tex[i * 16 + 8]); };
    auto repeats = [&](size_t i) { return i < n && std::memcmp(&tex[i * 16], &tex[(i - 1) * 16], 16) == 0; };
    auto note = [&](size_t i) { alphas.note(alphaAt(i), i); colours.note(colourAt(i), i); };
    w.u64(alphaAt(0)); w.u64(colourAt(0));
    note(0);
    size_t run = 0;
    for (size_t i = 1; i < n;) {
        if (run > 0) {
            --run;
        } else {
            size_t same = 0;
            while (repeats(i + same)) ++same;
            if (same > 0) {
                w.op(0); w.count(same - 1);
                i += same;
                note(i - 1);
                continue;
            }
            const uint64_t a = alphaAt(i);
            const size_t d = alphas.distance(a, i);
            if (a == alphaAt(i - 1)) {
                // Hold the alpha until it changes, or until enough identical blocks make operation 0 cheaper.
                while (i + run + 1 < n && alphaAt(i + run + 1) == a &&
                       !(repeats(i + run + 1) && repeats(i + run + 2) && repeats(i + run + 3) && repeats(i + run + 4)))
                    ++run;
                w.op(1); w.count(run);
            } else if (d >= 2 && d <= 0x10001) {
                w.op(2); w.u16(d - 2);
            } else {
                w.op(3); w.u64(a);
            }
        }
        colours.pack(colourAt(i), i, w);
        note(i);
        ++i;
    }
    return std::move(w.out);
}

Bytes texture(const vbn::Payload& frame, const Crop& crop, bool alpha) {
    const int cols = (crop.width + 3) / 4, rows = (crop.height + 3) / 4;
    const int tw = padded(crop.width) / 4, th = padded(crop.height) / 4;
    const size_t size = alpha ? 16 : 8, row = size_t(tw) * size;
    Bytes tex(row * size_t(th), 0);
    if (crop.keepsBlocks(frame.header)) {
        copyBlocks(frame, crop, alpha, cols, rows, tw, tex);
    } else {
        encodeBlocks(decode(frame, crop), alpha, cols, rows, tw, tex);
    }
    for (int y = 0; y < rows; ++y)
        for (int x = cols; x < tw; ++x) std::memcpy(&tex[size_t(y) * row + size_t(x) * size], &tex[size_t(y) * row + size_t(cols - 1) * size], size);
    for (int y = rows; y < th; ++y) std::memcpy(&tex[size_t(y) * row], &tex[size_t(rows - 1) * row], row);
    return tex;
}

bool isOpaque(const vbn::Payload& frame, const Crop& crop) {
    const uint8_t* pixels = frame.pixels();
    const int width = int(frame.header.width), x0 = crop.x, x1 = crop.x + crop.width;
    const int y1 = int(frame.header.height) - crop.y, y0 = y1 - crop.height;  // stored bottom-up
    if (!frame.header.dxt5) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                if (pixels[(size_t(y) * width + x) * 4 + 3] != 255) return false;
        return true;
    }
    const int blocksPerRow = (width + 3) / 4;
    uint8_t a[16];
    for (int by = y0 / 4; by < (y1 + 3) / 4; ++by)
        for (int bx = x0 / 4; bx < (x1 + 3) / 4; ++bx) {
            const uint8_t* s = pixels + (size_t(by) * blocksPerRow + bx) * 16;
            if (isSolid(s)) continue;
            decodeAlpha(s, a);
            for (int i = 0; i < 16; ++i) {
                const int x = bx * 4 + i % 4, y = by * 4 + i / 4;
                if (a[i] != 255 && x >= x0 && x < x1 && y >= y0 && y < y1) return false;
            }
        }
    return true;
}

Bytes packet(const vbn::Payload& frame, const Crop& crop, bool alpha) {
    if (!alpha && !isOpaque(frame, crop)) throw NeedsAlpha{};
    const Bytes tex = texture(frame, crop, alpha);
    const Bytes packed = alpha ? packDXT5(tex) : packDXT1(tex);
    const bool raw = packed.size() >= tex.size();
    const Bytes& body = raw ? tex : packed;
    // Little-endian 'DXT5' / 'DXT1', version 3.0, stored flag, size.
    Bytes out;
    out.reserve(12 + body.size());
    out.assign({uint8_t(alpha ? '5' : '1'), 'T', 'X', 'D', 4, 0, uint8_t(raw ? 1 : 0), 0});
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t(body.size() >> (8 * i)));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// MARK: QuickTime

namespace {

/// Big-endian fields.
struct Atom : Bytes {
    Atom& number(uint64_t v, int bytes) {
        for (int i = bytes - 1; i >= 0; --i) push_back(uint8_t(v >> (8 * i)));
        return *this;
    }
    Atom& u16(uint32_t v) { return number(v, 2); }
    Atom& u32(uint32_t v) { return number(v, 4); }
    Atom& u64(uint64_t v) { return number(v, 8); }
    Atom& text(const std::string& s) { insert(end(), s.begin(), s.end()); return *this; }
    Atom& zeros(size_t n) { insert(end(), n, uint8_t(0)); return *this; }
    /// Length-prefixed string, padded to `field` bytes when given.
    Atom& pascal(const std::string& s, size_t field = 0) {
        push_back(uint8_t(s.size()));
        text(s);
        return zeros(field > s.size() + 1 ? field - 1 - s.size() : 0);
    }
    Atom& matrix() {
        for (uint32_t v : {0x10000u, 0u, 0u, 0u, 0x10000u, 0u, 0u, 0u, 0x40000000u}) u32(v);
        return *this;
    }
    /// Adds a child atom: size, type, contents.
    Atom& atom(const char* type, const Atom& body) {
        u32(uint32_t(body.size() + 8)).text(type);
        insert(end(), body.begin(), body.end());
        return *this;
    }
};

Atom handler(const char* type, const char* subtype, const char* name) {
    return Atom().u32(0).text(type).text(subtype).zeros(12).pascal(name);
}

constexpr uint64_t kMdatSizeOffset = 28;

}  // namespace

MovieWriter::MovieWriter(const fs::path& output, double fps, int width, int height, bool alpha)
    : output_(output), file_(output, std::ios::binary | std::ios::trunc), width_(width), height_(height), alpha_(alpha),
      timescale_(uint32_t(std::lround(fps * 1000))) {
    if (!file_) throw Error(Error::Kind::ioFailed, "Cannot write " + utf8(output) + ".");
    Atom head;
    head.atom("ftyp", Atom().text("qt  ").u32(0x200).text("qt  "));
    // 64-bit size, filled in by `finish`: a video wall easily passes 4 GB.
    head.u32(1).text("mdat").u64(0);
    write(head);
}

void MovieWriter::write(const Bytes& data) {
    if (!file_.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size())))
        throw Error(Error::Kind::ioFailed, "Cannot write " + utf8(output_) + " (is the disk full?).");
    position_ += data.size();
}

void MovieWriter::append(const Bytes& packet) {
    offsets_.push_back(position_);
    sizes_.push_back(uint32_t(packet.size()));
    write(packet);
}

void MovieWriter::finish() {
    const uint64_t mdatSize = position_ - (kMdatSizeOffset - 8);
    write(moov());
    file_.seekp(std::streamoff(kMdatSizeOffset));
    write(Atom().u64(mdatSize));
    file_.close();
    if (!file_) throw Error(Error::Kind::ioFailed, "Cannot write " + utf8(output_) + " (is the disk full?).");
}

void MovieWriter::abort() noexcept {
    file_.close();
    std::error_code ec;
    fs::remove(output_, ec);
}

Bytes MovieWriter::moov() const {
    const uint32_t count = uint32_t(sizes_.size()), duration = count * 1000;
    Atom sizes, offsets;
    sizes.zeros(8).u32(count);
    for (uint32_t v : sizes_) sizes.u32(v);
    offsets.u32(0).u32(count);
    for (uint64_t v : offsets_) offsets.u64(v);

    Atom description;
    description.zeros(6).u16(1)                                 // data reference
        .zeros(8).u32(0x200).u32(0x200)                         // version, vendor, qualities
        .u16(uint32_t(width_)).u16(uint32_t(height_))
        .u32(0x480000).u32(0x480000).u32(0).u16(1)              // 72 dpi, one frame per sample
        .pascal("Resolume DXV 3", 32)
        .u16(alpha_ ? 32 : 24).u16(0xFFFF)                      // depth, no colour table
        .atom("pasp", Atom().u32(1).u32(1));

    Atom samples;
    samples.atom("stsd", Atom().u32(0).u32(1).atom("DXD3", description))
        .atom("stts", Atom().u32(0).u32(1).u32(count).u32(1000))
        .atom("stsc", Atom().u32(0).u32(1).u32(1).u32(1).u32(1))
        .atom("stsz", sizes)
        .atom("co64", offsets);
    Atom media;
    media.atom("vmhd", Atom().u32(1).zeros(8))
        .atom("hdlr", handler("dhlr", "url ", "DataHandler"))
        .atom("dinf", Atom().atom("dref", Atom().u32(0).u32(1).atom("url ", Atom().u32(1))))
        .atom("stbl", samples);
    Atom mdia;
    mdia.atom("mdhd", Atom().zeros(12).u32(timescale_).u32(duration).u16(0x7FFF).u16(0))
        .atom("hdlr", handler("mhlr", "vide", "VideoHandler"))
        .atom("minf", media);
    Atom track;
    track.atom("tkhd", Atom().u32(3).zeros(8).u32(1).zeros(4).u32(duration).zeros(16).matrix()
                           .u32(uint32_t(width_) << 16).u32(uint32_t(height_) << 16))
        .atom("mdia", mdia);
    Atom movie;
    movie.atom("mvhd", Atom().zeros(12).u32(timescale_).u32(duration).u32(0x10000).u16(0x100).zeros(10).matrix().zeros(24).u32(2))
        .atom("trak", track);
    return Atom().atom("moov", movie);
}

}  // namespace vbnx::dxv
