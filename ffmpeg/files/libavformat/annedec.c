/*
 * ANLE (.anne) demuxer
 *
 * 51-byte header ("ANLE", see docs/ANLE.md in the vmf1 repository), then
 *   blocks:  "ANLB" u64 first_frame u32 frames u32 size u32 crc32(first_frame .. size, payload) payload
 *   index:   "ANIX" u32 count { u64 first_frame, u64 offset }
 *   trailer: u64 index_offset "ANED"
 * Every block decodes on its own. Packets are u32le frames followed by the block payload.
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
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"
#include "vmf1tags.h"

#define ANLE_HEADER_SIZE 51
#define MAX_BLOCK (256 << 20)

typedef struct AnneDemuxContext {
    uint32_t block_size;
    int64_t data_start, data_end;
} AnneDemuxContext;

static int anne_probe(const AVProbeData *p)
{
    if (p->buf_size < 31 || memcmp(p->buf, "ANLE", 4) || p->buf[4] != 1 || AV_RL16(p->buf + 5) < ANLE_HEADER_SIZE)
        return 0;
    if (!AV_RL32(p->buf + 7) || !p->buf[11] || p->buf[11] > 8 || p->buf[12] < 4 || p->buf[12] > 32)
        return 0;
    return AVPROBE_SCORE_MAX;
}

static void read_index(AVFormatContext *s, AVStream *st)
{
    AnneDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t size = avio_size(pb), ix_off;
    uint8_t tr[12], ih[8];
    uint32_t count;

    if (size < c->data_start + 12 || !(pb->seekable & AVIO_SEEKABLE_NORMAL))
        return;
    if (avio_seek(pb, size - 12, SEEK_SET) < 0 || avio_read(pb, tr, 12) != 12 || memcmp(tr + 8, "ANED", 4))
        return;
    ix_off = AV_RL64(tr);
    if (ix_off < c->data_start || ix_off + 8 > size - 12)
        return;
    if (avio_seek(pb, ix_off, SEEK_SET) < 0 || avio_read(pb, ih, 8) != 8 || memcmp(ih, "ANIX", 4))
        return;
    count = AV_RL32(ih + 4);
    if ((int64_t)count * 16 + 8 + ix_off > size - 12)
        return;
    for (uint32_t n = 0; n < count; n++) {
        int64_t first = avio_rl64(pb), off = avio_rl64(pb);
        if (off >= c->data_start && off < ix_off)
            av_add_index_entry(st, off, first, 0, 0, AVINDEX_KEYFRAME);
    }
    c->data_end = ix_off;
    vmf1tags_read(s, ix_off + 8 + (int64_t)count * 16, size - 12, "ANMD");
}

static int anne_read_header(AVFormatContext *s)
{
    AnneDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    AVStream *st;
    uint8_t fixed[7];
    const uint8_t *h;
    unsigned hsize;
    uint32_t mask;
    uint64_t total;
    int channels, bits, ret;

    if (avio_read(pb, fixed, 7) != 7 || memcmp(fixed, "ANLE", 4) || fixed[4] != 1)
        return AVERROR_INVALIDDATA;
    hsize = AV_RL16(fixed + 5);
    if (hsize < ANLE_HEADER_SIZE)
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
        av_log(s, AV_LOG_WARNING, "ANLE header checksum mismatch\n");

    st->codecpar->codec_type  = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id    = AV_CODEC_ID_ANLE;
    st->codecpar->sample_rate = AV_RL32(h + 7);
    channels                  = h[11];
    bits                      = h[12];
    mask                      = AV_RL32(h + 13);
    total                     = AV_RL64(h + 17);
    c->block_size             = AV_RL32(h + 25);
    if (!st->codecpar->sample_rate || !channels || !c->block_size)
        return AVERROR_INVALIDDATA;
    if (mask && av_popcount(mask) == channels)
        av_channel_layout_from_mask(&st->codecpar->ch_layout, mask);
    else
        av_channel_layout_default(&st->codecpar->ch_layout, channels);
    st->codecpar->bits_per_coded_sample = bits;
    st->codecpar->bits_per_raw_sample   = bits;
    st->codecpar->frame_size            = c->block_size;
    avpriv_set_pts_info(st, 64, 1, st->codecpar->sample_rate);
    st->start_time = 0;
    if (total)
        st->duration = total;
    av_dict_set(&st->metadata, "anle_mode", h[29] ? (h[30] ? "nearly lossless (no block needed rounding)"
                                                           : "nearly lossless") : "lossless", 0);

    c->data_start = avio_tell(pb);
    c->data_end   = INT64_MAX;
    if (pb->seekable & AVIO_SEEKABLE_NORMAL) {
        read_index(s, st);
        if (avio_seek(pb, c->data_start, SEEK_SET) < 0)
            return AVERROR(EIO);
    }
    return 0;
}

static int resync(AVFormatContext *s)
{
    AnneDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint32_t state = 0;
    int64_t pos = avio_tell(pb);

    while (pos < c->data_end && !avio_feof(pb)) {
        state = (state << 8) | avio_r8(pb);
        pos++;
        if (state == MKBETAG('A', 'N', 'L', 'B')) {
            avio_seek(pb, pos - 4, SEEK_SET);
            return 0;
        }
    }
    return AVERROR_EOF;
}

static int anne_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    AnneDemuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;

    for (;;) {
        int64_t pos = avio_tell(pb);
        uint8_t hdr[24];
        uint32_t frames, size, crc;
        int ret;

        if (pos + 24 > c->data_end || avio_read(pb, hdr, 4) != 4)
            return AVERROR_EOF;
        if (memcmp(hdr, "ANLB", 4)) {
            if (!memcmp(hdr, "ANIX", 4))
                return AVERROR_EOF;
            avio_seek(pb, pos + 1, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        if (avio_read(pb, hdr + 4, 20) != 20)
            return AVERROR_EOF;
        frames = AV_RL32(hdr + 12);
        size   = AV_RL32(hdr + 16);
        crc    = AV_RL32(hdr + 20);
        if (!frames || frames > c->block_size || size > MAX_BLOCK || pos + 24 + (int64_t)size > c->data_end) {
            av_log(s, AV_LOG_WARNING, "Broken block at %"PRId64", resyncing\n", pos);
            avio_seek(pb, pos + 4, SEEK_SET);
            if ((ret = resync(s)) < 0)
                return ret;
            continue;
        }
        if ((ret = av_new_packet(pkt, size + 4)) < 0)
            return ret;
        AV_WL32(pkt->data, frames);
        if ((ret = ffio_read_size(pb, pkt->data + 4, size)) < 0)
            return ret;
        {
            const AVCRC *t = av_crc_get_table(AV_CRC_32_IEEE_LE);
            uint32_t v = av_crc(t, UINT32_MAX, hdr + 4, 16);
            v = av_crc(t, v, pkt->data + 4, size) ^ UINT32_MAX;
            if (v != crc) {
                av_log(s, AV_LOG_WARNING, "Block at %"PRId64" failed its checksum\n", pos);
                pkt->flags |= AV_PKT_FLAG_CORRUPT;
            }
        }
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = AV_RL64(hdr + 4);
        pkt->duration = frames;
        pkt->pos = pos;
        pkt->flags |= AV_PKT_FLAG_KEY;
        return 0;
    }
}

const FFInputFormat ff_anne_demuxer = {
    .p.name         = "anne",
    .p.long_name    = NULL_IF_CONFIG_SMALL("ANLE (Advanced Next Lossless Encoder)"),
    .p.extensions   = "anne",
    .p.flags        = AVFMT_GENERIC_INDEX,
    .priv_data_size = sizeof(AnneDemuxContext),
    .read_probe     = anne_probe,
    .read_header    = anne_read_header,
    .read_packet    = anne_read_packet,
};
