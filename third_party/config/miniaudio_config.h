/*
 * The one place that configures miniaudio. Both the implementation and every
 * user of the header must see the same options, or struct layouts differ.
 */
#ifndef MINIAUDIO_CONFIG_H
#define MINIAUDIO_CONFIG_H

#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_PULSEAUDIO /* also covers PipeWire via pipewire-pulse */
#define MA_ENABLE_ALSA
#define MA_ENABLE_JACK
#define MA_ENABLE_NULL
#define MA_NO_DECODING /* dr_libs is used directly */
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER

#include "miniaudio.h"

#endif
