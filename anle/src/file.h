// .anne files and integer WAV I/O.
//
// .anne layout:
//   header (Header::serialize, 51 bytes)
//   blocks: "ANLB" u64 first_frame u32 frames u32 size u32 crc32(first_frame .. size, payload) payload
//   index:  "ANIX" u32 count { u64 first_frame, u64 file_offset } x count
//   trailer: u64 index_offset "ANED"
#pragma once
#include <cstdio>
#include <string>
#include <vector>

#include "anle.h"
#include "../../ancle/src/tags.h"

namespace anle {

struct PcmInfo {
    uint32_t sample_rate = 0;
    int channels = 0;
    int bits = 0;
    uint32_t channel_mask = 0;
    uint64_t total_frames = 0;  // 0 = unknown (pipe)
};

// Streaming reader for integer PCM WAV (8/16/24/32-bit). "-" = stdin.
class WavIn {
public:
    ~WavIn();
    bool open(const std::string& path, PcmInfo& info, std::string* err);
    bool open(FILE* f, bool own, PcmInfo& info, std::string* err);  // e.g. a pipe from FFmpeg
    size_t read(int32_t* out, size_t frames);  // interleaved, sign-extended

private:
    FILE* f_ = nullptr;
    bool own_ = false;
    int ch_ = 0, bps_ = 0;
    uint64_t left_ = 0;
    std::vector<uint8_t> buf_;
};

class WavOut {
public:
    ~WavOut();
    bool open(const std::string& path, const PcmInfo& info, uint64_t expectedFrames, std::string* err);
    bool write(const int32_t* in, size_t frames);
    bool close(std::string* err);
    // A RIFF chunk (e.g. LIST/INFO tags) written before the data; call before open().
    void setExtraChunk(std::vector<uint8_t> c) { extra_ = std::move(c); }

private:
    std::vector<uint8_t> header(uint64_t frames) const;
    std::vector<uint8_t> extra_;
    FILE* f_ = nullptr;
    bool own_ = false;
    PcmInfo info_;
    int bps_ = 2;
    uint64_t expected_ = 0, written_ = 0;
    std::vector<uint8_t> buf_;
};

class AnneWriter {
public:
    ~AnneWriter();
    bool open(const std::string& path, const Header& h, std::string* err);
    bool writeBlock(const std::vector<uint8_t>& payload, uint64_t firstFrame, uint32_t frames);
    // Tags and cover art, written after the index when the file is closed.
    void setTags(const avtags::Tags& t) { tags_ = t; }
    // Writes the index and trailer and rewrites the header (total, hash, exactness).
    bool close(const Header& finalHeader, std::string* err);

private:
    FILE* f_ = nullptr;
    bool own_ = false;
    uint64_t offset_ = 0;
    std::vector<std::pair<uint64_t, uint64_t>> index_;
    size_t headerSize_ = 0;
    avtags::Tags tags_;
};

// Rewrites the tags of an existing .anne file in place (the audio blocks are not touched).
bool rewriteAnneTags(const std::string& path, const avtags::Tags& tags, std::string* err);

struct AnneBlock {
    uint64_t first_frame = 0;
    uint32_t frames = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
    bool crc_ok = true;
};

class AnneReader {
public:
    bool open(const std::string& path, std::string* err);  // reads the whole file ("-" = stdin)
    const Header& header() const { return hdr_; }
    bool next(AnneBlock& b);                 // false at the end
    uint64_t seekFrame(uint64_t frame);      // positions at the block holding `frame`; returns its first frame
    int corruptBlocks() const { return corrupt_; }
    const avtags::Tags& tags() const { return tags_; }

private:
    avtags::Tags tags_;
    std::vector<uint8_t> buf_;
    Header hdr_;
    size_t pos_ = 0, start_ = 0, end_ = 0;
    std::vector<std::pair<uint64_t, uint64_t>> index_;
    int corrupt_ = 0;
};

}  // namespace anle
