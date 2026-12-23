import Foundation
import VBNCore

/// Resolume's DXV 3 codec, "Normal Quality": GPU texture blocks (DXT1 without alpha, DXT5 with), losslessly
/// packed. `.vbn` frames hold DXT5 blocks already, so opaque blocks are copied, not re-encoded.
///
/// Resolume treats DXV alpha as premultiplied (checked in Arena 7.29); `.vbn` alpha is straight. Blocks that
/// are partly transparent are therefore premultiplied and their colours re-encoded; their alpha is copied.
enum DXV {
    /// Thrown by an opaque export that meets a transparent pixel.
    struct NeedsAlpha: Error {}

    /// Resolume only shows textures padded to multiples of 16 pixels; the track keeps the real size.
    static func padded(_ v: Int) -> Int { (v + 15) & ~15 }

    /// One frame's packet: 12-byte header, then the packed texture.
    static func packet(_ frame: VBNPayload, crop: CropRect, alpha: Bool) throws -> [UInt8] {
        let tex = try texture(frame, crop: crop, alpha: alpha)
        var body = alpha ? packDXT5(tex) : packDXT1(tex)
        let raw = body.count >= tex.count
        if raw { body = tex }
        var out: [UInt8] = Array(alpha ? "5TXD".utf8 : "1TXD".utf8)   // little-endian 'DXT5' / 'DXT1'
        out += [4, 0, raw ? 1 : 0, 0]                                 // version 3.0, stored flag
        for i in 0 ..< 4 { out.append(UInt8(truncatingIfNeeded: body.count >> (8 * i))) }
        return out + body
    }

    /// True when every pixel of the region is fully opaque.
    static func isOpaque(_ frame: VBNPayload, crop: CropRect) throws -> Bool {
        do { _ = try texture(frame, crop: crop, alpha: false); return true } catch is NeedsAlpha { return false }
    }

    // MARK: Texture

    /// The region as rows of DXT1 (8-byte) or DXT5 (16-byte) blocks, top row first. The padding repeats the last
    /// column and row, so scaling in Resolume never blends in a foreign colour at the edge.
    static func texture(_ frame: VBNPayload, crop: CropRect, alpha: Bool) throws -> [UInt8] {
        let cols = (crop.width + 3) / 4, rows = (crop.height + 3) / 4
        let tw = padded(crop.width) / 4, th = padded(crop.height) / 4
        let size = alpha ? 16 : 8
        var tex = [UInt8](repeating: 0, count: tw * th * size)
        if frame.header.pixelFormat == .dxt5, crop.isOnBlockGrid(frameHeight: frame.header.height) {
            try copyBlocks(frame, crop: crop, alpha: alpha, cols: cols, rows: rows, stride: tw, into: &tex)
        } else {
            let image = try VBNImage(frame).cropped(x: crop.x, y: crop.y, width: crop.width, height: crop.height)
            try encodeBlocks(image, alpha: alpha, cols: cols, rows: rows, stride: tw, into: &tex)
        }
        tex.withUnsafeMutableBytes { t in
            let base = t.baseAddress!
            for y in 0 ..< rows {
                for x in cols ..< max(tw, cols) { memcpy(base + (y * tw + x) * size, base + (y * tw + cols - 1) * size, size) }
            }
            for y in rows ..< max(th, rows) { memcpy(base + y * tw * size, base + (rows - 1) * tw * size, tw * size) }
        }
        return tex
    }

    private static func copyBlocks(_ frame: VBNPayload, crop: CropRect, alpha: Bool, cols: Int, rows: Int, stride: Int,
                                   into tex: inout [UInt8]) throws {
        let blocksPerRow = (frame.header.width + 3) / 4
        let topRow = (frame.header.height - crop.y) / 4 - 1   // stored bottom-up
        var a = [UInt8](repeating: 0, count: 16), px = [UInt8](repeating: 0, count: 64)
        try frame.pixels.withUnsafeBufferPointer { src in
            try tex.withUnsafeMutableBufferPointer { dst in
                try a.withUnsafeMutableBufferPointer { a in
                    try px.withUnsafeMutableBufferPointer { px in
                        for y in 0 ..< rows {
                            for x in 0 ..< cols {
                                let s = src.baseAddress! + ((topRow - y) * blocksPerRow + crop.x / 4 + x) * 16
                                let d = dst.baseAddress! + (y * stride + x) * (alpha ? 16 : 8)
                                let solid = isSolid(s)
                                if !solid { decodeAlpha(s, a.baseAddress!) }
                                if !alpha {
                                    // Pixels outside the region (right and bottom of the last blocks) don't count.
                                    if !solid {
                                        let w = min(4, crop.width - x * 4), h = min(4, crop.height - y * 4)
                                        for r in 0 ..< h { for c in 0 ..< w where a[(3 - r) * 4 + c] != 255 { throw NeedsAlpha() } }
                                    }
                                    copyColour(s + 8, d)
                                    continue
                                }
                                if solid || a.allSatisfy({ $0 == 255 }) {
                                    d[0] = 255; d[1] = 255
                                    copyColour(s + 8, d + 8)
                                } else if a.contains(where: { $0 != 0 }) {
                                    flipAlpha(s, d)
                                    decodeColour(s + 8, px.baseAddress!)
                                    for i in 0 ..< 16 { for c in 0 ..< 3 { px[i * 4 + c] = premultiply(px[i * 4 + c], a[i]) } }
                                    for c in 0 ..< 4 {   // flip rows
                                        for i in 0 ..< 4 { px.swapAt(c * 4 + i, 48 + c * 4 + i); px.swapAt(16 + c * 4 + i, 32 + c * 4 + i) }
                                    }
                                    BlockEncoder.colour(px.baseAddress!, d + 8)
                                }   // fully transparent: all zeros
                            }
                        }
                    }
                }
            }
        }
    }

    private static func encodeBlocks(_ image: VBNImage, alpha: Bool, cols: Int, rows: Int, stride: Int,
                                     into tex: inout [UInt8]) throws {
        var px = [UInt8](repeating: 0, count: 64)
        try image.rgba.withUnsafeBufferPointer { src in
            try tex.withUnsafeMutableBufferPointer { dst in
                try px.withUnsafeMutableBufferPointer { px in
                    for y in 0 ..< rows {
                        for x in 0 ..< cols {
                            for i in 0 ..< 16 {
                                let sx = min(x * 4 + i % 4, image.width - 1), sy = min(y * 4 + i / 4, image.height - 1)
                                let s = (sy * image.width + sx) * 4, a = src[s + 3]
                                if !alpha, a != 255 { throw NeedsAlpha() }
                                for c in 0 ..< 3 { px[i * 4 + c] = premultiply(src[s + c], a) }
                                px[i * 4 + 3] = a
                            }
                            let d = dst.baseAddress! + (y * stride + x) * (alpha ? 16 : 8)
                            if alpha { BlockEncoder.alpha(px.baseAddress!, d) }
                            BlockEncoder.colour(px.baseAddress!, alpha ? d + 8 : d)
                        }
                    }
                }
            }
        }
    }

    @inline(__always) private static func premultiply(_ v: UInt8, _ a: UInt8) -> UInt8 {
        UInt8((Int(v) * Int(a) + 127) / 255)
    }

    // MARK: BC3 pieces

    /// The usual fully opaque alpha block: every index 0, endpoint 0 = 255.
    @inline(__always) private static func isSolid(_ s: UnsafePointer<UInt8>) -> Bool {
        s[0] == 255 && (s[2] | s[3] | s[4] | s[5] | s[6] | s[7]) == 0
    }

    private static func alphaBits(_ s: UnsafePointer<UInt8>) -> UInt64 {
        var v: UInt64 = 0
        for i in 0 ..< 6 { v |= UInt64(s[2 + i]) << UInt64(8 * i) }
        return v
    }

    private static func decodeAlpha(_ s: UnsafePointer<UInt8>, _ out: UnsafeMutablePointer<UInt8>) {
        let a = Int(s[0]), b = Int(s[1])
        var bits = alphaBits(s)
        for i in 0 ..< 16 {
            let k = Int(bits & 7)
            bits >>= 3
            let v: Int
            if k == 0 { v = a } else if k == 1 { v = b }
            else if a > b { v = ((8 - k) * a + (k - 1) * b) / 7 }
            else if k == 6 { v = 0 } else if k == 7 { v = 255 }
            else { v = ((6 - k) * a + (k - 1) * b) / 5 }
            out[i] = UInt8(v)
        }
    }

    /// Copies an alpha block with its four rows reversed.
    private static func flipAlpha(_ s: UnsafePointer<UInt8>, _ d: UnsafeMutablePointer<UInt8>) {
        d[0] = s[0]; d[1] = s[1]
        let bits = alphaBits(s)
        var flipped: UInt64 = 0
        for r in 0 ..< 4 { flipped |= (bits >> UInt64(12 * r) & 0xFFF) << UInt64(12 * (3 - r)) }
        for i in 0 ..< 6 { d[2 + i] = UInt8(truncatingIfNeeded: flipped >> UInt64(8 * i)) }
    }

    /// Copies a colour block with its rows reversed. BC3 colours always have four levels; DXT1 reads the block
    /// so only when endpoint 0 > endpoint 1, hence the swap (same colours, indices renumbered).
    @inline(__always) private static func copyColour(_ s: UnsafePointer<UInt8>, _ d: UnsafeMutablePointer<UInt8>) {
        let c0 = UInt16(s[0]) | UInt16(s[1]) << 8, c1 = UInt16(s[2]) | UInt16(s[3]) << 8
        let swap = c0 < c1
        (d[0], d[1], d[2], d[3]) = swap ? (s[2], s[3], s[0], s[1]) : (s[0], s[1], s[2], s[3])
        for r in 0 ..< 4 { d[4 + r] = c0 == c1 ? 0 : swap ? s[7 - r] ^ 0x55 : s[7 - r] }
    }

    private static func decodeColour(_ s: UnsafePointer<UInt8>, _ out: UnsafeMutablePointer<UInt8>) {
        let p = BlockEncoder.palette(UInt16(s[0]) | UInt16(s[1]) << 8, UInt16(s[2]) | UInt16(s[3]) << 8)
        for i in 0 ..< 16 {
            let c = p[Int(s[4 + i / 4] >> UInt8(2 * (i % 4)) & 3)]
            out[i * 4] = UInt8(c.x); out[i * 4 + 1] = UInt8(c.y); out[i * 4 + 2] = UInt8(c.z)
        }
    }
}

// MARK: - Packing

/// Output of the DXV packer: 2-bit operations, sixteen to a little-endian 32-bit word that sits in the stream
/// where its first operation is read; each operation's arguments follow in line.
private struct DXVStream {
    var out: [UInt8] = []
    private var word = 0, used = 16

    init(capacity: Int) { out.reserveCapacity(capacity) }

    mutating func op(_ v: UInt8) {
        if used == 16 { word = out.count; out += [0, 0, 0, 0]; used = 0 }
        out[word + used / 4] |= v << UInt8(2 * (used % 4))
        used += 1
    }
    mutating func u8(_ v: Int) { out.append(UInt8(truncatingIfNeeded: v)) }
    mutating func u16(_ v: Int) { u8(v); u8(v >> 8) }
    mutating func u32(_ v: UInt32) { for i in 0 ..< 4 { out.append(UInt8(truncatingIfNeeded: v >> UInt32(8 * i))) } }
    mutating func u64(_ v: UInt64) { u32(UInt32(truncatingIfNeeded: v)); u32(UInt32(truncatingIfNeeded: v >> 32)) }

    /// A byte, continued by 16-bit words while they are 0xFFFF.
    mutating func count(_ v: Int) {
        if v < 255 { return u8(v) }
        u8(255)
        var rest = v - 255
        while rest >= 0xFFFF { u16(0xFFFF); rest -= 0xFFFF }
        u16(rest)
    }

    /// Operation 1-3: repeat the element `distance` blocks back. False when it is out of reach.
    mutating func back(_ distance: Int) -> Bool {
        switch distance {
        case 1: op(1)
        case 2 ... 257: op(2); u8(distance - 2)
        case 258 ... 0x102 + 0xFFFF: op(3); u16(distance - 0x102)
        default: return false
        }
        return true
    }
}

/// Last block index at which a value was seen (one candidate per hash slot).
private struct LastSeen {
    private var slots = [Int32](repeating: -1, count: 1 << 16)
    private var values = [UInt64](repeating: 0, count: 1 << 16)
    private static func slot(_ v: UInt64) -> Int { Int(truncatingIfNeeded: (v &* 0x9E37_79B9_7F4A_7C15) >> 48) }

    /// Blocks between `index` and the last block holding `v`; 0 when unknown.
    func distance(_ v: UInt64, _ index: Int) -> Int {
        let s = Self.slot(v)
        return slots[s] >= 0 && values[s] == v ? index - Int(slots[s]) : 0
    }
    mutating func note(_ v: UInt64, _ index: Int) { let s = Self.slot(v); slots[s] = Int32(index); values[s] = v }
}

/// Colour blocks: repeat a whole earlier block, or its endpoints and indices separately, or store them.
private struct ColourPacker {
    private var pairs = LastSeen(), endpoints = LastSeen(), indices = LastSeen()

    mutating func note(_ v: UInt64, _ i: Int) {
        pairs.note(v, i); endpoints.note(v & 0xFFFF_FFFF, i); indices.note(v >> 32, i)
    }
    func pack(_ v: UInt64, _ i: Int, _ w: inout DXVStream) {
        if w.back(pairs.distance(v, i)) { return }
        w.op(0)
        if !w.back(endpoints.distance(v & 0xFFFF_FFFF, i)) { w.op(0); w.u32(UInt32(truncatingIfNeeded: v)) }
        if !w.back(indices.distance(v >> 32, i)) { w.op(0); w.u32(UInt32(truncatingIfNeeded: v >> 32)) }
    }
}

private func words(_ tex: [UInt8]) -> [UInt64] {
    tex.withUnsafeBytes { p in (0 ..< tex.count / 8).map { UInt64(littleEndian: p.loadUnaligned(fromByteOffset: $0 * 8, as: UInt64.self)) } }
}

extension DXV {
    static func packDXT1(_ tex: [UInt8]) -> [UInt8] {
        let t = words(tex)
        var w = DXVStream(capacity: tex.count), colours = ColourPacker()
        w.u64(t[0])
        colours.note(t[0], 0)
        for i in 1 ..< t.count { colours.pack(t[i], i, &w); colours.note(t[i], i) }
        return w.out
    }

    /// Each block is an alpha operation (0: repeat the previous block n times, 1: previous alpha, also for the
    /// next n blocks, 2: an earlier alpha, 3: stored) then, except after 0, its colours as in DXT1.
    static func packDXT5(_ tex: [UInt8]) -> [UInt8] {
        let t = words(tex), n = t.count / 2
        var w = DXVStream(capacity: tex.count), colours = ColourPacker(), alphas = LastSeen()
        func repeats(_ i: Int) -> Bool { i < n && t[2 * i] == t[2 * i - 2] && t[2 * i + 1] == t[2 * i - 1] }
        func note(_ i: Int) { alphas.note(t[2 * i], i); colours.note(t[2 * i + 1], i) }
        w.u64(t[0]); w.u64(t[1])
        note(0)
        var i = 1, run = 0
        while i < n {
            if run > 0 {
                run -= 1
            } else {
                var same = 0
                while repeats(i + same) { same += 1 }
                if same > 0 {
                    w.op(0); w.count(same - 1)
                    i += same
                    note(i - 1)
                    continue
                }
                let a = t[2 * i], d = alphas.distance(a, i)
                if a == t[2 * i - 2] {
                    // Hold the alpha until it changes, or until enough identical blocks make operation 0 cheaper.
                    while i + run + 1 < n, t[2 * (i + run + 1)] == a, !(1 ... 4).allSatisfy({ repeats(i + run + $0) }) { run += 1 }
                    w.op(1); w.count(run)
                } else if (2 ... 0x1_0001).contains(d) {
                    w.op(2); w.u16(d - 2)
                } else {
                    w.op(3); w.u64(a)
                }
            }
            colours.pack(t[2 * i + 1], i, &w)
            note(i)
            i += 1
        }
        return w.out
    }
}
