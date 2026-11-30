/*
 * rigel_fs.h - Portable filesystem, mmap reader, glob, and directory walker.
 *
 * Optional layer built on top of rigel.h. If you only need in-memory or
 * streaming pattern matching without OS dependencies, use rigel.h alone.
 */

#ifndef RIGEL_FS_H
#define RIGEL_FS_H

#include "rigel.h"
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* How to handle files detected as binary (containing NUL bytes) */
typedef enum {
    RIGEL_BINARY_SKIP = 0,  /* Skip binary files silently (-I) */
    RIGEL_BINARY_MATCH = 1, /* Detect whether binary file matches (default) */
    RIGEL_BINARY_TEXT = 2   /* Treat binary files as plain text (-a) */
} rigel_binary_mode_t;

/* Options for recursive directory traversal */
typedef struct {
    bool recursive;                  /* Descend into subdirectories (-r/-R) */
    bool follow_symlinks;            /* Follow symbolic links (-R) */
    bool include_hidden;             /* Include dotfiles / dotdirs (--hidden) */
    bool skip_vcs;                   /* Skip .git, .hg, .svn when hidden enabled */
    size_t max_depth;                /* 0 = unlimited */
    const char *const *include_globs;/* Only visit files matching any glob */
    size_t include_glob_count;
    const char *const *exclude_globs;/* Skip files/dirs matching any glob */
    size_t exclude_glob_count;
} rigel_walk_opts_t;

/* Callback invoked for each regular file discovered by rigel_walk.
 * Return 0 to continue traversal, non-zero to stop early.
 */
typedef int (*rigel_walk_cb_t)(const char *path, void *userdata);

/* Callback invoked on non-fatal filesystem errors (permission denied, etc.). */
typedef void (*rigel_walk_err_cb_t)(const char *path, const char *reason, void *userdata);

RIGEL_API rigel_walk_opts_t rigel_walk_opts_default(void);

/* Fast NUL-byte heuristic on up to the first 8192 bytes */
RIGEL_API bool rigel_is_binary(const char *data, size_t len);

/* Portable wildcard matcher supporting '*', '?', and '[a-z]' */
RIGEL_API bool rigel_glob_match(const char *pattern, const char *text);

/* Check whether stdout is attached to an interactive terminal */
RIGEL_API bool rigel_stdout_is_tty(void);

/* Check whether a filesystem path is a directory */
RIGEL_API bool rigel_is_dir(const char *path);

/* Search a file on disk using mmap fast-path with automatic streaming fallback. */
RIGEL_API rigel_status_t rigel_search_file(
    const rigel_matcher_t *matcher,
    const char *path,
    const rigel_opts_t *opts,
    rigel_binary_mode_t binary_mode,
    bool *out_was_binary,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
);

/* Search an open FILE* stream (e.g. stdin) using a reusable 64KB buffer. */
RIGEL_API rigel_status_t rigel_search_fp(
    const rigel_matcher_t *matcher,
    FILE *fp,
    const rigel_opts_t *opts,
    rigel_binary_mode_t binary_mode,
    bool *out_was_binary,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
);

/* Traverse a file or directory tree, invoking cb for each matching file. */
RIGEL_API rigel_status_t rigel_walk(
    const char *root,
    const rigel_walk_opts_t *opts,
    rigel_walk_cb_t cb,
    rigel_walk_err_cb_t err_cb,
    void *userdata
);

#ifdef __cplusplus
}
#endif

#endif /* RIGEL_FS_H */
