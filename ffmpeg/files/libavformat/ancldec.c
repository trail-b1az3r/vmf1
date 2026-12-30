/*
 * ANCLE (.ancl) demuxer
 *
 * stream header ("ANCL", see docs/ANCLE_BITSTREAM.md in the vmf1 repository), then
 *   pages:   "AnPg" u32 first_frame u8 count u8 flags varint size[count]
 *            u32 crc32(first_frame .. sizes, payloads) payloads
 *   index:   "AnIx" u32 count { u64 frame, u64 offset }
 *   trailer: u64 index_offset "AnEd"
 * Packet k (frame index k) has pts k * 1024 - pre_skip in 1/sample_rate units.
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
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"
#include "vmf1tags.h"

#define ANCLE_FRAME 1024
#define MAX_PAGE (64 << 20)

typedef struct AnclPacket {
    uint32_t off, size;
} AnclPacket;

typedef struct AnclDemuxContext {
    int pre_skip;
    int64_t data_start, data_end;
    uint8_t *page;
    unsigned page_alloc;
    AnclPacket pkts[255];
    int nb_pkts, pkt_pos;
    int64_t page_pos, page_first;
    int page_key, page_corrupt;
} AnclDemuxContext;

static uint32_t crc32_ieee(uint32_t crc, const uint8_t *buf, size_t len)
{
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), crc, buf, len);
}

static int ancl_probe(const AVProbeData *p)
{
    if (p->buf_size < 12 || memcmp(p->buf, "ANCL", 4) || p->buf[4] != 1)
        return 0;
    if (AV_RL16(p->buf + 5) < 40 || AV_RL32(p->buf + 7) < 8000 || !p->buf[11] || p->buf[11] > 8)
        return 0;
    return AVPROBE_SCORE_MAX;
}

static void read_index(AVFormatContext *s, AVStream *st)
{
    AnclDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb), ix_off;
    uint8_t tr[12], ih[8];
    uint32_t count;

    if (size < c->data_start + 12 || !(pb->seekable & AVIO_SEEKABLE_NORMAL))
        return;
    if (avio_seek(pb, size - 12, SEEK_SET) < 0 || avio_read(pb, tr, 12) != 12 || memcmp(tr + 8, "AnEd", 4))
        return;
    ix_off = AV_RL64(tr);
    if (ix_off < c->data_start || ix_off + 8 > size - 12)
        return;
    if (avio_seek(pb, ix_off, SEEK_SET) < 0 || avio_read(pb, ih, 8) != 8 || memcmp(ih, "AnIx", 4))
        return;
    count = AV_RL32(ih + 4);
    if ((int64_t)count * 16 + 8 + ix_off > size - 12)
        return;
    for (uint32_t n = 0; n < count; n++) {
        int64_t frame = avio_rl64(pb), off = avio_rl64(pb);
        if (off >= c->data_start && off < ix_off)
            av_add_index_entry(st, off, frame * ANCLE_FRAME - c->pre_skip, 0, 0, AVINDEX_KEYFRAME);
    }
    c->data_end = ix_off;
    vmf1tags_read(s, ix_off + 8 + (int64_t)count * 16, size - 12, "AnMd");
}

static int ancl_read_header(AVFormatContext *s)
{
    AnclDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    AVStream *st;
    uint8_t fixed[7];
    unsigned hsize;
    const uint8_t *h;
    uint32_t mask;
    int channels, ret;
    uint64_t total;

    if (avio_read(pb, fixed, 7) != 7 || memcmp(fixed, "ANCL", 4) || fixed[4] != 1)
        return AVERROR_INVALIDDATA;
    hsize = AV_RL16(fixed + 5);
    if (hsize < 40)
        return AVERROR_INVALIDDATA;
    st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);
    if ((ret = ff_alloc_extradata(st->codecpar, hsize)) < 0)
        return ret;
    memcpy(st->codecpar->extradata, fixed, 7);
    if ((ret = ffio_read_size(pb, st->codecpar->extradata + 7, hsize - 7)) < 0)
        return ret;
    h = st->codecpar->extradata;
    if ((av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), UINT32_MAX, h, hsize - 4) ^ UINT32_MAX) != AV_RL32(h + hsize - 4))
        av_log(s, AV_LOG_WARNING, "ANCLE header checksum mismatch\n");

    st->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id    = AV_CODEC_ID_ANCLE;
    st->codecpar->sample_rate = AV_RL32(h + 7);
    channels                  = h[11];
    mask                      = AV_RL32(h + 12);
    c->pre_skip               = AV_RL16(h + 18);
    total                     = AV_RL64(h + 20);
    if (!st->codecpar->sample_rate || !channels)
        return AVERROR_INVALIDDATA;
    if (mask && av_popcount(mask) == channels)
        av_channel_layout_from_mask(&st->codecpar->ch_layout, mask);
    else
        av_channel_layout_default(&st->codecpar->ch_layout, channels);
    st->codecpar->initial_padding = c->pre_skip;
    st->codecpar->frame_size      = ANCLE_FRAME;
    avpriv_set_pts_info(st, 64, 1, st->codecpar->sample_rate);
    st->start_time = 0;
    if (total)
        st->duration = total;

    c->data_start = avio_tell(pb);
    c->data_end   = INT64_MAX;
    if (pb->seekable & AVIO_SEEKABLE_NORMAL) {
        read_index(s, st);
        if (avio_seek(pb, c->data_start, SEEK_SET) < 0)
            return AVERROR(EIO);
    }
    return 0;
}

/* Finds the next "AnPg" at or after the current position. */
static int resync(AVFormatContext *s)
{
    AnclDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t state = 0;
    int64_t pos = avio_tell(pb);

    while (pos < c->data_end && !avio_feof(pb)) {
        state = (state << 8) | avio_r8(pb);
        pos++;
        if (state == MKBETAG('A', 'n', 'P', 'g')) {
            avio_seek(pb, pos - 4, SEEK_SET);
            return 0;
        }
    }
    return AVERROR_EOF;
}

static int read_page(AVFormatContext *s)
{
    AnclDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;

    c->nb_pkts = c->pkt_pos = 0;
    for (;;) {
        int64_t pos = avio_tell(pb);
        uint8_t tag[4], body[6 + 255 * 10];
        uint32_t first, crc, total = 0;
        int count, flags, blen = 6, ok = 1, ret;

        if (pos + 14 > c->data_end || avio_read(pb, tag, 4) != 4)
            return AVERROR_EOF;
        if (memcmp(tag, "AnPg", 4)) {
            if (!memcmp(tag, "AnIx", 4))
                return AVERROR_EOF;
            avio_seek(pb, pos + 1, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        if (avio_read(pb, body, 6) != 6)
            return AVERROR_EOF;
        first = AV_RL32(body);
        count = body[4];
        flags = body[5];
        for (int i = 0; i < count && ok; i++) {
            uint64_t v = 0;
            for (int shift = 0;; shift += 7) {
                int b = avio_r8(pb);
                if (avio_feof(pb) || shift > 28) { ok = 0; break; }
                body[blen++] = b;
                v |= (uint64_t)(b & 0x7F) << shift;
                if (!(b & 0x80))
                    break;
            }
            if (!ok)
                break;
            c->pkts[i] = (AnclPacket){ total, (uint32_t)v };
            if (v > MAX_PAGE || total + v > MAX_PAGE)
                ok = 0;
            total += v;
        }
        crc = avio_rl32(pb);
        if (!ok || !count || avio_feof(pb) || avio_tell(pb) + total > c->data_end) {
            av_log(s, AV_LOG_WARNING, "Broken page at %"PRId64", resyncing\n", pos);
            avio_seek(pb, pos + 4, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        av_fast_malloc(&c->page, &c->page_alloc, FFMAX(total, 1));
        if (!c->page)
            return AVERROR(ENOMEM);
        if (avio_read(pb, c->page, total) != (int)total)
            return AVERROR_EOF;
        c->page_corrupt = (crc32_ieee(crc32_ieee(UINT32_MAX, body, blen), c->page, total) ^ UINT32_MAX) != crc;
        if (c->page_corrupt)
            av_log(s, AV_LOG_WARNING, "Page at %"PRId64" failed its checksum; its audio will be concealed\n", pos);
        c->nb_pkts    = count;
        c->page_pos   = pos;
        c->page_first = first;
        c->page_key   = flags & 1;
        return 0;
    }
}

static int ancl_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    AnclDemuxContext *c = s->priv_data;
    const AnclPacket *p;
    int ret, i;

    while (c->pkt_pos >= c->nb_pkts)
        if ((ret = read_page(s)) < 0)
            return ret;
    i = c->pkt_pos++;
    p = &c->pkts[i];
    if ((ret = av_new_packet(pkt, p->size)) < 0)
        return ret;
    memcpy(pkt->data, c->page + p->off, p->size);
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = (c->page_first + i) * ANCLE_FRAME - c->pre_skip;
    pkt->duration = ANCLE_FRAME;
    pkt->pos = i ? -1 : c->page_pos;
    if (!i && c->page_key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    if (c->page_corrupt)
        pkt->flags |= AV_PKT_FLAG_CORRUPT;
    return 0;
}

static int ancl_read_seek(AVFormatContext *s, int stream_index, int64_t timestamp, int flags)
{
    AnclDemuxContext *c = s->priv_data;
    AVStream *st = s->streams[0];
    int idx;

    c->nb_pkts = c->pkt_pos = 0;
    if (stream_index < 0)
        timestamp = av_rescale_q(timestamp, AV_TIME_BASE_Q, st->time_base);
    idx = av_index_search_timestamp(st, timestamp, flags | AVSEEK_FLAG_BACKWARD);
    if (idx < 0)
        return -1; /* no index: let the generic seek read through the file */
    if (avio_seek(s->pb, avformat_index_get_entry(st, idx)->pos, SEEK_SET) < 0)
        return AVERROR(EIO);
    return 0;
}

static int ancl_read_close(AVFormatContext *s)
{
    AnclDemuxContext *c = s->priv_data;
    av_freep(&c->page);
    return 0;
}

const FFInputFormat ff_ancl_demuxer = {
    .p.name         = "ancl",
    .p.long_name    = NULL_IF_CONFIG_SMALL("ANCLE (Advanced Neural Compression Lossy Encoder)"),
    .p.extensions   = "ancl",
    .p.flags        = AVFMT_GENERIC_INDEX,
    .priv_data_size = sizeof(AnclDemuxContext),
    .read_probe     = ancl_probe,
    .read_header    = ancl_read_header,
    .read_packet    = ancl_read_packet,
    .read_seek      = ancl_read_seek,
    .read_close     = ancl_read_close,
};
