/*
 * ANCLE (.ancl) muxer
 *
 * Packets go into CRC-protected pages that each start at a keyframe (at most 255 packets),
 * followed by the keyframe index and the trailer. The final header that libancle sends with its
 * last packet (with the total length) is written back at the end.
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

#include <string.h>

#include "libavutil/crc.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avformat.h"
#include "avio_internal.h"
#include "internal.h"
#include "mux.h"
#include "vmf1tags.h"

#define ANCLE_FRAME 1024

typedef struct AnclMuxContext {
    uint8_t *header;
    int header_size, header_updated;
    int pre_skip;
    AVPacket *page[255];
    int nb_page;
    int64_t page_first;
    int page_key;
    int64_t (*index)[2];
    unsigned index_alloc;
    int nb_index;
    int64_t next_frame;
    int audio;
    VMF1TagsPicture cover;
} AnclMuxContext;

/* One ANCLE audio stream, plus optionally one cover picture (an attached-picture video stream). */
static int find_streams(AVFormatContext *s, enum AVCodecID audio_id, int *audio)
{
    *audio = -1;
    for (int i = 0; i < s->nb_streams; i++) {
        AVCodecParameters *par = s->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_AUDIO && par->codec_id == audio_id && *audio < 0) {
            *audio = i;
        } else if (par->codec_type == AVMEDIA_TYPE_VIDEO && vmf1tags_image_mime(par->codec_id)) {
            if (!(s->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC))
                av_log(s, AV_LOG_WARNING, "Video stream %d is not cover art (an attached picture), "
                       "so it is left out; add -vn to skip it\n", i);
        } else {
            av_log(s, AV_LOG_ERROR, "Stream %d: this format holds one %s audio stream and one cover "
                   "picture (JPEG, PNG, WebP, GIF or BMP), not %s\n", i, avcodec_get_name(audio_id),
                   avcodec_get_name(par->codec_id));
            return AVERROR(EINVAL);
        }
    }
    if (*audio < 0) {
        av_log(s, AV_LOG_ERROR, "No %s audio stream\n", avcodec_get_name(audio_id));
        return AVERROR(EINVAL);
    }
    return 0;
}

static int keep_cover(AVFormatContext *s, AVPacket *pkt, VMF1TagsPicture *cover)
{
    if (cover->size || !(s->streams[pkt->stream_index]->disposition & AV_DISPOSITION_ATTACHED_PIC))
        return 0;
    cover->data = av_memdup(pkt->data, pkt->size);
    if (!cover->data)
        return AVERROR(ENOMEM);
    cover->size = pkt->size;
    cover->codec_id = s->streams[pkt->stream_index]->codecpar->codec_id;
    return 0;
}

static int ancl_init(AVFormatContext *s)
{
    AnclMuxContext *c = s->priv_data;
    AVCodecParameters *par;
    int ret;

    if ((ret = find_streams(s, AV_CODEC_ID_ANCLE, &c->audio)) < 0)
        return ret;
    par = s->streams[c->audio]->codecpar;

    if (par->extradata_size < 40 || memcmp(par->extradata, "ANCL", 4) ||
        AV_RL16(par->extradata + 5) != par->extradata_size) {
        av_log(s, AV_LOG_ERROR, "ANCLE stream header missing from the stream\n");
        return AVERROR(EINVAL);
    }
    c->header_size = par->extradata_size;
    c->header = av_memdup(par->extradata, c->header_size);
    if (!c->header)
        return AVERROR(ENOMEM);
    c->pre_skip = AV_RL16(c->header + 18);
    avpriv_set_pts_info(s->streams[c->audio], 64, 1, par->sample_rate);
    return 0;
}

static int ancl_write_header(AVFormatContext *s)
{
    AnclMuxContext *c = s->priv_data;
    avio_write(s->pb, c->header, c->header_size);
    return 0;
}

static void put_varint(uint8_t **p, uint64_t v)
{
    while (v >= 0x80) {
        *(*p)++ = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    *(*p)++ = (uint8_t)v;
}

static int flush_page(AVFormatContext *s)
{
    AnclMuxContext *c = s->priv_data;
    const AVCRC *t = av_crc_get_table(AV_CRC_32_IEEE_LE);
    uint8_t body[6 + 255 * 10], *p = body + 6;
    uint32_t crc;

    if (!c->nb_page)
        return 0;
    AV_WL32(body, (uint32_t)c->page_first);
    body[4] = c->nb_page;
    body[5] = c->page_key ? 1 : 0;
    for (int i = 0; i < c->nb_page; i++)
        put_varint(&p, c->page[i]->size);
    crc = av_crc(t, UINT32_MAX, body, p - body);
    for (int i = 0; i < c->nb_page; i++)
        crc = av_crc(t, crc, c->page[i]->data, c->page[i]->size);
    crc ^= UINT32_MAX;

    if (c->page_key) {
        int64_t (*ix)[2] = av_fast_realloc(c->index, &c->index_alloc, (c->nb_index + 1) * sizeof(*ix));
        if (!ix)
            return AVERROR(ENOMEM);
        c->index = ix;
        c->index[c->nb_index][0] = c->page_first;
        c->index[c->nb_index][1] = avio_tell(s->pb);
        c->nb_index++;
    }
    ffio_wfourcc(s->pb, "AnPg");
    avio_write(s->pb, body, p - body);
    avio_wl32(s->pb, crc);
    for (int i = 0; i < c->nb_page; i++) {
        avio_write(s->pb, c->page[i]->data, c->page[i]->size);
        av_packet_free(&c->page[i]);
    }
    c->nb_page = 0;
    return 0;
}

static int ancl_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    AnclMuxContext *c = s->priv_data;
    size_t side_size = 0;
    const uint8_t *side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &side_size);
    int key = !!(pkt->flags & AV_PKT_FLAG_KEY), ret;
    int64_t frame;

    if (pkt->stream_index != c->audio)
        return keep_cover(s, pkt, &c->cover);

    if (side && side_size == c->header_size && !memcmp(side, "ANCL", 4)) {
        memcpy(c->header, side, c->header_size);
        c->header_updated = 1;
    }
    if (!pkt->size)
        return 0;
    frame = pkt->pts != AV_NOPTS_VALUE ? (pkt->pts + c->pre_skip + ANCLE_FRAME / 2) / ANCLE_FRAME : c->next_frame;
    c->next_frame = frame + 1;
    if (c->nb_page && (key || c->nb_page >= 255 || frame != c->page_first + c->nb_page))
        if ((ret = flush_page(s)) < 0)
            return ret;
    if (!c->nb_page) {
        c->page_first = frame;
        c->page_key = key;
    }
    c->page[c->nb_page] = av_packet_clone(pkt);
    if (!c->page[c->nb_page])
        return AVERROR(ENOMEM);
    c->nb_page++;
    return 0;
}

static int ancl_write_trailer(AVFormatContext *s)
{
    AnclMuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t ix_off, end;
    int ret;

    if ((ret = flush_page(s)) < 0)
        return ret;
    ix_off = avio_tell(pb);
    ffio_wfourcc(pb, "AnIx");
    avio_wl32(pb, c->nb_index);
    for (int i = 0; i < c->nb_index; i++) {
        avio_wl64(pb, c->index[i][0]);
        avio_wl64(pb, c->index[i][1]);
    }
    vmf1tags_write(s, "AnMd", s->streams[c->audio]->metadata, &c->cover);
    avio_wl64(pb, ix_off);
    ffio_wfourcc(pb, "AnEd");

    if (c->header_updated) {
        if (pb->seekable & AVIO_SEEKABLE_NORMAL) {
            end = avio_tell(pb);
            avio_seek(pb, 0, SEEK_SET);
            avio_write(pb, c->header, c->header_size);
            avio_seek(pb, end, SEEK_SET);
        } else {
            av_log(s, AV_LOG_WARNING, "Output is not seekable: the header keeps no total length\n");
        }
    }
    return 0;
}

static void ancl_deinit(AVFormatContext *s)
{
    AnclMuxContext *c = s->priv_data;
    for (int i = 0; i < c->nb_page; i++)
        av_packet_free(&c->page[i]);
    c->nb_page = 0;
    av_freep(&c->header);
    av_freep(&c->index);
    av_freep(&c->cover.data);
}

const FFOutputFormat ff_ancl_muxer = {
    .p.name           = "ancl",
    .p.long_name      = NULL_IF_CONFIG_SMALL("ANCLE (Advanced Neural Compression Lossy Encoder)"),
    .p.extensions     = "ancl",
    /* packet k sits at k*1024 - pre_skip: the first packet's pts is negative by design */
    .p.flags          = AVFMT_TS_NEGATIVE,
    .priv_data_size   = sizeof(AnclMuxContext),
    .p.audio_codec    = AV_CODEC_ID_ANCLE,
    .p.video_codec    = AV_CODEC_ID_PNG,   /* cover art only */
    .p.subtitle_codec = AV_CODEC_ID_NONE,
    .init             = ancl_init,
    .deinit           = ancl_deinit,
    .write_header     = ancl_write_header,
    .write_packet     = ancl_write_packet,
    .write_trailer    = ancl_write_trailer,
};
