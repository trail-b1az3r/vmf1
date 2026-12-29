/*
 * VMF1 demuxer
 *
 * VMF1 is a packet container for AV1, AV2 and HEVC video with ANCLE (and ANLE) audio. See
 * docs/VMF1_FORMAT.md in the vmf1 repository. All integers are little-endian:
 *
 *   FileHeader  "VMF1" u16 version u16 flags u32 header_size u8 track_count Track[]
 *               u32 meta_count (str key, str value)[] u32 crc32
 *   Cluster*    "VMCL" u32 payload_size u32 crc32(payload) payload
 *   Index       "VMIX" u32 count { u8 track, u8 flags, i64 pts, u64 cluster_offset }
 *   Trailer     "VMED" u64 index_offset u32 crc32(index)
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <inttypes.h>
#include <string.h>

#include "libavutil/channel_layout.h"
#include "libavutil/crc.h"
#include "libavutil/dict.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"

#define VMF1_VERSION      1
#define MAX_HEADER_SIZE   (64 << 20)
#define MAX_CLUSTER_SIZE  (256 << 20)
#define KIND_VIDEO 1
#define KIND_AUDIO 2
#define PKT_KEY         1
#define PKT_DISCARDABLE 2

typedef struct VMF1Track {
    int used;
    int kind;
    uint32_t tb_num, tb_den;
    int stream_index;       ///< -1 if the track has no AVStream
    int skip_to_key;        ///< drop packets until a keyframe (after a seek or lost data)
} VMF1Track;

typedef struct VMF1IndexEntry {
    int track;
    int64_t pts;
    int64_t offset;
} VMF1IndexEntry;

typedef struct VMF1Pending {
    int track, flags;
    int64_t pts, dts, duration;
    uint32_t data_off, size;
} VMF1Pending;

typedef struct VMF1DemuxContext {
    VMF1Track tracks[256];
    int64_t data_start, data_end;

    VMF1IndexEntry *index;
    int nb_index, index_alloc;
    int index_scanned;

    uint8_t *cluster;
    unsigned cluster_alloc;
    int64_t cluster_offset;
    VMF1Pending *pending;
    unsigned pending_alloc;
    int nb_pending, pending_pos;
    int corrupt_clusters;
} VMF1DemuxContext;

static uint32_t vmf1_crc(const uint8_t *buf, size_t len)
{
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), UINT32_MAX, buf, len) ^ UINT32_MAX;
}

typedef struct Reader {
    const uint8_t *p, *end;
    int err;
} Reader;

static const uint8_t *rd_bytes(Reader *r, size_t n)
{
    const uint8_t *b;
    if (r->err || (size_t)(r->end - r->p) < n) {
        r->err = 1;
        return NULL;
    }
    b = r->p;
    r->p += n;
    return b;
}

static unsigned rd_u8(Reader *r)  { const uint8_t *b = rd_bytes(r, 1); return b ? b[0] : 0; }
static unsigned rd_u16(Reader *r) { const uint8_t *b = rd_bytes(r, 2); return b ? AV_RL16(b) : 0; }
static uint32_t rd_u32(Reader *r) { const uint8_t *b = rd_bytes(r, 4); return b ? AV_RL32(b) : 0; }

static uint64_t rd_varint(Reader *r)
{
    uint64_t v = 0;
    for (int shift = 0; shift <= 63; shift += 7) {
        const uint8_t *b = rd_bytes(r, 1);
        if (!b)
            return 0;
        v |= (uint64_t)(b[0] & 0x7F) << shift;
        if (!(b[0] & 0x80))
            return v;
    }
    r->err = 1;
    return 0;
}

static int64_t unzigzag(uint64_t v)
{
    return (int64_t)(v >> 1) ^ -(int64_t)(v & 1);
}

/* Copies a length-prefixed string; returns NULL if it is empty or broken. */
static char *rd_str(Reader *r)
{
    unsigned n = rd_u16(r);
    const uint8_t *b = rd_bytes(r, n);
    return b && n ? av_strndup((const char *)b, n) : NULL;
}

static enum AVCodecID map_codec(const uint8_t *fourcc)
{
    if (!memcmp(fourcc, "av01", 4)) return AV_CODEC_ID_AV1;
    if (!memcmp(fourcc, "av02", 4)) return AV_CODEC_ID_AV2;
    if (!memcmp(fourcc, "hvc1", 4)) return AV_CODEC_ID_HEVC;
    if (!memcmp(fourcc, "ancl", 4)) return AV_CODEC_ID_ANCLE;
    if (!memcmp(fourcc, "anle", 4)) return AV_CODEC_ID_ANLE;
    return AV_CODEC_ID_NONE;
}

static int vmf1_probe(const AVProbeData *p)
{
    if (p->buf_size < 12 || memcmp(p->buf, "VMF1", 4) || AV_RL16(p->buf + 4) != VMF1_VERSION)
        return 0;
    if (AV_RL32(p->buf + 8) < 25)
        return 0;
    return AVPROBE_SCORE_MAX;
}

static int parse_track(AVFormatContext *s, Reader *hr)
{
    VMF1DemuxContext *c = s->priv_data;
    uint32_t size = rd_u32(hr);
    const uint8_t *body = rd_bytes(hr, size);
    Reader r;
    int id, kind, width, height, prim, trc, mtx, full, channels, def, bit_depth, chroma;
    const uint8_t *fourcc, *cp, *lang;
    uint32_t tb_num, tb_den, cp_len, fps_num, fps_den, sample_rate, pre_skip;
    char *name, *encoder;
    enum AVCodecID codec_id;
    VMF1Track *t;
    AVStream *st;
    int ret = 0;

    if (!body)
        return AVERROR_INVALIDDATA;
    r = (Reader){ body, body + size, 0 };

    id          = rd_u8(&r);
    kind        = rd_u8(&r);
    fourcc      = rd_bytes(&r, 4);
    tb_num      = rd_u32(&r);
    tb_den      = rd_u32(&r);
    cp_len      = rd_u32(&r);
    cp          = rd_bytes(&r, cp_len);
    width       = rd_u16(&r);
    height      = rd_u16(&r);
    fps_num     = rd_u32(&r);
    fps_den     = rd_u32(&r);
    bit_depth   = rd_u8(&r);
    chroma      = rd_u8(&r);
    prim        = rd_u8(&r);
    trc         = rd_u8(&r);
    mtx         = rd_u8(&r);
    full        = rd_u8(&r);
    sample_rate = rd_u32(&r);
    channels    = rd_u8(&r);
    pre_skip    = rd_u32(&r);
    lang        = rd_bytes(&r, 3);
    if (r.err || !tb_num || !tb_den || tb_num > INT_MAX || tb_den > INT_MAX) {
        av_log(s, AV_LOG_ERROR, "Broken track entry\n");
        return AVERROR_INVALIDDATA;
    }
    name    = rd_str(&r);
    encoder = rd_str(&r);
    def     = rd_u8(&r);
    /* Fields added by later versions follow; the size prefix skips them. */

    t = &c->tracks[id];
    if (t->used) {
        av_log(s, AV_LOG_WARNING, "Duplicate track id %d, ignoring it\n", id);
        goto end;
    }
    t->used = 1;
    t->kind = kind;
    t->tb_num = tb_num;
    t->tb_den = tb_den;
    t->stream_index = -1;

    if (kind != KIND_VIDEO && kind != KIND_AUDIO) {
        av_log(s, AV_LOG_WARNING, "Track %d has unknown kind %d, ignoring it\n", id, kind);
        goto end;
    }
    codec_id = map_codec(fourcc);
    if (codec_id == AV_CODEC_ID_NONE)
        av_log(s, AV_LOG_WARNING, "Track %d has unknown codec '%.4s'\n", id, (const char *)fourcc);

    st = avformat_new_stream(s, NULL);
    if (!st) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    t->stream_index = st->index;
    st->id = id;
    st->codecpar->codec_id  = codec_id;
    st->codecpar->codec_tag = AV_RL32(fourcc);
    avpriv_set_pts_info(st, 64, tb_num, tb_den);
    if (cp_len) {
        if ((ret = ff_alloc_extradata(st->codecpar, cp_len)) < 0)
            goto end;
        memcpy(st->codecpar->extradata, cp, cp_len);
    }
    if (kind == KIND_VIDEO) {
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->width  = width;
        st->codecpar->height = height;
        if (fps_num && fps_den && fps_num <= INT_MAX && fps_den <= INT_MAX)
            st->avg_frame_rate = st->r_frame_rate = (AVRational){ fps_num, fps_den };
        if (bit_depth)
            st->codecpar->bits_per_raw_sample = bit_depth;
        (void)chroma; /* the decoder reads the pixel format from the bitstream */
        /* VMF1 stores ITU-T H.273 code points, the numbers FFmpeg uses. */
        st->codecpar->color_primaries = prim;
        st->codecpar->color_trc       = trc;
        st->codecpar->color_space     = mtx;
        st->codecpar->color_range     = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    } else {
        st->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
        st->codecpar->sample_rate = sample_rate;
        av_channel_layout_default(&st->codecpar->ch_layout, channels);
        st->codecpar->initial_padding = pre_skip;
    }
    if (lang && memcmp(lang, "und", 3) && lang[0] > ' ') {
        char l[4] = { lang[0], lang[1], lang[2], 0 };
        av_dict_set(&st->metadata, "language", l, 0);
    }
    if (name)
        av_dict_set(&st->metadata, "title", name, 0);
    if (encoder)
        av_dict_set(&st->metadata, "encoder", encoder, 0);
    if (def)
        st->disposition |= AV_DISPOSITION_DEFAULT;

end:
    av_free(name);
    av_free(encoder);
    return ret;
}

static int add_index_entry(VMF1DemuxContext *c, int track, int64_t pts, int64_t offset)
{
    VMF1IndexEntry *e = av_fast_realloc(c->index, &c->index_alloc, (c->nb_index + 1) * sizeof(*e));
    if (!e)
        return AVERROR(ENOMEM);
    c->index = e;
    c->index[c->nb_index++] = (VMF1IndexEntry){ track, pts, offset };
    return 0;
}

static void read_index(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb), ix_off, ix_len;
    uint8_t tr[16], *ix;
    uint32_t count;

    if (size < c->data_start + 16 || !(pb->seekable & AVIO_SEEKABLE_NORMAL))
        return;
    if (avio_seek(pb, size - 16, SEEK_SET) < 0 || avio_read(pb, tr, 16) != 16 || memcmp(tr, "VMED", 4)) {
        av_log(s, AV_LOG_WARNING, "No trailer (cut-off file?); seeking will scan the file\n");
        return;
    }
    ix_off = AV_RL64(tr + 4);
    ix_len = size - 16 - ix_off;
    if (ix_off < c->data_start || ix_len < 8 || ix_len > INT_MAX)
        return;
    ix = av_malloc(ix_len);
    if (!ix)
        return;
    if (avio_seek(pb, ix_off, SEEK_SET) < 0 || avio_read(pb, ix, ix_len) != ix_len ||
        memcmp(ix, "VMIX", 4) || vmf1_crc(ix, ix_len) != AV_RL32(tr + 12)) {
        av_log(s, AV_LOG_WARNING, "Broken index; seeking will scan the file\n");
        av_free(ix);
        return;
    }
    count = AV_RL32(ix + 4);
    if ((int64_t)count * 18 + 8 <= ix_len) {
        for (uint32_t n = 0; n < count; n++) {
            const uint8_t *e = ix + 8 + 18 * n;
            int64_t off = AV_RL64(e + 10);
            if (off >= c->data_start && off < ix_off)
                add_index_entry(c, e[0], (int64_t)AV_RL64(e + 2), off);
        }
        c->data_end = ix_off;
    }
    av_free(ix);
}

/* Video that lost packets would decode with broken references: restart at the next keyframe.
 * ANCLE and ANLE conceal lost audio themselves. */
static void lost_packets(VMF1DemuxContext *c)
{
    for (int i = 0; i < 256; i++)
        if (c->tracks[i].kind == KIND_VIDEO)
            c->tracks[i].skip_to_key = 1;
}

/* Moves to the next "VMCL" marker at or after the current position. */
static int resync(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t state = 0;
    int64_t pos = avio_tell(pb);

    while (pos < c->data_end && !avio_feof(pb)) {
        state = (state << 8) | avio_r8(pb);
        pos++;
        if (state == MKBETAG('V', 'M', 'C', 'L')) {
            avio_seek(pb, pos - 4, SEEK_SET);
            return 0;
        }
    }
    return AVERROR_EOF;
}

static int read_cluster(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;

    c->nb_pending = c->pending_pos = 0;
    for (;;) {
        int64_t pos = avio_tell(pb);
        uint8_t hdr[12];
        uint32_t size, crc;
        int64_t last_pts[256] = { 0 };
        uint64_t count;
        Reader r;
        int ret;

        if (pos + 12 > c->data_end)
            return AVERROR_EOF;
        if (avio_read(pb, hdr, 12) != 12)
            return AVERROR_EOF;
        if (memcmp(hdr, "VMCL", 4)) {
            if (!memcmp(hdr, "VMIX", 4) || !memcmp(hdr, "VMED", 4))
                return AVERROR_EOF;
            lost_packets(c);
            avio_seek(pb, pos + 1, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        size = AV_RL32(hdr + 4);
        crc  = AV_RL32(hdr + 8);
        if (size > MAX_CLUSTER_SIZE || pos + 12 + (int64_t)size > c->data_end) {
            c->corrupt_clusters++;
            lost_packets(c);
            av_log(s, AV_LOG_WARNING, "Bad cluster at %"PRId64", resyncing\n", pos);
            avio_seek(pb, pos + 4, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        av_fast_malloc(&c->cluster, &c->cluster_alloc, FFMAX(size, 1));
        if (!c->cluster)
            return AVERROR(ENOMEM);
        if (avio_read(pb, c->cluster, size) != (int)size)
            return AVERROR_EOF;
        if (vmf1_crc(c->cluster, size) != crc) {
            c->corrupt_clusters++;
            lost_packets(c);
            av_log(s, AV_LOG_WARNING, "Cluster at %"PRId64" failed its checksum, skipping it\n", pos);
            avio_seek(pb, pos + 4, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        c->cluster_offset = pos;

        r = (Reader){ c->cluster, c->cluster + size, 0 };
        count = rd_varint(&r);
        for (uint64_t n = 0; n < count && !r.err; n++) {
            VMF1Pending pk = { 0 }, *arr;
            uint64_t psize;
            pk.track    = rd_u8(&r);
            pk.flags    = rd_u8(&r);
            pk.pts      = last_pts[pk.track] + unzigzag(rd_varint(&r));
            pk.dts      = pk.pts - unzigzag(rd_varint(&r));
            pk.duration = rd_varint(&r);
            psize       = rd_varint(&r);
            if (r.err || psize > (uint64_t)(r.end - r.p)) {
                r.err = 1;
                break;
            }
            pk.data_off = r.p - c->cluster;
            pk.size     = psize;
            r.p        += psize;
            last_pts[pk.track] = pk.pts;
            arr = av_fast_realloc(c->pending, &c->pending_alloc, (c->nb_pending + 1) * sizeof(*arr));
            if (!arr)
                return AVERROR(ENOMEM);
            c->pending = arr;
            c->pending[c->nb_pending++] = pk;
        }
        if (r.err) {
            lost_packets(c);
            av_log(s, AV_LOG_WARNING, "Cluster at %"PRId64" is malformed\n", pos);
        }
        return 0;
    }
}

static int64_t track_end(const VMF1Pending *pk)
{
    return pk->pts + pk->duration;
}

/* Reads the clusters after the last indexed keyframe to find each stream's end. */
static void find_durations(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;
    int64_t from = c->data_start;
    int64_t end[256];

    if (!(s->pb->seekable & AVIO_SEEKABLE_NORMAL))
        return;
    for (int i = 0; i < 256; i++)
        end[i] = INT64_MIN;
    for (int n = 0; n < c->nb_index; n++)
        from = FFMAX(from, c->index[n].offset);
    if (!c->nb_index && avio_size(s->pb) > (256 << 20))
        return; /* no index: leave it to the generic estimate rather than reading everything */
    if (avio_seek(s->pb, from, SEEK_SET) < 0)
        return;
    while (read_cluster(s) >= 0) {
        for (int n = 0; n < c->nb_pending; n++) {
            const VMF1Pending *pk = &c->pending[n];
            if (!c->nb_index && (pk->flags & PKT_KEY))
                add_index_entry(c, pk->track, pk->pts, c->cluster_offset);
            end[pk->track] = FFMAX(end[pk->track], track_end(pk));
        }
    }
    if (!c->nb_index)
        c->index_scanned = 1;
    c->nb_pending = c->pending_pos = 0;
    for (int i = 0; i < 256; i++) {
        VMF1Track *t = &c->tracks[i];
        if (t->used && t->stream_index >= 0 && end[i] != INT64_MIN) {
            AVStream *st = s->streams[t->stream_index];
            int64_t start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
            st->duration = end[i] - start;
        }
    }
}

static int vmf1_read_header(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t fixed[12], *hdr;
    uint32_t header_size, meta_count;
    int track_count, ret;
    Reader r;

    if (avio_read(pb, fixed, 12) != 12 || memcmp(fixed, "VMF1", 4))
        return AVERROR_INVALIDDATA;
    if (AV_RL16(fixed + 4) != VMF1_VERSION) {
        avpriv_request_sample(s, "VMF1 version %d", AV_RL16(fixed + 4));
        return AVERROR_PATCHWELCOME;
    }
    header_size = AV_RL32(fixed + 8);
    if (header_size < 12 + 1 + 4 + 4 || header_size > MAX_HEADER_SIZE)
        return AVERROR_INVALIDDATA;
    hdr = av_malloc(header_size);
    if (!hdr)
        return AVERROR(ENOMEM);
    memcpy(hdr, fixed, 12);
    if ((ret = ffio_read_size(pb, hdr + 12, header_size - 12)) < 0)
        goto fail;
    if (vmf1_crc(hdr, header_size - 4) != AV_RL32(hdr + header_size - 4)) {
        av_log(s, AV_LOG_ERROR, "Header checksum mismatch\n");
        if (s->error_recognition & AV_EF_EXPLODE) {
            ret = AVERROR_INVALIDDATA;
            goto fail;
        }
    }

    r = (Reader){ hdr + 12, hdr + header_size - 4, 0 };
    track_count = rd_u8(&r);
    for (int n = 0; n < track_count; n++)
        if ((ret = parse_track(s, &r)) < 0)
            goto fail;
    meta_count = rd_u32(&r);
    for (uint32_t n = 0; n < meta_count && !r.err; n++) {
        char *key = rd_str(&r), *val = rd_str(&r);
        if (key && val && !r.err)
            av_dict_set(&s->metadata, key, val, AV_DICT_DONT_STRDUP_KEY | AV_DICT_DONT_STRDUP_VAL);
        else {
            av_free(key);
            av_free(val);
        }
    }
    av_freep(&hdr);

    c->data_start = header_size;
    c->data_end   = INT64_MAX;
    if (avio_size(pb) > 0)
        c->data_end = avio_size(pb);

    for (int i = 0; i < s->nb_streams; i++)
        s->streams[i]->start_time = 0;
    if (pb->seekable & AVIO_SEEKABLE_NORMAL) {
        read_index(s);
        find_durations(s);
        if (avio_seek(pb, c->data_start, SEEK_SET) < 0)
            return AVERROR(EIO);
    }
    for (int i = 0; i < 256; i++)
        c->tracks[i].skip_to_key = c->tracks[i].kind == KIND_VIDEO;
    return 0;

fail:
    av_free(hdr);
    return ret;
}

static int vmf1_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    VMF1DemuxContext *c = s->priv_data;

    for (;;) {
        const VMF1Pending *pk;
        VMF1Track *t;
        AVStream *st;
        int ret;

        while (c->pending_pos >= c->nb_pending)
            if ((ret = read_cluster(s)) < 0)
                return ret;

        pk = &c->pending[c->pending_pos++];
        t  = &c->tracks[pk->track];
        if (!t->used || t->stream_index < 0)
            continue;
        st = s->streams[t->stream_index];
        if (st->discard >= AVDISCARD_ALL)
            continue;
        if (t->skip_to_key) {
            if (!(pk->flags & PKT_KEY))
                continue;
            t->skip_to_key = 0;
        }
        if ((ret = av_new_packet(pkt, pk->size)) < 0)
            return ret;
        memcpy(pkt->data, c->cluster + pk->data_off, pk->size);
        pkt->stream_index = t->stream_index;
        pkt->pts      = pk->pts;
        pkt->dts      = pk->dts;
        pkt->duration = pk->duration;
        pkt->pos      = c->cluster_offset;
        if (pk->flags & PKT_KEY)
            pkt->flags |= AV_PKT_FLAG_KEY;
        if (pk->flags & PKT_DISCARDABLE)
            pkt->flags |= AV_PKT_FLAG_DISPOSABLE;
        return 0;
    }
}

/* Builds an index by reading every cluster, for files without a valid one. */
static void scan_index(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;

    if (c->index_scanned || c->nb_index)
        return;
    c->index_scanned = 1;
    av_log(s, AV_LOG_INFO, "Scanning the file to build a seek index\n");
    if (avio_seek(s->pb, c->data_start, SEEK_SET) < 0)
        return;
    while (read_cluster(s) >= 0)
        for (int n = 0; n < c->nb_pending; n++)
            if (c->pending[n].flags & PKT_KEY)
                add_index_entry(c, c->pending[n].track, c->pending[n].pts, c->cluster_offset);
    c->nb_pending = c->pending_pos = 0;
}

static int vmf1_read_seek(AVFormatContext *s, int stream_index, int64_t timestamp, int flags)
{
    VMF1DemuxContext *c = s->priv_data;
    int64_t target = INT64_MAX;
    AVRational tb = AV_TIME_BASE_Q;
    int any = 0;

    if (!(s->pb->seekable & AVIO_SEEKABLE_NORMAL))
        return AVERROR(ENOSYS);
    if (flags & (AVSEEK_FLAG_BYTE | AVSEEK_FLAG_FRAME))
        return AVERROR(ENOSYS);
    if (stream_index >= 0)
        tb = s->streams[stream_index]->time_base;
    scan_index(s);

    /* For every stream in use find the keyframe to start from, then read from the earliest
     * of their clusters so that every stream gets its keyframe. */
    for (int id = 0; id < 256; id++) {
        VMF1Track *t = &c->tracks[id];
        int64_t best = -1, after = -1, best_t = INT64_MIN, after_t = INT64_MAX, off;
        AVRational ttb;
        int64_t ts;

        if (!t->used || t->stream_index < 0 || s->streams[t->stream_index]->discard >= AVDISCARD_ALL)
            continue;
        ttb = (AVRational){ t->tb_num, t->tb_den };
        ts  = av_rescale_q(timestamp, tb, ttb);
        for (int n = 0; n < c->nb_index; n++) {
            const VMF1IndexEntry *e = &c->index[n];
            if (e->track != id)
                continue;
            if (e->pts <= ts && e->pts >= best_t) {
                best_t = e->pts;
                best = e->offset;
            }
            if (e->pts >= ts && e->pts < after_t) {
                after_t = e->pts;
                after = e->offset;
            }
        }
        off = best;
        if (!(flags & AVSEEK_FLAG_BACKWARD) && best < 0 && after >= 0)
            off = after;
        if (off < 0)
            off = c->data_start;
        target = FFMIN(target, off);
        any = 1;
    }
    if (!any)
        target = c->data_start;
    if (avio_seek(s->pb, target, SEEK_SET) < 0)
        return AVERROR(EIO);
    for (int i = 0; i < 256; i++)
        c->tracks[i].skip_to_key = 1;
    c->nb_pending = c->pending_pos = 0;
    return 0;
}

static int vmf1_read_close(AVFormatContext *s)
{
    VMF1DemuxContext *c = s->priv_data;
    av_freep(&c->index);
    av_freep(&c->cluster);
    av_freep(&c->pending);
    return 0;
}

const FFInputFormat ff_vmf1_demuxer = {
    .p.name         = "vmf1",
    .p.long_name    = NULL_IF_CONFIG_SMALL("VMF1 (AV1/AV2/HEVC video with ANCLE/ANLE audio)"),
    .p.extensions   = "vmf1",
    .p.flags        = AVFMT_SHOW_IDS,
    .priv_data_size = sizeof(VMF1DemuxContext),
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .read_probe     = vmf1_probe,
    .read_header    = vmf1_read_header,
    .read_packet    = vmf1_read_packet,
    .read_seek      = vmf1_read_seek,
    .read_close     = vmf1_read_close,
};
