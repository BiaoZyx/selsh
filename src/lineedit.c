/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
/* Minimal interactive line editor: history, completion, autosuggestion,
 * highlighting. */
#include "selshgeneral.h"
#include <strings.h>

#include "lineedit.h"
#include "operate.h"
#include "options.h"
#include "shellvar.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define HISTORY_MAX 1000
#define CANDIDATE_MAX 256

/* ── ANSI colours ── */

#define C_RESET "\x1b[0m"
#define C_GREY "\x1b[90m"
#define C_GREEN "\x1b[32m"
#define C_YELLOW "\x1b[33m"
#define C_MAGENTA "\x1b[35m"
#define C_CYAN "\x1b[36m"
#define C_RED "\x1b[31m"

/* ── history ── */

static char * history[HISTORY_MAX];
static size_t history_count;
static bool history_loaded;

static char * history_file_path(void) {
        const char * file = shellvar_get("HISTFILE");
        const char * home = shellvar_get("HOME");
        char * path;

        if (file != NULL && file[0] != '\0') return strdup(file);
        if (home == NULL) return NULL;
        size_t len = strlen(home) + strlen("/.selsh_history") + 1;
        path       = malloc(len);
        if (path != NULL) snprintf(path, len, "%s/.selsh_history", home);
        return path;
}

static void history_load(void) {
        if (history_loaded) return;
        history_loaded = true;

        char * path = history_file_path();
        if (path == NULL) return;
        FILE * file = fopen(path, "r");
        free(path);
        if (file == NULL) return;

        char * line = NULL;
        size_t cap  = 0;
        ssize_t len;
        while ((len = getline(&line, &cap, file)) != -1) {
                if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';
                if (len == 0) continue;
                if (history_count == HISTORY_MAX) {
                        free(history[0]);
                        memmove(history,
                                history + 1,
                                (HISTORY_MAX - 1) * sizeof(history[0]));
                        history_count--;
                }
                history[history_count++] = strdup(line);
        }
        free(line);
        fclose(file);
}

static void history_store(const char * line) {
        history_load();
        if (line == NULL || line[0] == '\0') return;
        if (history_count > 0 && strcmp(history[history_count - 1], line) == 0)
                return;
        if (history_count == HISTORY_MAX) {
                free(history[0]);
                memmove(history,
                        history + 1,
                        (HISTORY_MAX - 1) * sizeof(history[0]));
                history_count--;
        }
        history[history_count++] = strdup(line);
}

static void history_add(const char * line) {
        if (line == NULL || line[0] == '\0' || !option_get(OPT_HISTORY)) return;
        history_store(line);

        char * path = history_file_path();
        if (path == NULL) return;
        FILE * file = fopen(path, "a");
        free(path);
        if (file != NULL) {
                fprintf(file, "%s\n", line);
                fclose(file);
        }
}

size_t selsh_history_count(void) {
        history_load();
        return history_count;
}

const char * nullable selsh_history_at(size_t index) {
        history_load();
        return index < history_count ? history[index] : NULL;
}

void selsh_history_push(const char * nonnull line) {
        history_store(line);
}

void selsh_history_clear(void) {
        for (size_t i = 0; i < history_count; i++) free(history[i]);
        history_count = 0;
}

bool selsh_history_delete(size_t index) {
        if (index >= history_count) return false;
        free(history[index]);
        memmove(history + index,
                history + index + 1,
                (history_count - index - 1) * sizeof(history[0]));
        history_count--;
        return true;
}

void selsh_history_write_file(const char * nonnull path) {
        FILE * file = fopen(path, "w");
        if (file == NULL) return;
        for (size_t i = 0; i < history_count; i++)
                fprintf(file, "%s\n", history[i]);
        fclose(file);
}

size_t selsh_history_read_file(const char * nonnull path) {
        FILE * file = fopen(path, "r");
        if (file == NULL) return 0;
        char * line  = NULL;
        size_t cap   = 0;
        size_t count = 0;
        ssize_t len;
        while ((len = getline(&line, &cap, file)) != -1) {
                if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';
                if (len > 0) {
                        history_store(line);
                        count++;
                }
        }
        free(line);
        fclose(file);
        return count;
}

/* ── editable buffer ── */

typedef struct {
        char * data;
        size_t len;
        size_t cap;
        size_t pos;
} EDIT;

static void edit_init(EDIT * edit) {
        edit->cap  = 64;
        edit->data = malloc(edit->cap);
        if (edit->data == NULL) abort();
        edit->data[0] = '\0';
        edit->len     = 0;
        edit->pos     = 0;
}

static void edit_reserve(EDIT * edit, size_t needed) {
        if (needed + 1 <= edit->cap) return;
        while (edit->cap < needed + 1) edit->cap *= 2;
        edit->data = realloc(edit->data, edit->cap);
        if (edit->data == NULL) abort();
}

static void edit_insert(EDIT * edit, char ch) {
        edit_reserve(edit, edit->len + 1);
        memmove(edit->data + edit->pos + 1,
                edit->data + edit->pos,
                edit->len - edit->pos);
        edit->data[edit->pos++] = ch;
        edit->len++;
        edit->data[edit->len] = '\0';
}

static void edit_insert_text(EDIT * edit, const char * text) {
        while (*text != '\0') edit_insert(edit, *text++);
}

static void edit_delete_before(EDIT * edit) {
        if (edit->pos == 0) return;
        memmove(edit->data + edit->pos - 1,
                edit->data + edit->pos,
                edit->len - edit->pos);
        edit->pos--;
        edit->len--;
        edit->data[edit->len] = '\0';
}

static void edit_delete_at(EDIT * edit) {
        if (edit->pos >= edit->len) return;
        memmove(edit->data + edit->pos,
                edit->data + edit->pos + 1,
                edit->len - edit->pos - 1);
        edit->len--;
        edit->data[edit->len] = '\0';
}

static void edit_set(EDIT * edit, const char * text) {
        size_t len = strlen(text);
        edit_reserve(edit, len);
        memcpy(edit->data, text, len + 1);
        edit->len = len;
        edit->pos = len;
}

static void edit_free(EDIT * edit) {
        free(edit->data);
        edit->data = NULL;
        edit->len = edit->cap = edit->pos = 0;
}

/* ── raw terminal ── */

typedef struct {
        struct termios saved;
        bool active;
} TERM_STATE;

static bool raw_enter(TERM_STATE * state) {
        if (tcgetattr(STDIN_FILENO, &state->saved) != 0) return false;
        struct termios raw = state->saved;
        raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        raw.c_iflag &= ~(tcflag_t)(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
        raw.c_cc[VMIN]  = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return false;
        state->active = true;
        return true;
}

static void raw_leave(TERM_STATE * state) {
        if (state->active) {
                tcsetattr(STDIN_FILENO, TCSANOW, &state->saved);
                state->active = false;
        }
}

static int read_byte(void) {
        unsigned char ch;
        ssize_t count;
        do {
                count = read(STDIN_FILENO, &ch, 1);
        } while (count == -1 && errno == EINTR);
        return count == 1 ? ch : -1;
}

static int read_byte_timeout(int milliseconds) {
        struct pollfd pfd = {
            .fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
        int ready = poll(&pfd, 1, milliseconds);
        if (ready <= 0) return -1;
        return read_byte();
}

/* ── highlighting ── */

static bool word_delimiter(char ch) {
        return ch == ' ' || ch == '\t' || ch == '\n' || ch == ';' ||
               ch == '&' || ch == '|' || ch == '(' || ch == ')' || ch == '<' ||
               ch == '>';
}

static void highlight_text(const char * text, size_t len) {
        size_t i              = 0;
        bool command_position = true;

        while (i < len) {
                char ch = text[i];

                if (ch == '#' && option_get(OPT_HIGHLIGHT_COMMAND)) {
                        fputs(C_GREY, stdout);
                        fwrite(text + i, 1, len - i, stdout);
                        fputs(C_RESET, stdout);
                        return;
                }
                if (ch == '\'' || ch == '"') {
                        char quote = ch;
                        if (option_get(OPT_HIGHLIGHT_STRING))
                                fputs(C_YELLOW, stdout);
                        putchar(text[i++]);
                        while (i < len) {
                                putchar(text[i]);
                                if (text[i] == '\\' && quote == '"' &&
                                    i + 1 < len) {
                                        i++;
                                        putchar(text[i++]);
                                        continue;
                                }
                                if (text[i] == quote) {
                                        i++;
                                        break;
                                }
                                i++;
                        }
                        if (option_get(OPT_HIGHLIGHT_STRING))
                                fputs(C_RESET, stdout);
                        command_position = false;
                        continue;
                }
                if (ch == '$') {
                        if (option_get(OPT_HIGHLIGHT_VAR))
                                fputs(C_MAGENTA, stdout);
                        putchar(text[i++]);
                        if (i < len && text[i] == '{') {
                                int depth = 1;
                                putchar(text[i++]);
                                while (i < len && depth > 0) {
                                        if (text[i] == '{')
                                                depth++;
                                        else if (text[i] == '}')
                                                depth--;
                                        putchar(text[i++]);
                                }
                        } else if (i < len && text[i] == '(') {
                                int depth = 1;
                                putchar(text[i++]);
                                while (i < len && depth > 0) {
                                        if (text[i] == '(')
                                                depth++;
                                        else if (text[i] == ')')
                                                depth--;
                                        putchar(text[i++]);
                                }
                        } else {
                                while (i < len &&
                                       (isalnum((unsigned char)text[i]) ||
                                        text[i] == '_' || text[i] == '?' ||
                                        text[i] == '#' || text[i] == '@' ||
                                        text[i] == '*' || text[i] == '$' ||
                                        text[i] == '!' || text[i] == '-'))
                                        putchar(text[i++]);
                        }
                        if (option_get(OPT_HIGHLIGHT_VAR))
                                fputs(C_RESET, stdout);
                        command_position = false;
                        continue;
                }
                if (ch == '<' || ch == '>') {
                        if (option_get(OPT_HIGHLIGHT_REDIR))
                                fputs(C_CYAN, stdout);
                        while (i < len && (text[i] == '<' || text[i] == '>' ||
                                           text[i] == '&' || text[i] == '|' ||
                                           isdigit((unsigned char)text[i])))
                                putchar(text[i++]);
                        if (option_get(OPT_HIGHLIGHT_REDIR))
                                fputs(C_RESET, stdout);
                        command_position = false;
                        continue;
                }
                if (ch == ';' || ch == '&' || ch == '|' || ch == '(' ||
                    ch == ')') {
                        fputs(C_RED, stdout);
                        putchar(ch);
                        fputs(C_RESET, stdout);
                        i++;
                        if (ch == ';' || ch == '&' || ch == '|' || ch == '(')
                                command_position = true;
                        continue;
                }
                if (ch == ' ' || ch == '\t') {
                        putchar(ch);
                        i++;
                        continue;
                }
                size_t start = i;
                while (i < len && !isspace((unsigned char)text[i]) &&
                       !strchr("'\"$<>&|;()", text[i]))
                        i++;
                if (command_position && option_get(OPT_HIGHLIGHT_COMMAND))
                        fputs(C_GREEN, stdout);
                fwrite(text + start, 1, i - start, stdout);
                if (command_position && option_get(OPT_HIGHLIGHT_COMMAND))
                        fputs(C_RESET, stdout);
                command_position = false;
        }
}

/* ── rendering ── */

static size_t last_cursor_up;

static size_t prompt_last_width(const char * prompt) {
        const char * last = strrchr(prompt, '\n');
        const char * p    = last == NULL ? prompt : last + 1;
        size_t width      = 0;

        while (*p != '\0') {
                if (*p == 27) {
                        p++;
                        if (*p == '[') { /* CSI */
                                p++;
                                while (*p != '\0' && !(*p >= '@' && *p <= '~'))
                                        p++;
                                if (*p != '\0') p++;
                        } else if (*p == ']') { /* OSC, terminated by BEL or ST */
                                p++;
                                while (*p != '\0' && *p != 7) {
                                        if (*p == 27 && p[1] == '\\') {
                                                p += 2;
                                                break;
                                        }
                                        p++;
                                }
                                if (*p == 7) p++;
                        } else if (*p != '\0') {
                                p++;
                        }
                        continue;
                }
                if ((unsigned char)*p >= 32) width++;
                p++;
        }
        return width;
}

static void render(const char * prompt,
                   const EDIT * edit,
                   const char * suggestion,
                   bool visual,
                   size_t visual_start,
                   bool first,
                   const char * mode_text) {
        size_t prompt_lines = 0;
        for (const char * p = prompt; *p != '\0'; p++) {
                if (*p == '\n') prompt_lines++;
        }
        if (!first) {
                if (last_cursor_up > 0) printf("\x1b[%zuA", last_cursor_up);
                fputs("\r\x1b[J", stdout);
        }
        fputs(prompt, stdout);
        if (visual && visual_start != edit->pos) {
                size_t sel_start =
                    visual_start < edit->pos ? visual_start : edit->pos;
                size_t sel_end =
                    (visual_start < edit->pos ? edit->pos : visual_start) + 1;
                if (sel_end > edit->len) sel_end = edit->len;
                fwrite(edit->data, 1, sel_start, stdout);
                fputs("\x1b[7m", stdout);
                fwrite(edit->data + sel_start, 1, sel_end - sel_start, stdout);
                fputs("\x1b[0m", stdout);
                fwrite(edit->data + sel_end, 1, edit->len - sel_end, stdout);
        } else if (option_get(OPT_HIGHLIGHT)) {
                highlight_text(edit->data, edit->len);
        } else {
                fwrite(edit->data, 1, edit->len, stdout);
        }
        if (suggestion != NULL) {
                fputs(C_GREY, stdout);
                fputs(suggestion, stdout);
                fputs(C_RESET, stdout);
        }
        if (mode_text != NULL) {
                fputs(" \x1b[7m", stdout);
                fputs(mode_text, stdout);
                fputs("\x1b[0m", stdout);
        }

        size_t end_line     = 0;
        size_t pos_line     = 0;
        size_t last_newline = SIZE_MAX;
        for (size_t i = 0; i < edit->len; i++) {
                if (edit->data[i] == '\n') end_line++;
        }
        for (size_t i = 0; i < edit->pos; i++) {
                if (edit->data[i] == '\n') {
                        pos_line++;
                        last_newline = i;
                }
        }
        size_t pos_col =
            last_newline == SIZE_MAX ? edit->pos : edit->pos - last_newline - 1;
        size_t column =
            pos_col + (pos_line == 0 ? prompt_last_width(prompt) : 0);
        if (end_line > pos_line) printf("\x1b[%zuA", end_line - pos_line);
        fputs("\r", stdout);
        if (column > 0) printf("\x1b[%zuC", column);
        last_cursor_up = prompt_lines + pos_line;
        fflush(stdout);
}

/* ── autosuggestion ── */

static char * make_suggestion(const EDIT * edit) {
        if (!option_get(OPT_AUTOSUGGEST) ||
            !option_get(OPT_AUTOSUGGEST_HISTORY) || edit->len == 0 ||
            edit->pos != edit->len)
                return NULL;
        for (size_t i = history_count; i-- > 0;) {
                size_t len = strlen(history[i]);
                if (len > edit->len &&
                    strncmp(history[i], edit->data, edit->len) == 0)
                        return strdup(history[i] + edit->len);
        }
        return NULL;
}

/* ── completion ── */

typedef struct {
        char * items[CANDIDATE_MAX];
        size_t count;
} CANDIDATES;

static void candidates_free(CANDIDATES * candidates) {
        for (size_t i = 0; i < candidates->count; i++)
                free(candidates->items[i]);
        candidates->count = 0;
}

static void candidate_add(CANDIDATES * candidates, const char * text) {
        if (candidates->count >= CANDIDATE_MAX) return;
        for (size_t i = 0; i < candidates->count; i++) {
                if (strcmp(candidates->items[i], text) == 0) return;
        }
        candidates->items[candidates->count++] = strdup(text);
}

static bool candidate_emit(const char * name, void * arg) {
        CANDIDATES * candidates = arg;
        candidate_add(candidates, name);
        return candidates->count < CANDIDATE_MAX;
}

static int candidate_compare(const void * left, const void * right) {
        return strcmp(*(char * const *)left, *(char * const *)right);
}

static size_t word_start(const EDIT * edit) {
        size_t i = edit->pos;
        while (i > 0 && !word_delimiter(edit->data[i - 1])) i--;
        return i;
}

static bool at_command_position(const EDIT * edit, size_t start) {
        size_t i = start;
        while (i > 0 && (edit->data[i - 1] == ' ' || edit->data[i - 1] == '\t'))
                i--;
        if (i == 0) return true;
        char previous = edit->data[i - 1];
        return previous == ';' || previous == '&' || previous == '|' ||
               previous == '(' || previous == '\n';
}

static char * expand_tilde_path(const char * path) {
        const char * slash;
        char * user;
        const char * home;
        char * result;

        if (path[0] != '~') return strdup(path);
        slash = strchr(path, '/');
        size_t name_len =
            slash == NULL ? strlen(path) - 1 : (size_t)(slash - path - 1);
        if (name_len == 0) {
                home = shellvar_get("HOME");
        } else {
                user                  = strndup(path + 1, name_len);
                struct passwd * entry = user == NULL ? NULL : getpwnam(user);
                free(user);
                home = entry == NULL ? NULL : entry->pw_dir;
        }
        if (home == NULL) return strdup(path);
        const char * rest = slash == NULL ? "" : slash;
        size_t total      = strlen(home) + strlen(rest) + 1;
        result            = malloc(total);
        if (result != NULL) snprintf(result, total, "%s%s", home, rest);
        return result;
}

static bool completion_matches(const char * name, const char * prefix) {
        size_t prefix_len = strlen(prefix);
        if (option_get(OPT_COMPLETE_FUZZY)) {
                size_t matched = 0;
                for (size_t i = 0; name[i] != '\0' && matched < prefix_len; i++) {
                        if (name[i] == prefix[matched]) matched++;
                }
                return matched == prefix_len;
        }
        if (option_get(OPT_COMPLETE_CASE) || selsh_rl_completion_ignore_case())
                return strncasecmp(name, prefix, prefix_len) == 0;
        return strncmp(name, prefix, prefix_len) == 0;
}

static void complete_path(const char * prefix, CANDIDATES * candidates) {
        const char * slash = strrchr(prefix, '/');
        char * dir;
        const char * base;
        char * open_path;

        if (slash != NULL) {
                dir  = strndup(prefix, (size_t)(slash - prefix) + 1);
                base = slash + 1;
        } else {
                dir  = strdup("");
                base = prefix;
        }
        if (dir == NULL) return;
        if (dir[0] == '\0')
                open_path = strdup(".");
        else
                open_path = expand_tilde_path(dir);
        DIR * directory = open_path == NULL ? NULL : opendir(open_path);
        if (directory == NULL) {
                free(open_path);
                free(dir);
                return;
        }
        size_t base_len = strlen(base);
        struct dirent * entry;
        while ((entry = readdir(directory)) != NULL) {
                if (strcmp(entry->d_name, ".") == 0 ||
                    strcmp(entry->d_name, "..") == 0)
                        continue;
                if (!completion_matches(entry->d_name, base)) continue;
                size_t total     = strlen(dir) + strlen(entry->d_name) + 2;
                char * candidate = malloc(total);
                char * full =
                    malloc(strlen(open_path) + strlen(entry->d_name) + 2);
                if (candidate == NULL || full == NULL) {
                        free(candidate);
                        free(full);
                        continue;
                }
                snprintf(candidate, total, "%s%s", dir, entry->d_name);
                snprintf(full,
                         strlen(open_path) + strlen(entry->d_name) + 2,
                         "%s%s",
                         open_path,
                         entry->d_name);
                struct stat st;
                if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
                        strncat(candidate, "/", total - strlen(candidate) - 1);
                candidate_add(candidates, candidate);
                free(full);
                free(candidate);
        }
        closedir(directory);
        free(open_path);
        free(dir);
}

typedef struct {
        const char * prefix;
        bool brace;
        CANDIDATES * candidates;
} VAR_COMPLETE_T;

static bool
var_complete_callback(const char * name, const char * value, void * arg) {
        VAR_COMPLETE_T * ctx = arg;
        size_t len           = strlen(name);

        (void)value;
        if (len == 0 || !completion_matches(name, ctx->prefix))
                return true;
        size_t total     = len + 4;
        char * candidate = malloc(total);
        if (candidate == NULL) return true;
        if (ctx->brace)
                snprintf(candidate, total, "${%s}", name);
        else
                snprintf(candidate, total, "$%s", name);
        candidate_add(ctx->candidates, candidate);
        free(candidate);
        return true;
}

static void complete_variable(const char * prefix, CANDIDATES * candidates) {
        const char * name  = prefix + 1;
        VAR_COMPLETE_T ctx = {
            .prefix = name, .brace = *name == '{', .candidates = candidates};
        if (ctx.brace) ctx.prefix++;
        shellvar_each(var_complete_callback, &ctx);
}

static void replace_word(EDIT * edit,
                         size_t start,
                         const char * replacement,
                         bool add_space) {
        size_t replacement_len = strlen(replacement);
        size_t tail_len        = edit->len - edit->pos;
        size_t new_len =
            start + replacement_len + (add_space ? 1 : 0) + tail_len;

        edit_reserve(edit, new_len);
        char * tail = malloc(tail_len + 1);
        if (tail == NULL) return;
        memcpy(tail, edit->data + edit->pos, tail_len);
        tail[tail_len] = '\0';
        memcpy(edit->data + start, replacement, replacement_len);
        size_t cursor = start + replacement_len;
        if (add_space) edit->data[cursor++] = ' ';
        memcpy(edit->data + cursor, tail, tail_len + 1);
        free(tail);
        edit->len = new_len;
        edit->pos = cursor;
}

#define MENU_MAX 256

static char *menu_items[MENU_MAX];
static size_t menu_count;
static size_t menu_index;
static size_t menu_start;

static void menu_reset(void) {
        for (size_t i = 0; i < menu_count; i++)
                free(menu_items[i]);
        menu_count = 0;
        menu_index = 0;
}

static void complete(EDIT * edit) {
        if (menu_count > 0) {
                replace_word(edit, menu_start, menu_items[menu_index], false);
                menu_index = (menu_index + 1) % menu_count;
                return;
        }
        if (!option_get(OPT_COMPLETE)) return;
        size_t start  = word_start(edit);
        char * prefix = strndup(edit->data + start, edit->pos - start);
        if (prefix == NULL) return;
        CANDIDATES candidates = {0};
        bool spec_handled = false;

        if (prefix[0] == '$') {
                if (option_get(OPT_COMPLETE_VAR))
                        complete_variable(prefix, &candidates);
        } else if (at_command_position(edit, start)) {
                if (option_get(OPT_COMPLETE_COMMAND))
                        selsh_complete_command(
                            prefix, candidate_emit, &candidates);
        } else if (selsh_shopt_get("progcomp") &&
                   selsh_complete_spec(edit->data, edit->pos, candidate_emit,
                                      &candidates)) {
                spec_handled = true;
        } else if (option_get(OPT_COMPLETE_PATH)) {
                complete_path(prefix, &candidates);
        }

        if (candidates.count == 0) {
                if (selsh_rl_bell_style() != 0)
                        putchar('\a');
                fflush(stdout);
        } else if (candidates.count == 1) {
                bool is_dir =
                    candidates.items[0][strlen(candidates.items[0]) - 1] == '/';
                replace_word(edit, start, candidates.items[0],
                             !is_dir
                                 && !(spec_handled && selsh_completion_nospace()));
        } else {
                qsort(candidates.items,
                      candidates.count,
                      sizeof(candidates.items[0]),
                      candidate_compare);
                size_t common = strlen(candidates.items[0]);
                for (size_t i = 1; i < candidates.count && common > 0; i++) {
                        size_t j = 0;
                        while (j < common &&
                               candidates.items[0][j] == candidates.items[i][j])
                                j++;
                        common = j;
                        if (option_get(OPT_COMPLETE_MENU)) {
                                menu_reset();
                                menu_start = start;
                                for (size_t i = 0; i < candidates.count && i < MENU_MAX; i++)
                                        menu_items[menu_count++] = strdup(candidates.items[i]);
                                menu_index = 0;
                        }
                }
                if (common > strlen(prefix)) {
                        char * part = strndup(candidates.items[0], common);
                        replace_word(edit, start, part, false);
                        free(part);
                } else {
                        fputs("\r\n", stdout);
                        for (size_t i = 0; i < candidates.count; i++)
                                printf("%s%s",
                                       candidates.items[i],
                                       i + 1 == candidates.count ? "" : "  ");
                        fputs("\r\n", stdout);
                }
        }
        candidates_free(&candidates);
        free(prefix);
}

/* ── history navigation ── */

static void history_show(EDIT * edit, int index) {
        if (index < 0 || index >= (int)history_count) {
                edit_set(edit, "");
                return;
        }

        edit_set(edit, history[index]);
}

/* ── vim extended mode ── */

typedef struct {
        char pending;
        int count;
        char * yank;
        char * undo;
        bool visual;
        size_t visual_start;
} VI_STATE;

static void vi_state_free(VI_STATE * vi) {
        free(vi->yank);
        free(vi->undo);
        vi->yank = NULL;
        vi->undo = NULL;
}

static void vi_save_undo(EDIT * edit, VI_STATE * vi) {
        free(vi->undo);
        vi->undo = strdup(edit->data);
}

static void vi_restore_undo(EDIT * edit, VI_STATE * vi) {
        if (vi->undo != NULL) {
                edit_set(edit, vi->undo);
                free(vi->undo);
                vi->undo = NULL;
        }
}

static void edit_delete_range(EDIT * edit, size_t start, size_t end) {
        if (start > end) {
                size_t swap = start;
                start       = end;
                end         = swap;
        }
        if (end > edit->len) end = edit->len;
        if (start >= end) {
                edit->pos = start;
                return;
        }
        memmove(edit->data + start, edit->data + end, edit->len - end);
        edit->len -= end - start;
        edit->data[edit->len] = '\0';
        edit->pos             = start;
}

static void
vi_yank_range(EDIT * edit, VI_STATE * vi, size_t start, size_t end) {
        if (start > end) {
                size_t swap = start;
                start       = end;
                end         = swap;
        }
        if (end > edit->len) end = edit->len;
        free(vi->yank);
        vi->yank = strndup(edit->data + start, end - start);
}

static size_t vi_word_forward(const EDIT * edit, size_t pos) {
        while (pos < edit->len && !isspace((unsigned char)edit->data[pos]))
                pos++;
        while (pos < edit->len && isspace((unsigned char)edit->data[pos]))
                pos++;
        return pos;
}

static size_t vi_word_back(const EDIT * edit, size_t pos) {
        while (pos > 0 && isspace((unsigned char)edit->data[pos - 1])) pos--;
        while (pos > 0 && !isspace((unsigned char)edit->data[pos - 1])) pos--;
        return pos;
}

static size_t vi_word_end(const EDIT * edit, size_t pos) {
        if (pos < edit->len) pos++;
        while (pos < edit->len && isspace((unsigned char)edit->data[pos]))
                pos++;
        while (pos < edit->len && !isspace((unsigned char)edit->data[pos]))
                pos++;
        return pos;
}

static size_t
vi_motion_target(const EDIT * edit, size_t pos, char motion, bool * inclusive) {
        *inclusive = false;
        switch (motion) {
        case 'h':
                return pos > 0 ? pos - 1 : 0;
        case 'l':
                return pos < edit->len ? pos + 1 : pos;
        case '0':
                return 0;
        case '$':
                *inclusive = true;
                return edit->len;
        case 'w':
                return vi_word_forward(edit, pos);
        case 'b':
                return vi_word_back(edit, pos);
        case 'e':
                *inclusive = true;
                return vi_word_end(edit, pos);
        default:
                return pos;
        }
}

static void vi_move(EDIT * edit, char motion, int count) {
        for (int i = 0; i < count; i++) {
                bool inclusive;
                size_t target =
                    vi_motion_target(edit, edit->pos, motion, &inclusive);
                edit->pos = inclusive && target > 0 ? target - 1 : target;
                if (edit->pos > edit->len) edit->pos = edit->len;
        }
}

static void vi_paste(EDIT * edit, VI_STATE * vi, bool after) {
        if (vi->yank == NULL) return;
        vi_save_undo(edit, vi);
        size_t at  = edit->pos + (after && edit->pos < edit->len ? 1 : 0);
        size_t len = strlen(vi->yank);
        edit_reserve(edit, edit->len + len);
        memmove(edit->data + at + len, edit->data + at, edit->len - at);
        memcpy(edit->data + at, vi->yank, len);
        edit->len += len;
        edit->data[edit->len] = '\0';
        edit->pos             = at + len - 1;
}

static bool vi_command_key(EDIT * edit,
                           VI_STATE * vi,
                           int ch,
                           bool * insert,
                           int * history_index) {
        int count = vi->count > 0 ? vi->count : 1;

        if (ch >= '1' && ch <= '9') {
                vi->count = vi->count * 10 + (ch - '0');
                return true;
        }
        if (ch == '0' && vi->count > 0) {
                vi->count *= 10;
                return true;
        }
        if (ch == 27) {
                vi->pending = 0;
                vi->count   = 0;
                vi->visual  = false;
                return true;
        }

        if (vi->visual) {
                if (ch == 'd' || ch == 'y' || ch == 'c') {
                        size_t start = vi->visual_start < edit->pos
                                           ? vi->visual_start
                                           : edit->pos;
                        size_t end   = vi->visual_start < edit->pos
                                           ? edit->pos
                                           : vi->visual_start;
                        end++;
                        vi_save_undo(edit, vi);
                        vi_yank_range(edit, vi, start, end);
                        if (ch == 'y') {
                                edit->pos = start;
                        } else {
                                edit_delete_range(edit, start, end);
                                if (ch == 'c') *insert = true;
                        }
                        vi->visual = false;
                        vi->count  = 0;
                        return true;
                }
                if (ch == 'v') {
                        vi->visual = false;
                        return true;
                }
                if (ch == 'h' || ch == 'l' || ch == '0' || ch == '$' ||
                    ch == 'w' || ch == 'b' || ch == 'e')
                        vi_move(edit, (char)ch, count);
                vi->count = 0;
                return true;
        }

        if (vi->pending == 'r') {
                vi->pending = 0;
                vi_save_undo(edit, vi);
                for (int i = 0; i < count && edit->pos + (size_t)i < edit->len;
                     i++)
                        edit->data[edit->pos + (size_t)i] = (char)ch;
                vi->count = 0;
                return true;
        }
        if (vi->pending == 'd' || vi->pending == 'c' || vi->pending == 'y') {
                char op     = vi->pending;
                vi->pending = 0;
                if (ch == op) {
                        vi_save_undo(edit, vi);
                        vi_yank_range(edit, vi, 0, edit->len);
                        if (op == 'y') {
                                edit->pos = 0;
                        } else {
                                edit->len = edit->pos = 0;
                                edit->data[0]         = '\0';
                                if (op == 'c') *insert = true;
                        }
                } else {
                        size_t target  = edit->pos;
                        bool inclusive = false;
                        for (int i = 0; i < count; i++)
                                target = vi_motion_target(
                                    edit, target, (char)ch, &inclusive);
                        size_t start = edit->pos < target ? edit->pos : target;
                        size_t end   = edit->pos < target ? target : edit->pos;
                        if (inclusive) end++;
                        vi_save_undo(edit, vi);
                        vi_yank_range(edit, vi, start, end);
                        if (op == 'y') {
                                edit->pos = start;
                        } else {
                                edit_delete_range(edit, start, end);
                                if (op == 'c') *insert = true;
                        }
                }
                vi->count = 0;
                return true;
        }

        switch (ch) {
        case 'v':
                vi->visual       = true;
                vi->visual_start = edit->pos;
                break;
        case 'o': {
                size_t line_end = edit->pos;
                while (line_end < edit->len && edit->data[line_end] != '\n')
                        line_end++;
                edit->pos = line_end;
                edit_insert(edit, '\n');
                *insert = true;
                break;
        }
        case 'O': {
                size_t line_start = edit->pos;
                while (line_start > 0 && edit->data[line_start - 1] != '\n')
                        line_start--;
                edit->pos = line_start;
                edit_insert(edit, '\n');
                *insert = true;
                break;
        }
        case 'u':
                vi_restore_undo(edit, vi);
                break;
        case 'p':
                vi_paste(edit, vi, true);
                break;
        case 'P':
                vi_paste(edit, vi, false);
                break;
        case 'd':
        case 'c':
        case 'y':
                vi->pending = (char)ch;
                break;
        case 'x':
                vi_save_undo(edit, vi);
                vi_yank_range(edit, vi, edit->pos, edit->pos + (size_t)count);
                edit_delete_range(edit, edit->pos, edit->pos + (size_t)count);
                break;
        case 'X': {
                size_t start =
                    edit->pos > (size_t)count ? edit->pos - (size_t)count : 0;
                vi_save_undo(edit, vi);
                vi_yank_range(edit, vi, start, edit->pos);
                edit_delete_range(edit, start, edit->pos);
                break;
        }
        case 'D':
                vi_save_undo(edit, vi);
                vi_yank_range(edit, vi, edit->pos, edit->len);
                edit_delete_range(edit, edit->pos, edit->len);
                break;
        case 'C':
                vi_save_undo(edit, vi);
                vi_yank_range(edit, vi, edit->pos, edit->len);
                edit_delete_range(edit, edit->pos, edit->len);
                *insert = true;
                break;
        case 's':
                vi_save_undo(edit, vi);
                vi_yank_range(edit, vi, edit->pos, edit->pos + (size_t)count);
                edit_delete_range(edit, edit->pos, edit->pos + (size_t)count);
                *insert = true;
                break;
        case 'S':
                vi_save_undo(edit, vi);
                vi_yank_range(edit, vi, 0, edit->len);
                edit->len = edit->pos = 0;
                edit->data[0]         = '\0';
                *insert               = true;
                break;
        case 'r':
                vi->pending = 'r';
                break;
        case '~':
                vi_save_undo(edit, vi);
                for (int i = 0; i < count && edit->pos + (size_t)i < edit->len;
                     i++) {
                        char * c = &edit->data[edit->pos + (size_t)i];
                        *c       = islower((unsigned char)*c)
                                       ? (char)toupper((unsigned char)*c)
                                       : (char)tolower((unsigned char)*c);
                }
                break;
        case 'h':
        case 'l':
        case '0':
        case '$':
        case 'w':
        case 'b':
        case 'e':
                vi_move(edit, (char)ch, count);
                break;
        case 'i':
                *insert = true;
                break;
        case 'a':
                if (edit->pos < edit->len) edit->pos++;
                *insert = true;
                break;
        case 'I':
                edit->pos = 0;
                *insert   = true;
                break;
        case 'A':
                edit->pos = edit->len;
                *insert   = true;
                break;
        case 'k':
                for (int i = 0; i < count && *history_index > 0; i++)
                        (*history_index)--;
                history_show(edit, *history_index);
                break;
        case 'j':
                for (int i = 0;
                     i < count && *history_index < (int)history_count;
                     i++)
                        (*history_index)++;
                history_show(edit, *history_index);
                break;
        default:
                break;
        }
        vi->count = 0;
        return true;
}

/* ── history expansion ── */

typedef struct {
        char *data;
        size_t len;
        size_t cap;
} LBUF;

static void lbuf_init(LBUF *buffer) {
        buffer->cap = 64;
        buffer->len = 0;
        buffer->data = malloc(buffer->cap);
        if (buffer->data == NULL) abort();
        buffer->data[0] = '\0';
}

static void lbuf_reserve(LBUF *buffer, size_t extra) {
        size_t needed = buffer->len + extra + 1;
        if (needed <= buffer->cap) return;
        while (buffer->cap < needed) buffer->cap *= 2;
        buffer->data = realloc(buffer->data, buffer->cap);
        if (buffer->data == NULL) abort();
}

static void lbuf_append_n(LBUF *buffer, const char *text, size_t len) {
        lbuf_reserve(buffer, len);
        memcpy(buffer->data + buffer->len, text, len);
        buffer->len += len;
        buffer->data[buffer->len] = '\0';
}

static void lbuf_append(LBUF *buffer, const char *text) { lbuf_append_n(buffer, text, strlen(text)); }
static void lbuf_putc(LBUF *buffer, char ch) { lbuf_append_n(buffer, &ch, 1); }

static char *lbuf_steal(LBUF *buffer) {
        char *result = buffer->data;
        buffer->data = NULL;
        buffer->len = buffer->cap = 0;
        return result;
}

typedef struct {
        char **items;
        size_t len;
        size_t cap;
} LWORDS;

static void lwords_push(LWORDS *words, char *item) {
        if (words->len + 1 >= words->cap) {
                words->cap = words->cap == 0 ? 8 : words->cap * 2;
                words->items = realloc(words->items, words->cap * sizeof(*words->items));
                if (words->items == NULL) abort();
        }
        words->items[words->len++] = item;
        words->items[words->len] = NULL;
}

static void lwords_free(LWORDS *words) {
        for (size_t i = 0; i < words->len; i++) free(words->items[i]);
        free(words->items);
        words->items = NULL;
        words->len = words->cap = 0;
}


static const char *history_last(void) {
        history_load();
        return history_count == 0 ? NULL : history[history_count - 1];
}

static LWORDS history_words(const char *line) {
        LWORDS words = {0};
        if (line == NULL)
                return words;
        const char *p = line;
        while (*p != '\0') {
                while (*p == ' ' || *p == '\t')
                        p++;
                if (*p == '\0')
                        break;
                const char *start = p;
                while (*p != '\0' && *p != ' ' && *p != '\t')
                        p++;
                char *word = strndup(start, (size_t)(p - start));
                if (word != NULL)
                        lwords_push(&words, word);
        }
        return words;
}

static const char *history_find_prefix(const char *prefix, size_t len) {
        history_load();
        for (size_t i = history_count; i-- > 0;) {
                if (strncmp(history[i], prefix, len) == 0)
                        return history[i];
        }
        return NULL;
}

static const char *history_find_substring(const char *needle) {
        history_load();
        for (size_t i = history_count; i-- > 0;) {
                if (strstr(history[i], needle) != NULL)
                        return history[i];
        }
        return NULL;
}

static char *history_modifiers(const char *entry, const char *mods) {
        char *result = strdup(entry);

        while (*mods == ':') {
                mods++;
                if (*mods == 's' && mods[1] != '\0') {
                        char delimiter = mods[1];
                        const char *old_start = mods + 2;
                        const char *old_end = strchr(old_start, delimiter);
                        if (old_end == NULL)
                                break;
                        const char *new_start = old_end + 1;
                        const char *new_end = strchr(new_start, delimiter);
                        if (new_end == NULL)
                                break;
                        char *old = strndup(old_start, (size_t)(old_end - old_start));
                        char *replacement = strndup(new_start, (size_t)(new_end - new_start));
                        char *found = old == NULL ? NULL : strstr(result, old);
                        if (found != NULL && replacement != NULL) {
                                LBUF next;
                                lbuf_init(&next);
                                lbuf_append_n(&next, result, (size_t)(found - result));
                                lbuf_append(&next, replacement);
                                lbuf_append(&next, found + strlen(old));
                                free(result);
                                result = lbuf_steal(&next);
                        }
                        free(old);
                        free(replacement);
                        mods = new_end + 1;
                } else if (*mods == 'h' || *mods == 't' || *mods == 'r' || *mods == 'e') {
                        char modifier = *mods++;
                        char *slash = strrchr(result, '/');
                        if (modifier == 'h') {
                                if (slash != NULL) *slash = '\0';
                        } else if (modifier == 't') {
                                if (slash != NULL) {
                                        char *base = strdup(slash + 1);
                                        free(result);
                                        result = base;
                                }
                        } else {
                                char *dot = strrchr(slash == NULL ? result : slash + 1, '.');
                                if (dot != NULL) {
                                        if (modifier == 'r') *dot = '\0';
                                        else { char *base = strdup(dot + 1); free(result); result = base; }
                                }
                        }
                } else if (*mods == 'p' || *mods == 'q' || *mods == 'x') {
                        mods++;
                } else {
                        break;
                }
        }
        return result;
}

/* Returns a malloc'ed expanded line, or NULL on "event not found". */
static char *history_expand_text(const char *line) {
        LBUF out;
        bool single_quote = false;

        history_load();
        if (line[0] == '^') {
                const char *second = strchr(line + 1, '^');
                if (second != NULL) {
                        const char *third = strchr(second + 1, '^');
                        const char *last = history_last();
                        if (last != NULL) {
                                char *old = strndup(line + 1, (size_t)(second - line - 1));
                                const char *new_end = third == NULL ? second + strlen(second) : third;
                                char *replacement = strndup(second + 1, (size_t)(new_end - second - 1));
                                const char *found = old == NULL ? NULL : strstr(last, old);
                                if (found != NULL && replacement != NULL) {
                                        LBUF result;
                                        lbuf_init(&result);
                                        lbuf_append_n(&result, last, (size_t)(found - last));
                                        lbuf_append(&result, replacement);
                                        lbuf_append(&result, found + strlen(old));
                                        if (third != NULL && third[1] != '\0') {
                                                lbuf_putc(&result, ' ');
                                                lbuf_append(&result, third + 1);
                                        }
                                        free(old);
                                        free(replacement);
                                        return lbuf_steal(&result);
                                }
                                free(old);
                                free(replacement);
                        }
                }
        }
        lbuf_init(&out);
        for (const char *p = line; *p != '\0';) {
                if (*p == '\\' && p[1] != '\0') {
                        if (p[1] == '!' || p[1] == '\\') { lbuf_putc(&out, p[1]); p += 2; continue; }
                        lbuf_putc(&out, *p++);
                        continue;
                }
                if (*p == '\'') { single_quote = !single_quote; lbuf_putc(&out, *p++); continue; }
                if (*p != '!' || single_quote) { lbuf_putc(&out, *p++); continue; }
                p++;
                if (*p == '\0') { lbuf_putc(&out, '!'); break; }
                if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '=') { lbuf_putc(&out, '!'); continue; }

                const char *entry = NULL;
                char *temporary = NULL;
                char designator = *p;
                if (designator == '!') { entry = history_last(); p++; }
                else if (designator == '$' || designator == '*' || designator == '^') {
                        LWORDS words = history_words(history_last());
                        if (designator == '$' && words.len > 0) temporary = strdup(words.items[words.len - 1]);
                        else if (designator == '$') temporary = strdup("");
                        else {
                                LBUF joined; lbuf_init(&joined);
                                for (size_t i = 1; i < words.len; i++) {
                                        if (i > 1) lbuf_putc(&joined, ' ');
                                        lbuf_append(&joined, words.items[i]);
                                }
                                temporary = lbuf_steal(&joined);
                        }
                        lwords_free(&words);
                        entry = temporary; p++;
                } else if (designator == '-' && p[1] >= '0' && p[1] <= '9') {
                        char *end = NULL; long back = strtol(p + 1, &end, 10); p = end;
                        long index = (long)history_count - back;
                        if (index >= 0 && index < (long)history_count) entry = history[index];
                } else if (designator >= '0' && designator <= '9') {
                        char *end = NULL; long number = strtol(p, &end, 10); p = end;
                        if (number >= 1 && number <= (long)history_count) entry = history[number - 1];
                } else if (designator == '?') {
                        const char *end = strchr(p + 1, '?');
                        if (end != NULL) {
                                char *needle = strndup(p + 1, (size_t)(end - p - 1));
                                entry = history_find_substring(needle);
                                free(needle); p = end + 1;
                        } else p++;
                } else {
                        const char *start = p;
                        while (*p != '\0' && (*p == '_' || (*p >= 'a' && *p <= 'z')
                                              || (*p >= 'A' && *p <= 'Z')
                                              || (*p >= '0' && *p <= '9') || *p == '.'))
                                p++;
                        if (p > start) entry = history_find_prefix(start, (size_t)(p - start));
                }
                if (entry == NULL) { free(temporary); free(out.data); return NULL; }
                char *modified = *p == ':' ? history_modifiers(entry, p) : strdup(entry);
                if (*p == ':') {
                        while (*p == ':' && p[1] != '\0') {
                                char kind = p[1];
                                if (kind == 's' && p[2] != '\0') {
                                        char delimiter = p[2];
                                        const char *q = p + 3; int seen = 0;
                                        while (*q != '\0') { if (*q == delimiter && ++seen == 2) { q++; break; } q++; }
                                        p = q;
                                } else p += 2;
                        }
                }
                lbuf_append(&out, modified);
                free(modified); free(temporary);
        }
        return lbuf_steal(&out);
}

/* ── main readline loop ── */

static char * fallback_readline(const char * prompt) {
        fputs(prompt, stdout);
        fflush(stdout);
        char * line = NULL;
        size_t cap  = 0;
        ssize_t len = getline(&line, &cap, stdin);
        if (len == -1) {
                free(line);
                return NULL;
        }
        if (len > 0 && line[len - 1] == '\n') line[len - 1] = '\0';
        return line;
}

static const char * history_search(const char * query, size_t * index) {
        history_load();
        if (query[0] == '\0') return NULL;
        for (size_t i = *index; i-- > 0;) {
                if (strstr(history[i], query) != NULL) {
                        *index = i;
                        return history[i];
                }
        }
        return NULL;
}

static char * selsh_readline_impl(const char * prompt, const char * initial) {
        if (!isatty(STDIN_FILENO) || !option_get(OPT_LINEEDIT))
                return fallback_readline(prompt);

        history_load();
        TERM_STATE terminal = {0};
        if (!raw_enter(&terminal)) return fallback_readline(prompt);

        EDIT edit;
        edit_init(&edit);
        if (initial != NULL)
                edit_set(&edit, initial);
        int history_index = (int)history_count;
        bool vi_insert    = true;
        bool first_render = true;
        last_cursor_up    = 0;
        char vi_pending   = 0;
        VI_STATE vi_state = {0};
        bool search_active = false;
        char search_query[256];
        size_t search_len = 0;
        size_t search_index = 0;
        char * search_saved = NULL;

        for (;;) {
                if (search_active) {
                        fputs("\r\x1b[K", stdout);
                        printf("(reverse-i-search)`%s': %s", search_query, edit.data);
                        fflush(stdout);
                } else {
                char * suggestion      = make_suggestion(&edit);
                const char * mode_text = NULL;
                if (selsh_option_vi_mode() || option_get(OPT_VIM)) {
                        if (vi_state.visual)
                                mode_text = "-- VISUAL --";
                        else if (vi_insert)
                                mode_text = "-- INSERT --";
                }
                render(prompt,
                       &edit,
                       suggestion,
                       vi_state.visual,
                       vi_state.visual_start,
                       first_render,
                       mode_text);
                first_render = false;
                free(suggestion);
                }

                int ch = read_byte();
                if (search_active) {
                        if (ch == 18) {
                                if (search_index > 0) search_index--;
                                const char *match = history_search(search_query, &search_index);
                                if (match != NULL) edit_set(&edit, match);
                                continue;
                        }
                        if (ch == 7 || ch == 27) {
                                if (search_saved != NULL) edit_set(&edit, search_saved);
                                free(search_saved);
                                search_saved = NULL;
                                search_active = false;
                                continue;
                        }
                        if (ch == 127 || ch == 8) {
                                if (search_len > 0) search_query[--search_len] = '\0';
                                search_index = history_count;
                                const char *match = history_search(search_query, &search_index);
                                if (match != NULL) edit_set(&edit, match);
                                else if (search_len == 0 && search_saved != NULL) edit_set(&edit, search_saved);
                                continue;
                        }
                        if (ch == '\r' || ch == '\n') {
                                search_active = false;
                                free(search_saved);
                                search_saved = NULL;
                                /* fall through and accept the line */
                        } else if (ch >= 32 && ch < 127) {
                                if (search_len + 1 < sizeof(search_query)) {
                                        search_query[search_len++] = (char)ch;
                                        search_query[search_len] = '\0';
                                }
                                search_index = history_count;
                                const char *match = history_search(search_query, &search_index);
                                if (match != NULL) edit_set(&edit, match);
                                continue;
                        } else {
                                continue;
                        }
                }
                if (ch == 18 && option_get(OPT_HISTSEARCH)) {
                        history_load();
                        if (history_count > 0) {
                                search_active = true;
                                search_saved = strdup(edit.data);
                                search_query[0] = '\0';
                                search_len = 0;
                                search_index = history_count;
                        }
                        continue;
                }
                if (menu_count > 0 && ch != 9)
                        menu_reset();
                if (ch == -1) {
                        raw_leave(&terminal);
                        vi_state_free(&vi_state);
                        edit_free(&edit);
                        return NULL;
                }
                if (ch == '\r' || ch == '\n') {
                        edit.pos = edit.len;
                        char * line = strdup(edit.data);
                        if (selsh_is_interactive() && selsh_shopt_get("histexpand")) {
                                char * expanded = history_expand_text(line);
                                if (expanded == NULL) {
                                        fflush(stdout);
                                        raw_leave(&terminal);
                                        vi_state_free(&vi_state);
                                        edit_free(&edit);
                                        free(line);
                                        return strdup("");
                                }
                                free(line);
                                line = expanded;
                                edit_set(&edit, line);
                                edit.pos = edit.len;
                        }
                        render(prompt, &edit, NULL, false, 0, false, NULL);
                        putchar('\n');
                        fflush(stdout);
                        raw_leave(&terminal);
                        history_add(line);
                        vi_state_free(&vi_state);
                        edit_free(&edit);
                        return line;
                }
                if (ch == 3) { /* Ctrl-C */
                        fputs("^C\r\n", stdout);
                        fflush(stdout);
                        raw_leave(&terminal);
                        vi_state_free(&vi_state);
                        edit_free(&edit);
                        return strdup("");
                }
                if (ch == 4) { /* Ctrl-D */
                        if (edit.len == 0) {
                                raw_leave(&terminal);
                                vi_state_free(&vi_state);
                                edit_free(&edit);
                                return NULL;
                        }
                        edit_delete_at(&edit);
                        continue;
                }
                if ((selsh_option_vi_mode() || option_get(OPT_VIM)) &&
                    !vi_insert) {
                        if (option_get(OPT_VIM)) {
                                vi_command_key(&edit,
                                               &vi_state,
                                               ch,
                                               &vi_insert,
                                               &history_index);
                                continue;
                        }
                        if (ch == 27) {
                                int next = read_byte_timeout(50);
                                if (next == '[') {
                                        int third = read_byte();
                                        if (third == 'A') {
                                                if (history_index > 0)
                                                        history_index--;
                                                history_show(&edit,
                                                             history_index);
                                        } else if (third == 'B') {
                                                if (history_index <
                                                    (int)history_count)
                                                        history_index++;
                                                history_show(&edit,
                                                             history_index);
                                        } else if (third == 'C') {
                                                if (edit.pos < edit.len)
                                                        edit.pos++;
                                        } else if (third == 'D') {
                                                if (edit.pos > 0) edit.pos--;
                                        } else if (third == 'H')
                                                edit.pos = 0;
                                        else if (third == 'F')
                                                edit.pos = edit.len;
                                }
                                continue;
                        }
                        if (vi_pending == 'd') {
                                vi_pending = 0;
                                if (ch == 'd') {
                                        edit.len = edit.pos = 0;
                                        edit.data[0]        = '\0';
                                }
                                continue;
                        }
                        if (vi_pending == 'c') {
                                vi_pending = 0;
                                if (ch == 'c') {
                                        edit.len            = edit.pos;
                                        edit.data[edit.len] = '\0';
                                        vi_insert           = true;
                                }
                                continue;
                        }
                        if (vi_pending == 'r') {
                                vi_pending = 0;
                                if (edit.pos < edit.len)
                                        edit.data[edit.pos] = (char)ch;
                                continue;
                        }
                        switch (ch) {
                        case 'i':
                                vi_insert = true;
                                break;
                        case 'a':
                                if (edit.pos < edit.len) edit.pos++;
                                vi_insert = true;
                                break;
                        case 'I':
                                edit.pos  = 0;
                                vi_insert = true;
                                break;
                        case 'A':
                                edit.pos  = edit.len;
                                vi_insert = true;
                                break;
                        case 'h':
                        case 127:
                        case 8:
                                if (edit.pos > 0) edit.pos--;
                                break;
                        case 'l':
                                if (edit.pos < edit.len) edit.pos++;
                                break;
                        case '0':
                                edit.pos = 0;
                                break;
                        case '$':
                                edit.pos = edit.len;
                                break;
                        case 'x':
                                edit_delete_at(&edit);
                                break;
                        case 'X':
                                edit_delete_before(&edit);
                                break;
                        case 'k':
                                if (history_index > 0) history_index--;
                                history_show(&edit, history_index);
                                break;
                        case 'j':
                                if (history_index < (int)history_count)
                                        history_index++;
                                history_show(&edit, history_index);
                                break;
                        case 'w':
                                while (edit.pos < edit.len &&
                                       !isspace(
                                           (unsigned char)edit.data[edit.pos]))
                                        edit.pos++;
                                while (
                                    edit.pos < edit.len &&
                                    isspace((unsigned char)edit.data[edit.pos]))
                                        edit.pos++;
                                break;
                        case 'b':
                                while (
                                    edit.pos > 0 &&
                                    isspace(
                                        (unsigned char)edit.data[edit.pos - 1]))
                                        edit.pos--;
                                while (
                                    edit.pos > 0 &&
                                    !isspace(
                                        (unsigned char)edit.data[edit.pos - 1]))
                                        edit.pos--;
                                break;
                        case 'd':
                                vi_pending = 'd';
                                break;
                        case 'c':
                                vi_pending = 'c';
                                break;
                        case 'r':
                                vi_pending = 'r';
                                break;
                        case 'D':
                                edit.len            = edit.pos;
                                edit.data[edit.len] = '\0';
                                break;
                        case 'C':
                                edit.len            = edit.pos;
                                edit.data[edit.len] = '\0';
                                vi_insert           = true;
                                break;
                        default:
                                break;
                        }
                        continue;
                }
                if (ch == 127 || ch == 8) {
                        edit_delete_before(&edit);
                        continue;
                }
                if (ch == 1) {
                        edit.pos = 0;
                        continue;
                } /* Ctrl-A */
                if (ch == 5) {
                        edit.pos = edit.len;
                        continue;
                } /* Ctrl-E */
                if (ch == 2) {
                        if (edit.pos > 0) edit.pos--;
                        continue;
                } /* Ctrl-B */
                if (ch == 6) {
                        if (edit.pos < edit.len) edit.pos++;
                        continue;
                } /* Ctrl-F */
                if (ch == 11) {
                        edit.len            = edit.pos;
                        edit.data[edit.len] = '\0';
                        continue;
                } /* Ctrl-K */
                if (ch == 21) { /* Ctrl-U */
                        memmove(edit.data,
                                edit.data + edit.pos,
                                edit.len - edit.pos);
                        edit.len -= edit.pos;
                        edit.pos            = 0;
                        edit.data[edit.len] = '\0';
                        continue;
                }
                if (ch == 23) { /* Ctrl-W */
                        while (edit.pos > 0 && edit.data[edit.pos - 1] == ' ')
                                edit_delete_before(&edit);
                        while (edit.pos > 0 && edit.data[edit.pos - 1] != ' ')
                                edit_delete_before(&edit);
                        continue;
                }
                if (ch == 12) { /* Ctrl-L */
                        fputs("\x1b[2J\x1b[H", stdout);
                        continue;
                }
                if (ch == 9) { /* Tab */
                        complete(&edit);
                        continue;
                }
                if (ch == 27) { /* escape sequence or vi mode switch */
                        int next = read_byte_timeout(50);
                        if (next == -1) {
                                if (selsh_option_vi_mode() ||
                                    option_get(OPT_VIM)) {
                                        vi_insert = false;
                                        if (edit.pos > 0) edit.pos--;
                                }
                                continue;
                        }
                        if (next == '[') {
                                int third = read_byte();
                                if (third == 'A') { /* up */
                                        if (history_index > 0) history_index--;
                                        history_show(&edit, history_index);
                                } else if (third == 'B') { /* down */
                                        if (history_index < (int)history_count)
                                                history_index++;
                                        history_show(&edit, history_index);
                                } else if (third == 'C') { /* right */
                                        if (edit.pos < edit.len) {
                                                edit.pos++;
                                        } else {
                                                char * suggestion =
                                                    make_suggestion(&edit);
                                                if (suggestion != NULL) {
                                                        edit_insert_text(
                                                            &edit, suggestion);
                                                        free(suggestion);
                                                }
                                        }
                                } else if (third == 'D') { /* left */
                                        if (edit.pos > 0) edit.pos--;
                                } else if (third == 'H') {
                                        edit.pos = 0;
                                } else if (third == 'F') {
                                        edit.pos = edit.len;
                                } else if (third >= '0' && third <= '9') {
                                        int fourth = read_byte();
                                        if (fourth == '~') {
                                                if (third == '3')
                                                        edit_delete_at(&edit);
                                                else if (third == '1' ||
                                                         third == '7')
                                                        edit.pos = 0;
                                                else if (third == '4' ||
                                                         third == '8')
                                                        edit.pos = edit.len;
                                        }
                                }
                        }
                        continue;
                }
                if (ch < 32 || ch == 127) {
                        const char * bound = selsh_binding_lookup(ch);
                        if (bound != NULL) {
                                raw_leave(&terminal);
                                (void)selsh_run_string(bound);
                                if (!raw_enter(&terminal)) {
                                        edit_free(&edit);
                                        return NULL;
                                }
                        }
                        continue;
                }
                if (ch >= 32 && ch < 127) {
                        edit_insert(&edit, (char)ch);
                        history_index = (int)history_count;
                }
        }
}

char * nullable selsh_readline(const char * nonnull prompt) {
        return selsh_readline_impl(prompt, NULL);
}

char * nullable selsh_readline_initial(const char * nonnull prompt,
                                      const char * nonnull initial) {
        return selsh_readline_impl(prompt, initial);
}
