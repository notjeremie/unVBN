import AVFoundation
import XCTest
@testable import VBNCore
@testable import VBNExport

/// Uncompressed `.vbn` (format 0, bytes R, G, B, A) filled with one straight-alpha colour.
private func solidVBN(width: Int, height: Int, rgba: (UInt8, UInt8, UInt8, UInt8)) -> Data {
    var payload = [UInt8]()
    payload.reserveCapacity(width * height * 4)
    for _ in 0 ..< width * height { payload += [rgba.0, rgba.1, rgba.2, rgba.3] }
    return makeVBN(width: width, height: height, format: 0, payload: payload)
}

final class ExportTests: XCTestCase {
    private var dir: URL!

    override func setUpWithError() throws {
        dir = FileManager.default.temporaryDirectory.appendingPathComponent("unvbn-tests-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws { try? FileManager.default.removeItem(at: dir) }

    /// Writes `count` frames `NAME_00000.vbn`… into `dir/seq/` and returns that sequence.
    private func makeSequence(_ name: String = "LOGO", count: Int, width: Int = 7, height: Int = 5,
                              color: (Int) -> (UInt8, UInt8, UInt8, UInt8) = { i in (UInt8(i * 20 % 256), 100, 50, 128) }) throws -> FrameSequence {
        let seqDir = dir.appendingPathComponent("seq-\(name)")
        try FileManager.default.createDirectory(at: seqDir, withIntermediateDirectories: true)
        for i in 0 ..< count {
            try solidVBN(width: width, height: height, rgba: color(i))
                .write(to: seqDir.appendingPathComponent(String(format: "%@_%05d.vbn", name, i)))
        }
        return try XCTUnwrap(FrameSequence.find(at: seqDir).first)
    }

    // MARK: sequence detection

    func testParseFrameNames() {
        XCTAssertEqual(FrameSequence.parse("NAME_00012.vbn")?.prefix, "NAME")
        XCTAssertEqual(FrameSequence.parse("NAME_00012.vbn")?.number, 12)
        XCTAssertEqual(FrameSequence.parse("Logo-3.VBN")?.prefix, "Logo")
        XCTAssertEqual(FrameSequence.parse("0042.vbn")?.prefix, "")
        XCTAssertNil(FrameSequence.parse("still.vbn"))
        XCTAssertNil(FrameSequence.parse("NAME_00012.png"))
    }

    func testFindGroupsSortsAndReportsGaps() throws {
        let data = solidVBN(width: 2, height: 2, rgba: (1, 2, 3, 4))
        for n in [10, 2, 1, 3, 5] { try data.write(to: dir.appendingPathComponent("A_\(String(format: "%05d", n)).vbn")) }
        try data.write(to: dir.appendingPathComponent("B_00000.vbn"))
        try data.write(to: dir.appendingPathComponent("still.vbn"))
        try Data("x".utf8).write(to: dir.appendingPathComponent("A_00004.png"))

        let all = try FrameSequence.find(at: dir)
        XCTAssertEqual(all.map(\.name), ["A", "B", "still"])
        let a = all[0]
        XCTAssertEqual(a.frames.map(\.number), [1, 2, 3, 5, 10])
        XCTAssertEqual(a.missingNumbers, [4, 6, 7, 8, 9])

        // A single frame finds its whole sequence.
        let fromFrame = try FrameSequence.find(at: dir.appendingPathComponent("A_00003.vbn"))
        XCTAssertEqual(fromFrame.count, 1)
        XCTAssertEqual(fromFrame[0].frames.count, 5)
    }

    func testFindErrors() {
        XCTAssertThrowsError(try FrameSequence.find(at: dir.appendingPathComponent("nope"))) {
            XCTAssertEqual($0 as? ExportError, .notFound(self.dir.appendingPathComponent("nope")))
        }
        XCTAssertThrowsError(try FrameSequence.find(at: dir)) { XCTAssertEqual($0 as? ExportError, .noFrames(self.dir)) }
    }

    // MARK: PNG

    func testPNGSequence() throws {
        let seq = try makeSequence(count: 3)
        let out = dir.appendingPathComponent("png")
        var progress: [Int] = []
        try SequenceExporter(sequence: seq, options: .init(format: .png), output: out).run(progress: { progress.append($0.done) })
        XCTAssertEqual(progress, [1, 2, 3])
        let names = try FileManager.default.contentsOfDirectory(atPath: out.path).sorted()
        XCTAssertEqual(names, ["LOGO_00000.png", "LOGO_00001.png", "LOGO_00002.png"])
        let src = try XCTUnwrap(CGImageSourceCreateWithURL(out.appendingPathComponent(names[1]) as CFURL, nil))
        let img = try XCTUnwrap(CGImageSourceCreateImageAtIndex(src, 0, nil))
        XCTAssertEqual(img.width, 7)
        XCTAssertEqual(img.height, 5)
        XCTAssertNotEqual(img.alphaInfo, .none)
    }

    // MARK: MP4

    /// Reads every frame of a movie as BGRA and returns the frame count, the first frame's centre pixel, size and duration.
    private func readMovie(_ url: URL) async throws -> (count: Int, pixel: [UInt8], size: CGSize, duration: Double) {
        let asset = AVURLAsset(url: url)
        let tracks = try await asset.loadTracks(withMediaType: .video)
        let track = try XCTUnwrap(tracks.first)
        let size = try await track.load(.naturalSize)
        let duration = try await asset.load(.duration).seconds
        let reader = try AVAssetReader(asset: asset)
        let out = AVAssetReaderTrackOutput(track: track, outputSettings: [
            kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
        ])
        reader.add(out)
        XCTAssertTrue(reader.startReading())
        var count = 0
        var pixel: [UInt8] = []
        while let sample = out.copyNextSampleBuffer() {
            guard let buf = CMSampleBufferGetImageBuffer(sample) else { continue }
            if count == 0 {
                CVPixelBufferLockBaseAddress(buf, .readOnly)
                let p = CVPixelBufferGetBaseAddress(buf)!.assumingMemoryBound(to: UInt8.self)
                // Sample the middle of the frame (codecs smear edges).
                let y = CVPixelBufferGetHeight(buf) / 2, x = CVPixelBufferGetWidth(buf) / 2
                let o = y * CVPixelBufferGetBytesPerRow(buf) + x * 4
                pixel = [p[o], p[o + 1], p[o + 2], p[o + 3]]
                CVPixelBufferUnlockBaseAddress(buf, .readOnly)
            }
            count += 1
        }
        return (count, pixel, size, duration)
    }

    func testMP4FlattensOntoBackgroundAndPadsToEven() async throws {
        // Colour (200,100,50) at alpha 128 flattened over white.
        let seq = try makeSequence(count: 10, width: 64, height: 48) { _ in (200, 100, 50, 128) }
        let out = dir.appendingPathComponent("out.mp4")
        try SequenceExporter(sequence: seq, options: .init(format: .mp4, fps: 50, background: .init(r: 255, g: 255, b: 255)),
                             output: out).run()
        let movie = try await readMovie(out)
        XCTAssertEqual(movie.count, 10)
        XCTAssertEqual(movie.duration, 0.2, accuracy: 0.001)
        // Expected over white: 200*.502+255*.498 ≈ 227, 100→178, 50→152. BGRA order; lossy, so ±8.
        XCTAssertEqual(Double(movie.pixel[2]), 227, accuracy: 8)
        XCTAssertEqual(Double(movie.pixel[1]), 178, accuracy: 8)
        XCTAssertEqual(Double(movie.pixel[0]), 152, accuracy: 8)

        let odd = try makeSequence("ODD", count: 2, width: 7, height: 5)
        let oddOut = dir.appendingPathComponent("odd.mp4")
        try SequenceExporter(sequence: odd, options: .init(format: .mp4), output: oddOut).run()
        let oddMovie = try await readMovie(oddOut)
        XCTAssertEqual(oddMovie.size, CGSize(width: 8, height: 6))
    }

    func testFractionalFrameRate() async throws {
        let seq = try makeSequence(count: 30, width: 16, height: 16)
        let out = dir.appendingPathComponent("ntsc.mp4")
        try SequenceExporter(sequence: seq, options: .init(format: .mp4, fps: 29.97), output: out).run()
        let movie = try await readMovie(out)
        XCTAssertEqual(movie.duration, 30 / 29.97, accuracy: 0.001)
    }

    // MARK: WebM

    func testWebM() throws {
        guard let ffmpeg = FFmpeg.locate() else { throw XCTSkip("no ffmpeg") }
        let seq = try makeSequence(count: 10, width: 64, height: 48)
        let out = dir.appendingPathComponent("out.webm")
        try SequenceExporter(sequence: seq, options: .init(format: .webm), output: out, ffmpeg: ffmpeg).run()
        let head = try [UInt8](Data(contentsOf: out).prefix(4))
        XCTAssertEqual(head, [0x1A, 0x45, 0xDF, 0xA3], "EBML magic")
    }

    func testWebMWithoutFFmpegFails() throws {
        let seq = try makeSequence(count: 1)
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .webm),
                                                  output: dir.appendingPathComponent("x.webm"), ffmpeg: nil).run()) {
            XCTAssertEqual($0 as? ExportError, .ffmpegMissing)
        }
    }

    func testFFmpegFailureIsReported() throws {
        // /usr/bin/false exits 1 immediately: must surface as ffmpegFailed, not crash on SIGPIPE.
        let seq = try makeSequence(count: 40, width: 256, height: 256)
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .webm),
                                                  output: dir.appendingPathComponent("x.webm"),
                                                  ffmpeg: URL(fileURLWithPath: "/usr/bin/false")).run()) { error in
            guard case .ffmpegFailed = error as? ExportError else { return XCTFail("\(error)") }
        }
    }

    // MARK: crop

    /// 8×8 frame whose red is 10 × column and green 10 × row (upright), at the given alpha.
    private func gradientVBN(alpha: UInt8 = 255) -> Data {
        var payload = [UInt8]()
        for stored in 0 ..< 8 { for x in 0 ..< 8 { payload += [UInt8(x * 10), UInt8((7 - stored) * 10), 0, alpha] } }
        return makeVBN(width: 8, height: 8, format: 0, payload: payload)
    }

    func testCroppedImageIsTheUprightRegion() throws {
        let image = try VBNImage(VBNPayload(data: gradientVBN()), x: 3, y: 2, width: 4, height: 5)
        XCTAssertEqual([image.width, image.height, image.rgba.count], [4, 5, 80])
        XCTAssertEqual(Array(image.rgba[0 ..< 4]), [30, 20, 0, 255])
        XCTAssertEqual(Array(image.rgba[76 ..< 80]), [60, 60, 0, 255])
    }

    /// Decoding a region of a DXT5 frame gives the same pixels as decoding it all.
    func testDXT5RegionMatchesTheWholeFrame() throws {
        var random = SystemRandomNumberGenerator()
        let w = 23, h = 18
        let blocks = (0 ..< BC3.payloadSize(width: w, height: h)).map { _ in UInt8.random(in: 0 ... 255, using: &random) }
        let file = try VBNPayload(data: makeVBN(width: w, height: h, format: 3, payload: blocks))
        let whole = try VBNImage(file)
        for (x, y, rw, rh) in [(0, 0, 23, 18), (5, 3, 9, 7), (22, 17, 1, 1), (4, 2, 8, 4), (0, 17, 23, 1)] {
            let region = try VBNImage(file, x: x, y: y, width: rw, height: rh)
            let expected = (y ..< y + rh).flatMap { whole.rgba[($0 * w + x) * 4 ..< ($0 * w + x + rw) * 4] }
            XCTAssertEqual(region.rgba, expected, "\(rw)×\(rh) at \(x), \(y)")
        }
    }

    func testCropAppliesToEveryFormat() async throws {
        let seq = try makeSequence(count: 2, width: 64, height: 48)
        let crop = CropRect(x: 10, y: 6, width: 32, height: 20)
        let png = dir.appendingPathComponent("crop")
        try SequenceExporter(sequence: seq, options: .init(format: .png, crop: crop), output: png).run()
        let src = try XCTUnwrap(CGImageSourceCreateWithURL(png.appendingPathComponent("LOGO_00001.png") as CFURL, nil))
        let img = try XCTUnwrap(CGImageSourceCreateImageAtIndex(src, 0, nil))
        XCTAssertEqual([img.width, img.height], [32, 20])
        let mp4 = dir.appendingPathComponent("crop.mp4")
        try SequenceExporter(sequence: seq, options: .init(format: .mp4, crop: crop), output: mp4).run()
        let movie = try await readMovie(mp4)
        XCTAssertEqual(movie.size, CGSize(width: 32, height: 20))
    }

    func testCropOutsideFails() throws {
        let seq = try makeSequence(count: 1, width: 8, height: 8)
        let out = dir.appendingPathComponent("p")
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .png, crop: .init(x: 4, y: 0, width: 5, height: 8)),
                                                  output: out).run()) {
            XCTAssertEqual($0 as? ExportError, .cropOutside(crop: "5×8 at 4, 0", size: "8×8"))
        }
        XCTAssertFalse(FileManager.default.fileExists(atPath: out.path))
    }

    func testCropParsing() {
        XCTAssertEqual(CropRect("1920x1080+40+20"), CropRect(x: 40, y: 20, width: 1920, height: 1080))
        for bad in ["", "1920x1080", "1920x1080+1", "0x10+0+0", "10x10-1+0", "10x10+0+0+0", "ax10+0+0", "x10+0+0", "10x10+ 1+0"] {
            XCTAssertNil(CropRect(bad), bad)
        }
    }

    func testRegionsAreFoundBetweenBlackAndTransparency() throws {
        // A wall frame: a large picture with a black hole and a detached speck, a small one, and faint noise.
        let w = 203, h = 101
        var up = [[UInt8]](repeating: [0, 0, 0, 255], count: w * h)
        func fill(_ r: CropRect, _ c: [UInt8]) { for y in r.y ..< r.y + r.height { for x in r.x ..< r.x + r.width { up[y * w + x] = c } } }
        let big = CropRect(x: 0, y: 3, width: 181, height: 50), small = CropRect(x: 122, y: 70, width: 79, height: 31)
        fill(big, [90, 80, 70, 255]); fill(.init(x: 40, y: 10, width: 60, height: 30), [0, 0, 0, 255])
        fill(.init(x: 60, y: 20, width: 20, height: 5), [255, 255, 255, 255])   // inside the hole: part of the big one
        fill(small, [0, 0, 60, 255])
        fill(.init(x: 5, y: 80, width: 6, height: 6), [255, 0, 0, 255])         // speck
        fill(.init(x: 40, y: 60, width: 50, height: 35), [9, 9, 9, 255])        // nearly black
        fill(.init(x: 95, y: 65, width: 20, height: 30), [255, 255, 255, 5])    // nearly transparent
        let stored = (0 ..< h).reversed().flatMap { y in up[y * w ..< (y + 1) * w].flatMap { $0 } }
        let file = try VBNPayload(data: makeVBN(width: w, height: h, format: 0, payload: stored))
        XCTAssertEqual(RegionFinder.regions(in: try VBNImage(file)), [big, small])
        XCTAssertEqual(RegionFinder.regions(in: try VBNImage(file, x: 0, y: 55, width: 30, height: 20)), [])
    }

    func testCropEditing() {
        let c = CropRect(x: 100, y: 40, width: 200, height: 100)   // in a 436×180 frame
        func drag(_ h: CropRect.Handle, _ dx: Int, _ dy: Int) -> CropRect { c.dragged(h, dx: dx, dy: dy, in: 436, 180) }
        XCTAssertEqual(drag(.move, 9, -7), CropRect(x: 108, y: 32, width: 200, height: 100))
        XCTAssertEqual(drag(.move, 999, 999), CropRect(x: 236, y: 80, width: 200, height: 100), "stays in the frame")
        XCTAssertEqual(drag([.left, .top], -999, 21), CropRect(x: 0, y: 60, width: 300, height: 80))
        XCTAssertEqual(drag([.right, .bottom], 999, -5), CropRect(x: 100, y: 40, width: 336, height: 96))
        XCTAssertEqual(drag(.left, 999, 0).width, 4, "never collapses")
        XCTAssertEqual(c.settingX(400, in: 436), CropRect(x: 400, y: 40, width: 36, height: 100))
        XCTAssertEqual(c.settingWidth(9999, in: 436).width, 336)
        XCTAssertEqual(CropRect.spanning(301, 99, 98, -5, in: 436, 180), CropRect(x: 100, y: 0, width: 200, height: 100))
        // Odd heights: blocks are counted from the bottom.
        for (h, dy) in [(181, 7), (182, 30), (90, 3)] {
            XCTAssertTrue(CropRect(x: 0, y: 0, width: 20, height: h).dragged(.top, dx: 0, dy: dy, in: 436, h).isOnBlockGrid(frameHeight: h))
        }
        // Any drag, in frames of any size, stays inside and keeps at least one pixel.
        for (w, h) in [(1, 1), (3, 2), (7, 5), (436, 180)] {
            for handle: CropRect.Handle in [.move, .left, .right, .top, .bottom, [.left, .top], [.right, .bottom]] {
                for d in [-500, -3, 0, 1, 2, 500] {
                    let r = CropRect(x: 0, y: 0, width: w, height: h).dragged(handle, dx: d, dy: d, in: w, h)
                    XCTAssertTrue(r.fits(width: w, height: h), "\(r) in \(w)×\(h)")
                    XCTAssertTrue(CropRect.spanning(d, d, w / 2, h, in: w, h).fits(width: w, height: h))
                }
            }
        }
    }

    // MARK: DXV

    /// Undoes `DXV.packDXT1` / `packDXT5`, written from the stream's description.
    private func unpack(_ s: [UInt8], count: Int, dxt5: Bool) -> [UInt8] {
        var out = [UInt8](), at = 0, word: UInt32 = 0, left = 0
        func take(_ n: Int) -> [UInt8] { defer { at += n }; return Array(s[at ..< at + n]) }
        func u16() -> Int { let b = take(2); return Int(b[0]) | Int(b[1]) << 8 }
        func op() -> UInt32 {
            if left == 0 { word = take(4).reversed().reduce(0) { $0 << 8 | UInt32($1) }; left = 16 }
            defer { word >>= 2; left -= 1 }
            return word & 3
        }
        func runLength() -> Int {
            var n = Int(take(1)[0])
            if n == 255 { while true { let v = u16(); n += v; if v != 0xFFFF { break } } }
            return n
        }
        let block = dxt5 ? 16 : 8
        func copy(_ blocks: Int, _ n: Int) { let from = out.count - blocks * block; out += Array(out[from ..< from + n]) }
        func distance(_ o: UInt32) -> Int { o == 1 ? 1 : o == 2 ? Int(take(1)[0]) + 2 : u16() + 0x102 }
        func colours() {
            let o = op()
            if o != 0 { return copy(distance(o), 8) }
            for _ in 0 ..< 2 { let o = op(); if o != 0 { copy(distance(o), 4) } else { out += take(4) } }
        }
        out += take(block)
        var run = 0
        while out.count < count {
            if dxt5 {
                if run > 0 { run -= 1; copy(1, 8) } else {
                    switch op() {
                    case 0: for _ in 0 ... runLength() { copy(1, 16) }; continue
                    case 1: run = runLength(); copy(1, 8)
                    case 2: copy(u16() + 2, 8)
                    default: out += take(8)
                    }
                }
            }
            colours()
        }
        XCTAssertEqual(at, s.count, "whole stream read")
        return out
    }

    func testDXVPackingRoundTrips() {
        var rng = SystemRandomNumberGenerator()
        // Few distinct values make long matches, many make literals; the long runs need extended counts.
        for (variety, blocks) in [(1, 70_000), (2, 3000), (40, 5000), (256, 90_000)] {
            for dxt5 in [false, true] {
                var tex = [UInt8]()
                for _ in 0 ..< blocks * (dxt5 ? 4 : 2) { let v = UInt8(Int.random(in: 0 ..< variety, using: &rng)); tex += [v, 0, v ^ 1, 7] }
                let packed = dxt5 ? DXV.packDXT5(tex) : DXV.packDXT1(tex)
                XCTAssertTrue(unpack(packed, count: tex.count, dxt5: dxt5) == tex, "variety \(variety), dxt5 \(dxt5)")
            }
        }
    }

    /// A 16×16 DXT5 frame of one repeated block.
    private func blockVBN(_ block: [UInt8]) -> Data {
        makeVBN(width: 16, height: 16, format: 3, payload: (0 ..< 16).flatMap { _ in block })
    }

    func testDXVKeepsOpaqueBlocksAndPremultipliesTheOthers() throws {
        let whole = CropRect(x: 0, y: 0, width: 16, height: 16)
        // Endpoint 0 < endpoint 1: legal in DXT5, but DXT1 would read it as three colours plus transparent.
        let colour: [UInt8] = [0x00, 0x10, 0x00, 0xF8, 0b00_01_10_11, 0x55, 0xAA, 0xFF]
        let opaque = try VBNPayload(data: blockVBN([255, 255, 0, 0, 0, 0, 0, 0] + colour))
        let dxt1 = try DXV.texture(opaque, crop: whole, alpha: false)
        // Endpoints swapped, indices renumbered, rows upside down.
        XCTAssertEqual(Array(dxt1[0 ..< 8]), [0x00, 0xF8, 0x00, 0x10, 0xFF ^ 0x55, 0xAA ^ 0x55, 0x00, 0b00_01_10_11 ^ 0x55])
        XCTAssertTrue(DXV.isOpaque(opaque, crop: whole))

        // Half-transparent white: alpha copied, colour premultiplied to grey 128.
        let half = try VBNPayload(data: blockVBN([128, 128, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0]))
        XCTAssertFalse(DXV.isOpaque(half, crop: whole))
        XCTAssertNil(try DXV.packet(half, crop: whole, alpha: false))
        let dxt5 = try DXV.texture(half, crop: whole, alpha: true)
        XCTAssertEqual(dxt5[0], 128)
        let rgba = try BC3.decode(dxt5, width: 16, height: 16)
        for c in 0 ..< 3 { XCTAssertEqual(Double(rgba[c]), 128, accuracy: 2) }
    }

    func testDXVMovieSizeAndAlpha() async throws {
        // Frame 3 of 9 is transparent, which the three frames checked first don't show.
        let seq = try makeSequence(count: 9, width: 50, height: 30) { i in (200, 100, 50, i == 3 ? 100 : 255) }
        let out = dir.appendingPathComponent("a.mov")
        var progress: [Int] = []
        try SequenceExporter(sequence: seq, options: .init(format: .dxv, fps: 25), output: out).run(progress: { progress.append($0.done) })
        XCTAssertEqual(progress.last, 9)
        XCTAssertEqual(progress, Array(Set(progress)).sorted(), "progress never goes back")
        XCTAssertEqual(try Data(contentsOf: out)[36 ..< 40], Data("5TXD".utf8), "restarted with alpha")
        let track = try await AVURLAsset(url: out).loadTracks(withMediaType: .video).first
        let video = try XCTUnwrap(track)
        let (size, range, formats) = try await video.load(.naturalSize, .timeRange, .formatDescriptions)
        XCTAssertEqual(size, CGSize(width: 50, height: 30))
        XCTAssertEqual(range.duration.seconds, 9.0 / 25, accuracy: 0.0001)
        XCTAssertEqual(formats.first.map(CMFormatDescriptionGetMediaSubType), 0x4458_4433, "DXD3")

        let opaque = try makeSequence("SOLID", count: 2, width: 50, height: 30) { _ in (200, 100, 50, 255) }
        let solid = dir.appendingPathComponent("b.mov")
        try SequenceExporter(sequence: opaque, options: .init(format: .dxv), output: solid).run()
        XCTAssertEqual(try Data(contentsOf: solid)[36 ..< 40], Data("1TXD".utf8))
    }

    // MARK: errors

    func testCancelRemovesPartialOutput() throws {
        let seq = try makeSequence(count: 30, width: 16, height: 16)
        let out = dir.appendingPathComponent("cancel.mp4")
        var done = 0
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .mp4), output: out)
            .run(progress: { done = $0.done }, isCancelled: { done >= 3 })) {
            XCTAssertEqual($0 as? ExportError, .cancelled)
        }
        XCTAssertFalse(FileManager.default.fileExists(atPath: out.path))
    }

    func testBatchContinuesAfterFailureAndCountsAllFrames() throws {
        let a = try makeSequence("A", count: 4), bad = try makeSequence("BAD", count: 3), c = try makeSequence("C", count: 5)
        try Data("not a vbn".utf8).write(to: bad.frames[1].url)
        let jobs = [a, bad, c].map { (sequence: $0, output: dir.appendingPathComponent($0.name, isDirectory: true)) }
        var events: [String] = [], overall: [Int] = []
        let result = BatchExporter(jobs: jobs, options: .init(format: .png)).run { event in
            switch event {
            case .started(let i): events.append("start \(i)")
            case let .progress(_, o, _): overall.append(o.done); XCTAssertEqual(o.total, 12)
            case let .finished(i, error): events.append("end \(i)" + (error == nil ? "" : " failed"))
            }
        }
        XCTAssertEqual(events, ["start 0", "end 0", "start 1", "end 1 failed", "start 2", "end 2"])
        XCTAssertEqual(result.exported, [jobs[0].output, jobs[2].output])
        XCTAssertEqual(result.failures.map(\.sequence.name), ["BAD"])
        XCTAssertFalse(result.cancelled)
        XCTAssertEqual(overall, overall.sorted(), "batch progress never goes back")
        XCTAssertEqual(overall.last, 12)
    }

    func testBatchCancelStopsTheRest() throws {
        let a = try makeSequence("A", count: 4), b = try makeSequence("B", count: 30, width: 16, height: 16)
        let jobs = [a, b].map { (sequence: $0, output: dir.appendingPathComponent($0.name + ".mp4")) }
        var done = 0
        let result = BatchExporter(jobs: jobs, options: .init(format: .mp4)).run({ event in
            if case let .progress(_, o, _) = event { done = o.done }
        }, isCancelled: { done >= 8 })
        XCTAssertTrue(result.cancelled)
        XCTAssertEqual(result.exported, [jobs[0].output])
        XCTAssertTrue(result.failures.isEmpty)
    }

    func testSizeMismatch() throws {
        let seq = try makeSequence(count: 3, width: 8, height: 8)
        try solidVBN(width: 4, height: 4, rgba: (0, 0, 0, 255)).write(to: seq.frames[2].url)
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .png),
                                                  output: dir.appendingPathComponent("p")).run()) {
            XCTAssertEqual($0 as? ExportError, .sizeMismatch(frame: "LOGO_00002.vbn", expected: "8×8", got: "4×4"))
        }
    }

    func testInvalidFPS() throws {
        let seq = try makeSequence(count: 1)
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .png, fps: 0),
                                                  output: dir.appendingPathComponent("p")).run())
    }

    func testBatchOutputsNeverCollide() {
        func seq(_ name: String, _ folder: String) -> FrameSequence {
            FrameSequence(name: name, directory: URL(fileURLWithPath: "/in/\(folder)"), frames: [])
        }
        let sequences = [seq("LOGO", "a"), seq("Intro", "b"), seq("logo", "c"), seq("LOGO", "a")]
        let out = URL(fileURLWithPath: "/out")
        XCTAssertEqual(ExportFormat.webm.batchOutputs(for: sequences, in: out).map(\.lastPathComponent),
                       ["LOGO (a).webm", "Intro.webm", "logo (c).webm", "LOGO (a) 2.webm"])
        XCTAssertEqual(ExportFormat.png.batchOutputs(for: [seq("Intro", "b")], in: out).map(\.path), ["/out/Intro_png"])
        // Next to each folder: only sequences that end up in the same place are told apart.
        let elsewhere = FrameSequence(name: "LOGO", directory: URL(fileURLWithPath: "/other/d"), frames: [])
        XCTAssertEqual(ExportFormat.mp4.defaultOutputs(for: [seq("LOGO", "a"), elsewhere, seq("LOGO", "b")]).map(\.path),
                       ["/in/LOGO (a).mp4", "/other/LOGO.mp4", "/in/LOGO (b).mp4"])
    }

    func testOptionsHelpers() {
        XCTAssertEqual(RGBColor(hex: "#FF8000"), RGBColor(r: 255, g: 128, b: 0))
        XCTAssertEqual(RGBColor(hex: "00ff00"), RGBColor(r: 0, g: 255, b: 0))
        XCTAssertNil(RGBColor(hex: "#12345"))
        XCTAssertEqual(FFmpeg.fpsString(50), "50")
        XCTAssertEqual(FFmpeg.fpsString(29.97), "29.97")
        XCTAssertEqual(FFmpeg.fpsString(23.976), "23.976")
    }

    func testProgressMaths() {
        let early = ExportProgress(done: 5, total: 750, elapsed: 0.1)
        XCTAssertNil(early.framesPerSecond, "no rate during the first 0.3 s")
        XCTAssertNil(early.remaining)
        let mid = ExportProgress(done: 375, total: 750, elapsed: 3)
        XCTAssertEqual(mid.percent, 50)
        XCTAssertEqual(mid.fraction, 0.5)
        XCTAssertEqual(mid.framesPerSecond, 125)
        XCTAssertEqual(mid.remaining, 3)
        XCTAssertEqual(ExportProgress.formatDuration(2.2), "3 s")
        XCTAssertEqual(ExportProgress.formatDuration(65), "1 min 05 s")
    }

    func testCorruptFrameReportsDecodeError() throws {
        let seq = try makeSequence(count: 3, width: 8, height: 8)
        try Data("not a vbn".utf8).write(to: seq.frames[1].url)
        XCTAssertThrowsError(try SequenceExporter(sequence: seq, options: .init(format: .png),
                                                  output: dir.appendingPathComponent("p")).run()) { error in
            guard case .decodeFailed(let frame, _) = error as? ExportError else { return XCTFail("\(error)") }
            XCTAssertEqual(frame, "LOGO_00001.vbn")
        }
    }
}
