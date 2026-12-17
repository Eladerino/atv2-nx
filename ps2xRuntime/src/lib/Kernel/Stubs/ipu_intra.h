#pragma once
// deko12: stateless IPU intra (IDEC) texture decoder. See ipu_intra.cpp.
#include <cstddef>
#include <cstdint>
bool decodeIpuIntraRgb16(const uint8_t *src, size_t srcSize, uint32_t width, uint32_t height,
                         uint8_t *dst, uint8_t *flagOut = nullptr);
