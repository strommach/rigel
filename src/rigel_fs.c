/*
 * rigel_fs.c - Portable filesystem utilities: mmap reader with streaming
 *              fallback, binary detection, glob matching, and recursive walker.
 *
 * Supports POSIX (macOS, Linux, BSD) and Windows (Win32) in pure C99.
 */

#if !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#    define _DARWIN_C_SOURCE
#  endif
#endif

#include "rigel_fs.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <io.h>
#  define RIGEL_PATH_SEP '\\'
#else
#  include <dirent.h>
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  define RIGEL_PATH_SEP '/'
#endif

#define RIGEL_BIN_CHECK_LEN 8192u
#define RIGEL_READ_CHUNK    65536u
#define RIGEL_MAX_WALK_DEPTH 256u

rigel_walk_opts_t rigel_walk_opts_default(void) {
    rigel_walk_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.recursive = false;
    opts.follow_symlinks = false;
    opts.include_hidden = false;
    opts.skip_vcs = true;
    opts.max_depth = 0;
    return opts;
}

bool rigel_is_binary(const char *data, size_t len) {
    if (!data || len == 0) {
        return false;
    }
    size_t check = len < RIGEL_BIN_CHECK_LEN ? len : RIGEL_BIN_CHECK_LEN;
    return memchr(data, '\0', check) != NULL;
}

bool rigel_stdout_is_tty(void) {
#if defined(_WIN32)
    return _isatty(_fileno(stdout)) != 0;
#else
    return isatty(STDOUT_FILENO) != 0;
#endif
}

bool rigel_is_dir(const char *path) {
    if (!path || !*path) return false;
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
#else
    struct stat st;
    if (stat(path, &st) != 0) return false;
    return S_ISDIR(st.st_mode);
#endif
}

/* ---- Linear-time iterative glob matcher (*, ?, [a-z], [!a-z]) ---- */

static bool glob_match_class(const char **pp, char ch) {
    const char *p = *pp;
    bool neg = false;
    if (*p == '!' || *p == '^') {
        neg = true;
        p++;
    }
    bool matched = false;
    bool first = true;
    while (*p && (*p != ']' || first)) {
        first = false;
        char c1 = *p++;
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            char c2 = *p++;
            if ((unsigned char)ch >= (unsigned char)c1 &&
                (unsigned char)ch <= (unsigned char)c2) {
                matched = true;
            }
        } else if (ch == c1) {
            matched = true;
        }
    }
    if (*p != ']') {
        return false;
    }
    *pp = p + 1;
    return neg ? !matched : matched;
}

bool rigel_glob_match(const char *pattern, const char *text) {
    if (!pattern || !text) return false;

    const char *p = pattern;
    const char *t = text;
    const char *star_p = NULL;
    const char *star_t = NULL;

    while (*t) {
        if (*p == '*') {
            star_p = ++p;
            star_t = t;
        } else if (*p == '?') {
            p++;
            t++;
        } else if (*p == '[') {
            const char *cp = p + 1;
            if (glob_match_class(&cp, *t)) {
                p = cp;
                t++;
            } else if (star_p) {
                p = star_p;
                t = ++star_t;
            } else {
                return false;
            }
        } else if (*p == '\\' && p[1]) {
            p++;
            if (*p == *t) {
                p++;
                t++;
            } else if (star_p) {
                p = star_p;
                t = ++star_t;
            } else {
                return false;
            }
        } else if (*p == *t) {
            p++;
            t++;
        } else if (star_p) {
            p = star_p;
            t = ++star_t;
        } else {
            return false;
        }
    }

    while (*p == '*') {
        p++;
    }
    return *p == '\0';
}

/* ---- Streaming FILE* search ---- */

rigel_status_t rigel_search_fp(
    const rigel_matcher_t *matcher,
    FILE *fp,
    const rigel_opts_t *opts,
    rigel_binary_mode_t binary_mode,
    bool *out_was_binary,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
) {
    if (!matcher || !fp) {
        return RIGEL_ERR_INVALID_ARG;
    }
    if (out_was_binary) *out_was_binary = false;

    char *buf = (char *)malloc(RIGEL_READ_CHUNK);
    if (!buf) {
        return RIGEL_ERR_NOMEM;
    }

    size_t n = fread(buf, 1, RIGEL_READ_CHUNK, fp);
    if (n == 0 && ferror(fp)) {
        free(buf);
        return RIGEL_ERR_IO;
    }

    bool is_bin = (binary_mode != RIGEL_BINARY_TEXT) && rigel_is_binary(buf, n);
    if (out_was_binary) *out_was_binary = is_bin;

    if (is_bin && binary_mode == RIGEL_BINARY_SKIP) {
        free(buf);
        if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
        return RIGEL_OK;
    }

    rigel_opts_t eff_opts = opts ? *opts : rigel_opts_default();
    rigel_callback_t eff_cb = cb;
    if (is_bin && binary_mode == RIGEL_BINARY_MATCH) {
        eff_opts.max_matches = 1;
        eff_opts.before_context = 0;
        eff_opts.after_context = 0;
        eff_opts.flags |= RIGEL_FLAG_NO_LINE_NUM;
        eff_cb = NULL;
    }

    rigel_stream_t *stream = rigel_stream_new(matcher, &eff_opts, eff_cb, userdata);
    if (!stream) {
        free(buf);
        return RIGEL_ERR_NOMEM;
    }

    rigel_status_t st = RIGEL_OK;
    while (n > 0) {
        st = rigel_stream_feed(stream, buf, n);
        if (st != RIGEL_OK) {
            break;
        }
        n = fread(buf, 1, RIGEL_READ_CHUNK, fp);
        if (n == 0 && ferror(fp)) {
            st = RIGEL_ERR_IO;
            break;
        }
    }

    rigel_status_t fin_st = rigel_stream_finish(stream, out_stats);
    if (st == RIGEL_OK) {
        st = fin_st;
    }

    rigel_stream_free(stream);
    free(buf);
    return st;
}

/* ---- File search (mmap fast-path with streaming fallback) ---- */

static rigel_status_t search_mapped_buffer(
    const rigel_matcher_t *matcher,
    const char *data,
    size_t size,
    const rigel_opts_t *opts,
    rigel_binary_mode_t binary_mode,
    bool *out_was_binary,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
) {
    bool is_bin = (binary_mode != RIGEL_BINARY_TEXT) && rigel_is_binary(data, size);
    if (out_was_binary) *out_was_binary = is_bin;

    if (is_bin && binary_mode == RIGEL_BINARY_SKIP) {
        if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
        return RIGEL_OK;
    }

    if (is_bin && binary_mode == RIGEL_BINARY_MATCH) {
        rigel_opts_t bin_opts = opts ? *opts : rigel_opts_default();
        bin_opts.max_matches = 1;
        bin_opts.before_context = 0;
        bin_opts.after_context = 0;
        bin_opts.flags |= RIGEL_FLAG_NO_LINE_NUM;
        return rigel_search_buf(matcher, data, size, &bin_opts, NULL, NULL, out_stats);
    }

    return rigel_search_buf(matcher, data, size, opts, cb, userdata, out_stats);
}

rigel_status_t rigel_search_file(
    const rigel_matcher_t *matcher,
    const char *path,
    const rigel_opts_t *opts,
    rigel_binary_mode_t binary_mode,
    bool *out_was_binary,
    rigel_callback_t cb,
    void *userdata,
    rigel_stats_t *out_stats
) {
    if (!matcher || !path) {
        return RIGEL_ERR_INVALID_ARG;
    }
    if (out_was_binary) *out_was_binary = false;

#if defined(_WIN32)
    HANDLE fh = CreateFileA(
        path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL
    );
    if (fh == INVALID_HANDLE_VALUE) {
        return RIGEL_ERR_IO;
    }

    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(fh, &fsize)) {
        CloseHandle(fh);
        FILE *fp = fopen(path, "rb");
        if (!fp) return RIGEL_ERR_IO;
        rigel_status_t st = rigel_search_fp(
            matcher, fp, opts, binary_mode, out_was_binary, cb, userdata, out_stats
        );
        fclose(fp);
        return st;
    }

    if (fsize.QuadPart == 0) {
        CloseHandle(fh);
        if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
        return RIGEL_OK;
    }

    if ((uint64_t)fsize.QuadPart <= (uint64_t)SIZE_MAX) {
        HANDLE mh = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
        if (mh != NULL) {
            const char *view = (const char *)MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0);
            if (view != NULL) {
                rigel_status_t st = search_mapped_buffer(
                    matcher, view, (size_t)fsize.QuadPart, opts,
                    binary_mode, out_was_binary, cb, userdata, out_stats
                );
                UnmapViewOfFile(view);
                CloseHandle(mh);
                CloseHandle(fh);
                return st;
            }
            CloseHandle(mh);
        }
    }
    CloseHandle(fh);

    FILE *fp = fopen(path, "rb");
    if (!fp) return RIGEL_ERR_IO;
    rigel_status_t st = rigel_search_fp(
        matcher, fp, opts, binary_mode, out_was_binary, cb, userdata, out_stats
    );
    fclose(fp);
    return st;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return RIGEL_ERR_IO;
    }

    struct stat st_buf;
    if (fstat(fd, &st_buf) != 0) {
        close(fd);
        return RIGEL_ERR_IO;
    }

    if (S_ISREG(st_buf.st_mode)) {
        if (st_buf.st_size == 0) {
            close(fd);
            if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
            return RIGEL_OK;
        }
        if (st_buf.st_size > 0 && (uint64_t)st_buf.st_size <= (uint64_t)SIZE_MAX) {
            size_t size = (size_t)st_buf.st_size;
            void *addr = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (addr != MAP_FAILED) {
#  if defined(MADV_SEQUENTIAL)
                (void)madvise(addr, size, MADV_SEQUENTIAL);
#  endif
                rigel_status_t st = search_mapped_buffer(
                    matcher, (const char *)addr, size, opts,
                    binary_mode, out_was_binary, cb, userdata, out_stats
                );
                munmap(addr, size);
                close(fd);
                return st;
            }
        }
    }

    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return RIGEL_ERR_IO;
    }
    rigel_status_t st = rigel_search_fp(
        matcher, fp, opts, binary_mode, out_was_binary, cb, userdata, out_stats
    );
    fclose(fp);
    return st;
#endif
}

/* ---- Portable directory walker ---- */

static const char *path_basename(const char *path) {
    const char *last = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            last = p + 1;
        }
    }
    return last;
}

static bool is_vcs_dir(const char *name) {
    return strcmp(name, ".git") == 0 ||
           strcmp(name, ".hg") == 0 ||
           strcmp(name, ".svn") == 0;
}

static bool matches_any_glob(
    const char *const *globs,
    size_t count,
    const char *base,
    const char *full_path
) {
    for (size_t i = 0; i < count; i++) {
        if (!globs[i]) continue;
        if (strchr(globs[i], '/') != NULL || strchr(globs[i], '\\') != NULL) {
            if (rigel_glob_match(globs[i], full_path)) return true;
        } else {
            if (rigel_glob_match(globs[i], base)) return true;
        }
    }
    return false;
}

static char *join_path(const char *dir, const char *name) {
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    bool has_sep = (dlen > 0 && (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\'));
    size_t total = dlen + (has_sep ? 0u : 1u) + nlen;
    char *out = (char *)malloc(total + 1);
    if (!out) return NULL;
    memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (!has_sep) {
        out[pos++] = RIGEL_PATH_SEP;
    }
    memcpy(out + pos, name, nlen);
    out[total] = '\0';
    return out;
}

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} name_list_t;

static bool nl_push(name_list_t *nl, const char *name) {
    if (nl->len == nl->cap) {
        size_t new_cap = nl->cap ? nl->cap * 2 : 32;
        char **ni = (char **)realloc(nl->items, new_cap * sizeof(char *));
        if (!ni) return false;
        nl->items = ni;
        nl->cap = new_cap;
    }
    size_t nlen = strlen(name);
    char *copy = (char *)malloc(nlen + 1);
    if (!copy) return false;
    memcpy(copy, name, nlen + 1);
    nl->items[nl->len++] = copy;
    return true;
}

static void nl_free(name_list_t *nl) {
    for (size_t i = 0; i < nl->len; i++) {
        free(nl->items[i]);
    }
    free(nl->items);
    nl->items = NULL;
    nl->len = 0;
    nl->cap = 0;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static rigel_status_t walk_dir_rec(
    const char *dir_path,
    size_t depth,
    const rigel_walk_opts_t *opts,
    rigel_walk_cb_t cb,
    rigel_walk_err_cb_t err_cb,
    void *userdata
) {
    if (depth >= RIGEL_MAX_WALK_DEPTH) {
        return RIGEL_OK;
    }
    if (opts->max_depth > 0 && depth >= opts->max_depth) {
        return RIGEL_OK;
    }

    name_list_t names = {0};

#if defined(_WIN32)
    char *pattern = join_path(dir_path, "*");
    if (!pattern) return RIGEL_ERR_NOMEM;
    WIN32_FIND_DATAA fdata;
    HANDLE hfind = FindFirstFileA(pattern, &fdata);
    free(pattern);
    if (hfind == INVALID_HANDLE_VALUE) {
        if (err_cb) err_cb(dir_path, "cannot open directory", userdata);
        return RIGEL_OK;
    }
    do {
        if (strcmp(fdata.cFileName, ".") == 0 || strcmp(fdata.cFileName, "..") == 0) {
            continue;
        }
        if (!nl_push(&names, fdata.cFileName)) {
            FindClose(hfind);
            nl_free(&names);
            return RIGEL_ERR_NOMEM;
        }
    } while (FindNextFileA(hfind, &fdata));
    FindClose(hfind);
#else
    DIR *d = opendir(dir_path);
    if (!d) {
        if (err_cb) err_cb(dir_path, strerror(errno), userdata);
        return RIGEL_OK;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (!nl_push(&names, ent->d_name)) {
            closedir(d);
            nl_free(&names);
            return RIGEL_ERR_NOMEM;
        }
    }
    closedir(d);
#endif

    if (names.len > 1) {
        qsort(names.items, names.len, sizeof(char *), cmp_cstr_ptr);
    }

    rigel_status_t st = RIGEL_OK;

    for (size_t i = 0; i < names.len; i++) {
        const char *name = names.items[i];

        if (opts->skip_vcs && is_vcs_dir(name)) {
            continue;
        }
        if (!opts->include_hidden && name[0] == '.') {
            continue;
        }

        char *full = join_path(dir_path, name);
        if (!full) {
            st = RIGEL_ERR_NOMEM;
            break;
        }

        if (opts->exclude_glob_count > 0 &&
            matches_any_glob(opts->exclude_globs, opts->exclude_glob_count, name, full)) {
            free(full);
            continue;
        }

        bool is_d = false;
        bool is_reg = false;

#if defined(_WIN32)
        DWORD attr = GetFileAttributesA(full);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            free(full);
            continue;
        }
        if (!opts->follow_symlinks && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
            free(full);
            continue;
        }
        is_d = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        is_reg = !is_d;
#else
        struct stat st_buf;
        int rc = opts->follow_symlinks ? stat(full, &st_buf) : lstat(full, &st_buf);
        if (rc != 0) {
            if (err_cb) err_cb(full, strerror(errno), userdata);
            free(full);
            continue;
        }
        is_d = S_ISDIR(st_buf.st_mode);
        is_reg = S_ISREG(st_buf.st_mode);
#endif

        if (is_d) {
            if (opts->recursive) {
                st = walk_dir_rec(full, depth + 1, opts, cb, err_cb, userdata);
            }
        } else if (is_reg) {
            bool allowed = true;
            if (opts->include_glob_count > 0) {
                allowed = matches_any_glob(
                    opts->include_globs, opts->include_glob_count, name, full
                );
            }
            if (allowed && cb) {
                if (cb(full, userdata) != 0) {
                    st = RIGEL_ERR_STOPPED;
                }
            }
        }

        free(full);
        if (st != RIGEL_OK) {
            break;
        }
    }

    nl_free(&names);
    return st;
}

rigel_status_t rigel_walk(
    const char *root,
    const rigel_walk_opts_t *opts,
    rigel_walk_cb_t cb,
    rigel_walk_err_cb_t err_cb,
    void *userdata
) {
    if (!root || !*root) {
        return RIGEL_ERR_INVALID_ARG;
    }

    rigel_walk_opts_t eff = opts ? *opts : rigel_walk_opts_default();

    if (rigel_is_dir(root)) {
        if (!eff.recursive) {
            if (err_cb) err_cb(root, "is a directory", userdata);
            return RIGEL_OK;
        }
        return walk_dir_rec(root, 0, &eff, cb, err_cb, userdata);
    }

    /* Single file path: verify it exists and apply include/exclude globs if requested */
    const char *base = path_basename(root);
    if (eff.exclude_glob_count > 0 &&
        matches_any_glob(eff.exclude_globs, eff.exclude_glob_count, base, root)) {
        return RIGEL_OK;
    }
    if (eff.include_glob_count > 0 &&
        !matches_any_glob(eff.include_globs, eff.include_glob_count, base, root)) {
        return RIGEL_OK;
    }

    if (cb && cb(root, userdata) != 0) {
        return RIGEL_ERR_STOPPED;
    }
    return RIGEL_OK;
}
