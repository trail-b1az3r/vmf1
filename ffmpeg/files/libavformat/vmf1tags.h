/*
 * Tags and cover art in .ancl and .anne files (shared by their demuxers and muxers)
 *
 * One chunk sits between the seek index and the trailer:
 *   "AnMd" (.ancl) or "ANMD" (.anne)  u32 size  u32 crc32(payload)  payload
 *   payload = u8 version (1), u32 count, item * count
 *   item    = u8 kind; kind 1: u16 key_len key u32 value_len value (UTF-8)
 *                      kind 2: u8 picture_type u16 mime_len mime u16 desc_len desc u32 len data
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

#ifndef AVFORMAT_VMF1TAGS_H
#define AVFORMAT_VMF1TAGS_H

#include <string.h>

#include "libavutil/avstring.h"
#include "libavutil/crc.h"
#include "libavutil/dict.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"

static inline uint32_t vmf1tags_crc(const uint8_t *buf, size_t len)
{
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), UINT32_MAX, buf, len) ^ UINT32_MAX;
}

static inline enum AVCodecID vmf1tags_image_codec(const char *mime)
{
    if (!strcmp(mime, "image/png"))  return AV_CODEC_ID_PNG;
    if (!strcmp(mime, "image/webp")) return AV_CODEC_ID_WEBP;
    if (!strcmp(mime, "image/gif"))  return AV_CODEC_ID_GIF;
    if (!strcmp(mime, "image/bmp"))  return AV_CODEC_ID_BMP;
    return AV_CODEC_ID_MJPEG;
}

static inline const char *vmf1tags_image_mime(enum AVCodecID id)
{
    switch (id) {
    case AV_CODEC_ID_PNG:  return "image/png";
    case AV_CODEC_ID_WEBP: return "image/webp";
    case AV_CODEC_ID_GIF:  return "image/gif";
    case AV_CODEC_ID_BMP:  return "image/bmp";
    case AV_CODEC_ID_MJPEG: return "image/jpeg";
    default:               return NULL;
    }
}

/* Reads the chunk at pos (up to end) into s->metadata and attached-picture streams. */
static inline int vmf1tags_read(AVFormatContext *s, int64_t pos, int64_t end, const char *tag)
{
    AVIOContext *pb = s->pb;
    uint8_t head[12], *buf;
    uint32_t size, count;
    size_t i = 5;
    int64_t save = avio_tell(pb);
    int ret = 0;

    if (end - pos < 12 || avio_seek(pb, pos, SEEK_SET) < 0 || avio_read(pb, head, 12) != 12 || memcmp(head, tag, 4))
        goto done;
    size = AV_RL32(head + 4);
    if (size < 5 || size > end - pos - 12)
        goto done;
    buf = av_malloc(size);
    if (!buf) {
        ret = AVERROR(ENOMEM);
        goto done;
    }
    if (avio_read(pb, buf, size) != size || vmf1tags_crc(buf, size) != AV_RL32(head + 8) || buf[0] != 1) {
        av_log(s, AV_LOG_WARNING, "Damaged tags chunk, ignoring it\n");
        av_free(buf);
        goto done;
    }
    count = AV_RL32(buf + 1);
#define NEED(n) if (size - i < (n)) break
    for (uint32_t c = 0; c < count; c++) {
        int kind;
        NEED(1);
        kind = buf[i++];
        if (kind == 1) {
            uint32_t kl, vl;
            char *k, *v;
            NEED(2);
            kl = AV_RL16(buf + i); i += 2;
            NEED(kl + 4);
            k = av_strndup((const char *)buf + i, kl); i += kl;
            vl = AV_RL32(buf + i); i += 4;
            if (size - i < vl) { av_free(k); break; }
            v = av_strndup((const char *)buf + i, vl); i += vl;
            if (k && v && *k)
                av_dict_set(&s->metadata, k, v, AV_DICT_DONT_STRDUP_KEY | AV_DICT_DONT_STRDUP_VAL);
            else {
                av_free(k);
                av_free(v);
            }
        } else if (kind == 2) {
            uint32_t ml, dl, len;
            char mime[64] = "", *desc;
            AVBufferRef *pic;
            AVStream *st;
            NEED(3);
            i++; /* picture type */
            ml = AV_RL16(buf + i); i += 2;
            NEED(ml + 2);
            av_strlcpy(mime, (const char *)buf + i, FFMIN(ml + 1, sizeof(mime))); i += ml;
            dl = AV_RL16(buf + i); i += 2;
            NEED(dl + 4);
            desc = av_strndup((const char *)buf + i, dl); i += dl;
            len = AV_RL32(buf + i); i += 4;
            if (size - i < len || !len) { av_free(desc); break; }
            pic = av_buffer_alloc(len + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!pic) { av_free(desc); ret = AVERROR(ENOMEM); break; }
            memcpy(pic->data, buf + i, len);
            memset(pic->data + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            i += len;
            if ((ret = ff_add_attached_pic(s, NULL, NULL, &pic, len)) < 0) {
                av_buffer_unref(&pic);
                av_free(desc);
                break;
            }
            st = s->streams[s->nb_streams - 1];
            st->codecpar->codec_id = vmf1tags_image_codec(mime);
            av_dict_set(&st->metadata, "comment", "Cover (front)", 0);
            if (desc && *desc)
                av_dict_set(&st->metadata, "title", desc, 0);
            av_free(desc);
        } else {
            break;
        }
    }
#undef NEED
    av_free(buf);
done:
    avio_seek(pb, save, SEEK_SET);
    return ret;
}

typedef struct VMF1TagsPicture {
    uint8_t *data;
    int size;
    enum AVCodecID codec_id;
} VMF1TagsPicture;

static inline void vmf1tags_put_str16(AVIOContext *pb, const char *v)
{
    size_t n = v ? FFMIN(strlen(v), 65535) : 0;
    avio_wl16(pb, n);
    avio_write(pb, (const uint8_t *)v, n);
}

/* Writes the chunk for the file's tags (container, then audio stream, then the cover). */
static inline int vmf1tags_write(AVFormatContext *s, const char *tag, const AVDictionary *audio_md, const VMF1TagsPicture *pic)
{
    const AVDictionaryEntry *e = NULL;
    AVDictionary *all = NULL;
    AVIOContext *dyn;
    uint8_t *buf;
    int size, count = 0, ret;

    av_dict_copy(&all, s->metadata, 0);
    while ((e = av_dict_iterate(audio_md, e)))
        if (!av_dict_get(all, e->key, NULL, 0) && strcmp(e->key, "language") && strcmp(e->key, "handler_name") &&
            strcmp(e->key, "vendor_id"))
            av_dict_set(&all, e->key, e->value, 0);
    e = NULL;
    while ((e = av_dict_iterate(all, e)))
        count++;
    if (pic && pic->size && vmf1tags_image_mime(pic->codec_id))
        count++;
    if (!count) {
        av_dict_free(&all);
        return 0;
    }
    if ((ret = avio_open_dyn_buf(&dyn)) < 0) {
        av_dict_free(&all);
        return ret;
    }
    avio_w8(dyn, 1);
    avio_wl32(dyn, count);
    e = NULL;
    while ((e = av_dict_iterate(all, e))) {
        char *k = av_strdup(e->key);
        if (!k)
            break;
        for (char *p = k; *p; p++)
            *p = av_tolower(*p);
        avio_w8(dyn, 1);
        vmf1tags_put_str16(dyn, k);
        avio_wl32(dyn, strlen(e->value));
        avio_write(dyn, (const uint8_t *)e->value, strlen(e->value));
        av_free(k);
    }
    if (pic && pic->size && vmf1tags_image_mime(pic->codec_id)) {
        avio_w8(dyn, 2);
        avio_w8(dyn, 3);
        vmf1tags_put_str16(dyn, vmf1tags_image_mime(pic->codec_id));
        vmf1tags_put_str16(dyn, "");
        avio_wl32(dyn, pic->size);
        avio_write(dyn, pic->data, pic->size);
    }
    av_dict_free(&all);
    size = avio_close_dyn_buf(dyn, &buf);
    if (size < 0 || !buf)
        return AVERROR(ENOMEM);
    ffio_wfourcc(s->pb, tag);
    avio_wl32(s->pb, size);
    avio_wl32(s->pb, vmf1tags_crc(buf, size));
    avio_write(s->pb, buf, size);
    av_free(buf);
    return 0;
}

#endif /* AVFORMAT_VMF1TAGS_H */
