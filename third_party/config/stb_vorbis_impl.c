#define STB_VORBIS_NO_PUSHDATA_API
#include "../stb/stb_vorbis.c"

/* Keeps stb_vorbis from looking for the end of a stream that has none. */
void stb_vorbis_set_endless(stb_vorbis *f);
void stb_vorbis_set_endless(stb_vorbis *f) { f->total_samples = SAMPLE_unknown; }
