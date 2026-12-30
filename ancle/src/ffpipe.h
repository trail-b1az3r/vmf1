// Reads the first audio stream of any FFmpeg-readable file (MP4/MKV with H.264/x264 or
// HEVC/x265 video, .m4a with AAC or ALAC, FLAC, Opus, ...) as WAV through a pipe, so the ancle
// and anle tools accept more than WAV. Runs the `ffmpeg` and `ffprobe` found on PATH (or
// $ANCLE_FFMPEG / $ANCLE_FFPROBE). POSIX only; no shell is involved.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "tags.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace ancle {

inline bool looksLikeWav(const std::string& path) {
    if (path == "-") return true;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return true;  // let the WAV reader report the error
    char h[12] = {};
    size_t n = fread(h, 1, 12, f);
    fclose(f);
    return n == 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0;
}

class FfmpegPipe {
public:
    ~FfmpegPipe() { finish(nullptr); }

    // Runs a program and returns its standard output (for ffprobe).
    static bool capture(const std::vector<std::string>& args, std::string& out) {
#if defined(_WIN32)
        (void)args; (void)out;
        return false;
#else
        int fd[2];
        if (pipe(fd) != 0) return false;
        pid_t pid = fork();
        if (pid < 0) { close(fd[0]); close(fd[1]); return false; }
        if (pid == 0) {
            dup2(fd[1], 1);
            close(fd[0]); close(fd[1]);
            FILE* devnull = fopen("/dev/null", "w");
            if (devnull) dup2(fileno(devnull), 2);
            std::vector<char*> av;
            for (auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
            av.push_back(nullptr);
            execvp(av[0], av.data());
            _exit(127);
        }
        close(fd[1]);
        char buf[4096];
        ssize_t r;
        while ((r = read(fd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)r);
        close(fd[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        return WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
    }

    // Probes the first audio stream: returns "s16", "s24" or "s32" for the WAV sample format that
    // keeps all of the source's precision. Lossy decoders that output float (AAC, Opus, Vorbis,
    // MP3) give "s16", the depth such sources are normally mastered and played at; pass a depth
    // to the caller's --bits option to keep more of the decoder's output.
    static std::string integerFormatFor(const std::string& path) {
        std::string out;
        const char* probe = getenv("ANCLE_FFPROBE") ? getenv("ANCLE_FFPROBE") : "ffprobe";
        if (!capture({probe, "-v", "error", "-select_streams", "a:0", "-show_entries",
                      "stream=sample_fmt,bits_per_raw_sample", "-of", "default=nw=1", path}, out))
            return "s16";
        std::string fmt;
        int raw = 0;
        size_t p;
        if ((p = out.find("sample_fmt=")) != std::string::npos) fmt = out.substr(p + 11, out.find('\n', p) - p - 11);
        if ((p = out.find("bits_per_raw_sample=")) != std::string::npos) raw = atoi(out.c_str() + p + 20);
        if (fmt.rfind("u8", 0) == 0 || fmt.rfind("s16", 0) == 0) return raw > 16 ? "s24" : "s16";
        if (fmt.rfind("s32", 0) == 0) return raw > 0 && raw <= 24 ? "s24" : "s32";
        if (fmt.rfind("flt", 0) == 0 || fmt.rfind("dbl", 0) == 0) return raw > 16 ? "s24" : "s16";
        return "s16";
    }

    // Starts `ffmpeg -i path -map 0:a:0 -f wav -c:a pcm_<fmt>le -` and returns its stdout.
    // fmt: "s16", "s24", "s32" or "f32".
    FILE* open(const std::string& path, const std::string& fmt, std::string* err) {
#if defined(_WIN32)
        (void)path; (void)fmt;
        if (err) *err = "reading non-WAV input through FFmpeg is not supported on Windows yet; convert to WAV first";
        return nullptr;
#else
        const char* ff = getenv("ANCLE_FFMPEG") ? getenv("ANCLE_FFMPEG") : "ffmpeg";
        std::vector<std::string> args = {ff, "-hide_banner", "-nostdin", "-v", "error", "-i", path,
                                          "-map", "0:a:0", "-vn", "-sn", "-dn", "-f", "wav",
                                          "-c:a", "pcm_" + fmt + "le", "-"};
        int fd[2];
        if (pipe(fd) != 0) { if (err) *err = "pipe failed"; return nullptr; }
        pid_ = fork();
        if (pid_ < 0) { close(fd[0]); close(fd[1]); if (err) *err = "fork failed"; return nullptr; }
        if (pid_ == 0) {
            dup2(fd[1], 1);
            close(fd[0]); close(fd[1]);
            std::vector<char*> av;
            for (auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
            av.push_back(nullptr);
            execvp(av[0], av.data());
            fprintf(stderr, "error: cannot run %s (install FFmpeg to read non-WAV input)\n", ff);
            _exit(127);
        }
        close(fd[1]);
        f_ = fdopen(fd[0], "rb");
        return f_;
#endif
    }

    // Closes the pipe and waits for FFmpeg. Returns false if FFmpeg failed.
    bool finish(std::string* err) {
#if defined(_WIN32)
        (void)err;
        return true;
#else
        if (f_) { fclose(f_); f_ = nullptr; }
        if (pid_ <= 0) return true;
        int st = 0;
        waitpid(pid_, &st, 0);
        pid_ = 0;
        bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!ok && err) *err = "FFmpeg could not decode the input's audio (see the message above)";
        return ok;
#endif
    }

    // Reads the source's tags (title, artist, album, ...) and its cover art, if FFmpeg can see
    // them (MP4/M4A, FLAC, MP3/ID3, Ogg/Opus, Matroska, WAV LIST/INFO, ...). Returns false if
    // ffprobe is not available; tags are then simply not copied.
    static bool probeTags(const std::string& path, avtags::Tags& tags) {
        const char* probe = getenv("ANCLE_FFPROBE") ? getenv("ANCLE_FFPROBE") : "ffprobe";
        std::string out;
        if (path == "-" || !capture({probe, "-v", "error", "-show_entries",
                                     "format_tags:stream=index,codec_type,codec_name:stream_tags:stream_disposition=attached_pic",
                                     "-of", "flat", path}, out))
            return false;
        struct Kv { std::string key, value; };
        std::vector<Kv> lines;
        size_t i = 0;
        while (i < out.size()) {
            size_t e = out.find('\n', i);
            if (e == std::string::npos) e = out.size();
            std::string ln = out.substr(i, e - i);
            i = e + 1;
            size_t eq = ln.find('=');
            if (eq == std::string::npos) continue;
            std::string k = ln.substr(0, eq), v = ln.substr(eq + 1);
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                std::string u;
                for (size_t j = 1; j + 1 < v.size(); j++) {
                    if (v[j] == '\\' && j + 2 < v.size()) {
                        char c = v[++j];
                        u += c == 'n' ? '\n' : c == 'r' ? '\r' : c;
                    } else {
                        u += v[j];
                    }
                }
                v = u;
            }
            lines.push_back({k, v});
        }
        static const char* skip[] = {"major_brand", "minor_version", "compatible_brands", "handler_name", "vendor_id",
                                     "encoder", "duration", "creation_time", "language", "encoded_by_ffmpeg"};
        auto wanted = [&](const std::string& k) {
            for (auto s : skip)
                if (k == s) return false;
            return !k.empty();
        };
        auto lower = [](std::string k) {
            for (auto& c : k) c = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            return k;
        };
        // Container tags first, then the first audio stream's (Ogg, Opus and some Matroska files
        // keep them there).
        for (auto& l : lines)
            if (l.key.rfind("format.tags.", 0) == 0 && wanted(lower(l.key.substr(12)))) tags.set(l.key.substr(12), l.value);
        std::string audio, cover, coverCodec;
        for (auto& l : lines) {
            size_t a = std::string("streams.stream.").size();
            if (l.key.rfind("streams.stream.", 0) != 0) continue;
            size_t dot = l.key.find('.', a);
            if (dot == std::string::npos) continue;
            std::string idx = l.key.substr(a, dot - a), field = l.key.substr(dot + 1);
            if (field == "codec_type" && l.value == "audio" && audio.empty()) audio = idx;
            if (field == "disposition.attached_pic" && l.value == "1" && cover.empty()) cover = idx;
        }
        for (auto& l : lines) {
            std::string pre = "streams.stream." + audio + ".tags.";
            if (!audio.empty() && l.key.rfind(pre, 0) == 0) {
                std::string k = lower(l.key.substr(pre.size()));
                if (wanted(k) && !tags.get(k)) tags.set(k, l.value);
            }
            if (!cover.empty() && l.key == "streams.stream." + cover + ".codec_name") coverCodec = l.value;
        }
        if (!cover.empty()) {
            const char* ff = getenv("ANCLE_FFMPEG") ? getenv("ANCLE_FFMPEG") : "ffmpeg";
            std::string img;
            if (capture({ff, "-v", "error", "-nostdin", "-i", path, "-map", "0:" + cover, "-c", "copy", "-frames:v", "1",
                         "-f", "image2pipe", "-"}, img) && !img.empty()) {
                avtags::Picture p;
                p.type = 3;
                p.mime = coverCodec == "png" ? "image/png" : coverCodec == "webp" ? "image/webp"
                       : coverCodec == "gif" ? "image/gif" : coverCodec == "bmp" ? "image/bmp" : "image/jpeg";
                p.data.assign(img.begin(), img.end());
                tags.pictures.push_back(std::move(p));
            }
        }
        return true;
    }

    // Reads an image file as the front cover (replacing any cover already in tags).
    static bool loadCover(const std::string& file, avtags::Tags& tags, std::string* err) {
        FILE* f = fopen(file.c_str(), "rb");
        if (!f) { if (err) *err = "cannot open " + file; return false; }
        avtags::Picture p;
        uint8_t buf[65536];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), f)) > 0) p.data.insert(p.data.end(), buf, buf + r);
        fclose(f);
        p.type = 3;
        bool png = p.data.size() > 4 && p.data[0] == 0x89 && p.data[1] == 'P';
        bool webp = p.data.size() > 12 && memcmp(p.data.data() + 8, "WEBP", 4) == 0;
        p.mime = png ? "image/png" : webp ? "image/webp" : "image/jpeg";
        tags.pictures.clear();
        tags.pictures.push_back(std::move(p));
        return true;
    }

private:
    FILE* f_ = nullptr;
#if !defined(_WIN32)
    pid_t pid_ = 0;
#else
    int pid_ = 0;
#endif
};

}  // namespace ancle
