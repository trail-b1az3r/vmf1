/*
 * ANLE audio decoding via libanle (vmf1 repository, anle/)
 *
 * A packet is a u32le frame count followed by one ANLE block; every block decodes on its own.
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
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"

typedef struct LibAnleDecContext {
    anle_decoder *dec;
    int32_t *buf;
    int channels, bits, shift;
    uint32_t block_size;
} LibAnleDecContext;

static av_cold int libanle_decode_init(AVCodecContext *avctx)
{
    LibAnleDecContext *s = avctx->priv_data;
    anle_stream_info info;
    char err[256] = "";

    if (!avctx->extradata_size) {
        av_log(avctx, AV_LOG_ERROR, "ANLE needs its stream header as extradata\n");
        return AVERROR_INVALIDDATA;
    }
    s->dec = anle_decoder_create(avctx->extradata, avctx->extradata_size, err, sizeof(err));
    if (!s->dec) {
        av_log(avctx, AV_LOG_ERROR, "%s\n", err);
        return AVERROR_INVALIDDATA;
    }
    anle_decoder_info(s->dec, &info);
    s->channels   = info.channels;
    s->bits       = info.bits;
    s->block_size = info.block_size;

    av_channel_layout_uninit(&avctx->ch_layout);
    if (info.channel_mask && av_popcount(info.channel_mask) == info.channels)
        av_channel_layout_from_mask(&avctx->ch_layout, info.channel_mask);
    else
        av_channel_layout_default(&avctx->ch_layout, info.channels);
    avctx->sample_rate         = info.sample_rate;
    avctx->sample_fmt          = info.bits <= 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
    avctx->bits_per_raw_sample = info.bits;
    s->shift = (info.bits <= 16 ? 16 : 32) - info.bits;

    s->buf = av_malloc_array((size_t)s->block_size * s->channels, sizeof(int32_t));
    if (!s->buf)
        return AVERROR(ENOMEM);
    return 0;
}

static int libanle_decode(AVCodecContext *avctx, AVFrame *frame, int *got_frame, AVPacket *pkt)
{
    LibAnleDecContext *s = avctx->priv_data;
    uint32_t frames;
    size_t n;
    int ret;

    if (pkt->size < 4)
        return AVERROR_INVALIDDATA;
    frames = AV_RL32(pkt->data);
    if (!frames || frames > s->block_size) {
        av_log(avctx, AV_LOG_ERROR, "Invalid ANLE block length %u\n", frames);
        return AVERROR_INVALIDDATA;
    }
    if (anle_decode_block(s->dec, pkt->data + 4, pkt->size - 4, frames, s->buf) < 0) {
        av_log(avctx, AV_LOG_WARNING, "Damaged ANLE block of %u frames, muted\n", frames);
        if (avctx->err_recognition & AV_EF_EXPLODE)
            return AVERROR_INVALIDDATA;
    }

    frame->nb_samples = frames;
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    n = (size_t)frames * s->channels;
    if (avctx->sample_fmt == AV_SAMPLE_FMT_S16) {
        int16_t *d = (int16_t *)frame->data[0];
        for (size_t i = 0; i < n; i++)
            d[i] = (int16_t)((uint32_t)s->buf[i] << s->shift);
    } else {
        int32_t *d = (int32_t *)frame->data[0];
        for (size_t i = 0; i < n; i++)
            d[i] = (int32_t)((uint32_t)s->buf[i] << s->shift);
    }
    *got_frame = 1;
    return pkt->size;
}

static av_cold int libanle_decode_close(AVCodecContext *avctx)
{
    LibAnleDecContext *s = avctx->priv_data;
    anle_decoder_destroy(s->dec);
    s->dec = NULL;
    av_freep(&s->buf);
    return 0;
}

const FFCodec ff_libanle_decoder = {
    .p.name         = "libanle",
    CODEC_LONG_NAME("libanle ANLE (Advanced Next Lossless Encoder)"),
    .p.type         = AVMEDIA_TYPE_AUDIO,
    .p.id           = AV_CODEC_ID_ANLE,
    .priv_data_size = sizeof(LibAnleDecContext),
    .init           = libanle_decode_init,
    .close          = libanle_decode_close,
    FF_CODEC_DECODE_CB(libanle_decode),
    .p.capabilities = AV_CODEC_CAP_DR1,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
    CODEC_SAMPLEFMTS(AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_S32),
    .p.wrapper_name = "libanle",
};
