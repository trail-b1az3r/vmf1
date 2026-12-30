// .ancl layout:
//   stream header (see StreamHeader::serialize)
//   pages:  "AnPg" u32 first_frame u8 count u8 flags(bit0: first packet is a keyframe)
//           varint size[count]  u32 crc32(first_frame .. end of payloads)  payloads...
//   index:  "AnIx" u32 count  { u64 frame, u64 offset } * count
//   trailer: u64 index_offset "AnEd"
#include "anclfile.h"

#include <algorithm>
#include <cstring>
#include <unistd.h>

namespace ancle {

static void putVar(std::vector<uint8_t>& b, size_t v) {
    while (v >= 0x80) { b.push_back((uint8_t)(v | 0x80)); v >>= 7; }
    b.push_back((uint8_t)v);
}
static void put32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (8 * i))); }
static void put64(std::vector<uint8_t>& b, uint64_t v) { for (int i = 0; i < 8; i++) b.push_back((uint8_t)(v >> (8 * i))); }
static uint32_t get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t get64(const uint8_t* p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

namespace {
struct FileSink : ByteSink {
    FILE* f;
    bool own;
    FileSink(FILE* f_, bool o) : f(f_), own(o) {}
    bool write(const uint8_t* p, size_t n) override { return fwrite(p, 1, n, f) == n; }
    bool seekTo(uint64_t pos) override { return own && fseek(f, (long)pos, SEEK_SET) == 0; }
    bool close() override {
        bool ok = !ferror(f);
        if (own) fclose(f); else fflush(f);
        return ok;
    }
};
}  // namespace

void AnclWriter::out(const std::vector<uint8_t>& b) { sink_->write(b.data(), b.size()); }

bool AnclWriter::open(const std::string& path, const StreamHeader& h, std::string* err) {
    FILE* f = path == "-" ? stdout : fopen(path.c_str(), "wb");
    if (!f) { if (err) *err = "cannot create " + path; return false; }
    owned_ = std::make_unique<FileSink>(f, f != stdout);
    return open(owned_.get(), h);
}

bool AnclWriter::open(ByteSink* sink, const StreamHeader& h) {
    sink_ = sink;
    hdr_ = h;
    auto b = h.serialize();
    out(b);
    offset_ = b.size();
    return true;
}

void AnclWriter::write(const std::vector<uint8_t>& pkt, int64_t frameIndex, bool keyframe) {
    if (!page_.empty() && (keyframe || page_.size() >= 255)) flushPage();
    if (page_.empty()) { pageFirst_ = frameIndex; pageKey_ = keyframe; }
    page_.push_back(pkt);
}

void AnclWriter::flushPage() {
    if (page_.empty()) return;
    std::vector<uint8_t> body;
    put32(body, (uint32_t)pageFirst_);
    body.push_back((uint8_t)page_.size());
    body.push_back(pageKey_ ? 1 : 0);
    for (auto& p : page_) putVar(body, p.size());
    std::vector<uint8_t> payload;
    for (auto& p : page_) payload.insert(payload.end(), p.begin(), p.end());
    uint32_t crc = crc32(body.data(), body.size());
    crc = crc32(payload.data(), payload.size(), crc);
    std::vector<uint8_t> out = {'A', 'n', 'P', 'g'};
    out.insert(out.end(), body.begin(), body.end());
    put32(out, crc);
    out.insert(out.end(), payload.begin(), payload.end());
    if (pageKey_) index_.push_back({pageFirst_, offset_});
    sink_->write(out.data(), out.size());
    offset_ += out.size();
    page_.clear();
}

bool AnclWriter::close(uint64_t totalSamples, std::string* err) {
    flushPage();
    std::vector<uint8_t> ix = {'A', 'n', 'I', 'x'};
    put32(ix, (uint32_t)index_.size());
    for (auto& e : index_) { put64(ix, (uint64_t)e.first); put64(ix, e.second); }
    auto md = avtags::chunk("AnMd", tags_);
    ix.insert(ix.end(), md.begin(), md.end());
    put64(ix, offset_);
    ix.insert(ix.end(), {'A', 'n', 'E', 'd'});
    out(ix);
    if (totalSamples != hdr_.total_samples) {
        hdr_.total_samples = totalSamples;
        auto b = hdr_.serialize();  // same size: total_samples is a fixed-width field
        if (sink_->seekTo(0)) sink_->write(b.data(), b.size());
    }
    bool ok = sink_->close();
    sink_ = nullptr;
    owned_.reset();
    if (!ok && err) *err = "write error";
    return ok;
}

bool AnclReader::open(const std::string& path, std::string* err) {
    FILE* f = path == "-" ? stdin : fopen(path.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + path; return false; }
    std::vector<uint8_t> data;
    uint8_t tmp[1 << 16];
    size_t r;
    while ((r = fread(tmp, 1, sizeof(tmp), f)) > 0) data.insert(data.end(), tmp, tmp + r);
    if (f != stdin) fclose(f);
    return openMemory(std::move(data), err);
}

bool AnclReader::openMemory(std::vector<uint8_t> data, std::string* err) {
    buf_ = std::move(data);
    pending_.clear();
    pendingPos_ = 0;
    index_.clear();
    tags_ = avtags::Tags();
    frameCount_ = 0;
    size_t used = 0;
    if (!StreamHeader::parse(buf_.data(), buf_.size(), hdr_, &used, err)) return false;
    hdrBytes_.assign(buf_.begin(), buf_.begin() + used);
    pos_ = used;
    dataEnd_ = buf_.size();
    // Optional index trailer.
    if (buf_.size() >= used + 12 && memcmp(buf_.data() + buf_.size() - 4, "AnEd", 4) == 0) {
        uint64_t ixo = get64(buf_.data() + buf_.size() - 12);
        if (ixo + 8 <= buf_.size() && memcmp(buf_.data() + ixo, "AnIx", 4) == 0) {
            uint32_t n = get32(buf_.data() + ixo + 4);
            if (ixo + 8 + (uint64_t)n * 16 + 12 <= buf_.size()) {
                for (uint32_t i = 0; i < n; i++) {
                    const uint8_t* e = buf_.data() + ixo + 8 + i * 16;
                    index_.push_back({(int64_t)get64(e), get64(e + 8)});
                }
                dataEnd_ = (size_t)ixo;
                size_t md = (size_t)(ixo + 8 + (uint64_t)n * 16);
                avtags::readChunk("AnMd", buf_.data() + md, buf_.size() - 12 - md, tags_);
            }
        }
    }
    // Count frames (cheap: page headers only).
    size_t save = pos_;
    while (pos_ + 10 <= dataEnd_) {
        if (memcmp(buf_.data() + pos_, "AnPg", 4) != 0) { pos_++; continue; }
        uint32_t first = get32(buf_.data() + pos_ + 4);
        int n = buf_[pos_ + 8];
        frameCount_ = std::max<int64_t>(frameCount_, (int64_t)first + n);
        pos_ += 10;
    }
    pos_ = save;
    return true;
}

bool AnclReader::readPage() {
    while (pos_ + 10 <= dataEnd_) {
        const uint8_t* p = buf_.data() + pos_;
        if (memcmp(p, "AnPg", 4) != 0) { pos_++; continue; }  // resync
        uint32_t first = get32(p + 4);
        int n = p[8];
        bool key = p[9] & 1;
        size_t q = pos_ + 10;
        std::vector<size_t> sizes;
        bool bad = false;
        for (int i = 0; i < n; i++) {
            size_t v = 0;
            int sh = 0;
            while (true) {
                if (q >= dataEnd_ || sh > 28) { bad = true; break; }
                uint8_t c = buf_[q++];
                v |= (size_t)(c & 0x7F) << sh;
                sh += 7;
                if (!(c & 0x80)) break;
            }
            if (bad) break;
            sizes.push_back(v);
        }
        size_t total = 0;
        for (auto s : sizes) total += s;
        if (bad || q + 4 + total > dataEnd_) { pos_ += 4; corruptPages_++; continue; }
        uint32_t crc = get32(buf_.data() + q);
        uint32_t c2 = crc32(buf_.data() + pos_ + 4, q - (pos_ + 4));
        c2 = crc32(buf_.data() + q + 4, total, c2);
        bool ok = c2 == crc;
        if (!ok) corruptPages_++;
        pending_.clear();
        pendingPos_ = 0;
        size_t d = q + 4;
        for (int i = 0; i < n; i++) {
            AnclPacket pk;
            pk.data.assign(buf_.begin() + d, buf_.begin() + d + sizes[i]);
            pk.frame_index = (int64_t)first + i;
            pk.keyframe = key && i == 0;
            pk.page_ok = ok;
            pending_.push_back(std::move(pk));
            d += sizes[i];
        }
        pos_ = d;
        return true;
    }
    return false;
}

bool AnclReader::next(AnclPacket& p) {
    while (pendingPos_ >= pending_.size()) {
        if (!readPage()) return false;
    }
    p = pending_[pendingPos_++];
    return true;
}

int64_t AnclReader::seekFrame(int64_t frame) {
    pending_.clear();
    pendingPos_ = 0;
    if (!index_.empty()) {
        auto it = std::upper_bound(index_.begin(), index_.end(), std::make_pair(frame, (uint64_t)UINT64_MAX));
        if (it != index_.begin()) --it;
        pos_ = (size_t)it->second;
        return it->first;
    }
    // No index: scan pages from the start.
    size_t start = hdrBytes_.size(), best = start;
    int64_t bestFrame = 0;
    pos_ = start;
    while (pos_ + 10 <= dataEnd_) {
        if (memcmp(buf_.data() + pos_, "AnPg", 4) != 0) { pos_++; continue; }
        int64_t first = get32(buf_.data() + pos_ + 4);
        bool key = buf_[pos_ + 9] & 1;
        if (first > frame) break;
        if (key) { best = pos_; bestFrame = first; }
        pos_ += 10;
    }
    pos_ = best;
    return bestFrame;
}

}  // namespace ancle

namespace ancle {

bool rewriteAnclTags(const std::string& path, const avtags::Tags& tags, std::string* err) {
    auto fail = [&](const std::string& m) { if (err) *err = m; return false; };
    FILE* f = fopen(path.c_str(), "r+b");
    if (!f) return fail("cannot open " + path);
    std::vector<uint8_t> tail(12);
    if (fseeko(f, -12, SEEK_END) != 0 || fread(tail.data(), 1, 12, f) != 12 || memcmp(tail.data() + 8, "AnEd", 4) != 0) {
        fclose(f);
        return fail(path + " has no index (cut-off file?); tags need a complete .ancl");
    }
    uint64_t ixo = get64(tail.data());
    uint8_t ih[8];
    if (fseeko(f, (off_t)ixo, SEEK_SET) != 0 || fread(ih, 1, 8, f) != 8 || memcmp(ih, "AnIx", 4) != 0) {
        fclose(f);
        return fail(path + ": broken index");
    }
    uint64_t end = ixo + 8 + (uint64_t)get32(ih + 4) * 16;
    std::vector<uint8_t> out = avtags::chunk("AnMd", tags);
    put64(out, ixo);
    out.insert(out.end(), {'A', 'n', 'E', 'd'});
    bool ok = fseeko(f, (off_t)end, SEEK_SET) == 0 && fwrite(out.data(), 1, out.size(), f) == out.size();
    ok = fflush(f) == 0 && ok;
    ok = ok && ftruncate(fileno(f), (off_t)(end + out.size())) == 0;
    fclose(f);
    return ok ? true : fail("cannot write " + path);
}

}  // namespace ancle
