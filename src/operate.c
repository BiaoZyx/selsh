/* Basic shell evaluator for the existing Selsh command AST. */
#include "selshgeneral.h"

#include "alias.h"
#include "lineedit.h"
#include "memm.h"
#include "operate.h"
#include "options.h"
#include "parse_main.h"
#include "parse_word.h"
#include "shellvar.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <regex.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

/* ── small utilities ── */

#ifndef NSIG
#define NSIG 65
#endif

static bool opt_allexport;

static char * shell_strdup(const char * string);
static void shell_error(const char * format, ...);
static int signal_number(const char * text);
static const char * signal_name(int number);
static char * find_in_path(const char * name);
static bool * option_value(const char * name);
static const char * shellopts_value(char * scratch, size_t cap);
static int builtin_cd(size_t argc, char ** argv);
typedef struct shell_job SHELL_JOB_T;
static SHELL_JOB_T * job_by_spec(const char * spec);
static void job_add_state(pid_t pid, const char * command, bool stopped);
static void set_pipestatus(const int * statuses, size_t count);
static void materialize_pipestatus(void);
static void materialize_special_arrays(const char * name);
static bool arithmetic_value(const char * expression, long long * result);
static int saved_pipe_statuses[128];
static size_t saved_pipe_status_count;
static bool pipestatus_dirty;

static int integer_convert_depth;

static char * convert_attr_value(const char * name, const char * value) {
        char * result = shell_strdup(value);
        if (shellvar_attr(name, 'l')) {
                for (char * p = result; *p; p++)
                        *p = (char)tolower((unsigned char)*p);
        } else if (shellvar_attr(name, 'u')) {
                for (char * p = result; *p; p++)
                        *p = (char)toupper((unsigned char)*p);
        }
        if (shellvar_attr(name, 'i') && integer_convert_depth == 0) {
                long long number;
                integer_convert_depth++;
                bool ok = arithmetic_value(result, &number);
                integer_convert_depth--;
                if (!ok) {
                        free(result);
                        return NULL;
                }
                free(result);
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%lld", number);
                result = shell_strdup(buffer);
        }
        return result;
}

static int shell_setenv(const char * name, const char * value, int overwrite) {
        (void)overwrite;
        char * converted = NULL;
        if (shellvar_attr(name, 'i') || shellvar_attr(name, 'l')
            || shellvar_attr(name, 'u')) {
                converted = convert_attr_value(name, value);
                if (converted == NULL) {
                        shell_error("%s: %s: arithmetic syntax error", name, value);
                        return -1;
                }
                value = converted;
        }
        if (shellvar_is_readonly(name)) {
                free(converted);
                shell_error("%s: readonly variable", name);
                return -1;
        }
        if (!shellvar_set(name, value)) {
                free(converted);
                return -1;
        }
        free(converted);
        if (opt_allexport) shellvar_export(name, true);
        return 0;
}

static bool builtin_name(const char * name);
static int run_builtin(char ** argv, size_t argc);
static void * mem_alloc(size_t size) {
        void * ptr = malloc(size == 0 ? 1 : size);
        if (ptr == NULL) {
                perror("malloc");
                abort();
        }
        return ptr;
}

static void * mem_realloc(void * ptr, size_t size) {
        void * new_ptr = realloc(ptr, size == 0 ? 1 : size);
        if (new_ptr == NULL) {
                perror("realloc");
                abort();
        }
        return new_ptr;
}

static char * shell_strdup(const char * string) {
        size_t len  = strlen(string);
        char * copy = mem_alloc(len + 1);
        memcpy(copy, string, len + 1);
        return copy;
}

static char * shell_strndup(const char * string, size_t len) {
        char * copy = mem_alloc(len + 1);
        memcpy(copy, string, len);
        copy[len] = '\0';
        return copy;
}

static void shell_error(const char * format, ...) {
        va_list args;

        fputs("selsh: ", stderr);
        va_start(args, format);
        vfprintf(stderr, format, args);
        va_end(args);
        fputc('\n', stderr);
}

/* Growable string. */
typedef struct {
        char * data;
        size_t len;
        size_t cap;
} BUF;

static void buf_init(BUF * buf) {
        buf->cap     = 32;
        buf->len     = 0;
        buf->data    = mem_alloc(buf->cap);
        buf->data[0] = '\0';
}

static void buf_reserve(BUF * buf, size_t extra) {
        if (extra > SIZE_MAX - buf->len - 1) shell_error("string too long");
        size_t needed = buf->len + extra + 1;
        if (needed > buf->cap) {
                while (needed > buf->cap) {
                        if (buf->cap > SIZE_MAX / 2) {
                                buf->cap = needed;
                                break;
                        }
                        buf->cap *= 2;
                }
                buf->data = mem_realloc(buf->data, buf->cap);
        }
}

static void buf_append_n(BUF * buf, const char * text, size_t len) {
        buf_reserve(buf, len);
        memcpy(buf->data + buf->len, text, len);
        buf->len += len;
        buf->data[buf->len] = '\0';
}

static void buf_append(BUF * buf, const char * text) {
        buf_append_n(buf, text, strlen(text));
}
static void buf_putc(BUF * buf, char ch) {
        buf_append_n(buf, &ch, 1);
}

static void append_escaped(BUF * out, const char * text, bool * stop);
static int hex_digit(int ch);
static void utf8_encode(unsigned long codepoint);

static char * buf_steal(BUF * buf) {
        char * result = buf->data;
        buf->data     = NULL;
        buf->len = buf->cap = 0;
        return result;
}

/* String vector. */
typedef struct {
        char ** items;
        WORD_T ** array_items; /* optional WE_ARRAY payload per item */
        size_t len;
        size_t cap;
} ARGV;

static void argv_free(ARGV * argv);

static void argv_push(ARGV * argv, char * item) {
        if (argv->len + 1 >= argv->cap) {
                size_t new_cap = argv->cap == 0 ? 8 : argv->cap * 2;
                argv->items =
                    mem_realloc(argv->items, new_cap * sizeof(*argv->items));
                argv->array_items = mem_realloc(
                    argv->array_items, new_cap * sizeof(*argv->array_items));
                argv->cap = new_cap;
        }
        argv->items[argv->len]       = item;
        argv->array_items[argv->len] = NULL;
        argv->len++;
        argv->items[argv->len] = NULL;
}

static void argv_push_array(ARGV * argv, char * item, WORD_T * array_word) {
        argv_push(argv, item);
        argv->array_items[argv->len - 1] = array_word;
}

/* Move every item (and its array payload) from src to dst. */
static void argv_move(ARGV * dst, ARGV * src) {
        for (size_t i = 0; i < src->len; i++) {
                char * item   = src->items[i];
                WORD_T * meta = src->array_items == NULL
                                    ? NULL
                                    : src->array_items[i];
                if (meta != NULL)
                        argv_push_array(dst, item, meta);
                else
                        argv_push(dst, item);
                src->items[i] = NULL;
                if (src->array_items != NULL) src->array_items[i] = NULL;
        }
        argv_free(src);
}

static void argv_free(ARGV * argv) {
        if (argv->items == NULL) return;
        for (size_t i = 0; i < argv->len; i++) {
                free(argv->items[i]);
                if (argv->array_items != NULL) free(argv->array_items[i]);
        }
        free(argv->items);
        free(argv->array_items);
        argv->items       = NULL;
        argv->array_items = NULL;
        argv->len = argv->cap = 0;
}

/* ── shell state ── */

static int last_status;
static pid_t shell_pid;
static pid_t last_background_pid;
static bool opt_errexit;
static bool opt_errtrace;
static bool opt_functrace;
static bool opt_nounset;
static bool opt_xtrace;
static bool opt_noglob;
static bool opt_notify;
static bool opt_noclobber;
static bool opt_monitor;
static bool opt_noexec;
static bool opt_verbose;
static bool opt_pipefail;
static bool opt_emacs = true;
static bool opt_vi;
static bool opt_ignoreeof;
static bool opt_xpg_echo;
static bool opt_posix;
static bool opt_braceexpand = true;

static bool shell_interactive;
static uint32_t runtime_lineno;
static int bash_subshell_level;

void selsh_set_interactive(bool value) {
        shell_interactive = value;
}
bool selsh_is_interactive(void) {
        return shell_interactive;
}

static bool shop_nullglob, shop_failglob, shop_dotglob, shop_nocaseglob;
static bool shop_globstar, shop_extglob, shop_lastpipe;
static bool shop_expand_aliases = true, shop_histappend, shop_checkwinsize;
static bool shop_interactive_comments = true, shop_progcomp = true;
static bool shop_sourcepath = true, shop_histexpand = true, shop_cmdhist = true;
static bool shop_promptvars = true, shop_promptescape = true;
static bool shop_patsub_replacement = true;
static bool rl_completion_ignore_case;
static bool rl_show_all_if_ambiguous = true;
static int rl_bell_style = 1;
static bool shop_histverify;
static bool shop_globskipdots;
static bool shop_autocd, shop_cdspell;
static bool expansion_failed;
static bool completion_nospace;

typedef struct {
        const char * name;
        bool * value;
} SHOPT_ENTRY_T;

static SHOPT_ENTRY_T shopt_entries[] = {
    {"nullglob",             &shop_nullglob            },
    {"failglob",             &shop_failglob            },
    {"dotglob",              &shop_dotglob             },
    {"nocaseglob",           &shop_nocaseglob          },
    {"globstar",             &shop_globstar            },
    {"extglob",              &shop_extglob             },
    {"lastpipe",             &shop_lastpipe            },
    {"expand_aliases",       &shop_expand_aliases      },
    {"histappend",           &shop_histappend          },
    {"checkwinsize",         &shop_checkwinsize        },
    {"interactive_comments", &shop_interactive_comments},
    {"progcomp",             &shop_progcomp            },
    {"sourcepath",           &shop_sourcepath          },
    {"histexpand",           &shop_histexpand          },
    {"cmdhist",              &shop_cmdhist             },
    {"promptvars",           &shop_promptvars          },
    {"promptescape",         &shop_promptescape        },
    {"xpg_echo",             &opt_xpg_echo            },
    {"histverify",           &shop_histverify         },
    {"globskipdots",         &shop_globskipdots       },
    {"patsub_replacement",   &shop_patsub_replacement },
    {"autocd",               &shop_autocd              },
    {"cdspell",              &shop_cdspell             },
};
static bool exec_persist_redirs;
static int last_capture_status;
static size_t capture_count;
static int errexit_suppressed;
static bool shell_exit_requested;
static int shell_exit_status;
static bool shell_return_requested;
static int shell_return_status;
static bool shell_break_requested;
static bool shell_continue_requested;
static int shell_break_levels    = 1;
static int shell_continue_levels = 1;
static int shell_loop_depth;
static int return_context_depth;
static char * shell_exit_trap;
enum { TRAP_INVALID = -1, TRAP_DEBUG = -2, TRAP_ERR = -3, TRAP_RETURN = -4 };
static char * trap_debug;
static char * trap_err;
static char * trap_return;
static char * trap_actions[NSIG];
static volatile sig_atomic_t trap_pending[NSIG];
static volatile sig_atomic_t trap_pending_any;
static bool trap_running;
static bool in_exit_trap;
static int exit_trap_status;

static char * arena_strdup(const char * text);
static void trap_run_pending(void);
static void traps_reset_in_child(void);
static char * shell_positional[256];
static size_t shell_positional_count;
static const char * shell_arg0 = "selsh";
static const char * function_stack[64];
static const char * source_stack[64];
static size_t function_stack_depth;

static const char * current_source_name(void) {
        return function_stack_depth > 0
                   ? source_stack[function_stack_depth - 1]
                   : shell_arg0;
}

typedef struct shell_function {
        char * name;
        char * source;
        COMMAND_T * body;
        struct shell_function * next;
} SHELL_FUNCTION_T;

static SHELL_FUNCTION_T * shell_functions;
static SHELL_FUNCTION_T * function_find(const char * name);

typedef struct shell_job {
        int id;
        pid_t pid;
        char * command;
        bool running;
        bool stopped;
        bool done;
        int status;
        struct shell_job * next;
} SHELL_JOB_T;

static SHELL_JOB_T * shell_jobs;
static int next_job_id = 1;
static size_t function_generation;
static bool arena_persistent_refs;
static WORD_T ** pending_array_items;
static size_t pending_array_count;

static pid_t shell_pgid;
static int job_terminal = -1;
static bool job_control_active;
static bool job_handoff_suppressed;

static bool job_control_on(void) {
        return job_control_active && opt_monitor && !job_handoff_suppressed;
}

void selsh_init_interactive(void) {
        if (job_terminal != -1 || !isatty(STDIN_FILENO)) return;
        job_terminal = STDIN_FILENO;
        shell_pgid   = getpgrp();
        while (tcgetpgrp(job_terminal) != shell_pgid) {
                (void)kill(-shell_pgid, SIGTTIN);
                shell_pgid = getpgrp();
        }
        (void)signal(SIGINT, SIG_IGN);
        (void)signal(SIGQUIT, SIG_IGN);
        (void)signal(SIGTSTP, SIG_IGN);
        (void)signal(SIGTTIN, SIG_IGN);
        (void)signal(SIGTTOU, SIG_IGN);
        shell_pgid = getpid();
        if (setpgid(shell_pgid, shell_pgid) < 0 && errno != EACCES &&
            errno != EPERM)
                shell_error("setpgid: %s", strerror(errno));
        while (tcsetpgrp(job_terminal, shell_pgid) == -1 && errno == EINTR) {
        }
        job_control_active = true;
        opt_monitor        = true;
}

static void terminal_give(pid_t pgid) {
        if (!job_control_on()) return;
        while (tcsetpgrp(job_terminal, pgid) == -1 && errno == EINTR) {
        }
}

static void terminal_take(void) {
        if (!job_control_on()) return;
        while (tcsetpgrp(job_terminal, shell_pgid) == -1 && errno == EINTR) {
        }
}

static int run_dispatch(COMMAND_T * command, bool * errexit_exempt);

/* ── shell word expansion ── */

static bool shell_name_first(unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               ch == '_';
}

static bool shell_name_char(unsigned char ch) {
        return shell_name_first(ch) || (ch >= '0' && ch <= '9');
}

typedef struct {
        size_t name_len;
        bool has_subscript;
        const char * subscript;
        size_t subscript_len;
        const char * value;
        bool append;
} ASSIGN_PARTS;

static bool parse_assignment_text(const char * text, ASSIGN_PARTS * parts) {
        const char * p = text;

        if (text == NULL || !shell_name_first((unsigned char)*p)) return false;
        p++;
        while (shell_name_char((unsigned char)*p)) p++;
        parts->name_len      = (size_t)(p - text);
        parts->has_subscript = false;
        parts->subscript     = NULL;
        parts->subscript_len = 0;
        if (*p == '[') {
                const char * close = strchr(p + 1, ']');
                if (close == NULL) return false;
                parts->has_subscript = true;
                parts->subscript     = p + 1;
                parts->subscript_len = (size_t)(close - (p + 1));
                p                    = close + 1;
        }
        parts->append = false;
        if (*p == '+' && p[1] == '=') {
                parts->append = true;
                p++;
        }
        if (*p != '=') return false;
        parts->value = p + 1;
        return true;
}

static struct timespec shell_start_time;
static bool shell_start_valid;
static long long seconds_offset;
static unsigned long random_state;
static bool random_seeded;

static void ensure_shell_start(void) {
        if (!shell_start_valid) {
                clock_gettime(CLOCK_MONOTONIC, &shell_start_time);
                shell_start_valid = true;
        }
}

static long long shell_elapsed_seconds(void) {
        struct timespec now;
        ensure_shell_start();
        clock_gettime(CLOCK_MONOTONIC, &now);
        return (long long)(now.tv_sec - shell_start_time.tv_sec);
}

static unsigned long next_random(void) {
        if (!random_seeded) {
                struct timespec now;
                clock_gettime(CLOCK_REALTIME, &now);
                random_state = (unsigned long)now.tv_nsec ^
                               ((unsigned long)getpid() << 16) ^
                               (unsigned long)now.tv_sec;
                if (random_state == 0) random_state = 1;
                random_seeded = true;
        }
        random_state ^= random_state << 13;
        random_state ^= random_state >> 7;
        random_state ^= random_state << 17;
        return random_state & 0x7fffUL;
}

static const char *
dynamic_var_value(const char * name, char * scratch, size_t cap) {
        if (strcmp(name, "LINENO") == 0) {
                snprintf(scratch, cap, "%u", (unsigned)runtime_lineno);
                return scratch;
        }
if (strcmp(name, "BASHPID") == 0) {
        snprintf(scratch, cap, "%ld", (long)getpid());
        return scratch;
}
if (strcmp(name, "PPID") == 0) {
        snprintf(scratch, cap, "%ld", (long)getppid());
        return scratch;
}
if (strcmp(name, "BASH_SUBSHELL") == 0) {
        snprintf(scratch, cap, "%d", bash_subshell_level);
        return scratch;
}
if (strcmp(name, "EPOCHSECONDS") == 0) {
        snprintf(scratch, cap, "%lld", (long long)time(NULL));
        return scratch;
}
if (strcmp(name, "EPOCHREALTIME") == 0) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        snprintf(scratch, cap, "%lld.%06ld", (long long)now.tv_sec, now.tv_nsec / 1000);
        return scratch;
}
if (strcmp(name, "BASHOPTS") == 0) {
        size_t used = 0;
        scratch[0] = '\0';
        for (size_t i = 0; i < sizeof(shopt_entries) / sizeof(shopt_entries[0]); i++) {
                if (!*shopt_entries[i].value) continue;
                int written = snprintf(scratch + used, cap - used, "%s%s",
                                       used == 0 ? "" : ":", shopt_entries[i].name);
                if (written < 0) break;
                used += (size_t)written;
        }
        return scratch;
}
        if (strcmp(name, "SHELLOPTS") == 0)
                return shellopts_value(scratch, cap);
        if (strcmp(name, "RANDOM") == 0) {
                snprintf(scratch, cap, "%lu", next_random());
                return scratch;
        }
        if (strcmp(name, "SECONDS") == 0) {
                snprintf(scratch,
                         cap,
                         "%lld",
                         shell_elapsed_seconds() + seconds_offset);
                return scratch;
        }
        return NULL;
}

static void append_var(BUF * out, const char * name) {
        const char * value = NULL;

        if (name == NULL || name[0] == '\0') return;

        if (strcmp(name, "?") == 0) {
                char number[32];
                snprintf(number, sizeof(number), "%d", last_status);
                buf_append(out, number);
                return;
        }
        if (strcmp(name, "#") == 0) {
                char number[32];
                snprintf(number, sizeof(number), "%zu", shell_positional_count);
                buf_append(out, number);
                return;
        }
        if (strcmp(name, "$") == 0) {
                char number[32];
                snprintf(number, sizeof(number), "%ld", (long)shell_pid);
                buf_append(out, number);
                return;
        }
        if (strcmp(name, "!") == 0) {
                char number[32];
                snprintf(
                    number, sizeof(number), "%ld", (long)last_background_pid);
                buf_append(out, number);
                return;
        }
        if (strcmp(name, "-") == 0) {
                if (shell_interactive) buf_putc(out, 'i');
                if (opt_allexport) buf_putc(out, 'a');
                if (opt_notify) buf_putc(out, 'b');
                if (opt_noclobber) buf_putc(out, 'C');
                if (opt_errexit) buf_putc(out, 'e');
                if (opt_noglob) buf_putc(out, 'f');
                if (opt_monitor) buf_putc(out, 'm');
                if (opt_noexec) buf_putc(out, 'n');
                if (opt_nounset) buf_putc(out, 'u');
                if (opt_verbose) buf_putc(out, 'v');
                if (opt_xtrace) buf_putc(out, 'x');
                return;
        }
        if (strcmp(name, "0") == 0) {
                buf_append(out, shell_arg0);
                return;
        }
        if (strcmp(name, "@") == 0 || strcmp(name, "*") == 0) {
                const char * ifs = shellvar_get("IFS");
                char separator   = ifs == NULL ? ' ' : ifs[0];
                for (size_t i = 0; i < shell_positional_count; i++) {
                        if (i != 0 && separator != '\0')
                                buf_putc(out, separator);
                        buf_append(out, shell_positional[i]);
                }
                return;
        }
        if (name[0] >= '1' && name[0] <= '9') {
                char * end          = NULL;
                unsigned long index = strtoul(name, &end, 10);
                if (end != name && *end == '\0' && index > 0 &&
                    index <= shell_positional_count)
                        value = shell_positional[index - 1];
        } else {
                char dynamic[64];
                value = dynamic_var_value(name, dynamic, sizeof(dynamic));
                if (value == NULL) value = shellvar_get(name);
        }

        if (value == NULL && opt_nounset) {
                shell_error("%s: parameter not set", name);
                if (!shell_exit_requested) {
                        shell_exit_requested = true;
                        shell_exit_status    = 2;
                }
                return;
        }
        if (value != NULL) buf_append(out, value);
}

static const char * lookup_var(const char * name, char * scratch, size_t cap) {
        if (name == NULL || name[0] == '\0') return NULL;
        if (strcmp(name, "?") == 0) {
                snprintf(scratch, cap, "%d", last_status);
                return scratch;
        }
        if (strcmp(name, "#") == 0) {
                snprintf(scratch, cap, "%zu", shell_positional_count);
                return scratch;
        }
        if (strcmp(name, "$") == 0) {
                snprintf(scratch, cap, "%ld", (long)shell_pid);
                return scratch;
        }
        if (strcmp(name, "0") == 0) return shell_arg0;
        if (strcmp(name, "!") == 0) {
                snprintf(scratch, cap, "%ld", (long)last_background_pid);
                return scratch;
        }
        if (strcmp(name, "-") == 0) {
                size_t used = 0;
                scratch[0]  = '\0';
                if (shell_interactive) scratch[used++] = 'i';
                if (opt_allexport) scratch[used++] = 'a';
                if (opt_notify) scratch[used++] = 'b';
                if (opt_noclobber) scratch[used++] = 'C';
                if (opt_errexit) scratch[used++] = 'e';
                if (opt_noglob) scratch[used++] = 'f';
                if (opt_monitor) scratch[used++] = 'm';
                if (opt_noexec) scratch[used++] = 'n';
                if (opt_nounset) scratch[used++] = 'u';
                if (opt_verbose) scratch[used++] = 'v';
                if (opt_xtrace) scratch[used++] = 'x';
                scratch[used] = '\0';
                return scratch;
        }
        if (strcmp(name, "@") == 0 || strcmp(name, "*") == 0) {
                size_t used = 0;
                scratch[0]  = '\0';
                for (size_t i = 0; i < shell_positional_count && used < cap;
                     i++) {
                        int written = snprintf(scratch + used,
                                               cap - used,
                                               "%s%s",
                                               i == 0 ? "" : " ",
                                               shell_positional[i]);
                        if (written < 0) break;
                        used += (size_t)written;
                }
                return scratch;
        }
        if (name[0] >= '1' && name[0] <= '9') {
                char * end          = NULL;
                unsigned long index = strtoul(name, &end, 10);
                if (end != name && *end == '\0' && index > 0 &&
                    index <= shell_positional_count)
                        return shell_positional[index - 1];
                return NULL;
        }
        const char * dynamic = dynamic_var_value(name, scratch, cap);
        return dynamic != NULL ? dynamic : shellvar_get(name);
}

static bool env_name_valid(const char * name) {
        if (name == NULL || !shell_name_first((unsigned char)name[0]))
                return false;
        for (const char * p = name + 1; *p != '\0'; p++) {
                if (!shell_name_char((unsigned char)*p)) return false;
        }
        return true;
}

static bool glob_match(const char * pattern, const char * text, size_t len) {
        char * candidate = shell_strndup(text, len);
        bool matched     = fnmatch(pattern, candidate, 0) == 0;
        free(candidate);
        return matched;
}

static void append_replacement(BUF * out, const char * replacement,
                               const char * value, size_t start, size_t end) {
        if (!shop_patsub_replacement) {
                buf_append(out, replacement);
                return;
        }
        for (const char * p = replacement; *p != '\0'; p++) {
                if (*p == '\\' && p[1] == '&') {
                        buf_putc(out, '&');
                        p++;
                } else if (*p == '&') {
                        buf_append_n(out, value + start, end - start);
                } else {
                        buf_putc(out, *p);
                }
        }
}

static char * pattern_substitute(const char * value,
                                 const char * pattern,
                                 const char * replacement,
                                 bool global) {
        size_t len = strlen(value);
        BUF out;
        bool anchor_start = pattern[0] == '#';
        bool anchor_end   = !anchor_start && pattern[0] == '%';
        const char * pat = (anchor_start || anchor_end) ? pattern + 1 : pattern;

        buf_init(&out);
        if (anchor_start) {
                size_t best = SIZE_MAX;
                for (size_t end = len + 1; end-- > 0;) {
                        char * piece = shell_strndup(value, end);
                        bool matched = fnmatch(pat, piece, 0) == 0;
                        free(piece);
                        if (matched) {
                                best = end;
                                break;
                        }
                }
                if (best != SIZE_MAX) {
                        append_replacement(&out, replacement, value, 0, best);
                        buf_append(&out, value + best);
                } else {
                        buf_append(&out, value);
                }
                return buf_steal(&out);
        }
        if (anchor_end) {
                size_t best = SIZE_MAX;
                for (size_t start = 0; start <= len; start++) {
                        if (fnmatch(pat, value + start, 0) == 0) {
                                best = start;
                                break;
                        }
                }
                if (best != SIZE_MAX) {
                        buf_append_n(&out, value, best);
                        append_replacement(&out, replacement, value, best, len);
                } else {
                        buf_append(&out, value);
                }
                return buf_steal(&out);
        }
        size_t pos = 0;
        while (pos < len) {
                size_t match = SIZE_MAX;
                for (size_t end = len + 1; end-- > pos;) {
                        char * piece = shell_strndup(value + pos, end - pos);
                        bool matched = fnmatch(pat, piece, 0) == 0;
                        free(piece);
                        if (matched) {
                                match = end;
                                break;
                        }
                }
                if (match == SIZE_MAX) {
                        buf_putc(&out, value[pos]);
                        pos++;
                        continue;
                }
                append_replacement(&out, replacement, value, pos, match);
                if (match == pos) {
                        if (pos < len) buf_putc(&out, value[pos]);
                        pos++;
                } else {
                        pos = match;
                }
                if (!global) {
                        buf_append(&out, value + pos);
                        pos = len;
                }
        }
        return buf_steal(&out);
}

static char *
remove_prefix(const char * value, const char * pattern, bool longest) {
        size_t len = strlen(value);

        if (longest) {
                for (size_t i = len + 1; i-- > 0;) {
                        if (glob_match(pattern, value, i))
                                return shell_strdup(value + i);
                }
        } else {
                for (size_t i = 0; i <= len; i++) {
                        if (glob_match(pattern, value, i))
                                return shell_strdup(value + i);
                }
        }
        return shell_strdup(value);
}

static char *
remove_suffix(const char * value, const char * pattern, bool longest) {
        size_t len = strlen(value);

        if (longest) {
                for (size_t i = 0; i <= len; i++) {
                        if (glob_match(pattern, value + i, len - i))
                                return shell_strndup(value, i);
                }
        } else {
                for (size_t i = len + 1; i-- > 0;) {
                        if (glob_match(pattern, value + i, len - i))
                                return shell_strndup(value, i);
                }
        }
        return shell_strdup(value);
}

static char * render_word(const WORD_T * word);
static char * render_word_list(WORD_LIST_T * words);
static char * expand_text(const char * text);

static char * capture_command(COMMAND_T * command) {
        int pipe_fds[2];
        pid_t pid;
        BUF output;
        char chunk[4096];
        int saved_status = last_status;

        buf_init(&output);
        if (command == NULL) return buf_steal(&output);
        if (pipe(pipe_fds) == -1) {
                shell_error("pipe: %s", strerror(errno));
                return buf_steal(&output);
        }

        fflush(NULL);
        pid = fork();
        if (pid == -1) {
                shell_error("fork: %s", strerror(errno));
                close(pipe_fds[0]);
                close(pipe_fds[1]);
                return buf_steal(&output);
        }
        if (pid == 0) {
                int status;
                job_handoff_suppressed = true;
                bash_subshell_level++;
                traps_reset_in_child();
                close(pipe_fds[0]);
                if (dup2(pipe_fds[1], STDOUT_FILENO) == -1) _exit(127);
                close(pipe_fds[1]);
                status = selsh_operate(command);
                fflush(NULL);
                _exit(status);
        }

        close(pipe_fds[1]);
        for (;;) {
                ssize_t count = read(pipe_fds[0], chunk, sizeof(chunk));
                if (count > 0) {
                        buf_append_n(&output, chunk, (size_t)count);
                        continue;
                }
                if (count == -1 && errno == EINTR) continue;
                break;
        }
        close(pipe_fds[0]);
        int wait_status = 0;
        while (waitpid(pid, &wait_status, 0) == -1 && errno == EINTR) {
        }
        capture_count++;
        if (WIFEXITED(wait_status))
                last_capture_status = WEXITSTATUS(wait_status);
        else if (WIFSIGNALED(wait_status))
                last_capture_status = 128 + WTERMSIG(wait_status);
        else
                last_capture_status = 1;
        last_status = saved_status;

        while (output.len > 0 && output.data[output.len - 1] == '\n')
                output.data[--output.len] = '\0';
        return buf_steal(&output);
}

/* Integer arithmetic: + - * / %, comparisons, equality, && || !, parentheses,
 * variables. */
typedef struct {
        const char * cursor;
        bool error;
        int noeval;
} ARITH;

static void arith_ws(ARITH * arith) {
        while (*arith->cursor == ' ' || *arith->cursor == '\t' ||
               *arith->cursor == '\n')
                arith->cursor++;
}

static bool arith_match(ARITH * arith, const char * op) {
        size_t len = strlen(op);
        arith_ws(arith);
        if (strncmp(arith->cursor, op, len) != 0) return false;
        arith->cursor += len;
        return true;
}

static bool arith_match_not_followed(ARITH * arith, char op, char not_after) {
        arith_ws(arith);
        if (arith->cursor[0] != op || arith->cursor[1] == not_after)
                return false;
        arith->cursor++;
        return true;
}

static long long arith_expression(ARITH * arith);

static int arith_eval_depth;
static bool arith_assignment_failed;

static long long arith_var_value(const char * name) {
        char scratch[1024];
        const char * text = lookup_var(name, scratch, sizeof(scratch));
        char * end        = NULL;
        long long value;

        if (text == NULL || text[0] == '\0') return 0;
        if (arith_eval_depth < 32) {
                ARITH nested = {.cursor = text, .error = false, .noeval = 0};
                arith_eval_depth++;
                value = arith_expression(&nested);
                arith_eval_depth--;
                arith_ws(&nested);
                if (!nested.error && *nested.cursor == '\0') return value;
        }
        value = strtoll(text, &end, 0);
        return end == text ? 0 : value;
}

static bool arith_var_set(const char * name, long long value) {
        char number[32];
        snprintf(number, sizeof(number), "%lld", value);
        return shell_setenv(name, number, 1) == 0;
}

static bool arith_name(ARITH * arith, const char ** start, size_t * len) {
        arith_ws(arith);
        if (!shell_name_first((unsigned char)*arith->cursor)) return false;
        *start = arith->cursor;
        arith->cursor++;
        while (shell_name_char((unsigned char)*arith->cursor)) arith->cursor++;
        *len = (size_t)(arith->cursor - *start);
        return true;
}

static int arith_digit_value(char c, int base) {
        int value;
        if (c >= '0' && c <= '9') value = c - '0';
        else if (base <= 36 && c >= 'a' && c <= 'z') value = 10 + (c - 'a');
        else if (base <= 36 && c >= 'A' && c <= 'Z') value = 10 + (c - 'A');
        else if (c >= 'a' && c <= 'z') value = 10 + (c - 'a');
        else if (c >= 'A' && c <= 'Z') value = 36 + (c - 'A');
        else if (c == '@') value = 62;
        else if (c == '_') value = 63;
        else return -1;
        return value < base ? value : -1;
}

static long long arith_assignment(ARITH * arith);

static long long arith_primary(ARITH * arith) {
        arith_ws(arith);
        if (*arith->cursor == '\0') {
                arith->error = true;
                return 0;
        }
        if (*arith->cursor == '(') {
                long long value;
                arith->cursor++;
                value = arith_expression(arith);
                if (!arith_match(arith, ")")) arith->error = true;
                return value;
        }
        if (*arith->cursor == '$') {
                arith->cursor++;
                const char * start = arith->cursor;
                if (shell_name_first((unsigned char)*arith->cursor)) {
                        arith->cursor++;
                        while (shell_name_char((unsigned char)*arith->cursor))
                                arith->cursor++;
                } else if (*arith->cursor != '\0') {
                        arith->cursor++; /* $1, $?, $#, ... */
                }
                if (arith->cursor > start) {
                        char * name = shell_strndup(
                            start, (size_t)(arith->cursor - start));
                        long long value = arith_var_value(name);
                        free(name);
                        return value;
                }
                return 0;
        }
        if (*arith->cursor >= '0' && *arith->cursor <= '9') {
                const char * start = arith->cursor;
                const char * q     = start;
                while (isalnum((unsigned char)*q)) q++;
                if (*q == '#') {
                        bool digits_only = true;
                        for (const char * d = start; d < q; d++) {
                                if (*d < '0' || *d > '9') digits_only = false;
                        }
                        long long base = strtoll(start, NULL, 10);
                        if (!digits_only || base < 2 || base > 64) {
                                arith->error = true;
                                return 0;
                        }
                        q++;
                        unsigned long long value = 0;
                        int digits               = 0;
                        while (*q != '\0') {
                                int digit = arith_digit_value(*q, (int)base);
                                if (digit < 0) break;
                                value = value * (unsigned long long)base
                                      + (unsigned long long)digit;
                                q++;
                                digits++;
                        }
                        if (digits == 0) {
                                arith->error = true;
                                return 0;
                        }
                        arith->cursor = q;
                        return (long long)value;
                }
                char * end      = NULL;
                long long value = strtoll(start, &end, 0);
                if (end == start) {
                        arith->error = true;
                        return 0;
                }
                arith->cursor = end;
                return value;
        }
        if (shell_name_first((unsigned char)*arith->cursor)) {
                const char * start = arith->cursor;
                size_t len;
                long long value;

                arith->cursor++;
                while (shell_name_char((unsigned char)*arith->cursor))
                        arith->cursor++;
                len         = (size_t)(arith->cursor - start);
                char * name = shell_strndup(start, len);
                value       = arith_var_value(name);
                if (arith_match(arith, "++")) {
                        if (arith->noeval == 0 && !arith_var_set(name, value + 1)) {
                                arith->error           = true;
                                arith_assignment_failed = true;
                        }
                } else if (arith_match(arith, "--")) {
                        if (arith->noeval == 0 && !arith_var_set(name, value - 1)) {
                                arith->error           = true;
                                arith_assignment_failed = true;
                        }
                }
                free(name);
                return value;
        }
        arith->error = true;
        arith->cursor++;
        return 0;
}

static long long arith_unary(ARITH * arith) {
        if (arith_match(arith, "++") || arith_match(arith, "--")) {
                bool increment = arith->cursor[-1] == '+';
                const char * start;
                size_t len;
                if (!arith_name(arith, &start, &len)) {
                        arith->error = true;
                        return 0;
                }
                char * name     = shell_strndup(start, len);
                long long value = arith_var_value(name) + (increment ? 1 : -1);
                if (arith->noeval == 0 && !arith_var_set(name, value)) {
                        arith->error           = true;
                        arith_assignment_failed = true;
                }
                free(name);
                return value;
        }
        if (arith_match(arith, "!")) return !arith_unary(arith);
        if (arith_match_not_followed(arith, '-', '-'))
                return -arith_unary(arith);
        if (arith_match_not_followed(arith, '+', '+'))
                return +arith_unary(arith);
        if (arith_match(arith, "~")) return ~arith_unary(arith);
        return arith_primary(arith);
}

static long long arith_ipow(long long base, long long exponent) {
        unsigned long long result = 1;
        unsigned long long factor = (unsigned long long)base;
        unsigned long long power  = (unsigned long long)exponent;
        while (power != 0) {
                if (power & 1) result *= factor;
                factor *= factor;
                power >>= 1;
        }
        return (long long)result;
}

static long long arith_power(ARITH * arith) {
        long long left = arith_unary(arith);
        if (arith_match(arith, "**")) {
                long long right = arith_power(arith);
                if (right < 0) {
                        arith->error = true;
                        return 0;
                }
                return arith_ipow(left, right);
        }
        return left;
}

static long long arith_multiplicative(ARITH * arith) {
        long long left = arith_power(arith);
        for (;;) {
                if (arith_match(arith, "*")) {
                        left *= arith_power(arith);
                } else if (arith_match(arith, "/")) {
                        long long right = arith_power(arith);
                        if (right == 0) {
                                if (arith->noeval == 0) arith->error = true;
                                return 0;
                        }
                        left /= right;
                } else if (arith_match(arith, "%")) {
                        long long right = arith_power(arith);
                        if (right == 0) {
                                if (arith->noeval == 0) arith->error = true;
                                return 0;
                        }
                        left %= right;
                } else {
                        return left;
                }
        }
}

static long long arith_additive(ARITH * arith) {
        long long left = arith_multiplicative(arith);
        for (;;) {
                if (arith_match_not_followed(arith, '+', '+'))
                        left += arith_multiplicative(arith);
                else if (arith_match_not_followed(arith, '-', '-'))
                        left -= arith_multiplicative(arith);
                else
                        return left;
        }
}

static long long arith_shift(ARITH * arith) {
        long long left = arith_additive(arith);
        for (;;) {
                if (arith_match(arith, "<<"))
                        left <<= arith_additive(arith);
                else if (arith_match(arith, ">>"))
                        left >>= arith_additive(arith);
                else
                        return left;
        }
}

static long long arith_relational(ARITH * arith) {
        long long left = arith_shift(arith);
        for (;;) {
                if (arith_match(arith, "<="))
                        left = left <= arith_shift(arith);
                else if (arith_match(arith, ">="))
                        left = left >= arith_shift(arith);
                else if (arith_match_not_followed(arith, '<', '='))
                        left = left < arith_shift(arith);
                else if (arith_match_not_followed(arith, '>', '='))
                        left = left > arith_shift(arith);
                else
                        return left;
        }
}

static long long arith_equality(ARITH * arith) {
        long long left = arith_relational(arith);
        for (;;) {
                if (arith_match(arith, "=="))
                        left = left == arith_relational(arith);
                else if (arith_match(arith, "!="))
                        left = left != arith_relational(arith);
                else
                        return left;
        }
}

static long long arith_bitand(ARITH * arith) {
        long long left = arith_equality(arith);
        while (arith_match_not_followed(arith, '&', '&'))
                left &= arith_equality(arith);
        return left;
}

static long long arith_bitxor(ARITH * arith) {
        long long left = arith_bitand(arith);
        while (arith_match(arith, "^")) left ^= arith_bitand(arith);
        return left;
}

static long long arith_bitor(ARITH * arith) {
        long long left = arith_bitxor(arith);
        while (arith_match_not_followed(arith, '|', '|'))
                left |= arith_bitxor(arith);
        return left;
}

static long long arith_and(ARITH * arith) {
        long long left = arith_bitor(arith);
        while (arith_match(arith, "&&")) {
                bool skip = left == 0;
                if (skip) arith->noeval++;
                long long right = arith_bitor(arith);
                if (skip) arith->noeval--;
                left = skip ? 0 : (right != 0);
        }
        return left;
}

static long long arith_or(ARITH * arith) {
        long long left = arith_and(arith);
        while (arith_match(arith, "||")) {
                bool skip = left != 0;
                if (skip) arith->noeval++;
                long long right = arith_and(arith);
                if (skip) arith->noeval--;
                left = skip ? 1 : (right != 0);
        }
        return left;
}

static long long arith_conditional(ARITH * arith) {
        long long condition = arith_or(arith);
        if (arith_match(arith, "?")) {
                bool take_yes = condition != 0;
                if (!take_yes) arith->noeval++;
                long long yes = arith_assignment(arith);
                if (!take_yes) arith->noeval--;
                if (!arith_match(arith, ":")) {
                        arith->error = true;
                        return 0;
                }
                if (take_yes) arith->noeval++;
                long long no = arith_conditional(arith);
                if (take_yes) arith->noeval--;
                return take_yes ? yes : no;
        }
        return condition;
}

static long long arith_assignment(ARITH * arith) {
        const char * save = arith->cursor;
        const char * name_start;
        size_t name_len;

        if (arith_name(arith, &name_start, &name_len)) {
                arith_ws(arith);
                char op[3]    = {0};
                size_t op_len = 0;
                char c        = arith->cursor[0];
                char n        = arith->cursor[1];

                if (c == '=' && n != '=') {
                        op[0]  = '=';
                        op_len = 1;
                } else if (strchr("+-*/%&|^", c) != NULL && n == '=') {
                        op[0]  = c;
                        op[1]  = '=';
                        op_len = 2;
                } else if ((c == '<' || c == '>') && n == c) {
                        op[0]  = c;
                        op[1]  = c;
                        op_len = 2;
                        if (arith->cursor[2] == '=') {
                                op[2]  = '=';
                                op_len = 3;
                        }
                }
                if (op_len != 0) {
                        arith->cursor += op_len;
                        long long right   = arith_assignment(arith);
                        char * name       = shell_strndup(name_start, name_len);
                        long long current = arith_var_value(name);
                        long long result;
                        switch (op[0]) {
                        case '=':
                                result = right;
                                break;
                        case '+':
                                result = current + right;
                                break;
                        case '-':
                                result = current - right;
                                break;
                        case '*':
                                result = current * right;
                                break;
                        case '/':
                                if (right == 0) {
                                        arith->error = true;
                                        result       = 0;
                                } else
                                        result = current / right;
                                break;
                        case '%':
                                if (right == 0) {
                                        arith->error = true;
                                        result       = 0;
                                } else
                                        result = current % right;
                                break;
                        case '&':
                                result = current & right;
                                break;
                        case '|':
                                result = current | right;
                                break;
                        case '^':
                                result = current ^ right;
                                break;
                        case '<':
                                result = current << right;
                                break;
                        case '>':
                                result = current >> right;
                                break;
                        default:
                                result = right;
                                break;
                        }
                        if (arith->noeval == 0 && !arith_var_set(name, result)) {
                                arith->error           = true;
                                arith_assignment_failed = true;
                        }
                        free(name);
                        return result;
                }
        }
        arith->cursor = save;
        return arith_conditional(arith);
}

static long long arith_expression(ARITH * arith) {
        long long value = arith_assignment(arith);
        while (arith_match(arith, ",")) value = arith_assignment(arith);
        return value;
}

static bool eval_arithmetic(const char * expression, long long * result) {
        ARITH arith = {.cursor = expression, .error = false};
        *result     = arith_expression(&arith);
        arith_ws(&arith);
        if (*arith.cursor != '\0') arith.error = true;
        return !arith.error;
}

static bool arith_expansion_failed;
static bool arith_error_nonfatal;

static bool arithmetic_value(const char * expression, long long * result) {
        if (strpbrk(expression, "$`") == NULL)
                return eval_arithmetic(expression, result);
        STAREA_T * arena = stnew();
        TOKEN_T ctx[5];
        INPUT input = {.source = expression,
                       .cursor = expression,
                       .end    = expression + strlen(expression)};
        bool ok;

        memset(ctx, 0, sizeof(ctx));
        WORD_T * word = parse_arith_word(&input, arena);
        char * expanded =
            word == NULL ? shell_strdup(expression) : render_word(word);
        stdestroy(arena);
        ok = eval_arithmetic(expanded, result);
        free(expanded);
        return ok;
}

static void append_arithmetic(BUF * out, const char * expression) {
        long long result = 0;
        char number[32];

        arith_assignment_failed = false;
        if (!arithmetic_value(expression, &result)) {
                arith_expansion_failed = true;
                if (!arith_assignment_failed)
                        shell_error("invalid arithmetic expression: %s", expression);
                arith_assignment_failed = false;
                if (!arith_error_nonfatal && !shell_interactive && !shell_exit_requested) {
                        shell_exit_requested = true;
                        shell_exit_status    = 2;
                }
                return;
        }
        snprintf(number, sizeof(number), "%lld", result);
        buf_append(out, number);
}

static const char * array_key(const char * name,
                              const char * subscript,
                              char * buffer,
                              size_t cap) {
        long long index;
        if (shellvar_is_assoc(name) || subscript[0] == '\0') return subscript;
        if (arithmetic_value(subscript, &index)) {
                snprintf(buffer, cap, "%lld", index);
                return buffer;
        }
        return subscript;
}

static const char * array_element(const char * name, const char * subscript) {
        materialize_special_arrays(name);
        char buffer[64];
        return shellvar_array_get(
            name, array_key(name, subscript, buffer, sizeof(buffer)));
}

static bool array_set_element(const char * name,
                              const char * subscript,
                              const char * value) {
        char buffer[64];
        return shellvar_array_set(
            name, array_key(name, subscript, buffer, sizeof(buffer)), value);
}

static bool array_unset_element(const char * name, const char * subscript) {
        char buffer[64];
        return shellvar_array_unset(
            name, array_key(name, subscript, buffer, sizeof(buffer)));
}

static bool array_collect_cb(const char * key, const char * value, void * arg) {
        ARGV * argv = arg;
        (void)key;
        argv_push(argv, shell_strdup(value == NULL ? "" : value));
        return true;
}

static void array_values(const char * name, ARGV * out) {
        materialize_special_arrays(name);
        shellvar_array_each(name, array_collect_cb, out);
}

static bool array_key_cb(const char * key, const char * value, void * arg) {
        (void)value;
        argv_push(arg, shell_strdup(key));
        return true;
}

typedef struct {
        const char * prefix;
        size_t len;
        ARGV * out;
} PREFIX_NAMES_T;

static bool prefix_name_cb(const char * name, const char * value, void * arg) {
        PREFIX_NAMES_T * ctx = arg;
        (void)value;
        if (strncmp(name, ctx->prefix, ctx->len) == 0)
                argv_push(ctx->out, shell_strdup(name));
        return true;
}

static void prefix_names(const char * prefix, ARGV * out) {
        PREFIX_NAMES_T ctx = {.prefix = prefix, .len = strlen(prefix), .out = out};
        shellvar_each(prefix_name_cb, &ctx);
}

static void array_keys(const char * name, ARGV * out) {
        materialize_special_arrays(name);
        shellvar_array_each(name, array_key_cb, out);
}

static void array_join(BUF * out, const char * name, char separator) {
        ARGV values = {0};
        array_values(name, &values);
        for (size_t i = 0; i < values.len; i++) {
                if (i != 0 && separator != '\0') buf_putc(out, separator);
                buf_append(out, values.items[i]);
        }
        argv_free(&values);
}

static void slice_argv(ARGV *all, const char *slice_text, ARGV *out) {
        const char *colon = strchr(slice_text, ':');
        char *offset_text = colon == NULL
                                ? shell_strdup(slice_text)
                                : shell_strndup(slice_text, (size_t)(colon - slice_text));
        char *length_text = colon == NULL ? NULL : shell_strdup(colon + 1);
        long long offset = 0, length = 0;
        long long n = (long long)all->len;

        (void)arithmetic_value(offset_text, &offset);
        long long start = offset < 0 ? n + offset : offset;
        if (start < 0) start = 0;
        if (start > n) start = n;
        long long count;
        if (length_text != NULL && length_text[0] != '\0') {
                (void)arithmetic_value(length_text, &length);
                count = length;
        } else {
                count = n - start;
        }
        if (count < 0) {
                long long end = n + count;
                count = end - start;
                if (count < 0)
                        count = 0;
        }
        if (start + count > n)
                count = n - start;
        for (long long i = 0; i < count; i++)
                argv_push(out, shell_strdup(all->items[start + i]));
        free(offset_text);
        free(length_text);
}

typedef struct procfile_entry {
        int fd;
        struct procfile_entry * next;
} PROCFILE_ENTRY_T;

static PROCFILE_ENTRY_T * procfile_entries;

static void procfile_add(int fd) {
        PROCFILE_ENTRY_T * entry = mem_alloc(sizeof(*entry));
        entry->fd                = fd;
        entry->next              = procfile_entries;
        procfile_entries         = entry;
}

static void procfile_close_all(void) {
        while (procfile_entries != NULL) {
                PROCFILE_ENTRY_T * next = procfile_entries->next;
                close(procfile_entries->fd);
                free(procfile_entries);
                procfile_entries = next;
        }
}

static char * make_procsub(COMMAND_T * cmd, bool input) {
        int fds[2];
        if (pipe(fds) == -1) {
                shell_error("pipe: %s", strerror(errno));
                return shell_strdup("");
        }
        fflush(NULL);
        pid_t pid = fork();
        if (pid == -1) {
                close(fds[0]);
                close(fds[1]);
                return shell_strdup("");
        }
        if (pid == 0) {
                /* Double fork so the shell never has to wait for the process
                   substitution. */
                pid_t grandchild = fork();
                if (grandchild != 0) _exit(0);
                job_handoff_suppressed = true;
                bash_subshell_level++;
                traps_reset_in_child();
                if (input) {
                        if (dup2(fds[1], STDOUT_FILENO) == -1) _exit(1);
                } else {
                        if (dup2(fds[0], STDIN_FILENO) == -1) _exit(1);
                }
                close(fds[0]);
                close(fds[1]);
                int status = cmd == NULL ? 0 : selsh_operate(cmd);
                fflush(NULL);
                _exit(status);
        }
        (void)waitpid(pid, NULL, 0); /* reap the intermediate child */
        int keep;
        if (input) {
                close(fds[1]);
                keep = fds[0];
        } else {
                close(fds[0]);
                keep = fds[1];
        }
        procfile_add(keep);
        char path[64];
        if (access("/dev/fd", F_OK) == 0)
                snprintf(path, sizeof(path), "/dev/fd/%d", keep);
        else
                snprintf(path, sizeof(path), "/proc/self/fd/%d", keep);
        return shell_strdup(path);
}

static char * tilde_value(const char * prefix) {
        const char * value = NULL;
        if (prefix == NULL) {
                value = shellvar_get("HOME");
        } else if (strcmp(prefix, "+") == 0) {
                value = shellvar_get("PWD");
        } else if (strcmp(prefix, "-") == 0) {
                value = shellvar_get("OLDPWD");
        } else {
                struct passwd * user = getpwnam(prefix);
                if (user != NULL) value = user->pw_dir;
        }
        if (value != NULL) return shell_strdup(value);
        BUF out;
        buf_init(&out);
        buf_putc(&out, '~');
        if (prefix != NULL) buf_append(&out, prefix);
        return buf_steal(&out);
}

static char * shell_quote_string(const char * text) {
        if (text[0] == '\0') return shell_strdup("''");
        bool safe = true;
        for (const char * p = text; *p != '\0'; p++) {
                if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')
                      || (*p >= '0' && *p <= '9') || *p == '_' || *p == '.'
                      || *p == '/' || *p == '-' || *p == ':'))
                        safe = false;
        }
        if (safe)
                return shell_strdup(text);
        bool needs_quotes = false;
        for (const char * p = text; *p != '\0'; p++) {
                unsigned char c = (unsigned char)*p;
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c < 32
                    || c == 127)
                        needs_quotes = true;
        }
        BUF out;
        buf_init(&out);
        if (!needs_quotes) {
                for (const char * p = text; *p != '\0'; p++) {
                        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')
                              || (*p >= '0' && *p <= '9') || *p == '_'
                              || *p == '.' || *p == '/' || *p == '-'
                              || *p == ':'))
                                buf_putc(&out, '\\');
                        buf_putc(&out, *p);
                }
                return buf_steal(&out);
        }
        buf_putc(&out, '\'');
        for (const char * p = text; *p != '\0'; p++) {
                if (*p == '\'')
                        buf_append(&out, "'\\''");
                else
                        buf_putc(&out, *p);
        }
        buf_putc(&out, '\'');
        return buf_steal(&out);
}

static char * render_word(const WORD_T * word) {
        BUF out;

        buf_init(&out);
        if (word == NULL) return buf_steal(&out);

        for (WE_T * element = word->elements; element != NULL;
             element        = element->next) {
                switch (element->type) {
                case WE_LITERAL:
                        buf_append(&out, element->data.literal);
                        break;
                case WE_VAR: {
                        char scratch[1024];
                        char * operand = NULL;
                        char * name;
                        const char * value;
                        bool colon;
                        bool trigger;

                        if (element->sub_op == V_NONE ||
                            element->sub_op == V_LEN) {
                                name =
                                    render_word(&element->data.var_simple.name);
                        } else {
                                name =
                                    render_word(&element->data.var_word.name);
                                operand = render_word_list(
                                    element->data.var_word.words);
                        }
                        value = lookup_var(name, scratch, sizeof(scratch));
                        colon =
                            (element->flags & (WE_FLAGS)WE_F_PARAM_COLON) != 0;
                        trigger = colon ? (value == NULL || value[0] == '\0')
                                        : (value == NULL);

                        switch (element->sub_op) {
                        case V_NONE:
                                append_var(&out, name);
                                break;
                        case V_LEN: {
                                char number[32];
                                if (value == NULL && opt_nounset) {
                                        shell_error("%s: parameter not set",
                                                    name);
                                        if (!shell_exit_requested) {
                                                shell_exit_requested = true;
                                                shell_exit_status    = 2;
                                        }
                                        break;
                                }
                                snprintf(number,
                                         sizeof(number),
                                         "%zu",
                                         value == NULL ? 0 : strlen(value));
                                buf_append(&out, number);
                                break;
                        }
                        case V_DEFAULT:
                                buf_append(
                                    &out,
                                    trigger ? (operand == NULL ? "" : operand)
                                            : value);
                                break;
                        case V_ASSIGN:
                                if (trigger) {
                                        const char * assigned =
                                            operand == NULL ? "" : operand;
                                        if (env_name_valid(name))
                                                shell_setenv(name, assigned, 1);
                                        buf_append(&out, assigned);
                                } else {
                                        buf_append(&out, value);
                                }
                                break;
                        case V_ERROR:
                                if (trigger) {
                                        shell_error(
                                            "%s: %s",
                                            name,
                                            operand != NULL &&
                                                    operand[0] != '\0'
                                                ? operand
                                                : "parameter null or not set");
                                        if (!shell_interactive &&
                                            !shell_exit_requested) {
                                                shell_exit_requested = true;
                                                shell_exit_status    = 2;
                                        }
                                } else {
                                        buf_append(&out, value);
                                }
                                break;
                        case V_ALT:
                                if (!trigger)
                                        buf_append(&out,
                                                   operand == NULL ? ""
                                                                   : operand);
                                break;
                        case V_INDIRECT: {
                                char * inner =
                                    render_word(&element->data.var_simple.name);
                                char indirect_scratch[1024];
                                const char * target =
                                    lookup_var(inner,
                                               indirect_scratch,
                                               sizeof(indirect_scratch));
                                const char * nameref_raw =
                                    shellvar_is_nameref(inner)
                                        ? shellvar_nameref_value(inner)
                                        : NULL;
                                if (nameref_raw != NULL)
                                        append_var(&out, nameref_raw);
                                else if (target != NULL)
                                        append_var(&out, target);
                                free(inner);
                                break;
                        }
                        case V_CASE: {
                                if (value == NULL)
                                        break;
                                bool all = (element->flags & (WE_FLAGS)WE_F_PARAM_LONG) != 0;
                                bool upper = (element->flags & (WE_FLAGS)WE_F_CASE_UPPER) != 0;
                                char * pat = NULL;
                                if (element->data.var_word.words != NULL) {
                                        char * raw = render_word_list(
                                            element->data.var_word.words);
                                        pat = expand_text(raw);
                                        free(raw);
                                }
                                char * result = shell_strdup(value);
                                for (size_t i = 0; result[i] != '\0'; i++) {
                                        bool selected = i == 0 || all;
                                        if (selected && pat != NULL && pat[0] != '\0') {
                                                char one[2] = {result[i], '\0'};
                                                selected = fnmatch(pat, one, 0) == 0;
                                        }
                                        if (!all && i > 0)
                                                selected = false;
                                        if (selected)
                                                result[i] = upper ? (char)toupper((unsigned char)result[i])
                                                                  : (char)tolower((unsigned char)result[i]);
                                }
                                buf_append(&out, result);
                                free(pat);
                                free(result);
                                break;
                        }
                        case V_TRANSFORM: {
                                char * operand = render_word_list(element->data.var_word.words);
                                char letter = operand == NULL || operand[0] == '\0' ? 'Q' : operand[0];
                                const char * text = value == NULL ? "" : value;
                                char * result = NULL;
                                switch (letter) {
                                case 'Q':
                                        result = shell_quote_string(text);
                                        break;
                                case 'U':
                                case 'u':
                                case 'L': {
                                        result = shell_strdup(text);
                                        for (size_t i = 0; result[i] != '\0'; i++) {
                                                if (letter == 'L')
                                                        result[i] = (char)tolower((unsigned char)result[i]);
                                                else if (i == 0 || letter == 'U')
                                                        result[i] = (char)toupper((unsigned char)result[i]);
                                        }
                                        break;
                                }
                                case 'P':
                                        result = selsh_expand_prompt(text);
                                        break;
                                case 'E': {
                                        BUF decoded;
                                        bool stop = false;
                                        buf_init(&decoded);
                                        append_escaped(&decoded, text, &stop);
                                        result = buf_steal(&decoded);
                                        break;
                                }
                                case 'A': {
                                        BUF decl;
                                        buf_init(&decl);
                                        buf_append(&decl, "declare -");
                                        if (shellvar_is_exported(name)) buf_putc(&decl, 'x');
                                        if (shellvar_is_readonly(name)) buf_putc(&decl, 'r');
                                        if (shellvar_is_array(name))
                                                buf_putc(&decl, shellvar_is_assoc(name) ? 'A' : 'a');
                                        buf_putc(&decl, ' ');
                                        buf_append(&decl, name);
                                        if (value != NULL) {
                                                buf_append(&decl, "=\"");
                                                for (const char * q = text; *q; q++) {
                                                        if (*q == '"' || *q == '\\' || *q == '$' || *q == '`')
                                                                buf_putc(&decl, '\\');
                                                        buf_putc(&decl, *q);
                                                }
                                                buf_putc(&decl, '"');
                                        }
                                        result = buf_steal(&decl);
                                        break;
                                }
                                case 'a': {
                                        BUF attrs;
                                        buf_init(&attrs);
                                        if (shellvar_is_array(name))
                                                buf_putc(&attrs, shellvar_is_assoc(name) ? 'A' : 'a');
                                        if (shellvar_is_exported(name)) buf_putc(&attrs, 'x');
                                        if (shellvar_is_readonly(name)) buf_putc(&attrs, 'r');
                                        result = buf_steal(&attrs);
                                        break;
                                }
                                default:
                                        result = shell_strdup(text);
                                        break;
                                }
                                buf_append(&out, result);
                                free(result);
                                free(operand);
                                break;
                        }
                        case V_PREFIX_NAMES: {
                                char *subscript = render_word_list(
                                    element->data.var_word.words);
                                ARGV names = {0};
                                if (shellvar_is_array(name))
                                        array_keys(name, &names);
                                else
                                        prefix_names(name, &names);
                                const char * ifs = shellvar_get("IFS");
                                char separator = subscript[0] == '@'
                                                     ? ' '
                                                     : (ifs == NULL ? ' ' : ifs[0]);
                                for (size_t i = 0; i < names.len; i++) {
                                        if (i != 0 && separator != '\0')
                                                buf_putc(&out, separator);
                                        buf_append(&out, names.items[i]);
                                }
                                argv_free(&names);
                                free(subscript);
                                break;
                        }
                        case V_ARRAY_SLICE: {
                                WORD_T subword = {0};
                                subword.elements = element->data.var_pair.a;
                                char *subscript = render_word(&subword);
                                ARGV all = {0};
                                ARGV sliced = {0};
                                array_values(name, &all);
                                const char *slice = element->data.var_pair.b == NULL
                                                        ? ""
                                                        : element->data.var_pair.b->data.literal;
                                slice_argv(&all, slice, &sliced);
                                const char *ifs = shellvar_get("IFS");
                                char separator = subscript[0] == '*' ? (ifs == NULL ? ' ' : ifs[0]) : ' ';
                                for (size_t i = 0; i < sliced.len; i++) {
                                        if (i != 0 && separator != '\0')
                                                buf_putc(&out, separator);
                                        buf_append(&out, sliced.items[i]);
                                }
                                argv_free(&all);
                                argv_free(&sliced);
                                free(subscript);
                                break;
                        }
                        case V_ARRAY_KEYS: {
                                char * subscript = render_word_list(
                                    element->data.var_word.words);
                                ARGV keys        = {0};
                                const char * ifs = shellvar_get("IFS");
                                char separator =
                                    subscript[0] == '*'
                                        ? (ifs == NULL ? ' ' : ifs[0])
                                        : ' ';
                                array_keys(name, &keys);
                                for (size_t i = 0; i < keys.len; i++) {
                                        if (i != 0 && separator != '\0')
                                                buf_putc(&out, separator);
                                        buf_append(&out, keys.items[i]);
                                }
                                argv_free(&keys);
                                free(subscript);
                                break;
                        }
                        case V_ARRAY:
                        case V_ARRAY_LEN: {
                                char * subscript = render_word_list(
                                    element->data.var_word.words);
                                if (element->sub_op == V_ARRAY_LEN) {
                                        materialize_special_arrays(name);
                                        size_t length;
                                        char number[32];
                                        if (strcmp(subscript, "@") == 0 ||
                                            strcmp(subscript, "*") == 0) {
                                                length =
                                                    shellvar_array_count(name);
                                        } else {
                                                const char * v = array_element(
                                                    name, subscript);
                                                length =
                                                    v == NULL ? 0 : strlen(v);
                                        }
                                        snprintf(number,
                                                 sizeof(number),
                                                 "%zu",
                                                 length);
                                        buf_append(&out, number);
                                } else if (strcmp(subscript, "@") == 0 ||
                                           strcmp(subscript, "*") == 0) {
                                        const char * ifs = shellvar_get("IFS");
                                        char separator =
                                            subscript[0] == '*'
                                                ? (ifs == NULL ? ' ' : ifs[0])
                                                : ' ';
                                        array_join(&out, name, separator);
                                } else {
                                        const char * v =
                                            array_element(name, subscript);
                                        if (v != NULL) buf_append(&out, v);
                                }
                                free(subscript);
                                break;
                        }
                        case V_PATSUBST: {
                                if (value == NULL) break;
                                char * raw = render_word_list(
                                    element->data.var_word.words);
                                char * expanded = expand_text(raw);
                                char * slash    = NULL;
                                for (char * q = expanded; *q != '\0'; q++) {
                                        if (*q == '\\' && q[1] != '\0') {
                                                q++;
                                                continue;
                                        }
                                        if (*q == '/') {
                                                slash = q;
                                                break;
                                        }
                                }
                                char * pat =
                                    slash == NULL
                                        ? shell_strdup(expanded)
                                        : shell_strndup(
                                              expanded,
                                              (size_t)(slash - expanded));
                                const char * rep =
                                    slash == NULL ? "" : slash + 1;
                                char * result = pattern_substitute(
                                    value,
                                    pat,
                                    rep,
                                    (element->flags &
                                     (WE_FLAGS)WE_F_PARAM_LONG) != 0);
                                buf_append(&out, result);
                                free(result);
                                free(pat);
                                free(expanded);
                                free(raw);
                                break;
                        }
                        case V_SUBSTR: {
                                const char * offset_text =
                                    element->data.var_pair.a == NULL
                                        ? "0"
                                        : element->data.var_pair.a->data
                                              .literal;
                                const char * length_text =
                                    element->data.var_pair.b == NULL
                                        ? NULL
                                        : element->data.var_pair.b->data
                                              .literal;
                                long long offset = 0;
                                long long length = 0;
                                long long value_len =
                                    value == NULL ? 0
                                                  : (long long)strlen(value);
                                if (offset_text[0] == '\0') offset_text = "0";
                                if (!arithmetic_value(offset_text, &offset)) {
                                        shell_error(
                                            "invalid substring offset: %s",
                                            offset_text);
                                        break;
                                }
                                long long start =
                                    offset < 0 ? value_len + offset : offset;
                                if (start < 0) start = 0;
                                if (start > value_len) start = value_len;
                                long long count;
                                if (length_text != NULL &&
                                    length_text[0] != '\0') {
                                        if (!arithmetic_value(length_text,
                                                              &length)) {
                                                shell_error("invalid substring "
                                                            "length: %s",
                                                            length_text);
                                                break;
                                        }
                                        count = length;
                                } else {
                                        count = value_len - start;
                                }
                                if (count < 0) {
                                        long long end = value_len + count;
                                        count         = end - start;
                                        if (count < 0) count = 0;
                                }
                                if (start + count > value_len)
                                        count = value_len - start;
                                char * piece = shell_strndup(
                                    value == NULL ? "" : value + start,
                                    (size_t)count);
                                buf_append(&out, piece);
                                free(piece);
                                break;
                        }
                        case V_PREFIX:
                                if (value != NULL) {
                                        char * result = remove_prefix(
                                            value,
                                            operand == NULL ? "" : operand,
                                            (element->flags &
                                             (WE_FLAGS)WE_F_PARAM_LONG) != 0);
                                        buf_append(&out, result);
                                        free(result);
                                }
                                break;
                        case V_SUFFIX:
                                if (value != NULL) {
                                        char * result = remove_suffix(
                                            value,
                                            operand == NULL ? "" : operand,
                                            (element->flags &
                                             (WE_FLAGS)WE_F_PARAM_LONG) != 0);
                                        buf_append(&out, result);
                                        free(result);
                                }
                                break;
                        default:
                                shell_error(
                                    "parameter expansion is not supported");
                                break;
                        }
                        free(name);
                        free(operand);
                        break;
                }
                case WE_CMDSUBST:
                        if (element->data.cmd != NULL) {
                                char * result =
                                    capture_command(element->data.cmd);
                                buf_append(&out, result);
                                free(result);
                        }
                        break;
                case WE_ARITH:
                        if (element->data.arith != NULL &&
                            element->data.arith->type == WE_LITERAL)
                                append_arithmetic(
                                    &out, element->data.arith->data.literal);
                        else
                                shell_error(
                                    "unsupported arithmetic expression");
                        break;
                case WE_PROCFIL: {
                        char * path = make_procsub(element->data.procsub.cmd,
                                                   element->data.procsub.input);
                        buf_append(&out, path);
                        free(path);
                        break;
                }
                case WE_ARRAY: {
                        char * name = render_word(&element->data.array.name);
                        buf_append(&out, name);
                        free(name);
                        break;
                }
                case WE_TILDE: {
                        char * home = tilde_value(element->data.prefix);
                        buf_append(&out, home);
                        free(home);
                        break;
                }
                }
        }
        return buf_steal(&out);
}

static char * render_word_list(WORD_LIST_T * words) {
        BUF out;
        buf_init(&out);
        for (WORD_LIST_T * word = words; word != NULL; word = word->next) {
                char * text = render_word(&word->word);
                if (out.len > 0) buf_putc(&out, ' ');
                buf_append(&out, text);
                free(text);
        }
        return buf_steal(&out);
}

static STAREA_T * scratch_arena;

static char * expand_text(const char * text) {
        TOKEN_T ctx[5];
        INPUT input = {
            .source = text, .cursor = text, .end = text + strlen(text)};
        char * result;

        if (scratch_arena == NULL)
                scratch_arena = stnew();
        STCHECKPOINT_T checkpoint = stcheckpoint(scratch_arena);
        memset(ctx, 0, sizeof(ctx));
        WORD_T * word = parse_arith_word(&input, scratch_arena);
        result        = word == NULL ? shell_strdup(text) : render_word(word);
        strewind(scratch_arena, checkpoint);
        return result;
}

static bool arith_words(WORD_LIST_T * words, long long * result) {
        BUF expression;
        bool ok;

        buf_init(&expression);
        for (WORD_LIST_T * word = words; word != NULL; word = word->next) {
                char * text = render_word(&word->word);
                if (expression.len > 0) buf_putc(&expression, ' ');
                buf_append(&expression, text);
                free(text);
        }
        ok = arithmetic_value(expression.data, result);
        free(expression.data);
        return ok;
}

/* ── word expansion with POSIX field splitting ── */

static const char * ifs_value(void) {
        const char * ifs = shellvar_get("IFS");
        return ifs == NULL ? " \t\n" : ifs;
}

static size_t mb_char_len(const char * p) {
        mbstate_t state;
        memset(&state, 0, sizeof(state));
        size_t n = mbrlen(p, MB_CUR_MAX, &state);
        return (n == (size_t)-1 || n == (size_t)-2 || n == 0) ? 1 : n;
}

/* If p begins with an IFS character, return its byte length and whether it is
   IFS white space. */
static bool
ifs_char_at(const char * p, const char * ifs, size_t * len, bool * whitespace) {
        size_t plen = mb_char_len(p);
        *len        = plen;
        *whitespace = false;
        for (const char * q = ifs; *q != '\0';) {
                size_t qlen = mb_char_len(q);
                if (qlen == plen && memcmp(q, p, plen) == 0) {
                        *whitespace = plen == 1 &&
                                      (*p == ' ' || *p == '\t' || *p == '\n');
                        return true;
                }
                q += qlen;
        }
        return false;
}

typedef struct {
        char ** values;
        char ** patterns;
        size_t len;
        size_t cap;
} FIELDS;

static void fields_push(FIELDS * fields, BUF * value, BUF * pattern) {
        if (fields->len == fields->cap) {
                size_t cap = fields->cap == 0 ? 8 : fields->cap * 2;
                fields->values =
                    mem_realloc(fields->values, cap * sizeof(*fields->values));
                fields->patterns = mem_realloc(fields->patterns,
                                               cap * sizeof(*fields->patterns));
                fields->cap      = cap;
        }
        char * stored_value = buf_steal(value);
        char * stored_pattern = buf_steal(pattern);
        if (stored_pattern != NULL && strcmp(stored_value, stored_pattern) == 0) {
                free(stored_pattern);
                stored_pattern = NULL;
        }
        fields->values[fields->len] = stored_value;
        fields->patterns[fields->len] = stored_pattern;
        fields->len++;
        buf_init(value);
        buf_init(pattern);
}

static void pattern_append(BUF * pattern, const char * text, bool quote_meta) {
        for (const char * p = text; *p != '\0'; p++) {
                if (quote_meta && strchr("*?[]{}\\", *p) != NULL)
                        buf_putc(pattern, '\\');
                buf_putc(pattern, *p);
        }
}

static bool pattern_has_meta(const char * pattern) {
        for (const char * p = pattern; *p != '\0'; p++) {
                if (*p == '\\') {
                        if (p[1] != '\0') p++;
                        continue;
                }
                if (*p == '*' || *p == '?' || *p == '[') return true;
        }
        return false;
}

static void append_split(FIELDS * fields,
                         BUF * current,
                         BUF * pattern,
                         const char * text,
                         bool quoted,
                         const char * ifs,
                         bool * keep_empty) {
        if (quoted) {
                buf_append(current, text);
                pattern_append(pattern, text, true);
                *keep_empty = true;
                return;
        }
        for (const char * p = text; *p != '\0';) {
                size_t len;
                bool whitespace;
                if (!ifs_char_at(p, ifs, &len, &whitespace)) {
                        buf_append_n(current, p, len);
                        buf_append_n(pattern, p, len);
                        p += len;
                        continue;
                }
                if (whitespace) {
                        const char * q = p;
                        size_t qlen;
                        bool qws;
                        while (*q != '\0' && ifs_char_at(q, ifs, &qlen, &qws) &&
                               qws)
                                q += qlen;
                        if (*q != '\0' && ifs_char_at(q, ifs, &qlen, &qws)) {
                                p = q; /* whitespace belongs to the following
                                        * non-ws delimiter
                                        */
                        } else {
                                if (current->len > 0)
                                        fields_push(fields, current, pattern);
                                p = q;
                                continue;
                        }
                }
                (void)ifs_char_at(p, ifs, &len, &whitespace);
                fields_push(fields, current, pattern); /* non-ws delimiter */
                p += len;
        }
}

static void append_positional(FIELDS * fields,
                              BUF * current,
                              BUF * pattern,
                              bool quoted,
                              const char * ifs,
                              bool * keep_empty,
                              bool star) {
        if (star && quoted) {
                BUF joined;
                buf_init(&joined);
                char sep = ifs[0];
                for (size_t i = 0; i < shell_positional_count; i++) {
                        if (i != 0 && sep != '\0') buf_putc(&joined, sep);
                        buf_append(&joined, shell_positional[i]);
                }
                append_split(fields,
                             current,
                             pattern,
                             joined.data,
                             quoted,
                             ifs,
                             keep_empty);
                free(joined.data);
                return;
        }
        if (quoted) {
                if (shell_positional_count == 0)
                        return; /* "$@" with no parameters yields no field */
                for (size_t i = 0; i < shell_positional_count; i++) {
                        if (i != 0) fields_push(fields, current, pattern);
                        buf_append(current, shell_positional[i]);
                        pattern_append(pattern, shell_positional[i], true);
                }
                *keep_empty = true;
                return;
        }
        /* Unquoted $@ and $*: each parameter starts a new field, then splits.
         */
        for (size_t i = 0; i < shell_positional_count; i++) {
                if (i != 0 && current->len > 0)
                        fields_push(fields, current, pattern);
                append_split(fields,
                             current,
                             pattern,
                             shell_positional[i],
                             false,
                             ifs,
                             keep_empty);
        }
}

static void expand_word_argv(const WORD_T * word, ARGV * argv);

static void
masked_append(BUF * text, BUF * mask, const char * value, bool quoted) {
        size_t len = strlen(value);
        buf_append_n(text, value, len);
        for (size_t i = 0; i < len; i++) buf_putc(mask, quoted ? '1' : '0');
}

static void expand_word_masked(const WORD_T * word,
                               BUF * text,
                               BUF * mask,
                               bool * keep_empty) {
        if (word == NULL) return;
        if (word->elements == NULL && (word->flags & WE_F_QUOTED) != 0) {
                *keep_empty = true;
                return;
        }
        for (WE_T * element = word->elements; element != NULL;
             element        = element->next) {
                bool quoted = (element->flags & (WE_FLAGS)WE_F_QUOTED) != 0;

                switch (element->type) {
                case WE_LITERAL:
                        masked_append(
                            text, mask, element->data.literal, quoted);
                        *keep_empty = true;
                        break;
                case WE_VAR: {
                        WE_T single  = *element;
                        single.next  = NULL;
                        WORD_T whole = {.elements = &single, .flags = 0};
                        char * value = render_word(&whole);
                        masked_append(text, mask, value, quoted);
                        free(value);
                        break;
                }
                case WE_CMDSUBST: {
                        char * value = capture_command(element->data.cmd);
                        masked_append(text, mask, value, quoted);
                        free(value);
                        break;
                }
                case WE_ARITH: {
                        BUF number;
                        buf_init(&number);
                        if (element->data.arith != NULL &&
                            element->data.arith->type == WE_LITERAL)
                                append_arithmetic(
                                    &number, element->data.arith->data.literal);
                        masked_append(text, mask, number.data, quoted);
                        free(number.data);
                        break;
                }
                case WE_PROCFIL: {
                        char * path = make_procsub(element->data.procsub.cmd,
                                                   element->data.procsub.input);
                        masked_append(text, mask, path, true);
                        free(path);
                        break;
                }
                case WE_ARRAY: {
                        char * name = render_word(&element->data.array.name);
                        masked_append(text, mask, name, true);
                        free(name);
                        break;
                }
                case WE_TILDE: {
                        char * home = tilde_value(element->data.prefix);
                        masked_append(text, mask, home, true);
                        free(home);
                        break;
                }
                }
        }
}

static bool masked_sep_at(const char * p,
                          const char * mask,
                          const char * ifs,
                          size_t * len,
                          bool * whitespace) {
        size_t l;
        bool ws;
        if (!ifs_char_at(p, ifs, &l, &ws)) {
                *len = mb_char_len(p);
                return false;
        }
        for (size_t i = 0; i < l; i++) {
                if (mask[i] != '0') {
                        *len = l;
                        return false; /* quoted => not a separator */
                }
        }
        *len        = l;
        *whitespace = ws;
        return true;
}

static void append_masked_split(FIELDS * fields,
                                BUF * current,
                                BUF * pattern,
                                const char * text,
                                const char * mask,
                                const char * ifs) {
        for (const char * p = text; *p != '\0';) {
                size_t len;
                bool whitespace;
                if (!masked_sep_at(p, mask, ifs, &len, &whitespace)) {
                        for (size_t i = 0; i < len; i++) {
                                buf_putc(current, p[i]);
                                if (mask[i] != '0' &&
                                    strchr("*?[]\\", p[i]) != NULL)
                                        buf_putc(pattern, '\\');
                                buf_putc(pattern, p[i]);
                        }
                        p += len;
                        mask += len;
                        continue;
                }
                if (whitespace) {
                        const char * q  = p;
                        const char * qm = mask;
                        size_t qlen;
                        bool qws;
                        while (*q != '\0' &&
                               masked_sep_at(q, qm, ifs, &qlen, &qws) && qws) {
                                q += qlen;
                                qm += qlen;
                        }
                        if (*q != '\0' &&
                            masked_sep_at(q, qm, ifs, &qlen, &qws)) {
                                p    = q;
                                mask = qm;
                        } else {
                                if (current->len > 0)
                                        fields_push(fields, current, pattern);
                                p    = q;
                                mask = qm;
                                continue;
                        }
                }
                (void)masked_sep_at(p, mask, ifs, &len, &whitespace);
                fields_push(fields, current, pattern);
                p += len;
                mask += len;
        }
}

static void append_operand_words(FIELDS * fields,
                                 BUF * current,
                                 BUF * pattern,
                                 WORD_LIST_T * words,
                                 bool * keep_empty,
                                 bool outer_quoted) {
        BUF text;
        BUF mask;
        bool first = true;

        buf_init(&text);
        buf_init(&mask);
        for (WORD_LIST_T * word = words; word != NULL; word = word->next) {
                if (!first) {
                        buf_putc(&text, ' ');
                        buf_putc(&mask, '0');
                }
                expand_word_masked(&word->word, &text, &mask, keep_empty);
                first = false;
        }
        if (outer_quoted) {
                buf_append(current, text.data);
                pattern_append(pattern, text.data, true);
                *keep_empty = true;
        } else {
                append_masked_split(fields,
                                    current,
                                    pattern,
                                    text.data,
                                    mask.data,
                                    ifs_value());
        }
        free(text.data);
        free(mask.data);
}

/* ── brace expansion ── */

static void
brace_push_literal(FIELDS * out, const char * value, const char * pattern) {
        BUF v, pat;
        buf_init(&v);
        buf_init(&pat);
        buf_append(&v, value);
        buf_append(&pat, pattern);
        fields_push(out, &v, &pat);
}

static char * range_alternative(long long number, int width, bool pad) {
        char buffer[64];
        if (pad)
                snprintf(buffer, sizeof(buffer), "%0*lld", width, number);
        else
                snprintf(buffer, sizeof(buffer), "%lld", number);
        return shell_strdup(buffer);
}

static char * char_alternative(long long number) {
        char buffer[2] = {(char)number, '\0'};
        return shell_strdup(buffer);
}

static bool parse_range_alternative(const char * text,
                                    size_t len,
                                    bool * is_char,
                                    long long * value) {
        char * copy      = shell_strndup(text, len);
        char * end       = NULL;
        long long number = strtoll(copy, &end, 10);
        bool ok          = end != copy && *end == '\0';
        if (ok) {
                *is_char = false;
                *value   = number;
                free(copy);
                return true;
        }
        if (len == 1) {
                *is_char = true;
                *value   = (unsigned char)text[0];
                free(copy);
                return true;
        }
        free(copy);
        return false;
}

static char ** range_expand(const char * inner, size_t len, size_t * count) {
        const char * parts[3];
        size_t lengths[3];
        size_t nparts      = 0;
        const char * start = inner;
        for (size_t i = 0; i <= len; i++) {
                if (i == len ||
                    (inner[i] == '.' && i + 1 < len && inner[i + 1] == '.')) {
                        if (nparts < 3) {
                                parts[nparts]   = start;
                                lengths[nparts] = (size_t)(inner + i - start);
                                nparts++;
                        }
                        if (i == len) break;
                        i++;
                        start = inner + i + 1;
                }
        }
        if (nparts < 2) return NULL;

        bool start_char, end_char, step_char = false;
        long long first, last, step          = 0;
        if (!parse_range_alternative(
                parts[0], lengths[0], &start_char, &first) ||
            !parse_range_alternative(parts[1], lengths[1], &end_char, &last))
                return NULL;
        if (start_char != end_char) return NULL;
        if (nparts == 3) {
                if (!parse_range_alternative(
                        parts[2], lengths[2], &step_char, &step) ||
                    step_char)
                        return NULL;
        }
        if (step == 0) step = first <= last ? 1 : -1;
        if (step < 0) step = -step;
        if (first > last) step = -step;

        bool pad  = false;
        int width = 0;
        if (!start_char) {
                for (size_t i = 0; i < 2; i++) {
                        const char * t = parts[i];
                        size_t l       = lengths[i];
                        size_t digits  = 0;
                        bool zero      = false;
                        for (size_t j = 0; j < l; j++) {
                                if (t[j] == '-' || t[j] == '+') continue;
                                digits++;
                                if (t[j] == '0' && digits == 1 && l > 1)
                                        zero = true;
                        }
                        if (zero) pad = true;
                        if ((int)digits > width) width = (int)digits;
                }
        }

        size_t capacity = 8, used = 0;
        char ** items = mem_alloc(capacity * sizeof(*items));
        for (long long v = first; (step > 0) ? v <= last : v >= last;
             v += step) {
                if (used == capacity) {
                        capacity *= 2;
                        items = mem_realloc(items, capacity * sizeof(*items));
                }
                items[used++] = start_char ? char_alternative(v)
                                           : range_alternative(v, width, pad);
                if (used > 10000) break;
        }
        *count = used;
        return items;
}

static void brace_expand_one(const char * value,
                             const char * pattern,
                             FIELDS * out,
                             int depth) {
        if (pattern == NULL)
                pattern = value;
        size_t len           = strlen(value);
        unsigned char * mask = NULL;
        size_t * patpos      = NULL;
        size_t open = SIZE_MAX, close = 0;

        if (depth > 16 || len == 0) {
                brace_push_literal(out, value, pattern);
                return;
        }
        mask   = malloc(len);
        patpos = malloc((len + 1) * sizeof(*patpos));
        if (mask == NULL || patpos == NULL) {
                free(mask);
                free(patpos);
                brace_push_literal(out, value, pattern);
                return;
        }
        size_t pi = 0;
        for (size_t i = 0; i < len; i++) {
                patpos[i] = pi;
                if (pattern[pi] == '\\' && pattern[pi + 1] == value[i]) {
                        mask[i] = 1;
                        pi += 2;
                } else {
                        mask[i] = 0;
                        pi++;
                }
        }
        patpos[len] = pi;

        int braces = 0;
        for (size_t i = 0; i < len; i++) {
                if (mask[i]) continue;
                if (value[i] == '{') {
                        if (braces == 0) open = i;
                        braces++;
                } else if (value[i] == '}' && braces > 0) {
                        braces--;
                        if (braces == 0) {
                                close = i;
                                break;
                        }
                }
        }
        if (open == SIZE_MAX) {
                free(mask);
                free(patpos);
                brace_push_literal(out, value, pattern);
                return;
        }

        bool has_comma = false;
        bool has_range = false;
        int nested     = 0;
        for (size_t i = open + 1; i < close; i++) {
                if (mask[i]) continue;
                if (value[i] == '{')
                        nested++;
                else if (value[i] == '}')
                        nested--;
                else if (nested == 0 && value[i] == ',')
                        has_comma = true;
                else if (nested == 0 && value[i] == '.' && i + 1 < close &&
                         value[i + 1] == '.')
                        has_range = true;
        }
        if (!has_comma && !has_range) {
                free(mask);
                free(patpos);
                brace_push_literal(out, value, pattern);
                return;
        }

        /* Alternatives: comma-separated pieces, or one numeric/char range. */
        char ** alternatives     = NULL;
        size_t alternative_count = 0;
        if (has_comma) {
                size_t capacity = 8;
                alternatives    = mem_alloc(capacity * sizeof(*alternatives));
                size_t start    = open + 1;
                int level       = 0;
                for (size_t i = open + 1; i <= close; i++) {
                        bool cut = i == close;
                        if (!cut && !mask[i]) {
                                if (value[i] == '{')
                                        level++;
                                else if (value[i] == '}')
                                        level--;
                                else if (value[i] == ',' && level == 0)
                                        cut = true;
                        }
                        if (cut) {
                                if (alternative_count == capacity) {
                                        capacity *= 2;
                                        alternatives = mem_realloc(
                                            alternatives,
                                            capacity * sizeof(*alternatives));
                                }
                                alternatives[alternative_count++] =
                                    shell_strndup(value + start, i - start);
                                start = i + 1;
                        }
                }
        } else {
                alternatives = range_expand(
                    value + open + 1, close - open - 1, &alternative_count);
                if (alternatives == NULL || alternative_count == 0) {
                        free(alternatives);
                        free(mask);
                        free(patpos);
                        brace_push_literal(out, value, pattern);
                        return;
                }
        }

        BUF prefix;
        BUF suffix;
        BUF prefix_pat;
        BUF suffix_pat;
        buf_init(&prefix);
        buf_init(&suffix);
        buf_init(&prefix_pat);
        buf_init(&suffix_pat);
        buf_append_n(&prefix, value, open);
        buf_append(&suffix, value + close + 1);
        buf_append_n(&prefix_pat, pattern, patpos[open]);
        if (close + 1 < len)
                buf_append(&suffix_pat, pattern + patpos[close + 1]);

        for (size_t i = 0; i < alternative_count; i++) {
                BUF expanded_value;
                BUF expanded_pattern;
                buf_init(&expanded_value);
                buf_init(&expanded_pattern);
                buf_append(&expanded_value, prefix.data);
                buf_append(&expanded_value, alternatives[i]);
                buf_append(&expanded_value, suffix.data);
                buf_append(&expanded_pattern, prefix_pat.data);
                pattern_append(&expanded_pattern, alternatives[i], true);
                buf_append(&expanded_pattern, suffix_pat.data);
                brace_expand_one(
                    expanded_value.data, expanded_pattern.data, out, depth + 1);
                free(expanded_value.data);
                free(expanded_pattern.data);
                free(alternatives[i]);
        }
        free(alternatives);
        free(prefix.data);
        free(suffix.data);
        free(prefix_pat.data);
        free(suffix_pat.data);
        free(mask);
        free(patpos);
}

static void fields_append_owned(FIELDS *fields, char *value, char *pattern) {
        if (fields->len == fields->cap) {
                size_t cap = fields->cap == 0 ? 8 : fields->cap * 2;
                fields->values = mem_realloc(fields->values,
                                             cap * sizeof(*fields->values));
                fields->patterns = mem_realloc(fields->patterns,
                                               cap * sizeof(*fields->patterns));
                fields->cap = cap;
        }
        fields->values[fields->len] = value;
        fields->patterns[fields->len] = pattern;
        fields->len++;
}

static void brace_expand_fields(FIELDS * fields) {
        FIELDS out = {0};

        if (!opt_braceexpand)
                return;

        for (size_t i = 0; i < fields->len; i++) {
                const char *pattern = fields->patterns[i] != NULL
                                          ? fields->patterns[i]
                                          : fields->values[i];
                if (strchr(pattern, '{') == NULL) {
                        /* Nothing to expand: move the field without copying. */
                        fields_append_owned(&out, fields->values[i],
                                            fields->patterns[i]);
                        continue;
                }
                brace_expand_one(fields->values[i], fields->patterns[i], &out, 0);
                free(fields->values[i]);
                free(fields->patterns[i]);
        }
        free(fields->values);
        free(fields->patterns);
        *fields = out;
}

static void path_join(ARGV *list, const char *prefix, const char *name) {
        BUF path;
        buf_init(&path);
        buf_append(&path, prefix);
        if (path.len > 0 && path.data[path.len - 1] != '/')
                buf_putc(&path, '/');
        buf_append(&path, name);
        argv_push(list, buf_steal(&path));
}

static int casefold_compare(const void *left, const void *right) {
        return strcmp(*(char *const *)left, *(char *const *)right);
}

/* Case-insensitive glob walk (used when nocaseglob is set). */
static void collect_entries(const char *prefix, ARGV *out, bool directories_only,
                           int depth) {
        if (depth > 32)
                return;
        DIR *dir = opendir(prefix[0] == '\0' ? "." : prefix);
        if (dir == NULL)
                return;
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                        continue;
                if (entry->d_name[0] == '.' && !shop_dotglob)
                        continue;
                BUF path;
                buf_init(&path);
                buf_append(&path, prefix);
                if (path.len > 0 && path.data[path.len - 1] != '/')
                        buf_putc(&path, '/');
                buf_append(&path, entry->d_name);
                char *full = buf_steal(&path);
                struct stat info;
                if (lstat(full, &info) == 0) {
                        bool is_dir = S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode);
                        if (!directories_only || is_dir)
                                argv_push(out, shell_strdup(full));
                        if (is_dir)
                                collect_entries(full, out, directories_only, depth + 1);
                }
                free(full);
        }
        closedir(dir);
}

static char * ascii_lower_copy(const char * text) {
        char * copy = shell_strdup(text);
        for (char * p = copy; *p != '\0'; p++) {
                if (*p >= 'A' && *p <= 'Z')
                        *p = (char)(*p - 'A' + 'a');
        }
        return copy;
}

static void regex_escape_char(BUF * out, char c) {
        if (strchr(".[]\\\\(){}*+?^$|", c) != NULL)
                buf_putc(out, '\\');
        buf_putc(out, c);
}

static bool extglob_translate(const char * pat, size_t len, BUF * out, bool in_group) {
        for (size_t i = 0; i < len;) {
                char c = pat[i];
                if (c == '\\' && i + 1 < len) {
                        regex_escape_char(out, pat[i + 1]);
                        i += 2;
                        continue;
                }
                if (c == '*') { buf_append(out, ".*"); i++; continue; }
                if (c == '?') { buf_putc(out, '.'); i++; continue; }
                if (c == '[') {
                        size_t j = i + 1;
                        if (j < len && (pat[j] == '!' || pat[j] == '^')) j++;
                        if (j < len && pat[j] == ']') j++;
                        while (j < len && pat[j] != ']') j++;
                        if (j < len) {
                                buf_putc(out, '[');
                                size_t k = i + 1;
                                if (pat[k] == '!') { buf_putc(out, '^'); k++; }
                                buf_append_n(out, pat + k, j - k + 1);
                                i = j + 1;
                                continue;
                        }
                        regex_escape_char(out, '[');
                        i++;
                        continue;
                }
                if ((c == '@' || c == '?' || c == '*' || c == '+' || c == '!')
                    && i + 1 < len && pat[i + 1] == '(') {
                        int depth = 1;
                        size_t j = i + 2;
                        while (j < len && depth > 0) {
                                if (pat[j] == '\\' && j + 1 < len) { j += 2; continue; }
                                if (pat[j] == '(') depth++;
                                else if (pat[j] == ')') depth--;
                                j++;
                        }
                        if (depth != 0 || c == '!')
                                return false;
                        buf_putc(out, '(');
                        if (!extglob_translate(pat + i + 2, (j - 1) - (i + 2), out, true))
                                return false;
                        buf_putc(out, ')');
                        if (c == '?') buf_putc(out, '?');
                        else if (c == '*') buf_putc(out, '*');
                        else if (c == '+') buf_putc(out, '+');
                        i = j;
                        continue;
                }
                if (c == '|') {
                        if (in_group) buf_putc(out, '|');
                        else regex_escape_char(out, '|');
                        i++;
                        continue;
                }
                regex_escape_char(out, c);
                i++;
        }
        return true;
}

static bool extglob_match_inner(const char * pattern, size_t len, const char * text) {
        BUF regex;
        bool ok;
        buf_init(&regex);
        buf_putc(&regex, '^');
        ok = extglob_translate(pattern, len, &regex, false);
        buf_putc(&regex, '$');
        bool matched = false;
        if (!ok) {
                matched = fnmatch(pattern, text, 0) == 0;
        } else {
                regex_t compiled;
                if (regcomp(&compiled, regex.data, REG_EXTENDED) == 0) {
                        matched = regexec(&compiled, text, 0, NULL, 0) == 0;
                        regfree(&compiled);
                }
        }
        free(regex.data);
        return matched;
}

static bool wild_char_equal(char a, char b, bool casefold) {
        if (!casefold) return a == b;
        return tolower((unsigned char)a) == tolower((unsigned char)b);
}

/* Parse a bracket expression starting at '['.  Returns the position after
   the closing ']' or NULL when the bracket is unterminated. */
static const char * wild_bracket(const char * p, char ch, bool casefold,
                                bool * matched) {
        const char * q = p + 1;
        bool negate = false;
        bool result = false;
        bool first = true;

        if (*q == '!' || *q == '^') {
                negate = true;
                q++;
        }
        while (*q != '\0') {
                if (*q == ']' && !first) {
                        *matched = negate ? !result : result;
                        return q + 1;
                }
                char low = *q;
                if (q[1] == '-' && q[2] != ']' && q[2] != '\0') {
                        char high = q[2];
                        char value = ch;
                        if (casefold) {
                                low = (char)tolower((unsigned char)low);
                                high = (char)tolower((unsigned char)high);
                                value = (char)tolower((unsigned char)value);
                        }
                        if (value >= low && value <= high) result = true;
                        q += 3;
                } else {
                        if (wild_char_equal(ch, low, casefold)) result = true;
                        q++;
                }
                first = false;
        }
        return NULL;
}

static bool wild_match_here(const char * pattern, const char * text,
                            bool casefold) {
        while (*pattern != '\0') {
                if (*pattern == '*') {
                        pattern++;
                        while (*pattern == '*') pattern++;
                        if (*pattern == '\0') return true;
                        for (const char * q = text;; q++) {
                                if (wild_match_here(pattern, q, casefold)) return true;
                                if (*q == '\0') return false;
                        }
                }
                if (*pattern == '?') {
                        if (*text == '\0') return false;
                        pattern++;
                        text++;
                        continue;
                }
                if (*pattern == '[') {
                        bool matched = false;
                        const char * after =
                            wild_bracket(pattern, *text, casefold, &matched);
                        if (after != NULL) {
                                if (*text == '\0' || !matched) return false;
                                pattern = after;
                                text++;
                                continue;
                        }
                        if (*text != '[') return false;
                        pattern++;
                        text++;
                        continue;
                }
                if (*pattern == '\\' && pattern[1] != '\0') {
                        if (!wild_char_equal(*text, pattern[1], casefold)) return false;
                        pattern += 2;
                        text++;
                        continue;
                }
                if (!wild_char_equal(*text, *pattern, casefold)) return false;
                pattern++;
                text++;
        }
        return *text == '\0';
}

static bool wild_match(const char * pattern, const char * text, bool casefold) {
        return wild_match_here(pattern, text, casefold);
}

static bool extglob_match(const char * pattern, const char * text, bool casefold) {
        char * pat = casefold ? ascii_lower_copy(pattern) : shell_strdup(pattern);
        char * txt = casefold ? ascii_lower_copy(text) : shell_strdup(text);
        size_t len = strlen(pat);
        bool result;

        if (len >= 3 && pat[0] == '!' && pat[1] == '(') {
                int depth = 0;
                size_t close = SIZE_MAX;
                for (size_t i = 1; i < len; i++) {
                        if (pat[i] == '(') depth++;
                        else if (pat[i] == ')') {
                                depth--;
                                if (depth == 0) { close = i; break; }
                        }
                }
                if (close == len - 1) {
                        result = !extglob_match_inner(pat + 2, close - 2, txt);
                        free(pat);
                        free(txt);
                        return result;
                }
        }
        result = extglob_match_inner(pat, len, txt);
        free(pat);
        free(txt);
        return result;
}

static void glob_extended(const char *pattern, ARGV *out) {
        ARGV current = {0};
        bool absolute = pattern[0] == '/';
        bool trailing_slash =
            pattern[0] != '\0' && pattern[strlen(pattern) - 1] == '/';

        if (absolute)
                argv_push(&current, shell_strdup("/"));
        else
                argv_push(&current, shell_strdup(""));

        const char *p = pattern;
        while (*p == '/')
                p++;
        while (*p != '\0') {
                const char *end = p;
                while (*end != '\0' && *end != '/')
                        end++;
                size_t part_len = (size_t)(end - p);
                if (part_len > 0) {
                        char *part = shell_strndup(p, part_len);
                        ARGV next = {0};
                        bool is_last = true;
                        for (const char *q = end; *q != '\0'; q++) {
                                if (*q != '/') { is_last = false; break; }
                        }
                        if (shop_globstar && strcmp(part, "**") == 0) {
                                for (size_t i = 0; i < current.len; i++) {
                                        if (is_last) {
                                                collect_entries(current.items[i], &next, false, 0);
                                        } else {
                                                argv_push(&next, shell_strdup(current.items[i]));
                                                collect_entries(current.items[i], &next, true, 0);
                                        }
                                }
                                argv_free(&current);
                                current = next;
                                free(part);
                                p = end;
                                while (*p == '/') p++;
                                continue;
                        }
                        bool has_meta = strpbrk(part, "*?[") != NULL;
                        for (size_t i = 0; i < current.len; i++) {
                                const char *prefix = current.items[i];
                                if (!has_meta) {
                                        path_join(&next, prefix, part);
                                } else {
                                        DIR *dir = opendir(prefix[0] == '\0' ? "." : prefix);
                                        if (dir == NULL)
                                                continue;
                                        struct dirent *entry;
                                        while ((entry = readdir(dir)) != NULL) {
                                                if (strcmp(entry->d_name, ".") == 0
                                                    || strcmp(entry->d_name, "..") == 0)
                                                        continue;
                                                int flags = 0;
#ifdef FNM_CASEFOLD
                                                if (shop_nocaseglob)
                                                        flags |= FNM_CASEFOLD;
#endif
#ifdef FNM_PERIOD
                                                if (!shop_dotglob)
                                                        flags |= FNM_PERIOD;
#endif
                                                bool name_matches;
                                                if (shop_extglob)
                                                        name_matches = extglob_match(
                                                            part, entry->d_name, shop_nocaseglob);
                                                else
                                                        name_matches =
                                                            fnmatch(part, entry->d_name, flags) == 0;
                                                if (shop_extglob && !shop_dotglob
                                                    && entry->d_name[0] == '.'
                                                    && part[0] != '.')
                                                        name_matches = false;
                                                if (name_matches)
                                                        path_join(&next, prefix, entry->d_name);
                                        }
                                        closedir(dir);
                                }
                        }
                        argv_free(&current);
                        current = next;
                        free(part);
                }
                p = end;
                while (*p == '/')
                        p++;
        }

        for (size_t i = 0; i < current.len; i++) {
                const char *path = current.items[i];
                struct stat info;
                if (path[0] == '\0' || stat(path, &info) != 0)
                        continue;
                if (trailing_slash && !S_ISDIR(info.st_mode))
                        continue;
                if (trailing_slash) {
                        BUF with_slash;
                        buf_init(&with_slash);
                        buf_append(&with_slash, path);
                        buf_putc(&with_slash, '/');
                        argv_push(out, buf_steal(&with_slash));
                } else {
                        argv_push(out, shell_strdup(path));
                }
        }
        argv_free(&current);
        if (out->len > 1)
                qsort(out->items, out->len, sizeof(out->items[0]), casefold_compare);
}

static void append_field_list(FIELDS *fields, BUF *current, BUF *pattern,
                              ARGV *values, bool star, bool quoted,
                              const char *ifs, bool *keep_empty) {
        if (quoted && star) {
                char separator = ifs[0];
                BUF joined;
                buf_init(&joined);
                for (size_t i = 0; i < values->len; i++) {
                        if (i != 0 && separator != '\0')
                                buf_putc(&joined, separator);
                        buf_append(&joined, values->items[i]);
                }
                append_split(fields, current, pattern, joined.data, true, ifs,
                             keep_empty);
                free(joined.data);
        } else if (quoted) {
                for (size_t i = 0; i < values->len; i++) {
                        if (i != 0)
                                fields_push(fields, current, pattern);
                        buf_append(current, values->items[i]);
                        pattern_append(pattern, values->items[i], true);
                }
                if (values->len > 0)
                        *keep_empty = true;
        } else {
                for (size_t i = 0; i < values->len; i++) {
                        if (i != 0 && current->len > 0)
                                fields_push(fields, current, pattern);
                        append_split(fields, current, pattern, values->items[i],
                                     false, ifs, keep_empty);
                }
        }
}

static void expand_word_argv(const WORD_T * word, ARGV * argv) {
        BUF current;
        BUF pattern;
        FIELDS fields    = {0};
        const char * ifs = ifs_value();
        bool keep_empty  = false;

        buf_init(&current);
        buf_init(&pattern);
        if (word == NULL) return;
        if (word->elements == NULL && (word->flags & WE_F_QUOTED) != 0)
                keep_empty = true; /* "" or '' */

        for (WE_T * element = word->elements; element != NULL;
             element        = element->next) {
                bool quoted = (element->flags & (WE_FLAGS)WE_F_QUOTED) != 0;

                switch (element->type) {
                case WE_LITERAL:
                        buf_append(&current, element->data.literal);
                        pattern_append(&pattern, element->data.literal, quoted);
                        keep_empty = true;
                        break;
                case WE_VAR: {
                        bool simple = element->sub_op == V_NONE ||
                                      element->sub_op == V_LEN;
                        char * name =
                            render_word(simple ? &element->data.var_simple.name
                                               : &element->data.var_word.name);
                        if (element->sub_op == V_NONE) {
                                if (strcmp(name, "@") == 0 ||
                                    strcmp(name, "*") == 0) {
                                        append_positional(&fields,
                                                          &current,
                                                          &pattern,
                                                          quoted,
                                                          ifs,
                                                          &keep_empty,
                                                          name[0] == '*');
                                } else {
                                        char scratch[1024];
                                        const char * value = lookup_var(
                                            name, scratch, sizeof(scratch));
                                        if (value != NULL) {
                                                append_split(&fields,
                                                             &current,
                                                             &pattern,
                                                             value,
                                                             quoted,
                                                             ifs,
                                                             &keep_empty);
                                        } else if (opt_nounset) {
                                                shell_error(
                                                    "%s: parameter not set",
                                                    name);
                                                if (!shell_exit_requested) {
                                                        shell_exit_requested =
                                                            true;
                                                        shell_exit_status = 2;
                                                }
                                        } else if (quoted) {
                                                keep_empty = true;
                                        }
                                }
                        } else if (element->sub_op == V_TRANSFORM) {
                                WE_T single = *element;
                                single.next = NULL;
                                WORD_T whole = {.elements = &single, .flags = 0};
                                char * value = render_word(&whole);
                                buf_append(&current, value);
                                pattern_append(&pattern, value, true);
                                free(value);
                        } else if (element->sub_op == V_INDIRECT) {
                                char * inner =
                                    render_word(&element->data.var_simple.name);
                                char indirect_scratch[1024];
                                const char * target =
                                    lookup_var(inner,
                                               indirect_scratch,
                                               sizeof(indirect_scratch));
                                const char * nameref_raw =
                                    shellvar_is_nameref(inner)
                                        ? shellvar_nameref_value(inner)
                                        : NULL;
                                if (nameref_raw != NULL) {
                                        append_split(&fields, &current,
                                                     &pattern, nameref_raw,
                                                     quoted, ifs, &keep_empty);
                                } else if (target != NULL) {
                                        char value_scratch[1024];
                                        const char * value =
                                            lookup_var(target,
                                                       value_scratch,
                                                       sizeof(value_scratch));
                                        if (value != NULL)
                                                append_split(&fields,
                                                             &current,
                                                             &pattern,
                                                             value,
                                                             quoted,
                                                             ifs,
                                                             &keep_empty);
                                }
                                free(inner);
                        } else if (element->sub_op == V_ARRAY ||
                                   element->sub_op == V_ARRAY_LEN ||
                                   element->sub_op == V_ARRAY_KEYS ||
                                   element->sub_op == V_PREFIX_NAMES ||
                                   element->sub_op == V_ARRAY_SLICE) {
                                char * subscript;
                                if (element->sub_op == V_ARRAY_SLICE) {
                                        WORD_T subword = {0};
                                        subword.elements = element->data.var_pair.a;
                                        subscript = render_word(&subword);
                                } else {
                                        subscript = render_word_list(
                                            element->data.var_word.words);
                                }
                                if (element->sub_op == V_ARRAY_LEN) {
                                        materialize_special_arrays(name);
                                        char number[32];
                                        size_t length;
                                        if (strcmp(subscript, "@") == 0 ||
                                            strcmp(subscript, "*") == 0)
                                                length =
                                                    shellvar_array_count(name);
                                        else {
                                                const char * v = array_element(
                                                    name, subscript);
                                                length =
                                                    v == NULL ? 0 : strlen(v);
                                        }
                                        snprintf(number,
                                                 sizeof(number),
                                                 "%zu",
                                                 length);
                                        buf_append(&current, number);
                                } else if (strcmp(subscript, "@") == 0 ||
                                           strcmp(subscript, "*") == 0) {
                                        ARGV values = {0};
                                        bool star   = subscript[0] == '*';
                                        if (element->sub_op == V_ARRAY_SLICE) {
                                                ARGV all = {0};
                                                array_values(name, &all);
                                                const char *slice =
                                                    element->data.var_pair.b == NULL
                                                        ? ""
                                                        : element->data.var_pair.b->data.literal;
                                                slice_argv(&all, slice, &values);
                                                argv_free(&all);
                                        } else if (element->sub_op == V_ARRAY_KEYS) {
                                                array_keys(name, &values);
                                        } else if (element->sub_op == V_PREFIX_NAMES) {
                                                if (shellvar_is_array(name))
                                                        array_keys(name, &values);
                                                else
                                                        prefix_names(name, &values);
                                        } else {
                                                array_values(name, &values);
                                        }
                                        append_field_list(&fields, &current, &pattern, &values, star, quoted, ifs,
                                                        &keep_empty);
                                        argv_free(&values);
                                } else {
                                        const char * v =
                                            array_element(name, subscript);
                                        if (v != NULL)
                                                append_split(&fields,
                                                             &current,
                                                             &pattern,
                                                             v,
                                                             quoted,
                                                             ifs,
                                                             &keep_empty);
                                        else if (quoted)
                                                keep_empty = true;
                                }
                                free(subscript);
                        } else if (element->sub_op == V_LEN ||
                                   element->sub_op == V_PREFIX ||
                                   element->sub_op == V_SUFFIX ||
                                   element->sub_op == V_PATSUBST ||
                                   element->sub_op == V_SUBSTR || element->sub_op == V_CASE) {
                                WE_T single  = *element;
                                single.next  = NULL;
                                WORD_T whole = {.elements = &single,
                                                .flags    = 0};
                                char * value = render_word(&whole);
                                append_split(&fields,
                                             &current,
                                             &pattern,
                                             value,
                                             quoted,
                                             ifs,
                                             &keep_empty);
                                free(value);
                        } else {
                                char scratch[1024];
                                const char * value =
                                    lookup_var(name, scratch, sizeof(scratch));
                                bool colon = (element->flags &
                                              (WE_FLAGS)WE_F_PARAM_COLON) != 0;
                                bool trigger =
                                    colon ? (value == NULL || value[0] == '\0')
                                          : (value == NULL);

                                if (element->sub_op == V_ALT) {
                                        if (!trigger)
                                                append_operand_words(
                                                    &fields,
                                                    &current,
                                                    &pattern,
                                                    element->data.var_word
                                                        .words,
                                                    &keep_empty,
                                                    quoted);
                                } else if (element->sub_op == V_DEFAULT) {
                                        if (trigger)
                                                append_operand_words(
                                                    &fields,
                                                    &current,
                                                    &pattern,
                                                    element->data.var_word
                                                        .words,
                                                    &keep_empty,
                                                    quoted);
                                        else if (value != NULL)
                                                append_split(&fields,
                                                             &current,
                                                             &pattern,
                                                             value,
                                                             quoted,
                                                             ifs,
                                                             &keep_empty);
                                } else if (element->sub_op == V_ASSIGN) {
                                        if (trigger) {
                                                char * joined =
                                                    render_word_list(
                                                        element->data.var_word
                                                            .words);
                                                if (env_name_valid(name))
                                                        shell_setenv(
                                                            name, joined, 1);
                                                free(joined);
                                                append_operand_words(
                                                    &fields,
                                                    &current,
                                                    &pattern,
                                                    element->data.var_word
                                                        .words,
                                                    &keep_empty,
                                                    quoted);
                                        } else if (value != NULL) {
                                                append_split(&fields,
                                                             &current,
                                                             &pattern,
                                                             value,
                                                             quoted,
                                                             ifs,
                                                             &keep_empty);
                                        }
                                } else if (element->sub_op == V_ERROR) {
                                        if (trigger) {
                                                char * joined =
                                                    render_word_list(
                                                        element->data.var_word
                                                            .words);
                                                shell_error(
                                                    "%s: %s",
                                                    name,
                                                    joined[0] != '\0'
                                                        ? joined
                                                        : "parameter null or "
                                                          "not set");
                                                free(joined);
                                                if (!shell_interactive &&
                                                    !shell_exit_requested) {
                                                        shell_exit_requested =
                                                            true;
                                                        shell_exit_status = 2;
                                                }
                                        } else if (value != NULL) {
                                                append_split(&fields,
                                                             &current,
                                                             &pattern,
                                                             value,
                                                             quoted,
                                                             ifs,
                                                             &keep_empty);
                                        }
                                }
                                if (quoted) keep_empty = true;
                        }
                        free(name);
                        break;
                }
                case WE_CMDSUBST: {
                        char * value = capture_command(element->data.cmd);
                        append_split(&fields,
                                     &current,
                                     &pattern,
                                     value,
                                     quoted,
                                     ifs,
                                     &keep_empty);
                        free(value);
                        break;
                }
                case WE_ARITH: {
                        BUF number;
                        buf_init(&number);
                        if (element->data.arith != NULL &&
                            element->data.arith->type == WE_LITERAL)
                                append_arithmetic(
                                    &number, element->data.arith->data.literal);
                        append_split(&fields,
                                     &current,
                                     &pattern,
                                     number.data,
                                     quoted,
                                     ifs,
                                     &keep_empty);
                        free(number.data);
                        break;
                }
                case WE_ARRAY: {
                        char * name = render_word(&element->data.array.name);
                        WORD_T * wrapper = mem_alloc(sizeof(*wrapper));
                        *wrapper = (WORD_T){.elements = element, .flags = word->flags};
                        argv_push_array(argv, name, wrapper);
                        break;
                }
                case WE_PROCFIL: {
                        char * path = make_procsub(element->data.procsub.cmd,
                                                   element->data.procsub.input);
                        buf_append(&current, path);
                        pattern_append(&pattern, path, true);
                        free(path);
                        break;
                }
                case WE_TILDE: {
                        char * home = tilde_value(element->data.prefix);
                        buf_append(&current, home);
                        pattern_append(&pattern, home, true);
                        free(home);
                        keep_empty = true;
                        break;
                }
                }
        }
        if (current.len > 0 || keep_empty)
                fields_push(&fields, &current, &pattern);
        free(current.data);
        free(pattern.data);

        brace_expand_fields(&fields);

        for (size_t i = 0; i < fields.len; i++) {
                char * owned_pattern = fields.patterns[i];
                const char * pat = owned_pattern != NULL
                                       ? owned_pattern
                                       : fields.values[i];
                if (!opt_noglob && pat != NULL && pattern_has_meta(pat)) {
                        if (shop_nocaseglob || shop_globstar || shop_extglob) {
                                ARGV matched = {0};
                                glob_extended(pat, &matched);
                                if (matched.len > 0) {
                                        for (size_t j = 0; j < matched.len; j++)
                                                argv_push(argv, matched.items[j]);
                                        free(matched.items);
                                        free(fields.values[i]);
                                        free(owned_pattern);
                                        continue;
                                }
                                argv_free(&matched);
                                if (shop_failglob) {
                                        shell_error("%s: no match", pat);
                                        expansion_failed = true;
                                        free(fields.values[i]);
                                        free(owned_pattern);
                                        continue;
                                }
                                if (shop_nullglob) {
                                        free(fields.values[i]);
                                        free(owned_pattern);
                                        continue;
                                }
                                argv_push(argv, fields.values[i]);
                                free(owned_pattern);
                                continue;
                        }
                        glob_t matches;
                        int glob_flags = shop_dotglob ? GLOB_PERIOD : 0;
                        memset(&matches, 0, sizeof(matches));
                        if (glob(pat, glob_flags, NULL, &matches) == 0) {
                                for (size_t j = 0; j < matches.gl_pathc; j++) {
                                        const char * match =
                                            matches.gl_pathv[j];
                                        if (shop_dotglob &&
                                            (strcmp(match, ".") == 0 ||
                                             strcmp(match, "..") == 0))
                                                continue;
                                        argv_push(argv, shell_strdup(match));
                                }
                                globfree(&matches);
                                free(fields.values[i]);
                                free(owned_pattern);
                                continue;
                        }
                        globfree(&matches);
                        if (shop_failglob) {
                                shell_error("%s: no match", pat);
                                expansion_failed = true;
                                free(fields.values[i]);
                                free(owned_pattern);
                                continue;
                        }
                        if (shop_nullglob) {
                                free(fields.values[i]);
                                free(owned_pattern);
                                continue;
                        }
                }
                argv_push(argv, fields.values[i]);
                free(owned_pattern);
        }
        free(fields.values);
        free(fields.patterns);
}

static bool word_is_assignment(const WORD_T * word) {
        WE_T * first;

        if (word == NULL || word->elements == NULL) return false;
        first = word->elements;
        if (first->type == WE_ARRAY) return true;
        if (first->type != WE_LITERAL) return false;
        if ((first->flags & (WE_FLAGS)WE_F_QUOTED) != 0) return false;
        ASSIGN_PARTS parts;
        if (parse_assignment_text(first->data.literal, &parts)) return true;
        if (strchr(first->data.literal, '=') != NULL) return false;
        WE_T * second = first->next;
        if (second == NULL || second->type != WE_LITERAL ||
            second->data.literal[0] != '=' ||
            (second->flags & (WE_FLAGS)WE_F_QUOTED) != 0)
                return false;
        if (!shell_name_first((unsigned char)first->data.literal[0]))
                return false;
        for (const char * p = first->data.literal + 1; *p != '\0'; p++) {
                if (!shell_name_char((unsigned char)*p)) return false;
        }
        return true;
}

/* ── redirections ── */

typedef struct {
        int target;
        int saved;
} SAVED_FD;

static bool
saved_fd_save(SAVED_FD * saved, size_t * count, size_t capacity, int target) {
        int copy;

        if (target < 0 || target > 1024) {
                shell_error("invalid file descriptor %d", target);
                return false;
        }
        if (*count >= capacity) {
                shell_error("too many redirections");
                return false;
        }

        errno = 0;
        copy  = dup(target);
        if (copy == -1 && errno != EBADF) {
                shell_error("dup(%d): %s", target, strerror(errno));
                return false;
        }
        saved[*count].target = target;
        saved[*count].saved  = copy;
        (*count)++;
        return true;
}

static void saved_fd_restore(SAVED_FD * saved, size_t count) {
        fflush(NULL);
        while (count > 0) {
                SAVED_FD * entry = &saved[--count];
                close(entry->target);
                if (entry->saved >= 0) {
                        if (dup2(entry->saved, entry->target) == -1)
                                shell_error("restore fd %d: %s",
                                            entry->target,
                                            strerror(errno));
                        close(entry->saved);
                }
        }
}

static bool fd_dup_to(int source, int target) {
        if (source < 0) {
                shell_error("invalid source file descriptor");
                return false;
        }
        if (dup2(source, target) == -1) {
                shell_error(
                    "dup2(%d, %d): %s", source, target, strerror(errno));
                return false;
        }
        return true;
}

static bool fd_from_temporary_exact(const char * text, int target) {
        FILE * file = tmpfile();
        size_t len  = strlen(text);

        if (file == NULL) {
                shell_error("tmpfile: %s", strerror(errno));
                return false;
        }
        if (len != 0 && fwrite(text, 1, len, file) != len) {
                shell_error("cannot write temporary input");
                fclose(file);
                return false;
        }
        if (fflush(file) != 0) {
                shell_error("cannot write temporary input");
                fclose(file);
                return false;
        }
        rewind(file);
        if (!fd_dup_to(fileno(file), target)) {
                fclose(file);
                return false;
        }
        fclose(file);
        return true;
}

static bool fd_from_temporary_text(const char * text, int target) {
        FILE * file = tmpfile();
        size_t len;

        if (file == NULL) {
                shell_error("tmpfile: %s", strerror(errno));
                return false;
        }
        len = strlen(text);
        if (len != 0 && fwrite(text, 1, len, file) != len) {
                shell_error("cannot write temporary input");
                fclose(file);
                return false;
        }
        if (fwrite("\n", 1, 1, file) != 1 || fflush(file) != 0) {
                shell_error("cannot write temporary input");
                fclose(file);
                return false;
        }
        rewind(file);
        if (!fd_dup_to(fileno(file), target)) {
                fclose(file);
                return false;
        }
        fclose(file);
        return true;
}

static bool rendered_fd(const char * text, int * fd) {
        char * end = NULL;
        long value;

        if (text == NULL || *text == '\0') return false;
        if (strcmp(text, "-") == 0) {
                *fd = -1;
                return true;
        }
        errno = 0;
        value = strtol(text, &end, 10);
        if (errno != 0 || end == text || *end != '\0' || value < 0 ||
            value > INT_MAX)
                return false;
        *fd = (int)value;
        return true;
}

static bool redir_open_file(const char * path, int target, int flags) {
        int tmp = open(path, flags, 0666);
        if (tmp == -1) {
                shell_error("%s: %s", path, strerror(errno));
                return false;
        }
        if (!fd_dup_to(tmp, target)) {
                close(tmp);
                return false;
        }
        if (tmp != target) close(tmp);
        return true;
}

static int redir_failure_status = 2;

static int allocate_fd(void) {
        for (int fd = 10; fd < 1024; fd++) {
                if (fcntl(fd, F_GETFD) == -1 && errno == EBADF)
                        return fd;
        }
        return -1;
}

static bool redir_apply_one(REDIR_T * redir,
                            SAVED_FD * saved,
                            size_t * saved_count,
                            size_t saved_capacity) {
        int target;
        char * argument = NULL;
        bool ok         = false;

        redir_failure_status = 2;
        target               = redir->redirector.dest;
        if (target < 0) {
                switch (redir->instruction) {
                case REDIR_IN:
                case REDIR_INA:
                case REDIR_IN_OUT:
                case REDIR_READ_UNTIL:
                case REDIR_DEBLANK_READ:
                case REDIR_READ_STRING:
                case REDIR_DUP_IN:
                case REDIR_DUP_IN_WORD:
                case REDIR_MV_IN:
                case REDIR_MV_IN_WORD:
                        target = STDIN_FILENO;
                        break;
                default:
                        target = STDOUT_FILENO;
                        break;
                }
        }

        if (redir->redirectee.path == NULL &&
            redir->instruction != REDIR_CLOSE) {
                shell_error("missing redirection target");
                return false;
        }
        if (redir->redirectee.path != NULL) {
                bool heredoc = redir->instruction == REDIR_READ_UNTIL ||
                               redir->instruction == REDIR_DEBLANK_READ ||
                               redir->instruction == REDIR_READ_STRING;
                if (heredoc) {
                        argument = render_word(redir->redirectee.path);
                } else {
                        ARGV fields = {0};
                        expand_word_argv(redir->redirectee.path, &fields);
                        if (fields.len != 1) {
                                shell_error("ambiguous redirect");
                                redir_failure_status = 1;
                                argv_free(&fields);
                                return false;
                        }
                        argument = shell_strdup(fields.items[0]);
                        argv_free(&fields);
                }
        }

        if (redir->fd_var != NULL) {
                if (argument != NULL && strcmp(argument, "-") == 0) {
                        const char * current = shellvar_get(redir->fd_var);
                        if (current != NULL) {
                                close((int)strtol(current, NULL, 10));
                                (void)shellvar_unset(redir->fd_var);
                        }
                        free(argument);
                        return true;
                }
                target = allocate_fd();
                if (target < 0) {
                        shell_error("cannot allocate file descriptor");
                        free(argument);
                        return false;
                }
        }

        if (!saved_fd_save(saved, saved_count, saved_capacity, target)) {
                free(argument);
                return false;
        }

        switch (redir->instruction) {
        case REDIR_OUT:
                if (opt_noclobber) {
                        struct stat existing;
                        if (stat(argument, &existing) == 0 &&
                            S_ISREG(existing.st_mode)) {
                                shell_error("%s: cannot create: file exists",
                                            argument);
                                break;
                        }
                }
                ok = redir_open_file(
                    argument, target, O_WRONLY | O_CREAT | O_TRUNC);
                break;
        case REDIR_OUT_FORCE:
                ok = redir_open_file(
                    argument, target, O_WRONLY | O_CREAT | O_TRUNC);
                break;
        case REDIR_APPEND:
                ok = redir_open_file(
                    argument, target, O_WRONLY | O_CREAT | O_APPEND);
                break;
        case REDIR_IN:
                ok = redir_open_file(argument, target, O_RDONLY);
                break;
        case REDIR_INA:
                ok = redir_open_file(argument, target, O_RDWR | O_CREAT);
                break;
        case REDIR_IN_OUT:
                ok = redir_open_file(argument, target, O_RDWR | O_CREAT);
                break;
        case REDIR_READ_STRING:
                ok = fd_from_temporary_text(argument == NULL ? "" : argument,
                                            target);
                break;
        case REDIR_DUP_OUT:
        case REDIR_DUP_OUT_WORD:
        case REDIR_ERR_OUT: {
                int source;
                if (argument != NULL && strcmp(argument, "-") == 0) {
                        close(target);
                        ok = true;
                } else if (rendered_fd(argument, &source)) {
                        ok = source == -1 ? (close(target), true)
                                          : fd_dup_to(source, target);
                } else if (redir->instruction == REDIR_ERR_OUT &&
                           argument != NULL) {
                        /* Bash's >&word uses a file when word is not a numeric
                         * fd. */
                        ok = redir_open_file(
                            argument, target, O_WRONLY | O_CREAT | O_TRUNC);
                        if (ok && redir->redirector.dest < 0)
                                ok = fd_dup_to(target,
                                               STDERR_FILENO); /* &>file */
                } else {
                        shell_error("invalid output file descriptor: %s",
                                    argument == NULL ? "" : argument);
                }
                break;
        }
        case REDIR_DUP_IN:
        case REDIR_DUP_IN_WORD: {
                int source;
                if (argument != NULL && strcmp(argument, "-") == 0) {
                        close(target);
                        ok = true;
                } else if (rendered_fd(argument, &source)) {
                        ok = source == -1 ? (close(target), true)
                                          : fd_dup_to(source, target);
                } else {
                        shell_error("invalid input file descriptor: %s",
                                    argument == NULL ? "" : argument);
                }
                break;
        }
        case REDIR_APPEND_ERR_OUT:
                if (argument != NULL &&
                    redir_open_file(
                        argument, target, O_WRONLY | O_CREAT | O_APPEND)) {
                        if (target == STDOUT_FILENO)
                                ok = fd_dup_to(STDOUT_FILENO,
                                               STDERR_FILENO); /* &>>file */
                        else
                                ok = true;
                }
                break;
        case REDIR_CLOSE:
                close(target);
                ok = true;
                break;
        case REDIR_READ_UNTIL:
        case REDIR_DEBLANK_READ:
                ok = fd_from_temporary_exact(argument == NULL ? "" : argument,
                                             target);
                break;
        case REDIR_MV_IN:
        case REDIR_MV_OUT:
        case REDIR_MV_IN_WORD:
        case REDIR_MV_OUT_WORD:
                shell_error("move-style redirection is not supported");
                break;
        }

        if (ok && redir->fd_var != NULL) {
                char number[16];
                snprintf(number, sizeof(number), "%d", target);
                (void)shell_setenv(redir->fd_var, number, 1);
        }
        free(argument);
        return ok;
}

static bool redirs_apply(REDIR_T * redirs,
                         SAVED_FD * saved,
                         size_t * saved_count,
                         size_t saved_capacity) {
        for (REDIR_T * redir = redirs; redir != NULL; redir = redir->next) {
                if (!redir_apply_one(redir, saved, saved_count, saved_capacity))
                        return false;
        }
        return true;
}

/* ── environment assignments ── */

typedef struct {
        char * name;
        char * old_value;
        bool was_set;
        bool was_exported;
        char * subscript;
        char * old_element;
        bool element_existed;
} ENV_SAVE;

static bool assign_array_word(const WORD_T * word) {
        WE_T * array = word->elements;
        char * name;
        size_t index = 0;

        if (array == NULL || array->type != WE_ARRAY) return false;
        name = render_word(&array->data.array.name);
        if (strcmp(name, "PIPESTATUS") == 0)
                pipestatus_dirty = false;
        (void)shellvar_make_array(name, false);
        if ((array->flags & (WE_FLAGS)WE_F_ARRAY_APPEND) != 0)
                index = shellvar_array_next_index(name);
        else
                shellvar_array_clear(name);
        for (WORD_LIST_T * word_node = array->data.array.words;
             word_node != NULL;
             word_node = word_node->next) {
                ARGV fields = {0};
                expand_word_argv(&word_node->word, &fields);
                for (size_t i = 0; i < fields.len; i++) {
                        const char * field = fields.items[i];
                        if (field[0] == '[') {
                                const char * close = strchr(field, ']');
                                if (close != NULL && close[1] == '=') {
                                        char * key = shell_strndup(
                                            field + 1,
                                            (size_t)(close - field - 1));
                                        (void)shellvar_array_set(
                                            name, key, close + 2);
                                        char * end     = NULL;
                                        long long next = strtoll(key, &end, 10);
                                        if (end != key && *end == '\0' &&
                                            next >= 0)
                                                index = (size_t)next + 1;
                                        free(key);
                                        continue;
                                }
                        }
                        char key[32];
                        snprintf(key, sizeof(key), "%zu", index++);
                        (void)shellvar_array_set(name, key, field);
                }
                argv_free(&fields);
        }
        free(name);
        return true;
}

static bool apply_assignment(const char * rendered) {
        ASSIGN_PARTS parts;

        if (!parse_assignment_text(rendered, &parts)) return false;
        char * name = shell_strndup(rendered, parts.name_len);
        if (strcmp(name, "PIPESTATUS") == 0)
                pipestatus_dirty = false;
        bool ok;
        if (!parts.has_subscript && strcmp(name, "RANDOM") == 0) {
                random_state  = strtoul(parts.value, NULL, 10);
                random_seeded = true;
        } else if (!parts.has_subscript && strcmp(name, "SECONDS") == 0) {
                seconds_offset =
                    strtoll(parts.value, NULL, 10) - shell_elapsed_seconds();
        }
        if (parts.has_subscript) {
                char * subscript =
                    shell_strndup(parts.subscript, parts.subscript_len);
                (void)shellvar_make_array(name, false);
                if (parts.append) {
                        const char * old = array_element(name, subscript);
                        BUF joined;
                        buf_init(&joined);
                        if (old != NULL) buf_append(&joined, old);
                        buf_append(&joined, parts.value);
                        ok = array_set_element(name, subscript, joined.data);
                        free(joined.data);
                } else {
                        ok = array_set_element(name, subscript, parts.value);
                }
                if (ok && opt_allexport) (void)shellvar_export(name, true);
                free(subscript);
        } else if (parts.append) {
                const char * old = shellvar_get(name);
                BUF joined;
                buf_init(&joined);
                if (shellvar_attr(name, 'i') && old != NULL) {
                        buf_putc(&joined, '(');
                        buf_append(&joined, old);
                        buf_append(&joined, ")+(");
                        buf_append(&joined, parts.value);
                        buf_putc(&joined, ')');
                } else {
                        if (old != NULL) buf_append(&joined, old);
                        buf_append(&joined, parts.value);
                }
                ok = shell_setenv(name, joined.data, 1) == 0;
                free(joined.data);
        } else {
                ok = shell_setenv(name, parts.value, 1) == 0;
        }
        free(name);
        return ok;
}

static bool apply_assignment_save(const char * rendered, ENV_SAVE * save) {
        ASSIGN_PARTS parts;

        if (!parse_assignment_text(rendered, &parts)) return false;
        save->name            = shell_strndup(rendered, parts.name_len);
        save->subscript       = NULL;
        save->old_element     = NULL;
        save->element_existed = false;
        if (parts.has_subscript) {
                char * sub =
                    shell_strndup(parts.subscript, parts.subscript_len);
                const char * old      = array_element(save->name, sub);
                save->subscript       = shell_strdup(sub);
                save->element_existed = old != NULL;
                save->old_element     = old == NULL ? NULL : shell_strdup(old);
                (void)shellvar_make_array(save->name, false);
                bool ok;
                if (parts.append) {
                        BUF joined;
                        buf_init(&joined);
                        if (old != NULL) buf_append(&joined, old);
                        buf_append(&joined, parts.value);
                        ok = array_set_element(save->name, sub, joined.data);
                        free(joined.data);
                } else {
                        ok = array_set_element(save->name, sub, parts.value);
                }
                free(sub);
                return ok;
        }
        const char * old   = shellvar_get(save->name);
        save->was_set      = shellvar_exists(save->name);
        save->was_exported = shellvar_is_exported(save->name);
        save->old_value    = old == NULL ? NULL : shell_strdup(old);
        bool ok;
        if (parts.append) {
                BUF joined;
                buf_init(&joined);
                if (old != NULL) buf_append(&joined, old);
                buf_append(&joined, parts.value);
                ok = shell_setenv(save->name, joined.data, 1) == 0;
                free(joined.data);
        } else {
                ok = shell_setenv(save->name, parts.value, 1) == 0;
        }
        if (ok) (void)shellvar_export(save->name, true);
        return ok;
}

static void env_save_restore(ENV_SAVE * save) {
        if (save->name == NULL) return;
        if (save->subscript != NULL) {
                if (save->element_existed)
                        (void)shellvar_array_set(
                            save->name, save->subscript, save->old_element);
                else
                        (void)shellvar_array_unset(save->name, save->subscript);
                free(save->subscript);
                free(save->old_element);
                save->subscript   = NULL;
                save->old_element = NULL;
                return;
        }
        if (save->was_set) {
                if (save->old_value != NULL)
                        (void)shellvar_set(save->name, save->old_value);
                else
                        (void)shellvar_set_exported(
                            save->name, NULL, save->was_exported);
                (void)shellvar_export(save->name, save->was_exported);
        } else {
                (void)shellvar_unset(save->name);
        }
        free(save->name);
        free(save->old_value);
        save->name      = NULL;
        save->old_value = NULL;
}

/* ── external commands and builtins ── */

static void trap_handler(int sig) {
        trap_pending[sig]    = 1;
        trap_pending_any     = 1;
}

static void run_special_trap(char * action) {
        if (action == NULL || action[0] == '\0' || trap_running) return;
        trap_running = true;
        (void)selsh_run_string(action);
        trap_running = false;
}

static void trap_run_pending(void) {
        if (trap_running || !trap_pending_any) return;
        trap_pending_any = 0;
        trap_running = true;
        for (int sig = 1; sig < NSIG; sig++) {
                if (!trap_pending[sig]) continue;
                trap_pending[sig] = 0;
                if (trap_actions[sig] != NULL && trap_actions[sig][0] != '\0')
                        (void)selsh_run_string(trap_actions[sig]);
        }
        trap_running = false;
}

static void traps_reset_in_child(void) {
        static const int job_signals[] = {
            SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU};
        shell_exit_trap =
            NULL; /* child view only; EXIT trap is not inherited */

if (!opt_errtrace) trap_err = NULL;
if (!opt_functrace) {
        trap_debug  = NULL;
        trap_return = NULL;
}
        for (size_t i = 0; i < sizeof(job_signals) / sizeof(job_signals[0]);
             i++) {
                if (trap_actions[job_signals[i]] == NULL)
                        (void)signal(job_signals[i], SIG_DFL);
        }
        for (int sig = 1; sig < NSIG; sig++) {
                trap_pending[sig] = 0;
                if (trap_actions[sig] != NULL && trap_actions[sig][0] != '\0') {
                        (void)signal(sig, SIG_DFL);
                        trap_actions[sig] = NULL; /* child view only */
                }
        }
}

static char ** trap_slot(int sig) {
        switch (sig) {
        case TRAP_DEBUG: return &trap_debug;
        case TRAP_ERR: return &trap_err;
        case TRAP_RETURN: return &trap_return;
        default: return NULL;
        }
}

static int signal_spec_number(const char * text) {
        if (text == NULL) return TRAP_INVALID;
        if (strcmp(text, "EXIT") == 0 || strcmp(text, "0") == 0) return 0;
        if (strcmp(text, "DEBUG") == 0) return TRAP_DEBUG;
        if (strcmp(text, "ERR") == 0) return TRAP_ERR;
        if (strcmp(text, "RETURN") == 0) return TRAP_RETURN;
        if (strncmp(text, "SIG", 3) == 0) text += 3;
        return signal_number(text);
}

static int wait_for(pid_t pid) {
        int status;
        struct sigaction ignore, old_int, old_quit;
        bool restore = false;

        if (isatty(STDIN_FILENO) && trap_actions[SIGINT] == NULL) {
                memset(&ignore, 0, sizeof(ignore));
                ignore.sa_handler = SIG_IGN;
                sigemptyset(&ignore.sa_mask);
                if (sigaction(SIGINT, &ignore, &old_int) == 0 &&
                    sigaction(SIGQUIT, &ignore, &old_quit) == 0)
                        restore = true;
        }

        while (waitpid(pid, &status, 0) == -1) {
                if (errno == EINTR) {
                        trap_run_pending();
                        continue;
                }
                shell_error("waitpid: %s", strerror(errno));
                if (restore) {
                        (void)sigaction(SIGINT, &old_int, NULL);
                        (void)sigaction(SIGQUIT, &old_quit, NULL);
                }
                return 1;
        }
        if (restore) {
                (void)sigaction(SIGINT, &old_int, NULL);
                (void)sigaction(SIGQUIT, &old_quit, NULL);
        }
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
        return 1;
}

static char * join_argv(char ** argv) {
        BUF text;
        buf_init(&text);
        for (size_t i = 0; argv[i] != NULL; i++) {
                if (i != 0) buf_putc(&text, ' ');
                buf_append(&text, argv[i]);
        }
        return buf_steal(&text);
}

static int wait_foreground(pid_t pid, pid_t pgid, const char * command) {
        int status;

        for (;;) {
                pid_t result = waitpid(pid, &status, WUNTRACED);
                if (result == pid) break;
                if (result == -1 && errno == EINTR) {
                        trap_run_pending();
                        continue;
                }
                return 127;
        }
        if (WIFSTOPPED(status)) {
                job_add_state(pgid, command, true);
                return 128 + WSTOPSIG(status);
        }
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
        return 1;
}

static int run_external(char ** argv) {
        bool jc   = job_control_on();
        fflush(NULL);
        pid_t pid = fork();

        if (pid == -1) {
                shell_error("fork: %s", strerror(errno));
                return 1;
        }
        if (pid == 0) {
                job_handoff_suppressed = true;
                bash_subshell_level++;
                if (jc) (void)setpgid(0, 0);
                traps_reset_in_child();
                char * path = find_in_path(argv[0]);
                if (path == NULL) {
                        if (strchr(argv[0], '/') != NULL)
                                shell_error("%s: %s", argv[0], strerror(ENOENT));
                        else
                                shell_error("%s: command not found", argv[0]);
                        _exit(127);
                }
                char ** envp = shellvar_env();
                execve(path, argv, envp);
                shell_error("%s: %s", argv[0], strerror(errno));
                _exit(errno == ENOENT ? 127 : 126);
        }
        if (jc) {
                (void)setpgid(pid, pid);
                terminal_give(pid);
        }
        int status;
        if (jc) {
                char * command = join_argv(argv);
                status         = wait_foreground(pid, pid, command);
                free(command);
                terminal_take();
        } else {
                status = wait_for(pid);
        }
        return status;
}

static char * find_in_path(const char * name) {
        const char * path;
        const char * p;

        if (name == NULL || name[0] == '\0') return NULL;
        if (strchr(name, '/') != NULL)
                return access(name, X_OK) == 0 ? shell_strdup(name) : NULL;
        path = shellvar_get("PATH");
        if (path == NULL) path = "/bin:/usr/bin";
        for (p = path;; p++) {
                const char * end = strchr(p, ':');
                size_t dir_len   = end == NULL ? strlen(p) : (size_t)(end - p);
                size_t total     = dir_len + strlen(name) + 2;
                char * candidate = mem_alloc(total);

                if (dir_len == 0)
                        snprintf(candidate, total, "%s", name);
                else
                        snprintf(
                            candidate, total, "%.*s/%s", (int)dir_len, p, name);
                if (access(candidate, X_OK) == 0) return candidate;
                free(candidate);
                if (end == NULL) break;
                p = end;
        }
        return NULL;
}

typedef struct {
        const char * name;
        int number;
} SIGNAL_NAME_T;

static const SIGNAL_NAME_T signal_names[] = {
    {"HUP",    SIGHUP   },
    {"INT",    SIGINT   },
    {"QUIT",   SIGQUIT  },
    {"ILL",    SIGILL   },
    {"TRAP",   SIGTRAP  },
    {"ABRT",   SIGABRT  },
    {"BUS",    SIGBUS   },
    {"FPE",    SIGFPE   },
    {"KILL",   SIGKILL  },
    {"USR1",   SIGUSR1  },
    {"SEGV",   SIGSEGV  },
    {"USR2",   SIGUSR2  },
    {"PIPE",   SIGPIPE  },
    {"ALRM",   SIGALRM  },
    {"TERM",   SIGTERM  },
    {"CHLD",   SIGCHLD  },
    {"CONT",   SIGCONT  },
    {"STOP",   SIGSTOP  },
    {"TSTP",   SIGTSTP  },
    {"TTIN",   SIGTTIN  },
    {"TTOU",   SIGTTOU  },
    {"URG",    SIGURG   },
    {"IO",     SIGIO    },
    {"PWR",    SIGPWR   },
    {"SYS",    SIGSYS   },
    {"VTALRM", SIGVTALRM},
    {"PROF",   SIGPROF  },
    {"WINCH",  SIGWINCH },
};

static const char * signal_name(int number) {
        for (size_t i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]);
             i++) {
                if (signal_names[i].number == number)
                        return signal_names[i].name;
        }
        return NULL;
}

static int signal_number(const char * text) {
        if (text == NULL || text[0] == '\0') return -1;
        if (text[0] >= '0' && text[0] <= '9')
                return (int)strtol(text, NULL, 10);
        for (size_t i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]);
             i++) {
                if (strcasecmp(text, signal_names[i].name) == 0)
                        return signal_names[i].number;
        }
        return -1;
}

static bool read_char_escaped(const char * start, const char * pos, bool raw) {
        if (raw) return false;
        size_t backslashes = 0;
        while (pos > start && pos[-1] == '\\') {
                backslashes++;
                pos--;
        }
        return (backslashes % 2) != 0;
}

static void
read_decode(BUF * out, const char * start, const char * end, bool raw) {
        const char * p = start;
        while (p < end) {
                if (!raw && *p == '\\' && p + 1 < end) {
                        buf_putc(out, p[1]);
                        p += 2;
                } else {
                        buf_putc(out, *p++);
                }
        }
}

static void read_assign_fields(const char * line,
                               size_t argc,
                               char ** argv,
                               size_t index,
                               bool raw) {
        const char * ifs    = ifs_value();
        const char * cursor = line;
        for (size_t n = index; n < argc; n++) {
                size_t len;
                bool whitespace;
                while (
                    *cursor != '\0' && !read_char_escaped(line, cursor, raw) &&
                    ifs_char_at(cursor, ifs, &len, &whitespace) && whitespace)
                        cursor += len;
                if (n + 1 == argc) {
                        const char * end = cursor;
                        const char * q   = cursor;
                        while (*q != '\0') {
                                if (!raw && *q == '\\' && q[1] != '\0') {
                                        q += 1 + mb_char_len(q + 1);
                                        end = q;
                                        continue;
                                }
                                size_t qlen;
                                bool qws;
                                (void)ifs_char_at(q, ifs, &qlen, &qws);
                                q += qlen;
                                if (!qws) end = q;
                        }
                        BUF value;
                        buf_init(&value);
                        read_decode(&value, cursor, end, raw);
                        if (env_name_valid(argv[n]))
                                shell_setenv(argv[n], value.data, 1);
                        free(value.data);
                        break;
                }
                BUF field;
                buf_init(&field);
                while (*cursor != '\0') {
                        if (!raw && *cursor == '\\' && cursor[1] != '\0') {
                                size_t escaped = mb_char_len(cursor + 1);
                                buf_append_n(&field, cursor + 1, escaped);
                                cursor += 1 + escaped;
                                continue;
                        }
                        if (ifs_char_at(cursor, ifs, &len, &whitespace)) break;
                        size_t clen = mb_char_len(cursor);
                        buf_append_n(&field, cursor, clen);
                        cursor += clen;
                }
                if (env_name_valid(argv[n]))
                        shell_setenv(argv[n], field.data, 1);
                free(field.data);
                if (*cursor == '\0') continue;
                (void)ifs_char_at(cursor, ifs, &len, &whitespace);
                if (whitespace) {
                        while (*cursor != '\0' &&
                               ifs_char_at(cursor, ifs, &len, &whitespace) &&
                               whitespace)
                                cursor += len;
                        if (*cursor != '\0' &&
                            ifs_char_at(cursor, ifs, &len, &whitespace) &&
                            !whitespace) {
                                cursor += len;
                                while (*cursor != '\0' &&
                                       ifs_char_at(
                                           cursor, ifs, &len, &whitespace) &&
                                       whitespace)
                                        cursor += len;
                        }
                } else {
                        cursor += len;
                        while (*cursor != '\0' &&
                               ifs_char_at(cursor, ifs, &len, &whitespace) &&
                               whitespace)
                                cursor += len;
                }
        }
}

static void read_split_all(const char * line, bool raw, ARGV * out) {
        const char * ifs    = ifs_value();
        const char * cursor = line;
        while (*cursor != '\0') {
                size_t len;
                bool whitespace;
                BUF field;
                while (*cursor != '\0' &&
                       ifs_char_at(cursor, ifs, &len, &whitespace) &&
                       whitespace)
                        cursor += len;
                if (*cursor == '\0') break;
                buf_init(&field);
                while (*cursor != '\0') {
                        if (!raw && *cursor == '\\' && cursor[1] != '\0') {
                                size_t escaped = mb_char_len(cursor + 1);
                                buf_append_n(&field, cursor + 1, escaped);
                                cursor += 1 + escaped;
                                continue;
                        }
                        if (ifs_char_at(cursor, ifs, &len, &whitespace)) break;
                        size_t clen = mb_char_len(cursor);
                        buf_append_n(&field, cursor, clen);
                        cursor += clen;
                }
                argv_push(out, buf_steal(&field));
                if (*cursor != '\0') {
                        (void)ifs_char_at(cursor, ifs, &len, &whitespace);
                        cursor += len;
                }
        }
}

static int read_timeout_ms(const struct timespec * deadline) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long remaining =
            ((long long)deadline->tv_sec - now.tv_sec) * 1000 +
            ((long long)deadline->tv_nsec - now.tv_nsec) / 1000000;
        if (remaining < 0) return 0;
        if (remaining > 100000000) return 100000000;
        return (int)remaining;
}

/* Returns 1 on success, 0 on EOF/error, -1 on timeout. */
static int read_one_byte(int fd,
                         char * out,
                         bool timed,
                         const struct timespec * deadline) {
        for (;;) {
                if (timed) {
                        struct pollfd pfd = {
                            .fd = fd, .events = POLLIN, .revents = 0};
                        int ms    = read_timeout_ms(deadline);
                        int ready = poll(&pfd, 1, ms);
                        if (ready == 0) return -1;
                        if (ready < 0) {
                                if (errno == EINTR) continue;
                                return 0;
                        }
                }
                ssize_t count = read(fd, out, 1);
                if (count == 1) return 1;
                if (count == 0) return 0;
                if (errno == EINTR) continue;
                return 0;
        }
}

static int builtin_read(size_t argc, char ** argv) {
        bool raw                = false;
        bool silent             = false;
        bool exact              = false;
        size_t maxchars         = 0;
        char delimiter          = '\n';
        bool have_timeout       = false;
        double timeout          = 0;
        int fd                  = STDIN_FILENO;
        const char * prompt     = NULL;
        const char * array_name = NULL;
        const char * initial_text = NULL;
        bool use_editor         = false;
        size_t index            = 1;

        while (index < argc && argv[index][0] == '-' &&
               argv[index][1] != '\0') {
                const char * arg = argv[index];
                if (strcmp(arg, "--") == 0) {
                        index++;
                        break;
                }
                size_t pos = 1;
                while (arg[pos] != '\0') {
                        char option        = arg[pos++];
                        const char * value = NULL;
                        bool needs_value   = strchr("nNdtupai", option) != NULL;
                        if (needs_value) {
                                if (arg[pos] != '\0') {
                                        value = arg + pos;
                                        pos   = strlen(arg);
                                } else if (index + 1 < argc) {
                                        value = argv[++index];
                                } else {
                                        shell_error(
                                            "read: -%c requires an argument",
                                            option);
                                        return 2;
                                }
                        }
                        switch (option) {
                        case 'r':
                                raw = true;
                                break;
                        case 's':
                                silent = true;
                                break;
                        case 'e':
                                use_editor = true;
                                break;
                        case 'i':
                                initial_text = value;
                                break;
                        case 'n':
                        case 'N':
                                exact    = option == 'N';
                                maxchars = strtoul(value, NULL, 10);
                                break;
                        case 'd':
                                delimiter = value[0];
                                break;
                        case 't':
                                have_timeout = true;
                                timeout      = strtod(value, NULL);
                                break;
                        case 'u':
                                fd = (int)strtol(value, NULL, 10);
                                break;
                        case 'p':
                                prompt = value;
                                break;
                        case 'a':
                                array_name = value;
                                break;
                        default:
                                shell_error("read: invalid option -%c", option);
                                return 2;
                        }
                }
                index++;
        }
        if (have_timeout && timeout < 0) {
                shell_error("read: invalid timeout: %s", argv[index - 1]);
                return 2;
        }
        if (prompt != NULL && isatty(fd) && !(use_editor && !have_timeout)) {
                fputs(prompt, stderr);
                fflush(stderr);
        }

        struct termios saved;
        bool restore_echo = false;
        if (silent && isatty(fd) && tcgetattr(fd, &saved) == 0) {
                struct termios quiet = saved;
                quiet.c_lflag &= ~(tcflag_t)ECHO;
                if (tcsetattr(fd, TCSANOW, &quiet) == 0) restore_echo = true;
        }

        struct timespec deadline = {0, 0};
        if (have_timeout) {
                clock_gettime(CLOCK_MONOTONIC, &deadline);
                long long nanos = (long long)(timeout * 1000000000.0);
                deadline.tv_sec += (time_t)(nanos / 1000000000LL);
                deadline.tv_nsec += (long)(nanos % 1000000000LL);
                if (deadline.tv_nsec >= 1000000000L) {
                        deadline.tv_sec++;
                        deadline.tv_nsec -= 1000000000L;
                }
        }

        BUF line;
        buf_init(&line);
        bool got           = false;
        bool hit_eof       = false;
        bool timed_out     = false;
        bool hit_delimiter = false;
        bool editor_mode   = use_editor && isatty(fd) && !have_timeout;
        if (editor_mode) {
                char * edited = selsh_readline_initial(
                    prompt == NULL ? "" : prompt,
                    initial_text == NULL ? "" : initial_text);
                if (edited == NULL) {
                        hit_eof = true;
                } else {
                        buf_append(&line, edited);
                        got           = true;
                        hit_delimiter = true;
                        free(edited);
                    }
                }
        else
        for (;;) {
                char ch;
                int result = read_one_byte(fd, &ch, have_timeout, &deadline);
                if (result == -1) {
                        timed_out = true;
                        break;
                }
                if (result == 0) {
                        hit_eof = true;
                        break;
                }
                got = true;
                if (!exact && ch == delimiter) {
                        hit_delimiter = true;
                        break;
                }
                if (ch == '\\' && !raw) {
                        char next;
                        int more =
                            read_one_byte(fd, &next, have_timeout, &deadline);
                        if (more == -1) {
                                timed_out = true;
                                break;
                        }
                        if (more == 0) {
                                hit_eof = true;
                                break;
                        }
                        if (next == '\n') continue;
                        buf_putc(&line, '\\');
                        buf_putc(&line, next);
                        continue;
                }
                buf_putc(&line, ch);
                if (maxchars != 0 && line.len >= maxchars) break;
        }

        if (restore_echo) (void)tcsetattr(fd, TCSANOW, &saved);

        if (!got && line.len == 0) {
                free(line.data);
                if (timed_out) return 1;
                return 1;
        }
        if (array_name != NULL) {
                ARGV fields = {0};
                read_split_all(line.data, raw, &fields);
                (void)shellvar_make_array(array_name, false);
                shellvar_array_clear(array_name);
                for (size_t i = 0; i < fields.len; i++) {
                        char key[32];
                        snprintf(key, sizeof(key), "%zu", i);
                        (void)shellvar_array_set(
                            array_name, key, fields.items[i]);
                }
                argv_free(&fields);
                free(line.data);
                return (hit_eof && !hit_delimiter) ? 1 : 0;
        }
        if (index >= argc) {
                shell_setenv("REPLY", line.data, 1);
                free(line.data);
                return (hit_eof && !hit_delimiter) ? 1 : 0;
        }
        if (maxchars != 0) {
                /* -n/-N do not strip or split; assign the whole value to the
                 * first var.
                 */
                shell_setenv(argv[index], line.data, 1);
        } else {
                read_assign_fields(line.data, argc, argv, index, raw);
        }
        free(line.data);
        return (hit_eof && !hit_delimiter) ? 1 : 0;
}

static void append_escaped(BUF * out, const char * text, bool * stop) {
        while (*text != '\0' && !*stop) {
                if (*text != '\\') {
                        buf_putc(out, *text++);
                        continue;
                }
                text++;
                switch (*text) {
                case 'n':
                        buf_putc(out, '\n');
                        text++;
                        break;
                case 't':
                        buf_putc(out, '\t');
                        text++;
                        break;
                case 'r':
                        buf_putc(out, '\r');
                        text++;
                        break;
                case 'a':
                        buf_putc(out, '\a');
                        text++;
                        break;
                case 'e':
                        buf_putc(out, 27);
                        text++;
                        break;
                case 'b':
                        buf_putc(out, '\b');
                        text++;
                        break;
                case 'f':
                        buf_putc(out, '\f');
                        text++;
                        break;
                case 'v':
                        buf_putc(out, '\v');
                        text++;
                        break;
                case '\\':
                        buf_putc(out, '\\');
                        text++;
                        break;
                case 'c':
                        *stop = true;
                        text++;
                        break;
                case '\0':
                        buf_putc(out, '\\');
                        break;
                case 'x': {
                        text++;
                        int value = 0, digits = 0;
                        while (digits < 2 &&
                               hex_digit((unsigned char)*text) >= 0) {
                                value = value * 16 +
                                        hex_digit((unsigned char)*text++);
                                digits++;
                        }
                        if (digits == 0) {
                                buf_putc(out, '\\');
                                buf_putc(out, 'x');
                        } else {
                                buf_putc(out, (char)value);
                        }
                        break;
                }
                case 'u':
                case 'U': {
                        int max_digits = *text == 'u' ? 4 : 8;
                        text++;
                        unsigned long value = 0;
                        int digits          = 0;
                        while (digits < max_digits &&
                               hex_digit((unsigned char)*text) >= 0) {
                                value = value * 16 + (unsigned long)hex_digit((
                                                         unsigned char)*text++);
                                digits++;
                        }
                        if (digits == 0) {
                                buf_putc(out, '\\');
                                buf_putc(out, max_digits == 4 ? 'u' : 'U');
                        } else {
                                char encoded[4];
                                int n = 0;
                                if (value < 0x80)
                                        encoded[n++] = (char)value;
                                else if (value < 0x800) {
                                        encoded[n++] =
                                            (char)(0xC0 | (value >> 6));
                                        encoded[n++] =
                                            (char)(0x80 | (value & 0x3F));
                                } else if (value < 0x10000) {
                                        encoded[n++] =
                                            (char)(0xE0 | (value >> 12));
                                        encoded[n++] =
                                            (char)(0x80 |
                                                   ((value >> 6) & 0x3F));
                                        encoded[n++] =
                                            (char)(0x80 | (value & 0x3F));
                                } else {
                                        encoded[n++] =
                                            (char)(0xF0 | (value >> 18));
                                        encoded[n++] =
                                            (char)(0x80 |
                                                   ((value >> 12) & 0x3F));
                                        encoded[n++] =
                                            (char)(0x80 |
                                                   ((value >> 6) & 0x3F));
                                        encoded[n++] =
                                            (char)(0x80 | (value & 0x3F));
                                }
                                buf_append_n(out, encoded, (size_t)n);
                        }
                        break;
                }
                default:
                        if (*text >= '0' && *text <= '7') {
                                int value  = 0;
                                int digits = 0;
                                if (*text == '0') text++; /* \0nnn */
                                while (digits < 3 && *text >= '0' &&
                                       *text <= '7') {
                                        value = value * 8 + (*text - '0');
                                        text++;
                                        digits++;
                                }
                                buf_putc(out, (char)value);
                        } else {
                                buf_putc(out, '\\');
                                buf_putc(out, *text++);
                        }
                        break;
                }
        }
}

static int builtin_printf(size_t argc, char ** argv) {
        if (argc < 2) {
                shell_error("printf: usage: printf format [arg ...]");
                return 2;
        }
        size_t argi                = 1;
        const char * assign_target = NULL;
        FILE * capture             = NULL;
        int saved_stdout           = -1;
        if (strcmp(argv[argi], "-v") == 0) {
                if (argi + 1 >= argc) {
                        shell_error("printf: -v requires a variable name");
                        return 2;
                }
                assign_target = argv[argi + 1];
                argi += 2;
                fflush(stdout);
                saved_stdout = dup(STDOUT_FILENO);
                capture      = tmpfile();
                if (saved_stdout < 0 || capture == NULL) {
                        if (saved_stdout >= 0) close(saved_stdout);
                        if (capture != NULL) fclose(capture);
                        shell_error("printf: cannot capture output");
                        return 1;
                }
                if (dup2(fileno(capture), STDOUT_FILENO) == -1) {
                        close(saved_stdout);
                        fclose(capture);
                        return 1;
                }
        }
        if (argi < argc && strcmp(argv[argi], "--") == 0) argi++;
        const char * format = argi < argc ? argv[argi++] : "";
        bool stop           = false;
        int status          = 0;

        do {
                size_t conversions = 0;
                const char * p     = format;
                while (*p != '\0' && !stop) {
                        if (*p == '\\') {
                                p++;
                                char ch;
                                switch (*p) {
                                case 'n':
                                        ch = '\n';
                                        p++;
                                        break;
                                case 't':
                                        ch = '\t';
                                        p++;
                                        break;
                                case 'r':
                                        ch = '\r';
                                        p++;
                                        break;
                                case 'a':
                                        ch = '\a';
                                        p++;
                                        break;
                                case 'e':
                                        ch = 27;
                                        p++;
                                        break;
                                case 'b':
                                        ch = '\b';
                                        p++;
                                        break;
                                case 'f':
                                        ch = '\f';
                                        p++;
                                        break;
                                case 'v':
                                        ch = '\v';
                                        p++;
                                        break;
                                case '\\':
                                        ch = '\\';
                                        p++;
                                        break;
                                case '\0':
                                        ch = '\\';
                                        break;
                                case 'x': {
                                        p++;
                                        int value = 0, digits = 0;
                                        while (digits < 2 &&
                                               hex_digit((unsigned char)*p) >=
                                                   0) {
                                                value = value * 16 +
                                                        hex_digit((
                                                            unsigned char)*p++);
                                                digits++;
                                        }
                                        if (digits == 0) {
                                                putchar('\\');
                                                putchar('x');
                                        } else {
                                                putchar(value);
                                        }
                                        continue;
                                }
                                case 'u':
                                case 'U': {
                                        int max_digits = *p == 'u' ? 4 : 8;
                                        p++;
                                        unsigned long value = 0;
                                        int digits          = 0;
                                        while (digits < max_digits &&
                                               hex_digit((unsigned char)*p) >=
                                                   0) {
                                                value =
                                                    value * 16 +
                                                    (unsigned long)hex_digit(
                                                        (unsigned char)*p++);
                                                digits++;
                                        }
                                        if (digits == 0) {
                                                fputs(max_digits == 4 ? "\\u"
                                                                      : "\\U",
                                                      stdout);
                                        } else {
                                                utf8_encode(value);
                                        }
                                        continue;
                                }
                                default:
                                        if (*p >= '0' && *p <= '7') {
                                                int value = 0, digits = 0;
                                                while (digits < 3 &&
                                                       *p >= '0' && *p <= '7') {
                                                        value = value * 8 +
                                                                (*p - '0');
                                                        p++;
                                                        digits++;
                                                }
                                                ch = (char)value;
                                        } else {
                                                ch = '\\';
                                        }
                                        break;
                                }
                                putchar(ch);
                                continue;
                        }
                        if (*p != '%') {
                                putchar(*p++);
                                continue;
                        }
                        p++;
                        if (*p == '%') {
                                putchar('%');
                                p++;
                                continue;
                        }
                        if (*p == '(') {
                                p++;
                                const char *fmt_start = p;
                                while (*p != '\0' && *p != ')') p++;
                                char *fmt = shell_strndup(fmt_start, (size_t)(p - fmt_start));
                                if (*p == ')') p++;
                                if (*p == 'T') {
                                        p++;
                                        const char *argument = argi < argc ? argv[argi++] : NULL;
                                        time_t when = time(NULL);
                                        if (argument != NULL && argument[0] != '\0')
                                                when = (time_t)strtoll(argument, NULL, 10);
                                        struct tm local;
                                        char buffer[512];
                                        localtime_r(&when, &local);
                                        if (strftime(buffer, sizeof(buffer), fmt, &local) > 0)
                                                fputs(buffer, stdout);
                                        free(fmt);
                                        conversions++;
                                        continue;
                                }
                                free(fmt);
                                status = 1;
                                continue;
                        }
                        char spec[64];
                        size_t si  = 0;
                        spec[si++] = '%';
                        while (*p != '\0' && strchr("-+ #0", *p) != NULL)
                                spec[si++] = *p++;
                        if (*p == '*') {
                                p++;
                                int width =
                                    argi < argc
                                        ? (int)strtol(argv[argi++], NULL, 10)
                                        : 0;
                                if (width < 0) {
                                        spec[si++] = '-';
                                        width      = -width;
                                }
                                si += (size_t)snprintf(
                                    spec + si, sizeof(spec) - si, "%d", width);
                        } else {
                                while (*p >= '0' && *p <= '9')
                                        spec[si++] = *p++;
                        }
                        if (*p == '.') {
                                spec[si++] = *p++;
                                if (*p == '*') {
                                        p++;
                                        int precision =
                                            argi < argc
                                                ? (int)strtol(
                                                      argv[argi++], NULL, 10)
                                                : 0;
                                        if (precision >= 0)
                                                si += (size_t)snprintf(
                                                    spec + si,
                                                    sizeof(spec) - si,
                                                    "%d",
                                                    precision);
                                } else {
                                        while (*p >= '0' && *p <= '9')
                                                spec[si++] = *p++;
                                }
                        }
                        char conversion = *p;
                        if (conversion != '\0') p++;
                        const char * argument =
                            argi < argc ? argv[argi++] : NULL;
                        conversions++;

                        switch (conversion) {
                        case 's':
                                spec[si++] = 's';
                                spec[si]   = '\0';
                                printf(spec, argument == NULL ? "" : argument);
                                break;
                        case 'b': {
                                BUF value;
                                buf_init(&value);
                                append_escaped(&value,
                                               argument == NULL ? "" : argument,
                                               &stop);
                                fwrite(value.data, 1, value.len, stdout);
                                free(value.data);
                                break;
                        }
                        case 'c':
                                spec[si++] = 'c';
                                spec[si]   = '\0';
                                printf(spec,
                                       argument != NULL && argument[0] != '\0'
                                           ? argument[0]
                                           : 0);
                                break;
                        case 'q': {
                                char * quoted = shell_quote_string(
                                    argument == NULL ? "" : argument);
                                fputs(quoted, stdout);
                                free(quoted);
                                break;
                        }
                        case 'd':
                        case 'i': {
                                long long value = 0;
                                if (argument != NULL && argument[0] != '\0') {
                                        char * end = NULL;
                                        value      = strtoll(argument, &end, 0);
                                        if (end == argument || *end != '\0') {
                                                shell_error(
                                                    "printf: %s: expected "
                                                    "numeric value",
                                                    argument);
                                                status = 1;
                                        }
                                }
                                spec[si++] = 'l';
                                spec[si++] = 'l';
                                spec[si++] = conversion;
                                spec[si]   = '\0';
                                printf(spec, value);
                                break;
                        }
                        case 'u':
                        case 'o':
                        case 'x':
                        case 'X': {
                                unsigned long long value = 0;
                                if (argument != NULL && argument[0] != '\0') {
                                        char * end = NULL;
                                        value = strtoull(argument, &end, 0);
                                        if (end == argument || *end != '\0') {
                                                shell_error(
                                                    "printf: %s: expected "
                                                    "numeric value",
                                                    argument);
                                                status = 1;
                                        }
                                }
                                spec[si++] = 'l';
                                spec[si++] = 'l';
                                spec[si++] = conversion;
                                spec[si]   = '\0';
                                printf(spec, value);
                                break;
                        }
                        case 'e':
                        case 'E':
                        case 'f':
                        case 'F':
                        case 'g':
                        case 'G': {
                                double value = argument == NULL
                                                   ? 0.0
                                                   : strtod(argument, NULL);
                                spec[si++]   = conversion;
                                spec[si]     = '\0';
                                printf(spec, value);
                                break;
                        }
                        default:
                                status = 1;
                                break;
                        }
                }
                if (conversions == 0) break;
        } while (argi < argc && !stop);
        fflush(stdout);
        if (assign_target != NULL) {
                dup2(saved_stdout, STDOUT_FILENO);
                close(saved_stdout);
                BUF value;
                char chunk[4096];
                size_t n;
                buf_init(&value);
                rewind(capture);
                while ((n = fread(chunk, 1, sizeof(chunk), capture)) > 0)
                        buf_append_n(&value, chunk, n);
                fclose(capture);
                BUF assignment;
                buf_init(&assignment);
                buf_append(&assignment, assign_target);
                buf_putc(&assignment, '=');
                buf_append(&assignment, value.data);
                (void)apply_assignment(assignment.data);
                free(assignment.data);
                free(value.data);
        }
        return status;
}

static int builtin_dot(size_t argc, char ** argv) {
        if (argc < 2 || argv[1][0] == '\0') {
                shell_error(".: filename argument required");
                if (!shell_interactive) {
                        shell_exit_requested = true;
                        shell_exit_status    = 2;
                }
                return 2;
        }

        char * found = NULL;
        if (strchr(argv[1], '/') == NULL && shop_sourcepath) {
                const char * path  = shellvar_get("PATH");
                const char * start = path == NULL ? "/usr/bin:/bin" : path;
                for (;;) {
                        const char * end = strchr(start, ':');
                        size_t len =
                            end == NULL ? strlen(start) : (size_t)(end - start);
                        BUF candidate;
                        buf_init(&candidate);
                        if (len != 0) {
                                buf_append_n(&candidate, start, len);
                                buf_putc(&candidate, '/');
                        }
                        buf_append(&candidate, argv[1]);
                        struct stat info;
                        if (stat(candidate.data, &info) == 0 &&
                            S_ISREG(info.st_mode) &&
                            access(candidate.data, R_OK) == 0) {
                                found = buf_steal(&candidate);
                                break;
                        }
                        free(candidate.data);
                        if (end == NULL) break;
                        start = end + 1;
                }
                if (found == NULL) {
                        shell_error(".: %s: not found", argv[1]);
                        if (!shell_interactive) {
                                shell_exit_requested = true;
                                shell_exit_status    = 2;
                        }
                        return 2;
                }
        } else {
                found = shell_strdup(argv[1]);
        }

        FILE * file = fopen(found, "r");
        if (file == NULL) {
                shell_error(".: %s: %s", found, strerror(errno));
                free(found);
                if (!shell_interactive) {
                        shell_exit_requested = true;
                        shell_exit_status    = 2;
                }
                return 2;
        }
        free(found);
        BUF source;
        buf_init(&source);
        char chunk[4096];
        size_t count;
        while ((count = fread(chunk, 1, sizeof(chunk), file)) > 0)
                buf_append_n(&source, chunk, count);
        fclose(file);

        char * saved_positional[256];
        size_t saved_count = shell_positional_count;
        memcpy(saved_positional, shell_positional, sizeof(saved_positional));
        if (argc > 2) {
                size_t new_count = argc - 2;
                if (new_count > 255) new_count = 255;
                for (size_t i = 0; i < new_count; i++)
                        shell_positional[i] = argv[i + 2];
                shell_positional_count = new_count;
        }

        return_context_depth++;
        size_t saved_stack_depth = function_stack_depth;
        if (function_stack_depth < 64) {
                function_stack[function_stack_depth] = "source";
                source_stack[function_stack_depth] = argv[1];
                function_stack_depth++;
        }
        int status = selsh_run_string(source.data);
        function_stack_depth = saved_stack_depth;
        run_special_trap(trap_return);
        return_context_depth--;
        if (shell_return_requested) {
                status = shell_return_status;
                shell_return_requested = false;
        }
        memcpy(shell_positional, saved_positional, sizeof(saved_positional));
        shell_positional_count = saved_count;
        free(source.data);
        return status;
}

static int builtin_exec(size_t argc, char ** argv) {
        if (argc == 1) {
                exec_persist_redirs = true;
                return 0;
        }
        char * path = find_in_path(argv[1]);
        if (path == NULL) {
                if (strchr(argv[1], '/') != NULL)
                        shell_error("exec: %s: %s", argv[1], strerror(ENOENT));
                else
                        shell_error("exec: %s: command not found", argv[1]);
                return 127;
        }
        char ** envp = shellvar_env();
        execve(path, argv + 1, envp);
        shell_error("exec: %s: %s", argv[1], strerror(errno));
        return errno == ENOENT ? 127 : 126;
}

static int builtin_wait(size_t argc, char ** argv) {
        int status = 0;
        if (argc > 1 && strcmp(argv[1], "-f") == 0) {
                argc--;
                argv++;
        }
        if (argc > 1 && strcmp(argv[1], "-n") == 0) {
                int wait_status;
                pid_t result;
                do {
                        result = waitpid(-1, &wait_status, 0);
                } while (result == -1 && errno == EINTR);
                if (result == -1)
                        return 127;
                if (WIFEXITED(wait_status))
                        return WEXITSTATUS(wait_status);
                if (WIFSIGNALED(wait_status))
                        return 128 + WTERMSIG(wait_status);
                return 1;
        }
        if (argc == 1) {
                for (;;) {
                        int child_status;
                        pid_t pid = waitpid(-1, &child_status, 0);
                        if (pid == -1) {
                                if (errno == EINTR) {
                                        trap_run_pending();
                                        continue;
                                }
                                break;
                        }
                        if (WIFEXITED(child_status))
                                status = WEXITSTATUS(child_status);
                        else if (WIFSIGNALED(child_status))
                                status = 128 + WTERMSIG(child_status);
                }
                return status;
        }
        for (size_t i = 1; i < argc; i++) {
                char * end = NULL;
                long pid;
                if (argv[i][0] == '%') {
                        SHELL_JOB_T * job = job_by_spec(argv[i]);
                        if (job == NULL) {
                                status = 127;
                                continue;
                        }
                        pid = (long)job->pid;
                } else {
                        pid = strtol(argv[i], &end, 10);
                }
                int child_status;
                if ((argv[i][0] != '%' && (end == argv[i] || *end != '\0')) ||
                    pid <= 0) {
                        status = 127;
                        continue;
                }
                if (waitpid((pid_t)pid, &child_status, 0) == -1) {
                        if (errno == EINTR) {
                                trap_run_pending();
                                i--;
                                continue;
                        }
                        status = 127;
                        continue;
                }
                if (WIFEXITED(child_status))
                        status = WEXITSTATUS(child_status);
                else if (WIFSIGNALED(child_status))
                        status = 128 + WTERMSIG(child_status);
        }
        return status;
}

static int builtin_command(size_t argc, char ** argv) {
        if (argc < 2) return 0;
        bool use_default_path = false;
        size_t first          = 1;
        if (strcmp(argv[1], "-p") == 0) {
                use_default_path = true;
                first            = 2;
                if (argc == 2) return 0;
        }
        if (strcmp(argv[first], "-v") == 0 || strcmp(argv[first], "-V") == 0) {
                bool verbose = argv[first][1] == 'V';
                int status   = 0;
                for (size_t i = first + 1; i < argc; i++) {
                        if (builtin_name(argv[i])) {
                                if (verbose)
                                        printf("%s is a shell builtin\n",
                                               argv[i]);
                                else
                                        printf("%s\n", argv[i]);
                        } else if (function_find(argv[i]) != NULL) {
                                if (verbose)
                                        printf("%s is a function\n", argv[i]);
                                else
                                        printf("%s\n", argv[i]);
                        } else {
                                char * path;
                                if (use_default_path) {
                                        const char * old_path =
                                            shellvar_get("PATH");
                                        char * saved =
                                            old_path == NULL
                                                ? NULL
                                                : shell_strdup(old_path);
                                        shell_setenv(
                                            "PATH", "/usr/bin:/bin", 1);
                                        path = find_in_path(argv[i]);
                                        if (saved != NULL) {
                                                shell_setenv("PATH", saved, 1);
                                                free(saved);
                                        } else {
                                                shellvar_unset("PATH");
                                        }
                                } else {
                                        path = find_in_path(argv[i]);
                                }
                                if (path != NULL) {
                                        if (verbose)
                                                printf("%s is %s\n",
                                                       argv[i],
                                                       path);
                                        else
                                                printf("%s\n", path);
                                        free(path);
                                } else {
                                        status = 1;
                                }
                        }
                }
                return status;
        }
        if (builtin_name(argv[first]))
                return run_builtin(argv + first, argc - first);
        return run_external(argv + first);
}

static bool is_shell_keyword(const char * name) {
        static const char *const keywords[] = {
            "if", "then", "else", "elif", "fi", "case", "esac", "for", "select",
            "while", "until", "do", "done", "in", "function", "time", "coproc",
        };
        for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
                if (strcmp(name, keywords[i]) == 0) return true;
        }
        return false;
}

static int builtin_type(size_t argc, char ** argv) {
        bool all          = false;
        bool type_only    = false;
        bool path_only    = false;
        bool force_path   = false;
        bool no_functions = false;
        size_t first      = 1;

        for (; first < argc; first++) {
                const char * arg = argv[first];
                if (arg[0] != '-' || arg[1] == '\0')
                        break;
                if (strcmp(arg, "--") == 0) { first++; break; }
                for (const char * o = arg + 1; *o != '\0'; o++) {
                        switch (*o) {
                        case 'a': all = true; break;
                        case 't': type_only = true; break;
                        case 'p': path_only = true; break;
                        case 'P': force_path = true; break;
                        case 'f': no_functions = true; break;
                        default:
                                shell_error("type: %s: invalid option", arg);
                                fputs("type: usage: type [-afptP] name [name ...]\n", stderr);
                                return 2;
                        }
                }
        }

        int status = 0;
        for (size_t i = first; i < argc; i++) {
                const char * name = argv[i];
                bool found = false;

                if (!force_path) {
                        const char * alias_value = alias_get(name);
                        if (alias_value != NULL) {
                                found = true;
                                if (type_only)
                                        puts("alias");
                                else if (!path_only)
                                        printf("%s is aliased to `%s'\n", name, alias_value);
                                if (!all)
                                        continue;
                        }
                        if (is_shell_keyword(name)) {
                                found = true;
                                if (type_only)
                                        puts("keyword");
                                else if (!path_only)
                                        printf("%s is a shell keyword\n", name);
                                if (!all)
                                        continue;
                        }
                        if (builtin_name(name)) {
                                found = true;
                                if (type_only)
                                        puts("builtin");
                                else if (!path_only)
                                        printf("%s is a shell builtin\n", name);
                                if (!all)
                                        continue;
                        }
                        if (!no_functions && function_find(name) != NULL) {
                                found = true;
                                if (type_only)
                                        puts("function");
                                else if (!path_only)
                                        printf("%s is a function\n", name);
                                if (!all)
                                        continue;
                        }
                }

                char * path = find_in_path(name);
                if (path != NULL) {
                        found = true;
                        if (type_only)
                                puts("file");
                        else if (path_only || force_path)
                                puts(path);
                        else
                                printf("%s is %s\n", name, path);
                        free(path);
                }
                if (!found) {
                        status = 1;
                        if (type_only)
                                puts("");
                        else if (!path_only)
                                fprintf(stderr, "type: %s: not found\n", name);
                }
        }
        return status;
}

typedef struct hashed_command {
        char * name;
        char * path;
        struct hashed_command * next;
} HASHED_COMMAND_T;

static HASHED_COMMAND_T * hashed_commands;

static void hash_forget_all(void) {
        while (hashed_commands != NULL) {
                HASHED_COMMAND_T * next = hashed_commands->next;
                free(hashed_commands->name);
                free(hashed_commands->path);
                free(hashed_commands);
                hashed_commands = next;
        }
}

static void hash_forget(const char * name) {
        HASHED_COMMAND_T **link = &hashed_commands;
        while (*link != NULL) {
                if (strcmp((*link)->name, name) == 0) {
                        HASHED_COMMAND_T *dead = *link;
                        *link = dead->next;
                        free(dead->name);
                        free(dead->path);
                        free(dead);
                        return;
                }
                link = &(*link)->next;
        }
}

static void hash_remember(const char * name, const char * path) {
        for (HASHED_COMMAND_T * entry = hashed_commands; entry != NULL;
             entry                    = entry->next) {
                if (strcmp(entry->name, name) == 0) {
                        free(entry->path);
                        entry->path = shell_strdup(path);
                        return;
                }
        }
        HASHED_COMMAND_T * entry = mem_alloc(sizeof(*entry));
        entry->name              = shell_strdup(name);
        entry->path              = shell_strdup(path);
        entry->next              = hashed_commands;
        hashed_commands          = entry;
}

static int builtin_hash(size_t argc, char ** argv) {
        if (argc == 1) {
                for (HASHED_COMMAND_T * entry = hashed_commands; entry != NULL;
                     entry                    = entry->next)
                        printf("%s\n", entry->path);
                return 0;
        }
        if (strcmp(argv[1], "-r") == 0) {
                hash_forget_all();
                return 0;
        }
        if (strcmp(argv[1], "-t") == 0) {
                int status = 0;
                for (size_t i = 2; i < argc; i++) {
                        HASHED_COMMAND_T *entry = NULL;
                        for (HASHED_COMMAND_T *e = hashed_commands; e != NULL; e = e->next)
                                if (strcmp(e->name, argv[i]) == 0) { entry = e; break; }
                        if (entry == NULL) {
                                shell_error("hash: %s: not found", argv[i]);
                                status = 1;
                        } else {
                                puts(entry->path);
                        }
                }
                return status;
        }
        if (strcmp(argv[1], "-d") == 0) {
                for (size_t i = 2; i < argc; i++)
                        hash_forget(argv[i]);
                return 0;
        }
        if (strcmp(argv[1], "-p") == 0) {
                for (size_t i = 2; i + 1 < argc; i += 2)
                        hash_remember(argv[i + 1], argv[i]);
                return 0;
        }
        int status = 0;
        for (size_t i = 1; i < argc; i++) {
                char * path = find_in_path(argv[i]);
                if (path == NULL) {
                        shell_error("hash: %s: not found", argv[i]);
                        status = 1;
                } else {
                        hash_remember(argv[i], path);
                        free(path);
                }
        }
        return status;
}

static int symbolic_mask(const char * text, mode_t * allowed) {
        const char * p = text;
        bool any       = false;

        if (text == NULL || text[0] == '\0') return -1;
        while (*p != '\0') {
                mode_t who     = 0;
                bool who_given = false;
                while (*p == 'u' || *p == 'g' || *p == 'o' || *p == 'a') {
                        who_given = true;
                        if (*p == 'u')
                                who |= 0700;
                        else if (*p == 'g')
                                who |= 0070;
                        else if (*p == 'o')
                                who |= 0007;
                        else
                                who |= 0777;
                        p++;
                }
                if (!who_given) who = 0777;
                char op = *p++;
                if (op != '=' && op != '+' && op != '-') return -1;
                mode_t perms = 0;
                while (*p != '\0' && *p != ',') {
                        switch (*p) {
                        case 'r':
                                perms |= 0444;
                                break;
                        case 'w':
                                perms |= 0222;
                                break;
                        case 'x':
                                perms |= 0111;
                                break;
                        case 'X':
                                if ((*allowed & 0111) != 0) perms |= 0111;
                                break;
                        case 's':
                        case 't':
                                break;
                        case 'u':
                        case 'g':
                        case 'o': {
                                mode_t class_bits = *p == 'u'   ? 0700
                                                    : *p == 'g' ? 0070
                                                                : 0007;
                                int shift   = *p == 'u' ? 6 : *p == 'g' ? 3 : 0;
                                mode_t base = (*allowed & class_bits) >> shift;
                                perms |=
                                    (((base << 6) | (base << 3) | base) & who);
                                break;
                        }
                        default:
                                return -1;
                        }
                        p++;
                }
                perms &= who;
                if (op == '=')
                        *allowed = (*allowed & ~who) | perms;
                else if (op == '+')
                        *allowed |= perms;
                else
                        *allowed &= ~perms;
                any = true;
                if (*p == ',') {
                        p++;
                        if (*p == ',' || *p == '\0')
                                return -1; /* empty clause */
                }
        }
        return any ? 0 : -1;
}

static int builtin_umask(size_t argc, char ** argv) {
        if (argc > 2) {
                shell_error("umask: too many operands");
                return 2;
        }
        if (argc == 1) {
                mode_t current = umask(0);
                umask(current);
                printf("%04o\n", (unsigned)current);
                return 0;
        }

        const char * arg = argv[1];
        if (strcmp(arg, "-S") == 0) {
                mode_t mask = umask(0);
                umask(mask);
                mode_t allowed = (~mask) & 0777;
                char u[4] = "", g[4] = "", o[4] = "";
                size_t ui = 0, gi = 0, oi = 0;
                if (allowed & 0400) u[ui++] = 'r';
                if (allowed & 0200) u[ui++] = 'w';
                if (allowed & 0100) u[ui++] = 'x';
                if (allowed & 0040) g[gi++] = 'r';
                if (allowed & 0020) g[gi++] = 'w';
                if (allowed & 0010) g[gi++] = 'x';
                if (allowed & 0004) o[oi++] = 'r';
                if (allowed & 0002) o[oi++] = 'w';
                if (allowed & 0001) o[oi++] = 'x';
                u[ui] = g[gi] = o[oi] = '\0';
                printf("u=%s,g=%s,o=%s\n", u, g, o);
                return 0;
        }
        if (strcmp(arg, "-p") == 0) {
                mode_t current = umask(0);
                umask(current);
                printf("umask 0%03o\n", (unsigned)current);
                return 0;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
                shell_error("umask: illegal option %s", arg);
                return 2;
        }
        if (strcmp(arg, "-") == 0) return 0;

        bool octal = arg[0] != '\0';
        for (const char * p = arg; *p != '\0'; p++) {
                if (*p < '0' || *p > '7') {
                        octal = false;
                        break;
                }
        }
        if (octal) {
                unsigned long value = strtoul(arg, NULL, 8) & 0777UL;
                umask((mode_t)value);
                return 0;
        }

        mode_t current = umask(0);
        umask(current);
        mode_t allowed = (~current) & 0777;
        if (arg[0] == '\0' || symbolic_mask(arg, &allowed) != 0) {
                shell_error("umask: invalid mask: %s", arg);
                return 2;
        }
        umask((~allowed) & 0777);
        return 0;
}

static int builtin_kill(size_t argc, char ** argv) {
        int signal   = SIGTERM;
        size_t index = 1;

        if (index < argc && argv[index][0] == '-') {
                if (strcmp(argv[index], "-s") == 0 && index + 1 < argc) {
                        signal = signal_number(argv[index + 1]);
                        index += 2;
                } else if (strcmp(argv[index], "-l") == 0) {
                        if (index + 1 >= argc) {
                                for (size_t i = 0;
                                     i < sizeof(signal_names) /
                                             sizeof(signal_names[0]);
                                     i++)
                                        printf("%s\n", signal_names[i].name);
                                return 0;
                        }
                        for (size_t i = index + 1; i < argc; i++) {
                                if (argv[i][0] >= '0' && argv[i][0] <= '9') {
                                        const char * name = signal_name(
                                            (int)strtol(argv[i], NULL, 10));
                                        if (name != NULL) printf("%s\n", name);
                                } else {
                                        int number = signal_number(argv[i]);
                                        if (number >= 0) printf("%d\n", number);
                                }
                        }
                        return 0;
                } else {
                        signal = signal_number(argv[index] + 1);
                        index++;
                }
                if (signal < 0) {
                        shell_error("kill: invalid signal");
                        return 1;
                }
        }
        int status = 0;
        for (; index < argc; index++) {
                pid_t target;
                if (argv[index][0] == '%') {
                        SHELL_JOB_T * job = job_by_spec(argv[index]);
                        if (job == NULL) {
                                shell_error("kill: %s: no such job",
                                            argv[index]);
                                status = 1;
                                continue;
                        }
                        target = job_control_on() ? -job->pid : job->pid;
                } else {
                        char * end = NULL;
                        long pid   = strtol(argv[index], &end, 10);
                        if (end == argv[index] || *end != '\0') {
                                shell_error("kill: %s: invalid pid",
                                            argv[index]);
                                status = 1;
                                continue;
                        }
                        target = (pid_t)pid;
                }
                if (kill(target, signal) == -1) {
                        shell_error(
                            "kill: %s: %s", argv[index], strerror(errno));
                        status = 1;
                }
        }
        return status;
}

static void print_shell_quoted(const char * text) {
        putchar('\'');
        for (const char * p = text; *p != '\0'; p++) {
                if (*p == '\'')
                        fputs("'\\''", stdout);
                else
                        putchar(*p);
        }
        putchar('\'');
}

static void function_remove(const char * name) {
        SHELL_FUNCTION_T ** link = &shell_functions;

        while (*link != NULL) {
                if (strcmp((*link)->name, name) == 0) {
                        SHELL_FUNCTION_T * dead = *link;
                        *link                   = dead->next;
                        free(dead->name);
                        free(dead);
                        return;
                }
                link = &(*link)->next;
        }
}

static int builtin_times(void) {
        struct tms t;
        long ticks = sysconf(_SC_CLK_TCK);
        if (ticks <= 0 || times(&t) == (clock_t)-1) return 1;
        double self_user  = (double)t.tms_utime / ticks;
        double self_sys   = (double)t.tms_stime / ticks;
        double child_user = (double)t.tms_cutime / ticks;
        double child_sys  = (double)t.tms_cstime / ticks;
        printf("%dm%.3fs %dm%.3fs\n",
               (int)(self_user / 60),
               self_user - ((int)(self_user / 60)) * 60,
               (int)(self_sys / 60),
               self_sys - ((int)(self_sys / 60)) * 60);
        printf("%dm%.3fs %dm%.3fs\n",
               (int)(child_user / 60),
               child_user - ((int)(child_user / 60)) * 60,
               (int)(child_sys / 60),
               child_sys - ((int)(child_sys / 60)) * 60);
        return 0;
}

static int limit_resource(char option, int * resource, rlim_t * scale) {
        *scale = 1;
        switch (option) {
        case 'c':
                *resource = RLIMIT_CORE;
                return 0;
        case 'd':
                *resource = RLIMIT_DATA;
                return 0;
        case 'f':
                *resource = RLIMIT_FSIZE;
                *scale    = 512;
                return 0;
        case 'l':
                *resource = RLIMIT_MEMLOCK;
                return 0;
        case 'm':
                *resource = RLIMIT_RSS;
                return 0;
        case 'n':
                *resource = RLIMIT_NOFILE;
                return 0;
        case 's':
                *resource = RLIMIT_STACK;
                return 0;
        case 't':
                *resource = RLIMIT_CPU;
                return 0;
#ifdef RLIMIT_AS
        case 'v':
                *resource = RLIMIT_AS;
                return 0;
#endif
#ifdef RLIMIT_NPROC
        case 'u':
                *resource = RLIMIT_NPROC;
                return 0;
#endif
        default:
                return -1;
        }
}

static int builtin_ulimit(size_t argc, char ** argv) {
        bool hard          = false;
        bool soft          = false;
        char option        = 'f';
        const char * limit = NULL;
        size_t index       = 1;

        for (; index < argc; index++) {
                if (strcmp(argv[index], "-H") == 0)
                        hard = true;
                else if (strcmp(argv[index], "-S") == 0)
                        soft = true;
                else if (strcmp(argv[index], "-a") == 0) {
                        static const char opts[] = "cdf lmnstuv";
                        for (const char * o = opts; *o; o++) {
                                if (*o == ' ') continue;
                                int resource;
                                rlim_t scale;
                                if (limit_resource(*o, &resource, &scale) != 0)
                                        continue;
                                struct rlimit r;
                                if (getrlimit(resource, &r) == 0)
                                        printf("-%c: %s\n",
                                               *o,
                                               r.rlim_cur == RLIM_INFINITY
                                                   ? "unlimited"
                                                   : (r.rlim_cur == 0 ? "0"
                                                                      : "set"));
                        }
                        return 0;
                } else if (argv[index][0] == '-' && argv[index][1] != '\0' &&
                           argv[index][2] == '\0')
                        option = argv[index][1];
                else
                        limit = argv[index];
        }
        int resource;
        rlim_t scale;
        if (limit_resource(option, &resource, &scale) != 0) {
                shell_error("ulimit: unsupported option -%c", option);
                return 1;
        }
        struct rlimit current;
        if (getrlimit(resource, &current) != 0) {
                shell_error("ulimit: %s", strerror(errno));
                return 1;
        }
        if (limit == NULL) {
                rlim_t value =
                    (soft || !hard) ? current.rlim_cur : current.rlim_max;
                if (value == RLIM_INFINITY)
                        puts("unlimited");
                else
                        printf("%llu\n", (unsigned long long)(value / scale));
                return 0;
        }
        rlim_t value;
        if (strcmp(limit, "unlimited") == 0)
                value = RLIM_INFINITY;
        else {
                char * end                = NULL;
                unsigned long long parsed = strtoull(limit, &end, 10);
                if (end == limit || *end != '\0') {
                        shell_error("ulimit: invalid limit: %s", limit);
                        return 1;
                }
                value = (rlim_t)parsed * scale;
        }
        struct rlimit next = current;
        if (hard || !soft) next.rlim_max = value;
        if (soft || !hard) next.rlim_cur = value;
        if (setrlimit(resource, &next) != 0) {
                shell_error("ulimit: %s", strerror(errno));
                return 1;
        }
        return 0;
}

static int builtin_readonly(size_t argc, char ** argv) {
        bool print     = false;
        bool array_flag = false;
        bool assoc_flag = false;
        size_t index   = 1;

        for (; index < argc; index++) {
                if (argv[index][0] != '-' || argv[index][1] == '\0') break;
                if (strcmp(argv[index], "--") == 0) { index++; break; }
                for (const char * o = argv[index] + 1; *o != '\0'; o++) {
                        switch (*o) {
                        case 'p': print = true; break;
                        case 'a': array_flag = true; break;
                        case 'A': assoc_flag = true; break;
                        case 'f': break; /* readonly functions: later */
                        default:
                                shell_error("readonly: invalid option -%c", *o);
                                return 2;
                        }
                }
        }
        if (print || index >= argc) {
                shellvar_print(false, true);
                return 0;
        }
        for (size_t i = index; i < argc; i++) {
                WORD_T * array_word =
                    pending_array_items != NULL && i < pending_array_count
                        ? pending_array_items[i]
                        : NULL;
                if (array_word != NULL && array_word->elements != NULL
                    && array_word->elements->type == WE_ARRAY) {
                        char * name = shell_strdup(argv[i]);
                        if (!shellvar_exists(name))
                                (void)shellvar_set_exported(name, NULL, false);
                        if (array_flag || assoc_flag)
                                (void)shellvar_make_array(name, assoc_flag);
                        (void)assign_array_word(array_word);
                        (void)shellvar_readonly(name);
                        free(name);
                        continue;
                }
                char * equals   = strchr(argv[i], '=');
                size_t name_len = equals == NULL ? strlen(argv[i])
                                                 : (size_t)(equals - argv[i]);
                char * name     = shell_strndup(argv[i], name_len);
                if (!env_name_valid(name)) {
                        shell_error("readonly: %s: bad variable name", name);
                        free(name);
                        if (!shell_interactive) {
                                shell_exit_requested = true;
                                shell_exit_status    = 2;
                        }
                        return 2;
                }
                if (equals != NULL) apply_assignment(argv[i]);
                (void)shellvar_readonly(name);
                free(name);
        }
        return 0;
}

static void job_add_state(pid_t pid, const char * command, bool stopped) {
        SHELL_JOB_T * job = mem_alloc(sizeof(*job));

        job->id      = next_job_id++;
        job->pid     = pid;
        job->command = shell_strdup(command == NULL ? "job" : command);
        job->running = !stopped;
        job->stopped = stopped;
        job->done    = false;
        job->status  = 0;
        job->next    = shell_jobs;
        shell_jobs   = job;
}

static void job_add(pid_t pid, const char * command) {
        job_add_state(pid, command, false);
}

static void job_reap(void) {
        for (SHELL_JOB_T * job = shell_jobs; job != NULL; job = job->next) {
                int status;
                pid_t result;

                if (!job->running) continue;
                result = waitpid(
                    job->pid, &status, WNOHANG | WUNTRACED | WCONTINUED);
                if (result == job->pid && WIFSTOPPED(status)) {
                        job->running = false;
                        job->stopped = true;
                        job->status  = 128 + WSTOPSIG(status);
                } else if (result == job->pid && WIFCONTINUED(status)) {
                        job->running = true;
                        job->stopped = false;
                } else if (result == job->pid) {
                        job->running = false;
                        job->done    = true;
                        job->status  = WIFEXITED(status) ? WEXITSTATUS(status)
                                       : WIFSIGNALED(status)
                                           ? 128 + WTERMSIG(status)
                                           : 1;
                } else if (result == -1 && errno == ECHILD) {
                        job->running = false;
                        job->done    = true;
                }
        }
}

static SHELL_JOB_T * job_by_spec(const char * spec) {
        SHELL_JOB_T * newest   = NULL;
        SHELL_JOB_T * previous = NULL;

        for (SHELL_JOB_T * job = shell_jobs; job != NULL; job = job->next) {
                if (newest == NULL || job->id > newest->id) {
                        previous = newest;
                        newest   = job;
                } else if (previous == NULL || job->id > previous->id) {
                        previous = job;
                }
        }
        if (spec == NULL || spec[0] == '\0' || strcmp(spec, "%") == 0 ||
            strcmp(spec, "%+") == 0 || strcmp(spec, "%%") == 0)
                return newest;
        if (strcmp(spec, "%-") == 0) return previous;
        if (spec[0] == '%') spec++;
        if (spec[0] == '\0') return newest;
        if (spec[0] >= '0' && spec[0] <= '9') {
                int wanted = (int)strtol(spec, NULL, 10);
                for (SHELL_JOB_T * job = shell_jobs; job != NULL;
                     job               = job->next) {
                        if (job->id == wanted || (pid_t)wanted == job->pid)
                                return job;
                }
                return NULL;
        }
        bool contains = spec[0] == '?';
        if (contains) spec++;
        for (SHELL_JOB_T * job = shell_jobs; job != NULL; job = job->next) {
                const char * where =
                    contains ? strstr(job->command, spec) : job->command;
                if (where != NULL &&
                    (contains ||
                     strncmp(job->command, spec, strlen(spec)) == 0))
                        return job;
        }
        return NULL;
}

static void job_remove(SHELL_JOB_T * target) {
        SHELL_JOB_T ** link = &shell_jobs;

        while (*link != NULL) {
                if (*link == target) {
                        SHELL_JOB_T * dead = *link;
                        *link              = dead->next;
                        free(dead->command);
                        free(dead);
                        return;
                }
                link = &(*link)->next;
        }
}

static void describe_command(COMMAND_T * command, BUF * out);

static void describe_word_list(WORD_LIST_T * words, BUF * out) {
        for (WORD_LIST_T * word = words; word != NULL; word = word->next) {
                char * text = render_word(&word->word);
                if (out->len > 0) buf_putc(out, ' ');
                buf_append(out, text);
                free(text);
        }
}

static void describe_command(COMMAND_T * command, BUF * out) {
        if (command == NULL) return;
        switch (command->type) {
        case CMD_SIMPLE:
                if (command->body.simple != NULL)
                        describe_word_list(command->body.simple->words, out);
                break;
        case CMD_CONNECTION: {
                CONNECTION_CMD_T * connection = command->body.connection;
                const char * connector        = "?";
                if (connection == NULL) break;
                switch (connection->connector) {
                case CONN_PIPE:
                        connector = "|";
                        break;
                case CONN_BAR_AND:
                        connector = "|&";
                        break;
                case CONN_AND_AND:
                        connector = "&&";
                        break;
                case CONN_OR_OR:
                        connector = "||";
                        break;
                case CONN_AMP:
                        connector = "&";
                        break;
                case CONN_SEMI:
                        connector = ";";
                        break;
                }
                describe_command(connection->left, out);
                buf_append(out, " ");
                buf_append(out, connector);
                buf_append(out, " ");
                describe_command(connection->right, out);
                break;
        }
        case CMD_IF:
                buf_append(out, "if");
                break;
        case CMD_FOR:
                buf_append(out, "for");
                break;
        case CMD_WHILE:
                buf_append(out, "while");
                break;
        case CMD_UNTIL:
                buf_append(out, "until");
                break;
        case CMD_CASE:
                buf_append(out, "case");
                break;
        case CMD_FUNCTION_DEF:
                buf_append(out, "function");
                break;
        case CMD_GROUP:
                buf_append(out, "{ ...; }");
                break;
        case CMD_SUBSHELL:
                buf_append(out, "( ... )");
                break;
        default:
                buf_append(out, "command");
                break;
        }
}

static int builtin_jobs(size_t argc, char ** argv) {
        bool show_pid = false;
        bool pid_only = false;
        bool execute  = false;
        size_t first  = argc;

        for (size_t i = 1; i < argc; i++) {
                if (strcmp(argv[i], "-l") == 0)
                        show_pid = true;
                else if (strcmp(argv[i], "-p") == 0)
                        pid_only = true;
                else if (strcmp(argv[i], "-x") == 0) {
                        execute = true;
                        first   = i + 1;
                        break;
                }
        }
        job_reap();
        if (execute) {
                if (first >= argc)
                        return 0;
                ARGV command = {0};
                for (size_t i = first; i < argc; i++) {
                        if (argv[i][0] == '%') {
                                SHELL_JOB_T *job = job_by_spec(argv[i]);
                                if (job == NULL) {
                                        shell_error("jobs: %s: no such job", argv[i]);
                                        argv_free(&command);
                                        return 1;
                                }
                                char pid_text[32];
                                snprintf(pid_text, sizeof(pid_text), "%ld", (long)job->pid);
                                argv_push(&command, shell_strdup(pid_text));
                        } else {
                                argv_push(&command, shell_strdup(argv[i]));
                        }
                }
                int status = 0;
                if (command.len > 0) {
                        if (builtin_name(command.items[0]))
                                status = run_builtin(command.items, command.len);
                        else
                                status = run_external(command.items);
                }
                argv_free(&command);
                return status;
        }
        int newest   = -1;
        int previous = -1;
        for (SHELL_JOB_T * job = shell_jobs; job != NULL; job = job->next) {
                if (job->id > newest) {
                        previous = newest;
                        newest   = job->id;
                } else if (job->id > previous) {
                        previous = job->id;
                }
        }
        for (int id = 1; id < next_job_id; id++) {
                SHELL_JOB_T * job = NULL;
                for (SHELL_JOB_T * entry = shell_jobs; entry != NULL;
                     entry               = entry->next) {
                        if (entry->id == id) {
                                job = entry;
                                break;
                        }
                }
                if (job == NULL) continue;
                if (pid_only) {
                        printf("%ld\n", (long)job->pid);
                        continue;
                }
                char mark = id == newest ? '+' : id == previous ? '-' : ' ';
                printf("[%d] %c %-8s",
                       job->id,
                       mark,
                       job->running   ? "Running"
                       : job->stopped ? "Stopped"
                                      : (job->done ? "Done" : "Stopped"));
                if (show_pid) printf(" %ld", (long)job->pid);
                printf(" %s\n", job->command);
        }
        SHELL_JOB_T * job = shell_jobs;
        while (job != NULL) {
                SHELL_JOB_T * next = job->next;
                if (job->done) job_remove(job);
                job = next;
        }
        return 0;
}

static int builtin_fg(size_t argc, char ** argv) {
        SHELL_JOB_T * job = job_by_spec(argc > 1 ? argv[1] : NULL);

        if (job == NULL) {
                shell_error("fg: no such job");
                return 2;
        }
        bool jc = job_control_on();
        if (jc) terminal_give(job->pid);
        if (jc)
                (void)kill(-job->pid, SIGCONT);
        else
                (void)kill(job->pid, SIGCONT);
        int status;
        pid_t waited = jc ? waitpid(-job->pid, &status, WUNTRACED)
                          : waitpid(job->pid, &status, 0);
        if (waited == -1) {
                shell_error("fg: %ld: %s", (long)job->pid, strerror(errno));
                job_remove(job);
                if (jc) terminal_take();
                return 1;
        }
        if (WIFSTOPPED(status)) {
                job->running = false;
                job->stopped = true;
                if (jc) terminal_take();
                return 128 + WSTOPSIG(status);
        }
        int result = WIFEXITED(status)     ? WEXITSTATUS(status)
                     : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
                                           : 1;
        job_remove(job);
        if (jc) terminal_take();
        return result;
}

static int builtin_bg(size_t argc, char ** argv) {
        SHELL_JOB_T * job = job_by_spec(argc > 1 ? argv[1] : NULL);

        if (job == NULL) {
                shell_error("bg: no such job");
                return 2;
        }
        if ((job_control_on() ? kill(-job->pid, SIGCONT)
                              : kill(job->pid, SIGCONT)) == -1) {
                shell_error("bg: %ld: %s", (long)job->pid, strerror(errno));
                return 1;
        }
        job->running = true;
        job->stopped = false;
        printf("[%d] %s &\n", job->id, job->command);
        return 0;
}

typedef struct {
        const char * name;
        char flag;
        bool * value;
} SHELL_OPTION_T;

static bool * option_value(const char * name) {
        if (strcmp(name, "allexport") == 0) return &opt_allexport;
        if (strcmp(name, "errexit") == 0) return &opt_errexit;
        if (strcmp(name, "monitor") == 0) return &opt_monitor;
        if (strcmp(name, "noclobber") == 0) return &opt_noclobber;
        if (strcmp(name, "noexec") == 0) return &opt_noexec;
        if (strcmp(name, "noglob") == 0) return &opt_noglob;
        if (strcmp(name, "notify") == 0) return &opt_notify;
        if (strcmp(name, "nounset") == 0) return &opt_nounset;
        if (strcmp(name, "verbose") == 0) return &opt_verbose;
        if (strcmp(name, "xtrace") == 0) return &opt_xtrace;
        if (strcmp(name, "pipefail") == 0) return &opt_pipefail;
        if (strcmp(name, "emacs") == 0) return &opt_emacs;
        if (strcmp(name, "vi") == 0) return &opt_vi;
        if (strcmp(name, "ignoreeof") == 0) return &opt_ignoreeof;
        if (strcmp(name, "xpg_echo") == 0) return &opt_xpg_echo;
        if (strcmp(name, "posix") == 0) return &opt_posix;
        if (strcmp(name, "braceexpand") == 0) return &opt_braceexpand;
        return NULL;
}

static bool * option_by_flag(char flag) {
        switch (flag) {
        case 'a':
                return &opt_allexport;
        case 'b':
                return &opt_notify;
        case 'C':
                return &opt_noclobber;
        case 'e':
                return &opt_errexit;
        case 'E':
                return &opt_errtrace;
        case 'T':
                return &opt_functrace;
        case 'f':
                return &opt_noglob;
        case 'H':
                return &shop_histexpand;
        case 'B':
                return &opt_braceexpand;
        case 'm':
                return &opt_monitor;
        case 'n':
                return &opt_noexec;
        case 'u':
                return &opt_nounset;
        case 'v':
                return &opt_verbose;
        case 'x':
                return &opt_xtrace;
        default:
                return NULL;
        }
}

static const struct {
        const char * name;
        char flag;
} option_names[] = {
    {"allexport", 'a'},
    {"errexit",   'e'},
    {"errtrace",  'E'},
    {"functrace", 'T'},
    {"monitor",   'm'},
    {"noclobber", 'C'},
    {"noexec",    'n'},
    {"noglob",    'f'},
    {"notify",    'b'},
    {"nounset",   'u'},
    {"verbose",   'v'},
    {"xtrace",    'x'},
    {"pipefail",  0  },
    {"emacs",     0  },
    {"vi",        0  },
    {"ignoreeof", 0  },
    {"xpg_echo",  0  },
    {"posix",     0  },
};

static void shell_option_set(const char * name, bool enable);

bool selsh_set_option_by_flag(char flag, bool enable) {
        bool * value = option_by_flag(flag);
        if (value == NULL) return false;
        *value = enable;
        return true;
}

bool selsh_set_option_by_name(const char * name, bool enable) {
        if (option_value(name) == NULL) return false;
        shell_option_set(name, enable);
        return true;
}

static const char * shellopts_value(char * scratch, size_t cap) {
        size_t used = 0;
        scratch[0] = '\0';
        for (size_t i = 0; i < sizeof(option_names) / sizeof(option_names[0]); i++) {
                bool * value = option_value(option_names[i].name);
                if (value == NULL || !*value) continue;
                int written = snprintf(scratch + used, cap - used, "%s%s",
                                       used == 0 ? "" : ":", option_names[i].name);
                if (written < 0) break;
                used += (size_t)written;
        }
        return scratch;
}

static void shell_option_set(const char * name, bool enable) {
        bool * value = option_value(name);
        if (value == NULL) return;
        *value = enable;
        if (strcmp(name, "emacs") == 0 && enable) {
                opt_vi = false;
        } else if (strcmp(name, "vi") == 0 && enable) {
                opt_emacs = false;
        }
}

static void option_print_replayable(bool replayable) {
        for (size_t i = 0; i < sizeof(option_names) / sizeof(option_names[0]);
             i++) {
                bool * value = option_value(option_names[i].name);
                bool enabled = value != NULL && *value;
                if (replayable)
                        printf("set %co %s\n",
                               enabled ? '-' : '+',
                               option_names[i].name);
                else
                        printf("%-15s %s\n",
                               option_names[i].name,
                               enabled ? "on" : "off");
        }
}

static int builtin_setopt(size_t argc, char ** argv, bool unset) {
        if (argc == 1) {
                option_print(true);
                return 0;
        }
        if (argc == 2 && strcmp(argv[1], "-a") == 0) {
                option_print(false);
                return 0;
        }
        int status = 0;
        for (size_t i = 1; i < argc; i++) {
                const char * name = argv[i];
                bool enable       = !unset;
                OPTION_ID id;
                if (!option_by_name(name, &id) && strncmp(name, "no", 2) == 0 &&
                    option_by_name(name + 2, &id)) {
                        enable = false;
                } else if (!option_by_name(name, &id)) {
                        shell_error("%s: unknown option: %s",
                                    unset ? "unsetopt" : "setopt",
                                    name);
                        status = 1;
                        continue;
                }
                option_set(id, enable);
        }
        return status;
}

static const char * const shell_builtin_names[] = {
    ":",        "echo",    "cd",    "pwd",   "exit",    "export",
    "unset",    "test",    "[",     "true",  "false",   "break",
    "continue", "return",  "shift", "set",   "eval",    "trap",
    "read",     "printf",  ".",     "exec",  "wait",    "command",
    "type",     "umask",   "kill",  "times", "ulimit",  "readonly",
    "getopts",  "jobs",    "fg",    "bg",    "setopt",  "unsetopt",
    "alias",    "unalias", "hash",  "fc",    "builtin", "local",
    "declare",  "typeset", "shopt", "let",   "source",  "history",
    "pushd",    "popd",    "dirs",  "bind",  "mapfile", "readarray",
    "disown",   "complete", "compgen", "compopt",
};

static bool completion_prefix(const char * name, const char * prefix,
                              size_t prefix_len) {
        if (option_get(OPT_COMPLETE_FUZZY)) {
                size_t matched = 0;
                for (size_t i = 0; name[i] != '\0' && matched < prefix_len; i++) {
                        if (name[i] == prefix[matched]) matched++;
                }
                return matched == prefix_len;
        }
        if (option_get(OPT_COMPLETE_CASE) || rl_completion_ignore_case)
                return strncasecmp(name, prefix, prefix_len) == 0;
        return strncmp(name, prefix, prefix_len) == 0;
}

typedef struct completion_spec {
        char *command;
        char *kind; /* function, wordlist, action */
        char *value;
        struct completion_spec *next;
} COMPLETION_SPEC_T;

static COMPLETION_SPEC_T *completion_specs;

static COMPLETION_SPEC_T * completion_find(const char * command) {
        for (COMPLETION_SPEC_T *spec = completion_specs; spec != NULL; spec = spec->next) {
                if ((command == NULL && spec->command == NULL)
                    || (command != NULL && spec->command != NULL
                        && strcmp(spec->command, command) == 0))
                        return spec;
        }
        return NULL;
}

static void completion_remove(const char * command) {
        COMPLETION_SPEC_T **link = &completion_specs;
        while (*link != NULL) {
                COMPLETION_SPEC_T *spec = *link;
                if ((command == NULL && spec->command == NULL)
                    || (command != NULL && spec->command != NULL
                        && strcmp(spec->command, command) == 0)) {
                        *link = spec->next;
                        free(spec->command);
                        free(spec->kind);
                        free(spec->value);
                        free(spec);
                        return;
                }
                link = &spec->next;
        }
}

static void completion_set(const char * command, const char * kind, const char * value) {
        COMPLETION_SPEC_T *spec = completion_find(command);
        if (spec == NULL) {
                spec = mem_alloc(sizeof(*spec));
                memset(spec, 0, sizeof(*spec));
                spec->command = command == NULL ? NULL : shell_strdup(command);
                spec->next = completion_specs;
                completion_specs = spec;
        }
        free(spec->kind);
        free(spec->value);
        spec->kind = shell_strdup(kind);
        spec->value = shell_strdup(value);
}

static void completion_print_one(COMPLETION_SPEC_T *spec) {
        fputs("complete ", stdout);
        if (strcmp(spec->kind, "function") == 0)
                printf("-F %s", spec->value);
        else if (strcmp(spec->kind, "wordlist") == 0) {
                char *quoted = shell_quote_string(spec->value);
                printf("-W %s", quoted);
                free(quoted);
        }
        else
                printf("-A %s", spec->value);
        if (spec->command != NULL)
                printf(" %s", spec->command);
        putchar('\n');
}

typedef struct {
        const char *prefix;
        size_t prefix_len;
        ARGV *out;
} COMPGEN_CTX;

static bool compgen_var_cb(const char * name, const char * value, void * arg) {
        COMPGEN_CTX *ctx = arg;
        (void)value;
        if (strncmp(name, ctx->prefix, ctx->prefix_len) == 0)
                argv_push(ctx->out, shell_strdup(name));
        return true;
}

static bool compgen_export_cb(const char * name, const char * value, void * arg) {
        COMPGEN_CTX *ctx = arg;
        (void)value;
        if (shellvar_is_exported(name)
            && strncmp(name, ctx->prefix, ctx->prefix_len) == 0)
                argv_push(ctx->out, shell_strdup(name));
        return true;
}

static void compgen_path(const char *prefix, bool directories_only, ARGV *out) {
        const char *slash = strrchr(prefix, '/');
        char *dir = slash == NULL ? shell_strdup("")
                                 : shell_strndup(prefix, (size_t)(slash - prefix) + 1);
        const char *base = slash == NULL ? prefix : slash + 1;
        const char *open_path = dir[0] == '\0' ? "." : dir;
        DIR *directory = opendir(open_path);
        if (directory == NULL) {
                free(dir);
                return;
        }
        size_t base_len = strlen(base);
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                        continue;
                if (strncmp(entry->d_name, base, base_len) != 0)
                        continue;
                BUF full;
                buf_init(&full);
                buf_append(&full, dir);
                buf_append(&full, entry->d_name);
                struct stat info;
                bool is_dir = stat(full.data, &info) == 0 && S_ISDIR(info.st_mode);
                if (!directories_only || is_dir)
                        argv_push(out, buf_steal(&full));
                else
                        free(full.data);
        }
        closedir(directory);
        free(dir);
}

static bool compgen_command_emit(const char *name, void *arg) {
        COMPGEN_CTX *ctx = arg;
        argv_push(ctx->out, shell_strdup(name));
        return true;
}

static void compgen_action(const char *action, const char *prefix, ARGV *out) {
        COMPGEN_CTX ctx = {.prefix = prefix, .prefix_len = strlen(prefix), .out = out};

        if (strcmp(action, "command") == 0) {
                selsh_complete_command(prefix, compgen_command_emit, &ctx);
        } else if (strcmp(action, "builtin") == 0) {
                for (size_t i = 0; i < sizeof(shell_builtin_names) / sizeof(shell_builtin_names[0]); i++)
                        if (strncmp(shell_builtin_names[i], prefix, ctx.prefix_len) == 0)
                                argv_push(out, shell_strdup(shell_builtin_names[i]));
        } else if (strcmp(action, "function") == 0) {
                for (SHELL_FUNCTION_T *fn = shell_functions; fn != NULL; fn = fn->next)
                        if (strncmp(fn->name, prefix, ctx.prefix_len) == 0)
                                argv_push(out, shell_strdup(fn->name));
        } else if (strcmp(action, "alias") == 0) {
                for (const char *name = NULL; (name = alias_next_name(name)) != NULL;)
                        if (strncmp(name, prefix, ctx.prefix_len) == 0)
                                argv_push(out, shell_strdup(name));
        } else if (strcmp(action, "variable") == 0) {
                shellvar_each(compgen_var_cb, &ctx);
        } else if (strcmp(action, "export") == 0) {
                shellvar_each(compgen_export_cb, &ctx);
        } else if (strcmp(action, "file") == 0) {
                compgen_path(prefix, false, out);
        } else if (strcmp(action, "directory") == 0) {
                compgen_path(prefix, true, out);
        } else if (strcmp(action, "keyword") == 0) {
                static const char *const keywords[] = {
                    "if", "then", "else", "elif", "fi", "case", "esac", "for", "select",
                    "while", "until", "do", "done", "in", "function", "time", "coproc",
                };
                for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++)
                        if (strncmp(keywords[i], prefix, ctx.prefix_len) == 0)
                                argv_push(out, shell_strdup(keywords[i]));
        } else if (strcmp(action, "signal") == 0) {
                for (size_t i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++)
                        if (strncmp(signal_names[i].name, prefix, ctx.prefix_len) == 0)
                                argv_push(out, shell_strdup(signal_names[i].name));
        } else if (strcmp(action, "shopt") == 0) {
                for (size_t i = 0; i < sizeof(shopt_entries) / sizeof(shopt_entries[0]); i++)
                        if (strncmp(shopt_entries[i].name, prefix, ctx.prefix_len) == 0)
                                argv_push(out, shell_strdup(shopt_entries[i].name));
        } else if (strcmp(action, "arrayvar") == 0) {
                shellvar_each(compgen_var_cb, &ctx);
        }
}

static const char * completion_action_from_letter(char letter) {
        switch (letter) {
        case 'c': return "command";
        case 'b': return "builtin";
        case 'a': return "alias";
        case 'f': return "file";
        case 'd': return "directory";
        case 'v': return "variable";
        case 'e': return "export";
        case 'k': return "keyword";
        case 's': return "signal";
        default: return NULL;
        }
}

static int complete_parse(size_t argc, char **argv, bool compgen_mode) {
        const char *kind = NULL;
        const char *value = NULL;
        const char *wordlist = NULL;
        bool print = false;
        bool remove = false;
        ARGV commands = {0};
        ARGV generated = {0};

        for (size_t i = 1; i < argc; i++) {
                const char *arg = argv[i];
                if (arg[0] == '-' && arg[1] != '\0') {
                        for (size_t pos = 1; arg[pos] != '\0'; pos++) {
                                char letter = arg[pos];
                                const char *needs = NULL;
                                if (strchr("FWAoSPXG", letter) != NULL) {
                                        if (arg[pos + 1] != '\0') {
                                                needs = arg + pos + 1;
                                                pos = strlen(arg);
                                        } else if (i + 1 < argc) {
                                                needs = argv[++i];
                                        } else {
                                                shell_error("%s: -%c requires an argument",
                                                            compgen_mode ? "compgen" : "complete",
                                                            letter);
                                                return 2;
                                        }
                                }
                                switch (letter) {
                                case 'F': kind = "function"; value = needs; break;
                                case 'W': kind = "wordlist"; value = needs; wordlist = needs; break;
                                case 'A': kind = "action"; value = needs; break;
                                case 'p': print = true; break;
                                case 'r': remove = true; break;
                                case 'o': case 'S': case 'P': case 'X': case 'G': break;
                                default: {
                                        const char *action = completion_action_from_letter(letter);
                                        if (action != NULL) {
                                                kind = "action";
                                                value = action;
                                        }
                                        break;
                                }
                                }
                        }
                } else {
                        argv_push(&commands, shell_strdup(arg));
                }
        }

        if (compgen_mode) {
                const char *prefix = commands.len > 0 ? commands.items[0] : "";
                if (wordlist != NULL) {
                        char *copy = shell_strdup(wordlist);
                        char *save = NULL;
                        for (char *word = strtok_r(copy, ifs_value(), &save); word != NULL;
                             word = strtok_r(NULL, ifs_value(), &save))
                                if (completion_prefix(word, prefix, strlen(prefix)))
                                        argv_push(&generated, shell_strdup(word));
                        free(copy);
                }
                if (kind != NULL && strcmp(kind, "action") == 0)
                        compgen_action(value, prefix, &generated);
                for (size_t i = 0; i < generated.len; i++) {
                        bool duplicate = false;
                        for (size_t j = 0; j < i; j++) {
                                if (strcmp(generated.items[j], generated.items[i]) == 0) {
                                        duplicate = true;
                                        break;
                                }
                        }
                        if (!duplicate)
                                puts(generated.items[i]);
                }
                argv_free(&commands);
                argv_free(&generated);
                return 0;
        }

        if (remove) {
                if (commands.len == 0) {
                        while (completion_specs != NULL)
                                completion_remove(completion_specs->command);
                } else {
                        for (size_t i = 0; i < commands.len; i++)
                                completion_remove(commands.items[i]);
                }
                argv_free(&commands);
                return 0;
        }
        if (kind != NULL) {
                if (commands.len == 0) {
                        completion_set(NULL, kind, value);
                } else {
                        for (size_t i = 0; i < commands.len; i++)
                                completion_set(commands.items[i], kind, value);
                }
        } else {
                bool list_all = commands.len == 0;
                for (COMPLETION_SPEC_T *spec = completion_specs; spec != NULL; spec = spec->next) {
                        bool wanted = list_all || print;
                        for (size_t i = 0; wanted && i < commands.len; i++) {
                                if ((spec->command == NULL && strcmp(commands.items[i], "-D") == 0)
                                    || (spec->command != NULL
                                        && strcmp(spec->command, commands.items[i]) == 0))
                                        wanted = true;
                        }
                        if (list_all || (print && wanted))
                                completion_print_one(spec);
                }
        }
        argv_free(&commands);
        return 0;
}

static void completion_words(const char *line, size_t cursor, ARGV *words) {
        const char *p = line;
        const char *end = line + cursor;
        while (p < end) {
                while (p < end && (*p == ' ' || *p == '\t'))
                        p++;
                if (p >= end)
                        break;
                const char *start = p;
                while (p < end && *p != ' ' && *p != '\t')
                        p++;
                argv_push(words, shell_strndup(start, (size_t)(p - start)));
        }
        if (cursor > 0 && (line[cursor - 1] == ' ' || line[cursor - 1] == '\t'))
                argv_push(words, shell_strdup(""));
}

static void completion_set_array(const char *name, ARGV *items) {
        (void)shellvar_make_array(name, false);
        shellvar_array_clear(name);
        for (size_t i = 0; i < items->len; i++) {
                char key[32];
                snprintf(key, sizeof(key), "%zu", i);
                (void)shellvar_array_set(name, key, items->items[i]);
        }
}

static bool completion_collect_cb(const char *key, const char *value, void *arg) {
        (void)key;
        argv_push(arg, shell_strdup(value == NULL ? "" : value));
        return true;
}



bool selsh_complete_spec(const char *line, size_t cursor,
                        bool (*emit)(const char *name, void *arg), void *arg) {
        ARGV words = {0};
        ARGV candidates = {0};

        completion_words(line, cursor, &words);
        if (words.len < 2) {
                argv_free(&words);
                return false;
        }
        const char *command = words.items[0];
        const char *current = words.items[words.len - 1];
        const char *previous = words.len > 2 ? words.items[words.len - 2] : "";
        COMPLETION_SPEC_T *spec = completion_find(command);
        if (spec == NULL)
                spec = completion_find(NULL);
        if (spec == NULL) {
                argv_free(&words);
                return false;
        }

        if (strcmp(spec->kind, "wordlist") == 0) {
                char *copy = shell_strdup(spec->value);
                char *save = NULL;
                const char *ifs = ifs_value();
                for (char *word = strtok_r(copy, ifs, &save); word != NULL;
                     word = strtok_r(NULL, ifs, &save)) {
                        if (completion_prefix(word, current, strlen(current)))
                                argv_push(&candidates, shell_strdup(word));
                }
                free(copy);
        } else if (strcmp(spec->kind, "function") == 0) {
                completion_nospace = false;
                completion_set_array("COMP_WORDS", &words);
                char number[32];
                snprintf(number, sizeof(number), "%zu", words.len - 1);
                shell_setenv("COMP_CWORD", number, 1);
                shell_setenv("COMP_LINE", line, 1);
                snprintf(number, sizeof(number), "%zu", cursor);
                shell_setenv("COMP_POINT", number, 1);

                char *saved_positional[256];
                size_t saved_count = shell_positional_count;
                memcpy(saved_positional, shell_positional, sizeof(saved_positional));
                shell_positional[0] = (char *)command;
                shell_positional[1] = (char *)current;
                shell_positional[2] = (char *)previous;
                shell_positional_count = 3;

                BUF call;
                buf_init(&call);
                char *quoted = shell_quote_string(spec->value);
                buf_append(&call, quoted);
                free(quoted);
                const char *args[3] = {command, current, previous};
                for (size_t i = 0; i < 3; i++) {
                        buf_putc(&call, ' ');
                        quoted = shell_quote_string(args[i]);
                        buf_append(&call, quoted);
                        free(quoted);
                }
                (void)selsh_run_string(call.data);
                free(call.data);
                memcpy(shell_positional, saved_positional, sizeof(saved_positional));
                shell_positional_count = saved_count;

                shellvar_array_each("COMPREPLY", completion_collect_cb, &candidates);
        } else if (strcmp(spec->kind, "action") == 0) {
                compgen_action(spec->value, current, &candidates);
        }

        for (size_t i = 0; i < candidates.len; i++) {
                if (!emit(candidates.items[i], arg))
                        break;
        }
        argv_free(&candidates);
        argv_free(&words);
        return true;
}

static int builtin_complete(size_t argc, char **argv) {
        return complete_parse(argc, argv, false);
}

static int builtin_compgen(size_t argc, char **argv) {
        return complete_parse(argc, argv, true);
}

static int builtin_compopt(size_t argc, char ** argv) {
        for (size_t i = 1; i < argc; i++) {
                const char * arg = argv[i];
                if ((strcmp(arg, "-o") == 0 || strcmp(arg, "+o") == 0)
                    && i + 1 < argc) {
                        const char * option = argv[++i];
                        if (strcmp(option, "nospace") == 0)
                                completion_nospace = arg[0] == '-';
                }
        }
        return 0;
}

bool selsh_completion_nospace(void) { return completion_nospace; }

static int builtin_alias(size_t argc, char ** argv) {
        if (argc == 1 || (argc == 2 && strcmp(argv[1], "-p") == 0)) {
                for (const char * name = NULL;
                     (name = alias_next_name(name)) != NULL;)
                        printf("alias %s='%s'\n", name, alias_get(name));
                return 0;
        }
        int status = 0;
        for (size_t i = 1; i < argc; i++) {
                char * equals = strchr(argv[i], '=');
                if (equals != NULL) {
                        char * name =
                            shell_strndup(argv[i], (size_t)(equals - argv[i]));
                        if (!alias_set(name, equals + 1)) {
                                shell_error("alias: cannot set %s", name);
                                status = 1;
                        }
                        free(name);
                } else {
                        const char * value = alias_get(argv[i]);
                        if (value == NULL) {
                                shell_error("alias: %s: not found", argv[i]);
                                status = 1;
                        } else {
                                printf("alias %s='%s'\n", argv[i], value);
                        }
                }
        }
        return status;
}

static int builtin_unalias(size_t argc, char ** argv) {
        if (argc < 2) {
                shell_error("unalias: usage: unalias name ... | -a");
                return 2;
        }
        if (strcmp(argv[1], "-a") == 0) {
                alias_clear();
                return 0;
        }
        int status = 0;
        for (size_t i = 1; i < argc; i++) {
                if (!alias_remove(argv[i])) {
                        shell_error("unalias: %s: not found", argv[i]);
                        status = 1;
                }
        }
        return status;
}

static bool
print_var_callback(const char * name, const char * value, void * arg) {
        (void)arg;
        printf("%s=", name);
        if (value != NULL) print_shell_quoted(value);
        putchar('\n');
        return true;
}

static long history_spec_index(const char * spec, long count, long fallback) {
        if (spec == NULL || spec[0] == '\0') return fallback;
        char * end = NULL;
        long value = strtol(spec, &end, 10);
        if (end != spec && *end == '\0') {
                if (spec[0] == '-')
                        return count + value; /* -1 is the last entry */
                return value - 1;             /* 1 is the first entry */
        }
        size_t prefix_len = strlen(spec);
        for (long i = count - 1; i >= 0; i--) {
                const char * entry = selsh_history_at((size_t)i);
                if (entry != NULL && strncmp(entry, spec, prefix_len) == 0)
                        return i;
        }
        return -1;
}

static char * string_replace_first(const char * text,
                                   const char * old,
                                   const char * replacement) {
        const char * found = strstr(text, old);
        if (found == NULL) return shell_strdup(text);
        size_t before = (size_t)(found - text);
        size_t total =
            before + strlen(replacement) + strlen(found + strlen(old)) + 1;
        char * result = mem_alloc(total);
        memcpy(result, text, before);
        strcpy(result + before, replacement);
        strcat(result, found + strlen(old));
        return result;
}

static int builtin_fc(size_t argc, char ** argv) {
        bool list                 = false;
        bool reverse              = false;
        bool no_numbers           = false;
        bool substitute           = false;
        const char * editor       = NULL;
        const char * first_spec   = NULL;
        const char * last_spec    = NULL;
        const char * substitution = NULL;
        size_t index              = 1;

        for (; index < argc; index++) {
                const char * arg = argv[index];
                if (arg[0] != '-' || strcmp(arg, "-") == 0) break;
                if (strcmp(arg, "--") == 0) {
                        index++;
                        break;
                }
                for (const char * option = arg + 1; *option != '\0'; option++) {
                        switch (*option) {
                        case 'l':
                                list = true;
                                break;
                        case 'n':
                                no_numbers = true;
                                break;
                        case 'r':
                                reverse = true;
                                break;
                        case 's':
                                substitute = true;
                                break;
                        case 'e':
                                if (option[1] != '\0') {
                                        editor = option + 1;
                                        option += strlen(option) - 1;
                                } else if (index + 1 < argc) {
                                        editor = argv[++index];
                                }
                                break;
                        default:
                                shell_error("fc: invalid option -%c", *option);
                                return 2;
                        }
                }
        }
        if (substitute && index < argc && strchr(argv[index], '=') != NULL)
                substitution = argv[index++];
        if (index < argc) first_spec = argv[index++];
        if (index < argc) last_spec = argv[index++];

        long count = (long)selsh_history_count();
        if (count == 0) {
                shell_error("fc: no history");
                return 1;
        }

        long first = history_spec_index(
            first_spec, count, list ? count - 16 : count - 1);
        long last =
            history_spec_index(last_spec, count, list ? count - 1 : first);
        if (first < 0) first = 0;
        if (last < 0) last = 0;
        if (first >= count) first = count - 1;
        if (last >= count) last = count - 1;
        if (first > last) {
                long swap = first;
                first     = last;
                last      = swap;
        }

        if (list) {
                for (long step = 0; step <= last - first; step++) {
                        long i = reverse ? last - step : first + step;
                        if (no_numbers)
                                printf("\t%s\n", selsh_history_at((size_t)i));
                        else
                                printf("%ld\t%s\n",
                                       i + 1,
                                       selsh_history_at((size_t)i));
                }
                return 0;
        }

        if (substitute) {
                const char * command = selsh_history_at((size_t)last);
                char * result;
                if (substitution != NULL) {
                        const char * equals = strchr(substitution, '=');
                        char * old          = shell_strndup(
                            substitution, (size_t)(equals - substitution));
                        result = string_replace_first(command, old, equals + 1);
                        free(old);
                } else {
                        result = shell_strdup(command);
                }
                int status = selsh_run_string(result);
                selsh_history_push(result);
                free(result);
                return status;
        }

        const char * editor_name = editor;
        if (editor_name == NULL) editor_name = shellvar_get("FCEDIT");
        if (editor_name == NULL) editor_name = shellvar_get("EDITOR");
        if (editor_name == NULL) editor_name = "ed";
        if (strcmp(editor_name, "-") == 0) {
                const char * command = selsh_history_at((size_t)last);
                int status           = selsh_run_string(command);
                selsh_history_push(command);
                return status;
        }

        char template[] = "/tmp/selsh-fc-XXXXXX";
        int fd          = mkstemp(template);
        if (fd == -1) {
                shell_error("fc: mkstemp: %s", strerror(errno));
                return 1;
        }
        FILE * file = fdopen(fd, "w+");
        if (file == NULL) {
                close(fd);
                unlink(template);
                return 1;
        }
        for (long i = first; i <= last; i++)
                fprintf(file, "%s\n", selsh_history_at((size_t)i));
        fflush(file);

        size_t command_len = strlen(editor_name) + strlen(template) + 2;
        char * command     = mem_alloc(command_len);
        snprintf(command, command_len, "%s %s", editor_name, template);
        int editor_status = system(command);
        free(command);
        if (editor_status == -1)
                shell_error("fc: cannot run editor: %s", strerror(errno));

        rewind(file);
        char * line = NULL;
        size_t cap  = 0;
        ssize_t len;
        int status = 0;
        while ((len = getline(&line, &cap, file)) != -1) {
                if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';
                if (len == 0) continue;
                status = selsh_run_string(line);
                selsh_history_push(line);
        }
        free(line);
        fclose(file);
        unlink(template);
        return status;
}

static bool parse_unsigned_integer(const char * text, unsigned long * out) {
        const char * p      = text;
        unsigned long value = 0;

        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') {
                value = value * 10 + (unsigned long)(*p - '0');
                p++;
        }
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '\0') return false;
        *out = value;
        return true;
}

static bool trap_action_valid(const char * action) {
        STAREA_T * arena = stnew();
        TOKEN_T ctx[5];
        INPUT input = {
            .source = action, .cursor = action, .end = action + strlen(action)};

        memset(ctx, 0, sizeof(ctx));
        parse_error_clear();
        (void)parse_main(&input, ctx, arena);
        bool valid = !parse_error_pending();
        parse_error_clear();
        stdestroy(arena);
        return valid;
}

static void trap_reset_signal(int sig) {
        if (sig < 0) {
                char ** slot = trap_slot(sig);
                if (slot != NULL) {
                        free(*slot);
                        *slot = NULL;
                }
                return;
        }
        if (sig == 0) {
                free(shell_exit_trap);
                shell_exit_trap = NULL;
                return;
        }
        if (sig > 0 && sig < NSIG) {
                free(trap_actions[sig]);
                trap_actions[sig] = NULL;
                struct sigaction sa;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = SIG_DFL;
                sigemptyset(&sa.sa_mask);
                (void)sigaction(sig, &sa, NULL);
        }
}

static int trap_set_signal(int sig, const char * action) {
        if (sig < 0) {
                char ** slot = trap_slot(sig);
                if (slot == NULL) return 1;
                free(*slot);
                *slot = strcmp(action, "-") == 0 ? NULL : shell_strdup(action);
                return 0;
        }
        if (sig == 0) {
                free(shell_exit_trap);
                shell_exit_trap =
                    strcmp(action, "-") == 0 ? NULL : shell_strdup(action);
                return 0;
        }
        if (sig <= 0 || sig >= NSIG) return 1;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sigemptyset(&sa.sa_mask);
        free(trap_actions[sig]);
        trap_actions[sig] = NULL;
        if (strcmp(action, "-") == 0) {
                sa.sa_handler = SIG_DFL;
        } else if (action[0] == '\0') {
                trap_actions[sig] = shell_strdup("");
                sa.sa_handler     = SIG_IGN;
        } else {
                trap_actions[sig] = shell_strdup(action);
                sa.sa_handler     = trap_handler;
        }
        if (sigaction(sig, &sa, NULL) != 0) {
                shell_error("trap: %d: %s", sig, strerror(errno));
                return 1;
        }
        return 0;
}

static bool is_special_builtin(const char * name) {
        static const char * const special[] = {
            ".",
            ":",
            "break",
            "continue",
            "eval",
            "exec",
            "exit",
            "export",
            "readonly",
            "return",
            "set",
            "shift",
            "times",
            "trap",
            "unset",
        };
        for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
                if (strcmp(name, special[i]) == 0) return true;
        }
        return false;
}

static int declare_operands(size_t argc,
                            char ** argv,
                            size_t index,
                            bool local_scope,
                            bool export_it,
                            bool readonly_it,
                            bool array_flag,
                            bool assoc_flag,
                            bool nameref_flag,
                            bool integer_flag,
                            bool lower_flag,
                            bool upper_flag) {
        int status = 0;
        for (; index < argc; index++) {
                WORD_T * array_word =
                    pending_array_items != NULL && index < pending_array_count
                        ? pending_array_items[index]
                        : NULL;
                if (array_word != NULL && array_word->elements != NULL
                    && array_word->elements->type == WE_ARRAY) {
                        char * name = shell_strdup(argv[index]);
                        if (local_scope)
                                (void)shellvar_local(name, NULL);
                        else if (!shellvar_exists(name))
                                (void)shellvar_set_exported(name, NULL, false);
                        if (array_flag || assoc_flag)
                                (void)shellvar_make_array(name, assoc_flag);
                        (void)assign_array_word(array_word);
                        if (export_it) (void)shellvar_export(name, true);
                        if (readonly_it) (void)shellvar_readonly(name);
                        free(name);
                        continue;
                }
                char * equals      = strchr(argv[index], '=');
                size_t name_len    = equals == NULL
                                         ? strlen(argv[index])
                                         : (size_t)(equals - argv[index]);
                char * name        = shell_strndup(argv[index], name_len);
                const char * value = equals == NULL ? NULL : equals + 1;
                bool ok;

                if (!env_name_valid(name)) {
                        shell_error("declare: %s: bad variable name", name);
                        free(name);
                        status = 1;
                        continue;
                }
                if (integer_flag) (void)shellvar_set_attr(name, 'i', true);
                if (lower_flag) (void)shellvar_set_attr(name, 'l', true);
                if (upper_flag) (void)shellvar_set_attr(name, 'u', true);
                if (local_scope) {
                        char * converted =
                            value == NULL ? NULL : convert_attr_value(name, value);
                        if (value != NULL && converted == NULL) {
                                shell_error("%s: %s: arithmetic syntax error",
                                            name, value);
                                ok = false;
                        } else {
                                ok = shellvar_local(name, converted);
                        }
                        free(converted);
                } else if (value != NULL)
                        ok = shell_setenv(name, value, 1) == 0;
                else if (shellvar_exists(name))
                        ok = true;
                else
                        ok = shellvar_set_exported(name, NULL, false);
                if (!ok) {
                        shell_error("declare: %s: cannot set variable", name);
                        status = 1;
                }
                if (array_flag || assoc_flag)
                        (void)shellvar_make_array(name, assoc_flag);
                if (export_it) (void)shellvar_export(name, true);
                if (readonly_it) (void)shellvar_readonly(name);
                if (nameref_flag) (void)shellvar_nameref(name, true);
                free(name);
        }
        return status;
}

static int builtin_declare(size_t argc, char ** argv, bool is_local) {
        bool export_it   = false;
        bool readonly_it = false;
        bool print       = false;
        bool global      = false;
        bool array_flag  = false;
        bool assoc_flag  = false;
        bool nameref_flag = false;
        bool integer_flag = false;
        bool lower_flag   = false;
        bool upper_flag   = false;
        size_t index     = 1;

        while (index < argc &&
               (argv[index][0] == '-' || argv[index][0] == '+') &&
               argv[index][1] != '\0') {
                bool enable = argv[index][0] == '-';
                for (const char * option = argv[index] + 1; *option != '\0';
                     option++) {
                        switch (*option) {
                        case 'x':
                                export_it = enable;
                                break;
                        case 'r':
                                readonly_it = enable;
                                break;
                        case 'p':
                                print = true;
                                break;
                        case 'g':
                                global = true;
                                break;
                        case 'a':
                                array_flag = enable;
                                break;
                        case 'A':
                                assoc_flag = enable;
                                break;
                        case 'n':
                                nameref_flag = enable;
                                break;
                        case 'i':
                                integer_flag = enable;
                                break;
                        case 'l':
                                lower_flag = enable;
                                break;
                        case 'u':
                                upper_flag = enable;
                                break;
                        case 'f':
                                break; /* later */
                        default:
                                shell_error("declare: invalid option -%c",
                                            *option);
                                return 2;
                        }
                }
                index++;
        }
        if (print) {
                if (index >= argc) {
                        shellvar_print_declare(NULL);
                } else {
                        for (; index < argc; index++)
                                shellvar_print_declare(argv[index]);
                }
                return 0;
        }
        if (is_local && !shellvar_has_frame()) {
                shell_error("local: can only be used in a function");
                return 1;
        }
        bool local_scope = is_local || (!global && shellvar_has_frame());
        return declare_operands(argc,
                                argv,
                                index,
                                local_scope,
                                export_it,
                                readonly_it,
                                array_flag,
                                assoc_flag,
                                nameref_flag,
                                integer_flag,
                                lower_flag,
                                upper_flag);
}

static SHOPT_ENTRY_T * shopt_find(const char * name);

bool selsh_shopt_get(const char * name) {
        SHOPT_ENTRY_T * entry = shopt_find(name);
        return entry != NULL && *entry->value;
}

static SHOPT_ENTRY_T * shopt_find(const char * name) {
        for (size_t i = 0; i < sizeof(shopt_entries) / sizeof(shopt_entries[0]);
             i++) {
                if (strcmp(shopt_entries[i].name, name) == 0)
                        return &shopt_entries[i];
        }
        return NULL;
}

static int builtin_shopt(size_t argc, char ** argv) {
        bool set = false, unset = false, query = false, printable = false;
        bool set_options = false;
        size_t index     = 1;

        for (; index < argc; index++) {
                const char * arg = argv[index];
                if (arg[0] != '-' || arg[1] == '\0') break;
                if (strcmp(arg, "--") == 0) {
                        index++;
                        break;
                }
                for (const char * o = arg + 1; *o != '\0'; o++) {
                        switch (*o) {
                        case 's':
                                set = true;
                                break;
                        case 'u':
                                unset = true;
                                break;
                        case 'q':
                                query = true;
                                break;
                        case 'p':
                                printable = true;
                                break;
                        case 'o':
                                set_options = true;
                                break;
                        default:
                                shell_error("shopt: invalid option -%c", *o);
                                return 2;
                        }
                }
        }
        if (set_options) {
                int status = 0;
                if (index >= argc) {
                        for (size_t i = 0;
                             i < sizeof(option_names) / sizeof(option_names[0]);
                             i++) {
                                bool * value =
                                    option_value(option_names[i].name);
                                bool enabled = value != NULL && *value;
                                if (query) {
                                        if (!enabled) status = 1;
                                } else
                                        printf("%-15s %s\n",
                                               option_names[i].name,
                                               enabled ? "on" : "off");
                        }
                        return status;
                }
                for (; index < argc; index++) {
                        bool * value = option_value(argv[index]);
                        if (value == NULL) {
                                shell_error("shopt: %s: invalid option name",
                                            argv[index]);
                                status = 1;
                                continue;
                        }
                        if (set)
                                *value = true;
                        else if (unset)
                                *value = false;
                        else if (query) {
                                if (!*value) status = 1;
                        } else
                                printf("%-15s %s\n",
                                       argv[index],
                                       *value ? "on" : "off");
                }
                return status;
        }
        if (index >= argc) {
                for (size_t i = 0;
                     i < sizeof(shopt_entries) / sizeof(shopt_entries[0]);
                     i++) {
                        bool value = *shopt_entries[i].value;
                        if (printable)
                                printf("shopt %s %s\n",
                                       value ? "-s" : "-u",
                                       shopt_entries[i].name);
                        else if (query) {
                                if (!value) return 1;
                        } else {
                                printf("%-24s %s\n",
                                       shopt_entries[i].name,
                                       value ? "on" : "off");
                        }
                }
                return 0;
        }
        int status = 0;
        for (; index < argc; index++) {
                SHOPT_ENTRY_T * entry = shopt_find(argv[index]);
                if (entry == NULL) {
                        shell_error("shopt: %s: invalid shell option name",
                                    argv[index]);
                        status = 1;
                        continue;
                }
                if (set)
                        *entry->value = true;
                else if (unset)
                        *entry->value = false;
                else if (query) {
                        if (!*entry->value) status = 1;
                } else {
                        printf("%-24s %s\n",
                               entry->name,
                               *entry->value ? "on" : "off");
                }
        }
        return status;
}

static const char * hostname_value(void) {
        const char * host = shellvar_get("HOSTNAME");
        return host == NULL ? "" : host;
}

static void append_hostname(BUF * out, bool short_name) {
        const char * host = hostname_value();
        if (short_name) {
                const char * dot = strchr(host, '.');
                buf_append_n(out,
                             host,
                             dot == NULL ? strlen(host) : (size_t)(dot - host));
        } else {
                buf_append(out, host);
        }
}

static void append_working_directory(BUF * out, bool basename_only) {
        const char * pwd  = shellvar_get("PWD");
        const char * home = shellvar_get("HOME");

        if (pwd == NULL) pwd = "";
        if (basename_only) {
                const char * slash = strrchr(pwd, '/');
                buf_append(out, slash == NULL ? pwd : slash + 1);
                return;
        }
        if (home != NULL && home[0] != '\0' &&
            strncmp(pwd, home, strlen(home)) == 0) {
                buf_putc(out, '~');
                buf_append(out, pwd + strlen(home));
        } else {
                buf_append(out, pwd);
        }
}

char * selsh_expand_prompt(const char * text) {
        BUF decoded;
        char * expanded;

        if (text == NULL) text = "";
        buf_init(&decoded);
        for (const char * p = text; *p != '\0'; p++) {
                if (*p != '\\' || !shop_promptescape) {
                        buf_putc(&decoded, *p);
                        continue;
                }
                p++;
                switch (*p) {
                case 'u': {
                        const char * user = shellvar_get("USER");
                        buf_append(&decoded, user == NULL ? "" : user);
                        break;
                }
                case 'h':
                        append_hostname(&decoded, true);
                        break;
                case 'H':
                        append_hostname(&decoded, false);
                        break;
                case 'w':
                        append_working_directory(&decoded, false);
                        break;
                case 'W':
                        append_working_directory(&decoded, true);
                        break;
                case 's':
                        buf_append(&decoded, "selsh");
                        break;
                case 'v':
                        buf_append(&decoded, "0.1");
                        break;
                case 'V':
                        buf_append(&decoded, "0.1.0");
                        break;
                case '$':
                        buf_putc(&decoded, geteuid() == 0 ? '#' : '$');
                        break;
                case 'n':
                        buf_putc(&decoded, '\n');
                        break;
                case 'e':
                        buf_putc(&decoded, 27);
                        break;
                case '\\':
                        buf_putc(&decoded, '\\');
                        break;
                case '[':
                case ']':
                        break; /* non-printing markers */
                case 't': {
                        time_t now = time(NULL);
                        struct tm local;
                        char buffer[16];
                        localtime_r(&now, &local);
                        strftime(buffer, sizeof(buffer), "%H:%M:%S", &local);
                        buf_append(&decoded, buffer);
                        break;
                }
                case '?': {
                        char number[16];
                        snprintf(number, sizeof(number), "%d", last_status);
                        buf_append(&decoded, number);
                        break;
                }
                case '!': {
                        char number[32];
                        snprintf(number, sizeof(number), "%zu", selsh_history_count());
                        buf_append(&decoded, number);
                        break;
                }
                case '#': {
                        char number[32];
                        snprintf(number, sizeof(number), "%zu", selsh_history_count() + 1);
                        buf_append(&decoded, number);
                        break;
                }
                case 'j': {
                        size_t jobs = 0;
                        for (SHELL_JOB_T *job = shell_jobs; job != NULL; job = job->next) jobs++;
                        char number[16];
                        snprintf(number, sizeof(number), "%zu", jobs);
                        buf_append(&decoded, number);
                        break;
                }
                case 'l': {
                        char *terminal = ttyname(STDIN_FILENO);
                        if (terminal == NULL) {
                                buf_append(&decoded, "unknown");
                        } else {
                                const char *base = strrchr(terminal, '/');
                                buf_append(&decoded, base == NULL ? terminal : base + 1);
                        }
                        break;
                }
                case 'a': buf_putc(&decoded, 7); break;
                case 'A': case 'T': case '@': {
                        time_t now = time(NULL);
                        struct tm local;
                        char buffer[16];
                        localtime_r(&now, &local);
                        const char *fmt = *p == 'A' ? "%H:%M" : *p == 'T' ? "%H:%M:%S" : "%I:%M %p";
                        strftime(buffer, sizeof(buffer), fmt, &local);
                        buf_append(&decoded, buffer);
                        break;
                }
                case 'D': {
                        if (p[1] == '{') {
                                const char *end = strchr(p + 2, '}');
                                if (end != NULL) {
                                        char *fmt = shell_strndup(p + 2, (size_t)(end - (p + 2)));
                                        time_t now = time(NULL);
                                        struct tm local;
                                        char buffer[256];
                                        localtime_r(&now, &local);
                                        strftime(buffer, sizeof(buffer), fmt, &local);
                                        buf_append(&decoded, buffer);
                                        free(fmt);
                                        p = end;
                                        break;
                                }
                        }
                        buf_append(&decoded, "\\D");
                        break;
                }
                case 'd': {
                        time_t now = time(NULL);
                        struct tm local;
                        char buffer[32];
                        localtime_r(&now, &local);
                        strftime(buffer, sizeof(buffer), "%a %b %e", &local);
                        buf_append(&decoded, buffer);
                        break;
                }
                case '\0':
                        buf_putc(&decoded, '\\');
                        p--;
                        break;
                default:
                        if (*p >= '0' && *p <= '7') {
                                int value = 0, digits = 0;
                                while (digits < 3 && *p >= '0' && *p <= '7') {
                                        value = value * 8 + (*p - '0');
                                        p++;
                                        digits++;
                                }
                                p--;
                                buf_putc(&decoded, (char)value);
                                break;
                        }
                        buf_putc(&decoded, '\\');
                        buf_putc(&decoded, *p);
                        break;
                }
        }

        if (shop_promptvars) {
                STAREA_T * arena = stnew();
                TOKEN_T ctx[5];
                INPUT input = {.source = decoded.data,
                               .cursor = decoded.data,
                               .end    = decoded.data + decoded.len};
                memset(ctx, 0, sizeof(ctx));
                WORD_T * word = parse_arith_word(&input, arena);
                expanded      = word == NULL ? shell_strdup(decoded.data)
                                             : render_word(word);
                stdestroy(arena);
        } else {
                expanded = shell_strdup(decoded.data);
        }
        free(decoded.data);
        return expanded;
}

static char * history_default_file(void) {
        const char * file = shellvar_get("HISTFILE");
        if (file != NULL && file[0] != '\0') return shell_strdup(file);
        const char * home = shellvar_get("HOME");
        if (home == NULL) return NULL;
        size_t len  = strlen(home) + strlen("/.selsh_history") + 1;
        char * path = mem_alloc(len);
        snprintf(path, len, "%s/.selsh_history", home);
        return path;
}

static void history_list(size_t start, size_t end) {
        for (size_t i = start; i < end; i++) {
                const char * line = selsh_history_at(i);
                if (line != NULL) printf("%5zu  %s\n", i + 1, line);
        }
}

static char * history_join_args(size_t argc, char ** argv, size_t index) {
        BUF joined;
        buf_init(&joined);
        for (size_t i = index; i < argc; i++) {
                if (joined.len > 0) buf_putc(&joined, ' ');
                buf_append(&joined, argv[i]);
        }
        return buf_steal(&joined);
}

static int builtin_history(size_t argc, char ** argv) {
        size_t count = selsh_history_count();

        if (argc == 1) {
                history_list(0, count);
                return 0;
        }
        char * end = NULL;
        long limit = strtol(argv[1], &end, 10);
        if (end != argv[1] && *end == '\0') {
                size_t start = limit >= (long)count || limit <= 0
                                   ? 0
                                   : count - (size_t)limit;
                history_list(start, count);
                return 0;
        }

        int status = 0;
        for (size_t i = 1; i < argc; i++) {
                const char * arg = argv[i];
                if (arg[0] != '-') {
                        shell_error("history: invalid argument: %s", arg);
                        return 1;
                }
                for (const char * o = arg + 1; *o != '\0'; o++) {
                        const char * value = NULL;
                        if (strchr("drw", *o)) {
                                if (o[1] != '\0') {
                                        value = o + 1;
                                        o += strlen(o) - 1;
                                } else if (i + 1 < argc)
                                        value = argv[++i];
                        }
                        switch (*o) {
                        case 'c':
                                selsh_history_clear();
                                break;
                        case 'a':
                                break; /* already appended on accept */
                        case 'n':
                                break;
                        case 'd': {
                                if (value == NULL) {
                                        shell_error(
                                            "history: -d requires an argument");
                                        status = 1;
                                        break;
                                }
                                long offset = strtol(value, NULL, 10);
                                long index =
                                    offset < 0
                                        ? (long)selsh_history_count() + offset
                                        : offset - 1;
                                if (index < 0 ||
                                    !selsh_history_delete((size_t)index)) {
                                        shell_error("history: %s: history "
                                                    "position out of range",
                                                    value);
                                        status = 1;
                                }
                                break;
                        }
                        case 'r': {
                                char * path = value != NULL
                                                  ? shell_strdup(value)
                                                  : history_default_file();
                                if (path != NULL) {
                                        (void)selsh_history_read_file(path);
                                        free(path);
                                }
                                break;
                        }
                        case 'w': {
                                char * path = value != NULL
                                                  ? shell_strdup(value)
                                                  : history_default_file();
                                if (path != NULL) {
                                        selsh_history_write_file(path);
                                        free(path);
                                }
                                break;
                        }
                        case 's': {
                                char * line =
                                    history_join_args(argc, argv, i + 1);
                                selsh_history_push(line);
                                free(line);
                                return 0;
                        }
                        case 'p': {
                                char * line =
                                    history_join_args(argc, argv, i + 1);
                                puts(line);
                                free(line);
                                return 0;
                        }
                        default:
                                shell_error("history: invalid option -%c", *o);
                                return 2;
                        }
                }
        }
        return status;
}

static char * dir_stack[256];
static size_t dir_stack_count;

static void dir_stack_sync(void) {
        char * cwd = getcwd(NULL, 0);
        if (cwd == NULL) return;
        if (dir_stack_count == 0) {
                dir_stack[dir_stack_count++] = cwd;
        } else {
                free(dir_stack[0]);
                dir_stack[0] = cwd;
        }
}

static void dirs_print(void) {
        const char * home = shellvar_get("HOME");
        size_t home_len   = home == NULL ? 0 : strlen(home);
        for (size_t i = 0; i < dir_stack_count; i++) {
                if (i != 0) putchar(' ');
                const char * dir = dir_stack[i];
                if (home_len > 0 && strncmp(dir, home, home_len) == 0)
                        printf("~%s", dir + home_len);
                else
                        fputs(dir, stdout);
        }
        putchar('\n');
}

static int builtin_dirs(size_t argc, char ** argv) {
        bool numbered = false;
        bool one_per_line = false;
        bool no_tilde = false;
        bool clear = false;

        for (size_t i = 1; i < argc; i++) {
                if (argv[i][0] != '-' || argv[i][1] == '\0') {
                        shell_error("dirs: invalid argument: %s", argv[i]);
                        return 2;
                }
                for (const char * o = argv[i] + 1; *o != '\0'; o++) {
                        switch (*o) {
                        case 'c': clear = true; break;
                        case 'v': numbered = true; one_per_line = true; break;
                        case 'p': one_per_line = true; break;
                        case 'l': no_tilde = true; break;
                        default:
                                shell_error("dirs: invalid option -%c", *o);
                                return 2;
                        }
                }
        }
        dir_stack_sync();
        if (clear) {
                while (dir_stack_count > 0)
                        free(dir_stack[--dir_stack_count]);
                dir_stack_sync();
                return 0;
        }
        const char * home = shellvar_get("HOME");
        size_t home_len = no_tilde || home == NULL ? 0 : strlen(home);
        for (size_t i = 0; i < dir_stack_count; i++) {
                const char * dir = dir_stack[i];
                BUF display;
                buf_init(&display);
                if (home_len > 0 && strncmp(dir, home, home_len) == 0) {
                        buf_putc(&display, '~');
                        buf_append(&display, dir + home_len);
                } else {
                        buf_append(&display, dir);
                }
                if (numbered)
                        printf("%2zu  %s\n", i, display.data);
                else if (one_per_line)
                        printf("%s\n", display.data);
                else {
                        if (i != 0) putchar(' ');
                        fputs(display.data, stdout);
                }
                free(display.data);
        }
        if (!one_per_line)
                putchar('\n');
        return 0;
}

static int builtin_pushd(size_t argc, char ** argv) {
        dir_stack_sync();
        if (argc > 2) {
                shell_error("pushd: too many arguments");
                return 1;
        }
        if (argc == 1) {
                if (dir_stack_count < 2) {
                        shell_error("pushd: no other directory");
                        return 1;
                }
                char * swap   = dir_stack[0];
                dir_stack[0]  = dir_stack[1];
                dir_stack[1]  = swap;
                char * args[] = {"cd", dir_stack[0], NULL};
                int status    = builtin_cd(2, args);
                dir_stack_sync();
                if (status == 0) dirs_print();
                return status;
        }

        const char * arg = argv[1];
        if ((arg[0] == '+' || arg[0] == '-') && arg[1] >= '0' &&
            arg[1] <= '9') {
                long offset = strtol(arg + 1, NULL, 10);
                if (dir_stack_count == 0) return 1;
                size_t n = (size_t)offset % dir_stack_count;
                if (arg[0] == '-') n = dir_stack_count - n;
                for (size_t k = 0; k < n; k++) {
                        char * first = dir_stack[0];
                        memmove(dir_stack,
                                dir_stack + 1,
                                (dir_stack_count - 1) * sizeof(dir_stack[0]));
                        dir_stack[dir_stack_count - 1] = first;
                }
                char * args[] = {"cd", dir_stack[0], NULL};
                int status    = builtin_cd(2, args);
                dir_stack_sync();
                if (status == 0) dirs_print();
                return status;
        }

        char * old    = dir_stack[0];
        char * args[] = {"cd", (char *)arg, NULL};
        int status    = builtin_cd(2, args);
        if (status != 0) return status;
        if (dir_stack_count < 256) {
                memmove(dir_stack + 1,
                        dir_stack,
                        dir_stack_count * sizeof(dir_stack[0]));
                dir_stack_count++;
        }
        dir_stack[0] = getcwd(NULL, 0);
        dir_stack[1] = old;
        dirs_print();
        return 0;
}

static int builtin_popd(size_t argc, char ** argv) {
        dir_stack_sync();
        if (dir_stack_count <= 1) {
                shell_error("popd: directory stack empty");
                return 1;
        }
        size_t index = 0;
        if (argc > 1 && (argv[1][0] == '+' || argv[1][0] == '-') &&
            argv[1][1] >= '0' && argv[1][1] <= '9') {
                long offset = strtol(argv[1] + 1, NULL, 10);
                index       = (size_t)offset % dir_stack_count;
                if (argv[1][0] == '-') index = dir_stack_count - index;
                if (index >= dir_stack_count) index = dir_stack_count - 1;
        }
        free(dir_stack[index]);
        memmove(dir_stack + index,
                dir_stack + index + 1,
                (dir_stack_count - index - 1) * sizeof(dir_stack[0]));
        dir_stack_count--;
        if (index == 0) {
                char * args[] = {"cd", dir_stack[0], NULL};
                int status    = builtin_cd(2, args);
                dir_stack_sync();
                if (status == 0) dirs_print();
                return status;
        }
        return 0;
}

typedef struct key_binding {
        int key;
        char * command;
        struct key_binding * next;
} KEY_BINDING_T;

static KEY_BINDING_T * key_bindings;

const char * selsh_binding_lookup(int key) {
        for (KEY_BINDING_T * binding = key_bindings; binding != NULL;
             binding                 = binding->next) {
                if (binding->key == key) return binding->command;
        }
        return NULL;
}

static int parse_key_sequence(const char * text) {
        while (*text == '"' || *text == '\'') text++;
        if (*text == '\\') {
                text++;
                if ((text[0] == 'C' || text[0] == 'c') && text[1] == '-') {
                        unsigned char c = (unsigned char)text[2];
                        if (c >= 'a' && c <= 'z')
                                c = (unsigned char)(c - 'a' + 'A');
                        return c & 0x1f;
                }
                if ((text[0] == 'M' || text[0] == 'm') && text[1] == '-')
                        return 0x80 | (unsigned char)text[2];
                if (text[0] == 'e') return 27;
                if (text[0] == '\\') return '\\';
        }
        return (unsigned char)*text;
}

static void binding_set(int key, const char * command) {
        for (KEY_BINDING_T * binding = key_bindings; binding != NULL;
             binding                 = binding->next) {
                if (binding->key == key) {
                        free(binding->command);
                        binding->command = shell_strdup(command);
                        return;
                }
        }
        KEY_BINDING_T * binding = mem_alloc(sizeof(*binding));
        binding->key            = key;
        binding->command        = shell_strdup(command);
        binding->next           = key_bindings;
        key_bindings            = binding;
}

static void binding_remove(int key) {
        KEY_BINDING_T ** link = &key_bindings;
        while (*link != NULL) {
                if ((*link)->key == key) {
                        KEY_BINDING_T * dead = *link;
                        *link                = dead->next;
                        free(dead->command);
                        free(dead);
                        return;
                }
                link = &(*link)->next;
        }
}

static void readline_apply_setting(const char * text) {
        char * copy = shell_strdup(text);
        char * save = NULL;
        char * name = strtok_r(copy, " \t", &save);
        char * value = strtok_r(NULL, " \t", &save);
        if (name != NULL && value != NULL) {
                if (strcmp(name, "completion-ignore-case") == 0) {
                        rl_completion_ignore_case = strcmp(value, "on") == 0;
                } else if (strcmp(name, "bell-style") == 0) {
                        if (strcmp(value, "none") == 0 || strcmp(value, "off") == 0)
                                rl_bell_style = 0;
                        else if (strcmp(value, "visible") == 0)
                                rl_bell_style = 2;
                        else
                                rl_bell_style = 1;
                } else if (strcmp(name, "editing-mode") == 0) {
                        if (strcmp(value, "vi") == 0) {
                                opt_vi    = true;
                                opt_emacs = false;
                        } else if (strcmp(value, "emacs") == 0) {
                                opt_vi    = false;
                                opt_emacs = true;
                        }
                } else if (strcmp(name, "show-all-if-ambiguous") == 0) {
                        rl_show_all_if_ambiguous = strcmp(value, "on") == 0;
                }
        }
        free(copy);
}

static int builtin_bind(size_t argc, char ** argv) {
        if (argc == 1) {
                for (KEY_BINDING_T * binding = key_bindings; binding != NULL;
                     binding                 = binding->next)
                        printf("bind -x '\"\\C-%c\": %s'\n",
                               binding->key >= 1 && binding->key <= 26
                                   ? 'a' + binding->key - 1
                                   : '?',
                               binding->command);
                return 0;
        }
        int status = 0;
        for (size_t i = 1; i < argc; i++) {
                const char * arg = argv[i];
                if (strcmp(arg, "-x") == 0) {
                        if (i + 1 >= argc) {
                                shell_error("bind: -x requires an argument");
                                return 2;
                        }
                        const char * spec  = argv[++i];
                        int key            = parse_key_sequence(spec);
                        const char * colon = strchr(spec, ':');
                        if (colon == NULL) {
                                shell_error("bind: invalid binding: %s", spec);
                                status = 1;
                                continue;
                        }
                        const char * command = colon + 1;
                        while (*command == ' ') command++;
                        size_t len  = strlen(command);
                        char * copy = shell_strndup(command, len);
                        while (len > 0 &&
                               (copy[len - 1] == '\'' || copy[len - 1] == '"'))
                                copy[--len] = '\0';
                        binding_set(key, copy);
                        free(copy);
                } else if (strcmp(arg, "-r") == 0) {
                        if (i + 1 < argc)
                                binding_remove(parse_key_sequence(argv[++i]));
                } else if (strcmp(arg, "-f") == 0) {
                        if (i + 1 < argc)
                                i++; /* readline init file: accepted, ignored */
                } else if (strcmp(arg, "-p") == 0 || strcmp(arg, "-P") == 0 ||
                           strcmp(arg, "-l") == 0 || strcmp(arg, "-v") == 0 ||
                           strcmp(arg, "-s") == 0 || strcmp(arg, "-S") == 0 ||
                           strcmp(arg, "-V") == 0 || strcmp(arg, "-q") == 0) {
                        /* listing/query forms: accepted */
                } else if (strcmp(arg, "-u") == 0 || strcmp(arg, "-m") == 0) {
                        if (i + 1 < argc) i++;
                } else if (strncmp(arg, "set ", 4) == 0) {
                        readline_apply_setting(arg + 4);
                } else if (strchr(arg, ':') != NULL) {
                        /* macro/function binding: accepted */
                } else {
                        shell_error("bind: invalid option: %s", arg);
                        status = 1;
                }
        }
        return status;
}

static int builtin_mapfile(size_t argc, char ** argv) {
        long count           = 0;
        long origin          = 0;
        long skip            = 0;
        int fd               = STDIN_FILENO;
        bool strip_newline   = false;
        bool explicit_origin = false;
        const char *callback = NULL;
        long quantum         = 5000;
        size_t index         = 1;
        const char * name    = "MAPFILE";

        while (index < argc && argv[index][0] == '-' &&
               argv[index][1] != '\0') {
                const char * arg = argv[index];
                if (strcmp(arg, "--") == 0) {
                        index++;
                        break;
                }
                for (size_t pos = 1; arg[pos] != '\0'; pos++) {
                        char option        = arg[pos];
                        const char * value = NULL;
                        if (strchr("nOsuCc", option) != NULL) {
                                if (arg[pos + 1] != '\0') {
                                        value = arg + pos + 1;
                                        pos   = strlen(arg);
                                } else if (index + 1 < argc) {
                                        value = argv[++index];
                                } else {
                                        shell_error(
                                            "mapfile: -%c requires an argument",
                                            option);
                                        return 2;
                                }
                        }
                        switch (option) {
                        case 'n':
                                count = strtol(value, NULL, 10);
                                break;
                        case 'O':
                                origin          = strtol(value, NULL, 10);
                                explicit_origin = true;
                                break;
                        case 's':
                                skip = strtol(value, NULL, 10);
                                break;
                        case 't':
                                strip_newline = true;
                                break;
                        case 'u':
                                fd = (int)strtol(value, NULL, 10);
                                break;
                        case 'C':
                                callback = value;
                                break;
                        case 'c':
                                quantum = strtol(value, NULL, 10);
                                break;
                        default:
                                shell_error("mapfile: invalid option -%c",
                                            option);
                                return 2;
                        }
                }
                index++;
        }
        if (index < argc) name = argv[index];
        if (!env_name_valid(name)) {
                shell_error("mapfile: %s: invalid array name", name);
                return 2;
        }

        int copy = dup(fd);
        if (copy < 0) {
                shell_error("mapfile: %d: %s", fd, strerror(errno));
                return 1;
        }
        FILE * stream = fdopen(copy, "r");
        if (stream == NULL) {
                close(copy);
                return 1;
        }
        (void)shellvar_make_array(name, false);
        if (!explicit_origin) shellvar_array_clear(name);

        char * line = NULL;
        size_t cap  = 0;
        ssize_t len;
        long skipped  = 0;
        long assigned = 0;
        size_t at     = origin < 0 ? 0 : (size_t)origin;
        while ((len = getline(&line, &cap, stream)) != -1) {
                if (skipped < skip) {
                        skipped++;
                        continue;
                }
                if (count > 0 && assigned >= count) break;
                if (strip_newline && len > 0 && line[len - 1] == '\n')
                        line[--len] = '\0';
                char key[32];
                snprintf(key, sizeof(key), "%zu", at++);
                (void)shellvar_array_set(name, key, line);
                assigned++;
                if (callback != NULL && quantum > 0 && assigned % quantum == 0) {
                        BUF call;
                        buf_init(&call);
                        buf_append(&call, callback);
                        buf_putc(&call, ' ');
                        char number[32];
                        snprintf(number, sizeof(number), "%zu", at);
                        buf_append(&call, number);
                        buf_putc(&call, ' ');
                        char *quoted = shell_quote_string(line);
                        buf_append(&call, quoted);
                        free(quoted);
                        (void)selsh_run_string(call.data);
                        free(call.data);
                }
        }
        free(line);
        fclose(stream);
        return 0;
}

static int builtin_disown(size_t argc, char ** argv) {
        bool all = false;
        size_t index = 1;
        for (; index < argc; index++) {
                if (argv[index][0] != '-')
                        break;
                for (const char * o = argv[index] + 1; *o != '\0'; o++) {
                        switch (*o) {
                        case 'a': all = true; break;
                        case 'h': case 'r': break;
                        default:
                                shell_error("disown: invalid option -%c", *o);
                                return 2;
                        }
                }
        }
        if (all) {
                while (shell_jobs != NULL)
                        job_remove(shell_jobs);
                return 0;
        }
        int status = 0;
        if (index >= argc) {
                SHELL_JOB_T * job = job_by_spec(NULL);
                if (job == NULL) {
                        shell_error("disown: no current job");
                        return 1;
                }
                job_remove(job);
                return 0;
        }
        for (; index < argc; index++) {
                SHELL_JOB_T * job = job_by_spec(argv[index]);
                if (job == NULL) {
                        shell_error("disown: %s: no such job", argv[index]);
                        status = 1;
                } else {
                        job_remove(job);
                }
        }
        return status;
}

static bool builtin_name(const char * name) {
        for (size_t i = 0;
             i < sizeof(shell_builtin_names) / sizeof(shell_builtin_names[0]);
             i++) {
                if (strcmp(name, shell_builtin_names[i]) == 0) return true;
        }
        return false;
}

static int hex_digit(int ch) {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
}

static void utf8_encode(unsigned long codepoint) {
        if (codepoint < 0x80) {
                putchar((int)codepoint);
        } else if (codepoint < 0x800) {
                putchar((int)(0xC0 | (codepoint >> 6)));
                putchar((int)(0x80 | (codepoint & 0x3F)));
        } else if (codepoint < 0x10000) {
                putchar((int)(0xE0 | (codepoint >> 12)));
                putchar((int)(0x80 | ((codepoint >> 6) & 0x3F)));
                putchar((int)(0x80 | (codepoint & 0x3F)));
        } else {
                putchar((int)(0xF0 | (codepoint >> 18)));
                putchar((int)(0x80 | ((codepoint >> 12) & 0x3F)));
                putchar((int)(0x80 | ((codepoint >> 6) & 0x3F)));
                putchar((int)(0x80 | (codepoint & 0x3F)));
        }
}

static void echo_escapes(const char * text, bool * stop) {
        while (*text != '\0' && !*stop) {
                if (*text != '\\') {
                        putchar(*text++);
                        continue;
                }
                text++;
                switch (*text) {
                case 'a':
                        putchar('\a');
                        text++;
                        break;
                case 'b':
                        putchar('\b');
                        text++;
                        break;
                case 'c':
                        *stop = true;
                        return;
                case 'e':
                        putchar(27);
                        text++;
                        break;
                case 'f':
                        putchar('\f');
                        text++;
                        break;
                case 'n':
                        putchar('\n');
                        text++;
                        break;
                case 'r':
                        putchar('\r');
                        text++;
                        break;
                case 't':
                        putchar('\t');
                        text++;
                        break;
                case 'v':
                        putchar('\v');
                        text++;
                        break;
                case '\\':
                        putchar('\\');
                        text++;
                        break;
                case 'x': {
                        text++;
                        int value = 0, digits = 0;
                        while (digits < 2 &&
                               hex_digit((unsigned char)*text) >= 0) {
                                value = value * 16 +
                                        hex_digit((unsigned char)*text++);
                                digits++;
                        }
                        if (digits == 0)
                                fputs("\\x", stdout);
                        else
                                putchar(value);
                        break;
                }
                case 'u':
                case 'U': {
                        int max_digits = *text == 'u' ? 4 : 8;
                        text++;
                        unsigned long value = 0;
                        int digits          = 0;
                        while (digits < max_digits &&
                               hex_digit((unsigned char)*text) >= 0) {
                                value = value * 16 + (unsigned long)hex_digit((
                                                         unsigned char)*text++);
                                digits++;
                        }
                        if (digits == 0) {
                                fputs(max_digits == 4 ? "\\u" : "\\U", stdout);
                        } else {
                                utf8_encode(value);
                        }
                        break;
                }
                case '\0':
                        putchar('\\');
                        break;
                default:
                        if (*text >= '0' && *text <= '7') {
                                int value = 0, digits = 0;
                                while (digits < 3 && *text >= '0' &&
                                       *text <= '7') {
                                        value = value * 8 + (*text - '0');
                                        text++;
                                        digits++;
                                }
                                putchar(value);
                        } else {
                                putchar('\\');
                                putchar(*text++);
                        }
                        break;
                }
        }
}

static int builtin_echo(size_t argc, char ** argv) {
        bool newline = true;
        bool escapes = opt_xpg_echo;
        size_t index = 1;

        while (index < argc && argv[index][0] == '-' &&
               argv[index][1] != '\0') {
                bool valid = true;
                for (const char * p = argv[index] + 1; *p != '\0'; p++) {
                        if (*p != 'n' && *p != 'e' && *p != 'E') {
                                valid = false;
                                break;
                        }
                }
                if (!valid) break;
                for (const char * p = argv[index] + 1; *p != '\0'; p++) {
                        if (*p == 'n')
                                newline = false;
                        else if (*p == 'e')
                                escapes = true;
                        else
                                escapes = false;
                }
                index++;
        }

        bool stop  = false;
        bool first = true;
        for (; index < argc && !stop; index++) {
                if (!first) putchar(' ');
                first = false;
                if (escapes)
                        echo_escapes(argv[index], &stop);
                else
                        fputs(argv[index], stdout);
        }
        if (newline && !stop) putchar('\n');
        return 0;
}

static char * validated_pwd(void) {
        const char * pwd = shellvar_get("PWD");
        struct stat logical, actual;

        if (pwd != NULL && pwd[0] == '/' && stat(pwd, &logical) == 0 &&
            stat(".", &actual) == 0 && logical.st_dev == actual.st_dev &&
            logical.st_ino == actual.st_ino)
                return shell_strdup(pwd);
        char * cwd = getcwd(NULL, 0);
        if (cwd != NULL) return cwd;
        return shell_strdup(pwd == NULL ? "/" : pwd);
}

static char * path_normalize(const char * path) {
        char * copy = shell_strdup(path);
        char * parts[1024];
        size_t count  = 0;
        bool absolute = path[0] == '/';
        char * cursor = copy;

        while (*cursor != '\0') {
                while (*cursor == '/') cursor++;
                if (*cursor == '\0') break;
                char * start = cursor;
                while (*cursor != '\0' && *cursor != '/') cursor++;
                if (*cursor == '/') *cursor++ = '\0';
                if (strcmp(start, ".") == 0) continue;
                if (strcmp(start, "..") == 0) {
                        if (count > 0) count--;
                        continue;
                }
                if (count < sizeof(parts) / sizeof(parts[0]))
                        parts[count++] = start;
        }
        BUF out;
        buf_init(&out);
        if (absolute) buf_putc(&out, '/');
        for (size_t i = 0; i < count; i++) {
                if (i != 0) buf_putc(&out, '/');
                buf_append(&out, parts[i]);
        }
        if (out.len == 0) buf_putc(&out, '/');
        free(copy);
        return buf_steal(&out);
}

static char * cdpath_resolve(const char * path, bool * used) {
        const char * cdpath;
        const char * start;

        if (path[0] == '/' || strcmp(path, ".") == 0 ||
            strcmp(path, "..") == 0 || strncmp(path, "./", 2) == 0 ||
            strncmp(path, "../", 2) == 0)
                return NULL;
        cdpath = shellvar_get("CDPATH");
        if (cdpath == NULL) return NULL;
        start = cdpath;
        for (;;) {
                const char * end = strchr(start, ':');
                size_t len =
                    end == NULL ? strlen(start) : (size_t)(end - start);
                BUF candidate;
                buf_init(&candidate);
                if (len != 0) {
                        buf_append_n(&candidate, start, len);
                        buf_putc(&candidate, '/');
                }
                buf_append(&candidate, path);
                struct stat st;
                if (stat(candidate.data, &st) == 0 && S_ISDIR(st.st_mode)) {
                        *used = true;
                        return buf_steal(&candidate);
                }
                free(candidate.data);
                if (end == NULL) break;
                start = end + 1;
        }
        return NULL;
}

static int builtin_cd(size_t argc, char ** argv) {
        bool physical        = false;
        bool print_directory = false;
        size_t index         = 1;
        const char * path;
        char * chosen = NULL;
        char * old_logical;
        char * new_logical = NULL;

        while (index < argc && argv[index][0] == '-' &&
               argv[index][1] != '\0') {
                if (strcmp(argv[index], "-L") == 0)
                        physical = false;
                else if (strcmp(argv[index], "-P") == 0)
                        physical = true;
                else if (strcmp(argv[index], "--") == 0) {
                        index++;
                        break;
                } else
                        break;
                index++;
        }
        if (argc - index > 1) {
                shell_error("cd: too many arguments");
                return 1;
        }
        path = index < argc ? argv[index] : shellvar_get("HOME");
        if (path == NULL) {
                shell_error("cd: HOME not set");
                return 1;
        }
        if (strcmp(path, "-") == 0) {
                path = shellvar_get("OLDPWD");
                if (path == NULL || path[0] == '\0') {
                        shell_error("cd: OLDPWD not set");
                        return 1;
                }
                print_directory = true;
        }

        old_logical      = validated_pwd();
        bool cdpath_used = false;
        chosen           = cdpath_resolve(path, &cdpath_used);
        if (chosen != NULL) {
                path            = chosen;
                print_directory = true;
        }

        if (!physical) {
                if (path[0] == '/') {
                        new_logical = path_normalize(path);
                } else {
                        BUF joined;
                        buf_init(&joined);
                        buf_append(&joined, old_logical);
                        if (joined.len == 0 ||
                            joined.data[joined.len - 1] != '/')
                                buf_putc(&joined, '/');
                        buf_append(&joined, path);
                        new_logical = path_normalize(joined.data);
                        free(joined.data);
                }
        }

        const char * target =
            (!physical && new_logical != NULL) ? new_logical : path;
        if (chdir(target) == -1) {
                shell_error("cd: %s: %s", path, strerror(errno));
                free(chosen);
                free(old_logical);
                free(new_logical);
                return 1;
        }

        char * physical_dir = getcwd(NULL, 0);
        shell_setenv("OLDPWD", old_logical, 1);
        (void)shellvar_export("OLDPWD", true);
        if (!physical && new_logical != NULL) {
                shell_setenv("PWD", new_logical, 1);
        } else if (physical_dir != NULL) {
                shell_setenv("PWD", physical_dir, 1);
        }
        (void)shellvar_export("PWD", true);
        if (print_directory) puts(shellvar_get("PWD"));

        free(physical_dir);
        free(chosen);
        free(old_logical);
        free(new_logical);
        return 0;
}

static int builtin_pwd(size_t argc, char ** argv) {
        bool physical = false;
        for (size_t i = 1; i < argc; i++) {
                if (strcmp(argv[i], "-P") == 0)
                        physical = true;
                else if (strcmp(argv[i], "-L") == 0)
                        physical = false;
                /* Other operands are ignored. */
        }
        if (!physical) {
                char * logical = validated_pwd();
                puts(logical);
                free(logical);
                return 0;
        }
        char * directory = getcwd(NULL, 0);
        if (directory == NULL) {
                const char * pwd = shellvar_get("PWD");
                if (pwd != NULL) {
                        puts(pwd);
                        return 0;
                }
                shell_error("pwd: %s", strerror(errno));
                return 1;
        }
        puts(directory);
        free(directory);
        return 0;
}

static int builtin_getopts(size_t argc, char ** argv) {
        static size_t char_index;
        static int last_optind = -1;
        const char * optstring;
        const char * name;
        char ** args;
        size_t nargs;
        int optind = 1;
        bool silent;

        if (argc < 3) {
                shell_error("getopts: usage: getopts optstring name [arg ...]");
                return 2;
        }
        optstring     = argv[1];
        name          = argv[2];
        bool bad_name = !env_name_valid(name);
        silent        = optstring[0] == ':';
        if (silent) optstring++;
        if (argc > 3) {
                args  = argv + 3;
                nargs = argc - 3;
        } else {
                args  = shell_positional;
                nargs = shell_positional_count;
        }
        const char * optind_env = shellvar_get("OPTIND");
        if (optind_env != NULL && optind_env[0] != '\0')
                optind = (int)strtol(optind_env, NULL, 10);
        if (optind <= 0) optind = 1;
        if (optind != last_optind) {
                char_index  = 0;
                last_optind = optind;
        }

        for (;;) {
                if ((size_t)optind > nargs) {
                        shellvar_unset("OPTARG");
                        char number[16];
                        snprintf(number, sizeof(number), "%d", optind);
                        shell_setenv("OPTIND", number, 1);
                        shell_setenv(name, "?", 1);
                        return 1;
                }
                const char * arg = args[optind - 1];
                if (arg[0] != '-' || arg[1] == '\0') {
                        shellvar_unset("OPTARG");
                        char number[16];
                        snprintf(number, sizeof(number), "%d", optind);
                        shell_setenv("OPTIND", number, 1);
                        shell_setenv(name, "?", 1);
                        return 1;
                }
                if (strcmp(arg, "--") == 0) {
                        optind++;
                        char number[16];
                        snprintf(number, sizeof(number), "%d", optind);
                        shell_setenv("OPTIND", number, 1);
                        shell_setenv(name, "?", 1);
                        return 1;
                }
                if (char_index == 0) char_index = 1;
                char option        = arg[char_index];
                const char * found = strchr(optstring, option);
                char value[2]      = {option, '\0'};

                if (found == NULL || option == ':') {
                        shell_setenv(name, "?", 1);
                        if (silent)
                                shell_setenv("OPTARG", value, 1);
                        else
                                shell_error("getopts: illegal option -- %c",
                                            option);
                        char_index++;
                        if (arg[char_index] == '\0') {
                                optind++;
                                char_index = 0;
                        }
                } else if (found[1] == ':') {
                        const char * option_arg;
                        if (arg[char_index + 1] != '\0') {
                                option_arg = arg + char_index + 1;
                                optind++;
                                char_index = 0;
                        } else if ((size_t)optind < nargs) {
                                option_arg = args[optind];
                                optind += 2;
                                char_index = 0;
                        } else {
                                optind++;
                                char_index = 0;
                                if (silent) {
                                        shell_setenv(name, ":", 1);
                                        shell_setenv("OPTARG", value, 1);
                                } else {
                                        shell_setenv(name, "?", 1);
                                        shell_error("getopts: option requires "
                                                    "an argument -- %c",
                                                    option);
                                }
                                char number[16];
                                snprintf(number, sizeof(number), "%d", optind);
                                shell_setenv("OPTIND", number, 1);
                                last_optind = optind;
                                return bad_name ? 2 : 0;
                        }
                        shell_setenv(name, value, 1);
                        shell_setenv("OPTARG", option_arg, 1);
                        char number[16];
                        snprintf(number, sizeof(number), "%d", optind);
                        shell_setenv("OPTIND", number, 1);
                        last_optind = optind;
                        return bad_name ? 2 : 0;
                } else {
                        shell_setenv(name, value, 1);
                        shellvar_unset("OPTARG");
                        char_index++;
                        if (arg[char_index] == '\0') {
                                optind++;
                                char_index = 0;
                        }
                }
                char number[16];
                snprintf(number, sizeof(number), "%d", optind);
                shell_setenv("OPTIND", number, 1);
                last_optind = optind;
                return bad_name ? 2 : 0;
        }
}

typedef struct {
        char ** args;
        size_t count;
        size_t pos;
        bool error;
} TEST_CTX;

static bool test_or(TEST_CTX * ctx);

static int test_unary(const char * op, const char * arg) {
        struct stat st;
        bool exists;

        if (strcmp(op, "-n") == 0) return arg[0] != '\0';
        if (strcmp(op, "-z") == 0) return arg[0] == '\0';
        if (strcmp(op, "-t") == 0) {
                char * end = NULL;
                long fd    = strtol(arg, &end, 10);
                return end != arg && *end == '\0' && isatty((int)fd);
        }
        exists = stat(arg, &st) == 0;
        if (strcmp(op, "-e") == 0) return exists;
        if (strcmp(op, "-f") == 0) return exists && S_ISREG(st.st_mode);
        if (strcmp(op, "-d") == 0) return exists && S_ISDIR(st.st_mode);
        if (strcmp(op, "-b") == 0) return exists && S_ISBLK(st.st_mode);
        if (strcmp(op, "-c") == 0) return exists && S_ISCHR(st.st_mode);
        if (strcmp(op, "-p") == 0) return exists && S_ISFIFO(st.st_mode);
        if (strcmp(op, "-S") == 0) return exists && S_ISSOCK(st.st_mode);
        if (strcmp(op, "-s") == 0) return exists && st.st_size > 0;
        if (strcmp(op, "-g") == 0) return exists && (st.st_mode & S_ISGID) != 0;
        if (strcmp(op, "-u") == 0) return exists && (st.st_mode & S_ISUID) != 0;
        if (strcmp(op, "-k") == 0) return exists && (st.st_mode & S_ISVTX) != 0;
        if (strcmp(op, "-h") == 0 || strcmp(op, "-L") == 0)
                return lstat(arg, &st) == 0 && S_ISLNK(st.st_mode);
        if (strcmp(op, "-r") == 0) return access(arg, R_OK) == 0;
        if (strcmp(op, "-w") == 0) return access(arg, W_OK) == 0;
        if (strcmp(op, "-x") == 0) return access(arg, X_OK) == 0;
        if (strcmp(op, "-O") == 0) return exists && st.st_uid == geteuid();
        if (strcmp(op, "-G") == 0) return exists && st.st_gid == getegid();
        if (strcmp(op, "-N") == 0)
                return exists && (st.st_mtim.tv_sec > st.st_atim.tv_sec ||
                                  (st.st_mtim.tv_sec == st.st_atim.tv_sec &&
                                   st.st_mtim.tv_nsec > st.st_atim.tv_nsec));
        return -1;
}

static int test_binary(const char * op, const char * left, const char * right) {
        if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0)
                return strcmp(left, right) == 0;
        if (strcmp(op, "!=") == 0) return strcmp(left, right) != 0;
        if (strcmp(op, "-eq") == 0)
                return strtoll(left, NULL, 10) == strtoll(right, NULL, 10);
        if (strcmp(op, "-ne") == 0)
                return strtoll(left, NULL, 10) != strtoll(right, NULL, 10);
        if (strcmp(op, "-lt") == 0)
                return strtoll(left, NULL, 10) < strtoll(right, NULL, 10);
        if (strcmp(op, "-le") == 0)
                return strtoll(left, NULL, 10) <= strtoll(right, NULL, 10);
        if (strcmp(op, "-gt") == 0)
                return strtoll(left, NULL, 10) > strtoll(right, NULL, 10);
        if (strcmp(op, "-ge") == 0)
                return strtoll(left, NULL, 10) >= strtoll(right, NULL, 10);
        if (strcmp(op, "-ef") == 0) {
                struct stat a, b;
                return stat(left, &a) == 0 && stat(right, &b) == 0 &&
                       a.st_dev == b.st_dev && a.st_ino == b.st_ino;
        }
        if (strcmp(op, "-nt") == 0 || strcmp(op, "-ot") == 0) {
                struct stat a, b;
                bool has_a = stat(left, &a) == 0;
                bool has_b = stat(right, &b) == 0;
                if (strcmp(op, "-nt") == 0) {
                        if (!has_b) return has_a;
                        if (!has_a) return false;
                        return a.st_mtim.tv_sec > b.st_mtim.tv_sec ||
                               (a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
                                a.st_mtim.tv_nsec > b.st_mtim.tv_nsec);
                }
                if (!has_a) return has_b;
                if (!has_b) return false;
                return a.st_mtim.tv_sec < b.st_mtim.tv_sec ||
                       (a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
                        a.st_mtim.tv_nsec < b.st_mtim.tv_nsec);
        }
        return -1;
}

static bool test_primary(TEST_CTX * ctx) {
        if (ctx->error) return false;
        if (ctx->pos >= ctx->count) {
                ctx->error = true;
                return false;
        }
        const char * tok = ctx->args[ctx->pos];

        if (strcmp(tok, "(") == 0) {
                ctx->pos++;
                bool value = test_or(ctx);
                if (ctx->pos < ctx->count &&
                    strcmp(ctx->args[ctx->pos], ")") == 0)
                        ctx->pos++;
                else
                        ctx->error = true;
                return value;
        }
        if (strcmp(tok, "!") == 0) {
                ctx->pos++;
                return !test_primary(ctx);
        }
        if (ctx->pos + 2 < ctx->count) {
                int result = test_binary(ctx->args[ctx->pos + 1],
                                         ctx->args[ctx->pos],
                                         ctx->args[ctx->pos + 2]);
                if (result >= 0) {
                        ctx->pos += 3;
                        return result != 0;
                }
        }
        if (ctx->pos + 1 < ctx->count) {
                int result = test_unary(tok, ctx->args[ctx->pos + 1]);
                if (result >= 0) {
                        ctx->pos += 2;
                        return result != 0;
                }
        }
        ctx->pos++;
        return tok[0] != '\0';
}

static bool test_and(TEST_CTX * ctx) {
        bool value = test_primary(ctx);
        while (!ctx->error && ctx->pos < ctx->count &&
               strcmp(ctx->args[ctx->pos], "-a") == 0) {
                ctx->pos++;
                bool right = test_primary(ctx);
                value      = value && right;
        }
        return value;
}

static bool test_or(TEST_CTX * ctx) {
        bool value = test_and(ctx);
        while (!ctx->error && ctx->pos < ctx->count &&
               strcmp(ctx->args[ctx->pos], "-o") == 0) {
                ctx->pos++;
                bool right = test_and(ctx);
                value      = value || right;
        }
        return value;
}

static int builtin_test(size_t argc, char ** argv, bool bracket) {
        if (bracket) {
                if (argc < 2 || strcmp(argv[argc - 1], "]") != 0) {
                        shell_error("[: missing closing ]");
                        return 2;
                }
                argc--;
        }
        if (argc <= 1) return 1;
        TEST_CTX ctx = {
            .args = argv + 1, .count = argc - 1, .pos = 0, .error = false};
        bool value = test_or(&ctx);
        if (ctx.error || ctx.pos != ctx.count) {
                shell_error("test: syntax error");
                return 2;
        }
        return value ? 0 : 1;
}

static int run_builtin(char ** argv, size_t argc) {
        const char * name = argv[0];

        if (strcmp(name, ":") == 0 || strcmp(name, "true") == 0) return 0;
        if (strcmp(name, "false") == 0) return 1;
        if (strcmp(name, "echo") == 0) return builtin_echo(argc, argv);
        if (strcmp(name, "cd") == 0) return builtin_cd(argc, argv);
        if (strcmp(name, "pwd") == 0) return builtin_pwd(argc, argv);
        if (strcmp(name, "getopts") == 0) return builtin_getopts(argc, argv);
        if (strcmp(name, "jobs") == 0) return builtin_jobs(argc, argv);
        if (strcmp(name, "fg") == 0) return builtin_fg(argc, argv);
        if (strcmp(name, "bg") == 0) return builtin_bg(argc, argv);
        if (strcmp(name, "setopt") == 0)
                return builtin_setopt(argc, argv, false);
        if (strcmp(name, "unsetopt") == 0)
                return builtin_setopt(argc, argv, true);
        if (strcmp(name, "alias") == 0) return builtin_alias(argc, argv);
        if (strcmp(name, "unalias") == 0) return builtin_unalias(argc, argv);
        if (strcmp(name, "hash") == 0) return builtin_hash(argc, argv);
        if (strcmp(name, "shopt") == 0) return builtin_shopt(argc, argv);
        if (strcmp(name, "history") == 0) return builtin_history(argc, argv);
        if (strcmp(name, "pushd") == 0) return builtin_pushd(argc, argv);
        if (strcmp(name, "popd") == 0) return builtin_popd(argc, argv);
        if (strcmp(name, "dirs") == 0) return builtin_dirs(argc, argv);
        if (strcmp(name, "bind") == 0) return builtin_bind(argc, argv);
        if (strcmp(name, "disown") == 0) return builtin_disown(argc, argv);
        if (strcmp(name, "complete") == 0) return builtin_complete(argc, argv);
        if (strcmp(name, "compgen") == 0) return builtin_compgen(argc, argv);
        if (strcmp(name, "compopt") == 0) return builtin_compopt(argc, argv);
        if (strcmp(name, "mapfile") == 0 || strcmp(name, "readarray") == 0)
                return builtin_mapfile(argc, argv);
        if (strcmp(name, "local") == 0)
                return builtin_declare(argc, argv, true);
        if (strcmp(name, "declare") == 0 || strcmp(name, "typeset") == 0)
                return builtin_declare(argc, argv, false);
        if (strcmp(name, "fc") == 0) return builtin_fc(argc, argv);
        if (strcmp(name, "exit") == 0) {
                shell_exit_requested = true;
                shell_exit_status =
                    in_exit_trap ? exit_trap_status : last_status;
                if (argc > 1) {
                        char * end = NULL;
                        long value = strtol(argv[1], &end, 10);
                        if (end == argv[1] || *end != '\0' || value < 0) {
                                shell_error(
                                    "exit: %s: numeric argument required",
                                    argv[1]);
                                shell_exit_status = 2;
                        } else {
                                shell_exit_status = (int)(value & 255);
                        }
                }
                return shell_exit_status;
        }
        if (strcmp(name, "export") == 0) {
                if (argc == 1) {
                        shellvar_print(true, false);
                        return 0;
                }
                if (argc == 2 && strcmp(argv[1], "-p") == 0) {
                        shellvar_print(true, false);
                        return 0;
                }
                for (size_t i = 1; i < argc; i++) {
                        char * equals   = strchr(argv[i], '=');
                        size_t name_len = equals == NULL
                                              ? strlen(argv[i])
                                              : (size_t)(equals - argv[i]);
                        char * bare     = shell_strndup(argv[i], name_len);
                        if (!env_name_valid(bare)) {
                                shell_error("export: %s: bad variable name",
                                            bare);
                                free(bare);
                                if (!shell_interactive) {
                                        shell_exit_requested = true;
                                        shell_exit_status    = 2;
                                }
                                return 2;
                        }
                        if (equals != NULL) apply_assignment(argv[i]);
                        (void)shellvar_export(bare, true);
                        free(bare);
                }
                return 0;
        }
        if (strcmp(name, "unset") == 0) {
                bool functions  = false;
                bool variables  = false;
                bool unset_self = false;
                int status     = 0;
                for (size_t i = 1; i < argc; i++) {
                        if (strcmp(argv[i], "-f") == 0) {
                                functions = true;
                                continue;
                        }
                        if (strcmp(argv[i], "-v") == 0) {
                                variables = true;
                                continue;
                        }
                        if (strcmp(argv[i], "-n") == 0) {
                                unset_self = true;
                                continue;
                        }
                        if (functions && !variables) {
                                function_remove(argv[i]);
                                continue;
                        }
                        size_t arg_len = strlen(argv[i]);
                        char * bracket = strchr(argv[i], '[');
                        if (bracket != NULL && arg_len > 0 &&
                            argv[i][arg_len - 1] == ']') {
                                char * base = shell_strndup(
                                    argv[i], (size_t)(bracket - argv[i]));
                                char * subscript = shell_strndup(
                                    bracket + 1,
                                    arg_len - (size_t)(bracket - argv[i]) - 2);
                                if (shellvar_is_readonly(base)) {
                                        shell_error(
                                            "unset: %s: readonly variable",
                                            base);
                                        status = 1;
                                } else {
                                        (void)array_unset_element(base,
                                                                  subscript);
                                }
                                free(base);
                                free(subscript);
                                continue;
                        }
                        if (shellvar_is_readonly(argv[i])) {
                                shell_error("unset: %s: readonly variable",
                                            argv[i]);
                                status = 1;
                                if (!shell_interactive) {
                                        shell_exit_requested = true;
                                        shell_exit_status    = 2;
                                        break;
                                }
                        } else if (unset_self) {
                                (void)shellvar_unset_self(argv[i]);
                        } else {
                                (void)shellvar_unset(argv[i]);
                        }
                }
                return status;
        }
        if (strcmp(name, "test") == 0) return builtin_test(argc, argv, false);
        if (strcmp(name, "[") == 0) return builtin_test(argc, argv, true);
        if (strcmp(name, "break") == 0 || strcmp(name, "continue") == 0) {
                int levels = 1;
                if (argc > 2) {
                        shell_error("%s: too many arguments", name);
                        if (!shell_interactive) {
                                shell_exit_requested = true;
                                shell_exit_status    = 1;
                        }
                        return 1;
                }
                if (argc > 1) {
                        char * end     = NULL;
                        long requested = strtol(argv[1], &end, 10);
                        if (end == argv[1] || *end != '\0' || requested < 1) {
                                shell_error(
                                    "%s: illegal number: %s", name, argv[1]);
                                if (!shell_interactive) {
                                        shell_exit_requested = true;
                                        shell_exit_status    = 1;
                                }
                                return 1;
                        }
                        levels = (int)requested;
                }
                if (shell_loop_depth > 0) {
                        if (name[0] == 'b') {
                                shell_break_requested = true;
                                shell_break_levels    = levels;
                        } else {
                                shell_continue_requested = true;
                                shell_continue_levels    = levels;
                        }
                }
                return 0;
        }
        if (strcmp(name, "return") == 0) {
                if (return_context_depth == 0) {
                        shell_error("return: can only return from a function or sourced script");
                        return 1;
                }
                shell_return_requested = true;
                shell_return_status    = last_status;
                if (argc > 1) {
                        char * end = NULL;
                        long value = strtol(argv[1], &end, 10);
                        if (end != argv[1] && *end == '\0')
                                shell_return_status = (int)(value & 255);
                }
                return shell_return_status;
        }
        if (strcmp(name, "shift") == 0) {
                size_t count = 1;
                if (argc > 1) {
                        char * end              = NULL;
                        unsigned long requested = strtoul(argv[1], &end, 10);
                        if (end != argv[1] && *end == '\0')
                                count = (size_t)requested;
                }
                if (count > shell_positional_count) {
                        shell_error("shift: can't shift that many");
                        if (!shell_interactive) {
                                shell_exit_requested = true;
                                shell_exit_status    = 2;
                        }
                        return 2;
                }
                memmove(shell_positional,
                        shell_positional + count,
                        (shell_positional_count - count) *
                            sizeof(*shell_positional));
                shell_positional_count -= count;
                return 0;
        }
        if (strcmp(name, "eval") == 0) {
                BUF source;
                int status;
                buf_init(&source);
                for (size_t i = 1; i < argc; i++) {
                        if (i > 1) buf_putc(&source, ' ');
                        buf_append(&source, argv[i]);
                }
                status = selsh_run_string(source.data);
                free(source.data);
                return status;
        }
        if (strcmp(name, "set") == 0) {
                if (argc == 1) {
                        shellvar_each(print_var_callback, NULL);
                        return 0;
                }
                size_t i       = 1;
                bool saw_ddash = false;
                while (i < argc) {
                        const char * arg = argv[i];
                        if (strcmp(arg, "--") == 0) {
                                saw_ddash = true;
                                i++;
                                break;
                        }
                        if (strcmp(arg, "-") == 0) {
                                opt_xtrace  = false;
                                opt_verbose = false;
                                i++;
                                break; /* remaining arguments are operands */
                        }
                        if (strcmp(arg, "+") == 0) {
                                i++;
                                continue;
                        }
                        if (arg[0] != '-' && arg[0] != '+') break;
                        bool enable = arg[0] == '-';
                        for (const char * o = arg + 1; *o != '\0'; o++) {
                                if (*o == 'o') {
                                        const char * option_name_arg;
                                        if (o[1] != '\0') {
                                                option_name_arg = o + 1;
                                        } else if (i + 1 < argc) {
                                                option_name_arg = argv[++i];
                                        } else {
                                                option_print_replayable(
                                                    !enable);
                                                return 0;
                                        }
                                        if (option_value(option_name_arg) ==
                                            NULL) {
                                                shell_error(
                                                    "set: unknown option %s",
                                                    option_name_arg);
                                                return 2;
                                        }
                                        shell_option_set(option_name_arg,
                                                         enable);
                                        break;
                                }
                                bool * value = option_by_flag(*o);
                                if (value == NULL) {
                                        shell_error(
                                            "set: unsupported option -%c", *o);
                                        return 2;
                                }
                                *value = enable;
                        }
                        i++;
                }
                if (i < argc || saw_ddash) {
                        size_t count = argc - i;
                        if (count > 255) count = 255;
                        for (size_t j = 0; j < count; j++)
                                shell_positional[j] = arena_strdup(argv[i + j]);
                        shell_positional_count = count;
                        arena_persistent_refs =
                            true; /* positional args live in the arena */
                }
                return 0;
        }
        if (strcmp(name, "read") == 0) return builtin_read(argc, argv);
        if (strcmp(name, "printf") == 0) return builtin_printf(argc, argv);
        if (strcmp(name, ".") == 0) return builtin_dot(argc, argv);
        if (strcmp(name, "exec") == 0) return builtin_exec(argc, argv);
        if (strcmp(name, "wait") == 0) return builtin_wait(argc, argv);
        if (strcmp(name, "command") == 0) return builtin_command(argc, argv);
        if (strcmp(name, "let") == 0) {
                long long value = 0;
                for (size_t i = 1; i < argc; i++) {
                        if (!arithmetic_value(argv[i], &value)) {
                                shell_error("let: %s: arithmetic syntax error",
                                            argv[i]);
                                return 1;
                        }
                }
                return value == 0 ? 1 : 0;
        }
        if (strcmp(name, "source") == 0) return builtin_dot(argc, argv);
        if (strcmp(name, "builtin") == 0) {
                if (argc < 2) return 0;
                if (!builtin_name(argv[1])) {
                        shell_error("builtin: %s: not a shell builtin",
                                    argv[1]);
                        return 1;
                }
                return run_builtin(argv + 1, argc - 1);
        }
        if (strcmp(name, "type") == 0) return builtin_type(argc, argv);
        if (strcmp(name, "umask") == 0) return builtin_umask(argc, argv);
        if (strcmp(name, "times") == 0) return builtin_times();
        if (strcmp(name, "ulimit") == 0) return builtin_ulimit(argc, argv);
        if (strcmp(name, "readonly") == 0) return builtin_readonly(argc, argv);
        if (strcmp(name, "kill") == 0) return builtin_kill(argc, argv);
        if (strcmp(name, "trap") == 0) {
                bool print_only = false;
                size_t index    = 1;
                if (index < argc && strcmp(argv[index], "-p") == 0) {
                        print_only = true;
                        index++;
                }
                if (argc == 1 || print_only) {
                        int list_status = 0;
                        if (index >= argc) {
                                for (int sig = 0; sig < NSIG; sig++) {
                                        const char * action =
                                            sig == 0 ? shell_exit_trap
                                                     : trap_actions[sig];
                                        if (action == NULL) continue;
                                        printf("trap -- ");
                                        print_shell_quoted(action);
                                        printf(" %s\n",
                                               sig == 0
                                                   ? "EXIT"
                                                   : (signal_name(sig)
                                                          ? signal_name(sig)
                                                          : "?"));
                                }
                                for (int sig = TRAP_DEBUG; sig >= TRAP_RETURN; sig--) {
                                        char ** slot = trap_slot(sig);
                                        if (slot == NULL || *slot == NULL) continue;
                                        printf("trap -- ");
                                        print_shell_quoted(*slot);
                                        printf(" %s\n",
                                               sig == TRAP_DEBUG
                                                   ? "DEBUG"
                                                   : sig == TRAP_ERR ? "ERR"
                                                                     : "RETURN");
                                }
                        } else {
                                for (; index < argc; index++) {
                                        int sig = signal_spec_number(argv[index]);
                                        if (sig == TRAP_INVALID) {
                                                shell_error("trap: %s: invalid signal",
                                                            argv[index]);
                                                list_status = 1;
                                                continue;
                                        }
                                        const char * action = NULL;
                                        const char * label  = "?";
                                        if (sig == 0) {
                                                action = shell_exit_trap;
                                                label  = "EXIT";
                                        } else if (sig > 0 && sig < NSIG) {
                                                action = trap_actions[sig];
                                                label  = signal_name(sig)
                                                             ? signal_name(sig)
                                                             : "?";
                                        } else {
                                                char ** slot = trap_slot(sig);
                                                action = slot == NULL ? NULL : *slot;
                                                label  = sig == TRAP_DEBUG
                                                             ? "DEBUG"
                                                             : sig == TRAP_ERR ? "ERR"
                                                                               : "RETURN";
                                        }
                                        if (action != NULL) {
                                                printf("trap -- ");
                                                print_shell_quoted(action);
                                                printf(" %s\n", label);
                                        }
                                }
                        }
                        return list_status;
                }
                if (strcmp(argv[index], "--") == 0) index++;
                if (index >= argc) {
                        shell_error("trap: usage: trap [action] condition ...");
                        return 1;
                }

                unsigned long number;
                bool numeric = parse_unsigned_integer(argv[index], &number);
                bool single_condition =
                    !numeric && index + 1 == argc
                    && signal_spec_number(argv[index]) != TRAP_INVALID;
                if (numeric || single_condition) {
                        int reset_status = 0;
                        for (size_t i = index; i < argc; i++) {
                                int sig = signal_spec_number(argv[i]);
                                if (sig == TRAP_INVALID) {
                                        shell_error("trap: %s: invalid signal",
                                                    argv[i]);
                                        reset_status = 1;
                                        continue;
                                }
                                trap_reset_signal(sig);
                        }
                        return reset_status;
                }

                const char * action = argv[index];
                if (index + 1 >= argc) {
                        shell_error("trap: usage: trap [action] condition ...");
                        return 1;
                }
                if (strcmp(action, "-") != 0 && action[0] != '\0'
                    && !trap_action_valid(action)) {
                        shell_error("trap: %s: invalid action", action);
                        return 1;
                }
                int set_status = 0;
                for (size_t i = index + 1; i < argc; i++) {
                        int sig = signal_spec_number(argv[i]);
                        if (sig == TRAP_INVALID) {
                                shell_error("trap: %s: invalid signal", argv[i]);
                                set_status = 1;
                                continue;
                        }
                        if (trap_set_signal(sig, action) != 0) set_status = 1;
                }
                return set_status;
        }
        return 1;
}

/* ── functions ── */

static SHELL_FUNCTION_T * function_find(const char * name) {
        for (SHELL_FUNCTION_T * function = shell_functions; function != NULL;
             function                    = function->next) {
                if (strcmp(function->name, name) == 0) return function;
        }
        return NULL;
}

static void function_set(const char * name, COMMAND_T * body) {
        SHELL_FUNCTION_T * function = function_find(name);

        if (function == NULL) {
                function        = mem_alloc(sizeof(*function));
                function->name  = shell_strdup(name);
                function->source = NULL;
                function->next  = shell_functions;
                shell_functions = function;
        }
        function->body = body;
        free(function->source);
        function->source = shell_strdup(current_source_name());
        function_generation++;
}

static int
run_function(SHELL_FUNCTION_T * function, size_t argc, char ** argv) {
        char * saved_positional[256];
        size_t saved_count = shell_positional_count;
        int status;
        size_t count = argc > 0 ? argc - 1 : 0;

        memcpy(saved_positional, shell_positional, sizeof(saved_positional));
        if (count > 255) count = 255;
        shell_positional_count = count;
        for (size_t i = 0; i < count; i++) shell_positional[i] = argv[i + 1];

        shell_return_requested = false;
        shell_return_status    = last_status;
        shellvar_push_frame();
        size_t saved_stack_depth = function_stack_depth;
        if (function_stack_depth < 64) {
                function_stack[function_stack_depth] = function->name;
                source_stack[function_stack_depth] =
                    function->source != NULL ? function->source : current_source_name();
                function_stack_depth++;
        }
        return_context_depth++;
        status = selsh_operate(function->body);
        function_stack_depth = saved_stack_depth;
        if (opt_functrace) run_special_trap(trap_return);
        return_context_depth--;
        shellvar_pop_frame();
        if (shell_return_requested) {
                status                 = shell_return_status;
                shell_return_requested = false;
        }
        memcpy(shell_positional, saved_positional, sizeof(saved_positional));
        shell_positional_count = saved_count;
        return status;
}

/* ── simple commands ── */

static int run_builtin_meta(char ** argv, size_t argc, WORD_T ** meta,
                            size_t meta_count) {
        WORD_T ** saved_items = pending_array_items;
        size_t saved_count     = pending_array_count;
        pending_array_items    = meta;
        pending_array_count    = meta_count;
        int status             = run_builtin(argv, argc);
        pending_array_items    = saved_items;
        pending_array_count    = saved_count;
        return status;
}

static int run_simple(COMMAND_T * command) {
        SIMPLE_CMD_T * simple = command->body.simple;
        ARGV rendered         = {0};
        SAVED_FD saved[128];
        size_t saved_count = 0;
        ENV_SAVE saved_env[64];
        size_t saved_env_count = 0;
        int status             = 0;

        if (simple == NULL) return 0;
        if (opt_noexec) return 0;
        if (return_context_depth == 0 || opt_functrace)
                run_special_trap(trap_debug);
        expansion_failed = false;
        capture_count       = 0;
        last_capture_status = 0;

        bool has_command = false;
        for (WORD_LIST_T * word = simple->words; word != NULL;
             word               = word->next) {
                if (!word_is_assignment(&word->word)) {
                        has_command = true;
                        break;
                }
        }

        bool command_seen       = false;
        bool reapply            = false;
        size_t assignment_count = 0;
        ARGV command_words      = {0};
        for (WORD_LIST_T * word = simple->words; word != NULL;
             word               = word->next) {
                if (!command_seen && word_is_assignment(&word->word)) {
                        if (word->word.elements != NULL &&
                            word->word.elements->type == WE_ARRAY) {
                                char * array_name = render_word(
                                    &word->word.elements->data.array.name);
                                size_t text_len = strlen(array_name) + 2;
                                char * text     = mem_alloc(text_len);
                                snprintf(text, text_len, "%s=", array_name);
                                free(array_name);
                                (void)assign_array_word(&word->word);
                                argv_push(&rendered, text);
                                assignment_count++;
                                continue;
                        }
                        char * text = render_word(&word->word);
                        bool assigned =
                            has_command
                                ? apply_assignment_save(
                                      text, &saved_env[saved_env_count++])
                                : apply_assignment(text);
                        if (!assigned) {
                                free(text);
                                if (!shell_interactive) {
                                        shell_exit_requested = true;
                                        shell_exit_status    = 2;
                                }
                                saved_fd_restore(saved, saved_count);
                                while (saved_env_count > 0)
                                        env_save_restore(
                                            &saved_env[--saved_env_count]);
                                argv_free(&rendered);
                                argv_free(&command_words);
                                return 1;
                        }
                        argv_push(&rendered, text);
                        assignment_count++;
                } else {
                        if (!command_seen) {
                                command_seen = true;
                                if (has_command && saved_env_count > 0) {
                                        while (saved_env_count > 0)
                                                env_save_restore(
                                                    &saved_env
                                                        [--saved_env_count]);
                                        reapply = true;
                                }
                        }
                        if (assignment_count == 0)
                                expand_word_argv(&word->word, &rendered);
                        else
                                expand_word_argv(&word->word, &command_words);
                }
        }
        if (reapply) {
                for (size_t i = 0; i < rendered.len; i++)
                        (void)apply_assignment_save(
                            rendered.items[i], &saved_env[saved_env_count++]);
        }
        argv_move(&rendered, &command_words);

        if (expansion_failed) {
                if (!shell_interactive) {
                        shell_exit_requested = true;
                        shell_exit_status    = 1;
                }
                argv_free(&rendered);
                return 1;
        }
        if (shell_exit_requested) {
                argv_free(&rendered);
                return shell_exit_status;
        }

        if (!redirs_apply(command->redirects,
                          saved,
                          &saved_count,
                          sizeof(saved) / sizeof(saved[0]))) {
                saved_fd_restore(saved, saved_count);
                argv_free(&rendered);
                return redir_failure_status;
        }

        size_t command_index = assignment_count;
        has_command          = command_index < rendered.len;
        if (!has_command && saved_env_count > 0) {
                /* Command words expanded away: assignments affect this shell.
                 */
                while (saved_env_count > 0)
                        env_save_restore(&saved_env[--saved_env_count]);
                for (size_t i = 0; i < assignment_count; i++)
                        (void)apply_assignment(rendered.items[i]);
        }

        bool special_command =
            has_command && is_special_builtin(rendered.items[command_index]);
        if (special_command && saved_env_count > 0) {
                /* Prefix assignments persist after special builtins. */
                while (saved_env_count > 0)
                        env_save_restore(&saved_env[--saved_env_count]);
                for (size_t i = 0; i < command_index; i++)
                        (void)apply_assignment(rendered.items[i]);
        }

        if (opt_xtrace) {
                const char * ps4 = shellvar_get("PS4");
                fputs(ps4 == NULL ? "+ " : ps4, stderr);
                for (size_t i = 0; i < rendered.len; i++) {
                        if (i != 0) fputc(' ', stderr);
                        fputs(rendered.items[i], stderr);
                }
                fputc('\n', stderr);
        }

        if (command_index >= rendered.len) {
                status = capture_count > 0 ? last_capture_status : 0;
        } else {
                size_t argc  = rendered.len - command_index;
                char ** argv = rendered.items + command_index;
                SHELL_FUNCTION_T * function;

                if (is_special_builtin(argv[0])) {
                        status = run_builtin_meta(argv, argc, rendered.array_items == NULL ? NULL : rendered.array_items + command_index, argc);
                } else if ((function = function_find(argv[0])) != NULL) {
                        status = run_function(function, argc, argv);
                } else if (builtin_name(argv[0])) {
                        status = run_builtin_meta(argv, argc, rendered.array_items == NULL ? NULL : rendered.array_items + command_index, argc);
                } else if (find_in_path(argv[0]) == NULL
                           && function_find("command_not_found_handle") != NULL) {
                        SHELL_FUNCTION_T *handler = function_find("command_not_found_handle");
                        size_t handler_argc = argc + 1;
                        char **handler_argv = mem_alloc((handler_argc + 1) * sizeof(*handler_argv));
                        handler_argv[0] = "command_not_found_handle";
                        for (size_t i = 0; i < argc; i++)
                                handler_argv[i + 1] = argv[i];
                        handler_argv[handler_argc] = NULL;
                        status = run_function(handler, handler_argc, handler_argv);
                        free(handler_argv);
                } else if (shop_autocd && argc == 1) {
                        struct stat info;
                        if (stat(argv[0], &info) == 0 && S_ISDIR(info.st_mode)) {
                                char *cd_args[] = {"cd", argv[0], NULL};
                                status = builtin_cd(2, cd_args);
                        } else {
                                status = run_external(argv);
                        }
                } else {
                        status = run_external(argv);
                }
        }

        if (exec_persist_redirs) {
                exec_persist_redirs = false;
                for (size_t i = 0; i < saved_count; i++)
                        if (saved[i].saved >= 0) close(saved[i].saved);
                saved_count = 0;
        }
        saved_fd_restore(saved, saved_count);
        while (saved_env_count > 0)
                env_save_restore(&saved_env[--saved_env_count]);
        argv_free(&rendered);
        set_pipestatus(&status, 1);
        return status;
}

/* ── pipelines ── */

static void pipeline_flatten(COMMAND_T * command,
                             COMMAND_T ** stages,
                             size_t * count,
                             size_t capacity,
                             bool * merge_stderr) {
        CONNECTION_CMD_T * connection;

        if (command == NULL || *count >= capacity) return;
        if (command->type == CMD_CONNECTION) {
                connection = command->body.connection;
                if (connection->connector == CONN_PIPE ||
                    connection->connector == CONN_BAR_AND) {
                        if (connection->connector == CONN_BAR_AND)
                                *merge_stderr = true;
                        pipeline_flatten(connection->left,
                                         stages,
                                         count,
                                         capacity,
                                         merge_stderr);
                        pipeline_flatten(connection->right,
                                         stages,
                                         count,
                                         capacity,
                                         merge_stderr);
                        return;
                }
        }
        stages[(*count)++] = command;
}


static void materialize_pipestatus(void) {
        if (!pipestatus_dirty)
                return;
        pipestatus_dirty = false;
        (void)shellvar_make_array("PIPESTATUS", false);
        shellvar_array_clear("PIPESTATUS");
        for (size_t i = 0; i < saved_pipe_status_count; i++) {
                char key[32];
                char value[32];
                snprintf(key, sizeof(key), "%zu", i);
                snprintf(value, sizeof(value), "%d", saved_pipe_statuses[i]);
                (void)shellvar_array_set("PIPESTATUS", key, value);
        }
}

static void materialize_funcname(void) {
        (void)shellvar_make_array("FUNCNAME", false);
        shellvar_array_clear("FUNCNAME");
        for (size_t i = 0; i < function_stack_depth; i++) {
                char key[32];
                snprintf(key, sizeof(key), "%zu", i);
                (void)shellvar_array_set(
                    "FUNCNAME", key, function_stack[function_stack_depth - 1 - i]);
        }
}

static void materialize_bash_source(void) {
        (void)shellvar_make_array("BASH_SOURCE", false);
        shellvar_array_clear("BASH_SOURCE");
        for (size_t i = 0; i < function_stack_depth; i++) {
                char key[32];
                snprintf(key, sizeof(key), "%zu", i);
                (void)shellvar_array_set(
                    "BASH_SOURCE", key, source_stack[function_stack_depth - 1 - i]);
        }
}

static void materialize_special_arrays(const char * name) {
        if (strcmp(name, "PIPESTATUS") == 0)
                materialize_pipestatus();
        else if (strcmp(name, "FUNCNAME") == 0)
                materialize_funcname();
        else if (strcmp(name, "BASH_SOURCE") == 0)
                materialize_bash_source();
}

static void set_pipestatus(const int * statuses, size_t count) {
        if (count > sizeof(saved_pipe_statuses) / sizeof(saved_pipe_statuses[0]))
                count = sizeof(saved_pipe_statuses) / sizeof(saved_pipe_statuses[0]);
        memcpy(saved_pipe_statuses, statuses, count * sizeof(int));
        saved_pipe_status_count = count;
        pipestatus_dirty = true;
}

static int run_pipeline(COMMAND_T * command) {
        COMMAND_T * stages[128];
        size_t count      = 0;
        bool merge_stderr = false;
        int (*pipes)[2];
        pid_t * pids;
        int status = 0;

        pipeline_flatten(command,
                         stages,
                         &count,
                         sizeof(stages) / sizeof(stages[0]),
                         &merge_stderr);
        if (count == 0) return 0;
        if (count == 1) {
                int single = selsh_operate(stages[0]);
                set_pipestatus(&single, 1);
                return single;
        }

        pipes = mem_alloc((count - 1) * sizeof(*pipes));
        pids  = mem_alloc(count * sizeof(*pids));
        for (size_t i = 0; i + 1 < count; i++) {
                if (pipe(pipes[i]) == -1) {
                        shell_error("pipe: %s", strerror(errno));
                        for (size_t j = 0; j < i; j++) {
                                close(pipes[j][0]);
                                close(pipes[j][1]);
                        }
                        free(pipes);
                        free(pids);
                        return 1;
                }
        }

        bool jc           = job_control_on();
        bool lastpipe     = shop_lastpipe && !jc && count > 1;
        size_t fork_count = lastpipe ? count - 1 : count;
        fflush(NULL);
        for (size_t i = 0; i < fork_count; i++) {
                pids[i] = fork();
                if (pids[i] == -1) {
                        shell_error("fork: %s", strerror(errno));
                        pids[i] = 0;
                        continue;
                }
                if (pids[i] == 0) {
                        job_handoff_suppressed = true;
                        bash_subshell_level++;
                        if (jc) (void)setpgid(0, i == 0 ? 0 : pids[0]);
                        traps_reset_in_child();
                        if (i > 0 && !fd_dup_to(pipes[i - 1][0], STDIN_FILENO))
                                _exit(1);
                        if (i + 1 < count &&
                            !fd_dup_to(pipes[i][1], STDOUT_FILENO))
                                _exit(1);
                        if (merge_stderr && i == 0)
                                (void)fd_dup_to(STDOUT_FILENO, STDERR_FILENO);
                        for (size_t j = 0; j + 1 < count; j++) {
                                close(pipes[j][0]);
                                close(pipes[j][1]);
                        }
                        status = selsh_operate(stages[i]);
                        fflush(NULL);
                        _exit(status);
                }
                if (jc) (void)setpgid(pids[i], pids[0]);
        }

        for (size_t i = 0; i + 1 < count; i++) {
                close(pipes[i][1]);
                if (!lastpipe || i + 2 < count)
                        close(pipes[i][0]);
        }
        if (jc) terminal_give(pids[0]);
        int pipeline_status = 0;
        bool stopped        = false;
        int stage_statuses[128] = {0};
        for (size_t i = 0; i < fork_count; i++) {
                if (pids[i] <= 0) continue;
                int stage_status;
                if (jc) {
                        int wait_status;
                        pid_t result;
                        for (;;) {
                                result =
                                    waitpid(pids[i], &wait_status, WUNTRACED);
                                if (result == pids[i]) break;
                                if (result == -1 && errno == EINTR) {
                                        trap_run_pending();
                                        continue;
                                }
                                break;
                        }
                        if (result == pids[i] && WIFSTOPPED(wait_status)) {
                                stopped      = true;
                                stage_status = 128 + WSTOPSIG(wait_status);
                        } else if (result == pids[i]) {
                                stage_status = WIFEXITED(wait_status)
                                                   ? WEXITSTATUS(wait_status)
                                               : WIFSIGNALED(wait_status)
                                                   ? 128 + WTERMSIG(wait_status)
                                                   : 1;
                        } else {
                                stage_status = 127;
                        }
                } else {
                        stage_status = wait_for(pids[i]);
                }
                stage_statuses[i] = stage_status;
                if (stage_status != 0) pipeline_status = stage_status;
                if (i + 1 == count) status = stage_status;
        }
        if (lastpipe) {
                int saved_stdin = dup(STDIN_FILENO);
                if (dup2(pipes[count - 2][0], STDIN_FILENO) == -1) {
                        status = 1;
                } else {
                        status = selsh_operate(stages[count - 1]);
                }
                close(pipes[count - 2][0]);
                if (saved_stdin >= 0) {
                        (void)dup2(saved_stdin, STDIN_FILENO);
                        close(saved_stdin);
                }
                stage_statuses[count - 1] = status;
                if (status != 0)
                        pipeline_status = status;
        }
        set_pipestatus(stage_statuses, count);
        if (jc) {
                if (stopped) {
                        BUF description;
                        buf_init(&description);
                        describe_command(command, &description);
                        job_add_state(pids[0], description.data, true);
                        free(description.data);
                        status = 128 + SIGTSTP;
                }
                terminal_take();
        }
        if (opt_pipefail && pipeline_status != 0) status = pipeline_status;
        free(pipes);
        free(pids);
        return status;
}

/* ── control flow ── */

static void cond_pattern_word(const WORD_T * word, BUF * pattern);

static int run_case(COMMAND_T * command) {
        struct case_cmd * case_cmd = command->body.case_cmd;
        char * value;
        int status       = 0;
        bool fallthrough = false;

        if (case_cmd == NULL) return 0;
        value = render_word(case_cmd->word);
        for (PATTERN_LIST_T * clause = case_cmd->clauses; clause != NULL;
             clause                  = clause->next) {
                bool matched = fallthrough;
                if (!matched) {
                        for (WORD_LIST_T * pattern = clause->patterns;
                             pattern != NULL;
                             pattern = pattern->next) {
                                BUF pattern_buf;
                                buf_init(&pattern_buf);
                                bool saved_nonfatal = arith_error_nonfatal;
                                arith_error_nonfatal = true;
                                arith_expansion_failed = false;
                                cond_pattern_word(&pattern->word, &pattern_buf);
                                arith_error_nonfatal = saved_nonfatal;
                                if (arith_expansion_failed) {
                                        arith_expansion_failed = false;
                                        free(pattern_buf.data);
                                        free(value);
                                        return 1;
                                }
                                bool match = shop_extglob
                                                 ? extglob_match(pattern_buf.data, value, false)
                                                 : wild_match(pattern_buf.data, value, false);
                                free(pattern_buf.data);
                                if (match) {
                                        matched = true;
                                        break;
                                }
                        }
                }
                if (!matched) continue;
                status = selsh_operate(clause->action);
                if ((clause->flags & CASEPAT_FALLTHROUGH) != 0) {
                        fallthrough = true; /* ;& */
                } else if ((clause->flags & CASEPAT_TESTNEXT) != 0) {
                        fallthrough = false; /* ;;&: test following patterns */
                } else {
                        break; /* ;; */
                }
                if (shell_break_requested || shell_exit_requested ||
                    shell_return_requested)
                        break;
        }
        free(value);
        return status;
}

static int run_for(COMMAND_T * command) {
        struct for_cmd * for_cmd = command->body.for_cmd;
        char * old_value;
        const char * old_value_text;
        bool had_old;
        int status = 0;

        if (for_cmd == NULL || for_cmd->var_name == NULL) return 0;
        old_value_text = shellvar_get(for_cmd->var_name);
        had_old        = old_value_text != NULL;
        old_value =
            old_value_text == NULL ? NULL : shell_strdup(old_value_text);

        shell_loop_depth++;
        if (!for_cmd->has_in_list) {
                for (size_t i = 0; i < shell_positional_count; i++) {
                        shell_setenv(for_cmd->var_name, shell_positional[i], 1);
                        status = selsh_operate(for_cmd->body);
                        if (shell_continue_requested) {
                                if (--shell_continue_levels > 0) break;
                                shell_continue_requested = false;
                                shell_continue_levels    = 1;
                                continue;
                        }
                        if (shell_break_requested) {
                                if (--shell_break_levels > 0) break;
                                shell_break_requested = false;
                                shell_break_levels    = 1;
                                break;
                        }
                        if (shell_exit_requested || shell_return_requested)
                                break;
                }
        } else {
                for (WORD_LIST_T * word = for_cmd->map_list; word != NULL;
                     word               = word->next) {
                        ARGV fields = {0};
                        expand_word_argv(&word->word, &fields);
                        for (size_t i = 0; i < fields.len; i++) {
                                shell_setenv(
                                    for_cmd->var_name, fields.items[i], 1);
                                status = selsh_operate(for_cmd->body);
                                if (shell_continue_requested) {
                                        if (--shell_continue_levels > 0) {
                                                argv_free(&fields);
                                                goto for_done;
                                        }
                                        shell_continue_requested = false;
                                        shell_continue_levels    = 1;
                                        continue;
                                }
                                if (shell_break_requested) {
                                        if (--shell_break_levels > 0) {
                                                argv_free(&fields);
                                                goto for_done;
                                        }
                                        shell_break_requested = false;
                                        shell_break_levels    = 1;
                                        argv_free(&fields);
                                        goto for_done;
                                }
                                if (shell_exit_requested ||
                                    shell_return_requested) {
                                        argv_free(&fields);
                                        goto for_done;
                                }
                        }
                        argv_free(&fields);
                }
        for_done:;
        }
        shell_loop_depth--;
        (void)old_value; /* Shell FOR retains its value after completion. */
        (void)had_old;
        return status;
}

static int run_while(COMMAND_T * command, bool until) {
        struct while_cmd * while_cmd = command->body.while_cmd;
        int status                   = 0;

        if (while_cmd == NULL || while_cmd->condition == NULL ||
            while_cmd->body == NULL)
                return 0;
        shell_loop_depth++;
        while (!shell_exit_requested && !shell_return_requested) {
                errexit_suppressed++;
                int condition = selsh_operate(while_cmd->condition);
                errexit_suppressed--;
                if (shell_continue_requested) {
                        if (--shell_continue_levels > 0) break;
                        shell_continue_requested = false;
                        shell_continue_levels    = 1;
                        continue;
                }
                if (shell_break_requested) {
                        if (--shell_break_levels > 0) break;
                        shell_break_requested = false;
                        shell_break_levels    = 1;
                        break;
                }
                if ((condition == 0) == until) break;
                status = selsh_operate(while_cmd->body);
                if (shell_continue_requested) {
                        if (--shell_continue_levels > 0) break;
                        shell_continue_requested = false;
                        shell_continue_levels    = 1;
                        continue;
                }
                if (shell_break_requested) {
                        if (--shell_break_levels > 0) break;
                        shell_break_requested = false;
                        shell_break_levels    = 1;
                        break;
                }
        }
        shell_loop_depth--;
        return status;
}

/* CMD_GROUP has no payload wrapper in this evaluator; dispatch reads
 * command->body.group. */
static COMMAND_T * group_body(COMMAND_T * command) {
        return command->body.group == NULL ? NULL : command->body.group->body;
}

/* ── [[ ... ]] evaluation ── */

typedef struct {
        char * text;
        char * pattern;
        bool quoted;
} COND_TOKEN_T;

static void cond_pattern_word(const WORD_T * word, BUF * pattern) {
        for (WE_T * element = word->elements; element != NULL;
             element        = element->next) {
                bool quoted = (element->flags & (WE_FLAGS)WE_F_QUOTED) != 0;
                if (element->type == WE_LITERAL) {
                        pattern_append(pattern, element->data.literal, quoted);
                } else {
                        WE_T single  = *element;
                        single.next  = NULL;
                        WORD_T whole = {.elements = &single, .flags = 0};
                        char * value = render_word(&whole);
                        pattern_append(pattern, value, quoted);
                        free(value);
                }
        }
}

typedef struct {
        COND_TOKEN_T * tokens;
        size_t count;
        size_t pos;
} COND_PARSER;

static int cond_tokenize(const char * expression, COND_TOKEN_T ** out) {
        STAREA_T * arena = stnew();
        INPUT input      = {.source = expression,
                            .cursor = expression,
                            .end    = expression + strlen(expression)};
        TOKEN_T ctx[5];
        size_t cap = 16, len = 0;
        COND_TOKEN_T * list = mem_alloc(cap * sizeof(*list));
        bool expect_regex = false;
        bool regex_started = false;

        memset(ctx, 0, sizeof(ctx));
        for (;;) {
                TOKEN_T * t = lex(&input, ctx, 0, arena);
                if (t->type == TOK_EOF) break;
                if (t->type == TOK_NEWLINE) continue;
                char * text;
                char * pattern;
                bool quoted = false;
                if (t->type == TOK_WORD) {
                        BUF pat;
                        text = render_word(&t->data.word);
                        buf_init(&pat);
                        cond_pattern_word(&t->data.word, &pat);
                        pattern = buf_steal(&pat);
                        for (const char * q = t->start; q < t->end; q++) {
                                if (*q == '\'' || *q == '"' || *q == '\\') {
                                        quoted = true;
                                        break;
                                }
                        }
                } else {
                        text    = shell_strndup(t->start,
                                                (size_t)(t->end - t->start));
                        pattern = shell_strndup(t->start,
                                                (size_t)(t->end - t->start));
                }
                bool logical = strcmp(text, "&&") == 0 || strcmp(text, "||") == 0;
                if (expect_regex && !logical) {
                        if (!regex_started) {
                                if (len == cap) {
                                        cap *= 2;
                                        list = mem_realloc(list, cap * sizeof(*list));
                                }
                                list[len].text = text;
                                list[len].pattern = pattern;
                                list[len].quoted = quoted;
                                len++;
                                regex_started = true;
                        } else {
                                COND_TOKEN_T *last = &list[len - 1];
                                size_t old_len = strlen(last->text);
                                size_t add_len = strlen(text);
                                last->text = mem_realloc(last->text, old_len + add_len + 1);
                                memcpy(last->text + old_len, text, add_len + 1);
                                old_len = strlen(last->pattern);
                                last->pattern = mem_realloc(last->pattern, old_len + add_len + 1);
                                memcpy(last->pattern + old_len, text, add_len + 1);
                                free(text);
                                free(pattern);
                        }
                        continue;
                }
                expect_regex = false;
                regex_started = false;
                if (len == cap) {
                        cap *= 2;
                        list = mem_realloc(list, cap * sizeof(*list));
                }
                list[len].text    = text;
                list[len].pattern = pattern;
                list[len].quoted  = quoted;
                len++;
                if (strcmp(text, "=~") == 0)
                        expect_regex = true;
        }
        stdestroy(arena);
        *out = list;
        return (int)len;
}

static bool cond_binary_op(const char * text) {
        static const char * const ops[] = {
            "==",
            "=",
            "!=",
            "=~",
            "<",
            ">",
            "-eq",
            "-ne",
            "-lt",
            "-le",
            "-gt",
            "-ge",
            "-nt",
            "-ot",
            "-ef",
        };
        for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
                if (strcmp(text, ops[i]) == 0) return true;
        }
        return false;
}

static bool cond_unary_op(const char * text) {
        static const char * const ops[] = {
            "-e", "-f", "-d", "-r", "-w", "-x", "-s", "-z",
            "-n", "-t", "-b", "-c", "-p", "-S", "-g", "-u",
            "-k", "-h", "-L", "-O", "-G", "-N", "-v", "-o", "-R",
        };
        for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
                if (strcmp(text, ops[i]) == 0) return true;
        }
        return false;
}

static bool cond_eval_unary(const char * op, const char * arg) {
        if (strcmp(op, "-v") == 0) {
                size_t len = strlen(arg);
                const char * bracket = strchr(arg, '[');
                if (bracket != NULL && len > 0 && arg[len - 1] == ']') {
                        char * base = shell_strndup(arg, (size_t)(bracket - arg));
                        char * subscript = shell_strndup(
                            bracket + 1, len - (size_t)(bracket - arg) - 2);
                        bool found = shellvar_array_get(base, subscript) != NULL;
                        free(base);
                        free(subscript);
                        return found;
                }
                return shellvar_exists(arg) || shellvar_is_array(arg);
        }
        if (strcmp(op, "-R") == 0)
                return shellvar_is_nameref(arg);
        if (strcmp(op, "-o") == 0) {
                bool * value = option_value(arg);
                if (value != NULL) return *value;
                SHOPT_ENTRY_T * entry = shopt_find(arg);
                return entry != NULL && *entry->value;
        }
        return test_unary(op, arg) > 0;
}

static bool cond_eval_binary(const COND_TOKEN_T * left,
                             const COND_TOKEN_T * op,
                             const COND_TOKEN_T * right) {
        const char * o = op->text;

        if (strcmp(o, "==") == 0 || strcmp(o, "=") == 0 ||
            strcmp(o, "!=") == 0) {
                int flags = 0;
#ifdef FNM_EXTMATCH
                if (shop_extglob) flags |= FNM_EXTMATCH;
#endif
                bool equal = shop_extglob
                                 ? extglob_match(right->pattern, left->text, false)
                                 : wild_match(right->pattern, left->text, false);
                return o[0] == '!' ? !equal : equal;
        }
        if (strcmp(o, "=~") == 0) {
                regex_t regex;
                bool matched = false;
                if (regcomp(&regex, right->text, REG_EXTENDED) == 0) {
                        regmatch_t groups[10];
                        matched = regexec(&regex, left->text, 10, groups, 0) == 0;
                        if (matched) {
                                (void)shellvar_make_array("BASH_REMATCH", false);
                                shellvar_array_clear("BASH_REMATCH");
                                for (int i = 0; i < 10 && groups[i].rm_so >= 0; i++) {
                                        char key[16];
                                        char *piece = shell_strndup(
                                            left->text + groups[i].rm_so,
                                            (size_t)(groups[i].rm_eo - groups[i].rm_so));
                                        snprintf(key, sizeof(key), "%d", i);
                                        (void)shellvar_array_set("BASH_REMATCH", key, piece);
                                        free(piece);
                                }
                        }
                        regfree(&regex);
                }
                return matched;
        }
        if (strcmp(o, "<") == 0) return strcmp(left->text, right->text) < 0;
        if (strcmp(o, ">") == 0) return strcmp(left->text, right->text) > 0;
        return test_binary(o, left->text, right->text) > 0;
}

static bool cond_parse_or(COND_PARSER * p);

static bool cond_parse_primary(COND_PARSER * p) {
        if (p->pos < p->count && strcmp(p->tokens[p->pos].text, "(") == 0) {
                p->pos++;
                bool value = cond_parse_or(p);
                if (p->pos < p->count &&
                    strcmp(p->tokens[p->pos].text, ")") == 0)
                        p->pos++;
                return value;
        }
        if (p->pos < p->count && cond_unary_op(p->tokens[p->pos].text) &&
            p->pos + 1 < p->count) {
                const char * op  = p->tokens[p->pos].text;
                const char * arg = p->tokens[p->pos + 1].text;
                p->pos += 2;
                return cond_eval_unary(op, arg);
        }
        if (p->pos < p->count) {
                COND_TOKEN_T left = p->tokens[p->pos++];
                if (p->pos + 1 < p->count &&
                    cond_binary_op(p->tokens[p->pos].text)) {
                        COND_TOKEN_T op    = p->tokens[p->pos++];
                        COND_TOKEN_T right = p->tokens[p->pos++];
                        return cond_eval_binary(&left, &op, &right);
                }
                return left.text[0] != '\0';
        }
        return false;
}

static bool cond_parse_not(COND_PARSER * p) {
        if (p->pos < p->count && strcmp(p->tokens[p->pos].text, "!") == 0) {
                p->pos++;
                return !cond_parse_not(p);
        }
        return cond_parse_primary(p);
}

static bool cond_parse_and(COND_PARSER * p) {
        bool value = cond_parse_not(p);
        while (p->pos < p->count && strcmp(p->tokens[p->pos].text, "&&") == 0) {
                p->pos++;
                bool right = cond_parse_not(p);
                value      = value && right;
        }
        return value;
}

static bool cond_parse_or(COND_PARSER * p) {
        bool value = cond_parse_and(p);
        while (p->pos < p->count && strcmp(p->tokens[p->pos].text, "||") == 0) {
                p->pos++;
                bool right = cond_parse_and(p);
                value      = value || right;
        }
        return value;
}

static bool cond_evaluate(const char * expression) {
        COND_TOKEN_T * tokens = NULL;
        int count             = cond_tokenize(expression, &tokens);
        COND_PARSER parser    = {
            .tokens = tokens, .count = (size_t)count, .pos = 0};
        bool result = cond_parse_or(&parser);

        for (int i = 0; i < count; i++) {
                free(tokens[i].text);
                free(tokens[i].pattern);
        }
        free(tokens);
        return result;
}

static char *read_line_fd(int fd) {
        BUF line;
        char ch;
        buf_init(&line);
        for (;;) {
                ssize_t count = read(fd, &ch, 1);
                if (count == 0) {
                        if (line.len == 0) { free(line.data); return NULL; }
                        break;
                }
                if (count < 0) {
                        if (errno == EINTR) continue;
                        if (line.len == 0) { free(line.data); return NULL; }
                        break;
                }
                if (ch == '\n') break;
                buf_putc(&line, ch);
        }
        return buf_steal(&line);
}

static int run_select(COMMAND_T * command) {
        struct select_cmd *select_cmd = command->body.select;
        ARGV items = {0};
        int status = 0;

        if (select_cmd == NULL || select_cmd->body == NULL)
                return 1;
        if (select_cmd->map_list != NULL) {
                for (WORD_LIST_T *word = select_cmd->map_list; word != NULL; word = word->next)
                        expand_word_argv(&word->word, &items);
        } else {
                for (size_t i = 0; i < shell_positional_count; i++)
                        argv_push(&items, shell_strdup(shell_positional[i]));
        }

        shell_loop_depth++;
        for (;;) {
                for (size_t i = 0; i < items.len; i++)
                        fprintf(stderr, "%zu) %s\n", i + 1, items.items[i]);
                const char *ps3 = shellvar_get("PS3");
                fputs(ps3 == NULL ? "#? " : ps3, stderr);
                fflush(stderr);

                char *line = read_line_fd(STDIN_FILENO);
                if (line == NULL)
                        break;
                if (line[0] == '\0') {
                        free(line);
                        continue;
                }
                char *end = NULL;
                long choice = strtol(line, &end, 10);
                if (end != line && *end == '\0' && choice >= 1 && (size_t)choice <= items.len)
                        shell_setenv(select_cmd->var_name, items.items[choice - 1], 1);
                else
                        shell_setenv(select_cmd->var_name, line, 1);
                free(line);

                status = selsh_operate(select_cmd->body);
                if (shell_continue_requested) {
                        if (--shell_continue_levels > 0)
                                break;
                        shell_continue_requested = false;
                        shell_continue_levels = 1;
                } else if (shell_break_requested) {
                        if (--shell_break_levels > 0)
                                break;
                        shell_break_requested = false;
                        shell_break_levels = 1;
                        break;
                } else if (shell_exit_requested || shell_return_requested) {
                        break;
                }
        }
        shell_loop_depth--;
        argv_free(&items);
        return status;
}

static int coproc_fds[2] = {-1, -1};

static void coproc_set_array(const char *name, int read_fd, int write_fd) {
        (void)shellvar_make_array(name, false);
        shellvar_array_clear(name);
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d", read_fd);
        (void)shellvar_array_set(name, "0", buffer);
        snprintf(buffer, sizeof(buffer), "%d", write_fd);
        (void)shellvar_array_set(name, "1", buffer);
}

static int run_coproc(COMMAND_T *command) {
        struct coproc_cmd *cop = command->body.coproc;
        int in_fds[2];
        int out_fds[2];

        if (cop == NULL || cop->body == NULL)
                return 1;
        const char *name = cop->name == NULL ? "COPROC" : cop->name;
        if (pipe(in_fds) == -1 || pipe(out_fds) == -1) {
                shell_error("coproc: pipe: %s", strerror(errno));
                return 1;
        }
        if (coproc_fds[0] >= 0) close(coproc_fds[0]);
        if (coproc_fds[1] >= 0) close(coproc_fds[1]);

        fflush(NULL);
        pid_t pid = fork();
        if (pid == -1) {
                close(in_fds[0]); close(in_fds[1]);
                close(out_fds[0]); close(out_fds[1]);
                return 1;
        }
        if (pid == 0) {
                job_handoff_suppressed = true;
                bash_subshell_level++;
                if (dup2(in_fds[0], STDIN_FILENO) == -1) _exit(1);
                if (dup2(out_fds[1], STDOUT_FILENO) == -1) _exit(1);
                if (in_fds[0] > 2) close(in_fds[0]);
                if (in_fds[1] > 2) close(in_fds[1]);
                if (out_fds[0] > 2) close(out_fds[0]);
                if (out_fds[1] > 2) close(out_fds[1]);
                int status = selsh_operate(cop->body);
                fflush(NULL);
                _exit(status);
        }
        close(in_fds[0]);
        close(out_fds[1]);
        coproc_fds[0] = out_fds[0];
        coproc_fds[1] = in_fds[1];
        coproc_set_array(name, coproc_fds[0], coproc_fds[1]);
        char pid_text[32];
        snprintf(pid_text, sizeof(pid_text), "%ld", (long)pid);
        shell_setenv("COPROC_PID", pid_text, 1);
        return 0;
}

static int run_dispatch(COMMAND_T * command, bool * errexit_exempt) {
        if (command == NULL) return 0;

        switch (command->type) {
        case CMD_SIMPLE:
                return run_simple(command);
        case CMD_CONNECTION: {
                CONNECTION_CMD_T * connection = command->body.connection;
                if (connection == NULL) return 0;
                switch (connection->connector) {
                case CONN_PIPE:
                case CONN_BAR_AND:
                        return run_pipeline(command);
                case CONN_AND_AND: {
                        errexit_suppressed++;
                        int left = selsh_operate(connection->left);
                        errexit_suppressed--;
                        if (left != 0 || shell_exit_requested ||
                            shell_return_requested) {
                                *errexit_exempt = true;
                                return left;
                        }
                        return selsh_operate(connection->right);
                }
                case CONN_OR_OR: {
                        errexit_suppressed++;
                        int left = selsh_operate(connection->left);
                        errexit_suppressed--;
                        if (left == 0 || shell_exit_requested ||
                            shell_return_requested)
                                return left;
                        return selsh_operate(connection->right);
                }
                case CONN_SEMI: {
                        int left = selsh_operate(connection->left);
                        if (shell_exit_requested || shell_return_requested ||
                            shell_break_requested || shell_continue_requested)
                                return left;
                        return selsh_operate(connection->right);
                }
                case CONN_AMP: {
                        bool jc   = job_control_on();
                        fflush(NULL);
        pid_t pid = fork();
                        if (pid == -1) {
                                shell_error("fork: %s", strerror(errno));
                                return 1;
                        }
                        if (pid == 0) {
                                job_handoff_suppressed = true;
                                bash_subshell_level++;
                                if (jc) (void)setpgid(0, 0);
                                traps_reset_in_child();
                                int status = selsh_operate(connection->left);
                                fflush(NULL);
                                _exit(status);
                        }
                        if (jc) (void)setpgid(pid, pid);
                        last_background_pid = pid;
                        {
                                BUF description;
                                buf_init(&description);
                                describe_command(connection->left,
                                                 &description);
                                job_add(pid, description.data);
                                free(description.data);
                        }
                        if (connection->right == NULL) return 0;
                        return selsh_operate(connection->right);
                }
                }
                return 1;
        }
        case CMD_IF: {
                struct if_cmd * if_cmd = command->body.if_cmd;
                if (if_cmd == NULL) return 0;
                errexit_suppressed++;
                int condition = selsh_operate(if_cmd->condition);
                errexit_suppressed--;
                if (condition == 0) return selsh_operate(if_cmd->then_branch);
                if (if_cmd->else_branch != NULL)
                        return selsh_operate(if_cmd->else_branch);
                return 0;
        }
        case CMD_WHILE:
                return run_while(command, false);
        case CMD_UNTIL:
                return run_while(command, true);
        case CMD_FOR:
                return run_for(command);
        case CMD_CASE:
                return run_case(command);
        case CMD_FUNCTION_DEF:
                if (command->body.function != NULL &&
                    command->body.function->name != NULL) {
                        function_set(command->body.function->name,
                                     command->body.function->body);
                        return 0;
                }
                return 1;
        case CMD_GROUP:
                return selsh_operate(group_body(command));
        case CMD_SUBSHELL: {
                bool jc   = job_control_on();
                fflush(NULL);
        pid_t pid = fork();
                int status;
                if (pid == -1) {
                        shell_error("fork: %s", strerror(errno));
                        return 1;
                }
                if (pid == 0) {
                        job_handoff_suppressed = true;
                        bash_subshell_level++;
                        if (jc) (void)setpgid(0, 0);
                        traps_reset_in_child();
                        COMMAND_T * body = command->body.subshell == NULL
                                               ? NULL
                                               : command->body.subshell->body;
                        status           = selsh_operate(body);
                        fflush(NULL);
                        _exit(status);
                }
                if (jc) {
                        (void)setpgid(pid, pid);
                        terminal_give(pid);
                        status = wait_foreground(pid, pid, "( ... )");
                        terminal_take();
                        return status;
                }
                return wait_for(pid);
        }
        case CMD_ARITH: {
                struct arith_cmd * arith = command->body.arith;
                BUF expression;
                long long value = 0;
                if (arith == NULL) return 1;
                buf_init(&expression);
                for (WORD_LIST_T * word = arith->exp; word != NULL;
                     word               = word->next) {
                        char * text = render_word(&word->word);
                        if (expression.len > 0) buf_putc(&expression, ' ');
                        buf_append(&expression, text);
                        free(text);
                }
                bool ok = eval_arithmetic(expression.data, &value);
                free(expression.data);
                if (!ok) {
                        shell_error("arithmetic syntax error");
                        return 2;
                }
                return value == 0 ? 1 : 0;
        }
        case CMD_COND: {
                struct cond_cmd * cond = command->body.cond;
                if (cond == NULL || cond->expression == NULL) return 1;
                return cond_evaluate(cond->expression) ? 0 : 1;
        }
        case CMD_ARITH_FOR: {
                struct for_arith_cmd * loop = command->body.for_arith;
                long long value             = 0;
                int status                  = 0;
                if (loop == NULL) return 1;
                if (loop->init != NULL && !arith_words(loop->init, &value))
                        return 2;
                shell_loop_depth++;
                for (;;) {
                        if (loop->test != NULL) {
                                if (!arith_words(loop->test, &value)) break;
                                if (value == 0) break;
                        }
                        status = selsh_operate(loop->body);
                        if (shell_continue_requested) {
                                if (--shell_continue_levels > 0) break;
                                shell_continue_requested = false;
                                shell_continue_levels    = 1;
                        } else if (shell_break_requested) {
                                if (--shell_break_levels > 0) break;
                                shell_break_requested = false;
                                shell_break_levels    = 1;
                                break;
                        } else if (shell_exit_requested ||
                                   shell_return_requested) {
                                break;
                        }
                        if (loop->step != NULL &&
                            !arith_words(loop->step, &value))
                                break;
                }
                shell_loop_depth--;
                return status;
        }
        case CMD_SELECT:
                return run_select(command);
        case CMD_COPROC:
                return run_coproc(command);
        }
        return 1;
}



void selsh_complete_command(const char * prefix,
                           bool (*emit)(const char * name, void * arg),
                           void * arg) {
        size_t prefix_len = strlen(prefix);

        for (size_t i = 0;
             i < sizeof(shell_builtin_names) / sizeof(shell_builtin_names[0]);
             i++) {
                if (completion_prefix(shell_builtin_names[i], prefix, prefix_len) &&
                    !emit(shell_builtin_names[i], arg))
                        return;
        }
        for (SHELL_FUNCTION_T * function = shell_functions; function != NULL;
             function                    = function->next) {
                if (completion_prefix(function->name, prefix, prefix_len) &&
                    !emit(function->name, arg))
                        return;
        }

        const char * path = shellvar_get("PATH");
        if (path == NULL) path = "/bin:/usr/bin";
        char * path_copy = shell_strdup(path);
        char * save      = NULL;
        for (char * dir = strtok_r(path_copy, ":", &save); dir != NULL;
             dir        = strtok_r(NULL, ":", &save)) {
                DIR * directory = opendir(dir[0] == '\0' ? "." : dir);
                if (directory == NULL) continue;
                struct dirent * entry;
                while ((entry = readdir(directory)) != NULL) {
                        if (entry->d_name[0] == '.') continue;
                        if (!completion_prefix(entry->d_name, prefix, prefix_len))
                                continue;
                        size_t total = strlen(dir) + strlen(entry->d_name) + 2;
                        char * full  = mem_alloc(total);
                        if (dir[0] == '\0')
                                snprintf(full, total, "%s", entry->d_name);
                        else
                                snprintf(
                                    full, total, "%s/%s", dir, entry->d_name);
                        bool executable = access(full, X_OK) == 0;
                        free(full);
                        if (executable && !emit(entry->d_name, arg)) {
                                closedir(directory);
                                free(path_copy);
                                return;
                        }
                }
                closedir(directory);
        }
        free(path_copy);
}

int selsh_operate(COMMAND_T * command) {
        int status;
        bool errexit_exempt = false;

        if (command == NULL) return last_status;
        if (shell_exit_requested) return last_status;

        uint32_t saved_lineno = runtime_lineno;
        runtime_lineno        = command->line;
        bool timed = (command->flags & CMD_TIME_PIPELINE) != 0;
        struct timespec time_start = {0, 0};
        struct rusage self_start = {0}, child_start = {0};
        if (timed) {
                clock_gettime(CLOCK_MONOTONIC, &time_start);
                (void)getrusage(RUSAGE_SELF, &self_start);
                (void)getrusage(RUSAGE_CHILDREN, &child_start);
        }

        int saved_suppress   = errexit_suppressed;
        bool redirect_failed = false;
        if ((command->flags & CMD_INVERT_RETURN) != 0) errexit_suppressed++;

        if (command->type == CMD_SIMPLE) {
                status = run_simple(command);
        } else if (command->redirects != NULL) {
                SAVED_FD saved[128];
                size_t saved_count = 0;
                if (!redirs_apply(command->redirects,
                                  saved,
                                  &saved_count,
                                  sizeof(saved) / sizeof(saved[0]))) {
                        saved_fd_restore(saved, saved_count);
                        status          = redir_failure_status;
                        redirect_failed = true;
                } else {
                        status = run_dispatch(
                            command,
                            &errexit_exempt); /* dispatch sees redirs but does
                                                 not reapply except SIMPLE */
                        saved_fd_restore(saved, saved_count);
                }
        } else {
                status = run_dispatch(command, &errexit_exempt);
        }

        if ((command->flags & CMD_INVERT_RETURN) != 0) {
                status             = status == 0 ? 1 : 0;
                errexit_suppressed = saved_suppress;
        }
        last_status          = status;
        bool errexit_applies = true;
        if (!redirect_failed &&
            (command->type == CMD_GROUP || command->type == CMD_FOR ||
             command->type == CMD_WHILE || command->type == CMD_UNTIL ||
             command->type == CMD_IF || command->type == CMD_CASE ||
             command->type == CMD_SELECT))
                errexit_applies = false; /* inner commands already applied -e */
        if (command->type == CMD_CONNECTION &&
            command->body.connection != NULL) {
                CONN_TYPE connector = command->body.connection->connector;
                if (connector == CONN_SEMI || connector == CONN_AMP ||
                    connector == CONN_AND_AND || connector == CONN_OR_OR)
                        errexit_applies = false;
        }
        if (status != 0 && errexit_applies && !errexit_exempt &&
            (return_context_depth == 0 || opt_errtrace))
                run_special_trap(trap_err);
        if (opt_errexit && errexit_applies && status != 0 &&
            errexit_suppressed == 0 && !errexit_exempt &&
            (command->flags & CMD_INVERT_RETURN) == 0 &&
            !shell_exit_requested) {
                shell_exit_requested = true;
                shell_exit_status    = status;
        }
        if (timed) {
                struct timespec time_end;
                struct rusage self_end = {0}, child_end = {0};
                clock_gettime(CLOCK_MONOTONIC, &time_end);
                (void)getrusage(RUSAGE_SELF, &self_end);
                (void)getrusage(RUSAGE_CHILDREN, &child_end);
                double elapsed = (double)(time_end.tv_sec - time_start.tv_sec)
                               + (double)(time_end.tv_nsec - time_start.tv_nsec) / 1e9;
                double user = (double)(self_end.ru_utime.tv_sec - self_start.ru_utime.tv_sec)
                            + (double)(self_end.ru_utime.tv_usec - self_start.ru_utime.tv_usec) / 1e6
                            + (double)(child_end.ru_utime.tv_sec - child_start.ru_utime.tv_sec)
                            + (double)(child_end.ru_utime.tv_usec - child_start.ru_utime.tv_usec) / 1e6;
                double sys = (double)(self_end.ru_stime.tv_sec - self_start.ru_stime.tv_sec)
                           + (double)(self_end.ru_stime.tv_usec - self_start.ru_stime.tv_usec) / 1e6
                           + (double)(child_end.ru_stime.tv_sec - child_start.ru_stime.tv_sec)
                           + (double)(child_end.ru_stime.tv_usec - child_start.ru_stime.tv_usec) / 1e6;
                fprintf(stderr, "real %.3f\nuser %.3f\nsys %.3f\n", elapsed, user, sys);
        }
        trap_run_pending();
        runtime_lineno = saved_lineno;
        return status;
}

/* ── parsing and session setup ── */

static STAREA_T * session_arena;
static int run_string_depth;

static char * arena_strdup(const char * text) {
        size_t len  = strlen(text) + 1;
        char * copy = stalloc(session_arena, len);
        memcpy(copy, text, len);
        return copy;
}

void selsh_set_args(const char * arg0, int argc, char * const argv[]) {
        shell_arg0             = arg0 == NULL ? "selsh" : arg0;
        shell_positional_count = 0;
        if (argc <= 0 || argv == NULL) return;
        for (int i = 0; i < argc && shell_positional_count < 255; i++)
                shell_positional[shell_positional_count++] = argv[i];
}

bool selsh_exit_requested(void) {
        return shell_exit_requested;
}

bool selsh_option_ignoreeof(void) {
        return opt_ignoreeof;
}

bool selsh_option_vi_mode(void) {
        return opt_vi;
}

bool selsh_rl_completion_ignore_case(void) {
        return rl_completion_ignore_case;
}

bool selsh_rl_show_all_if_ambiguous(void) {
        return rl_show_all_if_ambiguous;
}

int selsh_rl_bell_style(void) {
        return rl_bell_style;
}

int selsh_shutdown(void) {
        int status = shell_exit_requested ? shell_exit_status : last_status;

        if (shell_exit_trap != NULL) {
                char * trap          = shell_exit_trap;
                bool had_exit        = shell_exit_requested;
                int had_status       = shell_exit_status;
                shell_exit_trap      = NULL;
                shell_exit_requested = false;
                last_status          = status;
                in_exit_trap         = true;
                exit_trap_status     = status;
                (void)selsh_run_string(trap);
                in_exit_trap = false;
                if (shell_exit_requested)
                        status = shell_exit_status; /* the trap called exit */
                else {
                        shell_exit_requested = had_exit;
                        shell_exit_status    = had_status;
                }
                free(trap);
        }
        for (int sig = 1; sig < NSIG; sig++) {
                free(trap_actions[sig]);
                trap_actions[sig] = NULL;
        }
        free(shell_exit_trap);
        shell_exit_trap = NULL;
        while (shell_functions != NULL) {
                SHELL_FUNCTION_T * next = shell_functions->next;
                free(shell_functions->name);
                free(shell_functions);
                shell_functions = next;
        }
        if (session_arena != NULL) {
                stdestroy(session_arena);
                session_arena = NULL;
        }
        return status;
}

int selsh_run_string(const char * source) {
        TOKEN_T * ctx;
        COMMAND_T * command;
        INPUT input;
        int status;

        if (source == NULL) return 0;
        if (shell_pid == 0) shell_pid = getpid();
        run_string_depth++;
        if (shell_exit_requested) return shell_exit_status;
        if (session_arena == NULL) session_arena = stnew();

        ctx = mem_alloc(sizeof(*ctx) * 5);
        memset(ctx, 0, sizeof(*ctx) * 5);
        input.source = source;
        input.cursor = source;
        input.end    = source + strlen(source);
        status       = last_status;

        while (input.cursor < input.end && !shell_exit_requested) {
                STCHECKPOINT_T checkpoint = stcheckpoint(session_arena);
                size_t generation         = function_generation;
                bool saved_refs           = arena_persistent_refs;
                bool stop                 = false;
                const char * before       = input.cursor;

                arena_persistent_refs = false;
                if (opt_verbose) {
                        const char * line_end = input.cursor;
                        while (line_end < input.end && *line_end != '\n')
                                line_end++;
                        fwrite(input.cursor,
                               1,
                               (size_t)(line_end - input.cursor),
                               stderr);
                        fputc('\n', stderr);
                }
                parse_error_clear();
                command = parse_main(&input, ctx, session_arena);
                if (parse_error_pending()) {
                        shell_error("syntax error");
                        if (!shell_interactive) {
                                shell_exit_requested = true;
                                shell_exit_status    = 2;
                        }
                        stop = true;
                }
                if (!stop) {
                        if (command != NULL && !opt_noexec)
                                status = selsh_operate(command);
                        if (input.cursor == before)
                                stop = true; /* no progress: avoid spinning on
                                                malformed input */
                }

                bool keep =
                    arena_persistent_refs || function_generation != generation;
                arena_persistent_refs = saved_refs || arena_persistent_refs;
                if (!keep) strewind(session_arena, checkpoint);
                if (stop) break;
        }
        if (shell_exit_requested) status = shell_exit_status;
        free(ctx);
        if (run_string_depth == 1) procfile_close_all();
        run_string_depth--;
        return status;
}
