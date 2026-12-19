/*
 * Build configuration shared by the vendored libopus / libogg / opusfile.
 *
 * Replaces the header that upstream's ./configure would generate, so that a
 * plain `make` is enough on every Linux machine.
 */
#ifndef VENDORED_CONFIG_H
#define VENDORED_CONFIG_H

#define OPUS_BUILD 1
#define PACKAGE_VERSION "1.6.1"

/* C99 features, available in every compiler we support. */
#define VAR_ARRAYS 1
#define HAVE_LRINT 1
#define HAVE_LRINTF 1
#define HAVE_STDINT_H 1
#define OP_HAVE_LRINTF 1

/*
 * x86-64: SSE/SSE2 are part of the baseline ABI. SSE4.1 and AVX2/FMA kernels
 * are compiled separately and selected at run time from CPUID.
 */
#if defined(__x86_64__)
#define OPUS_HAVE_RTCD 1
#define CPU_INFO_BY_C 1
#define OPUS_X86_MAY_HAVE_SSE 1
#define OPUS_X86_PRESUME_SSE 1
#define OPUS_X86_MAY_HAVE_SSE2 1
#define OPUS_X86_PRESUME_SSE2 1
#define OPUS_X86_MAY_HAVE_SSE4_1 1
#define OPUS_X86_MAY_HAVE_AVX2 1
#if defined(__SSE4_1__)
#define OPUS_X86_PRESUME_SSE4_1 1
#endif
#if defined(__AVX2__) && defined(__FMA__)
#define OPUS_X86_PRESUME_AVX2 1
#endif
#endif

#endif
