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

/* Numbers are added and multiplied in the widest words whose product the
   compiler has a type for. Two limbs are one 64-bit word on a little-endian machine. */
#if defined(__SIZEOF_INT128__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
typedef uint64_t Word;
typedef unsigned __int128 Product;
#else
typedef uint32_t Word;
typedef uint64_t Product;
#endif
#define WORD_LIMBS ((int)(sizeof(Word) / sizeof(uint32_t)))

/* A number whose limbs are still to be written. */
static BigInt* bigint_new(int nlimbs, int neg) {
    BigInt *b = (BigInt*)gc_alloc(sizeof(BigInt) + (size_t)nlimbs * sizeof(uint32_t), OBJ_BIGINT);
    b->neg = neg ? 1 : 0;
    b->nlimbs = nlimbs;
    return b;
}

static BigInt* bigint_alloc(int nlimbs, int neg) {
    if (nlimbs < 1) nlimbs = 1;
    BigInt *b = bigint_new(nlimbs, neg);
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
    if (a->nlimbs < b->nlimbs) { const BigInt *t = a; a = b; b = t; }
    int na = a->nlimbs, nb = b->nlimbs, i = 0;
    BigInt *r = bigint_new(na + 1, neg);
    Word carry = 0;
    for (; i + WORD_LIMBS <= nb; i += WORD_LIMBS) {
        Word x, y;
        memcpy(&x, a->limbs + i, sizeof x);
        memcpy(&y, b->limbs + i, sizeof y);
        Word s = x + y, all = s + carry;
        carry = (Word)((s < x) | (all < s));
        memcpy(r->limbs + i, &all, sizeof all);
    }
    for (; i < na && (i < nb || carry); i++) {
        uint64_t s = (uint64_t)a->limbs[i] + (i < nb ? b->limbs[i] : 0) + carry;
        r->limbs[i] = (uint32_t)s;
        carry = (Word)(s >> 32);
    }
    memcpy(r->limbs + i, a->limbs + i, (size_t)(na - i) * sizeof(uint32_t));
    r->limbs[na] = (uint32_t)carry;
    bigint_normalize(r);
    return r;
}

/* |a| - |b|, where |a| is not the smaller one. */
static BigInt* bi_usub(const BigInt *a, const BigInt *b, int neg) {
    int na = a->nlimbs, nb = b->nlimbs, i = 0;
    BigInt *r = bigint_new(na, neg);
    Word borrow = 0;
    for (; i + WORD_LIMBS <= nb; i += WORD_LIMBS) {
        Word x, y;
        memcpy(&x, a->limbs + i, sizeof x);
        memcpy(&y, b->limbs + i, sizeof y);
        Word d = x - y, all = d - borrow;
        borrow = (Word)((x < y) | (d < borrow));
        memcpy(r->limbs + i, &all, sizeof all);
    }
    for (; i < na && (i < nb || borrow); i++) {
        uint64_t d = (uint64_t)a->limbs[i] - (i < nb ? b->limbs[i] : 0) - borrow;
        r->limbs[i] = (uint32_t)d;
        borrow = (Word)(d >> 63);
    }
    memcpy(r->limbs + i, a->limbs + i, (size_t)(na - i) * sizeof(uint32_t));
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


BigInt* bigint_negate(BigInt *a) {
    BigInt *r = bigint_alloc(a->nlimbs, !a->neg);
    for (int i = 0; i < a->nlimbs; i++) r->limbs[i] = a->limbs[i];
    bigint_normalize(r);
    return r;
}

/* Word k of x; above the last limb its bits are 0. */
static inline Word bi_word(const BigInt *x, int k) {
    Word w = 0;
    int left = x->nlimbs - k * WORD_LIMBS;
    memcpy(&w, x->limbs + k * WORD_LIMBS, left < WORD_LIMBS ? sizeof(uint32_t) : sizeof w);
    return w;
}

/* r += x for n words of x; returns the carry. */
static Word words_add(Word *r, const Word *x, int n) {
    Word carry = 0;
    for (int i = 0; i < n; i++) {
        Word s = r[i] + x[i], all = s + carry;
        carry = (Word)((s < x[i]) | (all < s));
        r[i] = all;
    }
    return carry;
}

/* r = |x - y| for nx words of x and ny of y (nx - ny is 0 or 1); returns 1 when y is larger. */
static int words_distance(Word *r, const Word *x, int nx, const Word *y, int ny) {
    int i = nx - 1, less = 0;
    while (i >= 0 && x[i] == (i < ny ? y[i] : 0)) i--;
    if (i >= 0 && i < ny && x[i] < y[i]) less = 1;
    Word borrow = 0;
    for (i = 0; i < nx; i++) {
        Word p = x[i], q = i < ny ? y[i] : 0;
        if (less) { Word t = p; p = q; q = t; }
        Word d = p - q;
        r[i] = d - borrow;
        borrow = (Word)((p < q) | (d < borrow));
    }
    return less;
}

enum { KARATSUBA_WORDS = 40 };   /* from this many words on three half-size products are faster than four */

/* r = x * y, r of nx + ny words. */
static void words_mul_short(Word *r, const Word *x, int nx, const Word *y, int ny) {
    memset(r, 0, (size_t)nx * sizeof(Word));
    for (int i = 0; i < ny; i++) {
        Word carry = 0;
        for (int j = 0; j < nx; j++) {
            Product cur = (Product)x[j] * y[i] + r[i + j] + carry;
            r[i + j] = (Word)cur;
            carry = (Word)(cur >> (8 * sizeof(Word)));
        }
        r[i + nx] = carry;
    }
}

/* r = x * y for n words each, by Karatsuba's method: with x = x1 B + x0 and
   y = y1 B + y0, the middle part x1 y0 + x0 y1 is
   x0 y0 + x1 y1 - (x0 - x1)(y0 - y1). t is room for 2 n + 128 words. */
static void words_mul(Word *r, const Word *x, const Word *y, int n, Word *t) {
    if (n < KARATSUBA_WORDS) { words_mul_short(r, x, n, y, n); return; }
    int lo = (n + 1) / 2, hi = n - lo;
    Word *more = t + 2 * lo + 1;
    int minus = words_distance(r, x, lo, x + lo, hi) == words_distance(r + lo, y, lo, y + lo, hi);
    words_mul(t, r, r + lo, lo, more);
    t[2 * lo] = 0;
    words_mul(r, x, y, lo, more);
    words_mul(r + 2 * lo, x + lo, y + lo, hi, more);
    if (minus) {   /* t = -t, the word above it included: the sum below is not negative */
        Word carry = 1;
        for (int i = 0; i <= 2 * lo; i++) { t[i] = ~t[i] + carry; carry = carry && !t[i]; }
    }
    t[2 * lo] += words_add(t, r, 2 * lo);
    Word carry = words_add(t, r + 2 * lo, 2 * hi);
    for (int i = 2 * hi; carry && i <= 2 * lo; i++) carry = ++t[i] == 0;
    carry = words_add(r + lo, t, 2 * lo + 1);
    for (int i = 3 * lo + 1; carry && i < 2 * n; i++) carry = ++r[i] == 0;
}

/* The la + lb limbs of a * b into r, la >= lb. Returns 0 when there is no
   memory for it. */
static int limbs_mul(uint32_t *r, const uint32_t *a, int la, const uint32_t *b, int lb) {
    int na = (la + WORD_LIMBS - 1) / WORD_LIMBS, nb = (lb + WORD_LIMBS - 1) / WORD_LIMBS;
    size_t all = (size_t)na + nb;
    Word *x = calloc(2 * all + (size_t)5 * nb + 128, sizeof(Word));
    if (!x) return 0;
    Word *y = x + na, *to = y + nb, *part = to + all, *t = part + 2 * nb;
    memcpy(x, a, (size_t)la * sizeof(uint32_t));
    memcpy(y, b, (size_t)lb * sizeof(uint32_t));
    for (int at = 0; at < na; at += nb) {   /* the longer one in pieces of the other's length */
        int n = na - at < nb ? na - at : nb;
        if (n == nb) words_mul(part, x + at, y, nb, t);
        else {
            memcpy(t, x + at, (size_t)n * sizeof(Word));
            memset(t + n, 0, (size_t)(nb - n) * sizeof(Word));
            if (n < KARATSUBA_WORDS) words_mul_short(part, y, nb, t, n);
            else words_mul(part, t, y, nb, t + nb);
        }
        Word carry = words_add(to + at, part, n + nb);
        for (int i = at + n + nb; carry; i++) carry = ++to[i] == 0;
    }
    memcpy(r, to, ((size_t)la + lb) * sizeof(uint32_t));
    free(x);
    return 1;
}

BigInt* bigint_mul(BigInt *a, BigInt *b) {
    if (a->nlimbs < b->nlimbs) { BigInt *t = a; a = b; b = t; }   /* the longer one in the inner loop */
    int na = (a->nlimbs + WORD_LIMBS - 1) / WORD_LIMBS, nb = (b->nlimbs + WORD_LIMBS - 1) / WORD_LIMBS;
    BigInt *r = bigint_alloc((na + nb) * WORD_LIMBS, a->neg ^ b->neg);
    if (nb >= KARATSUBA_WORDS && limbs_mul(r->limbs, a->limbs, a->nlimbs, b->limbs, b->nlimbs)) { bigint_normalize(r); return r; }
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

/* u -= x, for n limbs of u and nx of x (nx <= n); returns the borrow. */
static uint32_t limbs_sub(uint32_t *u, int n, const uint32_t *x, int nx) {
    uint64_t borrow = 0;
    for (int i = 0; i < n && (i < nx || borrow); i++) {
        uint64_t d = (uint64_t)u[i] - (i < nx ? x[i] : 0) - borrow;
        u[i] = (uint32_t)d;
        borrow = d >> 63;
    }
    return (uint32_t)borrow;
}

enum { DIVIDE_LIMBS = 80 };   /* from this many limbs in the quotient on, dividing by halves is faster */

static uint32_t limbs_divide(uint32_t *q, uint32_t *u, int m, const uint32_t *v, int n);

/* limbs_divide by the top n - k limbs of v first: the quotient is then a little
   too large at most, which shows when the low k limbs times it are taken off. */
static uint32_t limbs_divide_top(uint32_t *q, uint32_t *u, int m, const uint32_t *v, int n, int k) {
    uint32_t over = limbs_divide(q, u + k, m, v + k, n - k);
    uint32_t *low = glow_must(malloc((size_t)(m + k) * sizeof(uint32_t)));
    if (m < k ? !limbs_mul(low, v, k, q, m) : !limbs_mul(low, q, m, v, k)) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    uint32_t borrow = limbs_sub(u, n, low, m + k);
    free(low);
    if (over) borrow += limbs_sub(u + m, n - m, v, k);
    while (borrow) {
        uint32_t one = 1;
        over -= limbs_sub(q, m, &one, 1);
        uint64_t carry = 0;
        for (int i = 0; i < n; i++) { carry += (uint64_t)u[i] + v[i]; u[i] = (uint32_t)carry; carry >>= 32; }
        borrow -= (uint32_t)carry;
    }
    return over;
}

/* Divides u, of m + n limbs, by v, of n limbs with the top bit set: the m limbs
   of the quotient go to q, the remainder stays in the low n limbs of u, and the
   quotient's limb above q, 0 or 1, is returned. Short ones digit by digit
   (Knuth, The Art of Computer Programming, volume 2, algorithm 4.3.1 D), long
   ones in halves (Burnikel and Ziegler, Fast Recursive Division). */
static uint32_t limbs_divide(uint32_t *q, uint32_t *u, int m, const uint32_t *v, int n) {
    int at = n - 1;
    while (at > 0 && u[m + at] == v[at]) at--;
    uint32_t over = u[m + at] >= v[at];
    if (over) limbs_sub(u + m, n, v, n);
    if (m < DIVIDE_LIMBS || n < DIVIDE_LIMBS) {
        for (int k = m - 1; k >= 0; k--) {
            uint64_t top = (uint64_t)u[k + n] << 32 | u[k + n - 1];
            uint64_t guess = top / v[n - 1], left = top % v[n - 1];
            while (guess >> 32 || guess * v[n - 2] > (left << 32 | u[k + n - 2])) {
                guess--;
                left += v[n - 1];
                if (left >> 32) break;
            }
            uint64_t carry = 0;
            int64_t borrow = 0;
            for (int i = 0; i <= n; i++) {
                uint64_t part = (i < n ? guess * v[i] : 0) + carry;
                carry = part >> 32;
                int64_t d = (int64_t)u[k + i] - (int64_t)(part & 0xFFFFFFFFu) - borrow;
                borrow = d < 0;
                u[k + i] = (uint32_t)d;
            }
            if (borrow) {   /* the guess was still 1 too large: add the divisor back */
                guess--;
                carry = 0;
                for (int i = 0; i <= n; i++) {
                    carry += (uint64_t)u[k + i] + (i < n ? v[i] : 0);
                    u[k + i] = (uint32_t)carry;
                    carry >>= 32;
                }
            }
            q[k] = (uint32_t)guess;
        }
    } else if (m > n) {
        for (int left = m; left > 0; ) {
            int part = left < n ? left : n;
            left -= part;
            limbs_divide(q + left, u + left, part, v, n);
        }
    } else if (m < n) {
        limbs_divide_top(q, u, m, v, n, n - m);
    } else {
        int k = n / 2;
        limbs_divide_top(q + k, u + k, n - k, v, n, k);
        limbs_divide_top(q, u, k, v, n, k);
    }
    return over;
}

/* Floor division of big integers: q = floor(a / b), r = a - q*b (r has the
   sign of b, as in Python). b must not be 0; q or r may be NULL. */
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
        if (na >= nb) limbs_divide(qm, u, na - nb + 1, v, nb);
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
