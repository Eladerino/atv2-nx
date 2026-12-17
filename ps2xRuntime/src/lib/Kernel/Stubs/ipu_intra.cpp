// deko12: stateless IPU intra (IDEC) texture decoder, used when the build
// has no FFmpeg (the Switch build). The intra core (VLC lookups, block and
// macroblock decode, sparse double IDCT) is extracted from the CTTR/PS2
// sibling IPU (runtime/src/ipu/ipu.cpp, MIT tree; VLC tables adapted from
// Play!, BSD-2-Clause -- both notices verbatim in ipu_intra_tables.hpp).
// What did NOT come across: the sibling CSC (its alpha/clamp differ), IDEC
// start-code termination (these streams are count-delimited), and all
// DMA/register/global plumbing. Colour conversion and the 512-byte
// macroblock layout are this runtime's own contract, copied from the
// FFmpeg path in IPU.cpp (decodeM2vToMacroblockRgb16): BT.601 studio
// swing, unclamped (Y-16)*149 luma, chroma replicated per 2x2 quad,
// A1B5G5R5 with alpha bit always 0 (black = 0x0000, TEXA transparent).
// Default MPEG-2 intra matrix and qsc=1 initial, exactly as the PC
// FFmpeg path decodes (guest SETIQ tables are ignored there too).
// Bounded reader: any overrun/bad VLC/run past 64 fails the whole decode;
// output is copied to dst only on full success, so failure leaves dst
// untouched.

#include "ipu_intra.h"
#include "ipu_intra_tables.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace atv2_ipu_intra_impl
{
    using namespace atv2_ipu_tables;

    struct Bad
    {
    };

    constexpr std::uint8_t kDefaultIntra[64] = {
        8,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
        22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
    };
    constexpr std::uint8_t kNonLinearScale[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18, 20, 22,
                                                  24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

    struct Entry
    {
        std::uint8_t length = 0;
        std::uint32_t value = 0;
    };
    struct Lookup
    {
        unsigned bits = 0;
        std::vector<Entry> entries;
    };
    struct DctEntry
    {
        std::uint8_t length = 0;
        std::uint8_t run = 0;
        std::int16_t level = 0;
    };
    struct DctLookup
    {
        unsigned bits = 0;
        std::vector<DctEntry> entries;
    };

    template <std::size_t N>
    Lookup build(const Vlc (&table)[N])
    {
        Lookup l;
        for (const Vlc &e : table)
            l.bits = std::max<unsigned>(l.bits, e.length);
        l.entries.resize(std::size_t{1} << l.bits);
        for (const Vlc &e : table)
        {
            const unsigned shift = l.bits - e.length;
            for (std::uint32_t i = 0; i < (1u << shift); ++i)
                l.entries[(static_cast<std::uint32_t>(e.code) << shift) | i] = {e.length, e.value};
        }
        return l;
    }
    template <std::size_t N>
    DctLookup build(const Dct (&table)[N])
    {
        DctLookup l;
        for (const Dct &e : table)
            l.bits = std::max<unsigned>(l.bits, e.length);
        l.entries.resize(std::size_t{1} << l.bits);
        for (const Dct &e : table)
        {
            const unsigned shift = l.bits - e.length;
            for (std::uint32_t i = 0; i < (1u << shift); ++i)
                l.entries[(static_cast<std::uint32_t>(e.code) << shift) | i] = {e.length, e.run, e.level};
        }
        return l;
    }

    struct Tables
    {
        Lookup mb_i = build(kMbTypeI), dc_luma = build(kDcSizeLuma), dc_chroma = build(kDcSizeChroma);
        DctLookup dct0 = build(kDctTable0), dct1 = build(kDctTable1);
        double cosines[8][8];
        double cosines_t[8][8];
        Tables()
        {
            for (int x = 0; x < 8; ++x)
                for (int u = 0; u < 8; ++u)
                {
                    cosines[x][u] = (u ? 0.5 : 0.5 / std::sqrt(2.0)) * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
                    cosines_t[u][x] = cosines[x][u];
                }
        }
    };
    const Tables &tables()
    {
        static const Tables t;
        return t;
    }

    // Bounded MSB-first bit reader over one caller buffer. No refill, no
    // DMA: running out is Bad, exactly like a bad code.
    struct Reader
    {
        const std::uint8_t *data;
        std::size_t size;
        std::size_t bit = 0;
        std::size_t avail() const { return size * 8 > bit ? size * 8 - bit : 0; }
        std::uint32_t bitsAt(std::size_t b, unsigned n) const
        {
            if (!n)
                return 0;
            std::uint64_t v = 0;
            const std::size_t byte = b >> 3;
            for (std::size_t i = 0; i < 8; ++i)
                v = (v << 8) | (byte + i < size ? data[byte + i] : 0u);
            return static_cast<std::uint32_t>((v << (b & 7u)) >> (64 - n));
        }
        std::uint32_t peek(unsigned n) const
        {
            if (avail() < n)
                throw Bad{};
            return bitsAt(bit, n);
        }
        std::uint32_t get(unsigned n)
        {
            const std::uint32_t v = peek(n);
            bit += n;
            return v;
        }
        std::uint32_t decode(const Lookup &l)
        {
            const std::size_t a = avail();
            const Entry &e = l.entries[bitsAt(bit, l.bits)];
            if (!e.length || e.length > a)
                throw Bad{};
            bit += e.length;
            return e.value;
        }
    };

    struct Decoder
    {
        Reader r;
        std::uint8_t flag;
        std::int16_t dc[3] = {};
        unsigned dcPrecision() const { return flag & 3u; }
        bool alternateScan() const { return flag & 16u; }
        bool intraVlcOne() const { return flag & 32u; }
        bool nonlinearQ() const { return flag & 64u; }
        bool mpeg1() const { return flag & 128u; }

        int readDcDiff(int channel)
        {
            const unsigned size = r.decode(channel ? tables().dc_chroma : tables().dc_luma) & 0xFFFFu;
            if (!size)
                return 0;
            const int v = static_cast<int>(r.get(size));
            return v < (1 << (size - 1)) ? v + 1 - (1 << size) : v;
        }

        void readCoefficient(const DctLookup &l, int &run, int &level)
        {
            const std::size_t a = r.avail();
            const DctEntry &e = l.entries[r.bitsAt(r.bit, l.bits)];
            if (!e.length || e.length > a)
                throw Bad{};
            r.bit += e.length;
            if (e.run == kEscape)
            {
                run = static_cast<int>(r.get(6));
                if (mpeg1())
                {
                    int v = static_cast<int>(r.get(8));
                    if (v == 0)
                        v = static_cast<int>(r.get(8));
                    else if (v == 128)
                        v = static_cast<int>(r.get(8)) - 256;
                    else if (v > 128)
                        v -= 256;
                    level = v;
                }
                else
                {
                    const int v = static_cast<int>(r.get(12));
                    level = v & 0x800 ? v - 0x1000 : v;
                }
                return;
            }
            run = e.run;
            level = r.get(1) ? -e.level : e.level;
        }

        void idct(const int *in, std::int16_t *out)
        {
            // Sibling sparse IDCT, same sums/order (zero terms left out).
            const Tables &t = tables();
            alignas(32) double rows[8][8];
            int live[8], liveRows = 0;
            for (int v = 0; v < 8; ++v)
            {
                const int *row = in + v * 8;
                int at[8], count = 0;
                for (int u = 0; u < 8; ++u)
                    if (row[u])
                        at[count++] = u;
                if (!count)
                    continue;
                live[liveRows++] = v;
                double acc[8] = {};
                for (int k = 0; k < count; ++k)
                {
                    const double w = row[at[k]];
                    const double *ct = t.cosines_t[at[k]];
                    for (int x = 0; x < 8; ++x)
                        acc[x] += ct[x] * w;
                }
                for (int x = 0; x < 8; ++x)
                    rows[v][x] = acc[x];
            }
            for (int y = 0; y < 8; ++y)
            {
                double acc[8] = {};
                for (int k = 0; k < liveRows; ++k)
                {
                    const double cy = t.cosines[y][live[k]];
                    const double *rw = rows[live[k]];
                    for (int x = 0; x < 8; ++x)
                        acc[x] += cy * rw[x];
                }
                for (int x = 0; x < 8; ++x)
                    out[y * 8 + x] = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::floor(acc[x] + 0.5)), -256, 255));
            }
        }

        void decodeBlock(std::int16_t *out, int channel, std::uint32_t qsc)
        {
            int coef[64] = {};
            const DctLookup &table = intraVlcOne() ? tables().dct1 : tables().dct0;
            const bool tableOne = intraVlcOne();
            dc[channel] = static_cast<std::int16_t>(dc[channel] + readDcDiff(channel));
            coef[0] = dc[channel];
            int index = 1;
            for (;;)
            {
                if (tableOne ? r.peek(4) == 6u : r.peek(2) == 2u)
                {
                    r.get(tableOne ? 4 : 2);
                    break;
                }
                int run = 0, level = 0;
                readCoefficient(table, run, level);
                index += run;
                if (index >= 64)
                    throw Bad{};
                coef[index++] = level;
            }
            const std::uint8_t *scan = alternateScan() ? kAlternate : kZigzag;
            const int scale = mpeg1() || !nonlinearQ() ? static_cast<int>(qsc) * 2 : kNonLinearScale[qsc & 31u];
            int f[64] = {};
            int sum = 0;
            for (int k = 0; k < index; ++k)
            {
                const int v = coef[k];
                const int s = scan[k];
                int x;
                if (k == 0)
                {
                    x = v * (8 >> dcPrecision());
                }
                else
                {
                    if (!v)
                        continue;
                    const int sign = v > 0 ? 1 : -1;
                    x = (v * kDefaultIntra[s] * scale * 2) / 32;
                    if (mpeg1() && x && !(x & 1))
                        x -= sign;
                }
                x = std::clamp(x, -2048, 2047);
                f[s] = x;
                sum += x;
            }
            if (!mpeg1() && !(sum & 1))
                f[63] += f[63] & 1 ? -1 : 1;
            idct(f, out);
        }

        void decodeMacroblock(std::int16_t *raw, bool field, std::uint32_t qsc)
        {
            std::int16_t blocks[6][64] = {};
            for (int b = 0; b < 6; ++b)
                decodeBlock(blocks[b], b < 4 ? 0 : b - 3, qsc);
            for (int i = 0; i < 8; ++i)
            {
                const int top = field ? 2 * i : i, bottom = field ? 2 * i + 1 : i + 8;
                std::memcpy(raw + top * 16, blocks[0] + i * 8, 16);
                std::memcpy(raw + top * 16 + 8, blocks[1] + i * 8, 16);
                std::memcpy(raw + bottom * 16, blocks[2] + i * 8, 16);
                std::memcpy(raw + bottom * 16 + 8, blocks[3] + i * 8, 16);
            }
            std::memcpy(raw + 256, blocks[4], 128);
            std::memcpy(raw + 320, blocks[5], 128);
        }
    };

    int clampByte(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

    // This runtime's CSC (IPU.cpp FFmpeg path), per macroblock: unclamped
    // luma, alpha bit always 0. raw is 384 clamped 4:2:0 samples.
    void convertMacroblock(const std::uint8_t *raw, std::uint8_t *dst)
    {
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
            {
                const int lum = (static_cast<int>(raw[y * 16 + x]) - 16) * 149;
                const int cb = static_cast<int>(raw[256 + (y / 2) * 8 + x / 2]) - 128;
                const int cr = static_cast<int>(raw[320 + (y / 2) * 8 + x / 2]) - 128;
                const int r = clampByte((lum + 204 * cr + 64) >> 7);
                const int g = clampByte((lum - 104 * cr - 50 * cb + 64) >> 7);
                const int b = clampByte((lum + 258 * cb + 64) >> 7);
                const std::uint16_t px = static_cast<std::uint16_t>(((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3));
                std::memcpy(dst + (y * 16 + x) * 2, &px, sizeof(px));
            }
    }
} // namespace atv2_ipu_intra_impl

bool decodeIpuIntraRgb16(const uint8_t *src, size_t srcSize, uint32_t width, uint32_t height,
                         uint8_t *dst, uint8_t *flagOut)
{
    using namespace atv2_ipu_intra_impl;
    if (flagOut)
        *flagOut = 0xFFu;
    if (!src || !dst || !width || !height || (width & 15u) || (height & 15u) || srcSize < 2)
        return false;
    size_t offset = 0;
    if (srcSize >= 16 && std::memcmp(src, "ipum", 4) == 0)
    {
        const uint32_t w = src[8] | (src[9] << 8);
        const uint32_t h = src[10] | (src[11] << 8);
        if ((w && w != width) || (h && h != height))
            return false; // dst size is the caller's; do not guess
        offset = 16;
        if (srcSize < offset + 2)
            return false;
    }
    const uint8_t flag = src[offset];
    if (flagOut)
        *flagOut = flag;
    const uint32_t mbCount = (width / 16u) * (height / 16u);
    if (!mbCount || mbCount > 65536u)
        return false;
    std::vector<uint8_t> out(static_cast<size_t>(width) * height * 2u);
    Decoder d{{src + offset + 1, srcSize - offset - 1, 0}, flag, {}};
    d.dc[0] = d.dc[1] = d.dc[2] = static_cast<std::int16_t>(128 << d.dcPrecision());
    std::uint32_t qsc = 1;
    try
    {
        for (uint32_t mb = 0; mb < mbCount; ++mb)
        {
            if (mb)
                d.r.get(1); // MBAI, value unchecked (matches the rewriter)
            const std::uint32_t type = d.r.decode(tables().mb_i) & 0xFFFFu;
            const bool field = (flag & 4u) && d.r.get(1);
            if (type & 0x10u)
                qsc = d.r.get(5);
            std::int16_t raw[384];
            d.decodeMacroblock(raw, field, qsc);
            std::uint8_t raw8[384];
            for (int i = 0; i < 384; ++i)
                raw8[i] = static_cast<std::uint8_t>(std::clamp<int>(raw[i], 0, 255));
            convertMacroblock(raw8, out.data() + static_cast<size_t>(mb) * 512u);
        }
    }
    catch (const Bad &)
    {
        return false; // dst untouched
    }
    std::memcpy(dst, out.data(), out.size());
    return true;
}
