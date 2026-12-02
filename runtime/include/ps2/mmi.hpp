#pragma once

#include "cpu.hpp"

#include <bit>
#include <cstdint>
#include <limits>

namespace ps2::mmi {

template <typename T>
inline T sat_add(T a, T b) {
    using W = std::conditional_t<std::is_signed_v<T>, std::int64_t, std::uint64_t>;
    const W r = static_cast<W>(a) + static_cast<W>(b);
    if (r > static_cast<W>(std::numeric_limits<T>::max())) return std::numeric_limits<T>::max();
    if constexpr (std::is_signed_v<T>)
        if (r < static_cast<W>(std::numeric_limits<T>::min())) return std::numeric_limits<T>::min();
    return static_cast<T>(r);
}

template <typename T>
inline T sat_sub(T a, T b) {
    if constexpr (std::is_signed_v<T>) {
        const std::int64_t r = static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
        if (r > std::numeric_limits<T>::max()) return std::numeric_limits<T>::max();
        if (r < std::numeric_limits<T>::min()) return std::numeric_limits<T>::min();
        return static_cast<T>(r);
    } else {
        return a > b ? static_cast<T>(a - b) : T{0};
    }
}

#define PS2_LANES(name, field, count, expr) \
    inline void name##_ref(Reg128 &d, const Reg128 &s, const Reg128 &t) { \
        Reg128 r; \
        for (int i = 0; i < count; ++i) r.field[i] = (expr); \
        d = r; \
    }

PS2_LANES(paddw, w, 4, s.w[i] + t.w[i])
PS2_LANES(psubw, w, 4, s.w[i] - t.w[i])
PS2_LANES(paddh, h, 8, static_cast<std::uint16_t>(s.h[i] + t.h[i]))
PS2_LANES(psubh, h, 8, static_cast<std::uint16_t>(s.h[i] - t.h[i]))
PS2_LANES(paddb, b, 16, static_cast<std::uint8_t>(s.b[i] + t.b[i]))
PS2_LANES(psubb, b, 16, static_cast<std::uint8_t>(s.b[i] - t.b[i]))
PS2_LANES(paddsw, sw, 4, sat_add(s.sw[i], t.sw[i]))
PS2_LANES(psubsw, sw, 4, sat_sub(s.sw[i], t.sw[i]))
PS2_LANES(paddsh, sh, 8, sat_add(s.sh[i], t.sh[i]))
PS2_LANES(psubsh, sh, 8, sat_sub(s.sh[i], t.sh[i]))
PS2_LANES(paddsb, sb, 16, sat_add(s.sb[i], t.sb[i]))
PS2_LANES(psubsb, sb, 16, sat_sub(s.sb[i], t.sb[i]))
PS2_LANES(padduw, w, 4, sat_add(s.w[i], t.w[i]))
PS2_LANES(psubuw, w, 4, sat_sub(s.w[i], t.w[i]))
PS2_LANES(padduh, h, 8, sat_add(s.h[i], t.h[i]))
PS2_LANES(psubuh, h, 8, sat_sub(s.h[i], t.h[i]))
PS2_LANES(paddub, b, 16, sat_add(s.b[i], t.b[i]))
PS2_LANES(psubub, b, 16, sat_sub(s.b[i], t.b[i]))
PS2_LANES(pcgtw, w, 4, s.sw[i] > t.sw[i] ? 0xFFFFFFFFu : 0u)
PS2_LANES(pcgth, h, 8, static_cast<std::uint16_t>(s.sh[i] > t.sh[i] ? 0xFFFFu : 0u))
PS2_LANES(pcgtb, b, 16, static_cast<std::uint8_t>(s.sb[i] > t.sb[i] ? 0xFFu : 0u))
PS2_LANES(pceqw, w, 4, s.w[i] == t.w[i] ? 0xFFFFFFFFu : 0u)
PS2_LANES(pceqh, h, 8, static_cast<std::uint16_t>(s.h[i] == t.h[i] ? 0xFFFFu : 0u))
PS2_LANES(pceqb, b, 16, static_cast<std::uint8_t>(s.b[i] == t.b[i] ? 0xFFu : 0u))
PS2_LANES(pmaxw, sw, 4, s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i])
PS2_LANES(pminw, sw, 4, s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i])
PS2_LANES(pmaxh, sh, 8, s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i])
PS2_LANES(pminh, sh, 8, s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i])
PS2_LANES(padsbh, h, 8, static_cast<std::uint16_t>(i < 4 ? s.h[i] - t.h[i] : s.h[i] + t.h[i]))
PS2_LANES(pand, d, 2, s.d[i] & t.d[i])
PS2_LANES(por, d, 2, s.d[i] | t.d[i])
PS2_LANES(pxor, d, 2, s.d[i] ^ t.d[i])
PS2_LANES(pnor, d, 2, ~(s.d[i] | t.d[i]))
PS2_LANES(pextlw, w, 4, (i & 1) ? s.w[i >> 1] : t.w[i >> 1])
PS2_LANES(pextuw, w, 4, (i & 1) ? s.w[2 + (i >> 1)] : t.w[2 + (i >> 1)])
PS2_LANES(pextlh, h, 8, (i & 1) ? s.h[i >> 1] : t.h[i >> 1])
PS2_LANES(pextuh, h, 8, (i & 1) ? s.h[4 + (i >> 1)] : t.h[4 + (i >> 1)])
PS2_LANES(pextlb, b, 16, (i & 1) ? s.b[i >> 1] : t.b[i >> 1])
PS2_LANES(pextub, b, 16, (i & 1) ? s.b[8 + (i >> 1)] : t.b[8 + (i >> 1)])
PS2_LANES(ppacw, w, 4, i < 2 ? t.w[i * 2] : s.w[(i - 2) * 2])
PS2_LANES(ppach, h, 8, i < 4 ? t.h[i * 2] : s.h[(i - 4) * 2])
PS2_LANES(ppacb, b, 16, i < 8 ? t.b[i * 2] : s.b[(i - 8) * 2])
PS2_LANES(pinth, h, 8, (i & 1) ? s.h[4 + (i >> 1)] : t.h[i >> 1])
PS2_LANES(pinteh, h, 8, (i & 1) ? s.h[i & ~1] : t.h[i & ~1])
PS2_LANES(pcpyld, d, 2, i ? s.d[0] : t.d[0])
PS2_LANES(pcpyud, d, 2, i ? t.d[1] : s.d[1])

#undef PS2_LANES

// (ours, 2026-11-30 overnight) THE LANE OPERATIONS ON SSE: each is one or two vector instructions (adds, compares, unpacks, packs) with the
// same bits as its per-lane reference above (name##_ref, kept: tests/mmi_lanes_check.cpp compares every one on random and edge inputs).
// The per-lane loops did not vectorize (the selects), and wrote the result byte by byte before a 16-byte read: in Dreadzone Station one
// 16 KiB block of level code full of PPACB/PEXT*/PADD* (image 003A0000, unit 0x67) was 58 % of all game-code time (prof-th29.txt).
// The few without a single instruction (32-bit saturating adds) stay on the reference.
#if defined(__SSE4_1__)
}  // namespace ps2::mmi
#include <smmintrin.h>
namespace ps2::mmi {
namespace lanes {
inline __m128i ld(const Reg128 &r) { return _mm_load_si128(reinterpret_cast<const __m128i *>(&r)); }
inline void st(Reg128 &r, __m128i v) { _mm_store_si128(reinterpret_cast<__m128i *>(&r), v); }
}  // namespace lanes
#define PS2_FAST(name, expr) \
    inline void name(Reg128 &d, const Reg128 &s_, const Reg128 &t_) { \
        const __m128i s = lanes::ld(s_), t = lanes::ld(t_); \
        lanes::st(d, (expr)); \
    }
#define PS2_REF(name) \
    inline void name(Reg128 &d, const Reg128 &s, const Reg128 &t) { name##_ref(d, s, t); }
PS2_FAST(paddw, _mm_add_epi32(s, t))
PS2_FAST(psubw, _mm_sub_epi32(s, t))
PS2_FAST(paddh, _mm_add_epi16(s, t))
PS2_FAST(psubh, _mm_sub_epi16(s, t))
PS2_FAST(paddb, _mm_add_epi8(s, t))
PS2_FAST(psubb, _mm_sub_epi8(s, t))
PS2_REF(paddsw)
PS2_REF(psubsw)
PS2_FAST(paddsh, _mm_adds_epi16(s, t))
PS2_FAST(psubsh, _mm_subs_epi16(s, t))
PS2_FAST(paddsb, _mm_adds_epi8(s, t))
PS2_FAST(psubsb, _mm_subs_epi8(s, t))
PS2_REF(padduw)
PS2_REF(psubuw)
PS2_FAST(padduh, _mm_adds_epu16(s, t))
PS2_FAST(psubuh, _mm_subs_epu16(s, t))
PS2_FAST(paddub, _mm_adds_epu8(s, t))
PS2_FAST(psubub, _mm_subs_epu8(s, t))
PS2_FAST(pcgtw, _mm_cmpgt_epi32(s, t))
PS2_FAST(pcgth, _mm_cmpgt_epi16(s, t))
PS2_FAST(pcgtb, _mm_cmpgt_epi8(s, t))
PS2_FAST(pceqw, _mm_cmpeq_epi32(s, t))
PS2_FAST(pceqh, _mm_cmpeq_epi16(s, t))
PS2_FAST(pceqb, _mm_cmpeq_epi8(s, t))
PS2_FAST(pmaxw, _mm_max_epi32(s, t))
PS2_FAST(pminw, _mm_min_epi32(s, t))
PS2_FAST(pmaxh, _mm_max_epi16(s, t))
PS2_FAST(pminh, _mm_min_epi16(s, t))
PS2_FAST(padsbh, _mm_blend_epi16(_mm_sub_epi16(s, t), _mm_add_epi16(s, t), 0xF0))
PS2_FAST(pand, _mm_and_si128(s, t))
PS2_FAST(por, _mm_or_si128(s, t))
PS2_FAST(pxor, _mm_xor_si128(s, t))
PS2_FAST(pnor, _mm_xor_si128(_mm_or_si128(s, t), _mm_set1_epi32(-1)))
PS2_FAST(pextlw, _mm_unpacklo_epi32(t, s))
PS2_FAST(pextuw, _mm_unpackhi_epi32(t, s))
PS2_FAST(pextlh, _mm_unpacklo_epi16(t, s))
PS2_FAST(pextuh, _mm_unpackhi_epi16(t, s))
PS2_FAST(pextlb, _mm_unpacklo_epi8(t, s))
PS2_FAST(pextub, _mm_unpackhi_epi8(t, s))
PS2_FAST(ppacw, _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(t), _mm_castsi128_ps(s), _MM_SHUFFLE(2, 0, 2, 0))))
PS2_FAST(ppach, _mm_packus_epi32(_mm_and_si128(t, _mm_set1_epi32(0xFFFF)), _mm_and_si128(s, _mm_set1_epi32(0xFFFF))))
PS2_FAST(ppacb, _mm_packus_epi16(_mm_and_si128(t, _mm_set1_epi16(0xFF)), _mm_and_si128(s, _mm_set1_epi16(0xFF))))
PS2_FAST(pinth, _mm_unpacklo_epi16(t, _mm_unpackhi_epi64(s, s)))
PS2_FAST(pinteh, _mm_blend_epi16(t, _mm_slli_epi32(s, 16), 0xAA))
PS2_FAST(pcpyld, _mm_unpacklo_epi64(t, s))
PS2_FAST(pcpyud, _mm_unpackhi_epi64(s, t))
#undef PS2_FAST
#undef PS2_REF
#else
#define PS2_REF(name) \
    inline void name(Reg128 &d, const Reg128 &s, const Reg128 &t) { name##_ref(d, s, t); }
PS2_REF(paddw) PS2_REF(psubw) PS2_REF(paddh) PS2_REF(psubh) PS2_REF(paddb) PS2_REF(psubb) PS2_REF(paddsw) PS2_REF(psubsw)
PS2_REF(paddsh) PS2_REF(psubsh) PS2_REF(paddsb) PS2_REF(psubsb) PS2_REF(padduw) PS2_REF(psubuw) PS2_REF(padduh) PS2_REF(psubuh)
PS2_REF(paddub) PS2_REF(psubub) PS2_REF(pcgtw) PS2_REF(pcgth) PS2_REF(pcgtb) PS2_REF(pceqw) PS2_REF(pceqh) PS2_REF(pceqb)
PS2_REF(pmaxw) PS2_REF(pminw) PS2_REF(pmaxh) PS2_REF(pminh) PS2_REF(padsbh) PS2_REF(pand) PS2_REF(por) PS2_REF(pxor) PS2_REF(pnor)
PS2_REF(pextlw) PS2_REF(pextuw) PS2_REF(pextlh) PS2_REF(pextuh) PS2_REF(pextlb) PS2_REF(pextub) PS2_REF(ppacw) PS2_REF(ppach)
PS2_REF(ppacb) PS2_REF(pinth) PS2_REF(pinteh) PS2_REF(pcpyld) PS2_REF(pcpyud)
#undef PS2_REF
#endif

#define PS2_UNARY(name, field, count, expr) \
    inline void name(Reg128 &d, const Reg128 &t) { \
        Reg128 r; \
        for (int i = 0; i < count; ++i) r.field[i] = (expr); \
        d = r; \
    }

PS2_UNARY(pabsw, sw, 4, t.sw[i] == INT32_MIN ? INT32_MAX : (t.sw[i] < 0 ? -t.sw[i] : t.sw[i]))
PS2_UNARY(pabsh, sh, 8, static_cast<std::int16_t>(t.sh[i] == INT16_MIN ? INT16_MAX : (t.sh[i] < 0 ? -t.sh[i] : t.sh[i])))
PS2_UNARY(pcpyh, h, 8, t.h[i & 4])
PS2_UNARY(pexch, h, 8, t.h[(i & 4) | (i & 1 ? (i & 2 ? 3 : 2) : (i & 2 ? 1 : 0))])
PS2_UNARY(pexcw, w, 4, t.w[i == 1 ? 2 : i == 2 ? 1 : i])
PS2_UNARY(pexeh, h, 8, t.h[(i & 4) | ((i & 3) == 0 ? 2 : (i & 3) == 2 ? 0 : (i & 3))])
PS2_UNARY(pexew, w, 4, t.w[i == 0 ? 2 : i == 2 ? 0 : i])
PS2_UNARY(prevh, h, 8, t.h[(i & 4) | (3 - (i & 3))])
PS2_UNARY(prot3w, w, 4, t.w[i == 0 ? 1 : i == 1 ? 2 : i == 2 ? 0 : 3])
PS2_UNARY(pext5, w, 4, ((t.w[i] & 0x1Fu) << 3) | (((t.w[i] >> 5) & 0x1Fu) << 11) |
                           (((t.w[i] >> 10) & 0x1Fu) << 19) | (((t.w[i] >> 15) & 1u) << 31))
PS2_UNARY(ppac5, w, 4, ((t.w[i] >> 3) & 0x1Fu) | (((t.w[i] >> 11) & 0x1Fu) << 5) |
                           (((t.w[i] >> 19) & 0x1Fu) << 10) | (((t.w[i] >> 31) & 1u) << 15))

#undef PS2_UNARY

inline void psllh(Reg128 &d, const Reg128 &t, unsigned sa) { for (int i = 0; i < 8; ++i) d.h[i] = static_cast<std::uint16_t>(t.h[i] << (sa & 15)); }
inline void psrlh(Reg128 &d, const Reg128 &t, unsigned sa) { for (int i = 0; i < 8; ++i) d.h[i] = static_cast<std::uint16_t>(t.h[i] >> (sa & 15)); }
inline void psrah(Reg128 &d, const Reg128 &t, unsigned sa) { for (int i = 0; i < 8; ++i) d.sh[i] = static_cast<std::int16_t>(t.sh[i] >> (sa & 15)); }
inline void psllw(Reg128 &d, const Reg128 &t, unsigned sa) { for (int i = 0; i < 4; ++i) d.w[i] = t.w[i] << (sa & 31); }
inline void psrlw(Reg128 &d, const Reg128 &t, unsigned sa) { for (int i = 0; i < 4; ++i) d.w[i] = t.w[i] >> (sa & 31); }
inline void psraw(Reg128 &d, const Reg128 &t, unsigned sa) { for (int i = 0; i < 4; ++i) d.sw[i] = t.sw[i] >> (sa & 31); }

inline void psllvw(Reg128 &d, const Reg128 &s, const Reg128 &t) {
    const std::int64_t a = static_cast<std::int32_t>(t.w[0] << (s.w[0] & 31)), b = static_cast<std::int32_t>(t.w[2] << (s.w[2] & 31));
    d.sd[0] = a;
    d.sd[1] = b;
}

inline void psrlvw(Reg128 &d, const Reg128 &s, const Reg128 &t) {
    const std::int64_t a = static_cast<std::int32_t>(t.w[0] >> (s.w[0] & 31)), b = static_cast<std::int32_t>(t.w[2] >> (s.w[2] & 31));
    d.sd[0] = a;
    d.sd[1] = b;
}

inline void psravw(Reg128 &d, const Reg128 &s, const Reg128 &t) {
    const std::int64_t a = t.sw[0] >> (s.w[0] & 31), b = t.sw[2] >> (s.w[2] & 31);
    d.sd[0] = a;
    d.sd[1] = b;
}

inline std::uint32_t leading_sign_bits(std::uint32_t x) {
    return static_cast<std::uint32_t>(std::countl_zero(static_cast<std::int32_t>(x) < 0 ? ~x : x)) - 1u;
}

inline void plzcw(Reg128 &d, const Reg128 &s) {
    const std::uint32_t a = leading_sign_bits(s.w[0]), b = leading_sign_bits(s.w[1]);
    d.w[0] = a;
    d.w[1] = b;
}

// QFSRV: the 32 bytes s:t (s the upper half) shifted right by sa & 15 bytes, the low 16 bytes kept. Done on 64-bit words with
// selects and shifts. It used to build the 32 bytes in a stack buffer and read 16 of them back at a byte offset; the processor
// cannot forward that read from the two stores just before it and waits for them (God of War II's film decoder runs it in its
// motion compensation loops, about 3 % of the emulation thread). Every input word is read before d is written (d may be s or t).
inline void qfsrv(Reg128 &d, const Reg128 &s, const Reg128 &t, std::uint32_t sa) {
    const std::uint32_t n = sa & 15u;
    const bool upper = n >= 8u;
    const std::uint64_t w0 = upper ? t.d[1] : t.d[0];
    const std::uint64_t w1 = upper ? s.d[0] : t.d[1];
    const std::uint64_t w2 = upper ? s.d[1] : s.d[0];
    const std::uint32_t b = (n & 7u) * 8u;
    // (x << 1) << (63 - b) is x << (64 - b) for b from 8 to 56 and 0 for b == 0, with no shift by 64
    const std::uint64_t r0 = (w0 >> b) | ((w1 << 1) << (63u - b));
    const std::uint64_t r1 = (w1 >> b) | ((w2 << 1) << (63u - b));
    d.d[0] = r0;
    d.d[1] = r1;
}

inline std::int64_t sext32(std::uint32_t v) { return static_cast<std::int32_t>(v); }

inline void set_hilo(Cpu &c, int pipe, std::uint64_t value) {
    c.lo.sd[pipe] = sext32(static_cast<std::uint32_t>(value));
    c.hi.sd[pipe] = sext32(static_cast<std::uint32_t>(value >> 32));
}

inline std::uint64_t hilo(const Cpu &c, int pipe) {
    return (static_cast<std::uint64_t>(c.hi.w[pipe * 2]) << 32) | c.lo.w[pipe * 2];
}

inline void mult(Cpu &c, int pipe, std::uint32_t s, std::uint32_t t) {
    set_hilo(c, pipe, static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(s)) * static_cast<std::int32_t>(t)));
}

inline void multu(Cpu &c, int pipe, std::uint32_t s, std::uint32_t t) {
    set_hilo(c, pipe, static_cast<std::uint64_t>(s) * t);
}

inline void madd(Cpu &c, int pipe, std::uint32_t s, std::uint32_t t) {
    set_hilo(c, pipe, hilo(c, pipe) + static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(s)) * static_cast<std::int32_t>(t)));
}

inline void maddu(Cpu &c, int pipe, std::uint32_t s, std::uint32_t t) {
    set_hilo(c, pipe, hilo(c, pipe) + static_cast<std::uint64_t>(s) * t);
}

inline void div(Cpu &c, int pipe, std::uint32_t s, std::uint32_t t) {
    const auto n = static_cast<std::int32_t>(s), m = static_cast<std::int32_t>(t);
    if (m == 0) {
        c.lo.sd[pipe] = n < 0 ? 1 : -1;
        c.hi.sd[pipe] = n;
    } else if (n == INT32_MIN && m == -1) {
        c.lo.sd[pipe] = INT32_MIN;
        c.hi.sd[pipe] = 0;
    } else {
        c.lo.sd[pipe] = n / m;
        c.hi.sd[pipe] = n % m;
    }
}

inline void divu(Cpu &c, int pipe, std::uint32_t s, std::uint32_t t) {
    if (t == 0) {
        c.lo.sd[pipe] = -1;
        c.hi.sd[pipe] = sext32(s);
    } else {
        c.lo.sd[pipe] = sext32(s / t);
        c.hi.sd[pipe] = sext32(s % t);
    }
}

inline void pmultw(Cpu &c, Reg128 &d, const Reg128 &s, const Reg128 &t) {
    Reg128 r;
    for (int i = 0; i < 2; ++i) {
        const std::int64_t p = static_cast<std::int64_t>(s.sw[i * 2]) * t.sw[i * 2];
        r.sd[i] = p;
        set_hilo(c, i, static_cast<std::uint64_t>(p));
    }
    d = r;
}

inline void pmultuw(Cpu &c, Reg128 &d, const Reg128 &s, const Reg128 &t) {
    Reg128 r;
    for (int i = 0; i < 2; ++i) {
        const std::uint64_t p = static_cast<std::uint64_t>(s.w[i * 2]) * t.w[i * 2];
        r.d[i] = p;
        set_hilo(c, i, p);
    }
    d = r;
}

inline void pmaddw(Cpu &c, Reg128 &d, const Reg128 &s, const Reg128 &t, bool subtract) {
    Reg128 r;
    for (int i = 0; i < 2; ++i) {
        const std::int64_t p = static_cast<std::int64_t>(s.sw[i * 2]) * t.sw[i * 2];
        const std::uint64_t acc = hilo(c, i) + static_cast<std::uint64_t>(subtract ? -p : p);
        r.d[i] = acc;
        set_hilo(c, i, acc);
    }
    d = r;
}

inline void pmadduw(Cpu &c, Reg128 &d, const Reg128 &s, const Reg128 &t) {
    Reg128 r;
    for (int i = 0; i < 2; ++i) {
        const std::uint64_t acc = hilo(c, i) + static_cast<std::uint64_t>(s.w[i * 2]) * t.w[i * 2];
        r.d[i] = acc;
        set_hilo(c, i, acc);
    }
    d = r;
}

inline void pdivw(Cpu &c, const Reg128 &s, const Reg128 &t) {
    for (int i = 0; i < 2; ++i) div(c, i, s.w[i * 2], t.w[i * 2]);
}

inline void pdivuw(Cpu &c, const Reg128 &s, const Reg128 &t) {
    for (int i = 0; i < 2; ++i) divu(c, i, s.w[i * 2], t.w[i * 2]);
}

inline void pdivbw(Cpu &c, const Reg128 &s, const Reg128 &t) {
    const std::int32_t m = t.sh[0];
    for (int i = 0; i < 4; ++i) {
        const std::int32_t n = s.sw[i];
        if (m == 0) {
            c.lo.sw[i] = n < 0 ? 1 : -1;
            c.hi.sw[i] = n;
        } else if (n == INT32_MIN && m == -1) {
            c.lo.sw[i] = INT32_MIN;
            c.hi.sw[i] = 0;
        } else {
            c.lo.sw[i] = n / m;
            c.hi.sw[i] = static_cast<std::int16_t>(n % m);
        }
    }
}

inline void pmulth(Cpu &c, Reg128 &d, const Reg128 &s, const Reg128 &t, int mode) {
    std::int32_t p[8];
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::int32_t>(s.sh[i]) * t.sh[i];
    constexpr int kLo[4] = {0, 1, 4, 5}, kHi[4] = {2, 3, 6, 7};
    for (int k = 0; k < 4; ++k) {
        if (mode == 0) {
            c.lo.sw[k] = p[kLo[k]];
            c.hi.sw[k] = p[kHi[k]];
        } else if (mode == 1) {
            c.lo.sw[k] += p[kLo[k]];
            c.hi.sw[k] += p[kHi[k]];
        } else {
            c.lo.sw[k] -= p[kLo[k]];
            c.hi.sw[k] -= p[kHi[k]];
        }
    }
    Reg128 r;
    r.w[0] = c.lo.w[0];
    r.w[1] = c.hi.w[0];
    r.w[2] = c.lo.w[2];
    r.w[3] = c.hi.w[2];
    d = r;
}

inline void phmadh(Cpu &c, Reg128 &d, const Reg128 &s, const Reg128 &t, bool subtract) {
    std::uint32_t p[8];
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint32_t>(static_cast<std::int32_t>(s.sh[i]) * t.sh[i]);
    // Every LO/HI doubleword takes the sum (phmadh) or difference (phmsbh) of an even/odd
    // product pair in its low word, and the odd product (inverted for phmsbh) in its high word.
    const auto pair = [&](Reg128 &dst, int word, int k) {
        dst.w[word] = subtract ? p[k + 1] - p[k] : p[k + 1] + p[k];
        dst.w[word + 1] = subtract ? ~p[k + 1] : p[k + 1];
    };
    pair(c.lo, 0, 0);
    pair(c.hi, 0, 2);
    pair(c.lo, 2, 4);
    pair(c.hi, 2, 6);
    Reg128 r;
    r.w[0] = c.lo.w[0];
    r.w[1] = c.hi.w[0];
    r.w[2] = c.lo.w[2];
    r.w[3] = c.hi.w[2];
    d = r;
}

inline std::int32_t sat32(std::int64_t v) {
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : static_cast<std::int32_t>(v);
}

inline std::int16_t sat16(std::int32_t v) {
    return v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : static_cast<std::int16_t>(v);
}

inline void pmfhl(const Cpu &c, Reg128 &d, unsigned mode) {
    Reg128 r = d;
    const Reg128 &lo = c.lo, &hi = c.hi;
    switch (mode) {
    case 0:
        r.w[0] = lo.w[0]; r.w[1] = hi.w[0]; r.w[2] = lo.w[2]; r.w[3] = hi.w[2];
        break;
    case 1:
        r.w[0] = lo.w[1]; r.w[1] = hi.w[1]; r.w[2] = lo.w[3]; r.w[3] = hi.w[3];
        break;
    case 2:
        for (int i = 0; i < 2; ++i)
            r.sd[i] = sat32(static_cast<std::int64_t>((static_cast<std::uint64_t>(hi.w[i * 2]) << 32) | lo.w[i * 2]));
        break;
    case 3:
        r.h[0] = lo.h[0]; r.h[1] = lo.h[2]; r.h[2] = hi.h[0]; r.h[3] = hi.h[2];
        r.h[4] = lo.h[4]; r.h[5] = lo.h[6]; r.h[6] = hi.h[4]; r.h[7] = hi.h[6];
        break;
    default:
        r.sh[0] = sat16(lo.sw[0]); r.sh[1] = sat16(lo.sw[1]); r.sh[2] = sat16(hi.sw[0]); r.sh[3] = sat16(hi.sw[1]);
        r.sh[4] = sat16(lo.sw[2]); r.sh[5] = sat16(lo.sw[3]); r.sh[6] = sat16(hi.sw[2]); r.sh[7] = sat16(hi.sw[3]);
        break;
    }
    d = r;
}

inline void pmthl(Cpu &c, const Reg128 &s) {
    c.lo.w[0] = s.w[0];
    c.hi.w[0] = s.w[1];
    c.lo.w[2] = s.w[2];
    c.hi.w[2] = s.w[3];
}

}
