/* ANLE — Advanced Next Lossless Encoder. Public C API.
 *
 * A stream is a 51-byte header followed by independent blocks. Each block holds `frames` frames
 * (normally the header's block_size; the last block can be shorter) and decodes on its own, so
 * every block is a seek point. Samples are interleaved int32, sign-extended from `bits` bits.
 *
 * Level 0 is lossless. Levels 1..9 are nearly lossless: low bits that sit under the masking
 * threshold may be rounded, and the file is never more than 6.35 % smaller than lossless.
 */
#ifndef ANLE_C_H
#define ANLE_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(ANLE_BUILD_SHARED)
#define ANLE_API __declspec(dllexport)
#elif defined(__GNUC__)
#define ANLE_API __attribute__((visibility("default")))
#else
#define ANLE_API
#endif

#define ANLE_VERSION_STRING "1.1.0"
#define ANLE_HEADER_SIZE 51
#define ANLE_MAX_CHANNELS 8

typedef struct anle_stream_info {
    uint32_t sample_rate;
    int channels;
    int bits;               /* 4..32 */
    uint32_t channel_mask;  /* WAVE_FORMAT_EXTENSIBLE mask, 0 = default */
    uint64_t total_frames;  /* 0 = unknown */
    uint32_t block_size;
    int level;              /* 0 lossless, 1..9 nearly lossless */
    int exact;              /* 1: decoded PCM is bit-identical to the source */
    uint8_t pcm_hash[16];   /* SHA-256 prefix of the decoded PCM (int32 LE samples), 0 = unknown */
} anle_stream_info;

typedef struct anle_encoder_config {
    uint32_t sample_rate;
    int channels;
    int bits;
    uint32_t channel_mask;
    int level;              /* 0 lossless (default), 1..9 nearly lossless */
    uint32_t block_size;    /* default 8192 */
    int effort;             /* 0..9, default 5 */
} anle_encoder_config;

typedef struct anle_encoder anle_encoder;
typedef struct anle_decoder anle_decoder;

ANLE_API const char* anle_version(void);

/* Parses a stream header. Returns 0 on success, -1 on error (message in err). */
ANLE_API int anle_parse_header(const uint8_t* header, size_t size, anle_stream_info* info, char* err, size_t errlen);

/* ---- decoder */
ANLE_API anle_decoder* anle_decoder_create(const uint8_t* header, size_t size, char* err, size_t errlen);
ANLE_API void anle_decoder_destroy(anle_decoder* d);
ANLE_API int anle_decoder_info(const anle_decoder* d, anle_stream_info* info);
/* Decodes one block of `frames` frames into out (frames * channels int32). Returns 0, or -1 if
 * the block is corrupt (out is then filled with silence). */
ANLE_API int anle_decode_block(anle_decoder* d, const uint8_t* data, size_t size, int frames, int32_t* out);

/* ---- encoder */
ANLE_API void anle_encoder_config_default(anle_encoder_config* cfg);
ANLE_API anle_encoder* anle_encoder_create(const anle_encoder_config* cfg, char* err, size_t errlen);
ANLE_API void anle_encoder_destroy(anle_encoder* e);
/* Writes the stream header (51 bytes) into buf. Before the first block it describes an open
 * stream (total 0, no hash); after encoding it carries the total, the PCM hash and whether the
 * output is exact, for writing back into the file. Returns the header size. */
ANLE_API size_t anle_encoder_header(anle_encoder* e, uint8_t* buf, size_t cap);
/* Encodes one block of `frames` frames (1..block_size) from interleaved int32 pcm. In nearly
 * lossless mode pcm is rounded in place to what the decoder will output. Returns a pointer to
 * the block payload (valid until the next call) and its size in *size, or NULL on error. */
ANLE_API const uint8_t* anle_encode_block(anle_encoder* e, int32_t* pcm, int frames, size_t* size);
/* Fraction of the lossless size saved so far (0 for lossless). */
ANLE_API double anle_encoder_saved_fraction(const anle_encoder* e);


/* ---- tags and cover art (title, artist, album, ... and pictures) */
typedef struct anle_tag {
    int kind;                 /* 1 = text tag, 2 = picture */
    const char* key;          /* text: lower-case key, e.g. "title", "artist", "album" */
    const char* value;        /* text: UTF-8 value */
    int picture_type;         /* picture: ID3v2/FLAC type, 3 = front cover */
    const char* mime;         /* picture: e.g. "image/jpeg" */
    const char* description;  /* picture */
    const uint8_t* data;      /* picture bytes */
    size_t size;
} anle_tag;
typedef void (*anle_tag_callback)(void* user, const anle_tag* tag);
/* Reads the tags of a .anne file without decoding it: calls fn once for every tag and picture
 * (the pointers are valid during the call only). Returns how many there were (0 = none), or -1
 * if the file cannot be read. */
ANLE_API int anle_read_tags(const char* path, anle_tag_callback fn, void* user);

#ifdef __cplusplus
}
#endif
#endif
