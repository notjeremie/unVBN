// Export tests, ported from Tests/VBNExportTests. The sequence, naming and batch tests are portable (they run
// on macOS too, with a recording sink); on Windows the real encoders are tested as well (export_test_win.cpp).
#include <algorithm>
#include <mutex>

#include "../src/app/crop_view.h"
#include "../src/export/dxv.h"
#include "../src/export/yuv.h"
#include "export_test_util.h"

using namespace et;
using vbnx::Error;
using vbnx::Format;

#ifdef _WIN32
void runWindowsEncoderTests();
#endif

namespace {

/// Records what it is given; `abort` deletes the output marker so tests can see it ran.
struct RecordingSink : vbnx::FrameSink {
    struct Log {
        std::mutex lock;
        std::vector<std::string> frames;
        bool finished = false, aborted = false;
    };
    std::shared_ptr<Log> log;
    bool concurrent;
    RecordingSink(std::shared_ptr<Log> log, bool concurrent) : log(std::move(log)), concurrent(concurrent) {}
    bool acceptsConcurrentFrames() const override { return concurrent; }
    void append(const vbn::Image&, const vbnx::Frame& f) override {
        std::lock_guard<std::mutex> g(log->lock);
        log->frames.push_back(vbnx::utf8(f.path.filename()));
    }
    void finish() override { log->finished = true; }
    void abort() noexcept override { log->aborted = true; }
};

vbnx::SinkFactory recorder(std::shared_ptr<RecordingSink::Log> log, bool concurrent = false) {
    return [log, concurrent](const vbnx::Options&, const fs::path&, uint32_t, uint32_t) {
        return std::make_unique<RecordingSink>(log, concurrent);
    };
}

std::vector<std::string> names(const std::vector<fs::path>& paths) {
    std::vector<std::string> out;
    for (const auto& p : paths) out.push_back(vbnx::utf8(p.filename()));
    return out;
}

void testParseFrameNames() {
    auto p = vbnx::parseFrameName("NAME_00012.vbn");
    CHECK(p && p->prefix == "NAME" && p->number == 12, "NAME_00012");
    p = vbnx::parseFrameName("Logo-3.VBN");
    CHECK(p && p->prefix == "Logo" && p->number == 3, "Logo-3.VBN");
    p = vbnx::parseFrameName("0042.vbn");
    CHECK(p && p->prefix.empty() && p->number == 42, "0042.vbn");
    CHECK(!vbnx::parseFrameName("still.vbn"), "still.vbn has no number");
    CHECK(!vbnx::parseFrameName("NAME_00012.png"), "not a .vbn");
    CHECK(!vbnx::parseFrameName("NAME_0123456789.vbn"), "more than 9 digits");
}

void testNaturalOrder() {
    CHECK(vbnx::naturalLess("Logo 2", "Logo 10"), "2 < 10");
    CHECK(!vbnx::naturalLess("Logo 10", "Logo 2"), "10 > 2");
    CHECK(vbnx::naturalLess("alpha", "Beta"), "case-insensitive");
    CHECK(vbnx::naturalLess("a", "ab"), "prefix first");
}

void testFindGroupsSortsAndReportsGaps() {
    TempDir dir;
    const Bytes data = solidVBN(2, 2, {1, 2, 3, 4});
    for (int n : {10, 2, 1, 3, 5}) {
        char name[32];
        std::snprintf(name, sizeof name, "A_%05d.vbn", n);
        writeFile(dir.path / name, data);
    }
    writeFile(dir.path / "B_00000.vbn", data);
    writeFile(dir.path / "still.vbn", data);
    writeFile(dir.path / "A_00004.png", {'x'});
    writeFile(dir.path / "._A_00004.vbn", {'x'});  // AppleDouble file from a Mac: skipped

    const auto all = vbnx::findSequences(dir.path);
    CHECK(all.size() == 3 && all[0].name == "A" && all[1].name == "B" && all[2].name == "still", "sequence names");
    std::vector<long> numbers;
    for (const auto& f : all[0].frames) numbers.push_back(f.number.value_or(-1));
    CHECK((numbers == std::vector<long>{1, 2, 3, 5, 10}), "frames sorted by number");
    CHECK((all[0].missingNumbers() == std::vector<long>{4, 6, 7, 8, 9}), "missing numbers");
    CHECK(all[1].missingNumbers().empty(), "no gaps");

    const auto fromFrame = vbnx::findSequences(dir.path / "A_00003.vbn");
    CHECK(fromFrame.size() == 1 && fromFrame[0].frames.size() == 5, "a frame finds its whole sequence");
    const auto trailing = vbnx::findSequences(fs::path(vbnx::utf8(dir.path) + "/"));
    CHECK(trailing.size() == 3 && trailing[0].directory.filename() == dir.path.filename(), "trailing separator");
}

void testFindErrors() {
    TempDir dir;
    expectError(Error::Kind::notFound, [&] { vbnx::findSequences(dir.path / "nope"); }, "missing path");
    expectError(Error::Kind::noFrames, [&] { vbnx::findSequences(dir.path); }, "empty folder");
}

void testBatchOutputsNeverCollide() {
    auto seq = [](const std::string& name, const std::string& folder) {
        return vbnx::Sequence{name, fs::path("/in") / folder, {}};
    };
    const std::vector<vbnx::Sequence> sequences{seq("LOGO", "a"), seq("Intro", "b"), seq("logo", "c"), seq("LOGO", "a")};
    const fs::path out("/out");
    CHECK((names(vbnx::batchOutputs(Format::webm, sequences, out)) ==
           std::vector<std::string>{"LOGO (a).webm", "Intro.webm", "logo (c).webm", "LOGO (a) 2.webm"}),
          "batch names");
    CHECK(vbnx::batchOutputs(Format::png, {seq("Intro", "b")}, out)[0] == fs::path("/out") / "Intro_png", "png folder");
    // Next to each folder: only sequences that end up in the same place are told apart.
    const vbnx::Sequence elsewhere{"LOGO", fs::path("/other") / "d", {}};
    const auto outputs = vbnx::defaultOutputs(Format::mp4, {seq("LOGO", "a"), elsewhere, seq("LOGO", "b")});
    CHECK(outputs.size() == 3 && outputs[0] == fs::path("/in") / "LOGO (a).mp4" && outputs[1] == fs::path("/other") / "LOGO.mp4" &&
              outputs[2] == fs::path("/in") / "LOGO (b).mp4",
          "default outputs");
}

void testOptionsHelpers() {
    CHECK((vbnx::parseHexColor("#FF8000") == vbnx::RGB{255, 128, 0}), "#FF8000");
    CHECK((vbnx::parseHexColor("00ff00") == vbnx::RGB{0, 255, 0}), "00ff00");
    CHECK(!vbnx::parseHexColor("#12345"), "short hex");
    CHECK(!vbnx::parseHexColor("#12345g"), "bad hex digit");
    CHECK(vbnx::fpsString(50) == "50" && vbnx::fpsString(29.97) == "29.97" && vbnx::fpsString(23.976) == "23.976", "fps");
    CHECK(vbnx::Progress::formatDuration(2.1) == "3 s" && vbnx::Progress::formatDuration(65) == "1 min 05 s", "duration");
    CHECK((vbnx::parseFormat("WebM") == Format::webm) && !vbnx::parseFormat("mov"), "format ids");
}

void testExportFeedsEveryFrameInOrder() {
    TempDir dir;
    const auto seq = makeSequence(dir.path, "LOGO", 23);
    for (bool concurrent : {false, true}) {
        auto log = std::make_shared<RecordingSink::Log>();
        std::vector<int> progress;
        vbnx::exportSequence(seq, {}, dir.path / "out", [&](const vbnx::Progress& p) { progress.push_back(p.done); },
                             nullptr, recorder(log, concurrent));
        std::vector<std::string> expected;
        for (const auto& f : seq.frames) expected.push_back(vbnx::utf8(f.path.filename()));
        auto got = log->frames;
        if (concurrent) std::sort(got.begin(), got.end());
        CHECK(got == expected, concurrent ? "all frames (concurrent)" : "frames in order");
        CHECK(log->finished && !log->aborted, "finished");
        CHECK(!progress.empty() && progress.back() == 23 && std::is_sorted(progress.begin(), progress.end()), "progress");
    }
}

void testSizeMismatchAborts() {
    TempDir dir;
    const auto seq = makeSequence(dir.path, "LOGO", 3, 8, 8);
    writeFile(seq.frames[2].path, solidVBN(4, 4, {0, 0, 0, 255}));
    auto log = std::make_shared<RecordingSink::Log>();
    const std::string message = expectError(Error::Kind::sizeMismatch, [&] {
        vbnx::exportSequence(seq, {}, dir.path / "p", nullptr, nullptr, recorder(log));
    }, "size mismatch");
    CHECK(message == "LOGO_00002.vbn is 4\xC3\x97" "4, but the sequence is 8\xC3\x97" "8. All frames must have the same size.",
          "size mismatch message");
    CHECK(log->aborted && !log->finished, "aborted");
}

void testInvalidFPS() {
    TempDir dir;
    const auto seq = makeSequence(dir.path, "LOGO", 1);
    vbnx::Options options;
    options.fps = 0;
    auto log = std::make_shared<RecordingSink::Log>();
    expectError(Error::Kind::invalidFPS, [&] { vbnx::exportSequence(seq, options, dir.path / "p", nullptr, nullptr, recorder(log)); },
                "fps 0");
}

void testCancelAborts() {
    TempDir dir;
    const auto seq = makeSequence(dir.path, "LOGO", 30);
    auto log = std::make_shared<RecordingSink::Log>();
    int done = 0;
    expectError(Error::Kind::cancelled, [&] {
        vbnx::exportSequence(seq, {}, dir.path / "p", [&](const vbnx::Progress& p) { done = p.done; },
                             [&] { return done >= 3; }, recorder(log));
    }, "cancel");
    CHECK(log->aborted && !log->finished, "cancel aborts the sink");
}

void testBatchContinuesAfterFailureAndCountsAllFrames() {
    TempDir dir;
    const auto a = makeSequence(dir.path, "A", 4), bad = makeSequence(dir.path, "BAD", 3), c = makeSequence(dir.path, "C", 5);
    writeFile(bad.frames[1].path, {'n', 'o', 't'});
    std::vector<vbnx::Job> jobs;
    for (const auto& s : {a, bad, c}) jobs.push_back({s, dir.path / vbnx::fromUtf8(s.name)});
    std::vector<std::string> events;
    std::vector<int> overall;
    auto log = std::make_shared<RecordingSink::Log>();
    const auto result = vbnx::runBatch(jobs, {}, [&](const vbnx::BatchEvent& e) {
        switch (e.type) {
        case vbnx::BatchEvent::Type::started: events.push_back("start " + std::to_string(e.index)); break;
        case vbnx::BatchEvent::Type::progress:
            overall.push_back(e.overall.done);
            CHECK(e.overall.total == 12, "overall total");
            break;
        case vbnx::BatchEvent::Type::finished:
            events.push_back("end " + std::to_string(e.index) + (e.error.empty() ? "" : " failed"));
            break;
        }
    }, nullptr, recorder(log));
    CHECK((events == std::vector<std::string>{"start 0", "end 0", "start 1", "end 1 failed", "start 2", "end 2"}), "events");
    CHECK((result.exported == std::vector<fs::path>{jobs[0].output, jobs[2].output}), "exported");
    CHECK(result.failures.size() == 1 && result.failures[0].first == 1, "failure recorded");
    CHECK(!result.cancelled, "not cancelled");
    CHECK(std::is_sorted(overall.begin(), overall.end()) && overall.back() == 12, "batch progress never goes back");
}

void testBatchCancelStopsTheRest() {
    TempDir dir;
    const auto a = makeSequence(dir.path, "A", 4), b = makeSequence(dir.path, "B", 30);
    const std::vector<vbnx::Job> jobs{{a, dir.path / "A"}, {b, dir.path / "B"}};
    int done = 0;
    auto log = std::make_shared<RecordingSink::Log>();
    const auto result = vbnx::runBatch(jobs, {}, [&](const vbnx::BatchEvent& e) {
        if (e.type == vbnx::BatchEvent::Type::progress) done = e.overall.done;
    }, [&] { return done >= 8; }, recorder(log));
    CHECK(result.cancelled, "cancelled");
    CHECK((result.exported == std::vector<fs::path>{jobs[0].output}), "first job kept");
    CHECK(result.failures.empty(), "cancel is not a failure");
}


void testYuv709() {
    uint8_t y, cb, cr;
    vbnx::rgbToYCbCr709(0, 0, 0, y, cb, cr);
    CHECK(y == 16 && cb == 128 && cr == 128, "black");
    vbnx::rgbToYCbCr709(255, 255, 255, y, cb, cr);
    CHECK(y == 235 && cb == 128 && cr == 128, "white");
    vbnx::rgbToYCbCr709(128, 128, 128, y, cb, cr);
    CHECK(cb == 128 && cr == 128, "grey has no chroma");
    vbnx::rgbToYCbCr709(255, 0, 0, y, cb, cr);
    CHECK(y == 63 && cb == 102 && cr == 240, "BT.709 red");
    vbnx::rgbToYCbCr709(0, 0, 255, y, cb, cr);
    CHECK(y == 32 && cb == 240 && cr == 118, "BT.709 blue");

    // 3x3 odd size: chroma is 2x2, edges clamped; alpha plane is the raw alpha.
    std::vector<uint8_t> bgra;
    for (int i = 0; i < 9; ++i) bgra.insert(bgra.end(), {0, 0, 255, uint8_t(i * 30)});  // red, rising alpha
    uint8_t Y[9], U[4], V[4], A[9];
    vbnx::bgraToI420(bgra.data(), 3, 3, {Y, 3}, {U, 2}, {V, 2});
    CHECK(std::all_of(Y, Y + 9, [](uint8_t v) { return v == 63; }) && std::all_of(U, U + 4, [](uint8_t v) { return v == 102; }) &&
              std::all_of(V, V + 4, [](uint8_t v) { return v == 240; }),
          "I420 keeps straight colour");
    vbnx::bgraAlphaPlane(bgra.data(), 3, 3, {A, 3});
    CHECK(A[0] == 0 && A[4] == 120 && A[8] == 240, "alpha plane");

    // Flatten half-transparent red over white, padded from 3x3 to 4x4.
    std::vector<uint8_t> flat, one;
    vbnx::flattenOnto(std::vector<uint8_t>(36, 0).data(), 3, 3, 255, 255, 255, 4, 4, flat);
    CHECK(flat.size() == 64 && flat[0] == 255 && flat[3] == 255 && flat[63] == 255, "transparent -> background");
    const uint8_t halfRed[4] = {0, 0, 255, 128};
    vbnx::flattenOnto(halfRed, 1, 1, 255, 255, 255, 2, 2, one);
    CHECK(one[0] == 127 && one[1] == 127 && one[2] == 255 && one[4] == 255 && one[7] == 255, "composite and padding");
    uint8_t ny[4], nuv[2];
    vbnx::bgraToNV12(flat.data(), 2, 2, {ny, 2}, {nuv, 2});
    CHECK(ny[0] == 235 && nuv[0] == 128 && nuv[1] == 128, "NV12 white");

    // A tall frame is converted in bands of rows, one per core: each row and each chroma row (including the
    // clamped last one of an odd height) must come out as if converted in one piece.
    const uint32_t W = 3, H = 1001;
    std::vector<uint8_t> tall;
    for (uint32_t r = 0; r < H; ++r)
        for (uint32_t x = 0; x < W; ++x) tall.insert(tall.end(), {uint8_t(r * 7), uint8_t(r * 3), uint8_t(r), uint8_t(r)});
    std::vector<uint8_t> ty(W * H), tu(2 * (H + 1) / 2), tv(2 * (H + 1) / 2), ta(W * H);
    vbnx::bgraToI420(tall.data(), W, H, {ty.data(), W}, {tu.data(), 2}, {tv.data(), 2});
    vbnx::bgraAlphaPlane(tall.data(), W, H, {ta.data(), W});
    bool rowsOK = true;
    for (uint32_t r = 0; r < H; ++r) {
        uint8_t ey, ecb, ecr;
        vbnx::rgbToYCbCr709(uint8_t(r), uint8_t(r * 3), uint8_t(r * 7), ey, ecb, ecr);
        rowsOK &= ty[r * W + 2] == ey && ta[r * W + 1] == uint8_t(r);
        if (r % 2 == 0) {
            const uint32_t r1 = std::min(r + 1, H - 1);
            auto avg = [&](unsigned m) { return (2 * uint8_t(r * m) + 2 * uint8_t(r1 * m) + 2) / 4; };
            vbnx::rgbToYCbCr709(avg(1), avg(3), avg(7), ey, ecb, ecr);
            rowsOK &= tu[r / 2 * 2 + 1] == ecb && tv[r / 2 * 2 + 1] == ecr;
        }
    }
    CHECK(rowsOK, "banded conversion matches row by row");
}

// MARK: crop

void testCrop() {
    CHECK((vbnx::parseCrop("1920x1080+40+20") == vbnx::Crop{40, 20, 1920, 1080}), "parse crop");
    for (const char* bad : {"", "1920x1080", "1920x1080+1", "0x10+0+0", "10x10-1+0", "10x10+0+0+0", "ax10+0+0", "x10+0+0", "10x10+ 1+0", "10x10+0+0 "})
        CHECK(!vbnx::parseCrop(bad), bad);

    // 8x8 frame whose red is 10 x column and green 10 x row (upright).
    Bytes payload;
    for (int stored = 0; stored < 8; ++stored)
        for (int x = 0; x < 8; ++x) payload.insert(payload.end(), {uint8_t(x * 10), uint8_t((7 - stored) * 10), 0, 255});
    const Bytes file = fx::makeVBN(8, 8, 0, payload);
    vbn::Payload frame;
    std::string error;
    CHECK(vbn::readPayload(file, frame, error), "read");
    const vbn::Image image = vbnx::decode(frame, {3, 2, 4, 5});
    CHECK(image.width == 4 && image.height == 5 && image.bgra.size() == 80, "crop size");
    CHECK((Bytes(image.bgra.begin(), image.bgra.begin() + 4) == Bytes{0, 20, 30, 255}), "first pixel");
    CHECK((Bytes(image.bgra.end() - 4, image.bgra.end()) == Bytes{0, 60, 60, 255}), "last pixel");

    // Decoding a region of a DXT5 frame gives the same pixels as decoding it all.
    std::mt19937 rng(3);
    vbn::Payload dxt;
    dxt.header.width = 23; dxt.header.height = 18; dxt.header.dxt5 = true;
    for (size_t i = 0; i < dxt.header.pixelDataSize(); ++i) dxt.bytes.push_back(uint8_t(rng()));
    const vbn::Image all = vbn::decode(dxt);
    for (const vbnx::Crop& c : {vbnx::Crop{0, 0, 23, 18}, {5, 3, 9, 7}, {22, 17, 1, 1}, {4, 2, 8, 4}, {0, 17, 23, 1}}) {
        Bytes expected;
        for (int y = c.y; y < c.y + c.height; ++y)
            expected.insert(expected.end(), all.bgra.begin() + (y * 23 + c.x) * 4, all.bgra.begin() + (y * 23 + c.x + c.width) * 4);
        CHECK(vbnx::decode(dxt, c).bgra == expected, "DXT5 region");
    }

    // The encoder gets the cropped size; a crop that doesn't fit fails before anything is written.
    TempDir dir;
    const auto seq = makeSequence(dir.path, "LOGO", 3, 8, 8);
    vbnx::Options options;
    options.crop = vbnx::Crop{2, 0, 5, 8};
    auto log = std::make_shared<RecordingSink::Log>();
    uint32_t w = 0, h = 0;
    vbnx::exportSequence(seq, options, dir.path / "p", nullptr, nullptr, [&](const vbnx::Options&, const fs::path&, uint32_t cw, uint32_t ch) {
        w = cw; h = ch;
        return std::make_unique<RecordingSink>(log, false);
    });
    CHECK(w == 5 && h == 8 && log->finished, "sink gets the crop's size");
    options.crop->x = 4;
    const auto message = expectError(Error::Kind::cropOutside, [&] {
        vbnx::exportSequence(seq, options, dir.path / "p", nullptr, nullptr, recorder(log));
    }, "crop outside");
    CHECK(message == "The crop (5\xC3\x97" "8 at 4, 0) does not fit: the frames are 8\xC3\x97" "8.", "crop message");
}

void testFindRegions() {
    // A wall frame: a large picture with a black hole and a detached speck, a small one, and faint noise.
    vbn::Image image;
    image.width = 203; image.height = 101;
    for (int i = 0; i < 203 * 101; ++i) image.bgra.insert(image.bgra.end(), {0, 0, 0, 255});
    auto fill = [&](vbnx::Crop r, RGBA c) {
        for (int y = r.y; y < r.y + r.height; ++y)
            for (int x = r.x; x < r.x + r.width; ++x) std::copy(c.begin(), c.end(), image.bgra.begin() + (y * 203 + x) * 4);
    };
    const vbnx::Crop big{0, 3, 181, 50}, small{122, 70, 79, 31};
    fill(big, {90, 80, 70, 255}); fill({40, 10, 60, 30}, {0, 0, 0, 255});
    fill({60, 20, 20, 5}, {255, 255, 255, 255});  // inside the hole: part of the big one
    fill(small, {60, 0, 0, 255});
    fill({5, 80, 6, 6}, {255, 0, 0, 255});        // speck
    fill({40, 60, 50, 35}, {9, 9, 9, 255});       // nearly black
    fill({95, 65, 20, 30}, {255, 255, 255, 5});   // nearly transparent
    CHECK((vbnx::findRegions(image) == std::vector<vbnx::Crop>{big, small}), "two pictures");
    fill(big, {0, 0, 0, 255}); fill(small, {0, 0, 0, 255});
    CHECK(vbnx::findRegions(image).empty(), "nothing to find");
}

void testCropEditing() {
    using namespace vbnx;
    const Crop c{100, 40, 200, 100};  // in a 436x180 frame
    auto drag = [&](int handle, int dx, int dy) { return dragged(c, handle, dx, dy, 436, 180); };
    CHECK((drag(kMove, 9, -7) == Crop{108, 32, 200, 100}), "move snaps");
    CHECK((drag(kMove, 999, 999) == Crop{236, 80, 200, 100}), "move stays in the frame");
    CHECK((drag(kLeft | kTop, -999, 21) == Crop{0, 60, 300, 80}), "corner");
    CHECK((drag(kRight | kBottom, 999, -5) == Crop{100, 40, 336, 96}), "opposite corner");
    CHECK((withX(c, 400, 436) == Crop{400, 40, 36, 100}), "typed x shrinks the region");
    CHECK((withY(c, -1, 180) == Crop{100, 0, 200, 100}), "typed y");
    CHECK((withWidth(c, 9000, 436) == Crop{100, 40, 336, 100}), "typed width");
    CHECK((withHeight(c, 0, 180) == Crop{100, 40, 200, 1}), "typed height");
    CHECK((spanning(301, 99, 98, -5, 436, 180) == Crop{100, 0, 200, 100}), "drawn backwards");
    // Whatever the drag and the frame, the result fits.
    for (int w : {1, 3, 4, 7, 50, 436})
        for (int h : {1, 2, 5, 30, 181})
            for (int d = -500; d <= 500; d += 7) {
                for (int handle : {int(kMove), int(kLeft), int(kRight), int(kTop), int(kBottom), kLeft | kTop, kRight | kBottom})
                    CHECK(dragged({0, 0, w, h}, handle, d, d, w, h).fits(w, h), "drag fits");
                CHECK(spanning(d, d, w / 2, h, w, h).fits(w, h), "drawing fits");
            }
}

void testCropView() {
    using namespace vbnx;
    // A video wall: 16384x2160 in a 1200x400 view is 1200x158 at y 121.
    const CropView v(16384, 2160, 1200, 400);
    CHECK(v.left == 0 && v.width == 1200 && v.height == 158 && v.top == 121, "fitted and centred");
    const Crop whole{0, 0, 16384, 2160}, big{0, 0, 15360, 1536}, small{12800, 1776, 3328, 384};
    const std::vector<Crop> regions{big, small};
    CHECK(v.regionAt(regions, 600, 150) == big && v.regionAt(regions, 1000, 265) == small, "click selects");
    CHECK(!v.regionAt(regions, 200, 265) && !v.regionAt(regions, 600, 50) && !v.regionAt(regions, 1200, 150), "nothing there");
    CHECK(v.handleAt(whole, 600, 200, 8) == kNone && v.handleAt(whole, 2, 200, 8) == kLeft, "whole frame");
    CHECK(v.handleAt(small, 1050, 265, 8) == kMove, "middle of a thin region moves it");
    CHECK(v.handleAt(small, 934, 247, 8) == (kLeft | kTop) && v.handleAt(small, 1180, 265, 8) == kRight, "edges");
    CHECK(v.handleAt(small, 900, 265, 8) == kNone, "outside");
    const Crop wider = v.drag(small, kLeft, 938, 265, 881, 265);
    CHECK(wider.x + wider.width == 16128 && wider.x % 4 == 0 && std::abs(wider.x - 12022) <= 4, "edge drag");
    CHECK(v.drag(whole, kNone, 100, 150, 300, 250).fits(16384, 2160), "drawing");

    // Averaging weighs colours by alpha: transparent red must not bleed into opaque blue.
    vbn::Image image;
    image.width = 4; image.height = 2;
    for (int i = 0; i < 4; ++i) {
        image.bgra.insert(image.bgra.end(), {200, 0, 0, 255});
        image.bgra.insert(image.bgra.end(), {0, 0, 200, 0});
    }
    const vbn::Image reduced = resample(image, 2, 1, true), enlarged = resample(image, 8, 4, true);
    CHECK((reduced.bgra == Bytes{100, 0, 0, 128, 100, 0, 0, 128}), "premultiplied average");
    CHECK((Bytes(enlarged.bgra.begin(), enlarged.bgra.begin() + 12) == Bytes{200, 0, 0, 255, 200, 0, 0, 255, 0, 0, 0, 0}), "enlarged");

    // Sizes from degenerate to large must draw without touching anything outside the view (run with ASan).
    std::vector<uint32_t> pixels;
    for (int w : {1, 3, 40, 300})
        for (int h : {1, 5, 200}) {
            const CropView tiny(4, 2, w, h);
            tiny.draw(pixels, tiny.compose(resample(image, 4, 2, true), 1.5), {1, 0, 2, 1}, Crop{0, 0, 4, 2}, 1.5, 0xF0F0F0, 0x0078D4);
            CHECK(pixels.size() == size_t(w) * h, "drawn");
        }
}

// MARK: DXV

/// Undoes packDXT1 / packDXT5, written from the stream's description.
Bytes unpack(const Bytes& s, size_t count, bool dxt5) {
    Bytes out;
    size_t at = 0;
    uint32_t word = 0;
    int left = 0;
    auto take = [&](size_t n) { out.insert(out.end(), s.begin() + long(at), s.begin() + long(at + n)); at += n; };
    auto u8 = [&]() -> size_t { return s.at(at++); };
    auto u16 = [&]() -> size_t { const size_t lo = u8(); return lo | u8() << 8; };
    auto op = [&] {
        if (!left) { const size_t lo = u16(); word = uint32_t(lo | u16() << 16); left = 16; }
        const int v = int(word & 3);
        word >>= 2; --left;
        return v;
    };
    auto runLength = [&] {
        size_t n = u8();
        if (n == 255) for (;;) { const size_t v = u16(); n += v; if (v != 0xFFFF) break; }
        return n;
    };
    const size_t block = dxt5 ? 16 : 8;
    auto copy = [&](size_t blocks, size_t n) { for (size_t i = 0; i < n; ++i) out.push_back(out[out.size() - blocks * block]); };
    auto distance = [&](int o) { return o == 1 ? size_t(1) : o == 2 ? u8() + 2 : u16() + 0x102; };
    take(block);
    size_t run = 0;
    while (out.size() < count) {
        if (dxt5) {
            if (run) { --run; copy(1, 8); }
            else {
                const int o = op();
                if (o == 0) { copy(1, 16 * (runLength() + 1)); continue; }
                if (o == 1) { run = runLength(); copy(1, 8); }
                else if (o == 2) copy(u16() + 2, 8);
                else take(8);
            }
        }
        if (const int o = op()) { copy(distance(o), 8); continue; }
        for (int half = 0; half < 2; ++half) { if (const int o = op()) copy(distance(o), 4); else take(4); }
    }
    CHECK(at == s.size(), "whole stream read");
    return out;
}

void testDXVPackingRoundTrips() {
    std::mt19937 rng(7);
    // Few distinct values make long matches, many make literals; the long runs need extended counts.
    const std::pair<int, size_t> cases[] = {{1, 70000}, {2, 3000}, {40, 5000}, {256, 90000}};
    for (auto [variety, blocks] : cases)
        for (bool dxt5 : {false, true}) {
            Bytes tex;
            for (size_t i = 0; i < blocks * (dxt5 ? 4 : 2); ++i) {
                const uint8_t v = uint8_t(rng() % unsigned(variety));
                tex.insert(tex.end(), {v, 0, uint8_t(v ^ 1), 7});
            }
            CHECK(unpack(dxt5 ? vbnx::dxv::packDXT5(tex) : vbnx::dxv::packDXT1(tex), tex.size(), dxt5) == tex, "DXV packing");
        }
}

vbn::Payload blockFrame(const Bytes& block) {
    vbn::Payload p;
    p.header.width = p.header.height = 16;
    p.header.dxt5 = true;
    for (int i = 0; i < 16; ++i) p.bytes.insert(p.bytes.end(), block.begin(), block.end());
    return p;
}

void testDXVBlocks() {
    const vbnx::Crop whole{0, 0, 16, 16};
    // Endpoint 0 < endpoint 1: legal in DXT5, but DXT1 would read it as three colours plus transparent.
    const auto opaque = blockFrame({255, 255, 0, 0, 0, 0, 0, 0, 0x00, 0x10, 0x00, 0xF8, 0x1B, 0x55, 0xAA, 0xFF});
    const Bytes dxt1 = vbnx::dxv::texture(opaque, whole, false);
    CHECK((Bytes(dxt1.begin(), dxt1.begin() + 8) == Bytes{0x00, 0xF8, 0x00, 0x10, 0xAA, 0xFF, 0x00, 0x4E}),
          "endpoints swapped, indices renumbered, rows upside down");
    CHECK(vbnx::dxv::isOpaque(opaque, whole), "opaque");

    // Half-transparent white: alpha copied, colour premultiplied to grey 128.
    const auto half = blockFrame({128, 128, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0});
    CHECK(!vbnx::dxv::isOpaque(half, whole), "not opaque");
    vbn::Payload tex;
    tex.header = half.header;
    tex.bytes = vbnx::dxv::texture(half, whole, true);
    const vbn::Image image = vbn::decode(tex);
    CHECK(image.bgra[3] == 128 && std::abs(image.bgra[0] - 128) <= 2 && std::abs(image.bgra[1] - 128) <= 2 && std::abs(image.bgra[2] - 128) <= 2,
          "premultiplied");
}

void testDXVMovie() {
    TempDir dir;
    // Frame 3 of 9 is transparent, which the three frames checked first don't show.
    const auto seq = makeSequence(dir.path, "A", 9, 50, 30, [](int i) { return RGBA{200, 100, 50, uint8_t(i == 3 ? 100 : 255)}; });
    const auto solid = makeSequence(dir.path, "B", 2, 50, 30, [](int) { return RGBA{200, 100, 50, 255}; });
    vbnx::Options options;
    options.format = Format::dxv;
    std::vector<int> progress;
    vbnx::exportSequence(seq, options, dir.path / "a.mov", [&](const vbnx::Progress& p) { progress.push_back(p.done); });
    vbnx::exportSequence(solid, options, dir.path / "b.mov");
    CHECK(std::is_sorted(progress.begin(), progress.end()) && progress.back() == 9, "DXV progress never goes back");
    auto tag = [&](const char* name) {
        std::ifstream in(dir.path / name, std::ios::binary);
        char b[4] = {};
        in.seekg(36).read(b, 4);
        return std::string(b, 4);
    };
    CHECK(tag("a.mov") == "5TXD", "restarted with alpha");
    CHECK(tag("b.mov") == "1TXD", "opaque");
    int done = 0;
    expectError(Error::Kind::cancelled, [&] {
        vbnx::exportSequence(seq, options, dir.path / "c.mov", [&](const vbnx::Progress& p) { done = p.done; }, [&] { return done >= 2; });
    }, "cancel DXV");
    CHECK(!fs::exists(dir.path / "c.mov"), "partial movie removed");
}

}  // namespace

/// `export_test export IN OUT FORMAT [CROP]`: DXV only off Windows; compared with the macOS tool's output by hand.
int exportOne(int argc, char** argv) {
    vbnx::Options options;
    options.format = vbnx::parseFormat(argv[4]).value();
    if (argc > 5) options.crop = vbnx::parseCrop(argv[5]).value();
    vbnx::exportSequence(vbnx::findSequences(argv[2]).at(0), options, argv[3]);
    return 0;
}

/// `export_test view FRAME.vbn WIDTH HEIGHT OUT.ppm`: the crop window's preview with the smallest picture
/// selected and the largest hovered, to look at.
int drawView(char** argv) {
    const vbn::Image image = vbn::decode(vbnx::loadFrame({argv[2], std::nullopt}));
    const auto regions = vbnx::findRegions(image);
    const vbnx::CropView view(int(image.width), int(image.height), std::stoi(argv[3]), std::stoi(argv[4]));
    std::vector<uint32_t> pixels;
    view.draw(pixels, view.compose(vbnx::resample(image, view.width, view.height, true), 1), regions.back(), regions.front(), 1, 0xF0F0F0, 0x0078D4);
    std::ofstream out(argv[5], std::ios::binary);
    out << "P6 " << view.viewWidth << ' ' << view.viewHeight << " 255\n";
    for (uint32_t p : pixels) out << char(p >> 16) << char(p >> 8) << char(p);
    return 0;
}

/// `export_test fixture DIR`: writes two small sequences (LOGO, 12 frames; Intro, 5 frames) into DIR, for
/// the CLI smoke test in CI.
int writeFixture(const char* dir) {
    // Narrow argv is in the system code page on Windows, which is what fs::path(const char*) expects.
    const fs::path root(dir);
    writeFrames(root, "LOGO", 12, 32, 18, [](int i) { return RGBA{uint8_t(i * 20), 100, 50, 200}; });
    writeFrames(root, "Intro", 5, 16, 16, [](int) { return RGBA{0, 0, 255, 255}; });
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "fixture") return writeFixture(argv[2]);
    if (argc == 6 && std::string(argv[1]) == "view") return drawView(argv);
    if (argc >= 5 && std::string(argv[1]) == "export") return exportOne(argc, argv);
    testParseFrameNames();
    testNaturalOrder();
    testFindGroupsSortsAndReportsGaps();
    testFindErrors();
    testBatchOutputsNeverCollide();
    testOptionsHelpers();
    testYuv709();
    testExportFeedsEveryFrameInOrder();
    testSizeMismatchAborts();
    testInvalidFPS();
    testCancelAborts();
    testBatchContinuesAfterFailureAndCountsAllFrames();
    testBatchCancelStopsTheRest();
    testCrop();
    testFindRegions();
    testCropEditing();
    testCropView();
    testDXVPackingRoundTrips();
    testDXVBlocks();
    testDXVMovie();
#ifdef _WIN32
    runWindowsEncoderTests();
#endif
    std::printf(failures ? "%d failure(s)\n" : "all export tests passed\n", failures);
    return failures ? 1 : 0;
}
