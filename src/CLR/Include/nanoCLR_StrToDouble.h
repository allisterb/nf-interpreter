//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// qclr: correctly rounded decimal-to-double parsing for QNX. QNX 8 libc strtod is 1 ulp off for about half of all
// 17-digit strings, returns +inf for DBL_MAX's string, and on x86_64 depends on stale stack contents.
// (double)strtold is far closer but still misrounds strings near halfway points (from 17 digits on x86_64, 25 on
// aarch64). NanoClr_StrToDouble takes strtold's result as a guess and corrects it with exact big-integer comparisons
// against the midpoints to its neighbours, rounding ties to even (falling back to bisection if the guess is far off).
// Same grammar and end pointer as strtod. Hex, inf and nan are left to strtold (so hex mantissas longer than
// long double's can still round twice). Header-only C, so tools/nf_strtod_test.py can test this exact code.

#ifndef NANOCLR_STRTODOUBLE_H
#define NANOCLR_STRTODOUBLE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The first guess (and end pointer); a probe can override it to exercise the fallback.
#ifndef NANOCLR_STRTOD_GUESS
#define NANOCLR_STRTOD_GUESS(s, end) ((double)strtold((s), (end)))
#endif

// Significant digits kept (the rest only set a sticky flag): a midpoint's exact expansion has at most 768.
#define NANOCLR_STRTOD_DIGITS 800
// Words per big integer. Within the magnitude range checked below, with operands within a few binades of each
// other, a comparison needs at most about 86 words (800 digits times 5^1123, plus BigShl's spare); 128 leaves slack.
#define NANOCLR_STRTOD_WORDS 128

typedef struct
{
    uint32_t w[NANOCLR_STRTOD_WORDS]; // little-endian
    int n;                            // words in use
    int ok;                           // 0 after an overflow of w
} NanoClr_BigInt;

static inline void NanoClr_BigSet(NanoClr_BigInt *b, uint64_t v)
{
    b->w[0] = (uint32_t)v;
    b->w[1] = (uint32_t)(v >> 32);
    b->n = b->w[1] ? 2 : (b->w[0] ? 1 : 0);
    b->ok = 1;
}

static inline void NanoClr_BigMulAdd(NanoClr_BigInt *b, uint32_t mul, uint32_t add)
{
    uint64_t carry = add;
    for (int i = 0; i < b->n; i++)
    {
        carry += (uint64_t)b->w[i] * mul;
        b->w[i] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry)
    {
        if (b->n == NANOCLR_STRTOD_WORDS)
        {
            b->ok = 0;
            return;
        }
        b->w[b->n++] = (uint32_t)carry;
    }
}

static inline void NanoClr_BigMulPow5(NanoClr_BigInt *b, int e)
{
    static const uint32_t pow5[14] =
        {1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125, 9765625, 48828125, 244140625, 1220703125};
    for (; e >= 13; e -= 13)
    {
        NanoClr_BigMulAdd(b, pow5[13], 0);
    }
    NanoClr_BigMulAdd(b, pow5[e], 0);
}

static inline void NanoClr_BigShl(NanoClr_BigInt *b, int bits)
{
    int words = bits / 32, rem = bits % 32;
    if (b->n == 0)
    {
        return;
    }
    if (b->n + words + 1 > NANOCLR_STRTOD_WORDS)
    {
        b->ok = 0;
        return;
    }
    b->w[b->n] = 0;
    for (int i = b->n; i >= 0; i--)
    {
        uint32_t hi = b->w[i] << rem | (rem && i ? b->w[i - 1] >> (32 - rem) : 0);
        b->w[i + words] = hi;
    }
    memset(b->w, 0, (size_t)words * sizeof b->w[0]);
    b->n += words + 1;
    while (b->n && !b->w[b->n - 1])
    {
        b->n--;
    }
}

static inline int NanoClr_BigCmp(const NanoClr_BigInt *a, const NanoClr_BigInt *b)
{
    if (a->n != b->n)
    {
        return a->n < b->n ? -1 : 1;
    }
    for (int i = a->n - 1; i >= 0; i--)
    {
        if (a->w[i] != b->w[i])
        {
            return a->w[i] < b->w[i] ? -1 : 1;
        }
    }
    return 0;
}

#define NANOCLR_STRTOD_INF 0x7FF0000000000000ULL

// The bits of x >= 0 as m * 2^k; +inf as 2^53 * 2^971, DBL_MAX's successor were the exponent unbounded.
static inline void NanoClr_SplitDouble(uint64_t bits, uint64_t *m, int *k)
{
    if (bits == NANOCLR_STRTOD_INF)
    {
        *m = 1ULL << 53;
        *k = 971;
        return;
    }
    int e = (int)(bits >> 52);
    *m = (bits & ((1ULL << 52) - 1)) | (e ? 1ULL << 52 : 0);
    *k = e ? e - 1075 : -1074;
}

// Sign of digits * 10^e10 (+ sticky) minus the midpoint of adjacent doubles (as bits) lo < hi; 2 on overflow.
static inline int NanoClr_CmpMidpoint(const NanoClr_BigInt *digits, int e10, int sticky, uint64_t lo, uint64_t hi)
{
    uint64_t ml, mh;
    int kl, kh;
    NanoClr_SplitDouble(lo, &ml, &kl);
    NanoClr_SplitDouble(hi, &mh, &kh);
    int k = kl < kh ? kl : kh;

    // midpoint = (ml * 2^(kl-k) + mh * 2^(kh-k)) * 2^(k-1); compare digits * 5^e10 * 2^e10 with it
    NanoClr_BigInt l = *digits, r;
    NanoClr_BigSet(&r, (ml << (kl - k)) + (mh << (kh - k)));
    if (e10 >= 0)
    {
        NanoClr_BigMulPow5(&l, e10);
    }
    else
    {
        NanoClr_BigMulPow5(&r, -e10);
    }
    if (e10 > k - 1)
    {
        NanoClr_BigShl(&l, e10 - (k - 1));
    }
    else
    {
        NanoClr_BigShl(&r, (k - 1) - e10);
    }
    if (!l.ok || !r.ok)
    {
        return 2;
    }
    int c = NanoClr_BigCmp(&l, &r);
    return c == 0 && sticky ? 1 : c;
}

// Whether the value rounds above the double with these bits: it lies past the midpoint to the next one up, or on it
// with bits odd (ties to even; +inf rounds above nothing). 2 on overflow. Monotone in bits.
static inline int NanoClr_RoundsAbove(const NanoClr_BigInt *digits, int e10, int sticky, uint64_t bits)
{
    if (bits == NANOCLR_STRTOD_INF)
    {
        return 0;
    }
    int c = NanoClr_CmpMidpoint(digits, e10, sticky, bits, bits + 1);
    return c == 2 ? 2 : (c > 0 || (c == 0 && (bits & 1)));
}

// The bits of the correctly rounded value: the smallest bits that the value does not round above.
static inline uint64_t NanoClr_RoundDecimal(
    const NanoClr_BigInt *digits,
    int e10,
    int sticky,
    int magnitude,
    uint64_t guess)
{
    // Step one ulp at a time from the guess, normally within an ulp or two...
    uint64_t bits = guess;
    for (int i = 0; i < 64; i++)
    {
        int up = NanoClr_RoundsAbove(digits, e10, sticky, bits);
        int down = up ? 0 : (bits == 0 ? 1 : NanoClr_RoundsAbove(digits, e10, sticky, bits - 1));
        if (up == 2 || down == 2)
        {
            break;
        }
        if (!up && down)
        {
            return bits;
        }
        bits = up ? bits + 1 : bits - 1;
    }

    // ...else bisect the binades that can hold it. With log2(10) = 3.3219, value in [10^(magnitude-1), 10^magnitude)
    // is in [2^lo2, 2^hi2); the slack covers integer division truncating toward zero.
    int lo2 = (magnitude - 1) * 3321 / 1000 - 2, hi2 = magnitude * 3322 / 1000 + 2;
    // 2^x has biased exponent x + 1023; below 1 is the subnormal range [0, 2^-1022).
    uint64_t lo = lo2 + 1023 < 1 ? 0 : (uint64_t)(lo2 + 1023) << 52;
    uint64_t hi = hi2 + 1023 > 2046 ? NANOCLR_STRTOD_INF : (uint64_t)(hi2 + 1023 < 1 ? 1 : hi2 + 1023) << 52;
    while (lo < hi)
    {
        uint64_t mid = lo + (hi - lo) / 2;
        int up = NanoClr_RoundsAbove(digits, e10, sticky, mid);
        if (up == 2)
        {
            return guess; // unreachable: operands stay within a few binades of each other
        }
        if (up)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return lo;
}

static inline double NanoClr_StrToDouble(const char *s, char **end)
{
    char *stop;
    double candidate = NANOCLR_STRTOD_GUESS(s, &stop);
    const char *p = s;
    if (end)
    {
        *end = stop;
    }

    while (*p == ' ' || (unsigned)(*p - '\t') < 5)
    {
        p++;
    }
    int negative = *p == '-';
    if (*p == '+' || *p == '-')
    {
        p++;
    }
    if (!((unsigned)(*p - '0') < 10 || (*p == '.' && (unsigned)(p[1] - '0') < 10)) ||
        (*p == '0' && (p[1] == 'x' || p[1] == 'X')))
    {
        return candidate; // hex, inf, nan or nothing parsed
    }

    // value = digits * 10^e10, exactly unless sticky (nonzero digits dropped past NANOCLR_STRTOD_DIGITS)
    NanoClr_BigInt digits;
    NanoClr_BigSet(&digits, 0);
    int kept = 0, e10 = 0, sticky = 0, fraction = 0;
    uint32_t chunk = 0, chunkScale = 1;
    for (; p < stop && *p != 'e' && *p != 'E'; p++)
    {
        if (*p == '.')
        {
            fraction = 1;
            continue;
        }
        int d = *p - '0';
        if (kept == 0 && d == 0)
        {
            e10 -= fraction;
        }
        else if (kept < NANOCLR_STRTOD_DIGITS)
        {
            chunk = chunk * 10 + (uint32_t)d;
            chunkScale *= 10;
            if (chunkScale == 1000000000)
            {
                NanoClr_BigMulAdd(&digits, chunkScale, chunk);
                chunk = 0;
                chunkScale = 1;
            }
            kept++;
            e10 -= fraction;
        }
        else
        {
            e10 += !fraction;
            sticky |= d != 0;
        }
    }
    NanoClr_BigMulAdd(&digits, chunkScale, chunk);
    if (p < stop)
    {
        int expNegative = *++p == '-', exponent = 0;
        if (*p == '+' || *p == '-')
        {
            p++;
        }
        for (; p < stop; p++)
        {
            exponent = exponent < 100000000 ? exponent * 10 + (*p - '0') : exponent;
        }
        e10 += expNegative ? -exponent : exponent;
    }
    if (kept == 0)
    {
        return negative ? -0.0 : 0.0;
    }
    if (!digits.ok)
    {
        return candidate; // unreachable: 800 digits fit in 84 words
    }

    // Work on the magnitude's bits: for x >= 0, bits + 1 is the next double up (DBL_MAX + 1 is +inf).
    uint64_t bits;
    memcpy(&bits, &candidate, sizeof bits);
    bits &= ~(1ULL << 63);

    // value is in [10^(magnitude-1), 10^magnitude): at least 1e309 overflows, below 1e-324 is under half of 5e-324
    int magnitude = e10 + kept;
    if (magnitude > 309)
    {
        bits = NANOCLR_STRTOD_INF;
    }
    else if (magnitude < -323)
    {
        bits = 0;
    }
    else
    {
        bits = NanoClr_RoundDecimal(&digits, e10, sticky, magnitude, bits);
    }

    double result;
    bits |= (uint64_t)negative << 63;
    memcpy(&result, &bits, sizeof result);
    return result;
}

#endif // NANOCLR_STRTODOUBLE_H
