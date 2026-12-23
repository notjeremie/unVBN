import simd

/// Encodes 4×4 RGBA pixels as DXT blocks, for frames whose blocks can't be copied.
enum BlockEncoder {
    typealias Palette = (SIMD3<Int32>, SIMD3<Int32>, SIMD3<Int32>, SIMD3<Int32>)

    /// The four colours of a block with these RGB565 endpoints. Expands them by repeating bits, as GPUs do;
    /// `BC3.decode` rounds differently.
    static func palette(_ c0: UInt16, _ c1: UInt16) -> Palette {
        func expand(_ c: UInt16) -> SIMD3<Int32> {
            let r = Int32(c >> 11), g = Int32(c >> 5 & 63), b = Int32(c & 31)
            return SIMD3(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)
        }
        let a = expand(c0), b = expand(c1)
        return (a, b, (a &+ a &+ b) / 3, (a &+ b &+ b) / 3)
    }

    /// Eight alpha levels between the block's extremes.
    static func alpha(_ px: UnsafePointer<UInt8>, _ d: UnsafeMutablePointer<UInt8>) {
        var lo = 255, hi = 0
        for i in 0 ..< 16 { let a = Int(px[i * 4 + 3]); lo = min(lo, a); hi = max(hi, a) }
        d[0] = UInt8(hi); d[1] = UInt8(lo)
        var bits: UInt64 = 0
        if hi > lo {
            for i in 0 ..< 16 {
                // Level 0 (hi) ... 7 (lo); index 0 is hi, 1 is lo, 2...7 the levels between.
                let level = ((hi - Int(px[i * 4 + 3])) * 14 + (hi - lo)) / (2 * (hi - lo))
                bits |= UInt64(level == 0 ? 0 : level == 7 ? 1 : level + 1) << UInt64(3 * i)
            }
        }
        for i in 0 ..< 6 { d[2 + i] = UInt8(truncatingIfNeeded: bits >> UInt64(8 * i)) }
    }

    /// Colours only (px alpha is ignored). Endpoint 0 ≥ endpoint 1, so DXT1 and DXT5 read the block alike.
    static func colour(_ px: UnsafePointer<UInt8>, _ d: UnsafeMutablePointer<UInt8>) {
        if (1 ..< 16).allSatisfy({ px[$0 * 4] == px[0] && px[$0 * 4 + 1] == px[1] && px[$0 * 4 + 2] == px[2] }) {
            let (r0, r1) = solid5[Int(px[0])], (g0, g1) = solid6[Int(px[1])], (b0, b1) = solid5[Int(px[2])]
            return write(r0 << 11 | g0 << 5 | b0, r1 << 11 | g1 << 5 | b1, 0xAAAA_AAAA, d)
        }
        withUnsafeTemporaryAllocation(of: SIMD3<Float>.self, capacity: 16) { p in
            for i in 0 ..< 16 { p.initializeElement(at: i, to: SIMD3(Float(px[i * 4]), Float(px[i * 4 + 1]), Float(px[i * 4 + 2]))) }
            encode(UnsafeBufferPointer(p), d)
        }
    }

    private static func encode(_ p: UnsafeBufferPointer<SIMD3<Float>>, _ d: UnsafeMutablePointer<UInt8>) {
        // Endpoints: the extremes along the principal axis, then one least-squares refinement.
        let mean = p.reduce(.zero, +) / 16
        var cov = simd_float3x3(0)
        for v in p { let e = v - mean; cov += simd_float3x3(columns: (e * e.x, e * e.y, e * e.z)) }
        var axis = SIMD3<Float>(cov[0][0], cov[1][1], cov[2][2])
        for k in 0 ..< 3 where simd_length_squared(cov[k]) > simd_length_squared(axis) { axis = cov[k] }
        for _ in 0 ..< 6 {
            let next = cov * axis, m = simd_reduce_max(simd_abs(next))
            if m > 0 { axis = next / m }
        }
        axis = simd_normalize(axis)
        var lo = Float.infinity, hi = -Float.infinity
        for v in p { let t = simd_dot(v - mean, axis); lo = min(lo, t); hi = max(hi, t) }
        var best = fit(p, quantize(mean + axis * hi), quantize(mean + axis * lo))

        // Solve for the endpoints that best explain the chosen indices.
        let weights = SIMD4<Float>(1, 0, 2 / 3, 1 / 3)
        var aa: Float = 0, ab: Float = 0, bb: Float = 0, ax = SIMD3<Float>.zero, bx = SIMD3<Float>.zero
        for i in 0 ..< 16 {
            let a = weights[Int(best.indices >> UInt32(2 * i) & 3)], b = 1 - a
            aa += a * a; ab += a * b; bb += b * b
            ax += a * p[i]; bx += b * p[i]
        }
        let det = aa * bb - ab * ab
        if abs(det) > 1e-4 {
            let refined = fit(p, quantize((ax * bb - bx * ab) / det), quantize((bx * aa - ax * ab) / det))
            if refined.error < best.error { best = refined }
        }
        write(best.c0, best.c1, best.indices, d)
    }

    private static func quantize(_ v: SIMD3<Float>) -> UInt16 {
        let c = simd_clamp(v, SIMD3(repeating: 0), SIMD3(repeating: 255)) * SIMD3(31, 63, 31) / 255
        return UInt16(c.x + 0.5) << 11 | UInt16(c.y + 0.5) << 5 | UInt16(c.z + 0.5)
    }

    private static func fit(_ p: UnsafeBufferPointer<SIMD3<Float>>, _ c0: UInt16, _ c1: UInt16) -> (c0: UInt16, c1: UInt16, indices: UInt32, error: Float) {
        let c = palette(c0, c1), colours = simd_float4x3(SIMD3(c.0), SIMD3(c.1), SIMD3(c.2), SIMD3(c.3))
        var indices: UInt32 = 0, error: Float = 0
        for i in 0 ..< 16 {
            var best = Float.infinity, index: UInt32 = 0
            for k in 0 ..< 4 {
                let e = simd_length_squared(p[i] - colours[k])
                if e < best { best = e; index = UInt32(k) }
            }
            indices |= index << UInt32(2 * i)
            error += best
        }
        return (c0, c1, indices, error)
    }

    /// Stores a colour block with endpoint 0 ≥ endpoint 1: DXT1 reads a block as four colours only when it is
    /// greater. Swapping the endpoints renumbers the indices; the colours stay the same.
    @inline(__always) static func write(_ c0: UInt16, _ c1: UInt16, _ indices: UInt32, _ d: UnsafeMutablePointer<UInt8>) {
        let (a, b, ix) = c0 > c1 ? (c0, c1, indices) : c0 < c1 ? (c1, c0, indices ^ 0x5555_5555) : (c0, c1, 0)
        d[0] = UInt8(a & 255); d[1] = UInt8(a >> 8); d[2] = UInt8(b & 255); d[3] = UInt8(b >> 8)
        for i in 0 ..< 4 { d[4 + i] = UInt8(truncatingIfNeeded: ix >> UInt32(8 * i)) }
    }

    /// For each 8-bit value, the 5- or 6-bit endpoints whose 2/3 + 1/3 mix comes closest: flat areas keep their
    /// colour to about one level instead of the four of plain RGB565.
    private static let solid5 = solidTable(bits: 5), solid6 = solidTable(bits: 6)
    private static func solidTable(bits: Int) -> [(UInt16, UInt16)] {
        let n = 1 << bits
        func expand(_ v: Int) -> Int { v << (8 - bits) | v >> (2 * bits - 8) }
        return (0 ..< 256).map { target in
            var best = (UInt16(0), UInt16(0)), score = Int.max
            for a in 0 ..< n {
                for b in 0 ..< n {
                    // Among equal results, prefer close endpoints.
                    let s = abs((2 * expand(a) + expand(b)) / 3 - target) * 1000 + abs(a - b)
                    if s < score { score = s; best = (UInt16(a), UInt16(b)) }
                }
            }
            return best
        }
    }
}
