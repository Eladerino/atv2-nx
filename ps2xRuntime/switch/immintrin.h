// ATV2 SPIKE-ONLY shim: several ps2xRuntime translation units include
// <immintrin.h> unconditionally (the project headers route through
// USE_SSE2NEON, these .cpp files do not). On aarch64 the sse2neon header is
// the drop-in replacement, and it is already on the include path.
#pragma once
#include "sse2neon.h"

// MSVC-compat defines: a few ps2xRuntime sources use these unguarded
// (upstream builds them with MSVC). GCC equivalents, spike-only.
#ifndef __forceinline
#define __forceinline inline __attribute__((always_inline))
#endif
#ifndef __declspec
#define __declspec(spec) __attribute__((spec))
#endif
#ifndef __rdtsc
#define __rdtsc _rdtsc
#endif
#ifndef __vectorcall
#define __vectorcall
#endif
