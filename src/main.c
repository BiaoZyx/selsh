/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#include "selshgeneral.h"

#include "lineedit.h"
#include "main.h"
#include "operate.h"
#include "shellvar.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

extern char ** environ;

static bool startup_no_rc;
static bool startup_no_profile;
static const char * startup_rcfile;

int selsh_init_finished    = 0;
struct user_str selsh_user = {-1, -1, -1, -1, -1, -1, NULL, NULL, NULL};

static char * read_all(FILE * file) {
        char * data = NULL;
        size_t len  = 0;
        size_t cap  = 0;

        for (;;) {
                size_t available;
                size_t count;

                if (cap - len < 4096) {
                        size_t next  = cap == 0 ? 8192 : cap * 2;
                        char * grown = realloc(data, next + 1);
                        if (grown == NULL) {
                                free(data);
                                return NULL;
                        }
                        data = grown;
                        cap  = next;
                }
                available = cap - len;
                count     = fread(data + len, 1, available, file);
                len += count;
                if (count < available) {
                        if (ferror(file)) {
                                free(data);
                                return NULL;
                        }
                        break;
                }
        }
        if (data == NULL) {
                data = malloc(1);
                if (data == NULL) return NULL;
        }
        data[len] = '\0';
        return data;
}

static void run_startup_file(const char * path) {
        FILE * file = fopen(path, "r");
        if (file == NULL) return;
        char * source = read_all(file);
        fclose(file);
        if (source != NULL) {
                (void)selsh_run_string(source);
                free(source);
        }
}

static int run_source(const char * source) {
        int status = selsh_run_string(source);

        fflush(stdout);
        return status;
}

/* Heuristic: does this text still need more input (quotes, grouping, keywords)?
 */
static bool needs_more_input(const char * text) {
        int single = 0, dbl = 0, backtick = 0;
        bool escape      = false;
        char * plain     = malloc(strlen(text) + 1);
        size_t plain_len = 0;
        bool need        = false;

        if (plain == NULL) return false;
        for (const char * p = text; *p != '\0'; p++) {
                if (escape) {
                        plain[plain_len++] = ' ';
                        escape             = false;
                        continue;
                }
                if (*p == '\\' && single == 0) {
                        escape             = true;
                        plain[plain_len++] = ' ';
                        continue;
                }
                if (single) {
                        if (*p == '\'') single = 0;
                        plain[plain_len++] = ' ';
                        continue;
                }
                if (dbl) {
                        if (*p == '"') dbl = 0;
                        plain[plain_len++] = ' ';
                        continue;
                }
                if (backtick) {
                        if (*p == '`') backtick = 0;
                        plain[plain_len++] = ' ';
                        continue;
                }
                if (*p == '\'') {
                        single             = 1;
                        plain[plain_len++] = ' ';
                        continue;
                }
                if (*p == '"') {
                        dbl                = 1;
                        plain[plain_len++] = ' ';
                        continue;
                }
                if (*p == '`') {
                        backtick           = 1;
                        plain[plain_len++] = ' ';
                        continue;
                }
                plain[plain_len++] = *p;
        }
        plain[plain_len] = '\0';
        if (escape || single || dbl || backtick) {
                free(plain);
                return true;
        }

        const char * expect[256];
        size_t depth   = 0;
        const char * p = plain;
        while (*p != '\0') {
                while (*p == ' ' || *p == '\t' || *p == '\n') p++;
                if (*p == '\0') break;
                if (*p == ';' || *p == '|' || *p == '&' || *p == '(' ||
                    *p == ')' || *p == '{' || *p == '}') {
                        char op = *p++;
                        if (op == '(') {
                                if (depth < 256) expect[depth++] = ")";
                        } else if (op == '{') {
                                if (depth < 256) expect[depth++] = "}";
                        } else if (op == ')' || op == '}') {
                                if (depth > 0) depth--;
                        } else if (op == '|' || op == '&') {
                                if (*p == op) {
                                        p++;
                                        need = true;
                                } else if (op == '|')
                                        need = true;
                                else
                                        need = false;
                        } else
                                need = false;
                        continue;
                }
                const char * start = p;
                while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' &&
                       *p != ';' && *p != '|' && *p != '&' && *p != '(' &&
                       *p != ')' && *p != '{' && *p != '}')
                        p++;
                size_t len = (size_t)(p - start);
                need       = false;
#define IS(word) (len == sizeof(word) - 1 && memcmp(start, word, len) == 0)
                if (IS("if") || IS("case") || IS("for") || IS("while") ||
                    IS("until") || IS("select")) {
                        if (depth < 256)
                                expect[depth++] =
                                    IS("case") ? "esac"
                                               : (IS("if") ? "fi" : "done");
                } else if (IS("fi") || IS("done") || IS("esac")) {
                        if (depth > 0) depth--;
                } else if (IS("then") || IS("do") || IS("else") || IS("elif") ||
                           IS("in")) {
                        need =
                            IS("then") || IS("do") || IS("else") || IS("elif");
                }
#undef IS
        }
        free(plain);
        return depth > 0 || need;
}

static void update_window_size(void) {
        if (!selsh_shopt_get("checkwinsize") || !isatty(STDIN_FILENO))
                return;
        struct winsize size;
        if (ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row > 0) {
                char buffer[16];
                snprintf(buffer, sizeof(buffer), "%u", size.ws_row);
                (void)shellvar_set("LINES", buffer);
                snprintf(buffer, sizeof(buffer), "%u", size.ws_col);
                (void)shellvar_set("COLUMNS", buffer);
        }
}

static bool run_prompt_command(const char * key, const char * value, void * arg) {
        (void)key;
        (void)arg;
        if (value != NULL && value[0] != '\0')
                (void)selsh_run_string(value);
        return true;
}

static char * read_command_line(void) {
        update_window_size();
        if (shellvar_is_array("PROMPT_COMMAND")) {
                shellvar_array_each("PROMPT_COMMAND", run_prompt_command, NULL);
        } else {
                const char * prompt_command = shellvar_get("PROMPT_COMMAND");
                if (prompt_command != NULL && prompt_command[0] != '\0')
                        (void)selsh_run_string(prompt_command);
        }
        const char * ps1 = shellvar_get("PS1");
        if (ps1 == NULL) ps1 = geteuid() == 0 ? "# " : "$ ";
        char * prompt = selsh_expand_prompt(ps1);
        char * line   = selsh_readline(prompt);
        free(prompt);
        char * buffer;
        size_t len, cap;

        if (line == NULL) return NULL;
        len    = strlen(line);
        cap    = len + 1;
        buffer = malloc(cap);
        if (buffer == NULL) {
                free(line);
                return NULL;
        }
        memcpy(buffer, line, len + 1);
        free(line);

        while (needs_more_input(buffer)) {
                const char * ps2 = shellvar_get("PS2");
                char * prompt2   = selsh_expand_prompt(ps2 == NULL ? "> " : ps2);
                line             = selsh_readline(prompt2);
                free(prompt2);
                if (line == NULL) break;
                size_t add = strlen(line);
                if (len + add + 2 > cap) {
                        while (len + add + 2 > cap) cap *= 2;
                        char * grown = realloc(buffer, cap);
                        if (grown == NULL) {
                                free(line);
                                free(buffer);
                                return NULL;
                        }
                        buffer = grown;
                }
                buffer[len++] = '\n';
                memcpy(buffer + len, line, add + 1);
                len += add;
                free(line);
        }
        return buffer;
}

static int run_interactive(void) {
        int status = 0;

        selsh_init_interactive();
        if (shellvar_get("ENV") != NULL && shellvar_get("ENV")[0] != '\0')
                (void)selsh_run_string(". $ENV");

        for (;;) {
                char * line = read_command_line();
                if (line == NULL) {
                        if (selsh_option_ignoreeof()) {
                                fputs("Use \"exit\" to leave the shell.\n",
                                      stderr);
                                continue;
                        }
                        break;
                }
                const char * ps0 = shellvar_get("PS0");
                if (ps0 != NULL && ps0[0] != '\0') {
                        char * expanded = selsh_expand_prompt(ps0);
                        fputs(expanded, stdout);
                        fflush(stdout);
                        free(expanded);
                }
                status = run_source(line);
                free(line);
                if (selsh_exit_requested()) break;
        }
        return status;
}

static int run_login_files(void) {
        int status = 0;
        const char * home;

        if (startup_no_profile) return 0;

        if (access("/etc/profile", R_OK) == 0)
                status = selsh_run_string(". /etc/profile");
        home = shellvar_get("HOME");
        if (home != NULL) {
                size_t len  = strlen(home) + strlen("/.profile") + 1;
                char * path = malloc(len);
                if (path != NULL) {
                        snprintf(path, len, "%s/.profile", home);
                        if (access(path, R_OK) == 0)
                                status =
                                    selsh_run_string(". $HOME/.profile");
                        free(path);
                }
        }
        return status;
}

int main(int argc, char * nullable * nonnull argv) {
        int status                  = 0;
        bool interactive            = false;
        bool login                  = false;
        bool use_stdin              = false;
        bool have_command           = false;
        const char * command_string = NULL;
        int index                   = 1;

        setlocale(LC_ALL, "");
        shellvar_init(environ);
        if (shellvar_get("HOSTNAME") == NULL) {
                char hostname[256];
                if (gethostname(hostname, sizeof(hostname)) == 0) {
                        hostname[sizeof(hostname) - 1] = '\0';
                        (void)shellvar_set("HOSTNAME", hostname);
                }
        }
        if (shellvar_get("OPTIND") == NULL) (void)shellvar_set("OPTIND", "1");
        {
                const char * level = shellvar_get("SHLVL");
                int next = level == NULL ? 1 : (int)strtol(level, NULL, 10) + 1;
                char buffer[16];
                snprintf(buffer, sizeof(buffer), "%d", next);
                (void)shellvar_set("SHLVL", buffer);
        }
        (void)shellvar_set("BASH_VERSION", "5.3.9(1)-release");
        (void)shellvar_make_array("BASH_VERSINFO", false);
        {
                static const char *const info[] = {"5", "3", "9", "1", "release",
                                                   "x86_64-unknown-linux", "5.3.9(1)-release"};
                for (size_t i = 0; i < sizeof(info) / sizeof(info[0]); i++) {
                        char key[16];
                        snprintf(key, sizeof(key), "%zu", i);
                        (void)shellvar_array_set("BASH_VERSINFO", key, info[i]);
                }
        }

        for (; index < argc; index++) {
                const char * arg = argv[index];
                bool stop        = false;

                if (strcmp(arg, "--") == 0) {
                        index++;
                        break;
                }
                if (arg[0] == '-' && arg[1] == '-' && arg[2] != '\0') {
                        if (strcmp(arg, "--norc") == 0) { startup_no_rc = true; continue; }
                        if (strcmp(arg, "--noprofile") == 0) { startup_no_profile = true; continue; }
                        if (strcmp(arg, "--login") == 0) { login = true; continue; }
                        if (strcmp(arg, "--posix") == 0) {
                                (void)selsh_set_option_by_name("posix", true);
                                continue;
                        }
                        if (strcmp(arg, "--rcfile") == 0 && index + 1 < argc) {
                                startup_rcfile = argv[++index];
                                continue;
                        }
                        fprintf(stderr, "selsh: %s: invalid option\n", arg);
                        return 2;
                }
                if (arg[0] != '-' && arg[0] != '+') break;
                if (arg[1] == '\0') break; /* lone "-" is an operand */
                bool enable = arg[0] == '-';
                for (const char * o = arg + 1; *o != '\0'; o++) {
                        switch (*o) {
                        case 'c':
                                if (!enable) break;
                                if (index + 1 >= argc) {
                                        fputs("selsh: -c requires a "
                                              "command string\n",
                                              stderr);
                                        return 2;
                                }
                                command_string = argv[++index];
                                have_command   = true;
                                stop           = true;
                                break;
                        case 'i':
                                interactive = enable;
                                break;
                        case 'l':
                                login = enable;
                                break;
                        case 's':
                                use_stdin = enable;
                                break;
                        case 'h':
                                break; /* hashall: accepted, no cache to control
                                        */
                        case 'o': {
                                const char * name;
                                if (o[1] != '\0') {
                                        name = o + 1;
                                } else if (index + 1 < argc) {
                                        name = argv[++index];
                                } else {
                                        (void)selsh_run_string(
                                            enable ? "set -o" : "set +o");
                                        name = NULL;
                                }
                                if (name != NULL &&
                                    !selsh_set_option_by_name(name,
                                                                   enable)) {
                                        fprintf(stderr,
                                                "selsh: -o %s: invalid "
                                                "option name\n",
                                                name);
                                        return 2;
                                }
                                while (o[1] != '\0') o++;
                                break;
                        }
                        default:
                                if (!selsh_set_option_by_flag(*o,
                                                                   enable)) {
                                        fprintf(
                                            stderr,
                                            "selsh: -%c: invalid option\n",
                                            *o);
                                        return 2;
                                }
                                break;
                        }
                        if (stop) break;
                }
                if (stop) {
                        index++;
                        break;
                }
        }

        int remaining    = argc - index;
        char ** operands = argv + index;
        bool have_script = !have_command && !use_stdin && remaining > 0;

        if (!interactive && !have_command && !have_script &&
            isatty(STDIN_FILENO))
                interactive = true;
        selsh_set_interactive(interactive);

        if (login) status = run_login_files();
        if (interactive && !startup_no_rc) {
                const char * home = shellvar_get("HOME");
                if (startup_rcfile != NULL) {
                        run_startup_file(startup_rcfile);
                } else if (home != NULL) {
                        size_t len = strlen(home) + strlen("/.selshrc") + 1;
                        char * path = malloc(len);
                        if (path != NULL) {
                                snprintf(path, len, "%s/.selshrc", home);
                                run_startup_file(path);
                                free(path);
                        }
                }
        }

        if (have_command) {
                const char * name = remaining > 0 ? operands[0] : "selsh";
                selsh_set_args(
                    name, remaining - 1, remaining > 1 ? operands + 1 : NULL);
                status = run_source(command_string);
        } else if (have_script) {
                FILE * file = fopen(operands[0], "r");
                char * source;
                if (file == NULL) {
                        fprintf(stderr,
                                "selsh: %s: %s\n",
                                operands[0],
                                strerror(errno));
                        shellvar_shutdown();
                        return 127;
                }
                source = read_all(file);
                fclose(file);
                if (source == NULL) {
                        fprintf(stderr,
                                "selsh: cannot read %s\n",
                                operands[0]);
                        shellvar_shutdown();
                        return 1;
                }
                selsh_set_args(operands[0],
                                    remaining - 1,
                                    remaining > 1 ? operands + 1 : NULL);
                status = run_source(source);
                free(source);
        } else {
                selsh_set_args(argv[0], remaining, operands);
                if (interactive) {
                        status = run_interactive();
                } else {
                        char * source = read_all(stdin);
                        if (source == NULL) {
                                fputs(
                                    "selsh: cannot read standard input\n",
                                    stderr);
                                shellvar_shutdown();
                                return 1;
                        }
                        status = run_source(source);
                        free(source);
                }
        }

        status = selsh_shutdown();
        shellvar_shutdown();
        return status;
}
