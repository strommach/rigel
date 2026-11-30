/*
 * test_core.c - Unit test suite for librigel (literal, regex, core, streaming, fs).
 */

#include "rigel.h"
#include "rigel_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond) do { \
    if (cond) { \
        g_passed++; \
    } else { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_SZ(a, b) do { \
    size_t _a = (a), _b = (b); \
    if (_a == _b) { \
        g_passed++; \
    } else { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s (%zu) != %s (%zu)\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
    } \
} while (0)

/* ---- Event recorder for comparing search_buf vs stream ---- */

typedef struct {
    rigel_event_kind_t kind;
    size_t line_number;
    size_t byte_offset;
    size_t match_start;
    size_t match_end;
    size_t span_count;
    char text[128];
} rec_event_t;

typedef struct {
    rec_event_t items[128];
    size_t count;
    size_t stop_after;
} rec_t;

static int record_cb(const rigel_event_t *ev, void *ud) {
    rec_t *r = (rec_t *)ud;
    if (r->count < 128) {
        rec_event_t *slot = &r->items[r->count++];
        memset(slot, 0, sizeof(*slot));
        slot->kind = ev->kind;
        slot->line_number = ev->line_number;
        slot->byte_offset = ev->byte_offset;
        slot->match_start = ev->match_start;
        slot->match_end = ev->match_end;
        slot->span_count = ev->span_count;
        if (ev->line && ev->line_len > 0) {
            size_t n = ev->line_len < sizeof(slot->text) - 1
                ? ev->line_len : sizeof(slot->text) - 1;
            memcpy(slot->text, ev->line, n);
            slot->text[n] = '\0';
        }
    }
    if (r->stop_after > 0 && r->count >= r->stop_after) {
        return 1;
    }
    return 0;
}

static void assert_match(
    const char *pat,
    uint32_t flags,
    const char *text,
    bool expected,
    size_t exp_start,
    size_t exp_end
) {
    rigel_status_t err = RIGEL_OK;
    rigel_matcher_t *m = rigel_compile_cstr(pat, flags, &err);
    CHECK(m != NULL && err == RIGEL_OK);
    if (!m) return;

    rigel_span_t sp = {0, 0};
    bool ok = rigel_find_first(m, text, strlen(text), &sp);
    CHECK(ok == expected);
    if (ok && expected) {
        CHECK_EQ_SZ(sp.start, exp_start);
        CHECK_EQ_SZ(sp.end, exp_end);
    }
    rigel_matcher_free(m);
}

static void test_literal_matching(void) {
    /* Case-sensitive */
    assert_match("hello", RIGEL_FLAG_FIXED, "say hello world", true, 4, 9);
    assert_match("hello", RIGEL_FLAG_FIXED, "say HELLO world", false, 0, 0);
    assert_match("x", RIGEL_FLAG_FIXED, "abcxyz", true, 3, 4);
    assert_match("xyz", RIGEL_FLAG_FIXED, "xy", false, 0, 0);
    assert_match("", RIGEL_FLAG_FIXED, "anything", true, 0, 0);
    assert_match("a.b*c", RIGEL_FLAG_FIXED, "xxa.b*cyy", true, 2, 7);

    /* Case-insensitive: pure alpha (BMH), non-alpha rare byte (memchr), 1-byte */
    assert_match("hello", RIGEL_FLAG_FIXED | RIGEL_FLAG_ICASE, "say HeLLo world", true, 4, 9);
    assert_match("foo_bar", RIGEL_FLAG_FIXED | RIGEL_FLAG_ICASE, "xxFOO_BARyy", true, 2, 9);
    assert_match("Z", RIGEL_FLAG_FIXED | RIGEL_FLAG_ICASE, "abcxyz", true, 5, 6);
    assert_match(":", RIGEL_FLAG_FIXED | RIGEL_FLAG_ICASE, "a:b", true, 1, 2);

    /* Smart case */
    assert_match("hello", RIGEL_FLAG_FIXED | RIGEL_FLAG_SMART_CASE, "HELLO", true, 0, 5);
    assert_match("Hello", RIGEL_FLAG_FIXED | RIGEL_FLAG_SMART_CASE, "hello", false, 0, 0);
    assert_match("Hello", RIGEL_FLAG_FIXED | RIGEL_FLAG_SMART_CASE, "Hello", true, 0, 5);

    /* Word & line match */
    assert_match("foo", RIGEL_FLAG_FIXED | RIGEL_FLAG_WORD, "foobar foo baz", true, 7, 10);
    assert_match("foo", RIGEL_FLAG_FIXED | RIGEL_FLAG_WORD, "foobar_foo", false, 0, 0);
    assert_match("foo", RIGEL_FLAG_FIXED | RIGEL_FLAG_LINE, "foo", true, 0, 3);
    assert_match("foo", RIGEL_FLAG_FIXED | RIGEL_FLAG_LINE, "foo ", false, 0, 0);

    /* Embedded NUL byte support via explicit length */
    rigel_status_t err = RIGEL_OK;
    const char pat_nul[] = {'a', '\0', 'b'};
    const char data_nul[] = {'x', 'a', '\0', 'b', 'y'};
    rigel_matcher_t *m = rigel_compile(pat_nul, sizeof(pat_nul), RIGEL_FLAG_FIXED, &err);
    CHECK(m != NULL && err == RIGEL_OK);
    rigel_span_t sp = {0, 0};
    CHECK(rigel_find_first(m, data_nul, sizeof(data_nul), &sp));
    CHECK_EQ_SZ(sp.start, 1);
    CHECK_EQ_SZ(sp.end, 4);
    rigel_matcher_free(m);
}

static void test_regex_matching(void) {
    /* Pure literal auto-downgrade */
    assert_match("rigel", RIGEL_FLAG_NONE, "hello rigel!", true, 6, 11);

    /* Wildcard & quantifiers */
    assert_match("a.c", 0, "xxabcyy", true, 2, 5);
    assert_match("a.c", 0, "a\nc", false, 0, 0);
    assert_match("ab*c", 0, "ac", true, 0, 2);
    assert_match("ab+c", 0, "ac", false, 0, 0);
    assert_match("ab+c", 0, "abbbc", true, 0, 5);
    assert_match("ab?c", 0, "abc", true, 0, 3);
    assert_match("ab?c", 0, "ac", true, 0, 2);
    assert_match("a{3}", 0, "baaaab", true, 1, 4);
    assert_match("a{2,4}", 0, "baaaaab", true, 1, 5);
    assert_match("a{2,}", 0, "ba", false, 0, 0);
    assert_match("a{2,}", 0, "baaa", true, 1, 4);

    /* Greedy vs lazy */
    assert_match("a+", 0, "aaab", true, 0, 3);
    assert_match("a+?", 0, "aaab", true, 0, 1);
    assert_match("\".*\"", 0, "\"a\" and \"b\"", true, 0, 11);
    assert_match("\".*?\"", 0, "\"a\" and \"b\"", true, 0, 3);
    assert_match("a{1,4}?", 0, "aaaa", true, 0, 1);

    /* Character classes & shorthands */
    assert_match("[a-z]+", 0, "123abc456", true, 3, 6);
    assert_match("[^0-9]+", 0, "123abc456", true, 3, 6);
    assert_match("[]a]+", 0, "x]a]y", true, 1, 4);
    assert_match("[-a]+", 0, "x-a-y", true, 1, 4);
    assert_match("\\d{4}-\\d{2}-\\d{2}", 0, "date: 2026-11-29.", true, 6, 16);
    assert_match("[\\d_]+", 0, "ab12_34cd", true, 2, 7);
    assert_match("\\w+\\s+\\w+", 0, "  foo\tbar  ", true, 2, 9);
    assert_match("\\x41\\x42", 0, "zzAByy", true, 2, 4);

    /* Anchors & word boundaries */
    assert_match("^foo", 0, "foo bar", true, 0, 3);
    assert_match("^foo", 0, "bar foo", false, 0, 0);
    assert_match("bar$", 0, "foo bar", true, 4, 7);
    assert_match("bar$", 0, "bar foo", false, 0, 0);
    assert_match("^exact$", 0, "exact", true, 0, 5);
    assert_match("\\bcat\\b", 0, "scatter cat!", true, 8, 11);
    assert_match("\\Bcat\\B", 0, "scatter cat", true, 1, 4);

    /* Alternation & leftmost-first priority */
    assert_match("foo|bar|baz", 0, "xxbaryy", true, 2, 5);
    assert_match("foo|foobar", 0, "foobar", true, 0, 3);
    assert_match("foobar|foo", 0, "foobar", true, 0, 6);
    assert_match("(?:ab|cd)+", 0, "xxabcdabyy", true, 2, 8);

    /* Case-insensitive regex */
    assert_match("[a-c]+\\d+", RIGEL_FLAG_ICASE, "xxAbC99yy", true, 2, 7);
    assert_match("foo.*bar", RIGEL_FLAG_ICASE, "FOO---BAR", true, 0, 9);

    /* Regex with -w and -x */
    assert_match("foo|foobar", RIGEL_FLAG_WORD, "foobar", true, 0, 6);
    assert_match("foo|foobar", RIGEL_FLAG_LINE, "foobar", true, 0, 6);
    assert_match("foo|bar", RIGEL_FLAG_LINE, "foobar", false, 0, 0);

    /* Prefix-skipping regex with repeated prefix misses */
    assert_match("foo[0-9]+", 0, "fooxxxfooyyyfoofoo42zz", true, 15, 20);

    /* Linear-time guarantee: pathological patterns that hang backtracking engines */
    assert_match("(a+)+b", 0, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaac", false, 0, 0);
    assert_match(
        "a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?aaaaaaaaaaaaaaaaaaaa",
        0,
        "aaaaaaaaaaaaaaaaaaaa",
        true,
        0,
        20
    );

    /* Syntax errors must fail cleanly */
    const char *bad[] = {"[abc", "(abc", "*abc", "+abc", "?abc", "a{5,2}", "abc\\", "\\xZZ"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        rigel_status_t err = RIGEL_OK;
        rigel_matcher_t *m = rigel_compile_cstr(bad[i], 0, &err);
        CHECK(m == NULL);
        CHECK(err == RIGEL_ERR_SYNTAX);
    }
}

static void test_find_all_and_multi(void) {
    rigel_status_t err = RIGEL_OK;
    rigel_matcher_t *m = rigel_compile_cstr("[0-9]+", 0, &err);
    CHECK(m != NULL);

    rigel_span_t spans[8];
    size_t n = rigel_find_all(m, "a12 b345 c6", 11, spans, 8);
    CHECK_EQ_SZ(n, 3);
    CHECK_EQ_SZ(spans[0].start, 1); CHECK_EQ_SZ(spans[0].end, 3);
    CHECK_EQ_SZ(spans[1].start, 5); CHECK_EQ_SZ(spans[1].end, 8);
    CHECK_EQ_SZ(spans[2].start, 10); CHECK_EQ_SZ(spans[2].end, 11);
    rigel_matcher_free(m);

    /* Multi-pattern */
    const char *pats[] = {"alpha", "beta", "gamma"};
    rigel_matcher_t *mm = rigel_compile_multi(pats, NULL, 3, RIGEL_FLAG_FIXED, &err);
    CHECK(mm != NULL);
    n = rigel_find_all(mm, "gamma and alpha and beta", 24, spans, 8);
    CHECK_EQ_SZ(n, 3);
    CHECK_EQ_SZ(spans[0].start, 0);  CHECK_EQ_SZ(spans[0].end, 5);
    CHECK_EQ_SZ(spans[1].start, 10); CHECK_EQ_SZ(spans[1].end, 15);
    CHECK_EQ_SZ(spans[2].start, 20); CHECK_EQ_SZ(spans[2].end, 24);
    rigel_matcher_free(mm);
}

static void test_buffer_and_stream_equivalence(void) {
    const char *doc =
        "line 1: intro\n"
        "line 2: hit one\n"
        "line 3: gap a\n"
        "line 4: gap b\n"
        "line 5: gap c\n"
        "line 6: hit two hit again\n"
        "line 7: tail a\n"
        "line 8: hit three\n"
        "line 9: end without newline";

    size_t doc_len = strlen(doc);

    /* Test both fast SIMD buffer path (literal) and line path (prefilterless regex) */
    const char *test_pats[] = {"hit", "hit|nonexistent"};
    for (size_t p = 0; p < 2; p++) {
        rigel_status_t err = RIGEL_OK;
        rigel_matcher_t *m = rigel_compile_cstr(test_pats[p], 0, &err);
        CHECK(m != NULL);

        rigel_opts_t opts = rigel_opts_default();
        opts.before_context = 1;
        opts.after_context = 1;
        opts.flags = RIGEL_FLAG_ALL_MATCHES;

        rec_t buf_rec;
        memset(&buf_rec, 0, sizeof(buf_rec));
        rigel_stats_t buf_stats;
        rigel_status_t st = rigel_search_buf(m, doc, doc_len, &opts, record_cb, &buf_rec, &buf_stats);
        CHECK(st == RIGEL_OK);
        CHECK_EQ_SZ(buf_stats.lines_matched, 3);
        CHECK_EQ_SZ(buf_stats.total_spans, 4);

        /* Verify exact sequence:
         * 1(C), 2(M), 3(C), --, 5(C), 6(M), 7(C), 8(M), 9(C)
         */
        CHECK_EQ_SZ(buf_rec.count, 9);
        CHECK(buf_rec.items[0].kind == RIGEL_EVENT_CONTEXT && buf_rec.items[0].line_number == 1);
        CHECK(buf_rec.items[1].kind == RIGEL_EVENT_MATCH   && buf_rec.items[1].line_number == 2);
        CHECK(buf_rec.items[2].kind == RIGEL_EVENT_CONTEXT && buf_rec.items[2].line_number == 3);
        CHECK(buf_rec.items[3].kind == RIGEL_EVENT_SEPARATOR);
        CHECK(buf_rec.items[4].kind == RIGEL_EVENT_CONTEXT && buf_rec.items[4].line_number == 5);
        CHECK(buf_rec.items[5].kind == RIGEL_EVENT_MATCH   && buf_rec.items[5].line_number == 6);
        CHECK_EQ_SZ(buf_rec.items[5].span_count, 2);
        CHECK(buf_rec.items[6].kind == RIGEL_EVENT_CONTEXT && buf_rec.items[6].line_number == 7);
        CHECK(buf_rec.items[7].kind == RIGEL_EVENT_MATCH   && buf_rec.items[7].line_number == 8);
        CHECK(buf_rec.items[8].kind == RIGEL_EVENT_CONTEXT && buf_rec.items[8].line_number == 9);

        /* Feed 1 byte at a time into rigel_stream and verify identical output! */
        rec_t str_rec;
        memset(&str_rec, 0, sizeof(str_rec));
        rigel_stream_t *s = rigel_stream_new(m, &opts, record_cb, &str_rec);
        CHECK(s != NULL);
        for (size_t i = 0; i < doc_len; i++) {
            CHECK(rigel_stream_feed(s, doc + i, 1) == RIGEL_OK);
        }
        rigel_stats_t str_stats;
        CHECK(rigel_stream_finish(s, &str_stats) == RIGEL_OK);
        rigel_stream_free(s);

        CHECK_EQ_SZ(str_stats.lines_matched, buf_stats.lines_matched);
        CHECK_EQ_SZ(str_stats.total_spans, buf_stats.total_spans);
        CHECK_EQ_SZ(str_rec.count, buf_rec.count);
        for (size_t i = 0; i < buf_rec.count && i < str_rec.count; i++) {
            CHECK(str_rec.items[i].kind == buf_rec.items[i].kind);
            CHECK_EQ_SZ(str_rec.items[i].line_number, buf_rec.items[i].line_number);
            CHECK_EQ_SZ(str_rec.items[i].byte_offset, buf_rec.items[i].byte_offset);
            CHECK(strcmp(str_rec.items[i].text, buf_rec.items[i].text) == 0);
        }

        rigel_matcher_free(m);
    }
}

static void test_invert_max_and_early_stop(void) {
    const char *doc = "keep 1\ndrop\nkeep 2\nkeep 3\n";
    rigel_status_t err = RIGEL_OK;
    rigel_matcher_t *m = rigel_compile_cstr("drop", RIGEL_FLAG_FIXED, &err);
    CHECK(m != NULL);

    /* Invert + max_matches */
    rigel_opts_t opts = rigel_opts_default();
    opts.flags = RIGEL_FLAG_INVERT;
    opts.max_matches = 2;

    rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rigel_stats_t stats;
    CHECK(rigel_search_buf(m, doc, strlen(doc), &opts, record_cb, &rec, &stats) == RIGEL_OK);
    CHECK_EQ_SZ(stats.lines_matched, 2);
    CHECK_EQ_SZ(rec.count, 2);
    CHECK(strcmp(rec.items[0].text, "keep 1") == 0);
    CHECK(strcmp(rec.items[1].text, "keep 2") == 0);

    /* Early stop from callback */
    opts.flags = 0;
    opts.max_matches = 0;
    memset(&rec, 0, sizeof(rec));
    rec.stop_after = 1;
    CHECK(rigel_search_buf(m, doc, strlen(doc), &opts, record_cb, &rec, &stats) == RIGEL_ERR_STOPPED);
    CHECK_EQ_SZ(rec.count, 1);

    rigel_matcher_free(m);
}

static void test_fs_helpers(void) {
    const char text_data[] = "hello world\nline 2\n";
    const char bin_data[] = {'h', 'i', '\0', 'b', 'i', 'n'};
    CHECK(!rigel_is_binary(text_data, sizeof(text_data) - 1));
    CHECK(rigel_is_binary(bin_data, sizeof(bin_data)));

    CHECK(rigel_glob_match("*.c", "rigel_core.c"));
    CHECK(!rigel_glob_match("*.c", "rigel_core.h"));
    CHECK(rigel_glob_match("test_?.sh", "test_1.sh"));
    CHECK(!rigel_glob_match("test_?.sh", "test_12.sh"));
    CHECK(rigel_glob_match("file[0-9].txt", "file7.txt"));
    CHECK(!rigel_glob_match("file[0-9].txt", "filea.txt"));
    CHECK(rigel_glob_match("file[!0-9].txt", "filea.txt"));
    CHECK(rigel_glob_match("*foo*bar*", "xxfooyybarzz"));
}

int main(void) {
    test_literal_matching();
    test_regex_matching();
    test_find_all_and_multi();
    test_buffer_and_stream_equivalence();
    test_invert_max_and_early_stop();
    test_fs_helpers();

    printf("test_core: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
