// ancle — command-line encoder/decoder for the ANCLE audio codec.
#include <chrono>
#include <thread>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "anclfile.h"
#include "decoder.h"
#include "paralleldecode.h"
#include "synth.h"
#include "encoder.h"
#include "wav.h"
#include "ffpipe.h"
#include "tagcli.h"

using namespace ancle;

static void usage() {
    fprintf(stderr,
            "ANCLE %s — Advanced Neural Compression Lossy Encoder\n\n"
            "usage:\n"
            "  ancle encode IN.wav OUT.ancl|OUT.ancls [options]\n"
            "      -q, --quality Q      VBR quality 0..10 (default 5)\n"
            "      -b, --bitrate KBPS   average bitrate (ABR)\n"
            "      --cbr                constant bitrate (with -b)\n"
            "      --layers N           1 = base only, 2..3 add enhancement layers\n"
            "      --entropy MODE       acm | lm | mix (default mix; lm/mix need a token model)\n"
            "      --model FILE         token model (.anlm), default: built-in\n"
            "      --keyint N           frames between keyframes (default 48 = ~1 s at 48 kHz)\n"
            "      --lowpass HZ         audio bandwidth (default: chosen from quality/bitrate)\n"
            "      --complexity N       0..10 (default 5)\n"
            "      --no-short           disable short blocks (transient handling)\n"
            "      --no-ms              disable mid/side stereo\n"
            "      --hf-noise HZ        above the low-pass, keep each band's level as noise up to HZ\n"
            "                           (default 20000); --no-hf-noise turns it off (v1.0 behaviour)\n"
            "      --ambisonic          the input is ambisonic, ACN order, SN3D (4, 9 or 16 channels);\n"
            "                           writes a v2 stream, which ANCLE 1.0 cannot play\n"
            "      --denoise N          noise reduction before coding, 1..10 (default off): lowers steady\n"
            "                           background noise for a smaller file, and changes the sound\n"
            "      --studio             ANCLS, the studio version (default when OUT ends in .ancls): still\n"
            "                           lossy, but from 20.6 kHz to 24 kHz every band stays within 1.01 %%\n"
            "                           of the original, and above 24 kHz (96 kHz files) within 8.1 %%;\n"
            "                           no low-pass, VBR quality 8 unless -q is given\n"
            "      --studio-from HZ     where the ANCLS bound starts (default 20600; 0 = the whole band)\n"
            "      --studio-error PCT   ANCLS bound up to 24 kHz (default 1.01)\n"
            "      --studio-error-high PCT  ANCLS bound above 24 kHz (default 8.1)\n"
            "      --tag KEY=VALUE, --remove-tag KEY, --cover FILE, --no-cover, --no-tags\n"
            "                           tags and cover art (the source's are copied unless --no-tags)\n"
            "  ancle decode IN.ancl OUT.wav [--layers N] [--model FILE] [--bits 16|24|32]\n"
            "                                [--start SEC] [--duration SEC] [--cover-out FILE] [--no-tags]\n"
            "                                [--threads N] [--gpu [DEVICE]]\n"
            "      --threads N          decode on N CPU threads (default: all; 1 = the one-thread decoder)\n"
            "      --gpu [DEVICE]       inverse MDCT on a Vulkan GPU (see 'ancle backends')\n"
            "                           (text tags go into the WAV's LIST/INFO chunk)\n"
            "  ancle info IN.ancl\n"
            "  ancle backends           CPU kernel in use and the Vulkan GPUs found\n"
            "  ancle tags IN.ancl [--cover-out FILE]\n"
            "  ancle tag IN.ancl [--from SOURCE] [--clear] [--tag K=V] [--remove-tag K] [--cover F] [--no-cover]\n"
            "                           change tags in place (the audio is not touched)\n"
            "  ancle strip IN.ancl OUT.ancl --layers N   (drop enhancement layers, no re-encode)\n\n"
            "IN.wav may be '-' for stdin, e.g.  ffmpeg -i song.flac -f wav - | ancle encode - song.ancl\n"
            "IN may also be any file FFmpeg reads (an H.264/x264 or H.265/x265 video, .m4a, ...): its\n"
            "first audio stream is decoded with FFmpeg (needs ffmpeg on PATH).\n",
            "1.1.1");
}

static const char* modeName(int m) { return m == EM_ACM ? "acm" : (m == EM_LM ? "lm" : "mix"); }

static int cmdEncode(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    std::string in = argv[0], out = argv[1];
    EncoderConfig c;
    tagcli::Options topt;
    bool qGiven = false;
    auto endsWith = [](const std::string& s, const char* suf) {
        size_t n = strlen(suf);
        if (s.size() < n) return false;
        for (size_t i = 0; i < n; i++) if (tolower((unsigned char)s[s.size() - n + i]) != suf[i]) return false;
        return true;
    };
    if (endsWith(out, ".ancls")) c.studio = true;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) { fprintf(stderr, "missing value for %s\n", a.c_str()); exit(2); }
            return argv[++i];
        };
        if (a == "-q" || a == "--quality") { c.quality = (float)atof(val()); qGiven = true; }
        else if (a == "--studio") c.studio = true;
        else if (a == "--studio-from") { c.studio = true; c.studio_from_hz = (float)atof(val()); }
        else if (a == "--studio-error") { c.studio = true; c.studio_err = (float)atof(val()) / 100.f; }
        else if (a == "--studio-error-high") { c.studio = true; c.studio_err_high = (float)atof(val()) / 100.f; }
        else if (a == "-b" || a == "--bitrate") { c.bitrate = (uint32_t)(atof(val()) * 1000); if (c.bitrate_mode == 0) c.bitrate_mode = 1; }
        else if (a == "--cbr") c.bitrate_mode = 2;
        else if (a == "--layers") c.layers = atoi(val());
        else if (a == "--entropy") {
            std::string m = val();
            c.entropy_mode = m == "acm" ? EM_ACM : (m == "lm" ? EM_LM : EM_MIX);
        } else if (a == "--model") c.model_path = val();
        else if (a == "--keyint") c.keyframe_interval = atoi(val());
        else if (a == "--lowpass") c.lowpass_hz = (float)atof(val());
        else if (a == "--complexity") c.complexity = atoi(val());
        else if (a == "--no-short") c.allow_short = false;
        else if (a == "--no-ms") c.allow_ms = false;
        else if (a == "--hf-noise") c.hf_noise_hz = (float)atof(val());
        else if (a == "--no-hf-noise") c.hf_noise_hz = -1.f;
        else if (a == "--ambisonic") c.ambisonic = true;
        else if (a == "--denoise") c.denoise = (float)atof(val());
        else if (tagcli::parse(a, i, argc, argv, topt)) continue;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (c.bitrate_mode == 2 && c.bitrate == 0) { fprintf(stderr, "--cbr needs --bitrate\n"); return 2; }
    if (c.studio && !qGiven && c.bitrate_mode == 0) c.quality = 8.0f;
    WavReader w;
    std::string err;
    FfmpegPipe ff;
    bool viaFfmpeg = !looksLikeWav(in);
    if (viaFfmpeg) {
        // Not WAV (e.g. an x264/x265 video or an .m4a): decode its first audio stream with FFmpeg.
        FILE* p = ff.open(in, "f32", &err);
        if (!p || !w.open(p, false, &err)) {
            ff.finish(nullptr);
            fprintf(stderr, "error: %s\n", err.empty() ? "FFmpeg could not read the input" : err.c_str());
            return 1;
        }
    } else if (!w.open(in, &err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    c.sample_rate = w.sampleRate();
    c.channels = w.channels();
    c.channel_mask = w.channelMask();
    auto t0 = std::chrono::steady_clock::now();
    try {
        Encoder enc(c);
        if (!enc.warning().empty()) fprintf(stderr, "warning: %s\n", enc.warning().c_str());
        if (w.totalFrames()) enc.setTotalSamples(w.totalFrames());  // else patched on close
        AnclWriter wr;
        if (!wr.open(out, enc.header(), &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        EncodedPacket p;
        std::vector<float> chunk((size_t)4096 * w.channels());
        uint64_t frames = 0;
        size_t n;
        while ((n = w.read(chunk.data(), 4096)) > 0) {
            enc.push(chunk.data(), n);
            frames += n;
            while (enc.pop(p)) wr.write(p.data, p.frame_index, p.keyframe);
        }
        enc.flush();
        while (enc.pop(p)) wr.write(p.data, p.frame_index, p.keyframe);
        if (viaFfmpeg && !ff.finish(&err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        avtags::Tags tags;
        if (!tagcli::gather(in, topt, tags, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        wr.setTags(tags);
        if (!wr.close(frames, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        double dur = (double)frames / w.sampleRate();
        const auto& s = enc.stats();
        FILE* f = fopen(out.c_str(), "rb");
        long fsize = 0;
        if (f) { fseek(f, 0, SEEK_END); fsize = ftell(f); fclose(f); }
        fprintf(stderr, "%s: %.2f s, %u Hz, %d ch -> %ld bytes, %.1f kbit/s (packets %.1f kbit/s",
                out.c_str(), dur, w.sampleRate(), w.channels(), fsize, fsize * 8.0 / dur / 1000.0,
                s.bytes * 8.0 / dur / 1000.0);
        for (int l = 1; l < c.layers; l++) fprintf(stderr, ", layer %d %.1f", l, s.layer_bytes[l] * 8.0 / dur / 1000.0);
        fprintf(stderr, "), entropy %s, %lld short frames, encoded in %.2f s (%.1fx realtime)\n",
                modeName(enc.header().entropy_mode), (long long)s.short_frames, secs, dur / secs);
        if (getenv("ANCLE_STATS")) {
            auto& ss = syntaxStats();
            fprintf(stderr, "side %.1f kbit/s, coef %.1f kbit/s, bands coded/noise/zero %ld/%ld/%ld, coded coefs %ld (%.2f bit/coef)\n",
                    ss.side * 8 / dur / 1000, ss.coef * 8 / dur / 1000, ss.coded, ss.noise, ss.zero, ss.ncoef, ss.coef * 8 / ss.ncoef);
        }
    } catch (const std::exception& ex) {
        fprintf(stderr, "error: %s\n", ex.what());
        return 1;
    }
    return 0;
}

static int cmdDecode(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    std::string in = argv[0], out = argv[1], model, coverOut;
    bool noTags = false;
    int layers = 0, bits = 16, threads = 0, gpu = -2;
    double start = 0, duration = -1;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--gpu") {
            gpu = -1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') gpu = atoi(argv[++i]);
            continue;
        }
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) { fprintf(stderr, "missing value for %s\n", a.c_str()); exit(2); }
            return argv[++i];
        };
        if (a == "--layers") layers = atoi(val());
        else if (a == "--model") model = val();
        else if (a == "--bits") bits = atoi(val());
        else if (a == "--start") start = atof(val());
        else if (a == "--duration") duration = atof(val());
        else if (a == "--cover-out") coverOut = val();
        else if (a == "--no-tags") noTags = true;
        else if (a == "--threads") threads = atoi(val());
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    AnclReader r;
    std::string err;
    if (!r.open(in, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    auto t0 = std::chrono::steady_clock::now();
    try {
        Decoder d(r.header(), model);
        const auto& H = r.header();
        int64_t startSample = (int64_t)std::llround(start * H.sample_rate);
        if (startSample > 0) {
            // Output sample s comes from frame s/1024 + 1; begin at the keyframe before it.
            int64_t target = startSample / kFrame + 1;
            int64_t kf = r.seekFrame(target - 1);
            int64_t validFrom = kf * kFrame;  // first valid output sample (stream coordinates)
            d.resetForSeek(kf, startSample - validFrom);
        }
        int64_t maxFrames = duration >= 0 ? (int64_t)std::llround(duration * H.sample_rate) : -1;
        uint64_t expect = 0;  // output length if the stream is intact, so pipes need no patching
        if (H.total_samples) {
            int64_t left = (int64_t)H.total_samples - std::max<int64_t>(0, startSample);
            if (maxFrames >= 0) left = std::min(left, maxFrames);
            expect = (uint64_t)std::max<int64_t>(0, left);
        }
        WavWriter ww;
        if (!noTags) ww.setExtraChunk(avtags::wavInfo(r.tags()));
        if (!coverOut.empty() && !tagcli::writeCover(r.tags(), coverOut, &err))
            fprintf(stderr, "warning: %s\n", err.c_str());
        if (!ww.open(out, H.sample_rate, H.channels, H.channel_mask, bits, expect, &err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        AnclPacket p;
        int concealed = 0;
        std::vector<float> buf;
        int64_t done = 0;
        if (startSample <= 0 && maxFrames < 0 && (threads != 1 || gpu != -2)) {
            // Whole file: decode keyframe stretches in parallel (same samples as one thread).
            std::vector<AnclPacket> all;
            while (r.next(p)) all.push_back(std::move(p));
            std::unique_ptr<SynthBackend> synth;
            if (gpu != -2) {
                std::string why;
                synth = makeVulkanSynth(gpu, &why);
                if (!synth) fprintf(stderr, "warning: no GPU (%s); decoding on the CPU\n", why.c_str());
            }
            ParallelOptions po;
            po.threads = threads;
            po.maxLayers = layers;
            po.synth = synth.get();
            po.modelPath = model;
            ParallelStats ps;
            bool wok = true;
            if (!decodeParallel(H, all, po, [&](const float* pcm, size_t n) {
                    if (wok && !ww.write(pcm, n)) wok = false;
                    done += (int64_t)n;
                }, &ps, &err)) {
                fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
            if (!wok) { fprintf(stderr, "error: write failed\n"); return 1; }
            if (!ww.close(&err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
            double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            double dur = (double)done / H.sample_rate;
            std::string how = ps.parallel ? std::to_string(ps.threads) + " threads, " + std::to_string(ps.segments) +
                                                " keyframe stretches, synthesis on " + ps.synth
                                          : "one thread (" + ps.reason + ")";
            fprintf(stderr, "%s: %.2f s decoded in %.2f s (%.1fx realtime), %s, cpu kernel %s, model %s\n",
                    out.c_str(), dur, secs, dur / secs, how.c_str(), cpuKernelName(cpuKernels().kind),
                    d.modelInfo().c_str());
            return 0;
        }
        while (r.next(p)) {
            buf.clear();
            if (d.decodeFrame(p.frame_index, p.data.data(), p.data.size(), buf, layers, p.page_ok) !=
                PacketStatus::Ok)
                concealed++;
            int64_t n = (int64_t)(buf.size() / H.channels);
            if (maxFrames >= 0) n = std::min(n, maxFrames - done);
            if (n > 0 && !ww.write(buf.data(), (size_t)n)) { fprintf(stderr, "error: write failed\n"); return 1; }
            done += std::max<int64_t>(n, 0);
            if (maxFrames >= 0 && done >= maxFrames) break;
        }
        if (!ww.close(&err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        double dur = (double)done / H.sample_rate;
        fprintf(stderr, "%s: %.2f s decoded in %.2f s (%.1fx realtime), layers %d, model %s%s\n", out.c_str(), dur,
                secs, dur / secs, d.layersUsed(), d.modelInfo().c_str(),
                concealed ? (", " + std::to_string(concealed) + " packets concealed").c_str() : "");
    } catch (const std::exception& ex) {
        fprintf(stderr, "error: %s\n", ex.what());
        return 1;
    }
    return 0;
}

static int cmdInfo(int argc, char** argv) {
    if (argc < 1) { usage(); return 2; }
    AnclReader r;
    std::string err;
    if (!r.open(argv[0], &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    const auto& h = r.header();
    printf("ANCLE stream v%d\n", h.version);
    printf("  sample rate     %u Hz\n  channels        %d (mask 0x%x)%s\n", h.sample_rate, h.channels, h.channel_mask,
           (h.profile & kProfileAmbisonic) ? ", ambisonic (ACN, SN3D)" : "");
    if (h.profile & kProfileStudio) printf("  profile         ANCLS (studio): error-bounded from 20.6 kHz up\n");
    printf("  frame size      %d, pre-skip %d\n", h.frame_size, h.pre_skip);
    printf("  total samples   %llu (%.3f s)\n", (unsigned long long)h.total_samples,
           (double)h.total_samples / h.sample_rate);
    printf("  entropy coding  %s\n", modeName(h.entropy_mode));
    if (h.entropy_mode != EM_ACM) {
        printf("  token model     %s (hash ", h.model_id.c_str());
        for (auto x : h.model_hash) printf("%02x", x);
        printf(")\n");
    }
    printf("  rate mode       %s", h.bitrate_mode == 0 ? "VBR" : (h.bitrate_mode == 1 ? "ABR" : "CBR"));
    if (h.nominal_bitrate) printf(" %u bit/s", h.nominal_bitrate);
    printf("\n  layers          %d\n  keyframe every  %d frames\n  frames          %lld\n", h.num_layers,
           h.keyframe_interval, (long long)r.frameCount());
    // Per-layer byte totals.
    AnclPacket p;
    uint64_t lb[kMaxLayers] = {}, total = 0;
    int bad = 0;
    while (r.next(p)) {
        PacketInfo pi;
        total += p.data.size();
        if (!p.page_ok || !parsePacket(p.data.data(), p.data.size(), pi)) { bad++; continue; }
        for (int l = 0; l < pi.layers; l++) lb[l] += pi.layer_size[l];
    }
    double dur = (double)h.total_samples / h.sample_rate;
    if (dur > 0) {
        printf("  packet bitrate  %.1f kbit/s", total * 8 / dur / 1000);
        for (int l = 0; l < h.num_layers; l++) printf(" | layer %d %.1f", l, lb[l] * 8 / dur / 1000);
        printf("\n");
    }
    if (bad || r.corruptPages()) printf("  WARNING: %d bad packets, %d corrupt pages\n", bad, r.corruptPages());
    if (!r.tags().empty()) {
        printf("  tags\n");
        tagcli::print(r.tags(), "    ");
    }
    return 0;
}

// ancle tags IN [--cover-out FILE]
static int cmdTags(int argc, char** argv) {
    if (argc < 1) { usage(); return 2; }
    AnclReader r;
    std::string err, coverOut;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--cover-out" && i + 1 < argc) coverOut = argv[++i];
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (!r.open(argv[0], &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    if (r.tags().empty()) printf("(no tags)\n");
    tagcli::print(r.tags(), "");
    if (!coverOut.empty() && !tagcli::writeCover(r.tags(), coverOut, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    return 0;
}

// ancle tag FILE [--from SRC] [--clear] [--tag K=V]... [--remove-tag K] [--cover F] [--no-cover]
static int cmdTag(int argc, char** argv) {
    if (argc < 1) { usage(); return 2; }
    tagcli::Options o;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (!tagcli::parse(a, i, argc, argv, o)) { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    AnclReader r;
    std::string err;
    if (!r.open(argv[0], &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    avtags::Tags t = o.clear ? avtags::Tags() : r.tags();
    if (!o.from.empty()) {
        avtags::Tags src;
        if (!ancle::FfmpegPipe::probeTags(o.from, src)) { fprintf(stderr, "error: cannot read tags from %s (needs ffprobe)\n", o.from.c_str()); return 1; }
        for (auto& x : src.text) t.set(x.key, x.value);
        if (!src.pictures.empty()) t.pictures = src.pictures;
    }
    if (!tagcli::apply(t, o, &err) || !rewriteAnclTags(argv[0], t, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    tagcli::print(t, "");
    return 0;
}

static int cmdStrip(int argc, char** argv) {
    if (argc < 4 || std::string(argv[2]) != "--layers") { usage(); return 2; }
    int keep = atoi(argv[3]);
    AnclReader r;
    std::string err;
    if (!r.open(argv[0], &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    StreamHeader h = r.header();
    if (keep < 1 || keep > h.num_layers) { fprintf(stderr, "error: --layers must be 1..%d\n", h.num_layers); return 2; }
    h.num_layers = (uint8_t)keep;
    AnclWriter w;
    if (!w.open(argv[1], h, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    w.setTags(r.tags());
    AnclPacket p;
    while (r.next(p)) {
        PacketInfo pi;
        if (!p.page_ok || !parsePacket(p.data.data(), p.data.size(), pi)) { w.write(p.data, p.frame_index, p.keyframe); continue; }
        std::vector<std::vector<uint8_t>> layers;
        for (int l = 0; l < std::min(keep, pi.layers); l++)
            layers.emplace_back(pi.layer_data[l], pi.layer_data[l] + pi.layer_size[l]);
        w.write(buildPacket(pi.keyframe, pi.last, pi.end_trim, layers), p.frame_index, p.keyframe);
    }
    return w.close(h.total_samples, &err) ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    std::string cmd = argv[1];
    if (cmd == "encode") return cmdEncode(argc - 2, argv + 2);
    if (cmd == "decode") return cmdDecode(argc - 2, argv + 2);
    if (cmd == "backends") {
        printf("CPU kernel: %s (supported:", cpuKernelName(cpuKernels().kind));
        for (CpuKernel k : {CpuKernel::Generic, CpuKernel::Avx2, CpuKernel::AvxVnni, CpuKernel::Avx512})
            if (cpuSupports(k)) printf(" %s", cpuKernelName(k));
        printf("; set ANCLE_CPU to force one)\nThreads: %u\nVulkan GPUs:\n%s", std::thread::hardware_concurrency(),
               listVulkanDevices().c_str());
        return 0;
    }
    if (cmd == "info") return cmdInfo(argc - 2, argv + 2);
    if (cmd == "strip") return cmdStrip(argc - 2, argv + 2);
    if (cmd == "tags") return cmdTags(argc - 2, argv + 2);
    if (cmd == "tag") return cmdTag(argc - 2, argv + 2);
    usage();
    return 2;
}
