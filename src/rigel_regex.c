/*
 * rigel_regex.c - Compact, linear-time Thompson/PikeVM NFA regex engine.
 *
 * Supported syntax:
 *   Literals & escapes : \n \r \t \f \v \xHH \\ \. \* \+ \? \[ \] \( \) \{ \} \| \^ \$
 *   Wildcard           : . (any byte except '\n')
 *   Character classes  : [abc] [a-z0-9_] [^abc] []a] [-a] [a-]
 *   Shorthand classes  : \d \D \w \W \s \S (both inside and outside [...])
 *   Anchors            : ^ $ \b \B
 *   Quantifiers        : * + ? {m} {m,} {m,n} and lazy *? +? ?? {m,n}?
 *   Grouping & alt     : (...) (?:...) a|b|c
 *
 * Guarantees:
 *   - Strict O(N * M) linear time (zero catastrophic backtracking).
 *   - Thread-safe execution on immutable compiled rigel_regex_t.
 *   - Zero heap allocations during execution for NFAs up to 256 states.
 *   - Automatic pure-literal detection and required-literal prefilter extraction.
 */

#include "rigel_internal.h"
#include <stdlib.h>
#include <string.h>

#define RIGEL_MAX_REPEAT    1000u
#define RIGEL_MAX_STATES    65536u
#define RIGEL_STACK_STATES  256u

/* ---- Charset bitmap helpers ---- */

static inline void cs_clear(rigel_charset_t *cs) {
    memset(cs->bits, 0, sizeof(cs->bits));
}

static inline void cs_set(rigel_charset_t *cs, uint8_t b) {
    cs->bits[b >> 5] |= (1u << (b & 31u));
}

static inline bool cs_test(const rigel_charset_t *cs, uint8_t b) {
    return (cs->bits[b >> 5] & (1u << (b & 31u))) != 0u;
}

static inline void cs_invert(rigel_charset_t *cs) {
    for (int i = 0; i < 8; i++) {
        cs->bits[i] = ~cs->bits[i];
    }
}

static void cs_add_char(rigel_charset_t *cs, uint8_t b, bool icase) {
    cs_set(cs, b);
    if (icase) {
        cs_set(cs, rigel_ascii_lower(b));
        cs_set(cs, rigel_ascii_upper(b));
    }
}

static void cs_add_range(rigel_charset_t *cs, uint8_t lo, uint8_t hi, bool icase) {
    for (unsigned int c = lo; c <= hi; c++) {
        cs_add_char(cs, (uint8_t)c, icase);
    }
}

static void cs_add_shorthand(rigel_charset_t *cs, char kind) {
    switch (kind) {
        case 'd':
            cs_add_range(cs, '0', '9', false);
            break;
        case 'D':
            for (unsigned int c = 0; c < 256u; c++) {
                if (c < '0' || c > '9') cs_set(cs, (uint8_t)c);
            }
            break;
        case 'w':
            for (unsigned int c = 0; c < 256u; c++) {
                if (rigel_is_word_byte((uint8_t)c)) cs_set(cs, (uint8_t)c);
            }
            break;
        case 'W':
            for (unsigned int c = 0; c < 256u; c++) {
                if (!rigel_is_word_byte((uint8_t)c)) cs_set(cs, (uint8_t)c);
            }
            break;
        case 's':
            cs_set(cs, ' ');
            cs_set(cs, '\t');
            cs_set(cs, '\n');
            cs_set(cs, '\r');
            cs_set(cs, '\f');
            cs_set(cs, '\v');
            break;
        case 'S':
            for (unsigned int c = 0; c < 256u; c++) {
                if (c != ' ' && c != '\t' && c != '\n' &&
                    c != '\r' && c != '\f' && c != '\v') {
                    cs_set(cs, (uint8_t)c);
                }
            }
            break;
        default:
            break;
    }
}

/* ---- AST representation & arena ---- */

typedef enum {
    AST_EMPTY = 0,
    AST_CHAR,
    AST_ANY,
    AST_CLASS,
    AST_BOL,
    AST_EOL,
    AST_WORD_BOUND,
    AST_NOT_WORD_BOUND,
    AST_CONCAT,
    AST_ALT,
    AST_REPEAT
} ast_kind_t;

typedef struct ast_node {
    ast_kind_t kind;
    uint8_t ch;
    uint32_t class_idx;
    struct ast_node *left;
    struct ast_node *right;
    uint32_t rep_min;
    int32_t rep_max; /* -1 = unbounded */
    bool lazy;
} ast_node_t;

/* Chunked arena so AST node pointers never invalidate */
typedef struct ast_chunk {
    struct ast_chunk *next;
    size_t used;
    ast_node_t nodes[64];
} ast_chunk_t;

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    bool icase;
    rigel_status_t err;
    ast_chunk_t *chunks;
    rigel_charset_t *classes;
    size_t class_len;
    size_t class_cap;
    size_t depth;
} re_parser_t;

static ast_node_t *re_node(re_parser_t *p, ast_kind_t kind) {
    if (!p->chunks || p->chunks->used == 64) {
        ast_chunk_t *c = (ast_chunk_t *)malloc(sizeof(ast_chunk_t));
        if (!c) {
            p->err = RIGEL_ERR_NOMEM;
            return NULL;
        }
        c->next = p->chunks;
        c->used = 0;
        p->chunks = c;
    }
    ast_node_t *n = &p->chunks->nodes[p->chunks->used++];
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    return n;
}

static void re_parser_free_chunks(re_parser_t *p) {
    ast_chunk_t *c = p->chunks;
    while (c) {
        ast_chunk_t *next = c->next;
        free(c);
        c = next;
    }
    p->chunks = NULL;
}

static int32_t re_add_class(re_parser_t *p, const rigel_charset_t *cs) {
    if (p->class_len == p->class_cap) {
        size_t new_cap = p->class_cap ? p->class_cap * 2 : 8;
        rigel_charset_t *nc = (rigel_charset_t *)realloc(
            p->classes, new_cap * sizeof(rigel_charset_t)
        );
        if (!nc) {
            p->err = RIGEL_ERR_NOMEM;
            return -1;
        }
        p->classes = nc;
        p->class_cap = new_cap;
    }
    uint32_t idx = (uint32_t)p->class_len;
    p->classes[p->class_len++] = *cs;
    return (int32_t)idx;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

/* Parse an escaped byte after '\' (returns false on syntax error) */
static bool parse_escape_byte(re_parser_t *p, uint8_t *out) {
    if (p->pos >= p->len) {
        p->err = RIGEL_ERR_SYNTAX;
        return false;
    }
    char c = p->src[p->pos++];
    switch (c) {
        case 'n': *out = '\n'; return true;
        case 'r': *out = '\r'; return true;
        case 't': *out = '\t'; return true;
        case 'f': *out = '\f'; return true;
        case 'v': *out = '\v'; return true;
        case 'x': {
            if (p->pos + 2 > p->len) {
                p->err = RIGEL_ERR_SYNTAX;
                return false;
            }
            int h1 = hex_val(p->src[p->pos]);
            int h2 = hex_val(p->src[p->pos + 1]);
            if (h1 < 0 || h2 < 0) {
                p->err = RIGEL_ERR_SYNTAX;
                return false;
            }
            p->pos += 2;
            *out = (uint8_t)((h1 << 4) | h2);
            return true;
        }
        default:
            *out = (uint8_t)c;
            return true;
    }
}

static ast_node_t *parse_alt(re_parser_t *p);

static ast_node_t *parse_class(re_parser_t *p) {
    rigel_charset_t cs;
    cs_clear(&cs);

    bool negated = false;
    if (p->pos < p->len && p->src[p->pos] == '^') {
        negated = true;
        p->pos++;
    }

    bool first = true;
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == ']' && !first) {
            p->pos++;
            if (negated) {
                cs_invert(&cs);
            }
            int32_t idx = re_add_class(p, &cs);
            if (idx < 0) return NULL;
            ast_node_t *n = re_node(p, AST_CLASS);
            if (!n) return NULL;
            n->class_idx = (uint32_t)idx;
            return n;
        }
        first = false;

        bool is_shorthand = false;
        uint8_t start_ch = 0;

        if (c == '\\') {
            p->pos++;
            if (p->pos >= p->len) {
                p->err = RIGEL_ERR_SYNTAX;
                return NULL;
            }
            char esc = p->src[p->pos];
            if (esc == 'd' || esc == 'D' || esc == 'w' ||
                esc == 'W' || esc == 's' || esc == 'S') {
                p->pos++;
                cs_add_shorthand(&cs, esc);
                is_shorthand = true;
            } else {
                if (!parse_escape_byte(p, &start_ch)) return NULL;
            }
        } else {
            start_ch = (uint8_t)c;
            p->pos++;
        }

        if (is_shorthand) {
            continue;
        }

        /* Check for character range a-z */
        if (p->pos + 1 < p->len && p->src[p->pos] == '-' && p->src[p->pos + 1] != ']') {
            p->pos++; /* consume '-' */
            uint8_t end_ch = 0;
            if (p->src[p->pos] == '\\') {
                p->pos++;
                if (!parse_escape_byte(p, &end_ch)) return NULL;
            } else {
                end_ch = (uint8_t)p->src[p->pos++];
            }
            if (start_ch > end_ch) {
                p->err = RIGEL_ERR_SYNTAX;
                return NULL;
            }
            cs_add_range(&cs, start_ch, end_ch, p->icase);
        } else {
            cs_add_char(&cs, start_ch, p->icase);
        }
    }

    p->err = RIGEL_ERR_SYNTAX; /* Unterminated '[' */
    return NULL;
}

static ast_node_t *parse_atom(re_parser_t *p) {
    if (p->pos >= p->len) {
        return NULL;
    }

    char c = p->src[p->pos];
    switch (c) {
        case '|':
        case ')':
            return NULL;
        case '*':
        case '+':
        case '?':
            p->err = RIGEL_ERR_SYNTAX;
            return NULL;
        case '^':
            p->pos++;
            return re_node(p, AST_BOL);
        case '$':
            p->pos++;
            return re_node(p, AST_EOL);
        case '.':
            p->pos++;
            return re_node(p, AST_ANY);
        case '[':
            p->pos++;
            return parse_class(p);
        case '(': {
            p->pos++;
            if (p->depth >= 128) {
                p->err = RIGEL_ERR_SYNTAX;
                return NULL;
            }
            /* Support non-capturing (?:...) syntax seamlessly */
            if (p->pos + 1 < p->len && p->src[p->pos] == '?' && p->src[p->pos + 1] == ':') {
                p->pos += 2;
            }
            p->depth++;
            ast_node_t *inner = parse_alt(p);
            p->depth--;
            if (p->err != RIGEL_OK) return NULL;
            if (p->pos >= p->len || p->src[p->pos] != ')') {
                p->err = RIGEL_ERR_SYNTAX;
                return NULL;
            }
            p->pos++;
            return inner;
        }
        case '\\': {
            p->pos++;
            if (p->pos >= p->len) {
                p->err = RIGEL_ERR_SYNTAX;
                return NULL;
            }
            char esc = p->src[p->pos];
            if (esc == 'b') {
                p->pos++;
                return re_node(p, AST_WORD_BOUND);
            }
            if (esc == 'B') {
                p->pos++;
                return re_node(p, AST_NOT_WORD_BOUND);
            }
            if (esc == 'd' || esc == 'D' || esc == 'w' ||
                esc == 'W' || esc == 's' || esc == 'S') {
                p->pos++;
                rigel_charset_t cs;
                cs_clear(&cs);
                cs_add_shorthand(&cs, esc);
                int32_t idx = re_add_class(p, &cs);
                if (idx < 0) return NULL;
                ast_node_t *n = re_node(p, AST_CLASS);
                if (!n) return NULL;
                n->class_idx = (uint32_t)idx;
                return n;
            }
            uint8_t b = 0;
            if (!parse_escape_byte(p, &b)) return NULL;
            ast_node_t *n = re_node(p, AST_CHAR);
            if (!n) return NULL;
            n->ch = p->icase ? rigel_ascii_lower(b) : b;
            return n;
        }
        default: {
            p->pos++;
            ast_node_t *n = re_node(p, AST_CHAR);
            if (!n) return NULL;
            uint8_t b = (uint8_t)c;
            n->ch = p->icase ? rigel_ascii_lower(b) : b;
            return n;
        }
    }
}

/* Try to parse {m}, {m,}, or {m,n}. If malformed, restore pos and treat '{' literally. */
static bool parse_braces(re_parser_t *p, uint32_t *out_min, int32_t *out_max) {
    size_t saved = p->pos;
    if (p->pos >= p->len || p->src[p->pos] != '{') {
        return false;
    }
    p->pos++;

    if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') {
        p->pos = saved;
        return false;
    }

    uint32_t m = 0;
    while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
        m = m * 10u + (uint32_t)(p->src[p->pos++] - '0');
        if (m > RIGEL_MAX_REPEAT) {
            p->err = RIGEL_ERR_SYNTAX;
            return false;
        }
    }

    if (p->pos < p->len && p->src[p->pos] == '}') {
        p->pos++;
        *out_min = m;
        *out_max = (int32_t)m;
        return true;
    }

    if (p->pos >= p->len || p->src[p->pos] != ',') {
        p->pos = saved;
        return false;
    }
    p->pos++; /* consume ',' */

    if (p->pos < p->len && p->src[p->pos] == '}') {
        p->pos++;
        *out_min = m;
        *out_max = -1;
        return true;
    }

    if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') {
        p->pos = saved;
        return false;
    }

    uint32_t max_v = 0;
    while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
        max_v = max_v * 10u + (uint32_t)(p->src[p->pos++] - '0');
        if (max_v > RIGEL_MAX_REPEAT) {
            p->err = RIGEL_ERR_SYNTAX;
            return false;
        }
    }

    if (p->pos >= p->len || p->src[p->pos] != '}') {
        p->pos = saved;
        return false;
    }
    p->pos++;

    if (max_v < m) {
        p->err = RIGEL_ERR_SYNTAX;
        return false;
    }

    *out_min = m;
    *out_max = (int32_t)max_v;
    return true;
}

static ast_node_t *parse_quant(re_parser_t *p) {
    ast_node_t *atom = parse_atom(p);
    if (!atom || p->err != RIGEL_OK) {
        return atom;
    }

    while (p->pos < p->len) {
        char c = p->src[p->pos];
        uint32_t rmin = 0;
        int32_t rmax = 0;
        bool has_q = false;

        if (c == '*') {
            p->pos++;
            rmin = 0;
            rmax = -1;
            has_q = true;
        } else if (c == '+') {
            p->pos++;
            rmin = 1;
            rmax = -1;
            has_q = true;
        } else if (c == '?') {
            p->pos++;
            rmin = 0;
            rmax = 1;
            has_q = true;
        } else if (c == '{') {
            has_q = parse_braces(p, &rmin, &rmax);
            if (p->err != RIGEL_OK) return NULL;
        }

        if (!has_q) {
            break;
        }

        bool lazy = false;
        if (p->pos < p->len && p->src[p->pos] == '?') {
            lazy = true;
            p->pos++;
        }

        ast_node_t *rep = re_node(p, AST_REPEAT);
        if (!rep) return NULL;
        rep->left = atom;
        rep->rep_min = rmin;
        rep->rep_max = rmax;
        rep->lazy = lazy;
        atom = rep;
    }

    return atom;
}

static ast_node_t *parse_concat(re_parser_t *p) {
    ast_node_t *result = NULL;
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == '|' || c == ')') {
            break;
        }
        ast_node_t *item = parse_quant(p);
        if (p->err != RIGEL_OK) return NULL;
        if (!item) break;
        if (!result) {
            result = item;
        } else {
            ast_node_t *cat = re_node(p, AST_CONCAT);
            if (!cat) return NULL;
            cat->left = result;
            cat->right = item;
            result = cat;
        }
    }
    if (!result) {
        return re_node(p, AST_EMPTY);
    }
    return result;
}

static ast_node_t *parse_alt(re_parser_t *p) {
    ast_node_t *left = parse_concat(p);
    if (p->err != RIGEL_OK) return NULL;

    while (p->pos < p->len && p->src[p->pos] == '|') {
        p->pos++;
        ast_node_t *right = parse_concat(p);
        if (p->err != RIGEL_OK) return NULL;
        ast_node_t *alt = re_node(p, AST_ALT);
        if (!alt) return NULL;
        alt->left = left;
        alt->right = right;
        left = alt;
    }
    return left;
}

/* ---- AST analysis: pure literal & required literal prefilter ---- */

typedef struct {
    char *items;
    size_t len;
    size_t cap;
} str_buf_t;

static bool sb_push(str_buf_t *sb, char c) {
    if (sb->len == sb->cap) {
        size_t new_cap = sb->cap ? sb->cap * 2 : 32;
        char *ni = (char *)realloc(sb->items, new_cap);
        if (!ni) return false;
        sb->items = ni;
        sb->cap = new_cap;
    }
    sb->items[sb->len++] = c;
    return true;
}

/* Flatten top-level AST_CONCAT spine into an array of nodes */
static bool flatten_concat(const ast_node_t *n, const ast_node_t ***arr, size_t *len, size_t *cap) {
    if (!n) return true;
    if (n->kind == AST_CONCAT) {
        return flatten_concat(n->left, arr, len, cap) &&
               flatten_concat(n->right, arr, len, cap);
    }
    if (*len == *cap) {
        size_t new_cap = *cap ? *cap * 2 : 32;
        const ast_node_t **na = (const ast_node_t **)realloc(
            *arr, new_cap * sizeof(const ast_node_t *)
        );
        if (!na) return false;
        *arr = na;
        *cap = new_cap;
    }
    (*arr)[(*len)++] = n;
    return true;
}

static rigel_status_t analyze_prefilter(rigel_regex_t *re, const ast_node_t *root) {
    const ast_node_t **nodes = NULL;
    size_t count = 0;
    size_t cap = 0;

    if (!flatten_concat(root, &nodes, &count, &cap)) {
        free(nodes);
        return RIGEL_ERR_NOMEM;
    }

    if (count > 0 && nodes[0]->kind == AST_BOL) {
        re->anchored_bol = true;
    }

    /* Check if entire regex is pure literal characters */
    bool all_chars = (count > 0);
    for (size_t i = 0; i < count; i++) {
        if (nodes[i]->kind != AST_CHAR) {
            all_chars = false;
            break;
        }
    }

    if (all_chars) {
        str_buf_t sb = {0};
        for (size_t i = 0; i < count; i++) {
            if (!sb_push(&sb, (char)nodes[i]->ch)) {
                free(sb.items);
                free(nodes);
                return RIGEL_ERR_NOMEM;
            }
        }
        rigel_status_t st = rigel_lit_init(&re->prefilter, sb.items, sb.len, re->icase);
        free(sb.items);
        free(nodes);
        if (st == RIGEL_OK) {
            re->is_pure_literal = true;
            re->has_prefilter = true;
            re->prefilter_is_prefix = true;
        }
        return st;
    }

    /* Find longest contiguous run of AST_CHAR along the required top-level concat.
     * Also track if it starts at match start (only preceded by ^ or \b).
     */
    size_t best_start = 0;
    size_t best_len = 0;
    bool best_is_prefix = false;

    size_t cur_start = 0;
    size_t cur_len = 0;
    bool cur_is_prefix = false;
    bool seen_consuming = false;

    for (size_t i = 0; i < count; i++) {
        if (nodes[i]->kind == AST_CHAR) {
            if (cur_len == 0) {
                cur_start = i;
                cur_is_prefix = !seen_consuming;
            }
            cur_len++;
            seen_consuming = true;
            if (cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
                best_is_prefix = cur_is_prefix;
            }
        } else {
            cur_len = 0;
            if (nodes[i]->kind != AST_BOL &&
                nodes[i]->kind != AST_EMPTY) {
                seen_consuming = true;
            }
        }
    }

    if (best_len > 0) {
        str_buf_t sb = {0};
        for (size_t i = 0; i < best_len; i++) {
            if (!sb_push(&sb, (char)nodes[best_start + i]->ch)) {
                free(sb.items);
                free(nodes);
                return RIGEL_ERR_NOMEM;
            }
        }
        rigel_status_t st = rigel_lit_init(&re->prefilter, sb.items, sb.len, re->icase);
        free(sb.items);
        free(nodes);
        if (st == RIGEL_OK) {
            re->has_prefilter = true;
            re->prefilter_is_prefix = best_is_prefix;
        }
        return st;
    }

    free(nodes);
    return RIGEL_OK;
}

/* ---- AST -> NFA bytecode compiler ---- */

typedef struct {
    rigel_re_inst_t *prog;
    size_t len;
    size_t cap;
    bool icase;
    rigel_status_t err;
} compiler_t;

static int32_t emit(compiler_t *c, rigel_re_op_t op) {
    if (c->len >= RIGEL_MAX_STATES) {
        c->err = RIGEL_ERR_SYNTAX;
        return -1;
    }
    if (c->len == c->cap) {
        size_t new_cap = c->cap ? c->cap * 2 : 64;
        rigel_re_inst_t *np = (rigel_re_inst_t *)realloc(
            c->prog, new_cap * sizeof(rigel_re_inst_t)
        );
        if (!np) {
            c->err = RIGEL_ERR_NOMEM;
            return -1;
        }
        c->prog = np;
        c->cap = new_cap;
    }
    int32_t idx = (int32_t)c->len++;
    memset(&c->prog[idx], 0, sizeof(rigel_re_inst_t));
    c->prog[idx].op = op;
    c->prog[idx].out1 = idx + 1;
    c->prog[idx].out2 = -1;
    return idx;
}

static bool compile_ast(compiler_t *c, const ast_node_t *n) {
    if (!n || c->err != RIGEL_OK) return false;

    switch (n->kind) {
        case AST_EMPTY:
            return true;

        case AST_CHAR: {
            int32_t idx = emit(c, RIGEL_OP_CHAR);
            if (idx < 0) return false;
            c->prog[idx].ch = n->ch;
            c->prog[idx].icase = c->icase;
            return true;
        }

        case AST_ANY:
            return emit(c, RIGEL_OP_ANY) >= 0;

        case AST_CLASS: {
            int32_t idx = emit(c, RIGEL_OP_CLASS);
            if (idx < 0) return false;
            c->prog[idx].class_idx = n->class_idx;
            return true;
        }

        case AST_BOL:
            return emit(c, RIGEL_OP_BOL) >= 0;

        case AST_EOL:
            return emit(c, RIGEL_OP_EOL) >= 0;

        case AST_WORD_BOUND:
            return emit(c, RIGEL_OP_WORD_BOUND) >= 0;

        case AST_NOT_WORD_BOUND:
            return emit(c, RIGEL_OP_NOT_WORD_BOUND) >= 0;

        case AST_CONCAT:
            return compile_ast(c, n->left) && compile_ast(c, n->right);

        case AST_ALT: {
            int32_t split = emit(c, RIGEL_OP_SPLIT);
            if (split < 0) return false;
            int32_t left_start = (int32_t)c->len;
            if (!compile_ast(c, n->left)) return false;
            int32_t jmp = emit(c, RIGEL_OP_JMP);
            if (jmp < 0) return false;
            int32_t right_start = (int32_t)c->len;
            if (!compile_ast(c, n->right)) return false;
            int32_t end = (int32_t)c->len;

            c->prog[split].out1 = left_start;
            c->prog[split].out2 = right_start;
            c->prog[jmp].out1 = end;
            return true;
        }

        case AST_REPEAT: {
            /* Emit required minimum copies */
            for (uint32_t i = 0; i < n->rep_min; i++) {
                if (!compile_ast(c, n->left)) return false;
            }
            if (n->rep_max < 0) {
                /* Unbounded tail: e* (or e*?) */
                int32_t split = emit(c, RIGEL_OP_SPLIT);
                if (split < 0) return false;
                int32_t body = (int32_t)c->len;
                if (!compile_ast(c, n->left)) return false;
                int32_t jmp = emit(c, RIGEL_OP_JMP);
                if (jmp < 0) return false;
                int32_t after = (int32_t)c->len;

                c->prog[jmp].out1 = split;
                if (n->lazy) {
                    c->prog[split].out1 = after;
                    c->prog[split].out2 = body;
                } else {
                    c->prog[split].out1 = body;
                    c->prog[split].out2 = after;
                }
            } else {
                /* Bounded optional copies: (max - min) times e? */
                uint32_t extra = (uint32_t)n->rep_max - n->rep_min;
                for (uint32_t i = 0; i < extra; i++) {
                    int32_t split = emit(c, RIGEL_OP_SPLIT);
                    if (split < 0) return false;
                    int32_t body = (int32_t)c->len;
                    if (!compile_ast(c, n->left)) return false;
                    int32_t after = (int32_t)c->len;
                    if (n->lazy) {
                        c->prog[split].out1 = after;
                        c->prog[split].out2 = body;
                    } else {
                        c->prog[split].out1 = body;
                        c->prog[split].out2 = after;
                    }
                }
            }
            return true;
        }
    }
    return false;
}

rigel_status_t rigel_regex_compile(
    rigel_regex_t *re,
    const char *pat,
    size_t len,
    bool icase
) {
    memset(re, 0, sizeof(*re));
    re->icase = icase;

    re_parser_t parser;
    memset(&parser, 0, sizeof(parser));
    parser.src = pat;
    parser.len = len;
    parser.icase = icase;
    parser.err = RIGEL_OK;

    ast_node_t *root = parse_alt(&parser);
    if (parser.err != RIGEL_OK || parser.pos != parser.len) {
        rigel_status_t err = (parser.err != RIGEL_OK) ? parser.err : RIGEL_ERR_SYNTAX;
        re_parser_free_chunks(&parser);
        free(parser.classes);
        return err;
    }

    /* Analyze AST for pure literal / literal prefilter */
    rigel_status_t pf_st = analyze_prefilter(re, root);
    if (pf_st != RIGEL_OK) {
        re_parser_free_chunks(&parser);
        free(parser.classes);
        return pf_st;
    }

    compiler_t comp;
    memset(&comp, 0, sizeof(comp));
    comp.icase = icase;
    comp.err = RIGEL_OK;

    if (!compile_ast(&comp, root) || emit(&comp, RIGEL_OP_MATCH) < 0) {
        rigel_status_t err = (comp.err != RIGEL_OK) ? comp.err : RIGEL_ERR_SYNTAX;
        re_parser_free_chunks(&parser);
        free(parser.classes);
        free(comp.prog);
        rigel_lit_free(&re->prefilter);
        memset(re, 0, sizeof(*re));
        return err;
    }

    re_parser_free_chunks(&parser);

    re->prog = comp.prog;
    re->prog_len = comp.len;
    re->classes = parser.classes;
    re->class_len = parser.class_len;
    return RIGEL_OK;
}

void rigel_regex_free(rigel_regex_t *re) {
    if (!re) return;
    free(re->prog);
    free(re->classes);
    rigel_lit_free(&re->prefilter);
    memset(re, 0, sizeof(*re));
}

/* ---- Linear-time PikeVM Execution ---- */

typedef struct {
    int32_t pc;
    size_t start;
} vm_thread_t;

typedef struct {
    vm_thread_t *threads;
    size_t count;
} vm_list_t;

/* Iterative DFS epsilon closure to prevent stack overflow on large NFAs */
static void add_thread(
    const rigel_regex_t *re,
    vm_list_t *list,
    uint32_t *visited,
    uint32_t gen,
    int32_t *eps_stack,
    int32_t start_pc,
    size_t match_start,
    const char *line,
    size_t line_len,
    size_t pos
) {
    size_t sp = 0;
    eps_stack[sp++] = start_pc;

    while (sp > 0) {
        int32_t pc = eps_stack[--sp];
        if (pc < 0 || (size_t)pc >= re->prog_len) {
            continue;
        }
        if (visited[pc] == gen) {
            continue;
        }
        visited[pc] = gen;

        const rigel_re_inst_t *inst = &re->prog[pc];
        switch (inst->op) {
            case RIGEL_OP_JMP:
                eps_stack[sp++] = inst->out1;
                break;

            case RIGEL_OP_SPLIT:
                /* Push out2 first so out1 is popped first (preserves priority!) */
                if (inst->out2 >= 0) eps_stack[sp++] = inst->out2;
                if (inst->out1 >= 0) eps_stack[sp++] = inst->out1;
                break;

            case RIGEL_OP_BOL:
                if (pos == 0) {
                    eps_stack[sp++] = inst->out1;
                }
                break;

            case RIGEL_OP_EOL:
                if (pos == line_len) {
                    eps_stack[sp++] = inst->out1;
                }
                break;

            case RIGEL_OP_WORD_BOUND: {
                bool lw = (pos > 0) && rigel_is_word_byte((uint8_t)line[pos - 1]);
                bool rw = (pos < line_len) && rigel_is_word_byte((uint8_t)line[pos]);
                if (lw != rw) {
                    eps_stack[sp++] = inst->out1;
                }
                break;
            }

            case RIGEL_OP_NOT_WORD_BOUND: {
                bool lw = (pos > 0) && rigel_is_word_byte((uint8_t)line[pos - 1]);
                bool rw = (pos < line_len) && rigel_is_word_byte((uint8_t)line[pos]);
                if (lw == rw) {
                    eps_stack[sp++] = inst->out1;
                }
                break;
            }

            default:
                /* Consuming instruction or MATCH: record in active list */
                list->threads[list->count].pc = pc;
                list->threads[list->count].start = match_start;
                list->count++;
                break;
        }
    }
}

bool rigel_regex_find(
    const rigel_regex_t *re,
    const char *line,
    size_t len,
    size_t start_pos,
    rigel_span_t *out_span
) {
    if (start_pos > len) {
        return false;
    }

    /* Fast path 1: pure literal regex */
    if (re->is_pure_literal) {
        size_t off = rigel_lit_find(&re->prefilter, line + start_pos, len - start_pos);
        if (off == SIZE_MAX) {
            return false;
        }
        if (out_span) {
            out_span->start = start_pos + off;
            out_span->end = start_pos + off + re->prefilter.len;
        }
        return true;
    }

    /* Fast path 2: anchored ^ pattern when start_pos > 0 can never match */
    if (re->anchored_bol && start_pos > 0) {
        return false;
    }

    /* Fast path 3: required literal substring prefilter */
    size_t pos = start_pos;
    if (re->has_prefilter) {
        size_t off = rigel_lit_find(&re->prefilter, line + start_pos, len - start_pos);
        if (off == SIZE_MAX) {
            return false;
        }
        if (re->prefilter_is_prefix) {
            if (re->anchored_bol && off != 0) {
                return false;
            }
            pos = start_pos + off;
        }
    }

    /* Stack-allocated VM buffers for small NFAs (zero mallocs), heap fallback for huge ones */
    vm_thread_t stack_buf1[RIGEL_STACK_STATES];
    vm_thread_t stack_buf2[RIGEL_STACK_STATES];
    uint32_t stack_vis[RIGEL_STACK_STATES];
    int32_t stack_eps[RIGEL_STACK_STATES * 2];

    const size_t nstates = re->prog_len;
    vm_thread_t *heap_buf = NULL;
    uint32_t *heap_vis = NULL;
    int32_t *heap_eps = NULL;

    vm_list_t curr, next;
    uint32_t *visited;
    int32_t *eps_stack;

    if (nstates <= RIGEL_STACK_STATES) {
        curr.threads = stack_buf1;
        next.threads = stack_buf2;
        visited = stack_vis;
        eps_stack = stack_eps;
    } else {
        heap_buf = (vm_thread_t *)malloc(nstates * 2 * sizeof(vm_thread_t));
        heap_vis = (uint32_t *)malloc(nstates * sizeof(uint32_t));
        heap_eps = (int32_t *)malloc(nstates * 2 * sizeof(int32_t));
        if (!heap_buf || !heap_vis || !heap_eps) {
            free(heap_buf);
            free(heap_vis);
            free(heap_eps);
            return false;
        }
        curr.threads = heap_buf;
        next.threads = heap_buf + nstates;
        visited = heap_vis;
        eps_stack = heap_eps;
    }

    memset(visited, 0, nstates * sizeof(uint32_t));
    uint32_t gen = 1;

    curr.count = 0;
    next.count = 0;

    bool matched = false;
    size_t best_start = 0;
    size_t best_end = 0;

    /* Seed initial thread at starting position */
    add_thread(re, &curr, visited, gen, eps_stack, 0, pos, line, len, pos);

    for (; pos <= len; pos++) {
        /* If no active threads and no match yet, try jumping ahead via prefix prefilter */
        if (curr.count == 0) {
            if (matched || re->anchored_bol) {
                break;
            }
            if (re->has_prefilter && re->prefilter_is_prefix) {
                if (pos >= len) break;
                size_t off = rigel_lit_find(&re->prefilter, line + pos, len - pos);
                if (off == SIZE_MAX) break;
                pos += off;
                gen++;
                if (gen == 0) {
                    memset(visited, 0, nstates * sizeof(uint32_t));
                    gen = 1;
                }
                add_thread(re, &curr, visited, gen, eps_stack, 0, pos, line, len, pos);
            }
        }

        gen++;
        if (gen == 0) {
            memset(visited, 0, nstates * sizeof(uint32_t));
            gen = 1;
        }
        next.count = 0;

        uint8_t ch = (pos < len) ? (uint8_t)line[pos] : 0;

        for (size_t i = 0; i < curr.count; i++) {
            vm_thread_t t = curr.threads[i];
            const rigel_re_inst_t *inst = &re->prog[t.pc];

            if (inst->op == RIGEL_OP_MATCH) {
                matched = true;
                best_start = t.start;
                best_end = pos;
                /* Prune all lower-priority threads in curr */
                break;
            }

            if (pos >= len) {
                continue;
            }

            bool ok = false;
            switch (inst->op) {
                case RIGEL_OP_CHAR:
                    ok = inst->icase ? (rigel_ascii_lower(ch) == inst->ch) : (ch == inst->ch);
                    break;
                case RIGEL_OP_ANY:
                    ok = (ch != '\n');
                    break;
                case RIGEL_OP_CLASS:
                    ok = cs_test(&re->classes[inst->class_idx], ch);
                    break;
                default:
                    break;
            }

            if (ok) {
                add_thread(
                    re, &next, visited, gen, eps_stack,
                    inst->out1, t.start, line, len, pos + 1
                );
            }
        }

        /* Start a new candidate thread at pos + 1 (lowest priority) if not yet matched.
         * When using a prefix prefilter and next is empty, skip blind seeding so
         * the next iteration jumps directly via SIMD memchr to the next prefix hit.
         */
        if (!matched && !re->anchored_bol && pos < len) {
            if (next.count > 0 || !(re->has_prefilter && re->prefilter_is_prefix)) {
                add_thread(
                    re, &next, visited, gen, eps_stack,
                    0, pos + 1, line, len, pos + 1
                );
            }
        }

        /* Swap curr and next */
        vm_list_t tmp = curr;
        curr = next;
        next = tmp;

        if (curr.count == 0 && matched) {
            break;
        }
    }

    free(heap_buf);
    free(heap_vis);
    free(heap_eps);

    if (matched && out_span) {
        out_span->start = best_start;
        out_span->end = best_end;
    }
    return matched;
}
