#include "exporter.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <fstream>
#include <future>
#include <set>
#include <thread>

#include "dxv.h"

namespace vbnx {

std::optional<RGB> parseHexColor(const std::string& s) {
    const std::string hex = !s.empty() && s[0] == '#' ? s.substr(1) : s;
    if (hex.size() != 6) return std::nullopt;
    unsigned v = 0;
    for (char c : hex) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return std::nullopt;
        v = v << 4 | unsigned(d);
    }
    return RGB{uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
}

std::string fpsString(double fps) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.3f", fps);
    std::string s = buf;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

bool validFps(double fps) { return std::isfinite(fps) && fps > 0 && fps <= 1000; }

std::string sizeText(uint32_t w, uint32_t h) { return std::to_string(w) + "\xC3\x97" + std::to_string(h); }  // ×

std::optional<vbn::Header> readHeader(const fs::path& frame) {
    std::ifstream in(frame, std::ios::binary);
    uint8_t bytes[vbn::kHeaderSize];
    vbn::Header h;
    std::string error;
    if (!in.read(reinterpret_cast<char*>(bytes), sizeof bytes) || !vbn::parseHeader(bytes, sizeof bytes, h, error))
        return std::nullopt;
    return h;
}

std::string describe(const vbn::Header& h) { return sizeText(h.width, h.height) + (h.dxt5 ? " DXT5" : " RGBA"); }

std::optional<double> Progress::framesPerSecond() const {
    if (done > 0 && elapsed > 0.3) return done / elapsed;
    return std::nullopt;
}

std::optional<double> Progress::remaining() const {
    if (auto fps = framesPerSecond()) return (total - done) / *fps;
    return std::nullopt;
}

std::string Progress::formatDuration(double seconds) {
    const long s = long(std::ceil(seconds));
    char buf[32];
    if (s < 60) std::snprintf(buf, sizeof buf, "%ld s", s);
    else std::snprintf(buf, sizeof buf, "%ld min %02ld s", s / 60, s % 60);
    return buf;
}

namespace {

using Clock = std::chrono::steady_clock;

double secondsSince(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

/// Runs `produce(i)` for every index, a batch at a time with one thread each, and hands the results to
/// `consume(i, result)` in order on this thread. With `ahead`, the next batch is produced while this one is
/// consumed (two batches in memory). An index's exception is rethrown when its turn comes.
template <class T, class Produce, class Consume>
void inOrder(size_t count, size_t batchSize, bool ahead, const std::function<bool()>& isCancelled, Produce produce,
             Consume consume) {
    struct Batch {
        std::vector<T> results;
        std::vector<std::exception_ptr> errors;
    };
    auto run = [&](size_t offset) {
        const size_t n = std::min(batchSize, count - offset);
        Batch b{std::vector<T>(n), std::vector<std::exception_ptr>(n)};
        auto work = [&](size_t i) {
            try {
                b.results[i] = produce(offset + i);
            } catch (...) {
                b.errors[i] = std::current_exception();
            }
        };
        std::vector<std::thread> threads;
        for (size_t i = 1; i < n; ++i) threads.emplace_back(work, i);
        work(0);
        for (auto& t : threads) t.join();
        return b;
    };
    std::future<Batch> upcoming;
    for (size_t offset = 0; offset < count;) {
        if (isCancelled()) throw Error::cancelled();
        Batch batch = upcoming.valid() ? upcoming.get() : run(offset);
        const size_t next = offset + batch.results.size();
        if (ahead && next < count) upcoming = std::async(std::launch::async, run, next);
        for (size_t i = 0; i < batch.results.size(); ++i) {
            if (isCancelled()) throw Error::cancelled();
            if (batch.errors[i]) std::rethrow_exception(batch.errors[i]);
            consume(offset + i, std::move(batch.results[i]));
            batch.results[i] = T{};
        }
        offset = next;
    }
}

}  // namespace

vbn::Payload loadFrame(const Frame& frame) {
    const std::string name = utf8(frame.path.filename());
    std::ifstream in(frame.path, std::ios::binary | std::ios::ate);
    if (!in) throw Error(Error::Kind::decodeFailed, "Could not read " + name + ": cannot open the file");
    std::vector<uint8_t> data(size_t(in.tellg()));
    if (!in.seekg(0).read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size())))
        throw Error(Error::Kind::decodeFailed, "Could not read " + name + ": read error");
    vbn::Payload payload;
    std::string error;
    if (!vbn::readPayload(std::move(data), payload, error))
        throw Error(Error::Kind::decodeFailed, "Could not read " + name + ": " + error);
    return payload;
}

void exportSequence(const Sequence& sequence, const Options& options, const fs::path& output,
                    const ProgressFn& progress, const CancelledFn& cancelled, const SinkFactory& sinkFactory) {
    if (!validFps(options.fps)) throw Error(Error::Kind::invalidFPS, "Invalid frame rate: " + fpsString(options.fps) + ".");
    const auto& frames = sequence.frames;
    if (frames.empty()) throw Error::noFrames(sequence.directory);
    const std::function<bool()> isCancelled = [&] { return cancelled && cancelled(); };

    const auto start = Clock::now();
    using Loaded = std::shared_ptr<const vbn::Payload>;
    const Loaded first = std::make_shared<vbn::Payload>(loadFrame(frames[0]));
    const uint32_t width = first->header.width, height = first->header.height;
    const Crop crop = options.crop.value_or(Crop{0, 0, int(width), int(height)});
    if (!crop.fits(int(width), int(height)))
        throw Error(Error::Kind::cropOutside,
                    "The crop (" + cropLabel(crop) + ") does not fit: the frames are " + sizeText(width, height) + ".");

    // Loads frame `i` and checks its size. Called from several threads.
    auto load = [&](size_t i) -> Loaded {
        if (i == 0) return first;
        vbn::Payload frame = loadFrame(frames[i]);
        if (frame.header.width != width || frame.header.height != height)
            throw Error(Error::Kind::sizeMismatch,
                        utf8(frames[i].path.filename()) + " is " + sizeText(frame.header.width, frame.header.height) +
                            ", but the sequence is " + sizeText(width, height) + ". All frames must have the same size.");
        return std::make_shared<vbn::Payload>(std::move(frame));
    };

    // Frames in work at once: one per core, within about 1 GB of decoded pixels (a 16384x2160 frame is 141 MB).
    const size_t frameBytes = std::max<size_t>(1, size_t(width) * height * 4);
    auto batchSize = [&](size_t batchesInMemory) {
        return std::clamp<size_t>((size_t(1) << 30) / batchesInMemory / frameBytes, 1, std::max(2u, std::thread::hardware_concurrency()));
    };

    const int total = int(frames.size());
    int reported = 0, lastPercent = -1;
    auto lastTime = start - std::chrono::hours(1);
    auto report = [&](size_t frame) {
        const int done = int(frame) + 1;
        if (!progress || done <= reported) return;  // a DXV export that starts over catches up silently
        reported = done;
        const Progress p{done, total, secondsSince(start)};
        const auto now = Clock::now();
        if (p.percent() == lastPercent && now - lastTime < std::chrono::milliseconds(33) && done != total) return;
        lastPercent = p.percent();
        lastTime = now;
        progress(p);
    };

    // Writes every frame to `target` (a sink or movie writer): `produce` runs on several threads, `append` in
    // frame order. `T`: what passes from one to the other.
    auto write = [&](auto type, auto& target, size_t batch, bool ahead, auto produce, auto append) {
        using T = decltype(type);
        try {
            inOrder<T>(frames.size(), batch, ahead, isCancelled, produce, [&](size_t i, T result) {
                append(i, result);
                report(i);
            });
            target.finish();
        } catch (...) {
            target.abort();
            throw;
        }
    };

    if (options.format == Format::dxv) {
        // Opaque sequences become DXT1, half the size of DXT5. Three frames are checked first; when a later one
        // turns out to be transparent after all, the export starts over with alpha.
        const std::set<size_t> probes{0, frames.size() / 2, frames.size() - 1};
        const bool opaque = std::all_of(probes.begin(), probes.end(), [&](size_t i) { return dxv::isOpaque(*load(i), crop); });
        auto writeDXV = [&](bool alpha) {
            dxv::MovieWriter writer(output, options.fps, crop.width, crop.height, alpha);
            write(dxv::Bytes{}, writer, batchSize(1), false, [&](size_t i) { return dxv::packet(*load(i), crop, alpha); },
                  [&](size_t, const dxv::Bytes& packet) { writer.append(packet); });
        };
        try {
            writeDXV(!opaque);
        } catch (const dxv::NeedsAlpha&) {
            writeDXV(true);
        }
        return;
    }

    const std::unique_ptr<FrameSink> sink = sinkFactory(options, output, uint32_t(crop.width), uint32_t(crop.height));
    const bool concurrent = sink->acceptsConcurrentFrames();
    write(vbn::Image{}, *sink, batchSize(concurrent ? 1 : 2), !concurrent,
          [&](size_t i) {
              vbn::Image image = decode(*load(i), crop);
              if (!concurrent) return image;
              sink->append(image, frames[i]);
              return vbn::Image{};
          },
          [&](size_t i, const vbn::Image& image) {
              if (!concurrent) sink->append(image, frames[i]);
          });
}

BatchResult runBatch(const std::vector<Job>& jobs, const Options& options,
                     const std::function<void(const BatchEvent&)>& handle, const CancelledFn& cancelled,
                     const SinkFactory& sinkFactory) {
    int total = 0;
    for (const auto& job : jobs) total += int(job.sequence.frames.size());
    const auto start = Clock::now();
    auto emit = [&](const BatchEvent& e) { if (handle) handle(e); };

    BatchResult result;
    int framesBefore = 0;
    for (size_t index = 0; index < jobs.size(); ++index) {
        if (cancelled && cancelled()) { result.cancelled = true; break; }
        const Job& job = jobs[index];
        emit({BatchEvent::Type::started, index, {}, {}, {}});
        const int offset = framesBefore, frames = int(job.sequence.frames.size());
        const auto jobStart = Clock::now();
        int done = 0;
        try {
            exportSequence(job.sequence, options, job.output, [&](const Progress& p) {
                done = p.done;
                emit({BatchEvent::Type::progress, index, Progress{offset + p.done, total, secondsSince(start)}, p, {}});
            }, cancelled, sinkFactory);
            result.exported.push_back(job.output);
            emit({BatchEvent::Type::finished, index, {}, Progress{frames, frames, secondsSince(jobStart)}, {}});
        } catch (const std::exception& e) {
            const auto* error = dynamic_cast<const Error*>(&e);
            const bool stopped = error && error->kind == Error::Kind::cancelled;
            emit({BatchEvent::Type::finished, index, {}, Progress{done, frames, secondsSince(jobStart)}, e.what(), stopped});
            if (stopped) {
                result.cancelled = true;
                break;
            }
            result.failures.push_back({index, e.what()});
        }
        framesBefore += frames;
    }
    result.seconds = secondsSince(start);
    return result;
}

}  // namespace vbnx
