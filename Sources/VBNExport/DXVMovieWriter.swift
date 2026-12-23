import Foundation

/// Writes DXV packets into a QuickTime movie with one video track.
final class DXVMovieWriter: ExportTarget {
    private let output: URL
    private let file: FileHandle
    private let width: Int, height: Int, alpha: Bool
    /// 1000 ticks per frame: 50 fps -> timescale 50000, 29.97 -> 29970.
    private let timescale: Int
    private var sizes: [Int] = [], offsets: [Int] = []
    private var position = 0
    private static let mdatSizeOffset = 28

    init(output: URL, fps: Double, width: Int, height: Int, alpha: Bool) throws {
        self.output = output; self.width = width; self.height = height; self.alpha = alpha
        timescale = Int((fps * 1000).rounded())
        try? FileManager.default.removeItem(at: output)
        try Data().write(to: output)
        file = try FileHandle(forWritingTo: output)
        var head = Atom("ftyp") { $0.text("qt  "); $0.u32(0x200); $0.text("qt  ") }.data
        // 64-bit size, filled in by `finish`: a video wall easily passes 4 GB.
        head.u32(1); head.text("mdat"); head.u64(0)
        try write(head)
    }

    func append(_ packet: [UInt8]) throws {
        offsets.append(position); sizes.append(packet.count)
        try packet.withUnsafeBytes { try file.write(contentsOf: $0) }
        position += packet.count
    }

    func finish() throws {
        let mdatSize = position - (Self.mdatSizeOffset - 8)
        try write(moov())
        try file.seek(toOffset: UInt64(Self.mdatSizeOffset))
        var size = Data(); size.u64(mdatSize)
        try file.write(contentsOf: size)
        try file.close()
    }

    func abort() {
        try? file.close()
        try? FileManager.default.removeItem(at: output)
    }

    private func write(_ data: Data) throws { try file.write(contentsOf: data); position += data.count }

    private func moov() -> Data {
        let count = sizes.count, duration = count * 1000
        let handler = { (type: String, subtype: String, name: String) in
            Atom("hdlr") { $0.u32(0); $0.text(type); $0.text(subtype); $0.zeros(12); $0.pascal(name) }
        }
        let description = Atom("DXD3") {
            $0.zeros(6); $0.u16(1)                                   // data reference
            $0.zeros(8); $0.u32(0x200); $0.u32(0x200)                // version, vendor, qualities
            $0.u16(self.width); $0.u16(self.height)
            $0.u32(0x48_0000); $0.u32(0x48_0000); $0.u32(0); $0.u16(1)   // 72 dpi, one frame per sample
            $0.pascal("Resolume DXV 3", field: 32)
            $0.u16(self.alpha ? 32 : 24); $0.u16(0xFFFF)             // depth, no colour table
            $0.atom("pasp") { $0.u32(1); $0.u32(1) }
        }
        let samples = Atom("stbl") {
            $0.atom("stsd") { $0.u32(0); $0.u32(1); $0.atom(description) }
            $0.atom("stts") { $0.u32(0); $0.u32(1); $0.u32(count); $0.u32(1000) }
            $0.atom("stsc") { $0.u32(0); $0.u32(1); $0.u32(1); $0.u32(1); $0.u32(1) }
            $0.atom("stsz") { for v in [0, 0, count] + self.sizes { $0.u32(v) } }
            $0.atom("co64") { $0.u32(0); $0.u32(count); for v in self.offsets { $0.u64(v) } }
        }
        let media = Atom("minf") {
            $0.atom("vmhd") { $0.u32(1); $0.zeros(8) }
            $0.atom(handler("dhlr", "url ", "DataHandler"))
            $0.atom("dinf") { $0.atom("dref") { $0.u32(0); $0.u32(1); $0.atom("url ") { $0.u32(1) } } }
            $0.atom(samples)
        }
        return Atom("moov") {
            $0.atom("mvhd") {
                $0.zeros(12); $0.u32(self.timescale); $0.u32(duration)
                $0.u32(0x10000); $0.u16(0x100); $0.zeros(10); $0.identityMatrix(); $0.zeros(24); $0.u32(2)
            }
            $0.atom("trak") {
                $0.atom("tkhd") {
                    $0.u32(3); $0.zeros(8); $0.u32(1); $0.zeros(4); $0.u32(duration); $0.zeros(16); $0.identityMatrix()
                    $0.u32(self.width << 16); $0.u32(self.height << 16)
                }
                $0.atom("mdia") {
                    $0.atom("mdhd") { $0.zeros(12); $0.u32(self.timescale); $0.u32(duration); $0.u16(0x7FFF); $0.u16(0) }
                    $0.atom(handler("mhlr", "vide", "VideoHandler"))
                    $0.atom(media)
                }
            }
        }.data
    }
}

/// A QuickTime atom: size, type, contents.
private struct Atom {
    let data: Data
    init(_ type: String, _ build: (inout Data) -> Void) {
        var body = Data()
        build(&body)
        var d = Data()
        d.u32(body.count + 8); d.text(type); d.append(body)
        data = d
    }
}

/// Big-endian fields.
private extension Data {
    mutating func u16(_ v: Int) { append(contentsOf: [UInt8(truncatingIfNeeded: v >> 8), UInt8(truncatingIfNeeded: v)]) }
    mutating func u32(_ v: Int) { u16(v >> 16); u16(v) }
    mutating func u64(_ v: Int) { u32(v >> 32); u32(v) }
    mutating func text(_ s: String) { append(contentsOf: s.utf8) }
    mutating func zeros(_ n: Int) { append(Data(count: n)) }
    mutating func atom(_ a: Atom) { append(a.data) }
    mutating func atom(_ type: String, _ build: (inout Data) -> Void) { atom(Atom(type, build)) }
    /// Length-prefixed string, padded to `field` bytes when given.
    mutating func pascal(_ s: String, field: Int = 0) {
        append(UInt8(s.utf8.count)); text(s)
        zeros(Swift.max(0, field - 1 - s.utf8.count))
    }
    mutating func identityMatrix() { for v in [0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x4000_0000] { u32(v) } }
}
