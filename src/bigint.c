/* Arbitrary-precision signed integers (numeric tower stage 2).
   Little-endian base-2^32 limbs, stored as a heap GC object. */
#include "glowlang.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
/* The number of zero bits above the highest set bit; x is not 0. */
static int __builtin_clz(uint32_t x) {
    unsigned long at;
    _BitScanReverse(&at, x);
    return 31 - (int)at;
}
#endif

static BigInt* bigint_alloc(int nlimbs, int neg) {
    if (nlimbs < 1) nlimbs = 1;
    BigInt *b = (BigInt*)gc_alloc(sizeof(BigInt) + (size_t)nlimbs * sizeof(uint32_t), OBJ_BIGINT);
    b->neg = neg ? 1 : 0;
    b->nlimbs = nlimbs;
    for (int i = 0; i < nlimbs; i++) b->limbs[i] = 0;
    return b;
}

static void bigint_normalize(BigInt *b) {
    int i = b->nlimbs - 1;
    while (i > 0 && b->limbs[i] == 0) i--;
    b->nlimbs = i + 1;
    if (b->nlimbs == 1 && b->limbs[0] == 0) b->neg = 0;
}

BigInt* bigint_from_int64(int64_t v) {
    if (v == 0) { BigInt *b = bigint_alloc(1, 0); b->limbs[0] = 0; return b; }
    int neg = v < 0;
    /* The magnitude, computed in unsigned arithmetic so INT64_MIN is safe.
       (It used to take the two's-complement bits as the magnitude, so every
       negative big integer built from an int64 was wrong.) */
    uint64_t u = neg ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    uint32_t limbs[2];
    limbs[0] = (uint32_t)(u & 0xFFFFFFFFu);
    limbs[1] = (uint32_t)(u >> 32);
    int n = limbs[1] ? 2 : 1;
    BigInt *b = bigint_alloc(n, neg);
    for (int i = 0; i < n; i++) b->limbs[i] = limbs[i];
    bigint_normalize(b);
    return b;
}

BigInt* bigint_from_string(const char *s) {
    while (*s == ' ' || *s == '+' || *s == '-') { if (*s == '-') break; s++; }
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    size_t digits = 0;
    while (s[digits] >= '0' && s[digits] <= '9') digits++;
    BigInt *b = bigint_alloc((int)(digits / 9) + 1, neg);   /* 10^9 < 2^32 */
    int n = 1;   /* limbs in use */
    for (size_t i = 0; i < digits; ) {
        uint32_t ten = 1;
        uint64_t carry = 0;
        do { carry = carry * 10 + (uint64_t)(s[i++] - '0'); ten *= 10; } while (i < digits && ten < 1000000000u);
        for (int k = 0; k < n; k++) {
            uint64_t cur = (uint64_t)b->limbs[k] * ten + carry;
            b->limbs[k] = (uint32_t)cur;
            carry = cur >> 32;
        }
        if (carry) b->limbs[n++] = (uint32_t)carry;
    }
    bigint_normalize(b);
    return b;
}

int bigint_cmp(BigInt *a, BigInt *b) {
    if (a->neg != b->neg) return a->neg ? -1 : 1;
    int r = 0;
    int n = a->nlimbs > b->nlimbs ? a->nlimbs : b->nlimbs;
    for (int i = n - 1; i >= 0; i--) {
        uint32_t av = i < a->nlimbs ? a->limbs[i] : 0;
        uint32_t bv = i < b->nlimbs ? b->limbs[i] : 0;
        if (av != bv) { r = av > bv ? 1 : -1; break; }
    }
    return a->neg ? -r : r;
}

static BigInt* bi_uadd(const BigInt *a, const BigInt *b, int neg) {
    int n = (a->nlimbs > b->nlimbs ? a->nlimbs : b->nlimbs) + 1;
    BigInt *r = bigint_alloc(n, neg);
    uint64_t carry = 0;
    for (int i = 0; i < n; i++) {
        uint64_t av = i < a->nlimbs ? a->limbs[i] : 0;
        uint64_t bv = i < b->nlimbs ? b->limbs[i] : 0;
        uint64_t s = av + bv + carry;
        r->limbs[i] = (uint32_t)(s & 0xFFFFFFFFu);
        carry = s >> 32;
    }
    bigint_normalize(r);
    return r;
}

static BigInt* bi_usub(const BigInt *a, const BigInt *b, int neg) {
    int n = a->nlimbs;
    BigInt *r = bigint_alloc(n, neg);
    int64_t borrow = 0;
    for (int i = 0; i < n; i++) {
        int64_t d = (int64_t)a->limbs[i] - (int64_t)(i < b->nlimbs ? b->limbs[i] : 0) - borrow;
        if (d < 0) { d += 0x100000000LL; borrow = 1; } else borrow = 0;
        r->limbs[i] = (uint32_t)d;
    }
    bigint_normalize(r);
    return r;
}

/* Compare magnitudes |a| and |b|. */
static int bi_ucmp(const BigInt *a, const BigInt *b) {
    int n = a->nlimbs > b->nlimbs ? a->nlimbs : b->nlimbs;
    for (int i = n - 1; i >= 0; i--) {
        uint32_t av = i < a->nlimbs ? a->limbs[i] : 0;
        uint32_t bv = i < b->nlimbs ? b->limbs[i] : 0;
        if (av != bv) return av > bv ? 1 : -1;
    }
    return 0;
}

/* With opposite signs (add) or equal signs (sub) the result is the larger
   magnitude minus the smaller, which needs a magnitude comparison: a signed
   one got e.g. (-5) - (-3) and 5 + (-7) wrong. */
BigInt* bigint_add(BigInt *a, BigInt *b) {
    if (a->neg == b->neg) return bi_uadd(a, b, a->neg);
    if (bi_ucmp(a, b) >= 0) return bi_usub(a, b, a->neg);
    return bi_usub(b, a, b->neg);
}

BigInt* bigint_sub(BigInt *a, BigInt *b) {
    if (a->neg != b->neg) return bi_uadd(a, b, a->neg);
    if (bi_ucmp(a, b) >= 0) return bi_usub(a, b, a->neg);
    return bi_usub(b, a, !a->neg);
}


/* Floor division of big integers: q = floor(a / b), r = a - q*b (r has the
   sign of b, as in Python). b must not be 0; q or r may be NULL. Long division
   on the magnitudes in 32-bit digits (Knuth, The Art of Computer Programming,
   volume 2, algorithm 4.3.1 D). */
void bigint_floor_divmod(BigInt *a, BigInt *b, BigInt **q, BigInt **r) {
    int na = a->nlimbs, nb = b->nlimbs;
    int nu = (na > nb ? na : nb) + 1;
    uint32_t small[64];
    size_t need = (size_t)nu + (size_t)nb + (size_t)na;
    uint32_t *u = need <= 64 ? small : malloc(need * sizeof(uint32_t));
    if (!u) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    memset(u, 0, need * sizeof(uint32_t));
    uint32_t *v = u + nu, *qm = v + nb;   /* u: what is left of a; qm: the quotient */
    if (nb == 1) {
        uint64_t left = 0;
        for (int i = na - 1; i >= 0; i--) {
            uint64_t cur = left << 32 | a->limbs[i];
            qm[i] = (uint32_t)(cur / b->limbs[0]);
            left = cur % b->limbs[0];
        }
        u[0] = (uint32_t)left;
    } else {
        /* Shifted so that the divisor's top bit is set: then the digit guessed
           from the top digits is at most 2 too large. */
        int sh = __builtin_clz(b->limbs[nb - 1]);
        for (int i = nb - 1; i >= 0; i--) v[i] = (uint32_t)(((uint64_t)b->limbs[i] << 32 | (i ? b->limbs[i - 1] : 0)) >> (32 - sh));
        for (int i = na; i >= 0; i--) u[i] = (uint32_t)(((uint64_t)(i < na ? a->limbs[i] : 0) << 32 | (i ? a->limbs[i - 1] : 0)) >> (32 - sh));
        for (int k = na - nb; k >= 0; k--) {
            uint64_t top = (uint64_t)u[k + nb] << 32 | u[k + nb - 1];
            uint64_t guess = top / v[nb - 1], left = top % v[nb - 1];
            while (guess >> 32 || guess * v[nb - 2] > (left << 32 | u[k + nb - 2])) {
                guess--;
                left += v[nb - 1];
                if (left >> 32) break;
            }
            uint64_t carry = 0;
            int64_t borrow = 0;
            for (int i = 0; i <= nb; i++) {
                uint64_t part = (i < nb ? guess * v[i] : 0) + carry;
                carry = part >> 32;
                int64_t d = (int64_t)u[k + i] - (int64_t)(part & 0xFFFFFFFFu) - borrow;
                borrow = d < 0;
                u[k + i] = (uint32_t)d;
            }
            if (borrow) {   /* the guess was still 1 too large: add the divisor back */
                guess--;
                carry = 0;
                for (int i = 0; i <= nb; i++) {
                    carry += (uint64_t)u[k + i] + (i < nb ? v[i] : 0);
                    u[k + i] = (uint32_t)carry;
                    carry >>= 32;
                }
            }
            qm[k] = (uint32_t)guess;
        }
        for (int i = 0; i < nb; i++) u[i] = (uint32_t)(((uint64_t)u[i + 1] << 32 | u[i]) >> sh);
    }
    int exact = 1;
    for (int i = 0; i < nb; i++) if (u[i]) { exact = 0; break; }
    /* The digits round toward zero; floor goes one further down. */
    int down = !exact && a->neg != b->neg;
    if (q) {
        BigInt *qq = bigint_alloc(na, a->neg != b->neg);
        memcpy(qq->limbs, qm, (size_t)na * sizeof(uint32_t));
        bigint_normalize(qq);
        *q = down ? bigint_sub(qq, bigint_from_int64(1)) : qq;
    }
    if (r) {
        BigInt *rr = bigint_alloc(nb, a->neg);
        memcpy(rr->limbs, u, (size_t)nb * sizeof(uint32_t));
        bigint_normalize(rr);
        *r = down ? bigint_add(rr, b) : rr;
    }
    if (u != small) free(u);
}

BigInt* bigint_negate(BigInt *a) {
    BigInt *r = bigint_alloc(a->nlimbs, !a->neg);
    for (int i = 0; i < a->nlimbs; i++) r->limbs[i] = a->limbs[i];
    bigint_normalize(r);
    return r;
}

/* Numbers are multiplied in the widest words whose product the compiler has a
   type for. Two limbs are one 64-bit word on a little-endian machine. */
#if defined(__SIZEOF_INT128__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
typedef uint64_t Word;
typedef unsigned __int128 Product;
#else
typedef uint32_t Word;
typedef uint64_t Product;
#endif
#define WORD_LIMBS ((int)(sizeof(Word) / sizeof(uint32_t)))

/* Word k of x; above the last limb its bits are 0. */
static inline Word bi_word(const BigInt *x, int k) {
    Word w = 0;
    int left = x->nlimbs - k * WORD_LIMBS;
    memcpy(&w, x->limbs + k * WORD_LIMBS, left < WORD_LIMBS ? sizeof(uint32_t) : sizeof w);
    return w;
}

BigInt* bigint_mul(BigInt *a, BigInt *b) {
    if (a->nlimbs < b->nlimbs) { BigInt *t = a; a = b; b = t; }   /* the longer one in the inner loop */
    int na = (a->nlimbs + WORD_LIMBS - 1) / WORD_LIMBS, nb = (b->nlimbs + WORD_LIMBS - 1) / WORD_LIMBS;
    BigInt *r = bigint_alloc((na + nb) * WORD_LIMBS, a->neg ^ b->neg);
    Word top = bi_word(a, na - 1);
    for (int i = 0; i < nb; i++) {
        Word bi = bi_word(b, i), carry = 0, at, w;
        uint32_t *to = r->limbs + i * WORD_LIMBS;
        for (int j = 0; j < na; j++, to += WORD_LIMBS) {
            if (j < na - 1) memcpy(&w, a->limbs + j * WORD_LIMBS, sizeof w);
            else w = top;
            memcpy(&at, to, sizeof at);
            Product cur = (Product)w * bi + at + carry;
            at = (Word)cur;
            memcpy(to, &at, sizeof at);
            carry = (Word)(cur >> (8 * sizeof(Word)));
        }
        memcpy(to, &carry, sizeof carry);
    }
    bigint_normalize(r);
    return r;
}

int bigint_fits_int64(BigInt *b, int64_t *out) {
    if (b->nlimbs > 2) return 0;
    uint64_t u = 0;
    if (b->nlimbs >= 1) u |= (uint64_t)b->limbs[0];
    if (b->nlimbs >= 2) u |= (uint64_t)b->limbs[1] << 32;
    if (b->neg) {
        if (u > 0x8000000000000000ULL) return 0;
        *out = (u == 0x8000000000000000ULL) ? INT64_MIN : -(int64_t)u;
    } else {
        if (u > 0x7FFFFFFFFFFFFFFFULL) return 0;
        *out = (int64_t)u;
    }
    return 1;
}

double bigint_to_double(BigInt *b) {
    int64_t i;
    if (bigint_fits_int64(b, &i)) return (double)i;
    /* The top 64 bits, the lowest of them also set when any bit below them is,
       round to the nearest double as the whole number would. */
    int n = b->nlimbs, sh = __builtin_clz(b->limbs[n - 1]);
    uint64_t top = (uint64_t)b->limbs[n - 1] << 32 | b->limbs[n - 2];
    uint32_t below = n > 2 ? b->limbs[n - 3] : 0;
    int rest = (uint32_t)((uint64_t)below << sh) != 0;
    for (int k = 0; k < n - 3 && !rest; k++) rest = b->limbs[k] != 0;
    top = top << sh | (uint64_t)below >> (32 - sh) | (uint64_t)rest;
    double d = ldexp((double)top, (n - 2) * 32 - sh);
    return b->neg ? -d : d;
}

/* Divides the wl limbs of w by 10^9 times over, in one pass: each division
   takes the digit of the one before, so the processor works on them together. */
static inline void bi_by_billions(uint32_t *w, int wl, uint64_t *rem, int times) {
    for (int i = wl - 1; i >= 0; i--) {
        uint64_t d = w[i];
        for (int k = 0; k < times; k++) {
            uint64_t cur = rem[k] << 32 | d;
            d = cur / 1000000000u;
            rem[k] = cur - d * 1000000000u;
        }
        w[i] = (uint32_t)d;
    }
}

char* bigint_to_new_string(BigInt *b) {
    if (b->nlimbs == 1 && b->limbs[0] == 0) {
        char *s = (char*)glow_must(malloc(2));
        s[0] = '0'; s[1] = '\0';
        return s;
    }
    /* Worst-case decimal length is nlimbs*10 (2^32 < 10^10), and the last
       pass may add zeros. */
    size_t cap = (size_t)b->nlimbs * 10 + 4 * 9 + 2;
    char *buf = (char*)glow_must(malloc(cap + 1));
    uint32_t *w = (uint32_t*)glow_must(malloc(sizeof(uint32_t) * (size_t)b->nlimbs));
    int wl = b->nlimbs;
    for (int i = 0; i < wl; i++) w[i] = b->limbs[i];
    int tlen = 0;
    while (!(wl == 1 && w[0] == 0)) {
        uint64_t rem[4] = {0};
        int times = wl > 4 ? 4 : 1;   /* a short number is over before four pay off */
        if (times == 4) bi_by_billions(w, wl, rem, 4);
        else bi_by_billions(w, wl, rem, 1);
        while (wl > 1 && w[wl - 1] == 0) wl--;
        int last = wl == 1 && w[0] == 0;
        for (int k = 0; k < times; k++)
            for (int n = 0; last && k == times - 1 ? rem[k] != 0 : n < 9; n++, rem[k] /= 10) buf[tlen++] = (char)('0' + (int)(rem[k] % 10));
    }
    while (buf[tlen - 1] == '0') tlen--;
    free(w);
    for (int i = 0, j = tlen - 1; i < j; i++, j--) {
        char c = buf[i]; buf[i] = buf[j]; buf[j] = c;
    }
    if (b->neg) {
        memmove(buf + 1, buf, (size_t)tlen);
        buf[0] = '-';
        tlen++;
    }
    buf[tlen] = '\0';
    return buf;
}

/* 2 ** n (n >= 0). */
BigInt* bigint_pow2(int64_t n) {
    BigInt *b = bigint_alloc((int)(n / 32) + 1, 0);
    b->limbs[n / 32] = (uint32_t)1 << (n % 32);
    return b;
}

/* a's two's-complement form in n limbs (n is more than a needs, so the top
   limb holds only sign bits). */
static void bi_twos(const BigInt *a, uint32_t *out, int n) {
    for (int i = 0; i < n; i++) out[i] = i < a->nlimbs ? a->limbs[i] : 0;
    if (a->neg) {
        uint64_t carry = 1;
        for (int i = 0; i < n; i++) {
            uint64_t t = (uint64_t)(uint32_t)~out[i] + carry;
            out[i] = (uint32_t)t;
            carry = t >> 32;
        }
    }
}

/* a & b, a | b or a ^ b (op is '&', '|' or '^'), the way Python does it:
   a negative number behaves as two's complement with endless sign bits. */
BigInt* bigint_bitop(BigInt *a, BigInt *b, char op) {
    int n = (a->nlimbs > b->nlimbs ? a->nlimbs : b->nlimbs) + 1;
    uint32_t *x = glow_must(malloc(sizeof(uint32_t) * (size_t)n * 2));
    uint32_t *y = x + n;
    bi_twos(a, x, n);
    bi_twos(b, y, n);
    for (int i = 0; i < n; i++)
        x[i] = op == '&' ? (x[i] & y[i]) : op == '|' ? (x[i] | y[i]) : (x[i] ^ y[i]);
    int neg = (int)(x[n - 1] >> 31);
    BigInt *r = bigint_alloc(n, neg);
    if (neg) {
        uint64_t carry = 1;
        for (int i = 0; i < n; i++) {
            uint64_t t = (uint64_t)(uint32_t)~x[i] + carry;
            r->limbs[i] = (uint32_t)t;
            carry = t >> 32;
        }
    } else {
        for (int i = 0; i < n; i++) r->limbs[i] = x[i];
    }
    free(x);
    bigint_normalize(r);
    return r;
}
