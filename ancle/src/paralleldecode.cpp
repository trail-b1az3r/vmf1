// Whole-stream decoding on several CPU threads and, optionally, on a GPU (see paralleldecode.h).
#include "paralleldecode.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "decoder.h"
#include "dsp.h"
#include "mdct.h"

namespace ancle {

namespace {

class CpuSynth : public SynthBackend {
public:
    bool run(const float* spec, const uint8_t* win, size_t count, float* out, std::string*) override {
        const Windows& W = windows();
        float w[kLongN], t[2 * kShortLen];
        for (size_t i = 0; i < count; i++) {
            const float* s = spec + i * kFrame;
            float* y = out + i * kLongN;
            if (win[i] != WIN_SHORT) {
                W.longType(win[i], w);
                long_.inverse(s, y);
                for (int n = 0; n < kLongN; n++) y[n] *= w[n];
            } else {
                for (int n = 0; n < kLongN; n++) y[n] = 0.f;
                for (int j = 0; j < kNumShort; j++) {
                    short_.inverse(s + j * kShortLen, t);
                    float* d = y + 448 + kShortLen * j;
                    for (int n = 0; n < 2 * kShortLen; n++) d[n] += t[n] * W.shortw[n];
                }
            }
        }
        return true;
    }
    std::string name() const override { return "cpu"; }

private:
    Mdct long_{kLongN}, short_{2 * kShortLen};
};

struct Segment {
    size_t first = 0, count = 0;  // packet range
};

struct Job {
    std::vector<size_t> segs;
    std::vector<float> pcm;                   // whole frames, interleaved (CPU synthesis)
    std::vector<std::vector<float>> tail;     // overlap tail after the job (CPU synthesis)
    std::vector<float> spec;                  // deferred spectra (GPU synthesis)
    std::vector<uint8_t> win;
    bool ok = true;
};

}  // namespace

std::unique_ptr<SynthBackend> makeCpuSynth() { return std::make_unique<CpuSynth>(); }

bool decodeParallel(const StreamHeader& h, const std::vector<AnclPacket>& packets, const ParallelOptions& opt,
                    const std::function<void(const float*, size_t)>& sink, ParallelStats* stats, std::string* err) {
    ParallelStats st;
    const int C = h.channels;
    int threads = opt.threads > 0 ? opt.threads : (int)std::max(1u, std::thread::hardware_concurrency());
    st.threads = threads;
    if (opt.synth) st.synth = opt.synth->name();

    // Output window in whole-frame sample positions: [begin, end).
    int64_t F = (int64_t)packets.size();
    int64_t begin = h.pre_skip, end = F * kFrame;
    PacketInfo info;
    if (!packets.empty() && parsePacket(packets.back().data.data(), packets.back().data.size(), info) && info.last)
        end -= std::min(info.end_trim, kFrame);
    if (h.total_samples > 0) end = std::min<int64_t>(end, (int64_t)h.total_samples + h.pre_skip);

    // Can the stream be split? Every packet present, in order, undamaged, starting at a keyframe.
    std::vector<Segment> segs;
    std::string why;
    for (size_t i = 0; i < packets.size() && why.empty(); i++) {
        const AnclPacket& p = packets[i];
        if (p.frame_index != (int64_t)i) why = "frames missing or out of order";
        else if (!p.page_ok) why = "damaged page";
        else if (!parsePacket(p.data.data(), p.data.size(), info)) why = "damaged packet";
        else if (info.keyframe) segs.push_back({i, 1});
        else if (segs.empty()) why = "stream does not start with a keyframe";
        else segs.back().count++;
    }
    if (packets.empty()) why = "empty stream";
    if (!opt.synth && threads <= 1 && why.empty()) why = "one thread";

    // Emits whole-frame samples [pos, pos + n) clipped to [begin, end).
    int64_t pos = 0, emitted = 0;  // emitted: output samples (per channel) already given to sink
    auto put = [&](const float* pcm, int64_t frames) {
        int64_t a = std::max(pos, begin), b = std::min(pos + frames, end);
        if (b > a) {
            sink(pcm + (a - pos) * C, (size_t)(b - a));
            emitted += b - a;
        }
        pos += frames;
    };

    auto serial = [&](int64_t skip) -> bool {
        // The one-thread decoder; drops the first `skip` output samples (already emitted).
        Decoder d(h, opt.modelPath);
        std::vector<float> out;
        for (const AnclPacket& p : packets) {
            out.clear();
            d.decodeFrame(p.frame_index, p.data.data(), p.data.size(), out, opt.maxLayers, p.page_ok);
            size_t n = out.size() / C;
            if (skip >= (int64_t)n) { skip -= n; continue; }
            sink(out.data() + skip * C, n - (size_t)skip);
            skip = 0;
        }
        return true;
    };

    if (!why.empty()) {
        st.reason = why;
        st.threads = 1;
        st.synth = "cpu";
        if (stats) *stats = st;
        return serial(0);
    }
    st.parallel = true;
    st.segments = (int)segs.size();

    // Work in batches of a few segments per thread, so memory stays bounded on long files.
    const size_t perBatch = (size_t)threads * 4;
    std::vector<std::vector<float>> carry(C, std::vector<float>(kFrame, 0.f));  // overlap tail into the next batch
    std::vector<float> ytail;  // GPU path: last block's second half, per channel
    std::unique_ptr<Decoder> proto;
    try {
        proto = std::make_unique<Decoder>(h, opt.modelPath);  // fails early if the model is missing
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
    proto.reset();

    for (size_t b0 = 0; b0 < segs.size(); b0 += perBatch) {
        size_t b1 = std::min(segs.size(), b0 + perBatch);
        size_t njobs = std::min<size_t>(threads, b1 - b0);
        std::vector<Job> jobs(njobs);
        // Contiguous runs of segments per job, balanced by packet count.
        size_t total = 0;
        for (size_t s = b0; s < b1; s++) total += segs[s].count;
        size_t acc = 0, j = 0;
        for (size_t s = b0; s < b1; s++) {
            if (j + 1 < njobs && acc >= total * (j + 1) / njobs) j++;
            jobs[j].segs.push_back(s);
            acc += segs[s].count;
        }
        std::atomic<size_t> next{0};
        std::string jobErr;
        std::mutex errMu;
        auto work = [&]() {
            for (size_t k; (k = next++) < njobs;) {
                Job& J = jobs[k];
                if (J.segs.empty()) continue;
                try {
                    Decoder d(h, opt.modelPath);
                    std::vector<float> out;
                    bool first = true;
                    for (size_t s : J.segs) {
                        const Segment& S = segs[s];
                        if (first || opt.synth) d.beginSegment(packets[S.first].frame_index, opt.synth != nullptr);
                        first = false;
                        for (size_t i = S.first; i < S.first + S.count; i++) {
                            const AnclPacket& p = packets[i];
                            if (d.decodeFrame(p.frame_index, p.data.data(), p.data.size(), J.pcm, opt.maxLayers) !=
                                PacketStatus::Ok)
                                J.ok = false;
                        }
                        if (opt.synth) {
                            J.spec.insert(J.spec.end(), d.deferredSpec.begin(), d.deferredSpec.end());
                            J.win.insert(J.win.end(), d.deferredWin.begin(), d.deferredWin.end());
                        }
                    }
                    J.tail = d.overlapTail();
                } catch (const std::exception& e) {
                    J.ok = false;
                    std::lock_guard<std::mutex> lk(errMu);
                    jobErr = e.what();
                }
            }
        };
        std::vector<std::thread> pool;
        for (int t = 1; t < std::min<int>(threads, (int)njobs); t++) pool.emplace_back(work);
        work();
        for (auto& t : pool) t.join();

        bool ok = true;
        for (auto& J : jobs) ok = ok && J.ok;
        if (!ok) {
            // A packet failed to decode: redo everything not yet emitted with the one-thread decoder.
            st.parallel = false;
            st.reason = jobErr.empty() ? "a packet did not decode" : jobErr;
            if (stats) *stats = st;
            return serial(emitted);
        }

        if (!opt.synth) {
            for (auto& J : jobs) {
                if (J.segs.empty()) continue;
                // The first frame of each job lacks the previous overlap tail; add it.
                for (int n = 0; n < kFrame; n++)
                    for (int c = 0; c < C; c++) J.pcm[(size_t)n * C + c] = carry[c][n] + J.pcm[(size_t)n * C + c];
                put(J.pcm.data(), (int64_t)(J.pcm.size() / C));
                carry = J.tail;
            }
        } else {
            std::vector<float> spec;
            std::vector<uint8_t> win;
            for (auto& J : jobs) {
                spec.insert(spec.end(), J.spec.begin(), J.spec.end());
                win.insert(win.end(), J.win.begin(), J.win.end());
            }
            size_t items = win.size(), frames = items / C;
            std::vector<float> y(items * kLongN);
            std::string e;
            if (!opt.synth->run(spec.data(), win.data(), items, y.data(), &e)) {
                if (err) *err = "GPU synthesis failed: " + e;
                return false;
            }
            if (ytail.empty()) ytail.assign((size_t)C * kFrame, 0.f);
            std::vector<float> pcm(frames * kFrame * C);
            for (size_t f = 0; f < frames; f++)
                for (int c = 0; c < C; c++) {
                    const float* yy = &y[(f * C + c) * kLongN];
                    float* tl = &ytail[(size_t)c * kFrame];
                    for (int n = 0; n < kFrame; n++) {
                        pcm[(f * kFrame + n) * C + c] = tl[n] + yy[n];
                        tl[n] = yy[kFrame + n];
                    }
                }
            put(pcm.data(), (int64_t)frames * kFrame);
        }
    }
    if (stats) *stats = st;
    return true;
}

}  // namespace ancle
