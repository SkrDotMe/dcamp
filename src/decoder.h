/* Uniform pull interface over the vendored decoders. Output is always
 * interleaved stereo float at the native sample rate of the file. */
#ifndef DECODER_H
#define DECODER_H

#include "common.h"

typedef enum { FMT_NONE, FMT_MP3, FMT_FLAC, FMT_WAV, FMT_OPUS, FMT_VORBIS } audio_format;

typedef struct {
    audio_format format;
    uint32_t rate;
    uint32_t channels;
    uint32_t kbps;   /* average, 0 if unknown */
    uint64_t frames; /* 0 if unknown */
} audio_info;

typedef struct decoder decoder;

const char *format_name(audio_format f);
/* Cheap test on the file name, used for directory listings. */
bool format_is_audio_name(const char *name);
/* Identifies a file by content; the extension only breaks ties. */
audio_format format_sniff(const char *path);

/* On failure returns NULL and points *err at a static message. */
decoder *decoder_open(const char *path, const char **err);
void decoder_close(decoder *d);
const audio_info *decoder_info(const decoder *d);
/* Returns the number of frames written, 0 at the end of the stream. */
size_t decoder_read(decoder *d, float *stereo, size_t frames);
bool decoder_seek(decoder *d, uint64_t frame);

#endif
