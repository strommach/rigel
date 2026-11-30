/*
 * rigel_internal.h - Internal data structures shared across core modules.
 */

#ifndef RIGEL_INTERNAL_H
#define RIGEL_INTERNAL_H

#include "rigel.h"

/* ---- ASCII helpers (branch-light, locale-independent C99) ---- */

static inline uint8_t rigel_ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
}

static inline uint8_t rigel_ascii_upper(uint8_t c) {
    return (c >= 'a' && c <= 'z') ? (uint8_t)(c - ('a' - 'A')) : c;
}

static inline bool rigel_is_word_byte(uint8_t c) {
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') ||
           (c == '_');
}

/* ---- Literal matcher (src/rigel_literal.c) ---- */

typedef struct {
    uint8_t *needle;        /* Original bytes (or lowercased when icase) */
    size_t len;
    bool icase;
    size_t rare_idx;        /* Index of rarest byte in needle for memchr prefilter */
    uint8_t rare_byte;      /* needle[rare_idx] */
    bool rare_has_alt_case; /* True if icase && rare_byte is ASCII letter */
    size_t bmh_skip[256];   /* Boyer-Moore-Horspool skip table */
} rigel_lit_t;

rigel_status_t rigel_lit_init(rigel_lit_t *lit, const char *pat, size_t len, bool icase);
void rigel_lit_free(rigel_lit_t *lit);

/* Find first occurrence of lit in data[0..len). Returns offset or SIZE_MAX if not found. */
size_t rigel_lit_find(const rigel_lit_t *lit, const char *data, size_t len);

/* ---- Regex NFA engine (src/rigel_regex.c) ---- */

typedef enum {
    RIGEL_OP_CHAR = 0,     /* Match single byte c (or case-folded if icase) */
    RIGEL_OP_ANY,          /* Match any byte except '\n' */
    RIGEL_OP_CLASS,        /* Match 256-bit character class bitmap */
    RIGEL_OP_BOL,          /* ^ start of line */
    RIGEL_OP_EOL,          /* $ end of line */
    RIGEL_OP_WORD_BOUND,   /* \b word boundary */
    RIGEL_OP_NOT_WORD_BOUND,/* \B non-word boundary */
    RIGEL_OP_SPLIT,        /* Epsilon branch to out1, out2 (priority order) */
    RIGEL_OP_JMP,          /* Unconditional epsilon jump to out1 */
    RIGEL_OP_MATCH         /* Accepting state */
} rigel_re_op_t;

typedef struct {
    uint32_t bits[8];      /* 256-bit lookup table */
} rigel_charset_t;

typedef struct {
    rigel_re_op_t op;
    uint8_t ch;            /* For RIGEL_OP_CHAR */
    bool icase;            /* For RIGEL_OP_CHAR */
    uint32_t class_idx;    /* For RIGEL_OP_CLASS */
    int32_t out1;          /* Next instruction index (-1 = none) */
    int32_t out2;          /* Second branch for RIGEL_OP_SPLIT (-1 = none) */
} rigel_re_inst_t;

typedef struct {
    rigel_re_inst_t *prog;
    size_t prog_len;
    rigel_charset_t *classes;
    size_t class_len;
    bool icase;
    bool anchored_bol;     /* True if pattern must start at beginning of line */
    bool is_pure_literal;  /* True if regex reduces to a single literal */
    bool has_prefilter;    /* True if required literal prefilter was extracted */
    bool prefilter_is_prefix; /* True if prefilter must start at match position */
    rigel_lit_t prefilter; /* Extracted required literal substring */
} rigel_regex_t;

rigel_status_t rigel_regex_compile(
    rigel_regex_t *re,
    const char *pat,
    size_t len,
    bool icase
);
void rigel_regex_free(rigel_regex_t *re);

/* Find first regex match in line[start_pos..len).
 * Note: line[0..len) is the full line context so ^, $, \b work accurately even
 * when start_pos > 0.
 */
bool rigel_regex_find(
    const rigel_regex_t *re,
    const char *line,
    size_t len,
    size_t start_pos,
    rigel_span_t *out_span
);

/* ---- Compiled pattern unit & top-level matcher (src/rigel_core.c) ---- */

typedef enum {
    RIGEL_PAT_LITERAL = 0,
    RIGEL_PAT_REGEX = 1
} rigel_pat_kind_t;

typedef struct {
    rigel_pat_kind_t kind;
    rigel_lit_t lit;
    rigel_regex_t re;
} rigel_pat_t;

struct rigel_matcher {
    rigel_pat_t *pats;
    size_t pat_count;
    uint32_t flags;
    /* True when single pattern has a literal needle usable for whole-buffer scan */
    bool can_fast_buf_scan;
    const rigel_lit_t *fast_needle;
};

#endif /* RIGEL_INTERNAL_H */
