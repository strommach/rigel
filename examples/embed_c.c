/*
 * embed_c.c - Minimal example showing how to embed librigel in any C/C++ app.
 *
 * Build standalone with zero dependencies (pure C99 core):
 *   cc -std=c99 -O3 -Iinclude -Isrc examples/embed_c.c \
 *      src/rigel_literal.c src/rigel_regex.c src/rigel_core.c -o embed_c
 */

#include "rigel.h"

#include <stdio.h>
#include <string.h>

static int on_event(const rigel_event_t *ev, void *userdata) {
    (void)userdata;
    if (ev->kind == RIGEL_EVENT_SEPARATOR) {
        puts("--");
    } else if (ev->kind == RIGEL_EVENT_CONTEXT) {
        printf("  %zu- %.*s\n", ev->line_number, (int)ev->line_len, ev->line);
    } else {
        printf("  %zu: %.*s  (match [%zu..%zu))\n",
               ev->line_number, (int)ev->line_len, ev->line,
               ev->match_start, ev->match_end);
    }
    return 0;
}

int main(void) {
    const char *log_data =
        "2026-11-29 INFO  server booted\n"
        "2026-11-29 WARN  cache miss key=alpha\n"
        "2026-11-29 ERROR status=503 upstream timeout\n"
        "2026-11-29 INFO  retrying request\n"
        "2026-11-29 INFO  health check ok\n"
        "2026-11-29 ERROR status=404 route missing\n";

    rigel_status_t err = RIGEL_OK;
    rigel_matcher_t *m = rigel_compile_cstr("ERROR status=[0-9]{3}", RIGEL_FLAG_NONE, &err);
    if (!m) {
        fprintf(stderr, "compile error: %s\n", rigel_strerror(err));
        return 1;
    }

    printf("=== Buffer search with 1 line of context ===\n");
    rigel_opts_t opts = rigel_opts_default();
    opts.before_context = 1;
    opts.after_context = 1;

    rigel_stats_t stats = {0};
    rigel_search_buf(m, log_data, strlen(log_data), &opts, on_event, NULL, &stats);
    printf("Matched %zu / %zu lines (%zu bytes)\n\n",
           stats.lines_matched, stats.lines_scanned, stats.bytes_scanned);

    printf("=== Direct span extraction (rigel_find_all) ===\n");
    rigel_matcher_t *num = rigel_compile_cstr("[0-9]+", RIGEL_FLAG_NONE, &err);
    const char *sample = "ports: 80, 443, 8080";
    rigel_span_t spans[8];
    size_t found = rigel_find_all(num, sample, strlen(sample), spans, 8);
    for (size_t i = 0; i < found; i++) {
        printf("  span[%zu]: %.*s\n",
               i, (int)(spans[i].end - spans[i].start), sample + spans[i].start);
    }

    rigel_matcher_free(num);
    rigel_matcher_free(m);
    return 0;
}
