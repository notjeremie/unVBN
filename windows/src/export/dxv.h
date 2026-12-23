// Resolume's DXV 3 codec, "Normal Quality", and its QuickTime movie. Port of Sources/VBNExport/DXV.swift,
// BlockEncoder.swift and DXVMovieWriter.swift. Portable.
//
// DXV holds GPU texture blocks (DXT1 without alpha, DXT5 with), losslessly packed. .vbn frames hold DXT5 blocks
// already, so opaque blocks are copied, not re-encoded. Resolume treats DXV alpha as premultiplied (checked in
// Arena 7.29); .vbn alpha is straight. Blocks that are partly transparent are therefore premultiplied and their
// colours re-encoded; their alpha is copied.
#pragma once

#include <fstream>
#include <vector>

#include "crop.h"
#include "sequence.h"
#include "vbn_decode.h"

namespace vbnx::dxv {

using Bytes = std::vector<uint8_t>;

/// Thrown by `packet` without `alpha` when the region has a pixel that isn't opaque.
struct NeedsAlpha {};

/// The region as rows of DXT1 (8-byte) or DXT5 (16-byte) blocks, top row first, padded to multiples of 16
/// pixels (Resolume shows nothing else) by repeating the last column and row. Without `alpha` the region must be opaque.
Bytes texture(const vbn::Payload& frame, const Crop& crop, bool alpha);
/// True when every pixel of the region is fully opaque.
bool isOpaque(const vbn::Payload& frame, const Crop& crop);
/// One frame's packet: 12-byte header, then the packed texture.
Bytes packet(const vbn::Payload& frame, const Crop& crop, bool alpha);

Bytes packDXT1(const Bytes& texture);
Bytes packDXT5(const Bytes& texture);

/// Writes packets into a QuickTime movie with one video track. Throws Error.
class MovieWriter {
public:
    MovieWriter(const fs::path& output, double fps, int width, int height, bool alpha);
    void append(const Bytes& packet);
    void finish();
    /// Removes the partial file.
    void abort() noexcept;

private:
    void write(const Bytes& data);
    Bytes moov() const;
    fs::path output_;
    std::ofstream file_;
    int width_, height_;
    bool alpha_;
    uint32_t timescale_;  // 1000 ticks per frame
    std::vector<uint32_t> sizes_;
    std::vector<uint64_t> offsets_;
    uint64_t position_ = 0;
};

}  // namespace vbnx::dxv
