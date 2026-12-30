/*
 * ANLE (.anne) muxer
 *
 * Writes the stream header, one "ANLB" block per packet (packets are u32le frames + block),
 * the seek index and the trailer, then writes back the final header (total length, PCM hash,
 * exactness) that libanle sends with its last packet.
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

#define ANLE_HEADER_SIZE 51

typedef struct AnneMuxContext {
    uint8_t header[ANLE_HEADER_SIZE];
    int header_updated;
    int64_t (*index)[2];
    unsigned index_alloc;
    int nb_index;
    int64_t next_frame;
    int audio;              ///< index of the audio stream
    VMF1TagsPicture cover;
} AnneMuxContext;

/* One ANLE audio stream, plus optionally one cover picture (an attached-picture video stream). */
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

static int anne_init(AVFormatContext *s)
{
    AnneMuxContext *c = s->priv_data;
    AVCodecParameters *par;
    int ret;

    if ((ret = find_streams(s, AV_CODEC_ID_ANLE, &c->audio)) < 0)
        return ret;
    par = s->streams[c->audio]->codecpar;
    if (par->extradata_size != ANLE_HEADER_SIZE || memcmp(par->extradata, "ANLE", 4)) {
        av_log(s, AV_LOG_ERROR, "ANLE stream header missing from the stream\n");
        return AVERROR(EINVAL);
    }
    avpriv_set_pts_info(s->streams[c->audio], 64, 1, par->sample_rate);
    return 0;
}

static int anne_write_header(AVFormatContext *s)
{
    AnneMuxContext *c = s->priv_data;
    memcpy(c->header, s->streams[c->audio]->codecpar->extradata, ANLE_HEADER_SIZE);
    avio_write(s->pb, c->header, ANLE_HEADER_SIZE);
    return 0;
}

static int anne_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    AnneMuxContext *c = s->priv_data;
    const AVCRC *t = av_crc_get_table(AV_CRC_32_IEEE_LE);
    size_t side_size = 0;
    const uint8_t *side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &side_size);
    uint8_t hdr[24];
    uint32_t frames, size, crc;
    int64_t first, (*ix)[2];

    if (pkt->stream_index != c->audio)
        return keep_cover(s, pkt, &c->cover);
    if (side && side_size == ANLE_HEADER_SIZE && !memcmp(side, "ANLE", 4)) {
        memcpy(c->header, side, ANLE_HEADER_SIZE);
        c->header_updated = 1;
    }
    if (pkt->size < 4)
        return 0;
    frames = AV_RL32(pkt->data);
    size   = pkt->size - 4;
    first  = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : c->next_frame;
    c->next_frame = first + frames;

    memcpy(hdr, "ANLB", 4);
    AV_WL64(hdr + 4, first);
    AV_WL32(hdr + 12, frames);
    AV_WL32(hdr + 16, size);
    crc = av_crc(t, UINT32_MAX, hdr + 4, 16);
    crc = av_crc(t, crc, pkt->data + 4, size) ^ UINT32_MAX;
    AV_WL32(hdr + 20, crc);

    ix = av_fast_realloc(c->index, &c->index_alloc, (c->nb_index + 1) * sizeof(*ix));
    if (!ix)
        return AVERROR(ENOMEM);
    c->index = ix;
    c->index[c->nb_index][0] = first;
    c->index[c->nb_index][1] = avio_tell(s->pb);
    c->nb_index++;

    avio_write(s->pb, hdr, 24);
    avio_write(s->pb, pkt->data + 4, size);
    return 0;
}

static int anne_write_trailer(AVFormatContext *s)
{
    AnneMuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    int64_t ix_off = avio_tell(pb), end;

    ffio_wfourcc(pb, "ANIX");
    avio_wl32(pb, c->nb_index);
    for (int i = 0; i < c->nb_index; i++) {
        avio_wl64(pb, c->index[i][0]);
        avio_wl64(pb, c->index[i][1]);
    }
    vmf1tags_write(s, "ANMD", s->streams[c->audio]->metadata, &c->cover);
    avio_wl64(pb, ix_off);
    ffio_wfourcc(pb, "ANED");

    if (c->header_updated) {
        if (pb->seekable & AVIO_SEEKABLE_NORMAL) {
            end = avio_tell(pb);
            avio_seek(pb, 0, SEEK_SET);
            avio_write(pb, c->header, ANLE_HEADER_SIZE);
            avio_seek(pb, end, SEEK_SET);
        } else {
            av_log(s, AV_LOG_WARNING, "Output is not seekable: the header keeps no length or PCM hash\n");
        }
    }
    return 0;
}

static void anne_deinit(AVFormatContext *s)
{
    AnneMuxContext *c = s->priv_data;
    av_freep(&c->index);
    av_freep(&c->cover.data);
}

const FFOutputFormat ff_anne_muxer = {
    .p.name           = "anne",
    .p.long_name      = NULL_IF_CONFIG_SMALL("ANLE (Advanced Next Lossless Encoder)"),
    .p.extensions     = "anne",
    .priv_data_size   = sizeof(AnneMuxContext),
    .p.audio_codec    = AV_CODEC_ID_ANLE,
    .p.video_codec    = AV_CODEC_ID_PNG,   /* cover art only */
    .p.subtitle_codec = AV_CODEC_ID_NONE,
    .init             = anne_init,
    .deinit           = anne_deinit,
    .write_header     = anne_write_header,
    .write_packet     = anne_write_packet,
    .write_trailer    = anne_write_trailer,
};
