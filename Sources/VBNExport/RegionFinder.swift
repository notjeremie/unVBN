import VBNCore

/// Finds the separate pictures of a frame: areas surrounded by black or transparent pixels, as on a video
/// wall whose screens share one frame.
public enum RegionFinder {
    /// A pixel is background when it is nearly transparent or nearly black.
    static let threshold: UInt8 = 16
    /// Works on cells of 4×4 pixels; pictures closer than `reach` cells (about 8 pixels) are one.
    private static let cell = 4, reach = 2
    /// Specks smaller than this in both directions are ignored.
    static let minimumSize = 16

    /// Exact bounds of each picture, largest first. One lying within another's bounds is part of it.
    public static func regions(in image: VBNImage) -> [CropRect] {
        let w = image.width, h = image.height
        let cols = (w + cell - 1) / cell, rows = (h + cell - 1) / cell
        // Per cell, the first and last column and row of its visible pixels, two bits each, plus a "used" bit.
        var cells = [UInt16](repeating: 0, count: cols * rows)
        var found: [CropRect] = []
        cells.withUnsafeMutableBufferPointer { cells in
            image.rgba.withUnsafeBufferPointer { px in
                for cy in 0 ..< rows {
                    for cx in 0 ..< cols {
                        var x0 = cell, x1 = -1, y0 = cell, y1 = -1
                        for y in 0 ..< min(cell, h - cy * cell) {
                            var p = ((cy * cell + y) * w + cx * cell) * 4
                            for x in 0 ..< min(cell, w - cx * cell) {
                                if px[p + 3] > threshold, px[p] > threshold || px[p + 1] > threshold || px[p + 2] > threshold {
                                    if x < x0 { x0 = x }
                                    if x > x1 { x1 = x }
                                    if y < y0 { y0 = y }
                                    y1 = y
                                }
                                p += 4
                            }
                        }
                        if x1 >= 0 { cells[cy * cols + cx] = UInt16(0x100 | x0 | x1 << 2 | y0 << 4 | y1 << 6) }
                    }
                }
            }
            var stack: [Int] = []
            for start in 0 ..< cols * rows where cells[start] != 0 {
                var x0 = w, y0 = h, x1 = 0, y1 = 0
                /// Adds a cell to the bounds and takes it off the grid.
                func take(_ i: Int) {
                    let c = Int(cells[i]), px = i % cols * cell, py = i / cols * cell
                    cells[i] = 0
                    x0 = min(x0, px + (c & 3)); x1 = max(x1, px + ((c >> 2) & 3))
                    y0 = min(y0, py + ((c >> 4) & 3)); y1 = max(y1, py + ((c >> 6) & 3))
                    stack.append(i)
                }
                take(start)
                while let i = stack.popLast() {
                    let cx = i % cols, cy = i / cols
                    for ny in max(0, cy - reach) ... min(rows - 1, cy + reach) {
                        for nx in max(0, cx - reach) ... min(cols - 1, cx + reach) where cells[ny * cols + nx] != 0 {
                            take(ny * cols + nx)
                        }
                    }
                }
                let r = CropRect(x: x0, y: y0, width: x1 - x0 + 1, height: y1 - y0 + 1)
                if r.width >= minimumSize || r.height >= minimumSize { found.append(r) }
            }
        }
        found.sort { $0.width * $0.height > $1.width * $1.height }
        var out: [CropRect] = []
        for r in found where !out.contains(where: { $0.contains(r) }) { out.append(r) }
        return out
    }
}

public extension CropRect {
    func contains(_ r: CropRect) -> Bool {
        r.x >= x && r.y >= y && r.x + r.width <= x + width && r.y + r.height <= y + height
    }
    func contains(x px: Int, y py: Int) -> Bool { px >= x && py >= y && px < x + width && py < y + height }
}
