// Command-line handling of tags and cover art, shared by the ancle and anle tools.
#pragma once
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "ffpipe.h"
#include "tags.h"

namespace tagcli {

struct Options {
    bool none = false;                                    // --no-tags: copy nothing from the source
    std::vector<std::pair<std::string, std::string>> set; // --tag KEY=VALUE
    std::vector<std::string> remove;                      // --remove-tag KEY
    std::string cover;                                    // --cover FILE
    bool noCover = false;                                 // --no-cover
    std::string from;                                     // --from FILE (tag command)
    bool clear = false;                                   // --clear (tag command)
};

// Handles one tag option at argv[i]; returns true if it was one. Exits on a bad value.
inline bool parse(const std::string& a, int& i, int argc, char** argv, Options& o) {
    auto val = [&]() -> std::string {
        if (i + 1 >= argc) { fprintf(stderr, "missing value for %s\n", a.c_str()); exit(2); }
        return argv[++i];
    };
    if (a == "--no-tags") o.none = true;
    else if (a == "--tag") {
        std::string kv = val();
        size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) { fprintf(stderr, "--tag needs KEY=VALUE\n"); exit(2); }
        o.set.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
    } else if (a == "--remove-tag") o.remove.push_back(val());
    else if (a == "--cover") o.cover = val();
    else if (a == "--no-cover") o.noCover = true;
    else if (a == "--from") o.from = val();
    else if (a == "--clear") o.clear = true;
    else return false;
    return true;
}

inline std::string lower(std::string k) {
    for (auto& c : k) c = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return k;
}

// Applies --tag, --remove-tag, --cover and --no-cover on top of `t`.
inline bool apply(avtags::Tags& t, const Options& o, std::string* err) {
    for (auto& r : o.remove) {
        std::string k = lower(r);
        std::vector<avtags::Text> keep;
        for (auto& x : t.text)
            if (x.key != k) keep.push_back(x);
        t.text = keep;
    }
    for (auto& kv : o.set) t.set(kv.first, kv.second);
    if (o.noCover) t.pictures.clear();
    if (!o.cover.empty() && !ancle::FfmpegPipe::loadCover(o.cover, t, err)) return false;
    return true;
}

// The tags to store when encoding `input`: the source's own (through ffprobe), then the options.
inline bool gather(const std::string& input, const Options& o, avtags::Tags& t, std::string* err) {
    if (!o.none) ancle::FfmpegPipe::probeTags(input, t);
    return apply(t, o, err);
}

inline void print(const avtags::Tags& t, const char* indent) {
    for (auto& x : t.text) {
        std::string v = x.value;
        for (auto& c : v) if (c == '\n' || c == '\r') c = ' ';
        if (v.size() > 200) v = v.substr(0, 200) + "...";
        printf("%s%-15s %s\n", indent, x.key.c_str(), v.c_str());
    }
    for (auto& p : t.pictures)
        printf("%s%-15s %s, %zu bytes (picture type %d)\n", indent, "cover art", p.mime.c_str(), p.data.size(), p.type);
}

inline bool writeCover(const avtags::Tags& t, const std::string& path, std::string* err) {
    if (t.pictures.empty()) { if (err) *err = "the file has no cover art"; return false; }
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { if (err) *err = "cannot create " + path; return false; }
    const auto& d = t.pictures[0].data;
    bool ok = fwrite(d.data(), 1, d.size(), f) == d.size();
    ok = fclose(f) == 0 && ok;
    if (!ok && err) *err = "cannot write " + path;
    return ok;
}

inline const char* help() {
    return "tags (encode copies the source's tags and cover art unless --no-tags):\n"
           "  --tag KEY=VALUE      set a tag (repeatable), e.g. --tag title=\"Song\" --tag artist=Me\n"
           "  --remove-tag KEY     drop a tag     --cover FILE  set the cover art (JPEG/PNG)\n"
           "  --no-cover           drop the cover art\n";
}

}  // namespace tagcli
