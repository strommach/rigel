/*
 * rigel.h - Pure C99 zero-dependency grep & pattern matching library.
 *
 * Design goals:
 *   - Pure ISO C99 core with zero OS dependencies (embed anywhere).
 *   - Clean C ABI with explicit pointer+length slices (C++ & FFI friendly).
 *   - Immutable, thread-safe compiled matchers (share across threads).
 *   - SIMD-accelerated literal scanning via libc memchr + linear-time NFA regex.
 */

#ifndef RIGEL_H
#define RIGEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RIGEL_VERSION_MAJOR 0
#define RIGEL_VERSION_MINOR 1
#define RIGEL_VERSION_PATCH 0
#define RIGEL_VERSION_STRING "0.1.0"

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(RIGEL_BUILDING_SHARED)
#    define RIGEL_API __declspec(dllexport)
#  elif defined(RIGEL_USING_SHARED)
#    define RIGEL_API __declspec(dllimport)
#  else
#    define RIGEL_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  if defined(RIGEL_BUILDING_SHARED)
#    define RIGEL_API __attribute__((visibility("default")))
#  else
#    define RIGEL_API
#  endif
#else
#  define RIGEL_API
#endif

/* Return status codes */
typedef enum {
    RIGEL_OK = 0,
    RIGEL_ERR_INVALID_ARG = 1,
    RIGEL_ERR_NOMEM = 2,
    RIGEL_ERR_SYNTAX = 3,
    RIGEL_ERR_IO = 4,
    RIGEL_ERR_STOPPED = 5
} rigel_status_t;

/* Compile and search behavior flags */
enum {
    RIGEL_FLAG_NONE        = 0u,
    RIGEL_FLAG_FIXED       = 1u << 0, /* Treat pattern as literal string (-F) */
    RIGEL_FLAG_ICASE       = 1u << 1, /* ASCII case-insensitive match (-i) */
    RIGEL_FLAG_INVERT      = 1u << 2, /* Select non-matching lines (-v) */
    RIGEL_FLAG_WORD        = 1u << 3, /* Match whole words only (-w) */
    RIGEL_FLAG_LINE        = 1u << 4, /* Match whole lines only (-x) */
    RIGEL_FLAG_SMART_CASE  = 1u << 5, /* Case-insensitive if pattern is all lowercase */
    RIGEL_FLAG_ALL_MATCHES = 1u << 6, /* Collect all non-overlapping spans per line */
    RIGEL_FLAG_NO_LINE_NUM = 1u << 7  /* Skip line-number counting for max speed */
};

/* Half-open byte span [start, end) relative to a line or buffer */
typedef struct {
    size_t start;
    size_t end;
} rigel_span_t;

/* Event kinds delivered to search callbacks */
typedef enum {
    RIGEL_EVENT_MATCH = 0,     /* A matching line */
    RIGEL_EVENT_CONTEXT = 1,   /* A before/after context line (-A/-B/-C) */
    RIGEL_EVENT_SEPARATOR = 2  /* Group separator ("--") between disjoint hunks */
} rigel_event_kind_t;

/* Event payload passed to rigel_callback_t */
typedef struct {
    rigel_event_kind_t kind;
    size_t line_number;        /* 1-based line number (0 if RIGEL_FLAG_NO_LINE_NUM) */
    size_t byte_offset;        /* 0-based byte offset of line start in input */
    const char *line;          /* Line bytes without trailing '\n' (not NUL-terminated) */
    size_t line_len;           /* Length of line in bytes */
    size_t match_start;        /* First match start within line (0 if context/invert) */
    size_t match_end;          /* First match end within line (0 if context/invert) */
    const rigel_span_t *spans; /* All spans on this line (NULL if context/invert) */
    size_t span_count;         /* Number of entries in spans */
} rigel_event_t;

/* Search execution options */
typedef struct {
    uint32_t flags;        /* Search-time flags (merged with matcher flags) */
    size_t before_context; /* Lines of leading context (-B) */
    size_t after_context;  /* Lines of trailing context (-A) */
    size_t max_matches;    /* Stop after N matching lines (0 = unlimited, -m) */
} rigel_opts_t;

/* Cumulative search statistics */
typedef struct {
    size_t lines_matched;
    size_t lines_scanned;
    size_t bytes_scanned;
    size_t total_spans;
} rigel_stats_t;

/* Opaque compiled matcher (immutable and thread-safe after compilation) */
typedef struct rigel_matcher rigel_matcher_t;

/* Opaque streaming search state (for pipes, stdin, chunked feeds) */
typedef struct rigel_stream rigel_stream_t;

/* Callback invoked for each match/context/separator event.
 * Return 0 to continue searching, or non-zero to stop early (RIGEL_ERR_STOPPED).
 */
typedef int (*rigel_callback_t)(const rigel_event_t *ev, void *userdata);

/* Metadata and helpers */
RIGEL_API const char *rigel_version(void);
RIGEL_API const char *rigel_strerror(rigel_status_t status);
RIGEL_API rigel_opts_t rigel_opts_default(void);

/* Compile one or more patterns into a reusable matcher.
 * Returns NULL on error and writes the error code to out_err (if non-NULL).
 */
RIGEL_API rigel_matcher_t *rigel_compile(
    const char *pattern,
    size_t pattern_len,
    uint32_t flags,
    rigel_status_t *out_err
);

RIGEL_API rigel_matcher_t *rigel_compile_cstr(
    const char *pattern,
    uint32_t flags,
    rigel_status_t *out_err
);

RIGEL_API rigel_matcher_t *rigel_compile_multi(
    const char *const *patterns,
    const size_t *lens,
    size_t count,
    uint32_t flags,
    rigel_status_t *out_err
);

RIGEL_API void rigel_matcher_free(rigel_matcher_t *matcher);

/* Direct single-line / buffer span matching (zero-allocation fast path).
 * Ideal when embedding Rigel as a standalone matcher in C/C++/FFI programs.
 */
RIGEL_API bool rigel_find_first(
    const rigel_matcher_t *matcher,
    const char *data,
    size_t len,
    rigel_span_t *out_span
);

RIGEL_API size_t rigel_find_all(
    const rigel_matcher_t *matcher,
    const char *data,
    size_t len,
    rigel_span_t *out_spans,
    size_t max_spans
);

/* Zero-copy search over a contiguous memory buffer (e.g. mmap or string).
 * opts, cb, and out_stats may each be NULL.
 */
RIGEL_API rigel_status_t rigel_search_buf(
    const rigel_matcher_t *matcher,
    const char *buf,
    size_t len,
    const rigel_opts_t *opts,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
);

/* Chunked streaming search (for stdin, pipes, sockets, or large streams). */
RIGEL_API rigel_stream_t *rigel_stream_new(
    const rigel_matcher_t *matcher,
    const rigel_opts_t *opts,
    rigel_callback_t cb,
    void *userdata
);

RIGEL_API rigel_status_t rigel_stream_feed(
    rigel_stream_t *stream,
    const char *chunk,
    size_t len
);

RIGEL_API rigel_status_t rigel_stream_finish(
    rigel_stream_t *stream,
    rigel_stats_t *out_stats
);

RIGEL_API void rigel_stream_free(rigel_stream_t *stream);

#ifdef __cplusplus
}
#endif

#endif /* RIGEL_H */
