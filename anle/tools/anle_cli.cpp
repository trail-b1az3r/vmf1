// anle: command-line encoder/decoder for ANLE (.anne) files.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/anle.h"
#include "../src/file.h"
#include "../src/util.h"
#include "../../ancle/src/ffpipe.h"
#include "../../ancle/src/tagcli.h"

using namespace anle;

static void usage() {
    fprintf(stderr,
            "ANLE 1.1.0 — Advanced Next Lossless Encoder (format %d)\n\n"
            "usage:\n"
            "  anle encode IN.wav OUT.anne [options]\n"
            "      --level N      0 = lossless (default); 1..9 = nearly lossless: low bits under the\n"
            "                     masking threshold are rounded away, saving at most 6.35%% x N/9 of the\n"
            "                     lossless size (level 9: at most 6.35%%)\n"
            "      --block N      frames per block (default 8192; each block is a seek point)\n"
            "      --effort N     0..9 predictor search effort (default 5)\n"
            "      --bits N       non-WAV input only: decode to 16, 24 or 32-bit (default: the source's\n"
            "                     depth; 16 for lossy sources such as AAC)\n"
            "      --tag KEY=VALUE, --remove-tag KEY, --cover FILE, --no-cover, --no-tags\n"
            "                     tags and cover art (the source's are copied unless --no-tags)\n"
            "  anle decode IN.anne OUT.wav [--start SEC] [--duration SEC] [--cover-out FILE] [--no-tags]\n"
            "                     (text tags go into the WAV's LIST/INFO chunk)\n"
            "  anle test IN.anne            decode everything and check the stored PCM hash\n"
            "  anle info IN.anne\n"
            "  anle tags IN.anne [--cover-out FILE]\n"
            "  anle tag IN.anne [--from SOURCE] [--clear] [--tag K=V] [--remove-tag K] [--cover F] [--no-cover]\n"
            "                     change tags in place (the audio is not touched)\n\n"
            "IN.wav / OUT.wav may be '-' for stdin/stdout. Integer PCM WAV, 8/16/24/32-bit, 1..16 channels.\n"
            "IN may also be any file FFmpeg reads (an H.264/x264 or H.265/x265 video, .m4a, .flac, ...):\n"
            "its first audio stream is decoded with FFmpeg (needs ffmpeg and ffprobe on PATH).\n",
            kVersion);
}

static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static int cmdEncode(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    std::string in = argv[0], out = argv[1];
    EncoderConfig cfg;
    int forceBits = 0;  // non-WAV input: bit depth to decode to (0 = chosen from the source)
    tagcli::Options topt;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); }
            return argv[++i];
        };
        if (a == "--level") cfg.level = atoi(val());
        else if (a == "--block") cfg.block_size = (uint32_t)atoi(val());
        else if (a == "--effort") cfg.effort = atoi(val());
        else if (a == "--bits") forceBits = atoi(val());
        else if (tagcli::parse(a, i, argc, argv, topt)) continue;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (cfg.level < 0 || cfg.level > 9) { fprintf(stderr, "--level must be 0..9\n"); return 2; }
    if (cfg.block_size < 256 || cfg.block_size > 65536) { fprintf(stderr, "--block must be 256..65536\n"); return 2; }
    WavIn wi;
    PcmInfo pi;
    std::string err;
    ancle::FfmpegPipe ff;
    bool viaFfmpeg = !ancle::looksLikeWav(in);
    if (viaFfmpeg) {
        // Not WAV (e.g. an x264/x265 video or an .m4a): decode its first audio stream with FFmpeg,
        // at a bit depth that keeps everything the decoder outputs.
        if (forceBits && forceBits != 16 && forceBits != 24 && forceBits != 32) {
            fprintf(stderr, "--bits must be 16, 24 or 32\n");
            return 2;
        }
        std::string fmt = forceBits ? "s" + std::to_string(forceBits) : ancle::FfmpegPipe::integerFormatFor(in);
        FILE* p = ff.open(in, fmt, &err);
        if (!p || !wi.open(p, false, pi, &err)) {
            ff.finish(nullptr);
            fprintf(stderr, "error: %s\n", err.empty() ? "FFmpeg could not read the input" : err.c_str());
            return 1;
        }
        fprintf(stderr, "%s: reading the first audio stream through FFmpeg as %d-bit PCM\n", in.c_str(), pi.bits);
    } else if (!wi.open(in, pi, &err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    Header h;
    h.sample_rate = pi.sample_rate;
    h.channels = pi.channels;
    h.bits = pi.bits;
    h.channel_mask = pi.channel_mask;
    h.total_frames = pi.total_frames;
    h.block_size = cfg.block_size;
    h.level = cfg.level;
    h.exact = cfg.level == 0;
    AnneWriter w;
    if (!w.open(out, h, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    Encoder enc(h, cfg);
    Sha256 hash;
    std::vector<int32_t> buf((size_t)cfg.block_size * h.channels);
    uint64_t frames = 0;
    int rounded = 0, blocks = 0;
    bool exact = true;
    double t0 = now();
    size_t n;
    while ((n = wi.read(buf.data(), cfg.block_size)) > 0) {
        // Fill a whole block when the source is a pipe that delivers short reads.
        while (n < cfg.block_size) {
            size_t m = wi.read(buf.data() + n * h.channels, cfg.block_size - n);
            if (!m) break;
            n += m;
        }
        BlockStats st;
        auto payload = enc.encode(buf.data(), (int)n, &st);
        if (st.rounded_bits) { rounded++; exact = false; }
        hashSamples(hash, buf.data(), n * h.channels);
        if (!w.writeBlock(payload, frames, (uint32_t)n)) { fprintf(stderr, "error: write failed\n"); return 1; }
        frames += n;
        blocks++;
    }
    double secs = now() - t0;
    if (viaFfmpeg && !ff.finish(&err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    uint8_t d[32];
    hash.final(d);
    h.total_frames = frames;
    memcpy(h.pcm_hash, d, 16);
    h.exact = exact;
    {
        avtags::Tags tags;
        if (!tagcli::gather(in, topt, tags, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        w.setTags(tags);
    }
    if (!w.close(h, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    double dur = (double)frames / h.sample_rate;
    double rawBytes = (double)frames * h.channels * ((h.bits + 7) / 8);
    FILE* f = out == "-" ? nullptr : fopen(out.c_str(), "rb");
    long fsize = 0;
    if (f) { fseek(f, 0, SEEK_END); fsize = ftell(f); fclose(f); }
    fprintf(stderr, "%s: %.2f s, %u Hz, %d ch, %d-bit -> %ld bytes (%.2f%% of PCM, %.1f kbit/s), %s",
            out.c_str(), dur, h.sample_rate, h.channels, h.bits, fsize, rawBytes > 0 ? 100.0 * fsize / rawBytes : 0.0,
            dur > 0 ? fsize * 8.0 / dur / 1000.0 : 0.0, exact ? "lossless" : "nearly lossless");
    if (cfg.level > 0)
        fprintf(stderr, " (level %d: %d of %d blocks rounded, %.2f%% smaller than lossless)", cfg.level, rounded, blocks,
                100.0 * enc.savedFraction());
    fprintf(stderr, ", encoded in %.2f s (%.1fx realtime)\n", secs, secs > 0 ? dur / secs : 0.0);
    return 0;
}

static int decodeAll(const std::string& in, const std::string* out, double start, double duration,
                     const std::string& coverOut = "", bool noTags = false) {
    AnneReader r;
    std::string err;
    if (!r.open(in, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    const Header& h = r.header();
    PcmInfo pi{h.sample_rate, h.channels, h.bits, h.channel_mask, h.total_frames};
    uint64_t startFrame = start > 0 ? (uint64_t)std::llround(start * h.sample_rate) : 0;
    int64_t maxFrames = duration >= 0 ? (int64_t)std::llround(duration * h.sample_rate) : -1;
    uint64_t pos = 0;
    if (startFrame) pos = r.seekFrame(startFrame);
    uint64_t expect = h.total_frames > startFrame ? h.total_frames - startFrame : 0;
    if (maxFrames >= 0) expect = std::min<uint64_t>(expect, (uint64_t)maxFrames);
    WavOut wo;
    if (!noTags) wo.setExtraChunk(avtags::wavInfo(r.tags()));
    if (!coverOut.empty() && !tagcli::writeCover(r.tags(), coverOut, &err)) fprintf(stderr, "warning: %s\n", err.c_str());
    if (out && !wo.open(*out, pi, expect, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    Sha256 hash;
    std::vector<int32_t> pcm((size_t)h.block_size * h.channels);
    int bad = 0;
    int64_t done = 0;
    double t0 = now();
    AnneBlock b;
    while (r.next(b)) {
        // A missing or damaged block is replaced by silence of the right length.
        if (b.first_frame > pos) {
            uint64_t gap = std::min<uint64_t>(b.first_frame - pos, h.total_frames ? h.total_frames : (1ull << 32));
            std::vector<int32_t> z((size_t)std::min<uint64_t>(gap, 1u << 20) * h.channels, 0);
            uint64_t left = gap;
            while (left) {
                uint64_t k = std::min<uint64_t>(left, z.size() / h.channels);
                if (out) wo.write(z.data(), (size_t)k);
                hashSamples(hash, z.data(), (size_t)k * h.channels);
                left -= k;
                done += (int64_t)k;
            }
            pos = b.first_frame;
            bad++;
        } else if (b.first_frame < pos) {
            continue;
        }
        bool ok = b.crc_ok && decodeBlock(h, b.data, b.size, (int)b.frames, pcm.data());
        if (!ok) { std::fill(pcm.begin(), pcm.begin() + (size_t)b.frames * h.channels, 0); bad++; }
        size_t skip = 0;
        if (startFrame > pos) skip = (size_t)std::min<uint64_t>(startFrame - pos, b.frames);
        int64_t n = (int64_t)b.frames - (int64_t)skip;
        if (maxFrames >= 0) n = std::min<int64_t>(n, maxFrames - done);
        if (n > 0) {
            hashSamples(hash, pcm.data() + skip * h.channels, (size_t)n * h.channels);
            if (out && !wo.write(pcm.data() + skip * h.channels, (size_t)n)) { fprintf(stderr, "error: write failed\n"); return 1; }
            done += n;
        }
        pos += b.frames;
        if (maxFrames >= 0 && done >= maxFrames) break;
    }
    if (out && !wo.close(&err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    double secs = now() - t0;
    double dur = (double)done / h.sample_rate;
    bool full = startFrame == 0 && maxFrames < 0;
    uint8_t d[32];
    hash.final(d);
    bool hashOk = memcmp(d, h.pcm_hash, 16) == 0;
    fprintf(stderr, "%s: %.2f s decoded in %.2f s (%.1fx realtime)%s", out ? out->c_str() : in.c_str(), dur, secs,
            secs > 0 ? dur / secs : 0.0, bad ? (", " + std::to_string(bad) + " damaged or missing blocks muted").c_str() : "");
    if (full) fprintf(stderr, ", PCM hash %s", hashOk ? "matches" : "DOES NOT MATCH");
    if (full && hashOk) fprintf(stderr, " (%s)", h.exact ? "bit-identical to the original" : "nearly lossless stream");
    fprintf(stderr, "\n");
    if (full && h.total_frames && (uint64_t)done != h.total_frames) return 3;
    return full && !hashOk ? 3 : 0;
}

static int cmdDecode(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    std::string in = argv[0], out = argv[1];
    double start = 0, duration = -1;
    std::string coverOut;
    bool noTags = false;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--no-tags") { noTags = true; continue; }
        if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); return 2; }
        if (a == "--start") start = atof(argv[++i]);
        else if (a == "--duration") duration = atof(argv[++i]);
        else if (a == "--cover-out") coverOut = argv[++i];
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    return decodeAll(in, &out, start, duration, coverOut, noTags);
}

static int cmdInfo(const char* path) {
    AnneReader r;
    std::string err;
    if (!r.open(path, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    const Header& h = r.header();
    printf("ANLE stream v%d\n  sample rate     %u Hz\n  channels        %d (mask 0x%x)\n  bits            %d\n", kVersion,
           h.sample_rate, h.channels, h.channel_mask, h.bits);
    printf("  frames          %llu (%.3f s)\n  block size      %u\n", (unsigned long long)h.total_frames,
           h.sample_rate ? (double)h.total_frames / h.sample_rate : 0.0, h.block_size);
    printf("  mode            %s", h.level == 0 ? "lossless" : "nearly lossless");
    if (h.level) printf(" (level %d, %s)", h.level, h.exact ? "no block needed rounding: bit-identical" : "some low bits rounded");
    printf("\n  PCM hash        ");
    for (int i = 0; i < 16; i++) printf("%02x", h.pcm_hash[i]);
    AnneBlock b;
    size_t blocks = 0, bytes = 0;
    while (r.next(b)) { blocks++; bytes += b.size; }
    printf("\n  blocks          %zu (%zu payload bytes, %d damaged)\n", blocks, bytes, r.corruptBlocks());
    if (!r.tags().empty()) {
        printf("  tags\n");
        tagcli::print(r.tags(), "    ");
    }
    return 0;
}

static int cmdTags(int argc, char** argv) {
    if (argc < 1) { usage(); return 2; }
    std::string err, coverOut;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--cover-out" && i + 1 < argc) coverOut = argv[++i];
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    AnneReader r;
    if (!r.open(argv[0], &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    if (r.tags().empty()) printf("(no tags)\n");
    tagcli::print(r.tags(), "");
    if (!coverOut.empty() && !tagcli::writeCover(r.tags(), coverOut, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    return 0;
}

static int cmdTag(int argc, char** argv) {
    if (argc < 1) { usage(); return 2; }
    tagcli::Options o;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (!tagcli::parse(a, i, argc, argv, o)) { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    AnneReader r;
    std::string err;
    if (!r.open(argv[0], &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    avtags::Tags t = o.clear ? avtags::Tags() : r.tags();
    if (!o.from.empty()) {
        avtags::Tags src;
        if (!ancle::FfmpegPipe::probeTags(o.from, src)) { fprintf(stderr, "error: cannot read tags from %s (needs ffprobe)\n", o.from.c_str()); return 1; }
        for (auto& x : src.text) t.set(x.key, x.value);
        if (!src.pictures.empty()) t.pictures = src.pictures;
    }
    if (!tagcli::apply(t, o, &err) || !rewriteAnneTags(argv[0], t, &err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    tagcli::print(t, "");
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    std::string c = argv[1];
    if (c == "encode") return cmdEncode(argc - 2, argv + 2);
    if (c == "decode") return cmdDecode(argc - 2, argv + 2);
    if (c == "test" && argc >= 3) return decodeAll(argv[2], nullptr, 0, -1);
    if (c == "info" && argc >= 3) return cmdInfo(argv[2]);
    if (c == "tags") return cmdTags(argc - 2, argv + 2);
    if (c == "tag") return cmdTag(argc - 2, argv + 2);
    usage();
    return 2;
}
