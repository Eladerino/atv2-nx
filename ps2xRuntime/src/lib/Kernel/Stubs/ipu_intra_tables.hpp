#pragma once
// deko12: VLC/scan tables for the stateless IPU intra texture decoder,
// extracted from the CTTR/PS2 sibling IPU (runtime/src/ipu/tables.hpp),
// needed tables only. Licence notices retained verbatim below.
//
// --- Sibling tree licence (MIT) ---
// MIT License
//
// Copyright (c) 2026 Samir Nuri
// Copyright (c) 2026 exoteric33
// Copyright (c) 2026 Nyxborn and Elad
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//
// --- runtime/src/ipu/NOTICE (Play! BSD-2-Clause) ---
// The VLC tables in tables.hpp were adapted from Play!, a PlayStation 2
// emulator, which carries the following notice.
//
// Copyright (c) 2006-2026, Jean-Philip Desjardins 
// All rights reserved. 
//
// Redistribution and use in source and binary forms, with or without 
// modification, are permitted provided that the following conditions are met: 
//
//  * Redistributions of source code must retain the above copyright notice, 
//    this list of conditions and the following disclaimer. 
//  * Redistributions in binary form must reproduce the above copyright 
//    notice, this list of conditions and the following disclaimer in the 
//    documentation and/or other materials provided with the distribution. 
//
// THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND ANY 
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED 
// WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE 
// DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE FOR ANY 
// DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES 
// (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR 
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER 
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT 
// LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY 
// OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH 
// DAMAGE.

#include <cstdint>

namespace atv2_ipu_tables {

struct Vlc {
    std::uint16_t code;
    std::uint8_t length;
    std::uint32_t value;
};

struct Dct {
    std::uint16_t code;
    std::uint8_t length;
    std::uint8_t run;
    std::int16_t level;
};

inline constexpr std::uint8_t kEscape = 255;

constexpr Vlc kMbTypeI[] = {
    {0x1, 1, 0x10001}, {0x1, 2, 0x20011},
};

constexpr Vlc kDcSizeLuma[] = {
    {0x0, 2, 0x1}, {0x1, 2, 0x2}, {0x4, 3, 0x0}, {0x5, 3, 0x3}, {0x6, 3, 0x4}, {0xE, 4, 0x5}, {0x1E, 5, 0x6},
    {0x3E, 6, 0x7}, {0x7E, 7, 0x8}, {0xFE, 8, 0x9}, {0x1FE, 9, 0xA}, {0x1FF, 9, 0xB},
};

constexpr Vlc kDcSizeChroma[] = {
    {0x0, 2, 0x0}, {0x1, 2, 0x1}, {0x2, 2, 0x2}, {0x6, 3, 0x3}, {0xE, 4, 0x4}, {0x1E, 5, 0x5}, {0x3E, 6, 0x6},
    {0x7E, 7, 0x7}, {0xFE, 8, 0x8}, {0x1FE, 9, 0x9}, {0x3FE, 10, 0xA}, {0x3FF, 10, 0xB},
};

constexpr Dct kDctTable0[] = {
    {0x3, 2, 0, 1}, {0x3, 3, 1, 1}, {0x4, 4, 0, 2}, {0x5, 4, 2, 1}, {0x5, 5, 0, 3}, {0x7, 5, 3, 1}, {0x6, 5, 4, 1},
    {0x6, 6, 1, 2}, {0x7, 6, 5, 1}, {0x5, 6, 6, 1}, {0x4, 6, 7, 1}, {0x1, 6, 255, 0}, {0x6, 7, 0, 4},
    {0x4, 7, 2, 2}, {0x7, 7, 8, 1}, {0x5, 7, 9, 1}, {0x26, 8, 0, 5}, {0x21, 8, 0, 6}, {0x25, 8, 1, 3},
    {0x24, 8, 3, 2}, {0x27, 8, 10, 1}, {0x23, 8, 11, 1}, {0x22, 8, 12, 1}, {0x20, 8, 13, 1}, {0xA, 10, 0, 7},
    {0xC, 10, 1, 4}, {0xB, 10, 2, 3}, {0xF, 10, 4, 2}, {0x9, 10, 5, 2}, {0xE, 10, 14, 1}, {0xD, 10, 15, 1},
    {0x8, 10, 16, 1}, {0x1D, 12, 0, 8}, {0x18, 12, 0, 9}, {0x13, 12, 0, 10}, {0x10, 12, 0, 11}, {0x1B, 12, 1, 5},
    {0x14, 12, 2, 4}, {0x1C, 12, 3, 3}, {0x12, 12, 4, 3}, {0x1E, 12, 6, 2}, {0x15, 12, 7, 2}, {0x11, 12, 8, 2},
    {0x1F, 12, 17, 1}, {0x1A, 12, 18, 1}, {0x19, 12, 19, 1}, {0x17, 12, 20, 1}, {0x16, 12, 21, 1},
    {0x1A, 13, 0, 12}, {0x19, 13, 0, 13}, {0x18, 13, 0, 14}, {0x17, 13, 0, 15}, {0x16, 13, 1, 6}, {0x15, 13, 1, 7},
    {0x14, 13, 2, 5}, {0x13, 13, 3, 4}, {0x12, 13, 5, 3}, {0x11, 13, 9, 2}, {0x10, 13, 10, 2}, {0x1F, 13, 22, 1},
    {0x1E, 13, 23, 1}, {0x1D, 13, 24, 1}, {0x1C, 13, 25, 1}, {0x1B, 13, 26, 1}, {0x1F, 14, 0, 16},
    {0x1E, 14, 0, 17}, {0x1D, 14, 0, 18}, {0x1C, 14, 0, 19}, {0x1B, 14, 0, 20}, {0x1A, 14, 0, 21},
    {0x19, 14, 0, 22}, {0x18, 14, 0, 23}, {0x17, 14, 0, 24}, {0x16, 14, 0, 25}, {0x15, 14, 0, 26},
    {0x14, 14, 0, 27}, {0x13, 14, 0, 28}, {0x12, 14, 0, 29}, {0x11, 14, 0, 30}, {0x10, 14, 0, 31},
    {0x18, 15, 0, 32}, {0x17, 15, 0, 33}, {0x16, 15, 0, 34}, {0x15, 15, 0, 35}, {0x14, 15, 0, 36},
    {0x13, 15, 0, 37}, {0x12, 15, 0, 38}, {0x11, 15, 0, 39}, {0x10, 15, 0, 40}, {0x1F, 15, 1, 8}, {0x1E, 15, 1, 9},
    {0x1D, 15, 1, 10}, {0x1C, 15, 1, 11}, {0x1B, 15, 1, 12}, {0x1A, 15, 1, 13}, {0x19, 15, 1, 14},
    {0x13, 16, 1, 15}, {0x12, 16, 1, 16}, {0x11, 16, 1, 17}, {0x10, 16, 1, 18}, {0x14, 16, 6, 3}, {0x1A, 16, 11, 2},
    {0x19, 16, 12, 2}, {0x18, 16, 13, 2}, {0x17, 16, 14, 2}, {0x16, 16, 15, 2}, {0x15, 16, 16, 2},
    {0x1F, 16, 27, 1}, {0x1E, 16, 28, 1}, {0x1D, 16, 29, 1}, {0x1C, 16, 30, 1}, {0x1B, 16, 31, 1},
};

constexpr Dct kDctTable1[] = {
    {0x2, 2, 0, 1}, {0x2, 3, 1, 1}, {0x6, 3, 0, 2}, {0x7, 4, 0, 3}, {0x5, 5, 2, 1}, {0x7, 5, 3, 1}, {0x6, 5, 1, 2},
    {0x1C, 5, 0, 4}, {0x1D, 5, 0, 5}, {0x6, 6, 4, 1}, {0x7, 6, 5, 1}, {0x5, 6, 0, 6}, {0x4, 6, 0, 7},
    {0x1, 6, 255, 0}, {0x79, 7, 1, 3}, {0x7A, 7, 10, 1}, {0x7, 7, 2, 2}, {0x5, 7, 8, 1}, {0x78, 7, 9, 1},
    {0x6, 7, 6, 1}, {0x4, 7, 7, 1}, {0x7B, 7, 0, 8}, {0x7C, 7, 0, 9}, {0x26, 8, 3, 2}, {0x21, 8, 11, 1},
    {0x25, 8, 12, 1}, {0x24, 8, 13, 1}, {0x27, 8, 1, 4}, {0xFC, 8, 2, 3}, {0xFD, 8, 4, 2}, {0xFA, 8, 0, 12},
    {0xFB, 8, 0, 13}, {0xFE, 8, 0, 14}, {0xFF, 8, 0, 15}, {0x23, 8, 0, 10}, {0x22, 8, 0, 11}, {0x20, 8, 1, 5},
    {0x4, 9, 5, 2}, {0x5, 9, 14, 1}, {0x7, 9, 15, 1}, {0xD, 10, 16, 1}, {0xC, 10, 2, 4}, {0x1C, 12, 3, 3},
    {0x12, 12, 4, 3}, {0x1E, 12, 6, 2}, {0x15, 12, 7, 2}, {0x11, 12, 8, 2}, {0x1F, 12, 17, 1}, {0x1A, 12, 18, 1},
    {0x19, 12, 19, 1}, {0x17, 12, 20, 1}, {0x16, 12, 21, 1}, {0x16, 13, 1, 6}, {0x15, 13, 1, 7}, {0x14, 13, 2, 5},
    {0x13, 13, 3, 4}, {0x12, 13, 5, 3}, {0x11, 13, 9, 2}, {0x10, 13, 10, 2}, {0x1F, 13, 22, 1}, {0x1E, 13, 23, 1},
    {0x1D, 13, 24, 1}, {0x1C, 13, 25, 1}, {0x1B, 13, 26, 1}, {0x1F, 14, 0, 16}, {0x1E, 14, 0, 17},
    {0x1D, 14, 0, 18}, {0x1C, 14, 0, 19}, {0x1B, 14, 0, 20}, {0x1A, 14, 0, 21}, {0x19, 14, 0, 22},
    {0x18, 14, 0, 23}, {0x17, 14, 0, 24}, {0x16, 14, 0, 25}, {0x15, 14, 0, 26}, {0x14, 14, 0, 27},
    {0x13, 14, 0, 28}, {0x12, 14, 0, 29}, {0x11, 14, 0, 30}, {0x10, 14, 0, 31}, {0x18, 15, 0, 32},
    {0x17, 15, 0, 33}, {0x16, 15, 0, 34}, {0x15, 15, 0, 35}, {0x14, 15, 0, 36}, {0x13, 15, 0, 37},
    {0x12, 15, 0, 38}, {0x11, 15, 0, 39}, {0x10, 15, 0, 40}, {0x1F, 15, 1, 8}, {0x1E, 15, 1, 9}, {0x1D, 15, 1, 10},
    {0x1C, 15, 1, 11}, {0x1B, 15, 1, 12}, {0x1A, 15, 1, 13}, {0x19, 15, 1, 14}, {0x13, 16, 1, 15},
    {0x12, 16, 1, 16}, {0x11, 16, 1, 17}, {0x10, 16, 1, 18}, {0x14, 16, 6, 3}, {0x1A, 16, 11, 2}, {0x19, 16, 12, 2},
    {0x18, 16, 13, 2}, {0x17, 16, 14, 2}, {0x16, 16, 15, 2}, {0x15, 16, 16, 2}, {0x1F, 16, 27, 1},
    {0x1E, 16, 28, 1}, {0x1D, 16, 29, 1}, {0x1C, 16, 30, 1}, {0x1B, 16, 31, 1},
};

constexpr std::uint8_t kZigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

constexpr std::uint8_t kAlternate[64] = {
    0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49,
    41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
    51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45,
    53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63,
};

} // namespace atv2_ipu_tables
