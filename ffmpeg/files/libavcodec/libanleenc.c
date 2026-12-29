/*
 * ANLE audio encoding via libanle (vmf1 repository, anle/)
 *
 * Level 0 is lossless. Levels 1..9 are nearly lossless: low bits under the masking threshold may
 * be rounded, and the output is never more than 6.35 % smaller than lossless.
 * A packet is a u32le frame count followed by one ANLE block.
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

#include <anle/anle.h>

#include "libavutil/channel_layout.h"
#include "libavutil/common.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"

typedef struct LibAnleEncContext {
    const AVClass *class;
    anle_encoder *enc;
    int32_t *buf;
    int channels, bits, shift;
    int flushed;
    int64_t next_pts;
    int level, block_size, effort, bits_opt;
} LibAnleEncContext;

static av_cold int libanle_encode_init(AVCodecContext *avctx)
{
    LibAnleEncContext *s = avctx->priv_data;
    anle_encoder_config cfg;
    char err[256] = "";

    anle_encoder_config_default(&cfg);
    s->channels = avctx->ch_layout.nb_channels;
    if (avctx->sample_fmt == AV_SAMPLE_FMT_S16) {
        s->bits = 16;
    } else {
        int raw = avctx->bits_per_raw_sample;
        s->bits = raw > 16 && raw < 32 ? raw : 32;
    }
    if (s->bits_opt) {
        int full = avctx->sample_fmt == AV_SAMPLE_FMT_S16 ? 16 : 32;
        if (s->bits_opt > full) {
            av_log(avctx, AV_LOG_ERROR, "-anle_bits %d is more than the input's %d bits\n", s->bits_opt, full);
            return AVERROR(EINVAL);
        }
        s->bits = s->bits_opt;
    }
    s->shift = (avctx->sample_fmt == AV_SAMPLE_FMT_S16 ? 16 : 32) - s->bits;
    if (s->bits == 32 && !avctx->bits_per_raw_sample && !s->bits_opt)
        av_log(avctx, AV_LOG_INFO, "Storing 32-bit samples. For audio decoded from a lossy format "
               "(AAC, MP3, Opus), -sample_fmt s16 gives a much smaller file.\n");

    cfg.sample_rate = avctx->sample_rate;
    cfg.channels    = s->channels;
    cfg.bits        = s->bits;
    if (avctx->ch_layout.order == AV_CHANNEL_ORDER_NATIVE &&
        av_popcount64(avctx->ch_layout.u.mask) == s->channels && avctx->ch_layout.u.mask < (1ULL << 32))
        cfg.channel_mask = (uint32_t)avctx->ch_layout.u.mask;
    cfg.level      = s->level;
    cfg.block_size = s->block_size;
    cfg.effort     = avctx->compression_level >= 0 && avctx->compression_level <= 9 ?
                     avctx->compression_level : s->effort;

    s->enc = anle_encoder_create(&cfg, err, sizeof(err));
    if (!s->enc) {
        av_log(avctx, AV_LOG_ERROR, "%s\n", err);
        return AVERROR(EINVAL);
    }
    avctx->extradata = av_mallocz(ANLE_HEADER_SIZE + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!avctx->extradata)
        return AVERROR(ENOMEM);
    avctx->extradata_size      = anle_encoder_header(s->enc, avctx->extradata, ANLE_HEADER_SIZE);
    avctx->frame_size          = s->block_size;
    avctx->bits_per_raw_sample = s->bits;

    s->buf = av_malloc_array((size_t)s->block_size * s->channels, sizeof(int32_t));
    if (!s->buf)
        return AVERROR(ENOMEM);
    return 0;
}

static int libanle_encode_frame(AVCodecContext *avctx, AVPacket *pkt, const AVFrame *frame, int *got_packet)
{
    LibAnleEncContext *s = avctx->priv_data;
    const uint8_t *data;
    size_t n, size;
    int ret;

    if (!frame) {
        uint8_t *side;
        /* After the last block: an empty packet carries the final header (total length,
         * PCM hash, exactness) for the muxer to write back. */
        if (s->flushed)
            return 0;
        s->flushed = 1;
        side = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, ANLE_HEADER_SIZE);
        if (!side)
            return AVERROR(ENOMEM);
        anle_encoder_header(s->enc, side, ANLE_HEADER_SIZE);
        pkt->pts = pkt->dts = s->next_pts;
        *got_packet = 1;
        return 0;
    }

    n = (size_t)frame->nb_samples * s->channels;
    if (avctx->sample_fmt == AV_SAMPLE_FMT_S16) {
        const int16_t *src = (const int16_t *)frame->data[0];
        for (size_t i = 0; i < n; i++)
            s->buf[i] = src[i];
    } else {
        const int32_t *src = (const int32_t *)frame->data[0];
        uint32_t low = (1u << s->shift) - 1, seen = 0;
        for (size_t i = 0; i < n; i++) {
            seen |= (uint32_t)src[i] & low;
            s->buf[i] = src[i] >> s->shift;
        }
        if (seen) {
            av_log(avctx, AV_LOG_ERROR, "The input has more than %d bits per sample; set -anle_bits 32 "
                   "(or leave bits_per_raw_sample unset) to keep them\n", s->bits);
            return AVERROR_INVALIDDATA;
        }
    }

    data = anle_encode_block(s->enc, s->buf, frame->nb_samples, &size);
    if (!data)
        return AVERROR_EXTERNAL;
    if ((ret = ff_get_encode_buffer(avctx, pkt, size + 4, 0)) < 0)
        return ret;
    AV_WL32(pkt->data, frame->nb_samples);
    memcpy(pkt->data + 4, data, size);
    pkt->pts = pkt->dts = frame->pts;
    pkt->duration = frame->nb_samples;
    if (frame->pts != AV_NOPTS_VALUE)
        s->next_pts = frame->pts + frame->nb_samples;
    *got_packet = 1;
    return 0;
}

static av_cold int libanle_encode_close(AVCodecContext *avctx)
{
    LibAnleEncContext *s = avctx->priv_data;
    if (s->enc && s->level)
        av_log(avctx, AV_LOG_VERBOSE, "ANLE level %d saved %.2f%% against lossless\n",
               s->level, 100.0 * anle_encoder_saved_fraction(s->enc));
    anle_encoder_destroy(s->enc);
    s->enc = NULL;
    av_freep(&s->buf);
    return 0;
}

#define OFFSET(x) offsetof(LibAnleEncContext, x)
#define FLAGS AV_OPT_FLAG_AUDIO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption libanle_enc_options[] = {
    { "anle_level", "0 = lossless; 1..9 = nearly lossless (saves at most 6.35% against lossless)",
      OFFSET(level), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 9, FLAGS },
    { "anle_block", "Frames per block (each block is a seek point)", OFFSET(block_size), AV_OPT_TYPE_INT, { .i64 = 8192 }, 16, 1 << 20, FLAGS },
    { "anle_effort", "LPC order search effort 0..9 (-compression_level also sets it)", OFFSET(effort), AV_OPT_TYPE_INT, { .i64 = 5 }, 0, 9, FLAGS },
    { "anle_bits", "Bits per sample to store (default: from the source)", OFFSET(bits_opt), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 32, FLAGS },
    { NULL },
};

static const AVClass libanle_enc_class = {
    .class_name = "libanle encoder",
    .item_name  = av_default_item_name,
    .option     = libanle_enc_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const FFCodecDefault libanle_defaults[] = {
    { "compression_level", "-1" },
    { NULL },
};

const FFCodec ff_libanle_encoder = {
    .p.name         = "libanle",
    CODEC_LONG_NAME("libanle ANLE (Advanced Next Lossless Encoder)"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_ANLE,
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_DELAY | AV_CODEC_CAP_SMALL_LAST_FRAME |
                      AV_CODEC_CAP_ENCODER_REORDERED_OPAQUE,
    .caps_internal  = FF_CODEC_CAP_NOT_INIT_THREADSAFE | FF_CODEC_CAP_INIT_CLEANUP,
    .priv_data_size = sizeof(LibAnleEncContext),
    .init           = libanle_encode_init,
    FF_CODEC_ENCODE_CB(libanle_encode_frame),
    .close          = libanle_encode_close,
    .defaults       = libanle_defaults,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_S32),
    .p.priv_class   = &libanle_enc_class,
    .p.wrapper_name = "libanle",
};
