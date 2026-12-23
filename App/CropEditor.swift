import AppKit
import SwiftUI
import VBNCore
import VBNExport

/// The crop editor's window: one at a time, resizable since a video wall needs the width.
@MainActor
enum CropWindow {
    private static var window: NSWindow?

    static func show(sequence: FrameSequence, header: VBNHeader, crop: CropRect?, format: ExportFormat, isBatch: Bool,
                     done: @escaping (CropRect?) -> Void) {
        close()
        let screen = NSScreen.main?.visibleFrame.size ?? CGSize(width: 1280, height: 800)
        let contentWidth = min(1240, screen.width - 80)
        let previewHeight = (contentWidth - 40) * CGFloat(header.height) / CGFloat(header.width)
        let size = CGSize(width: contentWidth, height: min(max(previewHeight, 120) + 190, screen.height - 80))
        let w = NSWindow(contentRect: NSRect(origin: .zero, size: size),
                         styleMask: [.titled, .closable, .resizable], backing: .buffered, defer: false)
        w.title = "Crop \u{2014} \(sequence.name)"
        w.isReleasedWhenClosed = false
        w.contentView = NSHostingView(rootView: CropEditor(sequence: sequence, header: header, crop: crop,
                                                           format: format, isBatch: isBatch, done: done, close: close))
        w.setContentSize(size)
        w.center()
        w.makeKeyAndOrderFront(nil)
        window = w
    }

    static func close() { window?.close(); window = nil }
}

/// Picks the region to export: click a picture, drag on a preview frame, or type exact pixels.
struct CropEditor: View {
    let sequence: FrameSequence
    /// Of the sequence's frames.
    let header: VBNHeader
    let format: ExportFormat
    /// Several sequences share the crop.
    let isBatch: Bool
    /// The chosen region, or nil for the whole frame.
    let done: (CropRect?) -> Void
    let close: () -> Void

    @State private var draft: CropRect
    @State private var frame: Double
    @State private var image: CGImage?
    /// Separate pictures found in the previewed frame, largest first; the one under the pointer is outlined.
    @State private var regions: [CropRect] = []
    @State private var hovered: CropRect?
    @State private var problem: String?
    /// The latest preview being decoded.
    @State private var decoding: Task<(CGImage, [CropRect]), Error>?
    /// The region and what was grabbed when the current drag began.
    @State private var drag: (from: CropRect, handle: CropRect.Handle?)?

    /// Points per pixel; follows the window's size.
    @State private var scale: CGFloat = 1

    /// Pixels kept of a preview frame: enough for the window on a Retina screen.
    private nonisolated static let maxPreview = CGSize(width: 3200, height: 1800)
    private static let grabDistance: CGFloat = 8

    init(sequence: FrameSequence, header: VBNHeader, crop: CropRect?, format: ExportFormat, isBatch: Bool,
         done: @escaping (CropRect?) -> Void, close: @escaping () -> Void) {
        self.close = close
        self.sequence = sequence; self.header = header
        self.format = format; self.isBatch = isBatch; self.done = done
        _draft = State(initialValue: crop ?? CropRect(x: 0, y: 0, width: header.width, height: header.height))
        // The middle frame: animations often start empty.
        _frame = State(initialValue: Double(sequence.frames.count / 2))
    }

    private var width: Int { header.width }
    private var height: Int { header.height }
    private var whole: CropRect { CropRect(x: 0, y: 0, width: width, height: height) }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Click a picture surrounded by black or transparency to select it, or drag to draw and adjust the region.")
                .foregroundStyle(.secondary)
            GeometryReader { space in
                preview
                    .frame(width: CGFloat(width) * scale, height: CGFloat(height) * scale)
                    .position(x: space.size.width / 2, y: space.size.height / 2)
                    .onChange(of: space.size, initial: true) { _, size in
                        scale = max(0.001, min(size.width / CGFloat(width), size.height / CGFloat(height)))
                    }
            }
            if sequence.frames.count > 1 {
                HStack {
                    Text("Frame")
                    Slider(value: $frame, in: 0 ... Double(sequence.frames.count - 1)).accessibilityLabel("Preview frame")
                    Text("\(Int(frame.rounded()) + 1) / \(sequence.frames.count)").monospacedDigit().foregroundStyle(.secondary)
                }
            }
            HStack(spacing: 14) {
                PixelField(label: "X", crop: $draft, value: \.x) { $0.settingX($1, in: width) }
                PixelField(label: "Y", crop: $draft, value: \.y) { $0.settingY($1, in: height) }
                PixelField(label: "Width", crop: $draft, value: \.width) { $0.settingWidth($1, in: width) }
                PixelField(label: "Height", crop: $draft, value: \.height) { $0.settingHeight($1, in: height) }
                Spacer()
                Text("Frame: \(String(width))×\(String(height))").foregroundStyle(.secondary)
            }
            if let note {
                Text(note).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                Button("Whole Frame") { draft = whole }.disabled(draft == whole)
                Spacer()
                Button("Cancel", role: .cancel) { close() }.keyboardShortcut(.cancelAction)
                Button("Done") { done(draft == whole ? nil : draft); close() }.keyboardShortcut(.defaultAction)
            }
        }
        .padding(20)
        .frame(minWidth: 660, maxWidth: .infinity, minHeight: 310, maxHeight: .infinity)
        .task(id: Int(frame.rounded())) { await loadPreview(Int(frame.rounded())) }
    }

    private var note: String? {
        if let problem { return problem }
        if format == .dxv, header.pixelFormat == .dxt5, !draft.keepsBlocks(of: header) {
            return "Off the 4-pixel grid: Resolume frames are re-encoded, with a small quality loss. Dragging snaps to the grid."
        }
        return isBatch ? "The same region is exported from every sequence." : nil
    }

    // MARK: Preview

    private var preview: some View {
        ZStack(alignment: .topLeading) {
            FramePicture(image: image).equatable()
            Canvas { context, size in
                let r = viewRect(draft)
                var outside = Path(CGRect(origin: .zero, size: size))
                outside.addRect(r)
                context.fill(outside, with: .color(.black.opacity(0.6)), style: FillStyle(eoFill: true))
                context.stroke(Path(r.insetBy(dx: 0.5, dy: 0.5)), with: .color(.white), lineWidth: 1)
                if let hovered, hovered != draft {
                    let h = viewRect(hovered)
                    context.fill(Path(h), with: .color(.accentColor.opacity(0.2)))
                    context.stroke(Path(h.insetBy(dx: 1, dy: 1)), with: .color(.accentColor), lineWidth: 2)
                }
                for x in [r.minX, r.midX, r.maxX] {
                    for y in [r.minY, r.midY, r.maxY] where !(x == r.midX && y == r.midY) {
                        let knob = CGRect(x: min(max(x - 3.5, 0), size.width - 7), y: min(max(y - 3.5, 0), size.height - 7), width: 7, height: 7)
                        context.fill(Path(knob), with: .color(.white))
                        context.stroke(Path(knob), with: .color(.black.opacity(0.6)), lineWidth: 0.5)
                    }
                }
            }
        }
        .contentShape(Rectangle())
        // One gesture for both: a press that barely moves is a click.
        .gesture(DragGesture(minimumDistance: 0).onChanged(dragChanged).onEnded { g in
            if drag == nil, let region = region(at: g.startLocation) { draft = region; hovered = nil }
            drag = nil
        })
        .onContinuousHover { phase in
            guard case .active(let point) = phase, drag == nil else {
                if case .ended = phase { NSCursor.arrow.set(); hovered = nil }
                return
            }
            let handle = handle(at: point)
            hovered = handle == nil || handle == .move ? region(at: point) : nil
            if handle == nil, hovered != nil { NSCursor.pointingHand.set() } else { cursor(for: handle).set() }
        }
        .accessibilityLabel("Crop region \(draft.label)")
    }

    private func viewRect(_ c: CropRect) -> CGRect {
        CGRect(x: CGFloat(c.x) * scale, y: CGFloat(c.y) * scale, width: CGFloat(c.width) * scale, height: CGFloat(c.height) * scale)
    }

    /// The smallest picture around `p`.
    private func region(at p: CGPoint) -> CropRect? {
        regions.last { $0.contains(x: Int(p.x / scale), y: Int(p.y / scale)) }
    }

    /// What a press at `p` grabs; nil outside the region.
    private func handle(at p: CGPoint) -> CropRect.Handle? {
        let r = viewRect(draft), d = Self.grabDistance
        guard r.insetBy(dx: -d, dy: -d).contains(p) else { return nil }
        // On a small region the grab zones shrink, so its middle can still be moved.
        let dx = min(d, r.width / 4), dy = min(d, r.height / 4)
        var h: CropRect.Handle = []
        if p.x < r.minX + dx { h.insert(.left) } else if p.x > r.maxX - dx { h.insert(.right) }
        if p.y < r.minY + dy { h.insert(.top) } else if p.y > r.maxY - dy { h.insert(.bottom) }
        // Nothing to move while the region is the whole frame: a drag inside draws a new one.
        return h.isEmpty ? (draft == whole ? nil : .move) : h
    }

    private func cursor(for handle: CropRect.Handle?) -> NSCursor {
        switch handle {
        case nil: return .crosshair
        case .some(.move): return .openHand
        case .some(.left), .some(.right): return .resizeLeftRight
        case .some(.top), .some(.bottom): return .resizeUpDown
        default: return .crosshair   // corners
        }
    }

    private func dragChanged(_ g: DragGesture.Value) {
        guard drag != nil || hypot(g.translation.width, g.translation.height) >= 3 else { return }
        let start = drag ?? (draft, handle(at: g.startLocation))
        drag = start
        hovered = nil
        func pixel(_ v: CGFloat) -> Int { Int((v / scale).rounded()) }
        if let handle = start.handle {
            draft = start.from.dragged(handle, dx: pixel(g.translation.width), dy: pixel(g.translation.height), in: width, height)
        } else {
            draft = .spanning(pixel(g.startLocation.x), pixel(g.startLocation.y), pixel(g.location.x), pixel(g.location.y), in: width, height)
        }
    }

    private func loadPreview(_ index: Int) async {
        // Let a moving slider settle: a video wall frame takes a while to decode.
        if image != nil { try? await Task.sleep(for: .milliseconds(60)) }
        // One at a time: a wall frame takes hundreds of megabytes, and a detached task can't be cancelled.
        _ = await decoding?.result
        guard !Task.isCancelled, sequence.frames.indices.contains(index) else { return }
        let url = sequence.frames[index].url
        let task = Task.detached(priority: .userInitiated) { try Self.preview(url) }
        decoding = task
        let result = await task.result
        guard !Task.isCancelled else { return }
        switch result {
        case let .success((thumbnail, found)): image = thumbnail; regions = found; problem = nil
        case .failure(let error): regions = []; problem = "Could not preview \(url.lastPathComponent): \(error.localizedDescription)"
        }
    }

    /// The frame, reduced to `maxPreview`, and the pictures in it.
    private nonisolated static func preview(_ url: URL) throws -> (CGImage, [CropRect]) {
        let frame = try VBNImage.decodeRGBA(data: Data(contentsOf: url))
        return (try thumbnail(frame.cgImage()), RegionFinder.regions(in: frame))
    }

    private nonisolated static func thumbnail(_ full: CGImage) throws -> CGImage {
        let scale = min(1, maxPreview.width / CGFloat(full.width), maxPreview.height / CGFloat(full.height))
        let w = max(1, Int(CGFloat(full.width) * scale)), h = max(1, Int(CGFloat(full.height) * scale))
        guard scale < 1, let context = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                                                 space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                                 bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return full }
        context.interpolationQuality = .high
        context.draw(full, in: CGRect(x: 0, y: 0, width: w, height: h))
        return context.makeImage() ?? full
    }
}

/// The preview frame over a checkerboard. A view of its own, so moving the region doesn't redraw it.
private struct FramePicture: View, Equatable {
    let image: CGImage?

    nonisolated static func == (a: Self, b: Self) -> Bool { a.image === b.image }

    var body: some View {
        Canvas { context, size in
            context.fill(Path(CGRect(origin: .zero, size: size)), with: .color(Color(white: 0.32)))
            var squares = Path()
            for y in stride(from: 0, to: size.height, by: 8) {
                for x in stride(from: Int(y / 8) % 2 == 0 ? 0 : 8, to: size.width, by: 16) {
                    squares.addRect(CGRect(x: x, y: y, width: 8, height: 8))
                }
            }
            context.fill(squares, with: .color(Color(white: 0.4)))
            if let image { context.draw(Image(decorative: image, scale: 1), in: CGRect(origin: .zero, size: size)) }
        }
    }
}

/// A pixel value that applies as it is typed. Each edit starts from the region as it was when the field got
/// the focus, so passing through "9000" on the way to "900" doesn't shrink it for good.
private struct PixelField: View {
    let label: String
    @Binding var crop: CropRect
    let value: KeyPath<CropRect, Int>
    let apply: (CropRect, Int) -> CropRect
    @State private var text = ""
    @State private var before: CropRect?
    @FocusState private var focused: Bool

    var body: some View {
        HStack(spacing: 6) {
            Text(label)
            TextField(label, text: $text)
                .labelsHidden().multilineTextAlignment(.trailing).monospacedDigit().frame(width: 62)
                .focused($focused)
        }
        .onAppear { text = String(crop[keyPath: value]) }
        .onChange(of: focused) { _, now in
            before = now ? crop : nil
            text = String(crop[keyPath: value])
        }
        .onChange(of: text) { _, typed in
            guard focused, let v = Int(typed.trimmingCharacters(in: .whitespaces)), v != crop[keyPath: value] else { return }
            crop = apply(before ?? crop, v)
        }
        .onChange(of: crop) { _, now in
            // Changed by a drag or a button: show it, unless it echoes what is being typed.
            if !focused { text = String(now[keyPath: value]) }
            else if let b = before, Int(text).map({ apply(b, $0) }) != now { before = now; text = String(now[keyPath: value]) }
        }
    }
}
