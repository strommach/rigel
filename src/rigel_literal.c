/*
 * rigel_literal.c - High-speed portable C99 literal substring search.
 *
 * Strategy:
 *   1. Case-sensitive: pick the statistically rarest byte in the needle and
 *      scan with libc memchr() (which uses hardware SIMD on modern platforms),
 *      then verify boundary bytes and memcmp().
 *   2. Case-insensitive:
 *      - If the rarest byte is non-alphabetic (punctuation, digit, etc.),
 *        still use hardware-accelerated memchr() + ASCII case-fold verify.
 *      - For 1-byte alphabetic needles, use branchless (b | 0x20) == lower.
 *      - Otherwise use Boyer-Moore-Horspool with a case-folded 256-byte skip
 *        table so the skip loop performs zero case conversions.
 */

#include "rigel_internal.h"
#include <stdlib.h>
#include <string.h>

/* Approximate byte frequency rank for English text and source code
 * (lower value = rarer byte, preferred as memchr anchor).
 */
static const uint8_t RIGEL_BYTE_FREQ[256] = {
    /* 0x00 - 0x0F */ 10,  2,  2,  2,  2,  2,  2,  2,  2, 80,220,  2,  2, 60,  2,  2,
    /* 0x10 - 0x1F */  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,
    /* 0x20 - 0x2F */255, 20, 70, 30, 15, 18, 25, 45, 85, 85, 40, 30, 95, 75,110, 65,
    /* 0x30 - 0x3F */ 90, 75, 65, 55, 50, 50, 48, 45, 48, 50, 70, 65, 45, 75, 45, 18,
    /* 0x40 - 0x4F */ 15, 55, 35, 50, 45, 60, 40, 35, 35, 55, 18, 22, 45, 45, 50, 50,
    /* 0x50 - 0x5F */ 45, 12, 50, 55, 55, 35, 22, 30, 20, 25, 12, 45, 30, 45, 15,120,
    /* 0x60 - 0x6F */ 12,215, 95,145,165,245,115,110,150,210, 25, 65,170,130,210,205,
    /* 0x70 - 0x7F */125, 18,200,205,225,145, 75,105, 45,115, 22, 55, 25, 55, 15,  2,
    /* 0x80 - 0xFF */  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
                       4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4
};

static inline bool rigel_is_ascii_alpha(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Compare hay[0..len) against already-lowercased needle[0..len) */
static inline bool rigel_eq_icase(const uint8_t *hay, const uint8_t *needle_lower, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (rigel_ascii_lower(hay[i]) != needle_lower[i]) {
            return false;
        }
    }
    return true;
}

rigel_status_t rigel_lit_init(rigel_lit_t *lit, const char *pat, size_t len, bool icase) {
    memset(lit, 0, sizeof(*lit));
    lit->len = len;
    lit->icase = icase;

    if (len == 0) {
        return RIGEL_OK;
    }

    lit->needle = (uint8_t *)malloc(len);
    if (!lit->needle) {
        return RIGEL_ERR_NOMEM;
    }

    for (size_t i = 0; i < len; i++) {
        uint8_t b = (uint8_t)pat[i];
        lit->needle[i] = icase ? rigel_ascii_lower(b) : b;
    }

    /* Choose rarest byte for memchr prefilter.
     * In icase mode, strongly prefer a non-alphabetic byte if one exists
     * because it lets us use exact single-byte SIMD memchr().
     */
    size_t best_idx = 0;
    unsigned int best_score = 1000u;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = lit->needle[i];
        unsigned int score = RIGEL_BYTE_FREQ[b];
        if (icase && rigel_is_ascii_alpha(b)) {
            score += 300u; /* Prefer non-alpha bytes when icase is enabled */
        }
        if (score < best_score) {
            best_score = score;
            best_idx = i;
        }
    }

    lit->rare_idx = best_idx;
    lit->rare_byte = lit->needle[best_idx];
    lit->rare_has_alt_case = icase && rigel_is_ascii_alpha(lit->rare_byte);

    /* Build Boyer-Moore-Horspool skip table */
    for (size_t i = 0; i < 256; i++) {
        lit->bmh_skip[i] = len;
    }
    for (size_t i = 0; i + 1 < len; i++) {
        size_t shift = len - 1 - i;
        uint8_t b = lit->needle[i];
        lit->bmh_skip[b] = shift;
        if (icase && rigel_is_ascii_alpha(b)) {
            lit->bmh_skip[rigel_ascii_upper(b)] = shift;
        }
    }

    return RIGEL_OK;
}

void rigel_lit_free(rigel_lit_t *lit) {
    if (!lit) {
        return;
    }
    free(lit->needle);
    memset(lit, 0, sizeof(*lit));
}

size_t rigel_lit_find(const rigel_lit_t *lit, const char *data, size_t len) {
    const size_t nlen = lit->len;
    if (nlen == 0) {
        return 0;
    }
    if (nlen > len) {
        return SIZE_MAX;
    }

    const uint8_t *hay = (const uint8_t *)data;
    const uint8_t *needle = lit->needle;

    /* Fast path 1: Case-sensitive search */
    if (!lit->icase) {
        if (nlen == 1) {
            const uint8_t *p = (const uint8_t *)memchr(hay, (int)needle[0], len);
            return p ? (size_t)(p - hay) : SIZE_MAX;
        }

        const size_t rare_idx = lit->rare_idx;
        const int rare_byte = (int)lit->rare_byte;
        const size_t tail_after_rare = nlen - 1 - rare_idx;
        const uint8_t first_b = needle[0];
        const uint8_t last_b = needle[nlen - 1];

        size_t pos = rare_idx;
        const size_t limit = len - tail_after_rare;

        while (pos < limit) {
            const uint8_t *p = (const uint8_t *)memchr(hay + pos, rare_byte, limit - pos);
            if (!p) {
                return SIZE_MAX;
            }
            size_t start = (size_t)(p - hay) - rare_idx;
            if (hay[start] == first_b &&
                hay[start + nlen - 1] == last_b &&
                (nlen <= 2 || memcmp(hay + start + 1, needle + 1, nlen - 2) == 0)) {
                return start;
            }
            pos = (size_t)(p - hay) + 1;
        }
        return SIZE_MAX;
    }

    /* Fast path 2: Case-insensitive 1-byte needle */
    if (nlen == 1) {
        uint8_t target = needle[0];
        if (!lit->rare_has_alt_case) {
            const uint8_t *p = (const uint8_t *)memchr(hay, (int)target, len);
            return p ? (size_t)(p - hay) : SIZE_MAX;
        }
        /* For ASCII 'a'..'z', (b | 0x20u) == target matches ONLY target and its uppercase. */
        for (size_t i = 0; i < len; i++) {
            if ((hay[i] | 0x20u) == target) {
                return i;
            }
        }
        return SIZE_MAX;
    }

    /* Fast path 3: Case-insensitive multi-byte with a non-alphabetic rare byte */
    if (!lit->rare_has_alt_case) {
        const size_t rare_idx = lit->rare_idx;
        const int rare_byte = (int)lit->rare_byte;
        const size_t tail_after_rare = nlen - 1 - rare_idx;
        const uint8_t first_b = needle[0];
        const uint8_t last_b = needle[nlen - 1];

        size_t pos = rare_idx;
        const size_t limit = len - tail_after_rare;

        while (pos < limit) {
            const uint8_t *p = (const uint8_t *)memchr(hay + pos, rare_byte, limit - pos);
            if (!p) {
                return SIZE_MAX;
            }
            size_t start = (size_t)(p - hay) - rare_idx;
            if (rigel_ascii_lower(hay[start]) == first_b &&
                rigel_ascii_lower(hay[start + nlen - 1]) == last_b &&
                (nlen <= 2 || rigel_eq_icase(hay + start + 1, needle + 1, nlen - 2))) {
                return start;
            }
            pos = (size_t)(p - hay) + 1;
        }
        return SIZE_MAX;
    }

    /* Fast path 4: Case-insensitive multi-byte purely alphabetic -> BMH */
    const size_t last = nlen - 1;
    const uint8_t last_b = needle[last];
    const size_t *skip = lit->bmh_skip;
    size_t i = 0;
    const size_t max_start = len - nlen;

    while (i <= max_start) {
        uint8_t c = hay[i + last];
        if ((c | 0x20u) == last_b && rigel_eq_icase(hay + i, needle, last)) {
            return i;
        }
        i += skip[c];
    }

    return SIZE_MAX;
}
