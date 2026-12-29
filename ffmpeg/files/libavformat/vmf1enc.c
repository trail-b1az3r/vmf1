/*
 * VMF1 muxer
 *
 * Writes AV1 ("av01"), AV2 ("av02"), HEVC ("hvc1"), ANCLE ("ancl") and ANLE ("anle") tracks in
 * the VMF1 container (docs/VMF1_FORMAT.md in the vmf1 repository): the file header, clusters of
 * interleaved packets with CRC-32 checks, a keyframe index and the trailer. A new cluster starts
 * after about a second, after 1 MiB or at a video keyframe, as the vmf1 tool does.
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

#include "libavutil/avstring.h"
#include "libavutil/crc.h"
#include "libavutil/dict.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"
#include "av1.h"
#include "avformat.h"
#include "avio_internal.h"
#include "hevc.h"
#include "internal.h"
#include "mux.h"

#define KIND_VIDEO 1
#define KIND_AUDIO 2
#define PKT_KEY         1
#define PKT_DISCARDABLE 2

typedef struct VMF1MuxTrack {
    char fourcc[5];
    int kind;
    uint8_t *priv;          ///< codec_private as written
    int priv_size;
    int annexb;             ///< HEVC packets arrive in Annex B form and are converted
    int got_extradata;
    int64_t last_pts;       ///< previous pts in the current cluster
} VMF1MuxTrack;

typedef struct VMF1ClusterPacket {
    int track, flags;
    int64_t pts, dts, duration;
    uint8_t *data;
    int size;
} VMF1ClusterPacket;

typedef struct VMF1MuxContext {
    const AVClass *class;
    VMF1MuxTrack *tracks;
    int header_written;
    AVPacket **held;        ///< packets waiting for the header (a stream had no extradata yet)
    int nb_held;
    unsigned held_alloc;

    VMF1ClusterPacket *cluster;
    int nb_cluster;
    unsigned cluster_alloc;
    int64_t cluster_bytes;
    double cluster_start;

    uint8_t *index;         ///< 18-byte entries
    int nb_index;
    unsigned index_alloc;

    double cluster_seconds;
    int cluster_max_bytes;
} VMF1MuxContext;

static uint32_t vmf1_crc(uint32_t crc, const uint8_t *buf, size_t len)
{
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), crc, buf, len);
}

static void put_varint(AVIOContext *pb, uint64_t v)
{
    while (v >= 0x80) {
        avio_w8(pb, (uint8_t)(v | 0x80));
        v >>= 7;
    }
    avio_w8(pb, (uint8_t)v);
}

static uint64_t zigzag(int64_t v)
{
    return ((uint64_t)v << 1) ^ (uint64_t)(v >> 63);
}

static void put_str(AVIOContext *pb, const char *s)
{
    size_t n = s ? FFMIN(strlen(s), 65535) : 0;
    avio_wl16(pb, n);
    avio_write(pb, (const uint8_t *)s, n);
}

static int is_annexb(const uint8_t *p, int size)
{
    return size >= 4 && !p[0] && !p[1] && (p[2] == 1 || (!p[2] && p[3] == 1));
}

static int vmf1_init(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;

    if (s->nb_streams > 255) {
        av_log(s, AV_LOG_ERROR, "VMF1 holds at most 255 tracks\n");
        return AVERROR(EINVAL);
    }
    c->tracks = av_calloc(s->nb_streams, sizeof(*c->tracks));
    if (!c->tracks)
        return AVERROR(ENOMEM);
    for (int i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        AVCodecParameters *par = st->codecpar;
        VMF1MuxTrack *t = &c->tracks[i];
        const char *fourcc;

        switch (par->codec_id) {
        case AV_CODEC_ID_AV1:   fourcc = "av01"; t->kind = KIND_VIDEO; break;
        case AV_CODEC_ID_AV2:   fourcc = "av02"; t->kind = KIND_VIDEO; break;
        case AV_CODEC_ID_HEVC:  fourcc = "hvc1"; t->kind = KIND_VIDEO; break;
        case AV_CODEC_ID_ANCLE: fourcc = "ancl"; t->kind = KIND_AUDIO; break;
        case AV_CODEC_ID_ANLE:  fourcc = "anle"; t->kind = KIND_AUDIO; break;
        default:
            av_log(s, AV_LOG_ERROR, "Stream %d: VMF1 takes AV1, AV2 or HEVC video and ANCLE or ANLE audio, "
                   "not %s\n", i, avcodec_get_name(par->codec_id));
            return AVERROR(EINVAL);
        }
        memcpy(t->fourcc, fourcc, 5);
        if (t->kind == KIND_AUDIO) {
            /* ANCLE packet timestamps are frame_index * 1024 - pre_skip in 1/sample_rate. */
            avpriv_set_pts_info(st, 64, 1, par->sample_rate);
        } else if (st->time_base.num <= 0 || st->time_base.den <= 0 ||
                   st->time_base.den > INT_MAX || st->time_base.num > INT_MAX) {
            avpriv_set_pts_info(st, 64, 1, 1000);
        }
    }
    c->cluster_start = -1;
    return 0;
}

/* Fills codec_private for a track from extradata; returns 1 when done, 0 if it must wait. */
static int make_private(AVFormatContext *s, int i, const uint8_t *ed, int ed_size)
{
    VMF1MuxContext *c = s->priv_data;
    VMF1MuxTrack *t = &c->tracks[i];
    AVCodecParameters *par = s->streams[i]->codecpar;
    AVIOContext *dyn;
    int ret;

    av_freep(&t->priv);
    t->priv_size = 0;
    switch (par->codec_id) {
    case AV_CODEC_ID_AV1:
        if (!ed_size)
            return 0;
        if ((ret = avio_open_dyn_buf(&dyn)) < 0)
            return ret;
        if ((ret = ff_isom_write_av1c(dyn, ed, ed_size, 1)) < 0) {
            ffio_free_dyn_buf(&dyn);
            return ret;
        }
        t->priv_size = avio_close_dyn_buf(dyn, &t->priv);
        break;
    case AV_CODEC_ID_HEVC:
        if (!ed_size)
            return 0;
        if ((ret = avio_open_dyn_buf(&dyn)) < 0)
            return ret;
        if ((ret = ff_isom_write_hvcc(dyn, ed, ed_size, 0, s)) < 0) {
            ffio_free_dyn_buf(&dyn);
            return ret;
        }
        t->priv_size = avio_close_dyn_buf(dyn, &t->priv);
        t->annexb = is_annexb(ed, ed_size);
        break;
    default:
        if ((par->codec_id == AV_CODEC_ID_ANCLE || par->codec_id == AV_CODEC_ID_ANLE) && !ed_size) {
            av_log(s, AV_LOG_ERROR, "Stream %d: the %s stream header is missing\n", i, t->fourcc);
            return AVERROR(EINVAL);
        }
        /* AV2: empty in VMF1 version 1, the sequence header travels in-band */
        if (par->codec_id == AV_CODEC_ID_AV2)
            ed_size = 0;
        if (ed_size) {
            t->priv = av_memdup(ed, ed_size);
            if (!t->priv)
                return AVERROR(ENOMEM);
            t->priv_size = ed_size;
        }
        break;
    }
    t->got_extradata = 1;
    return 1;
}

static void write_track(AVFormatContext *s, AVIOContext *pb, int i)
{
    VMF1MuxContext *c = s->priv_data;
    VMF1MuxTrack *t = &c->tracks[i];
    AVStream *st = s->streams[i];
    AVCodecParameters *par = st->codecpar;
    const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
    const AVDictionaryEntry *name = av_dict_get(st->metadata, "title", NULL, 0);
    const AVDictionaryEntry *enc  = av_dict_get(st->metadata, "encoder", NULL, 0);
    AVRational fps = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
    int bit_depth = 8, chroma = 0, pre_skip = 0;
    char l[3] = { 'u', 'n', 'd' };
    int def = !!(st->disposition & AV_DISPOSITION_DEFAULT), any_default = 0, first_of_kind = 1;

    for (int j = 0; j < s->nb_streams; j++) {
        if (c->tracks[j].kind != t->kind)
            continue;
        any_default |= !!(s->streams[j]->disposition & AV_DISPOSITION_DEFAULT);
        if (j < i)
            first_of_kind = 0;
    }
    if (!any_default && first_of_kind)
        def = 1;

    if (t->kind == KIND_VIDEO) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(par->format);
        if (d) {
            bit_depth = d->comp[0].depth;
            chroma = d->nb_components == 1 ? 3 : !d->log2_chroma_w ? 2 : !d->log2_chroma_h ? 1 : 0;
        } else if (par->bits_per_raw_sample > 0) {
            bit_depth = par->bits_per_raw_sample;
        }
    } else if (par->codec_id == AV_CODEC_ID_ANCLE && t->priv_size >= 20) {
        pre_skip = AV_RL16(t->priv + 18);
    }
    if (lang && strlen(lang->value) == 3)
        memcpy(l, lang->value, 3);
    if (fps.num <= 0 || fps.den <= 0)
        fps = (AVRational){ 0, 1 };

    avio_w8(pb, i);
    avio_w8(pb, t->kind);
    avio_write(pb, (const uint8_t *)t->fourcc, 4);
    avio_wl32(pb, st->time_base.num);
    avio_wl32(pb, st->time_base.den);
    avio_wl32(pb, t->priv_size);
    avio_write(pb, t->priv, t->priv_size);
    avio_wl16(pb, t->kind == KIND_VIDEO ? par->width : 0);
    avio_wl16(pb, t->kind == KIND_VIDEO ? par->height : 0);
    avio_wl32(pb, t->kind == KIND_VIDEO ? fps.num : 0);
    avio_wl32(pb, t->kind == KIND_VIDEO ? fps.den : 1);
    avio_w8(pb, t->kind == KIND_VIDEO ? bit_depth : 0);
    avio_w8(pb, t->kind == KIND_VIDEO ? chroma : 0);
    avio_w8(pb, t->kind == KIND_VIDEO ? par->color_primaries : 2);
    avio_w8(pb, t->kind == KIND_VIDEO ? par->color_trc : 2);
    avio_w8(pb, t->kind == KIND_VIDEO ? par->color_space : 2);
    avio_w8(pb, t->kind == KIND_VIDEO && par->color_range == AVCOL_RANGE_JPEG);
    avio_wl32(pb, t->kind == KIND_AUDIO ? par->sample_rate : 0);
    avio_w8(pb, t->kind == KIND_AUDIO ? par->ch_layout.nb_channels : 0);
    avio_wl32(pb, pre_skip);
    avio_write(pb, (const uint8_t *)l, 3);
    put_str(pb, name ? name->value : NULL);
    put_str(pb, enc ? enc->value : NULL);
    avio_w8(pb, def);
}

static int write_file_header(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;
    const AVDictionaryEntry *e = NULL;
    AVIOContext *dyn;
    uint8_t *buf;
    int size, ret, nb_meta = 0;

    if ((ret = avio_open_dyn_buf(&dyn)) < 0)
        return ret;
    ffio_wfourcc(dyn, "VMF1");
    avio_wl16(dyn, 1);
    avio_wl16(dyn, 0);
    avio_wl32(dyn, 0); /* header_size, patched below */
    avio_w8(dyn, s->nb_streams);
    for (int i = 0; i < s->nb_streams; i++) {
        AVIOContext *tb;
        uint8_t *tbuf;
        int tsize;
        if ((ret = avio_open_dyn_buf(&tb)) < 0)
            goto fail;
        write_track(s, tb, i);
        tsize = avio_close_dyn_buf(tb, &tbuf);
        avio_wl32(dyn, tsize);
        avio_write(dyn, tbuf, tsize);
        av_free(tbuf);
    }
    while ((e = av_dict_iterate(s->metadata, e)))
        nb_meta++;
    avio_wl32(dyn, nb_meta);
    while ((e = av_dict_iterate(s->metadata, e))) {
        put_str(dyn, e->key);
        put_str(dyn, e->value);
    }
    avio_wl32(dyn, 0); /* crc, patched below */
    size = avio_close_dyn_buf(dyn, &buf);
    if (size < 25 || !buf) {
        av_free(buf);
        return AVERROR(ENOMEM);
    }
    AV_WL32(buf + 8, size);
    AV_WL32(buf + size - 4, vmf1_crc(UINT32_MAX, buf, size - 4) ^ UINT32_MAX);
    avio_write(s->pb, buf, size);
    av_free(buf);
    c->header_written = 1;
    return 0;
fail:
    ffio_free_dyn_buf(&dyn);
    return ret;
}

static int flush_cluster(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;
    AVIOContext *dyn;
    uint8_t *buf;
    int64_t offset = avio_tell(s->pb);
    int size, ret;

    if (!c->nb_cluster)
        return 0;
    if ((ret = avio_open_dyn_buf(&dyn)) < 0)
        return ret;
    for (int i = 0; i < s->nb_streams; i++)
        c->tracks[i].last_pts = 0;
    put_varint(dyn, c->nb_cluster);
    for (int n = 0; n < c->nb_cluster; n++) {
        VMF1ClusterPacket *p = &c->cluster[n];
        VMF1MuxTrack *t = &c->tracks[p->track];
        avio_w8(dyn, p->track);
        avio_w8(dyn, p->flags);
        put_varint(dyn, zigzag(p->pts - t->last_pts));
        put_varint(dyn, zigzag(p->pts - p->dts));
        put_varint(dyn, FFMAX(p->duration, 0));
        put_varint(dyn, p->size);
        avio_write(dyn, p->data, p->size);
        t->last_pts = p->pts;
        if (p->flags & PKT_KEY) {
            uint8_t *e = av_fast_realloc(c->index, &c->index_alloc, (c->nb_index + 1) * 18);
            if (!e) {
                ffio_free_dyn_buf(&dyn);
                return AVERROR(ENOMEM);
            }
            c->index = e;
            e += c->nb_index++ * 18;
            e[0] = p->track;
            e[1] = p->flags;
            AV_WL64(e + 2, p->pts);
            AV_WL64(e + 10, offset);
        }
        av_freep(&p->data);
    }
    size = avio_close_dyn_buf(dyn, &buf);
    ffio_wfourcc(s->pb, "VMCL");
    avio_wl32(s->pb, size);
    avio_wl32(s->pb, vmf1_crc(UINT32_MAX, buf, size) ^ UINT32_MAX);
    avio_write(s->pb, buf, size);
    av_free(buf);
    c->nb_cluster = 0;
    c->cluster_bytes = 0;
    c->cluster_start = -1;
    return 0;
}

static int add_packet(AVFormatContext *s, AVPacket *pkt)
{
    VMF1MuxContext *c = s->priv_data;
    VMF1MuxTrack *t = &c->tracks[pkt->stream_index];
    AVStream *st = s->streams[pkt->stream_index];
    VMF1ClusterPacket *p;
    uint8_t *data = NULL;
    int size = pkt->size, ret;
    int64_t dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : dts;
    double sec = dts * av_q2d(st->time_base);
    int key = !!(pkt->flags & AV_PKT_FLAG_KEY);

    if (!pkt->size)
        return 0;
    if (st->codecpar->codec_id == AV_CODEC_ID_AV1) {
        uint8_t *out = NULL;
        int offset = 0;
        if ((ret = ff_av1_filter_obus_buf(pkt->data, &out, &size, &offset)) < 0)
            return ret;
        /* out is a new buffer only when OBUs were dropped; otherwise it points into pkt */
        data = out != pkt->data ? out : av_memdup(pkt->data + offset, size);
    } else if (st->codecpar->codec_id == AV_CODEC_ID_HEVC && (t->annexb || is_annexb(pkt->data, pkt->size))) {
        if ((ret = ff_hevc_annexb2mp4_buf(pkt->data, &data, &size, 0, NULL)) < 0)
            return ret;
    } else {
        data = av_memdup(pkt->data, size);
    }
    if (!data && size)
        return AVERROR(ENOMEM);
    if (!size) {
        av_free(data);
        return 0;
    }

    if (c->nb_cluster && (sec - c->cluster_start >= c->cluster_seconds ||
                          c->cluster_bytes + size > c->cluster_max_bytes ||
                          (key && t->kind == KIND_VIDEO && sec - c->cluster_start > 0.25))) {
        if ((ret = flush_cluster(s)) < 0) {
            av_free(data);
            return ret;
        }
    }
    if (!c->nb_cluster)
        c->cluster_start = sec;
    p = av_fast_realloc(c->cluster, &c->cluster_alloc, (c->nb_cluster + 1) * sizeof(*p));
    if (!p) {
        av_free(data);
        return AVERROR(ENOMEM);
    }
    c->cluster = p;
    p = &c->cluster[c->nb_cluster++];
    p->track    = pkt->stream_index;
    p->flags    = (key ? PKT_KEY : 0) | (pkt->flags & AV_PKT_FLAG_DISPOSABLE ? PKT_DISCARDABLE : 0);
    p->pts      = pts;
    p->dts      = dts;
    p->duration = pkt->duration;
    p->data     = data;
    p->size     = size;
    c->cluster_bytes += size;
    return 0;
}

static int all_ready(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;
    for (int i = 0; i < s->nb_streams; i++)
        if (!c->tracks[i].got_extradata)
            return 0;
    return 1;
}

static int release_held(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;
    int ret = 0;
    if (!c->header_written && (ret = write_file_header(s)) < 0)
        return ret;
    for (int i = 0; i < c->nb_held; i++) {
        if (ret >= 0)
            ret = add_packet(s, c->held[i]);
        av_packet_free(&c->held[i]);
    }
    c->nb_held = 0;
    return ret;
}

static int vmf1_write_header(AVFormatContext *s)
{
    int ret;
    for (int i = 0; i < s->nb_streams; i++) {
        AVCodecParameters *par = s->streams[i]->codecpar;
        if ((ret = make_private(s, i, par->extradata, par->extradata_size)) < 0)
            return ret;
    }
    if (all_ready(s))
        return write_file_header(s);
    return 0; /* written once the first packets bring the missing codec configuration */
}

static int vmf1_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    VMF1MuxContext *c = s->priv_data;
    VMF1MuxTrack *t;
    int ret;

    if (!pkt)
        return flush_cluster(s);
    t = &c->tracks[pkt->stream_index];
    if (!c->header_written) {
        if (!t->got_extradata) {
            size_t side_size = 0;
            const uint8_t *side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &side_size);
            if (side && side_size)
                ret = make_private(s, pkt->stream_index, side, side_size);
            else /* AV1 and HEVC keyframes carry their parameter sets in-band */
                ret = make_private(s, pkt->stream_index, pkt->data, pkt->size);
            if (ret < 0)
                return ret;
        }
        if (!all_ready(s)) {
            AVPacket **h = av_fast_realloc(c->held, &c->held_alloc, (c->nb_held + 1) * sizeof(*h));
            if (!h)
                return AVERROR(ENOMEM);
            c->held = h;
            if (!(c->held[c->nb_held] = av_packet_clone(pkt)))
                return AVERROR(ENOMEM);
            c->nb_held++;
            return 0;
        }
        if ((ret = release_held(s)) < 0)
            return ret;
    }
    return add_packet(s, pkt);
}

static int vmf1_write_trailer(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t head[8];
    uint32_t crc;
    int64_t ix_off;
    int ret;

    if (!c->header_written) {
        av_log(s, AV_LOG_WARNING, "Some streams never sent their codec configuration\n");
        for (int i = 0; i < s->nb_streams; i++)
            c->tracks[i].got_extradata = 1;
        if ((ret = release_held(s)) < 0)
            return ret;
    }
    if ((ret = flush_cluster(s)) < 0)
        return ret;
    ix_off = avio_tell(pb);
    memcpy(head, "VMIX", 4);
    AV_WL32(head + 4, c->nb_index);
    crc = vmf1_crc(UINT32_MAX, head, 8);
    crc = vmf1_crc(crc, c->index, (size_t)c->nb_index * 18) ^ UINT32_MAX;
    avio_write(pb, head, 8);
    avio_write(pb, c->index, (size_t)c->nb_index * 18);
    ffio_wfourcc(pb, "VMED");
    avio_wl64(pb, ix_off);
    avio_wl32(pb, crc);
    return 0;
}

static void vmf1_deinit(AVFormatContext *s)
{
    VMF1MuxContext *c = s->priv_data;
    if (c->tracks)
        for (int i = 0; i < s->nb_streams; i++)
            av_freep(&c->tracks[i].priv);
    for (int i = 0; i < c->nb_held; i++)
        av_packet_free(&c->held[i]);
    for (int i = 0; i < c->nb_cluster; i++)
        av_freep(&c->cluster[i].data);
    av_freep(&c->held);
    av_freep(&c->cluster);
    av_freep(&c->index);
    av_freep(&c->tracks);
}

static int vmf1_query_codec(enum AVCodecID id, int std_compliance)
{
    return id == AV_CODEC_ID_AV1 || id == AV_CODEC_ID_AV2 || id == AV_CODEC_ID_HEVC ||
           id == AV_CODEC_ID_ANCLE || id == AV_CODEC_ID_ANLE;
}

#define OFFSET(x) offsetof(VMF1MuxContext, x)
#define E AV_OPT_FLAG_ENCODING_PARAM
static const AVOption vmf1_options[] = {
    { "cluster_seconds", "Start a new cluster after this many seconds", OFFSET(cluster_seconds), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 }, 0.05, 60, E },
    { "cluster_bytes", "Start a new cluster before it grows past this size", OFFSET(cluster_max_bytes), AV_OPT_TYPE_INT, { .i64 = 1 << 20 }, 4096, 256 << 20, E },
    { NULL },
};

static const AVClass vmf1_muxer_class = {
    .class_name = "VMF1 muxer",
    .item_name  = av_default_item_name,
    .option     = vmf1_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFOutputFormat ff_vmf1_muxer = {
    .p.name           = "vmf1",
    .p.long_name      = NULL_IF_CONFIG_SMALL("VMF1 (AV1/AV2/HEVC video with ANCLE/ANLE audio)"),
    .p.extensions     = "vmf1",
    .p.mime_type      = "video/x-vmf1",
    .priv_data_size   = sizeof(VMF1MuxContext),
    .p.audio_codec    = AV_CODEC_ID_ANCLE,
    .p.video_codec    = AV_CODEC_ID_AV1,
    .p.subtitle_codec = AV_CODEC_ID_NONE,
    .p.flags          = AVFMT_GLOBALHEADER | AVFMT_TS_NEGATIVE,
    .flags_internal   = FF_OFMT_FLAG_ALLOW_FLUSH,
    .p.priv_class     = &vmf1_muxer_class,
    .query_codec      = vmf1_query_codec,
    .init             = vmf1_init,
    .deinit           = vmf1_deinit,
    .write_header     = vmf1_write_header,
    .write_packet     = vmf1_write_packet,
    .write_trailer    = vmf1_write_trailer,
};
