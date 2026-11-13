// lzx.h - fast XMem LZX decoder for the LEAD archive pages of Splinter Cell: Conviction.
//
// Replaces XMemDecompress for contexts created with default parameters (128 KB window). The input
// is the XMem frame sequence: each frame is either  FF <u16 BE out> <u16 BE in> <data>  or
// <u16 BE in> <data>  (32768 bytes out). The LZX state (trees, repeat offsets, current block)
// carries across frames; the bit reader restarts at each frame's data. Rules follow the lzxd crate
// (tools/lzx in the reconstruction repo), which matches the game's decoder on every page we have;
// tests/bench.cpp compares this decoder with the game's own XMemDecompress on all archive pages.
//
// Any input this decoder is not sure about makes Decode() return false, and the caller then runs
// the game's decoder instead. Nothing here allocates: the caller passes a State (about 12 KB).
#pragma once
#include <stdint.h>
#include <string.h>
#include <emmintrin.h>

namespace lzx {

// Line of the last bail-out (diagnostics only; racy across threads, which is fine for a hint).
static volatile int g_failLine = 0;
#ifdef LZX_STATS
struct Stats { uint64_t lit, match, slow, blocks[4], rawBytes, matchBytes, frames, longLen; };
static Stats g_stats;
#define LZX_STAT(x) (::lzx::g_stats.x)
#else
#define LZX_STAT(x) (void)0
#endif
#define LZX_FAIL() do { ::lzx::g_failLine = __LINE__; return false; } while (0)

enum {
    kSlots = 34,                     // 128 KB window
    kMainSyms = 256 + 8 * kSlots,    // 528
    kLenSyms = 249,
    kAlignSyms = 8,
    kPreSyms = 20,
    kMaxFrame = 32768,
    kMaxIn = 65535,                  // u16 compressed frame size
    kPad = 16,
};

static const uint8_t kFooterBits[kSlots] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
    8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15,
};
static const uint32_t kBasePos[kSlots] = {
    0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768,
    1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 98304,
};

// ---- bit reader: 16-bit little-endian words, most significant bit first ----------------------
struct Bits {
    uint32_t buf;        // next bits, left aligned
    int n;               // valid bits in buf
    const uint8_t* p;    // next word to load
    const uint8_t* start;
    const uint8_t* end;  // end of this frame's data

    void Init(const uint8_t* s, const uint8_t* e) { buf = 0; n = 0; p = s; start = s; end = e; }
    // After Refill() at least 16 bits are valid. The frame data is a private copy followed by
    // kPad zero bytes, so words past the end read as zero (like the lzxd peek); Overrun() tells
    // whether the stream really consumed them. A corrupt stream can keep reading (the block
    // headers read hundreds of code lengths before Overrun() is checked), so words past the
    // padding are not loaded at all: they read as zero too.
    inline void Refill() {
        if (n <= 16) {
            uint16_t w = 0;
            if (p <= end + (kPad - 2)) memcpy(&w, p, 2);
            p += 2;
            buf |= (uint32_t)w << (16 - n);
            n += 16;
        }
    }
    inline uint32_t Peek(int k) const { return buf >> (32 - k); }      // 1 <= k <= 16
    inline void Skip(int k) { buf <<= k; n -= k; }                      // k <= n
    inline uint32_t Read(int k) {                                       // 0 <= k <= 16
        if (k == 0) return 0;
        Refill();
        uint32_t v = buf >> (32 - k);
        buf <<= k; n -= k;
        return v;
    }
    // Every word the stream has started to read must lie inside the frame (lzxd needs 2 bytes
    // for each word it loads).
    inline bool Overrun() const {
        intptr_t loaded = (p - start) / 2;
        intptr_t consumedBits = loaded * 16 - n;
        intptr_t words = (consumedBits + 15) / 16;
        return words * 2 > (end - start);
    }
    // lzxd Bitstream::align(): drop the rest of the current word, or a whole word if the current
    // one is used up. Then switch to byte mode: p = first unread byte, no buffered bits.
    inline bool AlignToBytes() {
        int partial = n & 15;
        if (partial) Skip(partial);
        else {
            Refill();
            Skip(16);
        }
        if (Overrun()) return false;
        p -= (n / 16) * 2;
        buf = 0; n = 0;
        return true;
    }
};

// ---- canonical Huffman tables -------------------------------------------------------------------
// fast[] entry = (length << 11) | symbol for codes up to FB bits; 0 = longer code (slow path).
template <int FB, int N>
struct Huff {
    uint16_t fast[1 << FB];
    uint16_t sorted[N];
    uint32_t limit[17];   // (first code of length L + count) left aligned to 16 bits
    int32_t delta[17];    // sorted index of code c of length L = c + delta[L]
    bool empty;

    // Returns false for an over- or under-subscribed set of lengths (lzxd rejects those too).
    bool Build(const uint8_t* len, int n) {
        uint32_t count[17] = {0};
        for (int i = 0; i < n; i++) count[len[i]]++;
        count[0] = 0;
        uint32_t kraft = 0;
        for (int L = 1; L <= 16; L++) kraft += count[L] << (16 - L);
        if (kraft == 0) { empty = true; return true; }
        empty = false;
        if (kraft != 65536) return false;
        uint32_t offs[17], code = 0, idx = 0;
        for (int L = 1; L <= 16; L++) {
            offs[L] = idx;
            delta[L] = (int32_t)idx - (int32_t)code;
            code += count[L];
            limit[L] = code << (16 - L);
            idx += count[L];
            code <<= 1;
        }
        for (int i = 0; i < n; i++)
            if (len[i]) sorted[offs[len[i]]++] = (uint16_t)i;
        memset(fast, 0, sizeof(fast));
        // walk symbols in canonical order and fill the direct table
        uint32_t c = 0, k = 0;
        for (int L = 1; L <= FB; L++) {
            for (uint32_t j = 0; j < count[L]; j++, k++, c++) {
                uint16_t e = (uint16_t)((L << 11) | sorted[k]);
                uint32_t a = c << (FB - L), b = (c + 1) << (FB - L);
                for (uint32_t x = a; x < b; x++) fast[x] = e;
            }
            c <<= 1;
        }
        return true;
    }

    // Requires bits.n >= 16 (call Refill first). Returns the symbol.
    inline uint32_t Decode(Bits& b) const {
        uint32_t e = fast[b.buf >> (32 - FB)];
        if (e) {
            b.Skip((int)(e >> 11));
            return e & 0x7FF;
        }
        uint32_t p16 = b.buf >> 16;
        for (int L = FB + 1; L <= 16; L++) {
            if (p16 < limit[L]) {
                uint32_t c = p16 >> (16 - L);
                b.Skip(L);
                return sorted[(int32_t)c + delta[L]];
            }
        }
        return 0xFFFF;   // unreachable for a complete code
    }

    // Codes longer than FB bits; `bits` = the left-aligned bit buffer (>= 16 valid bits).
    // Returns the symbol and its length in *len (0xFFFF / 16 if no code matches).
    __declspec(noinline) uint32_t Slow(uint32_t bits, int* len) const {
        uint32_t p16 = bits >> 16;
        for (int L = FB + 1; L <= 16; L++) {
            if (p16 < limit[L]) {
                *len = L;
                return sorted[(int32_t)(p16 >> (16 - L)) + delta[L]];
            }
        }
        *len = 16;
        return 0xFFFF;
    }
};

struct State {
    Huff<12, kMainSyms> main;
    Huff<10, kLenSyms> length;
    Huff<7, kAlignSyms> align;
    Huff<8, kPreSyms> pre;
    uint8_t mainLen[kMainSyms];
    uint8_t lenLen[kLenSyms];
    uint8_t in[kMaxIn + kPad];       // current frame's data, zero padded
};

enum BlockType { kNone = 0, kVerbatim = 1, kAligned = 2, kUncompressed = 3 };

// lzxd CanonicalTree::update_range_with_pretree. Runs may spill past `last` (up to `size`).
static bool ReadLengths(State& s, Bits& b, uint8_t* lens, int first, int last, int size) {
    uint8_t pl[kPreSyms];
    for (int i = 0; i < kPreSyms; i++) pl[i] = (uint8_t)b.Read(4);
    if (!s.pre.Build(pl, kPreSyms) || s.pre.empty) LZX_FAIL();
    int i = first;
    while (i < last) {
        b.Refill();
        uint32_t code = s.pre.Decode(b);
        if (code <= 16) {
            lens[i] = (uint8_t)((17 + lens[i] - code) % 17);
            i++;
        } else if (code == 17) {
            int run = (int)b.Read(4) + 4;
            if (i + run > size) LZX_FAIL();
            memset(lens + i, 0, run); i += run;
        } else if (code == 18) {
            int run = (int)b.Read(5) + 20;
            if (i + run > size) LZX_FAIL();
            memset(lens + i, 0, run); i += run;
        } else if (code == 19) {
            int run = (int)b.Read(1) + 4;
            b.Refill();
            uint32_t c2 = s.pre.Decode(b);
            if (c2 > 16) LZX_FAIL();
            if (i + run > size) LZX_FAIL();
            uint8_t v = (uint8_t)((17 + lens[i] - c2) % 17);
            memset(lens + i, v, run); i += run;
        } else {
            LZX_FAIL();
        }
    }
    if (b.Overrun()) LZX_FAIL();
    return true;
}

static inline void CopyMatch(uint8_t* out, uint32_t off, uint32_t len, const uint8_t* wend) {
    const uint8_t* src = out - off;
    if (out + len + 16 <= wend) {
        if (off >= 16) {
            uint8_t* stop = out + len;
            do {
                _mm_storeu_si128((__m128i*)out, _mm_loadu_si128((const __m128i*)src));
                out += 16; src += 16;
            } while (out < stop);
            return;
        }
        if (off >= 8) {
            uint8_t* stop = out + len;
            do {
                _mm_storel_epi64((__m128i*)out, _mm_loadl_epi64((const __m128i*)src));
                out += 8; src += 8;
            } while (out < stop);
            return;
        }
        if (off == 1) { memset(out, *src, len); return; }
    }
    for (uint32_t i = 0; i < len; i++) out[i] = src[i];
}

// lzxd Lzxd::postprocess on one frame.
static void E8Translate(uint8_t* d, uint32_t len, uint32_t frameOffset, int32_t tsize) {
    if (frameOffset >= 0x40000000u || len <= 10) return;
    uint32_t i = 0;
    while (i < len) {
        const uint8_t* hit = (const uint8_t*)memchr(d + i, 0xE8, len - i);
        if (!hit) break;
        uint32_t pos = (uint32_t)(hit - d);
        if (len - pos <= 10) break;
        int32_t cur = (int32_t)(frameOffset + pos);
        int32_t absv;
        memcpy(&absv, d + pos + 1, 4);
        if (absv >= -cur && absv < tsize) {
            int32_t rel = absv > 0 ? absv - cur : absv + tsize;
            memcpy(d + pos + 1, &rel, 4);
        }
        i = pos + 5;
    }
}

struct Result {
    uint32_t written;
    bool e8;          // stream used E8 translation (output went through `scratch`)
};

// Decodes src into dst (capacity cap). `scratch` (cap bytes) is needed only for E8 streams; pass
// nullptr to make those fall back. Returns false if the decoder is not sure of the result.
static bool Decode(State& s, const uint8_t* src, size_t srcLen, uint8_t* dst, size_t cap,
                   uint8_t* scratch, Result* res) {
    memset(s.mainLen, 0, sizeof(s.mainLen));
    memset(s.lenLen, 0, sizeof(s.lenLen));
    uint32_t r0 = 1, r1 = 1, r2 = 1;
    int btype = kUncompressed;            // lzxd starts with an empty uncompressed block
    uint32_t bsize = 0, bremain = 0;
    uint32_t ur0 = 1, ur1 = 1, ur2 = 1;
    bool first = true, e8 = false;
    int32_t e8size = 0;
    uint8_t* win = dst;                   // where the LZX window lives
    uint8_t* const wbase = dst;
    const uint8_t* const wend0 = dst + cap;
    size_t cursor = 0, written = 0;
    uint32_t frameSizes[64];              // frame lengths, for the E8 pass (128 KB = 4 frames)
    int nframes = 0;
    Bits b;

    while (cursor < srcLen && written < cap) {
        size_t outLen, inLen;
        if (src[cursor] == 0xFF) {
            if (cursor + 5 > srcLen) LZX_FAIL();
            outLen = ((size_t)src[cursor + 1] << 8) | src[cursor + 2];
            inLen = ((size_t)src[cursor + 3] << 8) | src[cursor + 4];
            cursor += 5;
        } else {
            if (cursor + 2 > srcLen) LZX_FAIL();
            outLen = kMaxFrame;
            inLen = ((size_t)src[cursor] << 8) | src[cursor + 1];
            cursor += 2;
        }
        if (outLen == 0 || outLen > cap - written || outLen > kMaxFrame) LZX_FAIL();
        if (inLen > srcLen - cursor) LZX_FAIL();
        LZX_STAT(frames++);
        memcpy(s.in, src + cursor, inLen);
        memset(s.in + inLen, 0, kPad);
        b.Init(s.in, s.in + inLen);

        if (first) {
            first = false;
            e8 = b.Read(1) != 0;
            if (e8) {
                uint32_t hi = b.Read(16), lo = b.Read(16);
                e8size = (int32_t)((hi << 16) | lo);
                if (!scratch) LZX_FAIL();
                win = scratch;
            }
        }
        uint8_t* const wb = win;
        const uint8_t* const wend = win + cap;
        uint8_t* out = win + written;
        uint8_t* const fend = out + outLen;

        while (out < fend) {
            if (bremain == 0) {
                if (btype == kUncompressed && (bsize & 1)) {
                    // lzxd reads the pad byte in byte mode (n == 0 here: block data was raw)
                    if (b.n != 0) LZX_FAIL();
                    if (b.p < b.end) b.p++;
                }
                btype = (int)b.Read(3);
                uint32_t hi = b.Read(16), lo = b.Read(8);
                bsize = (hi << 8) | lo;
                if (bsize == 0) LZX_FAIL();
                LZX_STAT(blocks[btype & 3]++);
                if (btype == kAligned) {
                    uint8_t al[kAlignSyms];
                    for (int i = 0; i < kAlignSyms; i++) al[i] = (uint8_t)b.Read(3);
                    if (!s.align.Build(al, kAlignSyms) || s.align.empty) LZX_FAIL();
                }
                if (btype == kVerbatim || btype == kAligned) {
                    if (!ReadLengths(s, b, s.mainLen, 0, 256, kMainSyms)) LZX_FAIL();
                    if (!ReadLengths(s, b, s.mainLen, 256, kMainSyms, kMainSyms)) LZX_FAIL();
                    if (!ReadLengths(s, b, s.lenLen, 0, kLenSyms, kLenSyms)) LZX_FAIL();
                    if (!s.main.Build(s.mainLen, kMainSyms) || s.main.empty) LZX_FAIL();
                    if (!s.length.Build(s.lenLen, kLenSyms)) LZX_FAIL();
                } else if (btype == kUncompressed) {
                    if (!b.AlignToBytes()) LZX_FAIL();
                    if (b.p + 12 > b.end) LZX_FAIL();
                    memcpy(&ur0, b.p, 4); memcpy(&ur1, b.p + 4, 4); memcpy(&ur2, b.p + 8, 4);
                    b.p += 12;
                } else {
                    LZX_FAIL();
                }
                if (b.Overrun()) LZX_FAIL();
                bremain = bsize;
            }

            if (btype == kUncompressed) {
                r0 = ur0; r1 = ur1; r2 = ur2;
                size_t avail = (size_t)(b.end - b.p);
                size_t k = bremain;
                if (k > avail) k = avail;
                if (k > (size_t)(fend - out)) k = (size_t)(fend - out);
                if (k == 0) LZX_FAIL();
                memcpy(out, b.p, k);
                LZX_STAT(rawBytes += k);
                b.p += k; out += k; bremain -= (uint32_t)k;
                continue;
            }

            // verbatim / aligned block: decode until the block or the frame ends
            const bool aligned = btype == kAligned;
            uint32_t todo = (uint32_t)(fend - out);
            if (todo > bremain) todo = bremain;
            uint8_t* const stop = out + todo;
            // Hot loop: the bit reader lives in locals so the byte stores to `out` (which may
            // alias anything) do not force it back to memory.
            uint32_t bb = b.buf;
            int bn = b.n;
            const uint8_t* bp = b.p;
            // One symbol loads at most 4 words (code, length, footer, aligned bits), so while bp is
            // at most 8 bytes past the frame every load stays inside the kPad zero bytes. Past that
            // the stream has certainly overrun its frame (Overrun() would fail it anyway).
            const uint8_t* const bguard = b.end + (kPad - 8);
#define LZX_REFILL() do { if (bn <= 16) { uint16_t w_; memcpy(&w_, bp, 2); bp += 2; \
                              bb |= (uint32_t)w_ << (16 - bn); bn += 16; } } while (0)
#define LZX_DECODE(tree, FB, sym) do { uint32_t e_ = (tree).fast[bb >> (32 - (FB))]; int k_;      \
                              if (e_) { k_ = (int)(e_ >> 11); sym = e_ & 0x7FF; }                \
                              else { sym = (tree).Slow(bb, &k_); LZX_STAT(slow++); }                                     \
                              bb <<= k_; bn -= k_; } while (0)
#define LZX_READ(k, v) do { int k2_ = (k); if (k2_) { LZX_REFILL(); v = bb >> (32 - k2_);       \
                              bb <<= k2_; bn -= k2_; } else v = 0; } while (0)
            while (out < stop) {
                if (bp > bguard) LZX_FAIL();
                LZX_REFILL();
                uint32_t sym;
                LZX_DECODE(s.main, 12, sym);
                if (sym < 256) {
                    *out++ = (uint8_t)sym;
                    LZX_STAT(lit++);
                    continue;
                }
                LZX_STAT(match++);
                if (sym >= kMainSyms) LZX_FAIL();
                sym -= 256;
                uint32_t mlen = sym & 7;
                if (mlen == 7) {
                    if (s.length.empty) LZX_FAIL();
                    LZX_REFILL();
                    uint32_t ls;
                    LZX_DECODE(s.length, 10, ls);
                    if (ls >= kLenSyms) LZX_FAIL();
                    mlen = ls + 9;
                } else {
                    mlen += 2;
                }
                uint32_t slot = sym >> 3, off;
                if (slot == 0) {
                    off = r0;
                } else if (slot == 1) {
                    off = r1; r1 = r0; r0 = off;
                } else if (slot == 2) {
                    off = r2; r2 = r0; r0 = off;
                } else {
                    int fb = kFooterBits[slot];
                    uint32_t v;
                    if (aligned && fb >= 3) {
                        uint32_t vb;
                        LZX_READ(fb - 3, vb);
                        LZX_REFILL();
                        uint32_t a;
                        LZX_DECODE(s.align, 7, a);
                        v = kBasePos[slot] + (vb << 3) + a;
                    } else {
                        uint32_t vb;
                        LZX_READ(fb, vb);
                        v = kBasePos[slot] + vb;
                    }
                    off = v - 2;
                    r2 = r1; r1 = r0; r0 = off;
                }
                if (mlen > (uint32_t)(stop - out)) LZX_FAIL();     // crosses block/frame end
                if (off == 0 || off > (uint32_t)(out - wb)) LZX_FAIL();
                LZX_STAT(matchBytes += mlen);
                CopyMatch(out, off, mlen, wend);
                out += mlen;
            }
#undef LZX_REFILL
#undef LZX_DECODE
#undef LZX_READ
            b.buf = bb; b.n = bn; b.p = bp;
            bremain -= todo;
            if (b.Overrun()) LZX_FAIL();
        }
        if (b.Overrun()) LZX_FAIL();
        if (nframes >= 64) LZX_FAIL();
        frameSizes[nframes++] = (uint32_t)outLen;
        written += outLen;
        cursor += inLen;
    }
    // Pages carry a few bytes after the last frame once the output is full; the reference decoder
    // stops there too (the bench confirms identical output).

    if (e8) {
        size_t pos = 0;
        for (int f = 0; f < nframes; f++) {
            memcpy(wbase + pos, scratch + pos, frameSizes[f]);
            E8Translate(wbase + pos, frameSizes[f], (uint32_t)pos, e8size);
            pos += frameSizes[f];
        }
    }
    (void)wend0;
    res->written = (uint32_t)written;
    res->e8 = e8;
    return true;
}

} // namespace lzx
