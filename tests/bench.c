/*
 * bench.c - Microbenchmark measuring librigel search throughput (MB/s).
 */

#include "rigel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_sec(void) {
    return (double)clock() / (double)CLOCKS_PER_SEC;
}

static void run_bench(
    const char *label,
    const char *buf,
    size_t len,
    const char *pattern,
    uint32_t compile_flags,
    uint32_t search_flags,
    int iters
) {
    rigel_status_t err = RIGEL_OK;
    rigel_matcher_t *m = rigel_compile_cstr(pattern, compile_flags, &err);
    if (!m) {
        fprintf(stderr, "compile failed for %s: %s\n", label, rigel_strerror(err));
        return;
    }

    rigel_opts_t opts = rigel_opts_default();
    opts.flags = search_flags;

    rigel_stats_t stats = {0};
    double t0 = now_sec();
    for (int i = 0; i < iters; i++) {
        rigel_search_buf(m, buf, len, &opts, NULL, NULL, &stats);
    }
    double elapsed = now_sec() - t0;
    double total_mb = ((double)len * (double)iters) / (1024.0 * 1024.0);
    double mb_s = elapsed > 0.0 ? (total_mb / elapsed) : 0.0;

    printf("  %-34s  %8.1f MB/s  (matches=%zu, %.1f ms)\n",
           label, mb_s, stats.lines_matched, elapsed * 1000.0);

    rigel_matcher_free(m);
}

int main(void) {
    /* Build a 32 MiB synthetic source-code-like corpus with sparse matches */
    const size_t corpus_size = 32u * 1024u * 1024u;
    char *buf = (char *)malloc(corpus_size);
    if (!buf) {
        fprintf(stderr, "OOM allocating benchmark corpus\n");
        return 1;
    }

    const char *filler =
        "static inline uint32_t compute_hash_value(const char *input, size_t length);\n";
    const char *hit_line =
        "RIGEL_NEEDLE_2026: error_code=404 status=OK latency_ms=12\n";
    size_t flen = strlen(filler);
    size_t hlen = strlen(hit_line);

    size_t pos = 0;
    size_t line_idx = 0;
    while (pos + flen + hlen < corpus_size) {
        if ((line_idx % 4096u) == 2048u) {
            memcpy(buf + pos, hit_line, hlen);
            pos += hlen;
        } else {
            memcpy(buf + pos, filler, flen);
            pos += flen;
        }
        line_idx++;
    }

    printf("Rigel %s microbenchmark (corpus: %.1f MiB, %zu lines)\n",
           rigel_version(), (double)pos / (1024.0 * 1024.0), line_idx);

    run_bench("literal (no line num)",          buf, pos, "RIGEL_NEEDLE_2026",
              RIGEL_FLAG_FIXED, RIGEL_FLAG_NO_LINE_NUM, 8);
    run_bench("literal (with line num)",        buf, pos, "RIGEL_NEEDLE_2026",
              RIGEL_FLAG_FIXED, 0, 8);
    run_bench("literal icase (non-alpha rare)", buf, pos, "rigel_needle_2026",
              RIGEL_FLAG_FIXED | RIGEL_FLAG_ICASE, RIGEL_FLAG_NO_LINE_NUM, 8);
    run_bench("literal icase (BMH alpha)",      buf, pos, "rigelneedle",
              RIGEL_FLAG_FIXED | RIGEL_FLAG_ICASE, RIGEL_FLAG_NO_LINE_NUM, 4);
    run_bench("regex with literal prefilter",   buf, pos, "error_code=[0-9]{3} status=OK",
              0, RIGEL_FLAG_NO_LINE_NUM, 8);
    run_bench("regex alt + inner prefilter",    buf, pos, "(404|500) status=[A-Z]{2}",
              0, RIGEL_FLAG_NO_LINE_NUM, 8);
    run_bench("regex pure NFA (no prefilter)",  buf, pos, "[0-9]{3}|[A-Z]{5}",
              0, RIGEL_FLAG_NO_LINE_NUM, 2);

    free(buf);
    return 0;
}
