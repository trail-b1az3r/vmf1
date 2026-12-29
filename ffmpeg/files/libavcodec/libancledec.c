/*
 * ANCLE audio decoding via libancle (vmf1 repository, ancle/)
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

#include <ancle/ancle.h>

#include "libavutil/channel_layout.h"
#include "libavutil/common.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

/* Packets missing before a received one are concealed up to this many frames; a longer gap is
 * treated as a jump (the decoder restarts at the next keyframe). */
#define MAX_GAP 64

typedef struct LibAncleDecContext {
    const AVClass *class;
    ancle_decoder *dec;
    float *buf;
    int channels, pre_skip;
    int need_reset;
    int64_t next_index;
    int layers;
    char *model;
} LibAncleDecContext;

static av_cold int libancle_decode_init(AVCodecContext *avctx)
{
    LibAncleDecContext *s = avctx->priv_data;
    ancle_stream_info info;
    char err[256] = "";

    if (!avctx->extradata_size) {
        av_log(avctx, AV_LOG_ERROR, "ANCLE needs its stream header as extradata\n");
        return AVERROR_INVALIDDATA;
    }
    s->dec = ancle_decoder_create(avctx->extradata, avctx->extradata_size,
                                  s->model && *s->model ? s->model : NULL, err, sizeof(err));
    if (!s->dec) {
        av_log(avctx, AV_LOG_ERROR, "%s\n", err);
        return AVERROR_INVALIDDATA;
    }
    ancle_decoder_info(s->dec, &info);
    s->channels = info.channels;
    s->pre_skip = info.pre_skip;

    av_channel_layout_uninit(&avctx->ch_layout);
    if (info.channel_mask && av_popcount(info.channel_mask) == info.channels)
        av_channel_layout_from_mask(&avctx->ch_layout, info.channel_mask);
    else
        av_channel_layout_default(&avctx->ch_layout, info.channels);
    avctx->sample_rate = info.sample_rate;
    avctx->sample_fmt  = AV_SAMPLE_FMT_FLT;
    if (info.nominal_bitrate)
        avctx->bit_rate = info.nominal_bitrate;

    s->buf = av_malloc_array((size_t)(MAX_GAP + 1) * ANCLE_FRAME_SIZE * s->channels, sizeof(float));
    if (!s->buf)
        return AVERROR(ENOMEM);
    av_log(avctx, AV_LOG_VERBOSE, "ANCLE %s, %d Hz, %d ch, model %s\n", ancle_version(),
           info.sample_rate, info.channels, info.model_id);
    return 0;
}

static int libancle_decode(AVCodecContext *avctx, AVFrame *frame, int *got_frame, AVPacket *pkt)
{
    LibAncleDecContext *s = avctx->priv_data;
    AVRational sr_tb = { 1, avctx->sample_rate };
    int64_t idx = s->next_index, pts = AV_NOPTS_VALUE;
    int status = 0, n, ret;

    if (pkt->pts != AV_NOPTS_VALUE) {
        pts = pkt->pts;
        if (avctx->pkt_timebase.num && av_cmp_q(avctx->pkt_timebase, sr_tb))
            pts = av_rescale_q(pts, avctx->pkt_timebase, sr_tb);
        idx = (pts + s->pre_skip + ANCLE_FRAME_SIZE / 2);
        idx = idx >= 0 ? idx / ANCLE_FRAME_SIZE : 0;
    }
    if (s->need_reset) {
        ancle_decoder_seek_reset(s->dec, idx, 0);
        s->need_reset = 0;
    }
    n = ancle_decoder_decode_at(s->dec, idx, pkt->data, pkt->size, !!(pkt->flags & AV_PKT_FLAG_CORRUPT),
                                s->buf, MAX_GAP, s->layers, &status);
    if (n < 0) {
        av_log(avctx, AV_LOG_ERROR, "ANCLE decoding failed\n");
        return AVERROR_EXTERNAL;
    }
    s->next_index = idx + 1;
    if (status == 1)
        av_log(avctx, AV_LOG_WARNING, "Concealed lost or damaged audio before frame %"PRId64"\n", idx);
    if (!n) {
        *got_frame = 0;
        return pkt->size;
    }

    frame->nb_samples = n;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    memcpy(frame->data[0], s->buf, (size_t)n * s->channels * sizeof(float));
    if (pts != AV_NOPTS_VALUE) {
        /* A frame's output starts at its own pts; concealed frames come before it. */
        int64_t start = pts - (n > ANCLE_FRAME_SIZE ? n - ANCLE_FRAME_SIZE : 0);
        frame->pts = avctx->pkt_timebase.num ? av_rescale_q(start, sr_tb, avctx->pkt_timebase) : start;
    }
    frame->duration = avctx->pkt_timebase.num ? av_rescale_q(n, sr_tb, avctx->pkt_timebase) : n;
    *got_frame = 1;
    return pkt->size;
}

static void libancle_flush(AVCodecContext *avctx)
{
    LibAncleDecContext *s = avctx->priv_data;
    s->need_reset = 1;
}

static av_cold int libancle_decode_close(AVCodecContext *avctx)
{
    LibAncleDecContext *s = avctx->priv_data;
    ancle_decoder_destroy(s->dec);
    s->dec = NULL;
    av_freep(&s->buf);
    return 0;
}

#define OFFSET(x) offsetof(LibAncleDecContext, x)
#define FLAGS AV_OPT_FLAG_AUDIO_PARAM | AV_OPT_FLAG_DECODING_PARAM
static const AVOption libancle_dec_options[] = {
    { "layers", "Layers to decode (0 = all, 1 = base layer only)", OFFSET(layers), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 3, FLAGS },
    { "model",  "Token model file (.anlm); default: search the usual places, then the built-in model",
      OFFSET(model), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, FLAGS },
    { NULL },
};

static const AVClass libancle_dec_class = {
    .class_name = "libancle decoder",
    .item_name  = av_default_item_name,
    .option     = libancle_dec_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_libancle_decoder = {
    .p.name         = "libancle",
    CODEC_LONG_NAME("libancle ANCLE (Advanced Neural Compression Lossy Encoder)"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_ANCLE,
    .priv_data_size = sizeof(LibAncleDecContext),
    .init           = libancle_decode_init,
    .close          = libancle_decode_close,
    FF_CODEC_DECODE_CB(libancle_decode),
    .flush          = libancle_flush,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_FLT),
    .p.priv_class   = &libancle_dec_class,
    .p.wrapper_name = "libancle",
};
