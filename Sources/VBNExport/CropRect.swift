import Foundation
import VBNCore

/// A region of the frame to export, in pixels from the top-left corner.
public struct CropRect: Equatable {
    public var x: Int, y: Int, width: Int, height: Int

    public init(x: Int, y: Int, width: Int, height: Int) {
        self.x = x; self.y = y; self.width = width; self.height = height
    }

    /// `WIDTHxHEIGHT+X+Y`, as in ImageMagick: `1920x1080+0+0`.
    public init?(_ text: String) {
        let parts = text.lowercased().split(separator: "+", omittingEmptySubsequences: false)
        guard parts.count == 3 else { return nil }
        let size = parts[0].split(separator: "x", omittingEmptySubsequences: false)
        guard size.count == 2 else { return nil }
        let fields = [size[0], size[1], parts[1], parts[2]]
        guard fields.allSatisfy({ !$0.isEmpty && $0.count <= 6 && $0.allSatisfy { ("0" ... "9").contains($0) } }) else { return nil }
        let v = fields.map { Int($0)! }
        guard v[0] > 0, v[1] > 0 else { return nil }
        self.init(x: v[2], y: v[3], width: v[0], height: v[1])
    }

    /// "1920×1080 at 0, 0"
    public var label: String { "\(width)×\(height) at \(x), \(y)" }

    public func fits(width w: Int, height h: Int) -> Bool {
        x >= 0 && y >= 0 && width > 0 && height > 0 && x + width <= w && y + height <= h
    }

    /// True when the region starts on the 4-pixel block grid of a DXT5 frame, whose blocks are stored from the
    /// bottom row up: DXV export can then keep the original blocks.
    public func isOnBlockGrid(frameHeight: Int) -> Bool { x % 4 == 0 && (frameHeight - y) % 4 == 0 }

    /// True when a DXV export of this region copies the frame's blocks instead of re-encoding them.
    public func keepsBlocks(of frame: VBNHeader) -> Bool {
        frame.pixelFormat == .dxt5 && isOnBlockGrid(frameHeight: frame.height)
    }

    // MARK: Editing. The result always fits a `w` × `h` frame.

    /// Moves the left or top edge to a typed value; the size shrinks when the region would leave the frame.
    public func settingX(_ v: Int, in w: Int) -> CropRect {
        let x = min(max(v, 0), w - 1)
        return CropRect(x: x, y: y, width: min(width, w - x), height: height)
    }
    public func settingY(_ v: Int, in h: Int) -> CropRect {
        let y = min(max(v, 0), h - 1)
        return CropRect(x: x, y: y, width: width, height: min(height, h - y))
    }
    public func settingWidth(_ v: Int, in w: Int) -> CropRect {
        CropRect(x: x, y: y, width: min(max(v, 1), w - x), height: height)
    }
    public func settingHeight(_ v: Int, in h: Int) -> CropRect {
        CropRect(x: x, y: y, width: width, height: min(max(v, 1), h - y))
    }

    /// What a drag grabs: the edges it moves, or the whole region.
    public struct Handle: OptionSet, Hashable {
        public let rawValue: Int
        public init(rawValue: Int) { self.rawValue = rawValue }
        public static let left = Handle(rawValue: 1), right = Handle(rawValue: 2)
        public static let top = Handle(rawValue: 4), bottom = Handle(rawValue: 8)
        public static let move = Handle(rawValue: 16)
    }

    static let grid = 4

    /// The region after dragging `handle` by (dx, dy) pixels. Dragged edges snap to the 4-pixel block grid and
    /// to the frame's edges; a move keeps the size.
    public func dragged(_ handle: Handle, dx: Int, dy: Int, in w: Int, _ h: Int) -> CropRect {
        func snapX(_ v: Int) -> Int { Self.snapX(v, w) }
        func snapY(_ v: Int) -> Int { Self.snapY(v, h) }
        var l = x, t = y, r = x + width, b = y + height
        if handle.contains(.move) {
            return CropRect(x: min(snapX(x + dx), w - width), y: min(snapY(y + dy), h - height), width: width, height: height)
        }
        // At least one grid step stays, or what the frame has room for.
        if handle.contains(.left) { l = min(snapX(x + dx), max(0, r - Self.grid)) }
        if handle.contains(.right) { r = max(snapX(r + dx), min(w, l + Self.grid)) }
        if handle.contains(.top) { t = min(snapY(y + dy), max(0, b - Self.grid)) }
        if handle.contains(.bottom) { b = max(snapY(b + dy), min(h, t + Self.grid)) }
        return CropRect(x: l, y: t, width: r - l, height: b - t)
    }

    /// The region between two opposite corners, for drawing a new one.
    public static func spanning(_ ax: Int, _ ay: Int, _ bx: Int, _ by: Int, in w: Int, _ h: Int) -> CropRect {
        let l = min(snapX(min(ax, bx), w), w - min(grid, w)), t = min(snapY(min(ay, by), h), h - min(grid, h))
        let r = min(w, max(snapX(max(ax, bx), w), l + grid)), b = min(h, max(snapY(max(ay, by), h), t + grid))
        return CropRect(x: l, y: t, width: r - l, height: b - t)
    }

    private static func snapX(_ v: Int, _ w: Int) -> Int { v >= w ? w : max(0, round(v)) }
    /// Vertical block lines count from the bottom of the frame (see `isOnBlockGrid`).
    private static func snapY(_ v: Int, _ h: Int) -> Int { v <= 0 ? 0 : min(h, max(0, h - round(h - v))) }

    /// Nearest multiple of the grid.
    private static func round(_ v: Int) -> Int { Int((Double(v) / Double(grid)).rounded()) * grid }
}
