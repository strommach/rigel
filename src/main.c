/*
 * main.c - Thin, portable, high-speed CLI wrapper ("rig") for librigel.
 *
 * Designed to be clean and easy to fork, customize, or embed.
 */

#include "rigel.h"
#include "rigel_fs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  include <io.h>
static bool stdin_is_tty(void) { return _isatty(_fileno(stdin)) != 0; }
#else
#  include <unistd.h>
static bool stdin_is_tty(void) { return isatty(STDIN_FILENO) != 0; }
#endif

/* ANSI color codes */
#define CLR_RESET   "\033[0m"
#define CLR_PATH    "\033[35m"   /* Magenta */
#define CLR_LINENO  "\033[32m"   /* Green */
#define CLR_OFFSET  "\033[36m"   /* Cyan */
#define CLR_MATCH   "\033[1;31m" /* Bold Red */
#define CLR_SEP     "\033[36m"   /* Cyan */

typedef enum {
    COLOR_AUTO = 0,
    COLOR_ALWAYS = 1,
    COLOR_NEVER = 2
} color_mode_t;

typedef struct {
    const char **items;
    size_t len;
    size_t cap;
} cstr_vec_t;

static bool vec_push(cstr_vec_t *v, const char *s) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 16;
        const char **ni = (const char **)realloc(v->items, ncap * sizeof(const char *));
        if (!ni) return false;
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = s;
    return true;
}

typedef struct {
    cstr_vec_t patterns;
    cstr_vec_t paths;
    cstr_vec_t inc_globs;
    cstr_vec_t exc_globs;

    uint32_t compile_flags;
    rigel_opts_t search_opts;
    rigel_walk_opts_t walk_opts;
    rigel_binary_mode_t binary_mode;

    color_mode_t color_mode;
    bool use_color;
    bool show_line_num;
    bool show_byte_off;
    bool count_only;
    bool files_with_match;
    bool files_without_match;
    bool only_matching;
    bool quiet;
    bool no_messages;
    bool show_stats;
    int filename_mode; /* 0 = auto, 1 = always (-H), -1 = never (-h) */
    bool show_filename;
} cli_cfg_t;

typedef struct {
    const cli_cfg_t *cfg;
    const rigel_matcher_t *matcher;
    const char *current_path;
    bool any_match_global;
    bool any_unmatched_file;
    bool any_error;
    bool printed_any_output;
    size_t files_searched;
    size_t total_matches;
    size_t total_bytes;
} cli_state_t;

static void print_usage(FILE *out) {
    fprintf(out,
        "Usage: rig [OPTIONS] PATTERN [PATH...]\n"
        "       rig [OPTIONS] -e PATTERN... [PATH...]\n"
        "\n"
        "Rigel (rig) %s - Zero-dependency portable C99 grep utility\n"
        "\n"
        "Pattern options:\n"
        "  -e, --regexp PATTERN       Search for PATTERN (repeatable)\n"
        "  -F, --fixed-strings        Treat pattern as literal string\n"
        "  -i, --ignore-case          Case-insensitive search\n"
        "  -S, --smart-case           Case-insensitive unless pattern has uppercase\n"
        "  -w, --word-regexp          Match whole words only\n"
        "  -x, --line-regexp          Match whole lines only\n"
        "  -v, --invert-match         Select non-matching lines\n"
        "\n"
        "Output options:\n"
        "  -n, --line-number          Print 1-based line numbers\n"
        "  -b, --byte-offset          Print 0-based byte offsets\n"
        "  -c, --count                Print only count of matching lines per file\n"
        "  -l, --files-with-matches   Print only paths with matches\n"
        "  -L, --files-without-match  Print only paths without matches\n"
        "  -o, --only-matching        Print only matched parts of lines\n"
        "  -q, --quiet                Suppress output; exit 0 on first match\n"
        "  -H, --with-filename        Always print filename prefix\n"
        "  -h, --no-filename          Never print filename prefix\n"
        "  -m, --max-count NUM        Stop after NUM matching lines per file\n"
        "  -A, --after-context NUM    Print NUM lines after each match\n"
        "  -B, --before-context NUM   Print NUM lines before each match\n"
        "  -C, --context NUM          Print NUM lines before and after each match\n"
        "      --color[=WHEN]         Colorize output: auto, always, never\n"
        "      --stats                Print search statistics to stderr\n"
        "\n"
        "File & directory options:\n"
        "  -r, --recursive            Recursively search directories\n"
        "  -R, --dereference-recursive Recursively search and follow symlinks\n"
        "  -g, --glob GLOB            Include glob (prefix '!' to exclude)\n"
        "      --hidden               Include hidden dotfiles and dotdirs\n"
        "      --max-depth NUM        Maximum directory recursion depth\n"
        "  -a, --text                 Treat binary files as text\n"
        "  -I                         Skip binary files silently\n"
        "  -s, --no-messages          Suppress unreadable file error messages\n"
        "\n"
        "General:\n"
        "  -V, --version              Print version and exit\n"
        "      --help                 Print this help message and exit\n",
        rigel_version()
    );
}

static bool parse_size(const char *s, size_t *out) {
    if (!s || !*s || *s == '-') return false;
    errno = 0;
    char *end = NULL;
    unsigned long long val = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    *out = (size_t)val;
    return true;
}

static void print_prefix(
    const cli_cfg_t *cfg,
    const char *path,
    size_t line_num,
    size_t byte_off,
    char sep
) {
    if (cfg->show_filename && path) {
        if (cfg->use_color) fputs(CLR_PATH, stdout);
        fputs(path, stdout);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
        if (cfg->use_color) fputs(CLR_SEP, stdout);
        putchar(sep);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
    }
    if (cfg->show_line_num) {
        if (cfg->use_color) fputs(CLR_LINENO, stdout);
        printf("%zu", line_num);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
        if (cfg->use_color) fputs(CLR_SEP, stdout);
        putchar(sep);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
    }
    if (cfg->show_byte_off) {
        if (cfg->use_color) fputs(CLR_OFFSET, stdout);
        printf("%zu", byte_off);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
        if (cfg->use_color) fputs(CLR_SEP, stdout);
        putchar(sep);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
    }
}

static void print_highlighted_line(
    const char *line,
    size_t line_len,
    const rigel_span_t *spans,
    size_t span_count,
    bool use_color
) {
    if (!use_color || !spans || span_count == 0) {
        if (line_len > 0) fwrite(line, 1, line_len, stdout);
        putchar('\n');
        return;
    }

    size_t cursor = 0;
    for (size_t i = 0; i < span_count; i++) {
        size_t s = spans[i].start;
        size_t e = spans[i].end;
        if (s > line_len) s = line_len;
        if (e > line_len) e = line_len;
        if (s < cursor) continue;

        if (s > cursor) {
            fwrite(line + cursor, 1, s - cursor, stdout);
        }
        if (e > s) {
            fputs(CLR_MATCH, stdout);
            fwrite(line + s, 1, e - s, stdout);
            fputs(CLR_RESET, stdout);
        }
        cursor = e;
    }
    if (cursor < line_len) {
        fwrite(line + cursor, 1, line_len - cursor, stdout);
    }
    putchar('\n');
}

static int on_search_event(const rigel_event_t *ev, void *userdata) {
    cli_state_t *st = (cli_state_t *)userdata;
    const cli_cfg_t *cfg = st->cfg;

    if (cfg->quiet || cfg->files_with_match || cfg->files_without_match || cfg->count_only) {
        if (ev->kind == RIGEL_EVENT_MATCH) {
            st->any_match_global = true;
            if (cfg->quiet || cfg->files_with_match || cfg->files_without_match) {
                return 1; /* Stop searching this file immediately */
            }
        }
        return 0;
    }

    if (ev->kind == RIGEL_EVENT_SEPARATOR) {
        if (cfg->use_color) fputs(CLR_SEP, stdout);
        fputs("--", stdout);
        if (cfg->use_color) fputs(CLR_RESET, stdout);
        putchar('\n');
        st->printed_any_output = true;
        return 0;
    }

    if (ev->kind == RIGEL_EVENT_CONTEXT) {
        print_prefix(cfg, st->current_path, ev->line_number, ev->byte_offset, '-');
        if (ev->line_len > 0) fwrite(ev->line, 1, ev->line_len, stdout);
        putchar('\n');
        st->printed_any_output = true;
        return 0;
    }

    /* RIGEL_EVENT_MATCH */
    st->any_match_global = true;

    if (cfg->only_matching) {
        if (ev->spans && ev->span_count > 0) {
            for (size_t i = 0; i < ev->span_count; i++) {
                size_t s = ev->spans[i].start;
                size_t e = ev->spans[i].end;
                if (e <= s) continue; /* POSIX grep -o skips empty matches */
                print_prefix(cfg, st->current_path, ev->line_number, ev->byte_offset + s, ':');
                if (cfg->use_color) fputs(CLR_MATCH, stdout);
                fwrite(ev->line + s, 1, e - s, stdout);
                if (cfg->use_color) fputs(CLR_RESET, stdout);
                putchar('\n');
                st->printed_any_output = true;
            }
        }
        return 0;
    }

    print_prefix(cfg, st->current_path, ev->line_number, ev->byte_offset, ':');
    print_highlighted_line(ev->line, ev->line_len, ev->spans, ev->span_count, cfg->use_color);
    st->printed_any_output = true;
    return 0;
}

static int process_one_file(const char *path, void *userdata) {
    cli_state_t *st = (cli_state_t *)userdata;
    const cli_cfg_t *cfg = st->cfg;

    st->current_path = path;
    st->files_searched++;

    rigel_opts_t opts = cfg->search_opts;
    if (cfg->quiet || cfg->files_with_match || cfg->files_without_match) {
        opts.max_matches = 1;
        opts.before_context = 0;
        opts.after_context = 0;
    }

    bool was_binary = false;
    rigel_stats_t fstats;
    memset(&fstats, 0, sizeof(fstats));

    rigel_status_t rc;
    if (strcmp(path, "-") == 0) {
        st->current_path = "(standard input)";
        rc = rigel_search_fp(
            st->matcher, stdin, &opts, cfg->binary_mode,
            &was_binary, on_search_event, st, &fstats
        );
    } else {
        rc = rigel_search_file(
            st->matcher, path, &opts, cfg->binary_mode,
            &was_binary, on_search_event, st, &fstats
        );
    }

    if (rc != RIGEL_OK && rc != RIGEL_ERR_STOPPED) {
        st->any_error = true;
        if (!cfg->no_messages && !cfg->quiet) {
            fprintf(stderr, "rig: %s: %s\n", path, strerror(errno ? errno : EIO));
        }
        return 0;
    }

    st->total_matches += fstats.lines_matched;
    st->total_bytes += fstats.bytes_scanned;

    bool file_matched = fstats.lines_matched > 0;
    if (file_matched) {
        st->any_match_global = true;
    }

    if (cfg->quiet) {
        return file_matched ? 1 : 0;
    }

    if (cfg->files_with_match) {
        if (file_matched) {
            if (cfg->use_color) fputs(CLR_PATH, stdout);
            fputs(st->current_path, stdout);
            if (cfg->use_color) fputs(CLR_RESET, stdout);
            putchar('\n');
        }
        return 0;
    }

    if (cfg->files_without_match) {
        if (!file_matched) {
            st->any_unmatched_file = true;
            if (cfg->use_color) fputs(CLR_PATH, stdout);
            fputs(st->current_path, stdout);
            if (cfg->use_color) fputs(CLR_RESET, stdout);
            putchar('\n');
        }
        return 0;
    }

    if (cfg->count_only) {
        if (cfg->show_filename) {
            if (cfg->use_color) fputs(CLR_PATH, stdout);
            fputs(st->current_path, stdout);
            if (cfg->use_color) fputs(CLR_RESET, stdout);
            putchar(':');
        }
        printf("%zu\n", fstats.lines_matched);
        return 0;
    }

    if (was_binary && cfg->binary_mode == RIGEL_BINARY_MATCH && file_matched) {
        fprintf(stdout, "Binary file %s matches\n", st->current_path);
    }

    return 0;
}

static void on_walk_error(const char *path, const char *reason, void *userdata) {
    cli_state_t *st = (cli_state_t *)userdata;
    st->any_error = true;
    if (!st->cfg->no_messages && !st->cfg->quiet) {
        fprintf(stderr, "rig: %s: %s\n", path, reason);
    }
}

static int parse_args(int argc, char **argv, cli_cfg_t *cfg) {
    bool end_of_opts = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (end_of_opts || arg[0] != '-' || arg[1] == '\0') {
            if (cfg->patterns.len == 0) {
                if (!vec_push(&cfg->patterns, arg)) return 2;
            } else {
                if (!vec_push(&cfg->paths, arg)) return 2;
            }
            continue;
        }

        if (strcmp(arg, "--") == 0) {
            end_of_opts = true;
            continue;
        }

        /* Long options */
        if (arg[0] == '-' && arg[1] == '-') {
            if (strcmp(arg, "--help") == 0) {
                print_usage(stdout);
                return -1;
            } else if (strcmp(arg, "--version") == 0) {
                printf("rigel (rig) %s\n", rigel_version());
                return -1;
            } else if (strcmp(arg, "--fixed-strings") == 0) {
                cfg->compile_flags |= RIGEL_FLAG_FIXED;
            } else if (strcmp(arg, "--ignore-case") == 0) {
                cfg->compile_flags |= RIGEL_FLAG_ICASE;
            } else if (strcmp(arg, "--smart-case") == 0) {
                cfg->compile_flags |= RIGEL_FLAG_SMART_CASE;
            } else if (strcmp(arg, "--word-regexp") == 0) {
                cfg->compile_flags |= RIGEL_FLAG_WORD;
            } else if (strcmp(arg, "--line-regexp") == 0) {
                cfg->compile_flags |= RIGEL_FLAG_LINE;
            } else if (strcmp(arg, "--invert-match") == 0) {
                cfg->search_opts.flags |= RIGEL_FLAG_INVERT;
            } else if (strcmp(arg, "--line-number") == 0) {
                cfg->show_line_num = true;
            } else if (strcmp(arg, "--byte-offset") == 0) {
                cfg->show_byte_off = true;
            } else if (strcmp(arg, "--count") == 0) {
                cfg->count_only = true;
            } else if (strcmp(arg, "--files-with-matches") == 0) {
                cfg->files_with_match = true;
            } else if (strcmp(arg, "--files-without-match") == 0) {
                cfg->files_without_match = true;
            } else if (strcmp(arg, "--only-matching") == 0) {
                cfg->only_matching = true;
            } else if (strcmp(arg, "--quiet") == 0 || strcmp(arg, "--silent") == 0) {
                cfg->quiet = true;
            } else if (strcmp(arg, "--with-filename") == 0) {
                cfg->filename_mode = 1;
            } else if (strcmp(arg, "--no-filename") == 0) {
                cfg->filename_mode = -1;
            } else if (strcmp(arg, "--recursive") == 0) {
                cfg->walk_opts.recursive = true;
            } else if (strcmp(arg, "--dereference-recursive") == 0) {
                cfg->walk_opts.recursive = true;
                cfg->walk_opts.follow_symlinks = true;
            } else if (strcmp(arg, "--hidden") == 0) {
                cfg->walk_opts.include_hidden = true;
            } else if (strcmp(arg, "--text") == 0) {
                cfg->binary_mode = RIGEL_BINARY_TEXT;
            } else if (strcmp(arg, "--no-messages") == 0) {
                cfg->no_messages = true;
            } else if (strcmp(arg, "--stats") == 0) {
                cfg->show_stats = true;
            } else if (strcmp(arg, "--color") == 0) {
                cfg->color_mode = COLOR_ALWAYS;
            } else if (strncmp(arg, "--color=", 8) == 0) {
                const char *val = arg + 8;
                if (strcmp(val, "always") == 0) cfg->color_mode = COLOR_ALWAYS;
                else if (strcmp(val, "never") == 0) cfg->color_mode = COLOR_NEVER;
                else if (strcmp(val, "auto") == 0) cfg->color_mode = COLOR_AUTO;
                else {
                    fprintf(stderr, "rig: invalid --color value: %s\n", val);
                    return 2;
                }
            } else if (strcmp(arg, "--regexp") == 0 || strncmp(arg, "--regexp=", 9) == 0) {
                const char *val = (arg[8] == '=') ? (arg + 9) : (++i < argc ? argv[i] : NULL);
                if (!val) {
                    fprintf(stderr, "rig: --regexp requires an argument\n");
                    return 2;
                }
                if (!vec_push(&cfg->patterns, val)) return 2;
            } else if (strcmp(arg, "--glob") == 0 || strncmp(arg, "--glob=", 7) == 0) {
                const char *val = (arg[6] == '=') ? (arg + 7) : (++i < argc ? argv[i] : NULL);
                if (!val) {
                    fprintf(stderr, "rig: --glob requires an argument\n");
                    return 2;
                }
                if (val[0] == '!') {
                    if (!vec_push(&cfg->exc_globs, val + 1)) return 2;
                } else {
                    if (!vec_push(&cfg->inc_globs, val)) return 2;
                }
            } else if (strcmp(arg, "--max-count") == 0 || strncmp(arg, "--max-count=", 12) == 0) {
                const char *val = (arg[11] == '=') ? (arg + 12) : (++i < argc ? argv[i] : NULL);
                if (!parse_size(val, &cfg->search_opts.max_matches)) {
                    fprintf(stderr, "rig: invalid --max-count value\n");
                    return 2;
                }
            } else if (strcmp(arg, "--after-context") == 0 || strncmp(arg, "--after-context=", 16) == 0) {
                const char *val = (arg[15] == '=') ? (arg + 16) : (++i < argc ? argv[i] : NULL);
                if (!parse_size(val, &cfg->search_opts.after_context)) {
                    fprintf(stderr, "rig: invalid --after-context value\n");
                    return 2;
                }
            } else if (strcmp(arg, "--before-context") == 0 || strncmp(arg, "--before-context=", 17) == 0) {
                const char *val = (arg[16] == '=') ? (arg + 17) : (++i < argc ? argv[i] : NULL);
                if (!parse_size(val, &cfg->search_opts.before_context)) {
                    fprintf(stderr, "rig: invalid --before-context value\n");
                    return 2;
                }
            } else if (strcmp(arg, "--context") == 0 || strncmp(arg, "--context=", 10) == 0) {
                const char *val = (arg[9] == '=') ? (arg + 10) : (++i < argc ? argv[i] : NULL);
                size_t n = 0;
                if (!parse_size(val, &n)) {
                    fprintf(stderr, "rig: invalid --context value\n");
                    return 2;
                }
                cfg->search_opts.before_context = n;
                cfg->search_opts.after_context = n;
            } else if (strcmp(arg, "--max-depth") == 0 || strncmp(arg, "--max-depth=", 12) == 0) {
                const char *val = (arg[11] == '=') ? (arg + 12) : (++i < argc ? argv[i] : NULL);
                if (!parse_size(val, &cfg->walk_opts.max_depth)) {
                    fprintf(stderr, "rig: invalid --max-depth value\n");
                    return 2;
                }
            } else {
                fprintf(stderr, "rig: unknown option: %s\n", arg);
                return 2;
            }
            continue;
        }

        /* Short options (support bundling like -rni, -C2, -ePAT) */
        for (size_t j = 1; arg[j] != '\0'; j++) {
            char opt = arg[j];
            switch (opt) {
                case 'F': cfg->compile_flags |= RIGEL_FLAG_FIXED; break;
                case 'i': cfg->compile_flags |= RIGEL_FLAG_ICASE; break;
                case 'S': cfg->compile_flags |= RIGEL_FLAG_SMART_CASE; break;
                case 'w': cfg->compile_flags |= RIGEL_FLAG_WORD; break;
                case 'x': cfg->compile_flags |= RIGEL_FLAG_LINE; break;
                case 'v': cfg->search_opts.flags |= RIGEL_FLAG_INVERT; break;
                case 'n': cfg->show_line_num = true; break;
                case 'b': cfg->show_byte_off = true; break;
                case 'c': cfg->count_only = true; break;
                case 'l': cfg->files_with_match = true; break;
                case 'L': cfg->files_without_match = true; break;
                case 'o': cfg->only_matching = true; break;
                case 'q': cfg->quiet = true; break;
                case 'H': cfg->filename_mode = 1; break;
                case 'h': cfg->filename_mode = -1; break;
                case 'r': cfg->walk_opts.recursive = true; break;
                case 'R':
                    cfg->walk_opts.recursive = true;
                    cfg->walk_opts.follow_symlinks = true;
                    break;
                case 'a': cfg->binary_mode = RIGEL_BINARY_TEXT; break;
                case 'I': cfg->binary_mode = RIGEL_BINARY_SKIP; break;
                case 's': cfg->no_messages = true; break;
                case 'V':
                    printf("rigel (rig) %s\n", rigel_version());
                    return -1;
                case 'e':
                case 'g':
                case 'm':
                case 'A':
                case 'B':
                case 'C': {
                    const char *val = (arg[j + 1] != '\0')
                        ? (arg + j + 1)
                        : (++i < argc ? argv[i] : NULL);
                    if (!val) {
                        fprintf(stderr, "rig: option -%c requires an argument\n", opt);
                        return 2;
                    }
                    if (opt == 'e') {
                        if (!vec_push(&cfg->patterns, val)) return 2;
                    } else if (opt == 'g') {
                        if (val[0] == '!') {
                            if (!vec_push(&cfg->exc_globs, val + 1)) return 2;
                        } else {
                            if (!vec_push(&cfg->inc_globs, val)) return 2;
                        }
                    } else {
                        size_t num = 0;
                        if (!parse_size(val, &num)) {
                            fprintf(stderr, "rig: invalid numeric argument for -%c: %s\n", opt, val);
                            return 2;
                        }
                        if (opt == 'm') cfg->search_opts.max_matches = num;
                        else if (opt == 'A') cfg->search_opts.after_context = num;
                        else if (opt == 'B') cfg->search_opts.before_context = num;
                        else if (opt == 'C') {
                            cfg->search_opts.before_context = num;
                            cfg->search_opts.after_context = num;
                        }
                    }
                    j = strlen(arg) - 1; /* consumed rest of arg */
                    break;
                }
                default:
                    fprintf(stderr, "rig: unknown option: -%c\n", opt);
                    return 2;
            }
        }
    }

    return 0;
}

int main(int argc, char **argv) {
    static char stdout_buf[65536];
    setvbuf(stdout, stdout_buf, _IOFBF, sizeof(stdout_buf));

    cli_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.search_opts = rigel_opts_default();
    cfg.walk_opts = rigel_walk_opts_default();
    cfg.binary_mode = RIGEL_BINARY_MATCH;
    cfg.color_mode = COLOR_AUTO;

    int parse_rc = parse_args(argc, argv, &cfg);
    if (parse_rc < 0) {
        free(cfg.patterns.items);
        free(cfg.paths.items);
        free(cfg.inc_globs.items);
        free(cfg.exc_globs.items);
        return 0;
    }
    if (parse_rc != 0) {
        free(cfg.patterns.items);
        free(cfg.paths.items);
        free(cfg.inc_globs.items);
        free(cfg.exc_globs.items);
        return parse_rc;
    }

    if (cfg.patterns.len == 0) {
        print_usage(stderr);
        free(cfg.patterns.items);
        free(cfg.paths.items);
        free(cfg.inc_globs.items);
        free(cfg.exc_globs.items);
        return 2;
    }

    /* Resolve color setting */
    if (cfg.color_mode == COLOR_ALWAYS) {
        cfg.use_color = true;
    } else if (cfg.color_mode == COLOR_NEVER) {
        cfg.use_color = false;
    } else {
        const char *no_color = getenv("NO_COLOR");
        cfg.use_color = rigel_stdout_is_tty() && (!no_color || no_color[0] == '\0');
    }

    /* Optimize search flags: skip line counting if caller doesn't print line numbers */
    if (!cfg.show_line_num) {
        cfg.search_opts.flags |= RIGEL_FLAG_NO_LINE_NUM;
    }
    if (cfg.only_matching || cfg.use_color) {
        cfg.search_opts.flags |= RIGEL_FLAG_ALL_MATCHES;
    }

    /* Default input: piped stdin if non-TTY, otherwise search '.' recursively */
    if (cfg.paths.len == 0) {
        if (!cfg.walk_opts.recursive && !stdin_is_tty()) {
            if (!vec_push(&cfg.paths, "-")) return 2;
        } else {
            cfg.walk_opts.recursive = true;
            if (!vec_push(&cfg.paths, ".")) return 2;
        }
    }

    /* Auto-enable recursion when a directory is passed directly */
    bool any_dir = false;
    for (size_t i = 0; i < cfg.paths.len; i++) {
        if (strcmp(cfg.paths.items[i], "-") != 0 && rigel_is_dir(cfg.paths.items[i])) {
            any_dir = true;
            cfg.walk_opts.recursive = true;
        }
    }

    if (cfg.filename_mode == 1) {
        cfg.show_filename = true;
    } else if (cfg.filename_mode == -1) {
        cfg.show_filename = false;
    } else {
        cfg.show_filename = (cfg.paths.len > 1) || cfg.walk_opts.recursive || any_dir;
    }

    cfg.walk_opts.include_globs = cfg.inc_globs.items;
    cfg.walk_opts.include_glob_count = cfg.inc_globs.len;
    cfg.walk_opts.exclude_globs = cfg.exc_globs.items;
    cfg.walk_opts.exclude_glob_count = cfg.exc_globs.len;

    rigel_status_t compile_err = RIGEL_OK;
    rigel_matcher_t *matcher = rigel_compile_multi(
        cfg.patterns.items, NULL, cfg.patterns.len, cfg.compile_flags, &compile_err
    );
    if (!matcher) {
        fprintf(stderr, "rig: pattern error: %s\n", rigel_strerror(compile_err));
        free(cfg.patterns.items);
        free(cfg.paths.items);
        free(cfg.inc_globs.items);
        free(cfg.exc_globs.items);
        return 2;
    }

    cli_state_t state;
    memset(&state, 0, sizeof(state));
    state.cfg = &cfg;
    state.matcher = matcher;

    clock_t t0 = cfg.show_stats ? clock() : 0;

    for (size_t i = 0; i < cfg.paths.len; i++) {
        const char *p = cfg.paths.items[i];
        if (strcmp(p, "-") == 0) {
            if (process_one_file("-", &state) != 0) break;
        } else {
            rigel_status_t wst = rigel_walk(
                p, &cfg.walk_opts, process_one_file, on_walk_error, &state
            );
            if (wst == RIGEL_ERR_STOPPED) break;
            if (wst != RIGEL_OK) state.any_error = true;
        }
    }

    if (cfg.show_stats) {
        clock_t t1 = clock();
        double ms = ((double)(t1 - t0) * 1000.0) / (double)CLOCKS_PER_SEC;
        fprintf(stderr,
            "\n[rigel stats] files=%zu matches=%zu bytes=%zu time=%.2fms\n",
            state.files_searched, state.total_matches, state.total_bytes, ms
        );
    }

    fflush(stdout);

    rigel_matcher_free(matcher);
    free(cfg.patterns.items);
    free(cfg.paths.items);
    free(cfg.inc_globs.items);
    free(cfg.exc_globs.items);

    if (cfg.quiet && state.any_match_global) {
        return 0;
    }
    if (state.any_error && !state.any_match_global) {
        return 2;
    }
    if (cfg.files_without_match) {
        if (state.any_error && !state.any_unmatched_file) return 2;
        return state.any_unmatched_file ? 0 : 1;
    }
    return state.any_match_global ? 0 : 1;
}
