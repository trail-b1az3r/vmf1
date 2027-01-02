/* ANCLE — Advanced Neural Compression Lossy Encoder. Public C API.
 *
 * A stream is a header (codec configuration) followed by packets, one per 1024-sample frame.
 * Packets carry a base layer and up to two enhancement layers. Decoders need the header,
 * then packets in order; after a seek, start from a keyframe packet.
 */
#ifndef ANCLE_H
#define ANCLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(ANCLE_BUILD_SHARED)
#define ANCLE_API __declspec(dllexport)
#elif defined(__GNUC__)
#define ANCLE_API __attribute__((visibility("default")))
#else
#define ANCLE_API
#endif

#define ANCLE_FRAME_SIZE 1024
#define ANCLE_VERSION_STRING "1.1.1"

enum { ANCLE_VBR = 0, ANCLE_ABR = 1, ANCLE_CBR = 2 };
enum { ANCLE_ENTROPY_ACM = 0, ANCLE_ENTROPY_LM = 1, ANCLE_ENTROPY_MIX = 2 };

typedef struct ancle_encoder_config {
    uint32_t sample_rate;
    int channels;
    uint32_t channel_mask; /* WAVE_FORMAT_EXTENSIBLE mask, 0 = default for the channel count */
    int bitrate_mode;      /* ANCLE_VBR / ANCLE_ABR / ANCLE_CBR */
    float quality;         /* VBR: 0..10 */
    uint32_t bitrate;      /* ABR / CBR: bits per second */
    int entropy_mode;      /* ANCLE_ENTROPY_* */
    const char* model_path;/* NULL = built-in model */
    int layers;            /* 1..3 (base + enhancement layers) */
    int keyframe_interval; /* frames between keyframes (seek points) */
    int complexity;        /* 0..10 */
    float lowpass_hz;      /* 0 = automatic */
    int allow_short_blocks;
    int allow_mid_side;
    float denoise;         /* noise reduction before coding: 0 = off (default), 1..10 = stronger */
    int studio;            /* 1.1.1: ANCLS (studio) error bound, see ancle encode --help; 0 = off */
    float studio_from_hz;  /* where the bound starts (default 20600) */
    float studio_err;      /* relative RMS error allowed up to 24 kHz (default 0.0101) */
    float studio_err_high; /* above 24 kHz (default 0.081) */
} ancle_encoder_config;

typedef struct ancle_stream_info {
    uint32_t sample_rate;
    int channels;
    uint32_t channel_mask;
    int pre_skip;
    uint64_t total_samples;
    int entropy_mode;
    int layers;
    int keyframe_interval;
    int bitrate_mode;
    uint32_t nominal_bitrate;
    char model_id[64];
} ancle_stream_info;

typedef struct ancle_encoder ancle_encoder;
typedef struct ancle_decoder ancle_decoder;
typedef struct ancle_extractor ancle_extractor;

ANCLE_API const char* ancle_version(void);
ANCLE_API void ancle_encoder_config_default(ancle_encoder_config* cfg);

/* ---- encoder */
ANCLE_API ancle_encoder* ancle_encoder_create(const ancle_encoder_config* cfg, char* err, size_t errlen);
ANCLE_API void ancle_encoder_destroy(ancle_encoder* e);
/* Copies the stream header into buf; returns its size (or the required size if cap is too small). */
ANCLE_API size_t ancle_encoder_header(ancle_encoder* e, uint8_t* buf, size_t cap);
ANCLE_API void ancle_encoder_set_total_samples(ancle_encoder* e, uint64_t total);
/* Push interleaved float samples in [-1, 1]. Returns 0 on success. */
ANCLE_API int ancle_encoder_push(ancle_encoder* e, const float* pcm, size_t frames);
ANCLE_API int ancle_encoder_flush(ancle_encoder* e);
/* Pop the next packet: returns its size (0 = none ready; > cap = buffer too small, nothing popped). */
ANCLE_API size_t ancle_encoder_pop(ancle_encoder* e, uint8_t* buf, size_t cap, int64_t* frame_index, int* keyframe);

/* ---- decoder */
ANCLE_API ancle_decoder* ancle_decoder_create(const uint8_t* header, size_t size, const char* model_path,
                                              char* err, size_t errlen);
ANCLE_API void ancle_decoder_destroy(ancle_decoder* d);
ANCLE_API int ancle_decoder_info(const ancle_decoder* d, ancle_stream_info* info);
/* Decode one packet into interleaved floats. out must hold 1024 * channels floats.
 * Returns samples per channel written (0 is valid, e.g. during pre-skip), or -1 on error.
 * status (optional): 0 ok, 1 concealed (corrupt packet), 2 skipped until next keyframe. */
ANCLE_API int ancle_decoder_decode(ancle_decoder* d, const uint8_t* pkt, size_t size, float* out, int max_layers,
                                   int* status);
/* Like ancle_decoder_decode, for packets that carry their frame index (k for the packet at
 * pts k*1024 - pre_skip). Frames missing before `frame_index` are concealed, so out must hold
 * (max_gap + 1) * 1024 * channels floats; at most `max_gap` missing frames are filled in.
 * corrupt != 0 marks a packet whose container checksum failed: it is concealed. Returns samples per
 * channel written, or -1 on error. */
ANCLE_API int ancle_decoder_decode_at(ancle_decoder* d, int64_t frame_index, const uint8_t* pkt, size_t size,
                                      int corrupt, float* out, int max_gap, int max_layers, int* status);
/* Call before feeding a keyframe after a seek; `discard` samples of valid output are dropped. */
ANCLE_API void ancle_decoder_seek_reset(ancle_decoder* d, int64_t keyframe_index, int64_t discard);

/* ---- .ancl files */
ANCLE_API int ancle_encode_wav_file(const char* in_wav, const char* out_ancl, const ancle_encoder_config* cfg,
                                    char* err, size_t errlen);
ANCLE_API int ancle_decode_file_to_wav(const char* in_ancl, const char* out_wav, int max_layers, int wav_bits,
                                       char* err, size_t errlen);
/* The same with a choice of hardware: threads = number of CPU threads (0: all; 1: the one-thread
 * decoder), gpu = Vulkan device index for the inverse MDCT (-1: the first GPU, -2: no GPU). The
 * CPU paths give exactly the samples of ancle_decode_file_to_wav; the GPU differs by at most
 * about 1e-5 (float rounding). If the GPU cannot be used, the CPU is used instead. */
ANCLE_API int ancle_decode_file_to_wav_ex(const char* in_ancl, const char* out_wav, int max_layers, int wav_bits,
                                          int threads, int gpu, char* err, size_t errlen);
/* Name of the CPU kernel used for the token model ("generic", "avx2", "avxvnni" or "avx512"). */
ANCLE_API const char* ancle_cpu_kernel(void);
/* Text list of the Vulkan GPUs found (one per line), or why there are none. Returns the length. */
ANCLE_API size_t ancle_list_gpus(char* buf, size_t cap);

/* ---- training-data extraction (coefficient tokens with their causal context features) */
ANCLE_API ancle_extractor* ancle_extractor_create(uint32_t sample_rate, int channels, float quality);
ANCLE_API void ancle_extractor_push(ancle_extractor* x, const float* pcm, size_t frames);
ANCLE_API void ancle_extractor_flush(ancle_extractor* x);
ANCLE_API size_t ancle_extractor_count(const ancle_extractor* x);
/* feat: count*12 bytes, acm: count int32, sym: count uint8. Clears the internal buffer. */
ANCLE_API void ancle_extractor_take(ancle_extractor* x, uint8_t* feat, int32_t* acm, uint8_t* sym);
ANCLE_API void ancle_extractor_destroy(ancle_extractor* x);

/* Token model helpers (for training tools): predicts the 16-entry frequency table for a feature vector. */
ANCLE_API int ancle_model_predict(const char* model_path, const uint8_t* feat, size_t count, uint16_t* freq_out);


/* ---- tags and cover art (title, artist, album, ... and pictures) */
typedef struct ancle_tag {
    int kind;                 /* 1 = text tag, 2 = picture */
    const char* key;          /* text: lower-case key, e.g. "title", "artist", "album" */
    const char* value;        /* text: UTF-8 value */
    int picture_type;         /* picture: ID3v2/FLAC type, 3 = front cover */
    const char* mime;         /* picture: e.g. "image/jpeg" */
    const char* description;  /* picture */
    const uint8_t* data;      /* picture bytes */
    size_t size;
} ancle_tag;
typedef void (*ancle_tag_callback)(void* user, const ancle_tag* tag);
/* Reads the tags of a .ancl file without decoding it: calls fn once for every tag and picture
 * (the pointers are valid during the call only). Returns how many there were (0 = none), or -1
 * if the file cannot be read. */
ANCLE_API int ancle_read_tags(const char* path, ancle_tag_callback fn, void* user);
/* Copies the tags and cover art of any file FFmpeg reads (FLAC, M4A, MP3, MP4, ...) into an
 * existing .ancl file, replacing its tags; needs ffprobe. Returns how many were copied, or -1. */
ANCLE_API int ancle_copy_tags(const char* ancl_path, const char* source_path, char* err, size_t errlen);

#ifdef __cplusplus
}
#endif
#endif
