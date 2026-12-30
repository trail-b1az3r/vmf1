// Standalone .ancl stream: header, CRC-protected pages of packets, and a seek index.
#pragma once
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "codec.h"
#include "tags.h"

namespace ancle {

struct AnclPacket {
    std::vector<uint8_t> data;
    int64_t frame_index = 0;
    bool keyframe = false;
    bool page_ok = true;  // false: the page CRC failed (data may be corrupt)
};

// Output target for AnclWriter (a FILE*, or e.g. an Amplitude File in the SDK plugin).
struct ByteSink {
    virtual ~ByteSink() = default;
    virtual bool write(const uint8_t* p, size_t n) = 0;
    virtual bool seekTo(uint64_t pos) = 0;  // may return false (non-seekable)
    virtual bool close() { return true; }
};

class AnclWriter {
public:
    bool open(const std::string& path, const StreamHeader& h, std::string* err);
    bool open(ByteSink* sink, const StreamHeader& h);  // sink is not owned
    void write(const std::vector<uint8_t>& pkt, int64_t frameIndex, bool keyframe);
    // Tags and cover art, written after the index when the file is closed.
    void setTags(const avtags::Tags& t) { tags_ = t; }
    // Writes the last page, the seek index and patches total_samples into the header.
    bool close(uint64_t totalSamples, std::string* err);

private:
    void flushPage();
    void out(const std::vector<uint8_t>& b);
    ByteSink* sink_ = nullptr;
    std::unique_ptr<ByteSink> owned_;
    StreamHeader hdr_;
    std::vector<std::vector<uint8_t>> page_;
    int64_t pageFirst_ = 0;
    bool pageKey_ = false;
    std::vector<std::pair<int64_t, uint64_t>> index_;  // keyframe frame index -> file offset
    uint64_t offset_ = 0;
    avtags::Tags tags_;
};

// Rewrites the tags of an existing .ancl file in place (the packets are not touched).
bool rewriteAnclTags(const std::string& path, const avtags::Tags& tags, std::string* err);

class AnclReader {
public:
    bool open(const std::string& path, std::string* err);
    bool openMemory(std::vector<uint8_t> data, std::string* err);
    const StreamHeader& header() const { return hdr_; }
    const std::vector<uint8_t>& headerBytes() const { return hdrBytes_; }
    bool next(AnclPacket& p);  // false at end of stream
    // Position so that next() returns the keyframe at or before `frame`. Returns that keyframe index.
    int64_t seekFrame(int64_t frame);
    int64_t frameCount() const { return frameCount_; }
    int corruptPages() const { return corruptPages_; }
    const avtags::Tags& tags() const { return tags_; }

private:
    bool readPage();
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
    StreamHeader hdr_;
    std::vector<uint8_t> hdrBytes_;
    std::vector<AnclPacket> pending_;
    size_t pendingPos_ = 0;
    std::vector<std::pair<int64_t, uint64_t>> index_;
    size_t dataEnd_ = 0;
    int64_t frameCount_ = 0;
    int corruptPages_ = 0;
    avtags::Tags tags_;
};

}  // namespace ancle
