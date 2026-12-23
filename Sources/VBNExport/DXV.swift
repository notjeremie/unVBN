import Foundation
import VBNCore

/// Resolume's DXV 3 codec, "Normal Quality": GPU texture blocks (DXT1 without alpha, DXT5 with), losslessly
/// packed. `.vbn` frames hold DXT5 blocks already, so opaque blocks are copied, not re-encoded.
///
/// Resolume treats DXV alpha as premultiplied (checked in Arena 7.29); `.vbn` alpha is straight. Blocks that
/// are partly transparent are therefore premultiplied and their colours re-encoded; their alpha is copied.
enum DXV {
    /// Resolume only shows textures padded to multiples of 16 pixels; the track keeps the real size.
    static func padded(_ v: Int) -> Int { (v + 15) & ~15 }

    /// One frame's packet: 12-byte header, then the packed texture. Nil when `alpha` is false and the region
    /// has a pixel that isn't opaque.
    static func packet(_ frame: VBNPayload, crop: CropRect, alpha: Bool) throws -> [UInt8]? {
        guard alpha || isOpaque(frame, crop: crop) else { return nil }
        let tex = try texture(frame, crop: crop, alpha: alpha)
        let packed = alpha ? packDXT5(tex) : packDXT1(tex)
        let raw = packed.count >= tex.count
        let body = raw ? tex : packed
        var out: [UInt8] = []
        out.reserveCapacity(12 + body.count)
        out += (alpha ? "5TXD" : "1TXD").utf8          // little-endian 'DXT5' / 'DXT1'
        out += [4, 0, raw ? 1 : 0, 0]                  // version 3.0, stored flag
        for i in 0 ..< 4 { out.append(UInt8(truncatingIfNeeded: body.count >> (8 * i))) }
        out += body
        return out
    }

    /// True when every pixel of the region is fully opaque.
    static func isOpaque(_ frame: VBNPayload, crop: CropRect) -> Bool {
        let width = frame.header.width
        let columns = crop.x ..< crop.x + crop.width
        let rows = frame.header.height - crop.y - crop.height ..< frame.header.height - crop.y   // stored bottom-up
        return frame.pixels.withUnsafeBufferPointer { src in
            switch frame.header.pixelFormat {
            case .rgba8888:
                return rows.allSatisfy { y in columns.allSatisfy { x in src[(y * width + x) * 4 + 3] == 255 } }
            case .dxt5:
                let blocksPerRow = (width + 3) / 4
                return withUnsafeTemporaryAllocation(of: UInt8.self, capacity: 16) { a in
                    for by in rows.lowerBound / 4 ..< (rows.upperBound + 3) / 4 {
                        for bx in columns.lowerBound / 4 ..< (columns.upperBound + 3) / 4 {
                            let s = src.baseAddress! + (by * blocksPerRow + bx) * 16
                            if isSolid(s) { continue }
                            decodeAlpha(s, a.baseAddress!)
                            for i in 0 ..< 16 where a[i] != 255 && columns.contains(bx * 4 + i % 4) && rows.contains(by * 4 + i / 4) {
                                return false
                            }
                        }
                    }
                    return true
                }
            }
        }
    }

    // MARK: Texture

    /// The region as rows of DXT1 (8-byte) or DXT5 (16-byte) blocks, top row first. The padding repeats the last
    /// column and row, so scaling in Resolume never blends in a foreign colour at the edge. Without `alpha` the
    /// region must be opaque.
    static func texture(_ frame: VBNPayload, crop: CropRect, alpha: Bool) throws -> [UInt8] {
        let cols = (crop.width + 3) / 4, rows = (crop.height + 3) / 4
        let tw = padded(crop.width) / 4, th = padded(crop.height) / 4
        let size = alpha ? 16 : 8
        var tex = [UInt8](repeating: 0, count: tw * th * size)
        if crop.keepsBlocks(of: frame.header) {
            copyBlocks(frame, crop: crop, alpha: alpha, cols: cols, rows: rows, stride: tw, into: &tex)
        } else {
            let image = try VBNImage(frame, x: crop.x, y: crop.y, width: crop.width, height: crop.height)
            encodeBlocks(image, alpha: alpha, cols: cols, rows: rows, stride: tw, into: &tex)
        }
        tex.withUnsafeMutableBytes { t in
            let base = t.baseAddress!
            for y in 0 ..< rows {
                for x in cols ..< tw { memcpy(base + (y * tw + x) * size, base + (y * tw + cols - 1) * size, size) }
            }
            for y in rows ..< th { memcpy(base + y * tw * size, base + (rows - 1) * tw * size, tw * size) }
        }
        return tex
    }

    private static func copyBlocks(_ frame: VBNPayload, crop: CropRect, alpha: Bool, cols: Int, rows: Int, stride: Int,
                                   into tex: inout [UInt8]) {
        let blocksPerRow = (frame.header.width + 3) / 4
        let topRow = (frame.header.height - crop.y) / 4 - 1   // stored bottom-up
        var a = [UInt8](repeating: 0, count: 16), px = [UInt8](repeating: 0, count: 64)
        frame.pixels.withUnsafeBufferPointer { src in
            tex.withUnsafeMutableBufferPointer { dst in
                for y in 0 ..< rows {
                    for x in 0 ..< cols {
                        let s = src.baseAddress! + ((topRow - y) * blocksPerRow + crop.x / 4 + x) * 16
                        let d = dst.baseAddress! + (y * stride + x) * (alpha ? 16 : 8)
                        if alpha { premultiplyBlock(s, d, alpha: &a, pixels: &px) } else { copyColour(s + 8, d) }
                    }
                }
            }
        }
    }

    /// DXT5 to DXT5, straight to premultiplied alpha, rows reversed. `d` is zeroed; `a` and `px` are scratch.
    @inline(__always)
    private static func premultiplyBlock(_ s: UnsafePointer<UInt8>, _ d: UnsafeMutablePointer<UInt8>,
                                         alpha a: UnsafeMutablePointer<UInt8>, pixels px: UnsafeMutablePointer<UInt8>) {
        let solid = isSolid(s)
        if !solid { decodeAlpha(s, a) }
        if solid || (0 ..< 16).allSatisfy({ a[$0] == 255 }) {
            d[0] = 255; d[1] = 255
            copyColour(s + 8, d + 8)
        } else if (0 ..< 16).contains(where: { a[$0] != 0 }) {
            flipAlpha(s, d)
            let (c0, c1) = endpoints(s + 8), palette = BlockEncoder.palette(c0, c1)
            for i in 0 ..< 16 {
                let c: SIMD3<Int32>
                switch s[12 + i / 4] >> UInt8(2 * (i % 4)) & 3 {
                case 0: c = palette.0
                case 1: c = palette.1
                case 2: c = palette.2
                default: c = palette.3
                }
                let o = px + ((3 - i / 4) * 4 + i % 4) * 4
                for k in 0 ..< 3 { o[k] = premultiply(UInt8(c[k]), a[i]) }
            }
            BlockEncoder.colour(px, d + 8)
        }   // fully transparent: all zeros
    }

    private static func encodeBlocks(_ image: VBNImage, alpha: Bool, cols: Int, rows: Int, stride: Int,
                                     into tex: inout [UInt8]) {
        var px = [UInt8](repeating: 0, count: 64)
        image.rgba.withUnsafeBufferPointer { src in
            tex.withUnsafeMutableBufferPointer { dst in
                px.withUnsafeMutableBufferPointer { px in
                    for y in 0 ..< rows {
                        for x in 0 ..< cols {
                            for i in 0 ..< 16 {
                                let sx = min(x * 4 + i % 4, image.width - 1), sy = min(y * 4 + i / 4, image.height - 1)
                                let s = (sy * image.width + sx) * 4, a = src[s + 3]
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

    @inline(__always) private static func endpoints(_ s: UnsafePointer<UInt8>) -> (UInt16, UInt16) {
        (UInt16(s[0]) | UInt16(s[1]) << 8, UInt16(s[2]) | UInt16(s[3]) << 8)
    }

    /// Copies a colour block with its rows reversed. BC3 colours always have four levels; `write` keeps DXT1
    /// reading them so.
    @inline(__always) private static func copyColour(_ s: UnsafePointer<UInt8>, _ d: UnsafeMutablePointer<UInt8>) {
        let (c0, c1) = endpoints(s)
        BlockEncoder.write(c0, c1, UInt32(s[7]) | UInt32(s[6]) << 8 | UInt32(s[5]) << 16 | UInt32(s[4]) << 24, d)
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
