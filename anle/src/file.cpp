#include "file.h"

#include <unistd.h>

#include <algorithm>
#include <cstring>

#include "util.h"

namespace anle {

// ------------------------------------------------------------------------------------ WAV in

WavIn::~WavIn() {
    if (f_ && own_) fclose(f_);
}

bool WavIn::open(const std::string& path, PcmInfo& info, std::string* err) {
    FILE* f = path == "-" ? stdin : fopen(path.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + path; return false; }
    return open(f, path != "-", info, err);
}

bool WavIn::open(FILE* f, bool own, PcmInfo& info, std::string* err) {
    auto fail = [&](const std::string& m) { if (err) *err = m; return false; };
    f_ = f;
    own_ = own;
    uint8_t h[12];
    if (fread(h, 1, 12, f_) != 12 || memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0)
        return fail("not a RIFF/WAVE file (convert other formats with ffmpeg first)");
    bool haveFmt = false;
    while (true) {
        uint8_t c[8];
        if (fread(c, 1, 8, f_) != 8) return fail("WAV file has no fmt or data chunk");
        uint32_t sz = rd32(c + 4);
        if (memcmp(c, "data", 4) == 0) {
            if (!haveFmt) return fail("WAV data chunk before fmt chunk");
            bool bogus = sz == 0 || sz == 0xFFFFFFFFu;
            left_ = bogus ? UINT64_MAX : sz;
            if (own_ && !bogus) {
                long here = ftell(f_);
                if (here >= 0 && fseek(f_, 0, SEEK_END) == 0) {
                    long end = ftell(f_);
                    if (end >= here && (uint64_t)(end - here) < sz) left_ = (uint64_t)(end - here);
                    fseek(f_, here, SEEK_SET);
                }
            }
            info.total_frames = left_ == UINT64_MAX ? 0 : left_ / (uint64_t)(bps_ * ch_);
            return true;
        }
        std::vector<uint8_t> body(sz + (sz & 1));
        if (!body.empty() && fread(body.data(), 1, body.size(), f_) != body.size()) return fail("truncated WAV header");
        if (memcmp(c, "fmt ", 4) == 0 && sz >= 16) {
            int tag = rd16(&body[0]);
            info.channels = rd16(&body[2]);
            info.sample_rate = rd32(&body[4]);
            info.bits = rd16(&body[14]);
            if (tag == 0xFFFE && sz >= 40) {
                info.channel_mask = rd32(&body[20]);
                tag = rd16(&body[24]);  // the container width is coded; unused low bits cost nothing (wasted-bit shift)
            }
            if (tag == 3) return fail("floating-point WAV is not supported by ANLE (it codes integer PCM); convert to 24-bit");
            if (tag != 1) return fail("unsupported WAV encoding (integer PCM only)");
            if (info.channels < 1 || info.channels > kMaxChannels) return fail("unsupported channel count (1..16)");
            if (info.bits != 8 && info.bits != 16 && info.bits != 24 && info.bits != 32) return fail("unsupported bit depth");
            ch_ = info.channels;
            bps_ = info.bits / 8;
            haveFmt = true;
        }
    }
}

size_t WavIn::read(int32_t* out, size_t frames) {
    if (!f_ || left_ == 0) return 0;
    size_t fb = (size_t)bps_ * ch_;
    size_t want = frames * fb;
    if (left_ != UINT64_MAX && want > left_) want = (size_t)(left_ / fb * fb);
    buf_.resize(want);
    size_t got = fread(buf_.data(), 1, want, f_);
    got -= got % fb;
    if (left_ != UINT64_MAX) left_ -= got;
    if (got < want) left_ = 0;
    size_t n = got / bps_;
    const uint8_t* p = buf_.data();
    for (size_t i = 0; i < n; i++, p += bps_) {
        int32_t v;
        if (bps_ == 1) v = (int32_t)p[0] - 128;
        else if (bps_ == 2) v = (int16_t)rd16(p);
        else if (bps_ == 3) v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8;
        else v = (int32_t)rd32(p);
        out[i] = v;
    }
    return got / fb;
}

// ----------------------------------------------------------------------------------- WAV out

WavOut::~WavOut() {
    if (f_ && own_) fclose(f_);
}

std::vector<uint8_t> WavOut::header(uint64_t frames) const {
    uint64_t ds = frames * info_.channels * bps_;
    uint32_t dataSize = ds > 0xFFFFFFF0ull ? 0xFFFFFFFFu : (uint32_t)ds;
    bool ext = info_.channels > 2 || info_.channel_mask != 0 || info_.bits > 16;
    Bytes b;
    uint32_t fmtSize = ext ? 40 : 16;
    b.raw("RIFF", 4);
    b.u32(dataSize == 0xFFFFFFFFu ? 0xFFFFFFFFu : 4 + 8 + fmtSize + (uint32_t)extra_.size() + 8 + dataSize);
    b.raw("WAVEfmt ", 8);
    b.u32(fmtSize);
    b.u16(ext ? 0xFFFE : 1);
    b.u16(info_.channels);
    b.u32(info_.sample_rate);
    b.u32(info_.sample_rate * info_.channels * bps_);
    b.u16(info_.channels * bps_);
    b.u16(bps_ * 8);
    if (ext) {
        b.u16(22);
        b.u16(bps_ * 8);
        b.u32(info_.channel_mask);
        b.u16(1);
        const uint8_t g[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        b.raw(g, 14);
    }
    b.raw(extra_.data(), extra_.size());
    b.raw("data", 4);
    b.u32(dataSize);
    return b.v;
}

bool WavOut::open(const std::string& path, const PcmInfo& info, uint64_t expectedFrames, std::string* err) {
    f_ = path == "-" ? stdout : fopen(path.c_str(), "wb");
    own_ = path != "-";
    if (!f_) { if (err) *err = "cannot create " + path; return false; }
    info_ = info;
    bps_ = (info.bits + 7) / 8;
    expected_ = expectedFrames;
    auto h = header(expectedFrames);
    return fwrite(h.data(), 1, h.size(), f_) == h.size();
}

bool WavOut::write(const int32_t* in, size_t frames) {
    size_t n = frames * info_.channels;
    buf_.resize(n * bps_);
    uint8_t* p = buf_.data();
    for (size_t i = 0; i < n; i++) {
        uint32_t v = (uint32_t)in[i];
        if (bps_ == 1) *p++ = (uint8_t)(in[i] + 128);
        else for (int k = 0; k < bps_; k++) *p++ = (uint8_t)(v >> (8 * k));
    }
    written_ += frames;
    return fwrite(buf_.data(), 1, buf_.size(), f_) == buf_.size();
}

bool WavOut::close(std::string* err) {
    if (!f_) return false;
    bool ok = !ferror(f_);
    if (written_ != expected_ && own_ && fseek(f_, 0, SEEK_SET) == 0) {
        auto h = header(written_);
        ok &= fwrite(h.data(), 1, h.size(), f_) == h.size();
    }
    if (own_) ok &= fclose(f_) == 0; else fflush(f_);
    f_ = nullptr;
    if (!ok && err) *err = "write error";
    return ok;
}

// -------------------------------------------------------------------------------- .anne write

AnneWriter::~AnneWriter() {
    if (f_ && own_) fclose(f_);
}

bool AnneWriter::open(const std::string& path, const Header& h, std::string* err) {
    f_ = path == "-" ? stdout : fopen(path.c_str(), "wb");
    own_ = path != "-";
    if (!f_) { if (err) *err = "cannot create " + path; return false; }
    auto b = h.serialize();
    headerSize_ = b.size();
    offset_ = b.size();
    return fwrite(b.data(), 1, b.size(), f_) == b.size();
}

bool AnneWriter::writeBlock(const std::vector<uint8_t>& payload, uint64_t firstFrame, uint32_t frames) {
    Bytes b;
    b.raw("ANLB", 4);
    b.u64(firstFrame);
    b.u32(frames);
    b.u32((uint32_t)payload.size());
    uint32_t crc = crc32(b.v.data() + 4, b.v.size() - 4);
    crc = crc32(payload.data(), payload.size(), crc);
    b.u32(crc);
    index_.push_back({firstFrame, offset_});
    bool ok = fwrite(b.v.data(), 1, b.v.size(), f_) == b.v.size() &&
              fwrite(payload.data(), 1, payload.size(), f_) == payload.size();
    offset_ += b.v.size() + payload.size();
    return ok;
}

bool AnneWriter::close(const Header& finalHeader, std::string* err) {
    Bytes b;
    b.raw("ANIX", 4);
    b.u32((uint32_t)index_.size());
    for (auto& e : index_) { b.u64(e.first); b.u64(e.second); }
    auto md = avtags::chunk("ANMD", tags_);
    b.raw(md.data(), md.size());
    b.u64(offset_);
    b.raw("ANED", 4);
    bool ok = fwrite(b.v.data(), 1, b.v.size(), f_) == b.v.size();
    if (own_ && fseek(f_, 0, SEEK_SET) == 0) {
        auto h = finalHeader.serialize();
        ok &= fwrite(h.data(), 1, h.size(), f_) == h.size();
    }
    if (own_) ok &= fclose(f_) == 0; else fflush(f_);
    f_ = nullptr;
    if (!ok && err) *err = "write error";
    return ok;
}

// --------------------------------------------------------------------------------- .anne read

bool AnneReader::open(const std::string& path, std::string* err) {
    FILE* f = path == "-" ? stdin : fopen(path.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + path; return false; }
    uint8_t tmp[1 << 16];
    size_t r;
    while ((r = fread(tmp, 1, sizeof(tmp), f)) > 0) buf_.insert(buf_.end(), tmp, tmp + r);
    if (f != stdin) fclose(f);
    size_t used = 0;
    if (!Header::parse(buf_.data(), buf_.size(), hdr_, &used, err)) return false;
    start_ = pos_ = used;
    end_ = buf_.size();
    // Trailer and index (optional: a truncated file is read block by block).
    if (buf_.size() >= start_ + 12 && memcmp(buf_.data() + buf_.size() - 4, "ANED", 4) == 0) {
        uint64_t ix = rd64(buf_.data() + buf_.size() - 12);
        if (ix + 8 <= buf_.size() - 12 && memcmp(buf_.data() + ix, "ANIX", 4) == 0) {
            uint32_t n = rd32(buf_.data() + ix + 4);
            if (ix + 8 + (uint64_t)n * 16 <= buf_.size() - 12) {
                for (uint32_t i = 0; i < n; i++)
                    index_.push_back({rd64(buf_.data() + ix + 8 + i * 16), rd64(buf_.data() + ix + 16 + i * 16)});
                end_ = (size_t)ix;
                size_t md = (size_t)(ix + 8 + (uint64_t)n * 16);
                avtags::readChunk("ANMD", buf_.data() + md, buf_.size() - 12 - md, tags_);
            }
        }
    }
    return true;
}

bool AnneReader::next(AnneBlock& b) {
    while (pos_ + 24 <= end_) {
        const uint8_t* p = buf_.data() + pos_;
        if (memcmp(p, "ANLB", 4) != 0) { pos_++; continue; }  // resync after damage
        uint64_t first = rd64(p + 4);
        uint32_t frames = rd32(p + 12), size = rd32(p + 16), crc = rd32(p + 20);
        if (frames == 0 || frames > hdr_.block_size || pos_ + 24 + (uint64_t)size > end_) {
            pos_ += 4;
            corrupt_++;
            continue;
        }
        uint32_t c = crc32(p + 4, 16);
        c = crc32(p + 24, size, c);
        b.first_frame = first;
        b.frames = frames;
        b.data = p + 24;
        b.size = size;
        b.crc_ok = c == crc;
        if (!b.crc_ok) corrupt_++;
        pos_ += 24 + size;
        return true;
    }
    return false;
}

uint64_t AnneReader::seekFrame(uint64_t frame) {
    if (!index_.empty()) {
        auto it = std::upper_bound(index_.begin(), index_.end(), std::make_pair(frame, (uint64_t)UINT64_MAX));
        if (it != index_.begin()) --it;
        pos_ = (size_t)it->second;
        return it->first;
    }
    pos_ = start_;
    uint64_t best = 0;
    size_t bestPos = start_;
    AnneBlock b;
    while (next(b)) {
        if (b.first_frame > frame) break;
        best = b.first_frame;
        bestPos = (size_t)(b.data - buf_.data()) - 24;
    }
    pos_ = bestPos;
    return best;
}

}  // namespace anle

namespace anle {

bool rewriteAnneTags(const std::string& path, const avtags::Tags& tags, std::string* err) {
    auto fail = [&](const std::string& m) { if (err) *err = m; return false; };
    FILE* f = fopen(path.c_str(), "r+b");
    if (!f) return fail("cannot open " + path);
    uint8_t tail[12], ih[8];
    if (fseeko(f, -12, SEEK_END) != 0 || fread(tail, 1, 12, f) != 12 || memcmp(tail + 8, "ANED", 4) != 0) {
        fclose(f);
        return fail(path + " has no index (cut-off file?); tags need a complete .anne");
    }
    uint64_t ix = rd64(tail);
    if (fseeko(f, (off_t)ix, SEEK_SET) != 0 || fread(ih, 1, 8, f) != 8 || memcmp(ih, "ANIX", 4) != 0) {
        fclose(f);
        return fail(path + ": broken index");
    }
    uint64_t end = ix + 8 + (uint64_t)rd32(ih + 4) * 16;
    std::vector<uint8_t> out = avtags::chunk("ANMD", tags);
    for (int i = 0; i < 8; i++) out.push_back((uint8_t)(ix >> (8 * i)));
    out.insert(out.end(), {'A', 'N', 'E', 'D'});
    bool ok = fseeko(f, (off_t)end, SEEK_SET) == 0 && fwrite(out.data(), 1, out.size(), f) == out.size();
    ok = fflush(f) == 0 && ok;
    ok = ok && ftruncate(fileno(f), (off_t)(end + out.size())) == 0;
    fclose(f);
    return ok ? true : fail("cannot write " + path);
}

}  // namespace anle
