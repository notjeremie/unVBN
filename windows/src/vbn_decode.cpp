// Port of Sources/VBNCore (Swift) and reference/ (Python). Same integer rounding, so output is
// pixel-identical; the only difference is BGRA output order (what WIC wants) instead of RGBA.
#include "vbn_decode.h"

#include <algorithm>
#include <new>
#include <stdexcept>

namespace vbn {
namespace {

uint32_t readU32(const uint8_t* b) {
    return uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24;
}

[[noreturn]] void fail(const std::string& why) { throw std::runtime_error(why); }

struct Rgb { int r, g, b; };

Rgb c565(int c) { return {((c >> 11) & 31) * 255 / 31, ((c >> 5) & 63) * 255 / 63, (c & 31) * 255 / 31}; }

/// A region of a frame, in upright pixels.
struct Region { uint32_t x, y, width, height; };

/// The BC3 blocks of a `w` x `h` frame that cover the region -> BGRA, flipping rows from stored (bottom-up) to
/// upright on the way.
void decodeBC3(const uint8_t* data, uint32_t w, uint32_t h, const Region& r, uint8_t* out) {
    const uint32_t blocksPerRow = (w + 3) / 4;
    const uint32_t x1 = r.x + r.width, y0 = h - r.y - r.height, y1 = h - r.y;  // stored rows
    int al[8];
    Rgb cl[4];
    for (uint32_t by = y0 / 4; by < (y1 + 3) / 4; ++by) {
        for (uint32_t bx = r.x / 4; bx < (x1 + 3) / 4; ++bx) {
            const uint8_t* p = data + (size_t(by) * blocksPerRow + bx) * 16;
            const int a0 = p[0], a1 = p[1];
            uint64_t abits = 0;
            for (int i = 0; i < 6; ++i) abits |= uint64_t(p[2 + i]) << (8 * i);
            al[0] = a0; al[1] = a1;
            if (a0 > a1) {
                for (int i = 0; i < 6; ++i) al[2 + i] = ((6 - i) * a0 + (i + 1) * a1) / 7;
            } else {
                for (int i = 0; i < 4; ++i) al[2 + i] = ((4 - i) * a0 + (i + 1) * a1) / 5;
                al[6] = 0; al[7] = 255;
            }
            const Rgb r0 = c565(p[8] | p[9] << 8), r1 = c565(p[10] | p[11] << 8);
            const uint32_t bits = readU32(p + 12);
            cl[0] = r0; cl[1] = r1;
            cl[2] = {(2 * r0.r + r1.r) / 3, (2 * r0.g + r1.g) / 3, (2 * r0.b + r1.b) / 3};
            cl[3] = {(r0.r + 2 * r1.r) / 3, (r0.g + 2 * r1.g) / 3, (r0.b + 2 * r1.b) / 3};
            for (int j = 0; j < 16; ++j) {
                const uint32_t x = bx * 4 + (j & 3), y = by * 4 + (j >> 2);
                if (x < r.x || x >= x1 || y < y0 || y >= y1) continue;
                uint8_t* o = out + (size_t(y1 - 1 - y) * r.width + (x - r.x)) * 4;
                const Rgb& c = cl[(bits >> (2 * j)) & 3];
                o[0] = uint8_t(c.b); o[1] = uint8_t(c.g); o[2] = uint8_t(c.r);
                o[3] = uint8_t(al[(abits >> (3 * j)) & 7]);
            }
        }
    }
}

}  // namespace

size_t Header::pixelDataSize() const {
    if (dxt5) return size_t((width + 3) / 4) * ((height + 3) / 4) * 16;
    return size_t(width) * height * 4;
}

std::vector<uint8_t> quicklzDecompress(const uint8_t* in, size_t n, size_t maxOutput) {
    if (n < 3) fail("truncated QuickLZ header");
    const uint8_t flags = in[0];
    size_t csize, dsize, p;
    if (flags & 2) {
        if (n < 9) fail("truncated QuickLZ header");
        csize = readU32(in + 1); dsize = readU32(in + 5); p = 9;
    } else {
        csize = in[1]; dsize = in[2]; p = 3;
    }
    if (dsize > maxOutput) fail("QuickLZ block larger than the image it should hold");
    if (!(flags & 1)) {  // stored
        if (n < p + dsize) fail("truncated QuickLZ stored block");
        return std::vector<uint8_t>(in + p, in + p + dsize);
    }
    if (csize < p || n < csize) fail("truncated QuickLZ block");
    if (dsize == 0) return {};

    // The reference pads 8 zero bytes so 4-byte fetches near the end stay in range.
    std::vector<uint8_t> src(in, in + csize);
    src.resize(csize + 8, 0);
    std::vector<uint8_t> dst;
    dst.reserve(dsize);
    const size_t last = dsize - 1;
    uint32_t cword = 1;
    auto fetch32 = [&](size_t at) {
        if (at + 4 > src.size()) fail("QuickLZ stream ends early");
        return readU32(src.data() + at);
    };

    for (;;) {
        if (cword == 1) { cword = fetch32(p); p += 4; }
        const uint32_t fetch = fetch32(p);
        if (cword & 1) {
            cword >>= 1;
            size_t off, ml;
            if ((fetch & 3) == 0)        { off = (fetch & 0xff) >> 2; ml = 3; p += 1; }
            else if ((fetch & 2) == 0)   { off = (fetch & 0xffff) >> 2; ml = 3; p += 2; }
            else if ((fetch & 1) == 0)   { off = (fetch & 0xffff) >> 6; ml = ((fetch >> 2) & 15) + 3; p += 2; }
            else if ((fetch & 127) != 3) { off = (fetch >> 7) & 0x1ffff; ml = ((fetch >> 2) & 0x1f) + 2; p += 3; }
            else                         { off = fetch >> 15; ml = ((fetch >> 7) & 255) + 3; p += 4; }
            if (off < 1 || off > dst.size()) fail("QuickLZ back-reference before start of output");
            if (dst.size() + ml > dsize) fail("QuickLZ match runs past declared size");
            const size_t s = dst.size() - off;
            for (size_t i = 0; i < ml; ++i) dst.push_back(dst[s + i]);  // byte by byte: overlap is intended
        } else if (dst.size() + 10 < last) {
            if (p >= src.size()) fail("QuickLZ stream ends early");
            dst.push_back(src[p++]); cword >>= 1;
        } else {
            // Tail rule: the last bytes are always literals; control words are skipped.
            while (dst.size() <= last) {
                if (cword == 1) { p += 4; cword = 1u << 31; }
                if (p >= src.size()) fail("QuickLZ stream ends early");
                dst.push_back(src[p++]); cword >>= 1;
            }
            return dst;
        }
    }
}

bool parseHeader(const uint8_t* b, size_t size, Header& h, std::string& error) {
    if (size < 4) { error = "file too short"; return false; }
    if (readU32(b) != kMagic) { error = "not a Vizrt .vbn file"; return false; }
    if (size < kHeaderSize) { error = "truncated header"; return false; }
    if (readU32(b + 0x04) != 3) { error = "unsupported .vbn version"; return false; }
    const uint32_t w = readU32(b + 0x0C), hh = readU32(b + 0x10), channels = readU32(b + 0x14);
    if (w == 0 || hh == 0 || w > kMaxDimension || hh > kMaxDimension || channels != 4) {
        error = "invalid dimensions"; return false;
    }
    const uint32_t format = readU32(b + 0x18);
    if ((format & ~0x1FFu) != 0 || ((format & 0xFF) != 0 && (format & 0xFF) != 3)) {
        error = "unknown pixel format"; return false;
    }
    h.width = w; h.height = hh;
    h.dxt5 = (format & 0xFF) == 3;
    h.compressed = (format & 0x100) != 0;
    h.payloadSize = readU32(b + 0x24);
    return true;
}

namespace {

/// The stored pixels of a .vbn file: a pointer into `data`, or into `unpacked` when they were compressed.
/// Null on failure, with `error` set. May throw.
const uint8_t* findPixels(const uint8_t* data, size_t size, Header& h, std::vector<uint8_t>& unpacked, std::string& error) {
    if (!parseHeader(data, size, h, error)) return nullptr;
    if (size - kHeaderSize < h.payloadSize) { error = "truncated payload"; return nullptr; }
    const uint8_t* pixels = data + kHeaderSize;
    const size_t need = h.pixelDataSize();
    size_t available = h.payloadSize;
    if (h.compressed) {
        unpacked = quicklzDecompress(pixels, h.payloadSize, need);
        pixels = unpacked.data();
        available = unpacked.size();
    }
    if (available < need) { error = "truncated pixel data"; return nullptr; }
    return pixels;
}

void decodePixels(const Header& h, const uint8_t* pixels, const Region& r, Image& image) {
    // Rows are stored bottom-up (OpenGL): both paths write them straight into upright order.
    const size_t row = size_t(r.width) * 4;
    image.width = r.width; image.height = r.height;
    image.bgra.resize(row * r.height);
    if (h.dxt5) {
        decodeBC3(pixels, h.width, h.height, r, image.bgra.data());
    } else {  // stored R, G, B, A -> B, G, R, A
        for (uint32_t y = 0; y < r.height; ++y) {
            const uint8_t* src = pixels + (size_t(h.height - 1 - r.y - y) * h.width + r.x) * 4;
            uint8_t* dst = image.bgra.data() + size_t(y) * row;
            for (size_t i = 0; i < row; i += 4) {
                dst[i] = src[i + 2]; dst[i + 1] = src[i + 1]; dst[i + 2] = src[i]; dst[i + 3] = src[i + 3];
            }
        }
    }
}

/// Runs `body`, turning exceptions into `error`.
template <class Body>
bool guarded(std::string& error, Body body) {
    try {
        return body();
    } catch (const std::bad_alloc&) {
        error = "out of memory"; return false;
    } catch (const std::exception& e) {
        error = e.what(); return false;
    }
}

}  // namespace

bool decode(const uint8_t* data, size_t size, Image& image, std::string& error) {
    return guarded(error, [&] {
        Header h;
        std::vector<uint8_t> unpacked;
        const uint8_t* pixels = findPixels(data, size, h, unpacked, error);
        if (!pixels) return false;
        decodePixels(h, pixels, {0, 0, h.width, h.height}, image);
        return true;
    });
}

bool readPayload(std::vector<uint8_t> file, Payload& payload, std::string& error) {
    return guarded(error, [&] {
        std::vector<uint8_t> unpacked;
        if (!findPixels(file.data(), file.size(), payload.header, unpacked, error)) return false;
        payload.offset = payload.header.compressed ? 0 : kHeaderSize;
        payload.bytes = payload.header.compressed ? std::move(unpacked) : std::move(file);
        return true;
    });
}

Image decode(const Payload& payload) { return decode(payload, 0, 0, payload.header.width, payload.header.height); }

Image decode(const Payload& payload, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    Image image;
    decodePixels(payload.header, payload.pixels(), {x, y, width, height}, image);
    return image;
}

}  // namespace vbn
