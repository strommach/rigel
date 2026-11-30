/*
 * rigel_core.c - Core matcher compilation, whole-buffer SIMD search,
 *                context-line management (-A/-B/-C), and streaming search.
 *
 * Pure ISO C99 with zero OS dependencies.
 */

#include "rigel_internal.h"
#include <stdlib.h>
#include <string.h>

#define RIGEL_STACK_SPANS 64u

/* ---- Public metadata & helpers ---- */

const char *rigel_version(void) {
    return RIGEL_VERSION_STRING;
}

const char *rigel_strerror(rigel_status_t status) {
    switch (status) {
        case RIGEL_OK:              return "ok";
        case RIGEL_ERR_INVALID_ARG: return "invalid argument";
        case RIGEL_ERR_NOMEM:       return "out of memory";
        case RIGEL_ERR_SYNTAX:      return "invalid regular expression syntax";
        case RIGEL_ERR_IO:          return "I/O error";
        case RIGEL_ERR_STOPPED:     return "stopped by callback";
        default:                    return "unknown error";
    }
}

rigel_opts_t rigel_opts_default(void) {
    rigel_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    return opts;
}

/* ---- Pattern compilation ---- */

static bool has_ascii_upper(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (s[i] >= 'A' && s[i] <= 'Z') {
            return true;
        }
    }
    return false;
}

static char *wrap_regex_pattern(
    const char *pat,
    size_t len,
    const char *prefix,
    const char *suffix,
    size_t *out_len
) {
    size_t plen = strlen(prefix);
    size_t slen = strlen(suffix);
    size_t total = plen + len + slen;
    char *buf = (char *)malloc(total + 1);
    if (!buf) {
        return NULL;
    }
    memcpy(buf, prefix, plen);
    memcpy(buf + plen, pat, len);
    memcpy(buf + plen + len, suffix, slen);
    buf[total] = '\0';
    *out_len = total;
    return buf;
}

static rigel_status_t compile_one(
    rigel_pat_t *out,
    const char *pat,
    size_t len,
    uint32_t flags
) {
    memset(out, 0, sizeof(*out));
    bool icase = (flags & RIGEL_FLAG_ICASE) != 0u;

    if (flags & RIGEL_FLAG_FIXED) {
        out->kind = RIGEL_PAT_LITERAL;
        return rigel_lit_init(&out->lit, pat, len, icase);
    }

    /* For regex patterns with -x or -w, wrap cleanly so alternations work properly. */
    const char *eff_pat = pat;
    size_t eff_len = len;
    char *wrapped = NULL;

    if (flags & RIGEL_FLAG_LINE) {
        wrapped = wrap_regex_pattern(pat, len, "^(?:", ")$", &eff_len);
        if (!wrapped) return RIGEL_ERR_NOMEM;
        eff_pat = wrapped;
    } else if (flags & RIGEL_FLAG_WORD) {
        wrapped = wrap_regex_pattern(pat, len, "\\b(?:", ")\\b", &eff_len);
        if (!wrapped) return RIGEL_ERR_NOMEM;
        eff_pat = wrapped;
    }

    rigel_status_t st = rigel_regex_compile(&out->re, eff_pat, eff_len, icase);
    free(wrapped);
    if (st != RIGEL_OK) {
        return st;
    }

    /* Automatically downgrade pure-literal regexes to the fast literal engine */
    if (out->re.is_pure_literal) {
        out->kind = RIGEL_PAT_LITERAL;
        out->lit = out->re.prefilter;
        memset(&out->re.prefilter, 0, sizeof(out->re.prefilter));
        rigel_regex_free(&out->re);
        return RIGEL_OK;
    }

    out->kind = RIGEL_PAT_REGEX;
    return RIGEL_OK;
}

rigel_matcher_t *rigel_compile_multi(
    const char *const *patterns,
    const size_t *lens,
    size_t count,
    uint32_t flags,
    rigel_status_t *out_err
) {
    if (!patterns || count == 0) {
        if (out_err) *out_err = RIGEL_ERR_INVALID_ARG;
        return NULL;
    }

    /* Resolve smart-case across all patterns */
    uint32_t eff_flags = flags;
    if ((eff_flags & RIGEL_FLAG_SMART_CASE) && !(eff_flags & RIGEL_FLAG_ICASE)) {
        bool any_upper = false;
        for (size_t i = 0; i < count; i++) {
            if (!patterns[i]) {
                if (out_err) *out_err = RIGEL_ERR_INVALID_ARG;
                return NULL;
            }
            size_t plen = lens ? lens[i] : strlen(patterns[i]);
            if (has_ascii_upper(patterns[i], plen)) {
                any_upper = true;
                break;
            }
        }
        if (!any_upper) {
            eff_flags |= RIGEL_FLAG_ICASE;
        }
    }

    rigel_matcher_t *m = (rigel_matcher_t *)calloc(1, sizeof(rigel_matcher_t));
    if (!m) {
        if (out_err) *out_err = RIGEL_ERR_NOMEM;
        return NULL;
    }

    m->pats = (rigel_pat_t *)calloc(count, sizeof(rigel_pat_t));
    if (!m->pats) {
        free(m);
        if (out_err) *out_err = RIGEL_ERR_NOMEM;
        return NULL;
    }
    m->pat_count = count;
    m->flags = eff_flags;

    for (size_t i = 0; i < count; i++) {
        if (!patterns[i]) {
            m->pat_count = i;
            rigel_matcher_free(m);
            if (out_err) *out_err = RIGEL_ERR_INVALID_ARG;
            return NULL;
        }
        size_t plen = lens ? lens[i] : strlen(patterns[i]);
        rigel_status_t st = compile_one(&m->pats[i], patterns[i], plen, eff_flags);
        if (st != RIGEL_OK) {
            m->pat_count = i;
            rigel_matcher_free(m);
            if (out_err) *out_err = st;
            return NULL;
        }
    }

    /* Enable whole-buffer SIMD fast-scan when we have a single non-empty,
     * newline-free literal needle (either direct literal or regex prefilter).
     */
    if (count == 1) {
        const rigel_lit_t *cand = NULL;
        if (m->pats[0].kind == RIGEL_PAT_LITERAL && m->pats[0].lit.len > 0) {
            cand = &m->pats[0].lit;
        } else if (m->pats[0].kind == RIGEL_PAT_REGEX &&
                   m->pats[0].re.has_prefilter &&
                   m->pats[0].re.prefilter.len > 0) {
            cand = &m->pats[0].re.prefilter;
        }
        if (cand && memchr(cand->needle, '\n', cand->len) == NULL) {
            m->can_fast_buf_scan = true;
            m->fast_needle = cand;
        }
    }

    if (out_err) *out_err = RIGEL_OK;
    return m;
}

rigel_matcher_t *rigel_compile(
    const char *pattern,
    size_t pattern_len,
    uint32_t flags,
    rigel_status_t *out_err
) {
    if (!pattern) {
        if (out_err) *out_err = RIGEL_ERR_INVALID_ARG;
        return NULL;
    }
    return rigel_compile_multi(&pattern, &pattern_len, 1, flags, out_err);
}

rigel_matcher_t *rigel_compile_cstr(
    const char *pattern,
    uint32_t flags,
    rigel_status_t *out_err
) {
    if (!pattern) {
        if (out_err) *out_err = RIGEL_ERR_INVALID_ARG;
        return NULL;
    }
    size_t len = strlen(pattern);
    return rigel_compile_multi(&pattern, &len, 1, flags, out_err);
}

void rigel_matcher_free(rigel_matcher_t *m) {
    if (!m) return;
    for (size_t i = 0; i < m->pat_count; i++) {
        if (m->pats[i].kind == RIGEL_PAT_LITERAL) {
            rigel_lit_free(&m->pats[i].lit);
        } else {
            rigel_regex_free(&m->pats[i].re);
        }
    }
    free(m->pats);
    free(m);
}

/* ---- Single-line / span matching ---- */

static bool word_bounds_ok(const char *line, size_t len, size_t start, size_t end) {
    bool left_ok = (start == 0) || !rigel_is_word_byte((uint8_t)line[start - 1]);
    bool right_ok = (end == len) || !rigel_is_word_byte((uint8_t)line[end]);
    return left_ok && right_ok;
}

static bool pat_find_from(
    const rigel_pat_t *pat,
    uint32_t flags,
    const char *line,
    size_t len,
    size_t start_pos,
    rigel_span_t *out
) {
    if (pat->kind == RIGEL_PAT_LITERAL) {
        const rigel_lit_t *lit = &pat->lit;

        /* Whole-line literal match (-F -x) */
        if (flags & RIGEL_FLAG_LINE) {
            if (start_pos > 0 || len != lit->len) {
                return false;
            }
            if (lit->len == 0 || rigel_lit_find(lit, line, len) == 0) {
                out->start = 0;
                out->end = len;
                return true;
            }
            return false;
        }

        size_t pos = start_pos;
        while (pos <= len) {
            size_t off = rigel_lit_find(lit, line + pos, len - pos);
            if (off == SIZE_MAX) {
                return false;
            }
            size_t s = pos + off;
            size_t e = s + lit->len;
            if (!(flags & RIGEL_FLAG_WORD) || word_bounds_ok(line, len, s, e)) {
                out->start = s;
                out->end = e;
                return true;
            }
            if (s >= len) {
                return false;
            }
            pos = s + 1;
        }
        return false;
    }

    /* Regex pattern (-w and -x were already compiled into the NFA) */
    return rigel_regex_find(&pat->re, line, len, start_pos, out);
}

static bool matcher_find_from(
    const rigel_matcher_t *m,
    const char *line,
    size_t len,
    size_t start_pos,
    rigel_span_t *out
) {
    if (m->pat_count == 1) {
        return pat_find_from(&m->pats[0], m->flags, line, len, start_pos, out);
    }

    bool found = false;
    rigel_span_t best = {0, 0};

    for (size_t i = 0; i < m->pat_count; i++) {
        rigel_span_t cur;
        if (pat_find_from(&m->pats[i], m->flags, line, len, start_pos, &cur)) {
            if (!found || cur.start < best.start ||
                (cur.start == best.start && cur.end > best.end)) {
                best = cur;
                found = true;
                if (best.start == start_pos && best.end == len) {
                    break;
                }
            }
        }
    }

    if (found && out) {
        *out = best;
    }
    return found;
}

bool rigel_find_first(
    const rigel_matcher_t *matcher,
    const char *data,
    size_t len,
    rigel_span_t *out_span
) {
    if (!matcher || (!data && len > 0)) {
        return false;
    }
    rigel_span_t span;
    if (!matcher_find_from(matcher, data ? data : "", len, 0, &span)) {
        return false;
    }
    if (out_span) {
        *out_span = span;
    }
    return true;
}

size_t rigel_find_all(
    const rigel_matcher_t *matcher,
    const char *data,
    size_t len,
    rigel_span_t *out_spans,
    size_t max_spans
) {
    if (!matcher || (!data && len > 0)) {
        return 0;
    }
    const char *safe_data = data ? data : "";
    size_t count = 0;
    size_t pos = 0;

    while (pos <= len) {
        rigel_span_t sp;
        if (!matcher_find_from(matcher, safe_data, len, pos, &sp)) {
            break;
        }
        if (out_spans && count < max_spans) {
            out_spans[count] = sp;
        }
        count++;
        if (out_spans && count >= max_spans) {
            break;
        }
        if (sp.end > sp.start) {
            pos = sp.end;
        } else {
            pos = sp.end + 1;
        }
    }
    return count;
}

/* ---- Span collector helper (stack buffer + dynamic growth) ---- */

typedef struct {
    rigel_span_t stack[RIGEL_STACK_SPANS];
    rigel_span_t *heap;
    size_t cap;
    size_t len;
} span_vec_t;

static void sv_init(span_vec_t *sv) {
    sv->heap = NULL;
    sv->cap = RIGEL_STACK_SPANS;
    sv->len = 0;
}

static void sv_free(span_vec_t *sv) {
    free(sv->heap);
    sv->heap = NULL;
}

static rigel_span_t *sv_data(span_vec_t *sv) {
    return sv->heap ? sv->heap : sv->stack;
}

static bool sv_push(span_vec_t *sv, rigel_span_t sp) {
    if (sv->len == sv->cap) {
        size_t new_cap = sv->cap * 2;
        rigel_span_t *nh = (rigel_span_t *)malloc(new_cap * sizeof(rigel_span_t));
        if (!nh) return false;
        memcpy(nh, sv_data(sv), sv->len * sizeof(rigel_span_t));
        free(sv->heap);
        sv->heap = nh;
        sv->cap = new_cap;
    }
    sv_data(sv)[sv->len++] = sp;
    return true;
}

static bool collect_line_matches(
    const rigel_matcher_t *m,
    uint32_t eff_flags,
    const char *line,
    size_t len,
    span_vec_t *sv,
    rigel_status_t *out_err
) {
    sv->len = 0;
    rigel_span_t first;
    if (!matcher_find_from(m, line, len, 0, &first)) {
        return false;
    }
    if (!sv_push(sv, first)) {
        *out_err = RIGEL_ERR_NOMEM;
        return false;
    }

    if (eff_flags & RIGEL_FLAG_ALL_MATCHES) {
        size_t pos = (first.end > first.start) ? first.end : first.end + 1;
        while (pos <= len) {
            rigel_span_t sp;
            if (!matcher_find_from(m, line, len, pos, &sp)) {
                break;
            }
            if (!sv_push(sv, sp)) {
                *out_err = RIGEL_ERR_NOMEM;
                return false;
            }
            pos = (sp.end > sp.start) ? sp.end : sp.end + 1;
        }
    }
    return true;
}

/* ---- Fast newline counting via SIMD memchr ---- */

static size_t count_newlines(const char *buf, size_t len) {
    size_t n = 0;
    const char *p = buf;
    const char *end = buf + len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!nl) break;
        n++;
        p = nl + 1;
    }
    return n;
}

/* Find start of line containing byte offset pos (scans backward to previous '\n') */
static size_t find_line_start(const char *buf, size_t pos) {
    while (pos > 0 && buf[pos - 1] != '\n') {
        pos--;
    }
    return pos;
}

/* Find end of line (offset of '\n' or len) starting at pos */
static size_t find_line_end(const char *buf, size_t len, size_t pos) {
    const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
    return nl ? (size_t)(nl - buf) : len;
}

/* Emit helpers */
static rigel_status_t emit_separator(rigel_callback_t cb, void *userdata) {
    if (!cb) return RIGEL_OK;
    rigel_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = RIGEL_EVENT_SEPARATOR;
    return cb(&ev, userdata) != 0 ? RIGEL_ERR_STOPPED : RIGEL_OK;
}

static rigel_status_t emit_context_line(
    rigel_callback_t cb,
    void *userdata,
    size_t line_num,
    size_t byte_off,
    const char *line,
    size_t line_len
) {
    if (!cb) return RIGEL_OK;
    rigel_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = RIGEL_EVENT_CONTEXT;
    ev.line_number = line_num;
    ev.byte_offset = byte_off;
    ev.line = line;
    ev.line_len = line_len;
    return cb(&ev, userdata) != 0 ? RIGEL_ERR_STOPPED : RIGEL_OK;
}

static rigel_status_t emit_match_line(
    rigel_callback_t cb,
    void *userdata,
    size_t line_num,
    size_t byte_off,
    const char *line,
    size_t line_len,
    const rigel_span_t *spans,
    size_t span_count
) {
    if (!cb) return RIGEL_OK;
    rigel_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = RIGEL_EVENT_MATCH;
    ev.line_number = line_num;
    ev.byte_offset = byte_off;
    ev.line = line;
    ev.line_len = line_len;
    if (spans && span_count > 0) {
        ev.match_start = spans[0].start;
        ev.match_end = spans[0].end;
        ev.spans = spans;
        ev.span_count = span_count;
    }
    return cb(&ev, userdata) != 0 ? RIGEL_ERR_STOPPED : RIGEL_OK;
}

/* ---- Whole-buffer SIMD fast path ---- */

static rigel_status_t search_buf_fast(
    const rigel_matcher_t *m,
    const char *buf,
    size_t len,
    const rigel_opts_t *opts,
    uint32_t eff_flags,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *stats
) {
    const rigel_lit_t *needle = m->fast_needle;
    const bool need_line_num = (eff_flags & RIGEL_FLAG_NO_LINE_NUM) == 0u;
    const size_t before_ctx = opts->before_context;
    const size_t after_ctx = opts->after_context;
    const size_t max_matches = opts->max_matches;
    const bool has_ctx = (before_ctx > 0 || after_ctx > 0);

    size_t search_pos = 0;
    size_t counted_pos = 0;
    size_t counted_line = 1;

    bool has_emitted = false;
    size_t last_emitted_end = 0;

    size_t pend_pos = 0;
    size_t pend_rem = 0;
    size_t pend_line_num = 0;

    span_vec_t sv;
    sv_init(&sv);
    rigel_status_t status = RIGEL_OK;

    /* Scratch array for before-context line offsets */
    size_t *before_starts = NULL;
    if (before_ctx > 0) {
        before_starts = (size_t *)malloc(before_ctx * sizeof(size_t));
        if (!before_starts) {
            sv_free(&sv);
            return RIGEL_ERR_NOMEM;
        }
    }

    while (search_pos < len) {
        size_t hit = rigel_lit_find(needle, buf + search_pos, len - search_pos);
        if (hit == SIZE_MAX) {
            break;
        }
        size_t hit_abs = search_pos + hit;
        size_t line_start = find_line_start(buf, hit_abs);
        size_t line_end = find_line_end(buf, len, hit_abs);
        size_t next_line = (line_end < len) ? (line_end + 1) : len;
        size_t line_len = line_end - line_start;

        /* Verify full match on the enclosing line */
        rigel_status_t err = RIGEL_OK;
        bool matched = collect_line_matches(
            m, eff_flags, buf + line_start, line_len, &sv, &err
        );
        if (err != RIGEL_OK) {
            status = err;
            break;
        }
        if (!matched) {
            search_pos = next_line;
            continue;
        }

        /* Flush pending after-context lines strictly before this match line */
        while (pend_rem > 0 && pend_pos < line_start) {
            size_t ce = find_line_end(buf, len, pend_pos);
            size_t cn = (ce < len) ? (ce + 1) : len;
            status = emit_context_line(
                cb, userdata, need_line_num ? pend_line_num : 0,
                pend_pos, buf + pend_pos, ce - pend_pos
            );
            if (status != RIGEL_OK) goto cleanup;
            has_emitted = true;
            last_emitted_end = cn;
            pend_pos = cn;
            pend_rem--;
            pend_line_num++;
        }
        if (pend_pos >= line_start) {
            pend_rem = 0;
        }

        /* Compute accurate 1-based line number of match line if needed */
        size_t match_line_num = 0;
        if (need_line_num) {
            counted_line += count_newlines(buf + counted_pos, line_start - counted_pos);
            counted_pos = line_start;
            match_line_num = counted_line;
        }

        /* Collect before-context lines (not overlapping already-emitted lines) */
        size_t bcount = 0;
        if (before_ctx > 0 && line_start > last_emitted_end) {
            size_t cur = line_start;
            while (bcount < before_ctx && cur > last_emitted_end) {
                size_t prev_end = cur - 1; /* points to '\n' */
                size_t prev_start = find_line_start(buf, prev_end);
                if (prev_start < last_emitted_end) {
                    break;
                }
                before_starts[bcount++] = prev_start;
                cur = prev_start;
            }
        }

        size_t group_start = (bcount > 0) ? before_starts[bcount - 1] : line_start;
        if (has_ctx && has_emitted && group_start > last_emitted_end) {
            status = emit_separator(cb, userdata);
            if (status != RIGEL_OK) goto cleanup;
        }

        /* Emit before-context lines in forward order */
        for (size_t i = bcount; i > 0; i--) {
            size_t bs = before_starts[i - 1];
            size_t be = find_line_end(buf, len, bs);
            size_t bln = need_line_num ? (match_line_num - i) : 0;
            status = emit_context_line(cb, userdata, bln, bs, buf + bs, be - bs);
            if (status != RIGEL_OK) goto cleanup;
            has_emitted = true;
            last_emitted_end = (be < len) ? (be + 1) : len;
        }

        /* Emit match line */
        stats->lines_matched++;
        stats->total_spans += sv.len;
        status = emit_match_line(
            cb, userdata, match_line_num, line_start,
            buf + line_start, line_len, sv_data(&sv), sv.len
        );
        if (status != RIGEL_OK) goto cleanup;

        has_emitted = true;
        last_emitted_end = next_line;

        if (after_ctx > 0 && next_line < len) {
            pend_pos = next_line;
            pend_rem = after_ctx;
            pend_line_num = need_line_num ? (match_line_num + 1) : 0;
        } else {
            pend_rem = 0;
        }

        search_pos = next_line;

        if (max_matches > 0 && stats->lines_matched >= max_matches) {
            break;
        }
    }

    /* Flush remaining trailing after-context lines */
    while (status == RIGEL_OK && pend_rem > 0 && pend_pos < len) {
        size_t ce = find_line_end(buf, len, pend_pos);
        size_t cn = (ce < len) ? (ce + 1) : len;
        status = emit_context_line(
            cb, userdata, need_line_num ? pend_line_num : 0,
            pend_pos, buf + pend_pos, ce - pend_pos
        );
        if (status != RIGEL_OK) break;
        pend_pos = cn;
        pend_rem--;
        pend_line_num++;
    }

cleanup:
    free(before_starts);
    sv_free(&sv);
    return status;
}

/* ---- Line-by-line buffer search (for -v, multi-pattern, or prefilterless regex) ---- */

typedef struct {
    size_t offset;
    size_t len;
    size_t line_num;
} buf_line_ref_t;

static rigel_status_t search_buf_lines(
    const rigel_matcher_t *m,
    const char *buf,
    size_t len,
    const rigel_opts_t *opts,
    uint32_t eff_flags,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *stats
) {
    const bool invert = (eff_flags & RIGEL_FLAG_INVERT) != 0u;
    const bool need_line_num = (eff_flags & RIGEL_FLAG_NO_LINE_NUM) == 0u;
    const size_t before_ctx = opts->before_context;
    const size_t after_ctx = opts->after_context;
    const size_t max_matches = opts->max_matches;
    const bool has_ctx = (before_ctx > 0 || after_ctx > 0);

    buf_line_ref_t *ring = NULL;
    size_t ring_head = 0;
    size_t ring_count = 0;

    if (before_ctx > 0) {
        ring = (buf_line_ref_t *)malloc(before_ctx * sizeof(buf_line_ref_t));
        if (!ring) return RIGEL_ERR_NOMEM;
    }

    span_vec_t sv;
    sv_init(&sv);
    rigel_status_t status = RIGEL_OK;

    size_t pos = 0;
    size_t line_num = 0;
    size_t after_rem = 0;
    bool has_emitted = false;
    size_t last_emitted_line = 0;
    bool limit_hit = false;

    while (pos < len) {
        size_t line_start = pos;
        size_t line_end = find_line_end(buf, len, pos);
        size_t line_len = line_end - line_start;
        pos = (line_end < len) ? (line_end + 1) : len;
        line_num++;
        stats->lines_scanned++;

        if (limit_hit) {
            if (after_rem > 0) {
                status = emit_context_line(
                    cb, userdata, need_line_num ? line_num : 0,
                    line_start, buf + line_start, line_len
                );
                if (status != RIGEL_OK) break;
                after_rem--;
                if (after_rem == 0) break;
                continue;
            }
            break;
        }

        rigel_status_t err = RIGEL_OK;
        bool raw_match = collect_line_matches(
            m, eff_flags, buf + line_start, line_len, &sv, &err
        );
        if (err != RIGEL_OK) {
            status = err;
            break;
        }

        bool is_match = invert ? !raw_match : raw_match;

        if (is_match) {
            size_t first_line = (ring_count > 0)
                ? ring[(ring_head + before_ctx - ring_count) % before_ctx].line_num
                : line_num;

            if (has_ctx && has_emitted && first_line > last_emitted_line + 1) {
                status = emit_separator(cb, userdata);
                if (status != RIGEL_OK) break;
            }

            /* Flush before-context ring */
            for (size_t i = 0; i < ring_count; i++) {
                size_t idx = (ring_head + before_ctx - ring_count + i) % before_ctx;
                buf_line_ref_t ref = ring[idx];
                status = emit_context_line(
                    cb, userdata, need_line_num ? ref.line_num : 0,
                    ref.offset, buf + ref.offset, ref.len
                );
                if (status != RIGEL_OK) goto cleanup;
                has_emitted = true;
                last_emitted_line = ref.line_num;
            }
            ring_count = 0;

            stats->lines_matched++;
            if (!invert) {
                stats->total_spans += sv.len;
            }
            status = emit_match_line(
                cb, userdata, need_line_num ? line_num : 0,
                line_start, buf + line_start, line_len,
                invert ? NULL : sv_data(&sv),
                invert ? 0 : sv.len
            );
            if (status != RIGEL_OK) break;

            has_emitted = true;
            last_emitted_line = line_num;
            after_rem = after_ctx;

            if (max_matches > 0 && stats->lines_matched >= max_matches) {
                if (after_rem == 0) break;
                limit_hit = true;
            }
        } else if (after_rem > 0) {
            status = emit_context_line(
                cb, userdata, need_line_num ? line_num : 0,
                line_start, buf + line_start, line_len
            );
            if (status != RIGEL_OK) break;
            has_emitted = true;
            last_emitted_line = line_num;
            after_rem--;
        } else if (before_ctx > 0) {
            ring[ring_head].offset = line_start;
            ring[ring_head].len = line_len;
            ring[ring_head].line_num = line_num;
            ring_head = (ring_head + 1) % before_ctx;
            if (ring_count < before_ctx) ring_count++;
        }
    }

cleanup:
    free(ring);
    sv_free(&sv);
    return status;
}

rigel_status_t rigel_search_buf(
    const rigel_matcher_t *matcher,
    const char *buf,
    size_t len,
    const rigel_opts_t *opts,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
) {
    if (!matcher || (!buf && len > 0)) {
        return RIGEL_ERR_INVALID_ARG;
    }

    rigel_opts_t eff_opts = opts ? *opts : rigel_opts_default();
    uint32_t eff_flags = matcher->flags | eff_opts.flags;

    rigel_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    stats.bytes_scanned = len;

    if (len == 0) {
        if (out_stats) *out_stats = stats;
        return RIGEL_OK;
    }

    rigel_status_t st;
    if (matcher->can_fast_buf_scan && !(eff_flags & RIGEL_FLAG_INVERT)) {
        st = search_buf_fast(matcher, buf, len, &eff_opts, eff_flags, cb, userdata, &stats);
        if (out_stats && !(eff_flags & RIGEL_FLAG_NO_LINE_NUM)) {
            stats.lines_scanned = count_newlines(buf, len) + (buf[len - 1] != '\n' ? 1u : 0u);
        }
    } else {
        st = search_buf_lines(matcher, buf, len, &eff_opts, eff_flags, cb, userdata, &stats);
    }

    if (out_stats) {
        *out_stats = stats;
    }
    return st;
}

/* ---- Streaming search engine (for stdin, pipes, chunked feeds) ---- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    size_t line_num;
    size_t byte_off;
} saved_line_t;

struct rigel_stream {
    const rigel_matcher_t *matcher;
    rigel_opts_t opts;
    uint32_t eff_flags;
    rigel_callback_t cb;
    void *userdata;
    rigel_stats_t stats;

    /* Partial line accumulator across chunk boundaries */
    char *partial;
    size_t partial_len;
    size_t partial_cap;

    /* Before-context ring buffer */
    saved_line_t *ring;
    size_t ring_head;
    size_t ring_count;

    size_t line_num;
    size_t byte_pos;
    size_t after_rem;
    bool has_emitted;
    size_t last_emitted_line;
    bool limit_hit;
    bool stopped;
    rigel_status_t sticky_err;

    span_vec_t sv;
};

static rigel_status_t stream_process_line(
    rigel_stream_t *s,
    const char *line,
    size_t line_len,
    size_t byte_off
) {
    if (s->stopped) return s->sticky_err;

    const bool invert = (s->eff_flags & RIGEL_FLAG_INVERT) != 0u;
    const bool need_line_num = (s->eff_flags & RIGEL_FLAG_NO_LINE_NUM) == 0u;
    const size_t before_ctx = s->opts.before_context;
    const size_t after_ctx = s->opts.after_context;
    const size_t max_matches = s->opts.max_matches;
    const bool has_ctx = (before_ctx > 0 || after_ctx > 0);

    s->line_num++;
    s->stats.lines_scanned++;

    if (s->limit_hit) {
        if (s->after_rem > 0) {
            rigel_status_t st = emit_context_line(
                s->cb, s->userdata, need_line_num ? s->line_num : 0,
                byte_off, line, line_len
            );
            if (st != RIGEL_OK) {
                s->stopped = true;
                s->sticky_err = st;
                return st;
            }
            s->after_rem--;
            if (s->after_rem == 0) {
                s->stopped = true;
                s->sticky_err = RIGEL_OK;
            }
        }
        return RIGEL_OK;
    }

    rigel_status_t err = RIGEL_OK;
    bool raw_match = collect_line_matches(
        s->matcher, s->eff_flags, line, line_len, &s->sv, &err
    );
    if (err != RIGEL_OK) {
        s->stopped = true;
        s->sticky_err = err;
        return err;
    }

    bool is_match = invert ? !raw_match : raw_match;

    if (is_match) {
        size_t first_line = (s->ring_count > 0)
            ? s->ring[(s->ring_head + before_ctx - s->ring_count) % before_ctx].line_num
            : s->line_num;

        if (has_ctx && s->has_emitted && first_line > s->last_emitted_line + 1) {
            rigel_status_t st = emit_separator(s->cb, s->userdata);
            if (st != RIGEL_OK) {
                s->stopped = true;
                s->sticky_err = st;
                return st;
            }
        }

        for (size_t i = 0; i < s->ring_count; i++) {
            size_t idx = (s->ring_head + before_ctx - s->ring_count + i) % before_ctx;
            saved_line_t *sl = &s->ring[idx];
            rigel_status_t st = emit_context_line(
                s->cb, s->userdata, need_line_num ? sl->line_num : 0,
                sl->byte_off, sl->data ? sl->data : "", sl->len
            );
            if (st != RIGEL_OK) {
                s->stopped = true;
                s->sticky_err = st;
                return st;
            }
            s->has_emitted = true;
            s->last_emitted_line = sl->line_num;
        }
        s->ring_count = 0;

        s->stats.lines_matched++;
        if (!invert) {
            s->stats.total_spans += s->sv.len;
        }
        rigel_status_t st = emit_match_line(
            s->cb, s->userdata, need_line_num ? s->line_num : 0,
            byte_off, line, line_len,
            invert ? NULL : sv_data(&s->sv),
            invert ? 0 : s->sv.len
        );
        if (st != RIGEL_OK) {
            s->stopped = true;
            s->sticky_err = st;
            return st;
        }

        s->has_emitted = true;
        s->last_emitted_line = s->line_num;
        s->after_rem = after_ctx;

        if (max_matches > 0 && s->stats.lines_matched >= max_matches) {
            if (s->after_rem == 0) {
                s->stopped = true;
                s->sticky_err = RIGEL_OK;
            } else {
                s->limit_hit = true;
            }
        }
    } else if (s->after_rem > 0) {
        rigel_status_t st = emit_context_line(
            s->cb, s->userdata, need_line_num ? s->line_num : 0,
            byte_off, line, line_len
        );
        if (st != RIGEL_OK) {
            s->stopped = true;
            s->sticky_err = st;
            return st;
        }
        s->has_emitted = true;
        s->last_emitted_line = s->line_num;
        s->after_rem--;
    } else if (before_ctx > 0) {
        saved_line_t *slot = &s->ring[s->ring_head];
        if (line_len > slot->cap) {
            size_t new_cap = line_len < 128 ? 128 : line_len;
            char *nd = (char *)realloc(slot->data, new_cap);
            if (!nd) {
                s->stopped = true;
                s->sticky_err = RIGEL_ERR_NOMEM;
                return RIGEL_ERR_NOMEM;
            }
            slot->data = nd;
            slot->cap = new_cap;
        }
        if (line_len > 0) {
            memcpy(slot->data, line, line_len);
        }
        slot->len = line_len;
        slot->line_num = s->line_num;
        slot->byte_off = byte_off;
        s->ring_head = (s->ring_head + 1) % before_ctx;
        if (s->ring_count < before_ctx) s->ring_count++;
    }

    return RIGEL_OK;
}

static bool partial_append(rigel_stream_t *s, const char *data, size_t len) {
    if (len == 0) return true;
    size_t needed = s->partial_len + len;
    if (needed > s->partial_cap) {
        size_t new_cap = s->partial_cap ? s->partial_cap * 2 : 256;
        while (new_cap < needed) {
            new_cap *= 2;
        }
        char *nb = (char *)realloc(s->partial, new_cap);
        if (!nb) return false;
        s->partial = nb;
        s->partial_cap = new_cap;
    }
    memcpy(s->partial + s->partial_len, data, len);
    s->partial_len += len;
    return true;
}

rigel_stream_t *rigel_stream_new(
    const rigel_matcher_t *matcher,
    const rigel_opts_t *opts,
    rigel_callback_t cb,
    void *userdata
) {
    if (!matcher) return NULL;

    rigel_stream_t *s = (rigel_stream_t *)calloc(1, sizeof(rigel_stream_t));
    if (!s) return NULL;

    s->matcher = matcher;
    s->opts = opts ? *opts : rigel_opts_default();
    s->eff_flags = matcher->flags | s->opts.flags;
    s->cb = cb;
    s->userdata = userdata;
    sv_init(&s->sv);

    if (s->opts.before_context > 0) {
        s->ring = (saved_line_t *)calloc(s->opts.before_context, sizeof(saved_line_t));
        if (!s->ring) {
            free(s);
            return NULL;
        }
    }
    return s;
}

rigel_status_t rigel_stream_feed(rigel_stream_t *s, const char *chunk, size_t len) {
    if (!s || (!chunk && len > 0)) {
        return RIGEL_ERR_INVALID_ARG;
    }
    if (s->stopped) {
        return s->sticky_err;
    }
    if (len == 0) {
        return RIGEL_OK;
    }

    s->stats.bytes_scanned += len;
    size_t pos = 0;

    while (pos < len && !s->stopped) {
        const char *nl = (const char *)memchr(chunk + pos, '\n', len - pos);
        if (!nl) {
            if (!partial_append(s, chunk + pos, len - pos)) {
                s->stopped = true;
                s->sticky_err = RIGEL_ERR_NOMEM;
                return RIGEL_ERR_NOMEM;
            }
            break;
        }

        size_t seg_len = (size_t)(nl - (chunk + pos));
        if (s->partial_len > 0) {
            if (!partial_append(s, chunk + pos, seg_len)) {
                s->stopped = true;
                s->sticky_err = RIGEL_ERR_NOMEM;
                return RIGEL_ERR_NOMEM;
            }
            size_t line_off = s->byte_pos;
            size_t full_len = s->partial_len;
            s->byte_pos += full_len + 1;
            s->partial_len = 0;

            rigel_status_t st = stream_process_line(s, s->partial, full_len, line_off);
            if (st != RIGEL_OK) return st;
        } else {
            size_t line_off = s->byte_pos;
            s->byte_pos += seg_len + 1;

            rigel_status_t st = stream_process_line(s, chunk + pos, seg_len, line_off);
            if (st != RIGEL_OK) return st;
        }

        pos += seg_len + 1;
    }

    return s->stopped ? s->sticky_err : RIGEL_OK;
}

rigel_status_t rigel_stream_finish(rigel_stream_t *s, rigel_stats_t *out_stats) {
    if (!s) return RIGEL_ERR_INVALID_ARG;

    rigel_status_t st = s->stopped ? s->sticky_err : RIGEL_OK;
    if (!s->stopped && s->partial_len > 0) {
        size_t line_off = s->byte_pos;
        size_t full_len = s->partial_len;
        s->byte_pos += full_len;
        s->partial_len = 0;
        st = stream_process_line(s, s->partial, full_len, line_off);
    }

    if (out_stats) {
        *out_stats = s->stats;
    }
    return st;
}

void rigel_stream_free(rigel_stream_t *s) {
    if (!s) return;
    free(s->partial);
    if (s->ring) {
        for (size_t i = 0; i < s->opts.before_context; i++) {
            free(s->ring[i].data);
        }
        free(s->ring);
    }
    sv_free(&s->sv);
    free(s);
}
