/*
 * ANCLE audio encoding via libancle (vmf1 repository, ancle/)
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
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"

typedef struct LibAncleEncContext {
    const AVClass *class;
    ancle_encoder *enc;
    AVFrame *frame;
    uint8_t *buf;
    size_t buf_size;
    int eof;
    int64_t first_pts;      ///< pts of the first input sample, in 1/sample_rate
    int have_pts;
    uint64_t total;         ///< samples per channel pushed

    int mode, entropy, layers, keyint, complexity, short_blocks, mid_side;
    float quality, lowpass, denoise;
    char *model;
} LibAncleEncContext;

static av_cold int libancle_encode_init(AVCodecContext *avctx)
{
    LibAncleEncContext *s = avctx->priv_data;
    ancle_encoder_config cfg;
    char err[256] = "";
    size_t hsize;
    int ret;

    ancle_encoder_config_default(&cfg);
    cfg.sample_rate = avctx->sample_rate;
    cfg.channels    = avctx->ch_layout.nb_channels;
    if (avctx->ch_layout.order == AV_CHANNEL_ORDER_NATIVE &&
        av_popcount64(avctx->ch_layout.u.mask) == cfg.channels && avctx->ch_layout.u.mask < (1ULL << 32))
        cfg.channel_mask = (uint32_t)avctx->ch_layout.u.mask;

    /* Rate control: -q:a gives VBR, -b:a gives ABR (or CBR with -mode cbr), otherwise VBR. */
    if (s->mode >= 0)
        cfg.bitrate_mode = s->mode;
    else if (avctx->flags & AV_CODEC_FLAG_QSCALE)
        cfg.bitrate_mode = ANCLE_VBR;
    else if (avctx->bit_rate > 0)
        cfg.bitrate_mode = ANCLE_ABR;
    else
        cfg.bitrate_mode = ANCLE_VBR;
    if (avctx->flags & AV_CODEC_FLAG_QSCALE)
        cfg.quality = av_clipf(avctx->global_quality / (float)FF_QP2LAMBDA, 0.f, 10.f);
    else if (s->quality >= 0)
        cfg.quality = s->quality;
    if (avctx->bit_rate > 0)
        cfg.bitrate = (uint32_t)FFMIN(avctx->bit_rate, UINT32_MAX);
    if (cfg.bitrate_mode != ANCLE_VBR && !cfg.bitrate) {
        av_log(avctx, AV_LOG_ERROR, "ABR and CBR need a bit rate (-b:a)\n");
        return AVERROR(EINVAL);
    }
    if (s->entropy >= 0)    cfg.entropy_mode      = s->entropy;
    if (s->layers > 0)      cfg.layers            = s->layers;
    if (s->keyint > 0)      cfg.keyframe_interval = s->keyint;
    if (s->complexity >= 0) cfg.complexity        = s->complexity;
    if (s->lowpass > 0)     cfg.lowpass_hz        = s->lowpass;
    cfg.denoise = s->denoise;
    if (s->short_blocks >= 0) cfg.allow_short_blocks = s->short_blocks;
    if (s->mid_side >= 0)     cfg.allow_mid_side     = s->mid_side;
    if (s->model && *s->model) cfg.model_path      = s->model;

    s->enc = ancle_encoder_create(&cfg, err, sizeof(err));
    if (!s->enc) {
        av_log(avctx, AV_LOG_ERROR, "%s\n", err);
        return AVERROR(EINVAL);
    }

    hsize = ancle_encoder_header(s->enc, NULL, 0);
    if (!hsize || hsize > 65535)
        return AVERROR_EXTERNAL;
    avctx->extradata = av_mallocz(hsize + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!avctx->extradata)
        return AVERROR(ENOMEM);
    avctx->extradata_size = ancle_encoder_header(s->enc, avctx->extradata, hsize);

    avctx->frame_size      = ANCLE_FRAME_SIZE;
    avctx->initial_padding = AV_RL16(avctx->extradata + 18); /* pre_skip */
    if (cfg.bitrate_mode != ANCLE_VBR)
        avctx->bit_rate = cfg.bitrate;

    s->buf_size = 1 << 16;
    s->buf = av_malloc(s->buf_size);
    s->frame = av_frame_alloc();
    if (!s->buf || !s->frame)
        return AVERROR(ENOMEM);
    (void)ret;
    return 0;
}

static int libancle_receive_packet(AVCodecContext *avctx, AVPacket *pkt)
{
    LibAncleEncContext *s = avctx->priv_data;
    AVRational sr_tb = { 1, avctx->sample_rate };

    for (;;) {
        int64_t idx = 0;
        int key = 0, ret;
        size_t n = ancle_encoder_pop(s->enc, s->buf, s->buf_size, &idx, &key);

        if (n > s->buf_size) {
            uint8_t *b = av_realloc(s->buf, n);
            if (!b)
                return AVERROR(ENOMEM);
            s->buf = b;
            s->buf_size = n;
            continue;
        }
        if (n) {
            int64_t pts = s->first_pts + idx * ANCLE_FRAME_SIZE - avctx->initial_padding;
            int duration = ANCLE_FRAME_SIZE;
            int last = s->buf[0] & 2;

            if (last && n >= 3)
                duration = FFMAX(ANCLE_FRAME_SIZE - AV_RL16(s->buf + 1), 0);
            if ((ret = ff_get_encode_buffer(avctx, pkt, n, 0)) < 0)
                return ret;
            memcpy(pkt->data, s->buf, n);
            pkt->pts = pkt->dts = av_rescale_q(pts, sr_tb, avctx->time_base);
            pkt->duration = av_rescale_q(duration, sr_tb, avctx->time_base);
            if (key)
                pkt->flags |= AV_PKT_FLAG_KEY;
            if (last) {
                /* The header now carries the total length: hand it to the muxer. */
                size_t hsize = ancle_encoder_header(s->enc, NULL, 0);
                uint8_t *side = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, hsize);
                if (!side)
                    return AVERROR(ENOMEM);
                ancle_encoder_header(s->enc, side, hsize);
            }
            return 0;
        }
        if (s->eof)
            return AVERROR_EOF;

        ret = ff_encode_get_frame(avctx, s->frame);
        if (ret == AVERROR_EOF) {
            ancle_encoder_set_total_samples(s->enc, s->total);
            if (ancle_encoder_flush(s->enc) < 0)
                return AVERROR_EXTERNAL;
            s->eof = 1;
            continue;
        }
        if (ret < 0)
            return ret;
        if (!s->have_pts) {
            s->first_pts = s->frame->pts != AV_NOPTS_VALUE ?
                           av_rescale_q(s->frame->pts, avctx->time_base, sr_tb) : 0;
            s->have_pts = 1;
        }
        ret = ancle_encoder_push(s->enc, (const float *)s->frame->data[0], s->frame->nb_samples);
        s->total += s->frame->nb_samples;
        av_frame_unref(s->frame);
        if (ret < 0)
            return AVERROR_EXTERNAL;
    }
}

static av_cold int libancle_encode_close(AVCodecContext *avctx)
{
    LibAncleEncContext *s = avctx->priv_data;
    ancle_encoder_destroy(s->enc);
    s->enc = NULL;
    av_freep(&s->buf);
    av_frame_free(&s->frame);
    return 0;
}

#define OFFSET(x) offsetof(LibAncleEncContext, x)
#define FLAGS AV_OPT_FLAG_AUDIO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption libancle_enc_options[] = {
    { "mode", "Rate control (default: VBR, or ABR when -b:a is given)", OFFSET(mode), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 2, FLAGS, .unit = "mode" },
        { "vbr", "Constant quality", 0, AV_OPT_TYPE_CONST, { .i64 = ANCLE_VBR }, 0, 0, FLAGS, .unit = "mode" },
        { "abr", "Average bit rate", 0, AV_OPT_TYPE_CONST, { .i64 = ANCLE_ABR }, 0, 0, FLAGS, .unit = "mode" },
        { "cbr", "Constant bit rate", 0, AV_OPT_TYPE_CONST, { .i64 = ANCLE_CBR }, 0, 0, FLAGS, .unit = "mode" },
    { "quality", "VBR quality 0..10 (-q:a also sets it)", OFFSET(quality), AV_OPT_TYPE_FLOAT, { .dbl = -1 }, -1, 10, FLAGS },
    { "entropy", "Entropy coding", OFFSET(entropy), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 2, FLAGS, .unit = "entropy" },
        { "acm", "Adaptive context model", 0, AV_OPT_TYPE_CONST, { .i64 = ANCLE_ENTROPY_ACM }, 0, 0, FLAGS, .unit = "entropy" },
        { "lm",  "ANCLE-LM token model only", 0, AV_OPT_TYPE_CONST, { .i64 = ANCLE_ENTROPY_LM }, 0, 0, FLAGS, .unit = "entropy" },
        { "mix", "Both, mixed (default)", 0, AV_OPT_TYPE_CONST, { .i64 = ANCLE_ENTROPY_MIX }, 0, 0, FLAGS, .unit = "entropy" },
    { "layers", "Base layer plus up to two enhancement layers (1..3)", OFFSET(layers), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 3, FLAGS },
    { "keyint", "Frames between keyframes (seek points)", OFFSET(keyint), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 65535, FLAGS },
    { "complexity", "Encoder effort 0..10", OFFSET(complexity), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 10, FLAGS },
    { "lowpass", "Low-pass frequency in Hz (0 = automatic)", OFFSET(lowpass), AV_OPT_TYPE_FLOAT, { .dbl = 0 }, 0, 192000, FLAGS },
    { "short_blocks", "Allow short blocks for transients", OFFSET(short_blocks), AV_OPT_TYPE_BOOL, { .i64 = -1 }, -1, 1, FLAGS },
    { "mid_side", "Allow mid/side stereo", OFFSET(mid_side), AV_OPT_TYPE_BOOL, { .i64 = -1 }, -1, 1, FLAGS },
    { "denoise", "Noise reduction strength 1..10 before coding (0 = off). Smaller files from noisy recordings; it changes the sound", OFFSET(denoise), AV_OPT_TYPE_FLOAT, { .dbl = 0 }, 0, 10, FLAGS },
    { "model", "Token model file (.anlm); default: the built-in model", OFFSET(model), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, FLAGS },
    { NULL },
};

static const AVClass libancle_enc_class = {
    .class_name = "libancle encoder",
    .item_name  = av_default_item_name,
    .option     = libancle_enc_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const FFCodecDefault libancle_defaults[] = {
    { "b", "0" },
    { NULL },
};

const FFCodec ff_libancle_encoder = {
    .p.name         = "libancle",
    CODEC_LONG_NAME("libancle ANCLE (Advanced Neural Compression Lossy Encoder)"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_ANCLE,
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_DELAY | AV_CODEC_CAP_SMALL_LAST_FRAME,
    .caps_internal  = FF_CODEC_CAP_NOT_INIT_THREADSAFE | FF_CODEC_CAP_INIT_CLEANUP,
    .priv_data_size = sizeof(LibAncleEncContext),
    .init           = libancle_encode_init,
    FF_CODEC_RECEIVE_PACKET_CB(libancle_receive_packet),
    .close          = libancle_encode_close,
    .defaults       = libancle_defaults,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_FLT),
    .p.priv_class   = &libancle_enc_class,
    .p.wrapper_name = "libancle",
};
