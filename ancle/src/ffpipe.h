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

private:
    FILE* f_ = nullptr;
#if !defined(_WIN32)
    pid_t pid_ = 0;
#else
    int pid_ = 0;
#endif
};

}  // namespace ancle
