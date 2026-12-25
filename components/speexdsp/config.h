/* How SpeexDSP is built here. Only the floating point version has the automatic gain control. */
#pragma once

#include <math.h>

#define FLOATING_POINT
#define USE_KISS_FFT
#define VAR_ARRAYS
#define EXPORT

/* The chip has a single-precision FPU. A plain sqrt() is computed in software, as double. */
#define sqrt  sqrtf
#define exp   expf
#define log   logf
#define pow   powf
#define cos   cosf
#define sin   sinf
#define floor floorf
#define atan  atanf
#define fabs  fabsf

/* Dozens of small arrays, which malloc() would take out of the internal RAM that DMA needs. */
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define OVERRIDE_SPEEX_ALLOC
static inline void *speex_alloc(int size) { return heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM); }
#endif
