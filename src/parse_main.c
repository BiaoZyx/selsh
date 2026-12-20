/* vim: set ft=c ts=8 sw=8 sts=8 et: */
#include "parse_main.h"
#include "alias.h"
#include "selshgeneral.h"
#include "parse_word.h"
#include <string.h>

static void heredoc_consume(INPUT * in, STAREA_T * st);

static bool syntax_error;
static bool list_newline_pending;
static bool newline_continues;
bool parse_error_pending(void) {
        return syntax_error;
}
void parse_error_clear(void) {
        syntax_error = false;
}
static void syntax_fail(void) {
        syntax_error = true;
}

/* ── ctx ring ── */

enum { CM = 5 };
#define CC(ctx, h) ((ctx)[(h) % CM])
#define CN(ctx, h) ((ctx)[((h) + 1) % CM])
#define ADV(h) ((h)++)

/* ── fwd decls ── */

static COMMAND_T * nullable parse_inputunit(INPUT * nonnull,
                                            TOKEN_T * nonnull,
                                            size_t * nonnull,
                                            STAREA_T * nonnull);
static COMMAND_T * nullable parse_compound_list(INPUT * nonnull,
                                                TOKEN_T * nonnull,
                                                size_t * nonnull,
                                                STAREA_T * nonnull);
static COMMAND_T * nullable parse_list1(INPUT * nonnull,
                                        TOKEN_T * nonnull,
                                        size_t * nonnull,
                                        STAREA_T * nonnull);
static COMMAND_T * nullable parse_pipeline_command(INPUT * nonnull,
                                                   TOKEN_T * nonnull,
                                                   size_t * nonnull,
                                                   STAREA_T * nonnull);
static COMMAND_T * nullable parse_pipeline(INPUT * nonnull,
                                           TOKEN_T * nonnull,
                                           size_t * nonnull,
                                           STAREA_T * nonnull);
static COMMAND_T * nullable parse_command(INPUT * nonnull,
                                          TOKEN_T * nonnull,
                                          size_t * nonnull,
                                          STAREA_T * nonnull);
static COMMAND_T * nullable parse_simple_command(INPUT * nonnull,
                                                 TOKEN_T * nonnull,
                                                 size_t * nonnull,
                                                 STAREA_T * nonnull);
static COMMAND_T * nullable parse_shell_command(INPUT * nonnull,
                                                TOKEN_T * nonnull,
                                                size_t * nonnull,
                                                STAREA_T * nonnull);
static COMMAND_T * nullable parse_for(INPUT * nonnull,
                                      TOKEN_T * nonnull,
                                      size_t * nonnull,
                                      STAREA_T * nonnull);
static COMMAND_T * nullable parse_while(INPUT * nonnull,
                                        TOKEN_T * nonnull,
                                        size_t * nonnull,
                                        STAREA_T * nonnull);
static COMMAND_T * nullable parse_until(INPUT * nonnull,
                                        TOKEN_T * nonnull,
                                        size_t * nonnull,
                                        STAREA_T * nonnull);
static COMMAND_T * nullable parse_if(INPUT * nonnull,
                                     TOKEN_T * nonnull,
                                     size_t * nonnull,
                                     STAREA_T * nonnull);
static COMMAND_T * nullable parse_case(INPUT * nonnull,
                                       TOKEN_T * nonnull,
                                       size_t * nonnull,
                                       STAREA_T * nonnull);
static COMMAND_T * nullable parse_select(INPUT * nonnull,
                                         TOKEN_T * nonnull,
                                         size_t * nonnull,
                                         STAREA_T * nonnull);
static COMMAND_T * nullable parse_subshell(INPUT * nonnull,
                                           TOKEN_T * nonnull,
                                           size_t * nonnull,
                                           STAREA_T * nonnull);
static COMMAND_T * nullable parse_group(INPUT * nonnull,
                                        TOKEN_T * nonnull,
                                        size_t * nonnull,
                                        STAREA_T * nonnull);
static COMMAND_T * nullable parse_coproc(INPUT * nonnull,
                                         TOKEN_T * nonnull,
                                         size_t * nonnull,
                                         STAREA_T * nonnull);
static COMMAND_T * nullable parse_function_def(INPUT * nonnull,
                                               TOKEN_T * nonnull,
                                               size_t * nonnull,
                                               STAREA_T * nonnull,
                                               bool kw);
static COMMAND_T * nullable parse_cond(INPUT * nonnull,
                                       TOKEN_T * nonnull,
                                       size_t * nonnull,
                                       STAREA_T * nonnull);
static COMMAND_T * nullable parse_arith(INPUT * nonnull,
                                        TOKEN_T * nonnull,
                                        size_t * nonnull,
                                        STAREA_T * nonnull);

/* ── keyword table ── */

static TOK_TYPE kwd(const char * nonnull s, size_t n) {
        switch (n) {
        case 1:
                return s[0] == '!' ? TOK_BANG : TOK_WORD;
        case 2:
                if (s[0] == '[' && s[1] == '[') return TOK_COND_START;
                if (s[0] == ']' && s[1] == ']') return TOK_COND_END;
                if (s[0] == 'i' && s[1] == 'f') return TOK_IF;
                if (s[0] == 'i' && s[1] == 'n') return TOK_IN;
                if (s[0] == 'f' && s[1] == 'i') return TOK_FI;
                if (s[0] == 'd' && s[1] == 'o') return TOK_DO;
                return TOK_WORD;
        case 3:
                return memcmp(s, "for", 3) == 0 ? TOK_FOR : TOK_WORD;
        case 4:
                switch (s[0]) {
                case 't':
                        if (memcmp(s, "then", 4) == 0) return TOK_THEN;
                        if (memcmp(s, "time", 4) == 0) return TOK_TIME;
                        break;
                case 'e':
                        if (memcmp(s, "else", 4) == 0) return TOK_ELSE;
                        if (memcmp(s, "elif", 4) == 0) return TOK_ELIF;
                        if (memcmp(s, "esac", 4) == 0) return TOK_ESAC;
                        break;
                case 'c':
                        if (memcmp(s, "case", 4) == 0) return TOK_CASE;
                        break;
                case 'd':
                        if (memcmp(s, "done", 4) == 0) return TOK_DONE;
                        break;
                }
                return TOK_WORD;
        case 5:
                if (memcmp(s, "while", 5) == 0) return TOK_WHILE;
                if (memcmp(s, "until", 5) == 0) return TOK_UNTIL;
                return TOK_WORD;
        case 6:
                if (memcmp(s, "select", 6) == 0) return TOK_SELECT;
                if (memcmp(s, "coproc", 6) == 0) return TOK_COPROC;
                return TOK_WORD;
        case 8:
                return memcmp(s, "function", 8) == 0 ? TOK_FUNCTION : TOK_WORD;
        default:
                return TOK_WORD;
        }
}

/* ── lex ── */

static bool is_ws(char c) {
        return c == ' ' || c == '\t';
}

/* Raw word scanning. Keep quotes/escapes in the slice; parse_word() decodes
 * them. */
static void scan_paren_group_raw(INPUT * nonnull in) {
        int depth      = 1;
        int case_depth = 0;
        int quote      = 0;

        in->cursor++; /* ( */
        while (in->cursor < in->end && depth > 0) {
                char c = *in->cursor;

                if (quote == '\'') {
                        if (c == '\'') quote = 0;
                        in->cursor++;
                        continue;
                }
                if (quote == '"') {
                        if (c == '"') {
                                quote = 0;
                                in->cursor++;
                                continue;
                        }
                        if (c == '\\' && in->cursor + 1 < in->end) {
                                in->cursor += 2;
                                continue;
                        }
                } else if (c == '\\' && in->cursor + 1 < in->end) {
                        in->cursor += 2;
                        continue;
                }
                if (c == '\'' && quote == 0) {
                        quote = '\'';
                } else if (c == '"' && quote == 0) {
                        quote = '"';
                } else if (isalnum((unsigned char)c) || c == '_') {
                        const char * word = in->cursor;
                        while (in->cursor < in->end &&
                               (isalnum((unsigned char)*in->cursor) ||
                                *in->cursor == '_'))
                                in->cursor++;
                        size_t len    = (size_t)(in->cursor - word);
                        bool at_start = word == in->source || word[-1] != '$';
                        if (at_start && len == 4 &&
                            memcmp(word, "case", 4) == 0)
                                case_depth++;
                        else if (at_start && case_depth > 0 && len == 4 &&
                                 memcmp(word, "esac", 4) == 0)
                                case_depth--;
                        continue;
                } else if (c == '(') {
                        if (case_depth == 0) depth++;
                } else if (c == ')') {
                        if (case_depth == 0) {
                                depth--;
                                if (depth == 0) {
                                        in->cursor++;
                                        break;
                                }
                        }
                }
                in->cursor++;
        }
}

static void scan_dollar_paren_raw(INPUT * nonnull in) {
        in->cursor++; /* $ */
        scan_paren_group_raw(in);
}

static void scan_dollar_brace_raw(INPUT * nonnull in) {
        int depth = 1;
        int quote = 0;

        in->cursor += 2; /* ${ */
        while (in->cursor < in->end && depth > 0) {
                char c = *in->cursor;

                if (quote == '\'') {
                        if (c == '\'') quote = 0;
                        in->cursor++;
                        continue;
                }
                if (quote == '"') {
                        if (c == '"') {
                                quote = 0;
                                in->cursor++;
                                continue;
                        }
                } else if (c == '\\' && in->cursor + 1 < in->end) {
                        in->cursor += 2;
                        continue;
                }
                if (c == '\'' && quote == 0)
                        quote = '\'';
                else if (c == '"' && quote == 0)
                        quote = '"';
                else if (quote == 0 && c == '{')
                        depth++;
                else if (quote == 0 && c == '}')
                        depth--;
                in->cursor++;
        }
}

static void scan_backtick_raw(INPUT * nonnull in) {
        in->cursor++; /* ` */
        while (in->cursor < in->end && *in->cursor != '`') {
                if (*in->cursor == '\\' && in->cursor + 1 < in->end)
                        in->cursor += 2;
                else
                        in->cursor++;
        }
        if (in->cursor < in->end) in->cursor++;
}

static unsigned char word_plain[256];
static bool word_plain_ready;

static void init_word_plain(void) {
        if (word_plain_ready) return;
        memset(word_plain, 1, sizeof(word_plain));
        for (const char * p = " \t\n|&;()<>\\'\"$`"; *p != '\0'; p++)
                word_plain[(unsigned char)*p] = 0;
        word_plain_ready = true;
}

static void scan_word_raw(INPUT * nonnull in) {
        int quote = 0;

        init_word_plain();

        while (in->cursor < in->end) {
                if (quote == 0) {
                        const char * run = in->cursor;
                        while (run < in->end && word_plain[(unsigned char)*run])
                                run++;
                        in->cursor = run;
                        if (in->cursor >= in->end) break;
                }
                char c = *in->cursor;

                if (quote == '\'') {
                        if (c == '\'') quote = 0;
                        in->cursor++;
                        continue;
                }
                if (quote == '"') {
                        if (c == '"') {
                                quote = 0;
                                in->cursor++;
                                continue;
                        }
                        if (c == '\\' && in->cursor + 1 < in->end) {
                                in->cursor += 2;
                                continue;
                        }
                        if (c == '$' && in->cursor + 1 < in->end &&
                            in->cursor[1] == '(') {
                                scan_dollar_paren_raw(in);
                                continue;
                        }
                        if (c == '$' && in->cursor + 1 < in->end &&
                            in->cursor[1] == '{') {
                                scan_dollar_brace_raw(in);
                                continue;
                        }
                        if (c == '`') {
                                scan_backtick_raw(in);
                                continue;
                        }
                } else {
                        if (c == '\\' && in->cursor + 1 < in->end) {
                                in->cursor += 2;
                                continue;
                        }
                        if (c == '(' && selsh_shopt_get("extglob")
                            && in->cursor > in->source
                            && strchr("@?*+!", in->cursor[-1]) != NULL) {
                                scan_paren_group_raw(in);
                                continue;
                        }
                        if ((c == '<' || c == '>') &&
                            in->cursor + 1 < in->end && in->cursor[1] == '(') {
                                in->cursor++; /* < or > */
                                scan_paren_group_raw(in);
                                continue;
                        }
                        if (is_ws(c) || c == '\n' || c == '|' || c == '&' ||
                            c == ';' || c == '(' || c == ')' || c == '<' ||
                            c == '>')
                                break;
                        if (c == '\'') {
                                quote = '\'';
                                in->cursor++;
                                continue;
                        }
                        if (c == '"') {
                                quote = '"';
                                in->cursor++;
                                continue;
                        }
                        if (c == '$' && in->cursor + 1 < in->end &&
                            in->cursor[1] == '\'') {
                                in->cursor += 2;
                                while (in->cursor < in->end &&
                                       *in->cursor != '\'') {
                                        if (*in->cursor == '\\' &&
                                            in->cursor + 1 < in->end)
                                                in->cursor += 2;
                                        else
                                                in->cursor++;
                                }
                                if (in->cursor < in->end) in->cursor++;
                                continue;
                        }
                }
                if (c == '$' && in->cursor + 1 < in->end &&
                    in->cursor[1] == '(' && quote != '\'') {
                        scan_dollar_paren_raw(in);
                        continue;
                }
                if (c == '$' && in->cursor + 1 < in->end &&
                    in->cursor[1] == '{' && quote != '\'') {
                        scan_dollar_brace_raw(in);
                        continue;
                }
                if (c == '`') {
                        scan_backtick_raw(in);
                        continue;
                }
                in->cursor++;
        }
}

static size_t current_line = 1;

static size_t input_line(const INPUT * in) {
        static const char * line_source;
        static const char * line_scan;
        static size_t line_number = 1;

        if (line_source != in->source || line_scan == NULL || line_scan > in->cursor) {
                line_source = in->source;
                line_scan   = in->source;
                line_number = 1;
        }
        while (line_scan < in->cursor) {
                if (*line_scan == '\n') line_number++;
                line_scan++;
        }
        return line_number;
}

TOKEN_T * nonnull lex(INPUT * nonnull in,
                      TOKEN_T * nonnull ctx,
                      uint8_t flags,
                      STAREA_T * nonnull st) {
        (void)st;
        TOKEN_T * tok   = &ctx[0]; /* always write to slot 0; lex1 rotates */
        int alias_depth = 0;

again:
        while (in->cursor < in->end && is_ws(*in->cursor)) in->cursor++;
        if (in->cursor < in->end && *in->cursor == '#') {
                while (in->cursor < in->end && *in->cursor != '\n')
                        in->cursor++;
                goto again;
        }
        if (in->cursor + 1 < in->end && in->cursor[0] == '\\'
            && in->cursor[1] == '\n') {
                in->cursor += 2; /* line continuation between tokens */
                goto again;
        }
        current_line = input_line(in);
        tok->start   = in->cursor;
        tok->end     = NULL;
        if (in->cursor >= in->end) {
                tok->type = TOK_EOF;
                tok->end  = in->cursor;
                return tok;
        }
        char c = *in->cursor;
        if (c == '\n') {
                in->cursor++;
                heredoc_consume(in, st);
                if (flags & CHKNL) goto again;
                tok->type = TOK_NEWLINE;
                tok->end  = tok->start + 1;
                return tok;
        }
        if ((c == '<' || c == '>') && in->cursor + 1 < in->end &&
            in->cursor[1] == '(')
                goto word; /* process substitution, not a redirection */

        switch (c) {
        case ';':
                in->cursor++;
                if (in->cursor < in->end && *in->cursor == ';') {
                        in->cursor++;
                        tok->type = (in->cursor < in->end && *in->cursor == '&')
                                        ? (in->cursor++, TOK_DSEMI_AMP)
                                        : TOK_DSEMI;
                } else if (in->cursor < in->end && *in->cursor == '&') {
                        in->cursor++;
                        tok->type = TOK_SEMI_AMP;
                } else {
                        tok->type = TOK_SEMI;
                }
                break;
        case '&':
                in->cursor++;
                if (in->cursor < in->end && *in->cursor == '&') {
                        in->cursor++;
                        tok->type = TOK_AND_AND;
                } else if (in->cursor < in->end && *in->cursor == '>') {
                        int inst;
                        in->cursor++;
                        inst = REDIR_ERR_OUT;
                        if (in->cursor < in->end && *in->cursor == '>') {
                                in->cursor++;
                                inst = REDIR_APPEND_ERR_OUT;
                        }
                        tok->type                   = TOK_REDIR;
                        tok->data.redir.fd          = -1;
                        tok->data.redir.instruction = inst;
                        tok->end                    = in->cursor;
                        return tok;
                } else {
                        tok->type = TOK_AMP;
                }
                break;
        case '|':
                in->cursor++;
                if (in->cursor < in->end && *in->cursor == '|') {
                        in->cursor++;
                        tok->type = TOK_OR_OR;
                } else if (in->cursor < in->end && *in->cursor == '&') {
                        in->cursor++;
                        tok->type = TOK_BAR_AND;
                } else
                        tok->type = TOK_PIPE;
                break;
        case '(':
                in->cursor++;
                tok->type = (in->cursor < in->end && *in->cursor == '(')
                                ? (in->cursor++, TOK_ARITH_CMD)
                                : TOK_LPAREN;
                break;
        case ')':
                in->cursor++;
                tok->type = TOK_RPAREN;
                break;
        case '<':
        case '>':
                goto redir;
        default:
                goto word;
        }
        tok->end = in->cursor;
        return tok;

redir:
        {
                int inst = REDIR_OUT;
                if (*in->cursor == '>') {
                        in->cursor++;
                        if (in->cursor < in->end && *in->cursor == '>') {
                                in->cursor++;
                                inst = REDIR_APPEND;
                        } else if (in->cursor < in->end && *in->cursor == '&') {
                                in->cursor++;
                                inst = REDIR_ERR_OUT;
                        } else if (in->cursor < in->end && *in->cursor == '|') {
                                in->cursor++;
                                inst = REDIR_OUT_FORCE;
                        }
                } else {
                        in->cursor++;
                        if (in->cursor < in->end && *in->cursor == '<') {
                                in->cursor++;
                                if (in->cursor < in->end &&
                                    *in->cursor == '-') {
                                        in->cursor++;
                                        inst = REDIR_DEBLANK_READ;
                                } else if (in->cursor < in->end &&
                                           *in->cursor == '<') {
                                        in->cursor++;
                                        inst = REDIR_READ_STRING;
                                } else
                                        inst = REDIR_READ_UNTIL;
                        } else if (in->cursor < in->end && *in->cursor == '>') {
                                in->cursor++;
                                inst = REDIR_IN_OUT;
                        } else if (in->cursor < in->end && *in->cursor == '&') {
                                in->cursor++;
                                inst = REDIR_DUP_IN;
                        } else
                                inst = REDIR_IN;
                }
                tok->type                   = TOK_REDIR;
                tok->data.redir.fd          = -1;
                tok->data.redir.instruction = inst;
                tok->end                    = in->cursor;
                return tok;
        }

word:;
        if (c >= '0' && c <= '9') {
                const char * np = in->cursor;
                while (np < in->end && *np >= '0' && *np <= '9') np++;
                if (np < in->end && (*np == '>' || *np == '<')) {
                        int fd = 0;
                        for (const char * p = in->cursor; p < np; p++)
                                fd = fd * 10 + (*p - '0');
                        in->cursor = np;
                        int inst   = REDIR_OUT;
                        if (*in->cursor == '>') {
                                in->cursor++;
                                if (in->cursor < in->end &&
                                    *in->cursor == '>') {
                                        in->cursor++;
                                        inst = REDIR_APPEND;
                                } else if (in->cursor < in->end &&
                                           *in->cursor == '&') {
                                        in->cursor++;
                                        inst = REDIR_ERR_OUT;
                                } else if (in->cursor < in->end &&
                                           *in->cursor == '|') {
                                        in->cursor++;
                                        inst = REDIR_OUT_FORCE;
                                }
                        } else {
                                in->cursor++;
                                if (in->cursor < in->end &&
                                    *in->cursor == '<') {
                                        in->cursor++;
                                        inst = REDIR_READ_UNTIL;
                                } else if (in->cursor < in->end &&
                                           *in->cursor == '>') {
                                        in->cursor++;
                                        inst = REDIR_IN_OUT;
                                } else if (in->cursor < in->end &&
                                           *in->cursor == '&') {
                                        in->cursor++;
                                        inst = REDIR_DUP_IN;
                                }
                        }
                        tok->type                   = TOK_REDIR;
                        tok->data.redir.fd          = fd;
                        tok->data.redir.instruction = inst;
                        tok->end                    = in->cursor;
                        return tok;
                }
        }

        /* read word chars */
        const char * ws = in->cursor;
        scan_word_raw(in);
        size_t wn = (size_t)(in->cursor - ws);
        if (flags & CHKKWD) {
                TOK_TYPE kt = kwd(ws, wn);
                if (kt != TOK_WORD) {
                        tok->type  = kt;
                        tok->start = ws;
                        tok->end   = in->cursor;
                        return tok;
                }
        }
        /* Alias expansion in command position. */
        if ((flags & CHKALIAS) && selsh_shopt_get("expand_aliases") &&
            alias_depth < 32) {
                char * raw         = strndup(ws, wn);
                const char * value = raw == NULL ? NULL : alias_get(raw);
                if (value != NULL) {
                        size_t name_len = strlen(raw);
                        bool direct_self =
                            strncmp(value, raw, name_len) == 0 &&
                            (value[name_len] == ' ' || value[name_len] == '\0');
                        if (!direct_self) {
                                size_t value_len = strlen(value);
                                size_t rest_len =
                                    (size_t)(in->end - in->cursor);
                                char * expanded =
                                    stalloc(st, value_len + 1 + rest_len + 1);
                                memcpy(expanded, value, value_len);
                                expanded[value_len] = ' ';
                                memcpy(expanded + value_len + 1,
                                       in->cursor,
                                       rest_len);
                                expanded[value_len + 1 + rest_len] = '\0';
                                in->source = in->cursor = expanded;
                                in->end = expanded + value_len + 1 + rest_len;
                                alias_depth++;
                                free(raw);
                                goto again;
                        }
                }
                free(raw);
        }

        /* Fast path: a plain literal needs no word-parser state machine. */
        bool plain = true;
        for (const char * q = ws; q < in->cursor; q++) {
                if (!word_plain[(unsigned char)*q] || *q == '~') {
                        plain = false;
                        break;
                }
        }
        if (plain) {
                size_t total           = sizeof(WORD_T) + sizeof(WE_T) + wn + 1;
                unsigned char * memory = stalignalloc(st, total, 8);
                WORD_T * w             = (WORD_T *)memory;
                WE_T * e               = (WE_T *)(w + 1);
                char * text            = (char *)(e + 1);
                memcpy(text, ws, wn);
                text[wn]        = '\0';
                w->elements     = e;
                w->flags        = 0;
                e->type         = WE_LITERAL;
                e->sub_op       = V_NONE;
                e->flags        = 0;
                e->next         = NULL;
                e->data.literal = text;
                tok->type       = TOK_WORD;
                tok->start      = ws;
                tok->end        = in->cursor;
                tok->data.word  = *w;
                return tok;
        }

        /* parse word via parse_word */
        INPUT si   = *in;
        si.cursor  = ws;
        si.end     = in->cursor;
        WORD_T * w = parse_word(&si, ctx, st);
        if (parse_word_had_error()) {
                parse_word_clear_error();
                syntax_fail();
        }
        tok->type      = TOK_WORD;
        tok->start     = ws;
        tok->end       = in->cursor;
        tok->data.word = w ? *w : (WORD_T){0};
        return tok;
}

/* ── helpers ── */

static char * arena_copy(STAREA_T * st, const char * text, size_t len) {
        char * copy = stalloc(st, len + 1);
        memcpy(copy, text, len);
        copy[len] = '\0';
        return copy;
}

static WE_T * heredoc_literal(STAREA_T * st, const char * text, size_t len) {
        WE_T * element = stalloc(st, sizeof(WE_T));
        memset(element, 0, sizeof(WE_T));
        element->type         = WE_LITERAL;
        element->data.literal = arena_copy(st, text, len);
        return element;
}

typedef struct heredoc_pending {
        REDIR_T * redir;
        char * delimiter;
        bool quoted;
        bool strip_tabs;
        struct heredoc_pending * next;
} HEREDOC_PENDING_T;

typedef struct heredoc_frame {
        HEREDOC_PENDING_T * head;
        HEREDOC_PENDING_T * tail;
        struct heredoc_frame * prev;
} HEREDOC_FRAME_T;

static HEREDOC_FRAME_T * heredoc_frame;

static void heredoc_register(REDIR_T * redir,
                             const char * start,
                             const char * end,
                             bool strip_tabs) {
        char * delimiter;
        size_t len  = 0;
        bool quoted = false;
        HEREDOC_PENDING_T * pending;

        if (heredoc_frame == NULL || start == NULL || end == NULL ||
            end < start)
                return;
        delimiter = malloc((size_t)(end - start) + 1);
        if (delimiter == NULL) return;

        for (const char * p = start; p < end; p++) {
                if (*p == '\'' || *p == '"') {
                        char quote = *p++;
                        quoted     = true;
                        while (p < end && *p != quote) {
                                if (quote == '"' && *p == '\\' && p + 1 < end)
                                        p++;
                                delimiter[len++] = *p++;
                        }
                } else if (*p == '\\' && p + 1 < end) {
                        quoted           = true;
                        delimiter[len++] = *++p;
                } else {
                        delimiter[len++] = *p;
                }
        }
        delimiter[len] = '\0';

        pending = malloc(sizeof(*pending));
        if (pending == NULL) {
                free(delimiter);
                return;
        }
        pending->redir      = redir;
        pending->delimiter  = delimiter;
        pending->quoted     = quoted;
        pending->strip_tabs = strip_tabs;
        pending->next       = NULL;
        if (heredoc_frame->tail != NULL)
                heredoc_frame->tail->next = pending;
        else
                heredoc_frame->head = pending;
        heredoc_frame->tail = pending;
}

static void heredoc_consume(INPUT * in, STAREA_T * st) {
        HEREDOC_FRAME_T * frame = heredoc_frame;

        if (frame == NULL) return;
        while (frame->head != NULL) {
                HEREDOC_PENDING_T * pending = frame->head;
                const char * body_start     = in->cursor;
                const char * body_end;
                bool found           = false;
                size_t delimiter_len = strlen(pending->delimiter);

                frame->head = pending->next;
                if (frame->head == NULL) frame->tail = NULL;

                while (in->cursor < in->end) {
                        const char * line_start = in->cursor;
                        const char * line_end;
                        const char * compare;

                        while (in->cursor < in->end && *in->cursor != '\n')
                                in->cursor++;
                        line_end = in->cursor;
                        compare  = line_start;
                        if (pending->strip_tabs) {
                                while (compare < line_end && *compare == '\t')
                                        compare++;
                        }
                        if ((size_t)(line_end - compare) == delimiter_len &&
                            memcmp(compare,
                                   pending->delimiter,
                                   delimiter_len) == 0) {
                                body_end = line_start;
                                if (in->cursor < in->end) in->cursor++;
                                found = true;
                                break;
                        }
                        if (in->cursor < in->end) in->cursor++;
                }
                if (!found) {
                        syntax_fail(); /* unterminated here document */
                        body_end = in->end;
                }

                WORD_T * word = stalloc(st, sizeof(WORD_T));
                memset(word, 0, sizeof(WORD_T));
                if (pending->strip_tabs) {
                        char * copy =
                            stalloc(st, (size_t)(body_end - body_start) + 1);
                        size_t len     = 0;
                        const char * p = body_start;
                        while (p < body_end) {
                                if (*p == '\t' &&
                                    (p == body_start || p[-1] == '\n')) {
                                        p++;
                                        continue;
                                }
                                copy[len++] = *p++;
                        }
                        copy[len] = '\0';
                        if (pending->quoted) {
                                word->elements = heredoc_literal(st, copy, len);
                        } else {
                                INPUT body      = {.source = copy,
                                                   .cursor = copy,
                                                   .end    = copy + len};
                                WORD_T * parsed = parse_heredoc_word(&body, st);
                                word->elements =
                                    parsed == NULL ? NULL : parsed->elements;
                        }
                } else if (pending->quoted) {
                        word->elements = heredoc_literal(
                            st, body_start, (size_t)(body_end - body_start));
                } else {
                        INPUT body      = {.source = body_start,
                                           .cursor = body_start,
                                           .end    = body_end};
                        WORD_T * parsed = parse_heredoc_word(&body, st);
                        word->elements =
                            parsed == NULL ? NULL : parsed->elements;
                }
                pending->redir->redirectee.path = word;
                free(pending->delimiter);
                free(pending);
        }
}

static void nl(INPUT * nonnull in,
               TOKEN_T * nonnull ctx,
               size_t * nonnull h,
               STAREA_T * nonnull st) {
        (void)ctx;
        (void)h;
        /* skip whitespace + newlines */
        while (in->cursor < in->end &&
               (*in->cursor == ' ' || *in->cursor == '\t' ||
                *in->cursor == '\n' || *in->cursor == '#')) {
                if (*in->cursor == '#') {
                        while (in->cursor < in->end && *in->cursor != '\n')
                                in->cursor++;
                } else if (*in->cursor == '\n') {
                        in->cursor++;
                        heredoc_consume(in, st);
                } else {
                        in->cursor++;
                }
        }
}

static COMMAND_T * nonnull cmd_new(CMD_TYPE t, STAREA_T * nonnull s) {
        COMMAND_T * c = stalloc(s, sizeof(COMMAND_T));
        memset(c, 0, sizeof(COMMAND_T));
        c->type = t;
        c->line = (uint32_t)current_line;
        return c;
}
static void redir_add(COMMAND_T * nonnull c, REDIR_T * nonnull r) {
        REDIR_T ** p = &c->redirects;
        while (*p) p = &(*p)->next;
        *p = r;
}
static TOKEN_T * nonnull lex1(INPUT * nonnull in,
                              TOKEN_T * nonnull ctx,
                              size_t * nonnull h,
                              uint8_t f,
                              STAREA_T * nonnull s) {
        TOKEN_T scratch  = ctx[0];
        TOKEN_T * t      = lex(in, ctx, f, s);
        TOKEN_T produced = *t;
        size_t slot      = (*h) % CM;

        ctx[0] = scratch; /* lex() uses ctx[0] as scratch; preserve history. */
        ctx[slot] = produced;
        ADV(*h);
        return &CC(ctx, *h - 1);
}
static TOKEN_T * nonnull cur_tok(TOKEN_T * nonnull ctx, size_t h) {
        (void)ctx;
        return &CC(ctx, h);
}
/* unlex: undo the last lex; rs = saved start pos */
static void unlex(INPUT * nonnull in,
                  TOKEN_T * nonnull ctx,
                  size_t * nonnull h,
                  const char * nonnull rs) {
        (void)ctx;
        in->cursor = rs;
        if (*h > 0) (*h)--;
}

/* ── parse_inputunit ── */

static COMMAND_T * nullable parse_inputunit(INPUT * nonnull in,
                                            TOKEN_T * nonnull ctx,
                                            size_t * nonnull h,
                                            STAREA_T * nonnull s) {
        nl(in, ctx, h, s);
        TOKEN_T * t = lex1(in, ctx, h, CHKNL, s);
        if (t->type == TOK_EOF || t->type == TOK_NEWLINE) return NULL;
        if (t->type == TOK_SEMI || t->type == TOK_AMP) {
                syntax_fail();
                return NULL;
        }
        unlex(in, ctx, h, t->start);
        return parse_compound_list(in, ctx, h, s);
}

/* ── compound_list / list1 ── */

static COMMAND_T * nullable parse_compound_list(INPUT * nonnull in,
                                                TOKEN_T * nonnull ctx,
                                                size_t * nonnull h,
                                                STAREA_T * nonnull s) {
        nl(in, ctx, h, s);
        return parse_list1(in, ctx, h, s);
}

/* Inside a compound command a newline continues the list; at top level it
   terminates the input unit so aliases and function definitions take effect
   incrementally. */
static COMMAND_T * nullable parse_compound_body(INPUT * nonnull in,
                                                TOKEN_T * nonnull ctx,
                                                size_t * nonnull h,
                                                STAREA_T * nonnull s) {
        bool saved         = newline_continues;
        newline_continues  = true;
        COMMAND_T * result = parse_compound_list(in, ctx, h, s);
        newline_continues  = saved;
        return result;
}

static COMMAND_T * make_async(COMMAND_T * command, STAREA_T * s) {
        if (command->type == CMD_CONNECTION &&
            command->body.connection->connector == CONN_SEMI) {
                CONNECTION_CMD_T * connection = command->body.connection;
                COMMAND_T * right = make_async(connection->right, s);
                COMMAND_T * node  = cmd_new(CMD_CONNECTION, s);
                struct connection_cmd * copy =
                    stalloc(s, sizeof(struct connection_cmd));
                copy->left            = connection->left;
                copy->right           = right;
                copy->connector       = CONN_SEMI;
                node->body.connection = copy;
                return node;
        }
        COMMAND_T * node = cmd_new(CMD_CONNECTION, s);
        struct connection_cmd * async =
            stalloc(s, sizeof(struct connection_cmd));
        async->left           = command;
        async->right          = NULL;
        async->connector      = CONN_AMP;
        node->body.connection = async;
        return node;
}

static COMMAND_T * nullable parse_list1(INPUT * nonnull in,
                                        TOKEN_T * nonnull ctx,
                                        size_t * nonnull h,
                                        STAREA_T * nonnull s) {
        COMMAND_T * l = parse_pipeline_command(in, ctx, h, s);
        if (!l) return NULL;
        for (;;) {
                TOKEN_T synthetic = {.type = TOK_NEWLINE, .start = in->cursor,
                                     .end = in->cursor};
                TOKEN_T * t;
                if (list_newline_pending) {
                        list_newline_pending = false;
                        t = &synthetic;
                } else {
                        t = lex1(in, ctx, h, 0, s);
                }
                int co      = 0;
                switch (t->type) {
                case TOK_AND_AND:
                        co = CONN_AND_AND;
                        break;
                case TOK_OR_OR:
                        co = CONN_OR_OR;
                        break;
                case TOK_SEMI:
                        co = CONN_SEMI;
                        break;
                case TOK_AMP:
                        co = CONN_AMP;
                        break;
                case TOK_NEWLINE:
                        if (!newline_continues) {
                                unlex(in, ctx, h, t->start);
                                return l;
                        }
                        co = CONN_SEMI;
                        break;
                default:
                        unlex(in, ctx, h, t->start);
                        return l;
                }
                nl(in, ctx, h, s);
                COMMAND_T * r = parse_pipeline_command(in, ctx, h, s);
                if (!r) return l;
                if (co == CONN_AMP) {
                        l = make_async(l, s);
                        if (r != NULL) {
                                COMMAND_T * seq = cmd_new(CMD_CONNECTION, s);
                                struct connection_cmd * sc =
                                    stalloc(s, sizeof(struct connection_cmd));
                                sc->left             = l;
                                sc->right            = r;
                                sc->connector        = CONN_SEMI;
                                seq->body.connection = sc;
                                l                    = seq;
                        }
                } else {
                        COMMAND_T * n = cmd_new(CMD_CONNECTION, s);
                        struct connection_cmd * cc =
                            stalloc(s, sizeof(struct connection_cmd));
                        cc->left           = l;
                        cc->right          = r;
                        cc->connector      = co;
                        n->body.connection = cc;
                        l                  = n;
                }
        }
}

/* ── pipeline_command / pipeline ── */

static COMMAND_T * nullable parse_pipeline_command(INPUT * nonnull in,
                                                   TOKEN_T * nonnull ctx,
                                                   size_t * nonnull h,
                                                   STAREA_T * nonnull s) {
        uint32_t pf = 0;
        TOKEN_T * t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_BANG) {
                pf |= CMD_INVERT_RETURN;
                t = lex1(in, ctx, h, CHKKWD, s);
        }
        if (t->type == TOK_TIME) {
                pf |= CMD_TIME_PIPELINE;
                t = lex1(in, ctx, h, CHKKWD, s);
        }
        unlex(in, ctx, h, t->start);
        COMMAND_T * c = parse_pipeline(in, ctx, h, s);
        if (c)
                c->flags |= pf;
        else if (pf != 0)
                syntax_fail();
        return c;
}

static COMMAND_T * nullable parse_pipeline(INPUT * nonnull in,
                                           TOKEN_T * nonnull ctx,
                                           size_t * nonnull h,
                                           STAREA_T * nonnull s) {
        COMMAND_T * l = parse_command(in, ctx, h, s);
        if (!l) return NULL;
        for (;;) {
                TOKEN_T * t = lex1(in, ctx, h, 0, s);
                if (t->type != TOK_PIPE && t->type != TOK_BAR_AND) {
                        unlex(in, ctx, h, t->start);
                        return l;
                }
                int co = (t->type == TOK_PIPE) ? CONN_PIPE : CONN_BAR_AND;
                nl(in, ctx, h, s);
                COMMAND_T * r = parse_command(in, ctx, h, s);
                if (!r) return l;
                COMMAND_T * n = cmd_new(CMD_CONNECTION, s);
                struct connection_cmd * cc =
                    stalloc(s, sizeof(struct connection_cmd));
                cc->left           = l;
                cc->right          = r;
                cc->connector      = co;
                n->body.connection = cc;
                l                  = n;
        }
}

static bool name_first_char(unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool name_char(unsigned char c) {
        return name_first_char(c) || (c >= '0' && c <= '9');
}

static bool token_is(const TOKEN_T * nonnull t, const char * nonnull text) {
        size_t len = strlen(text);
        return t->type == TOK_WORD && t->end != NULL && t->start != NULL &&
               (size_t)(t->end - t->start) == len &&
               memcmp(t->start, text, len) == 0;
}

/* ── command ── */

static void parse_command_redirs(INPUT * nonnull in,
                                 TOKEN_T * nonnull ctx,
                                 size_t * nonnull h,
                                 STAREA_T * nonnull s,
                                 COMMAND_T * nullable command) {
        if (command == NULL) return;
        for (;;) {
                bool had_pending =
                    heredoc_frame != NULL && heredoc_frame->head != NULL;
                TOKEN_T * t = lex1(in, ctx, h, 0, s);
                if (t->type != TOK_REDIR) {
                        if (t->type != TOK_NEWLINE || !had_pending)
                                unlex(in, ctx, h, t->start);
                        return;
                }
                REDIR_T * r = stalloc(s, sizeof(REDIR_T));
                memset(r, 0, sizeof(REDIR_T));
                r->instruction =
                    (enum redir_instruction)t->data.redir.instruction;
                r->redirector.dest = t->data.redir.fd;
                TOKEN_T * rt       = lex1(in, ctx, h, 0, s);
                if (r->instruction == REDIR_READ_UNTIL ||
                    r->instruction == REDIR_DEBLANK_READ) {
                        heredoc_register(r,
                                         rt->start,
                                         rt->end,
                                         r->instruction == REDIR_DEBLANK_READ);
                } else if (rt->type == TOK_WORD) {
                        WORD_T * wn        = stalloc(s, sizeof(WORD_T));
                        *wn                = rt->data.word;
                        r->redirectee.path = wn;
                } else {
                        syntax_fail();
                }
                redir_add(command, r);
        }
}

static COMMAND_T * nullable parse_command(INPUT * nonnull in,
                                          TOKEN_T * nonnull ctx,
                                          size_t * nonnull h,
                                          STAREA_T * nonnull s) {
        TOKEN_T * t = lex1(in, ctx, h, CHKKWD | CHKALIAS, s);
        if (token_is(t, "}")) {
                unlex(in, ctx, h, t->start);
                return NULL;
        }
        switch (t->type) {
        case TOK_FUNCTION:
                return parse_function_def(in, ctx, h, s, true);
        case TOK_WORD:
                if (token_is(t, "{")) {
                        COMMAND_T * c = parse_group(in, ctx, h, s);
                        parse_command_redirs(in, ctx, h, s, c);
                        return c;
                }
                {
                        const char * rs = t->start;
                        size_t h_start  = *h - 1;
                        TOKEN_T * la    = lex1(in, ctx, h, 0, s);
                        if (la->type == TOK_LPAREN) {
                                TOKEN_T * la2 = lex1(in, ctx, h, 0, s);
                                if (la2->type == TOK_RPAREN) {
                                        *h         = h_start;
                                        in->cursor = rs;
                                        return parse_function_def(
                                            in, ctx, h, s, false);
                                }
                        }
                        *h         = h_start;
                        in->cursor = rs;
                        return parse_simple_command(in, ctx, h, s);
                }
        case TOK_ASSIGNMENT_WORD:
        case TOK_REDIR:
                unlex(in, ctx, h, t->start);
                return parse_simple_command(in, ctx, h, s);
        case TOK_IF: {
                COMMAND_T * c = parse_if(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_WHILE: {
                COMMAND_T * c = parse_while(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_UNTIL: {
                COMMAND_T * c = parse_until(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_FOR: {
                COMMAND_T * c = parse_for(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_SELECT: {
                COMMAND_T * c = parse_select(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_CASE: {
                COMMAND_T * c = parse_case(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_LPAREN: {
                COMMAND_T * c = parse_subshell(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_COND_START: {
                COMMAND_T * c = parse_cond(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_ARITH_CMD: {
                COMMAND_T * c = parse_arith(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        case TOK_COPROC: {
                COMMAND_T * c = parse_coproc(in, ctx, h, s);
                parse_command_redirs(in, ctx, h, s, c);
                return c;
        }
        default:
                unlex(in, ctx, h, t->start);
                return NULL;
        }
}

/* ── simple_command ── */

static bool word_bare_assignment_name(const WORD_T * word,
                                      char * out,
                                      size_t cap,
                                      bool * append) {
        size_t len = 0;

        for (WE_T * element = word->elements; element != NULL;
             element        = element->next) {
                if (element->type != WE_LITERAL) return false;
                size_t add = strlen(element->data.literal);
                if (len + add + 1 > cap) return false;
                memcpy(out + len, element->data.literal, add);
                len += add;
        }
        out[len] = '\0';
        if (len < 2 || out[len - 1] != '=') return false;
        len--;
        *append = false;
        if (len > 0 && out[len - 1] == '+') {
                *append = true;
                len--;
        }
        out[len] = '\0';
        if (!name_first_char((unsigned char)out[0])) return false;
        for (const char * p = out + 1; *p != '\0'; p++) {
                if (!name_char((unsigned char)*p)) return false;
        }
        return true;
}

static bool fd_var_word(const char * start, const char * end,
                         const char ** name, size_t * len) {
        if (end - start < 3 || start[0] != '{' || end[-1] != '}') return false;
        const char * n = start + 1;
        size_t l       = (size_t)(end - start - 2);
        if (l == 0) return false;
        if (!((n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= 'a' && n[0] <= 'z')
              || n[0] == '_'))
                return false;
        for (size_t i = 1; i < l; i++) {
                if (!((n[i] >= 'A' && n[i] <= 'Z') || (n[i] >= 'a' && n[i] <= 'z')
                      || (n[i] >= '0' && n[i] <= '9') || n[i] == '_'))
                        return false;
        }
        *name = n;
        *len  = l;
        return true;
}

static void parse_redirection(INPUT * in, TOKEN_T * ctx, size_t * h,
                              STAREA_T * s, COMMAND_T * cmd, TOKEN_T * redir,
                              const char * fd_var) {
        REDIR_T * r = stalloc(s, sizeof(REDIR_T));
        memset(r, 0, sizeof(REDIR_T));
        r->instruction     = (enum redir_instruction)redir->data.redir.instruction;
        r->redirector.dest = redir->data.redir.fd;
        if (fd_var != NULL) r->fd_var = strndup(fd_var, strlen(fd_var));
        TOKEN_T * rt = lex1(in, ctx, h, 0, s);
        if (r->instruction == REDIR_READ_UNTIL || r->instruction == REDIR_DEBLANK_READ) {
                if (rt->type != TOK_WORD) syntax_fail();
                heredoc_register(r, rt->start, rt->end,
                                 r->instruction == REDIR_DEBLANK_READ);
        } else if (rt->type == TOK_WORD) {
                WORD_T * wn        = stalloc(s, sizeof(WORD_T));
                *wn                = rt->data.word;
                r->redirectee.path = wn;
        } else {
                syntax_fail();
        }
        redir_add(cmd, r);
}

static COMMAND_T * nullable parse_simple_command(INPUT * nonnull in,
                                                 TOKEN_T * nonnull ctx,
                                                 size_t * nonnull h,
                                                 STAREA_T * nonnull s) {
        COMMAND_T * cmd   = cmd_new(CMD_SIMPLE, s);
        SIMPLE_CMD_T * sc = stalloc(s, sizeof(SIMPLE_CMD_T));
        memset(sc, 0, sizeof(SIMPLE_CMD_T));
        WORD_LIST_T ** wt = &sc->words;
        for (;;) {
                bool had_pending =
                    heredoc_frame != NULL && heredoc_frame->head != NULL;
                TOKEN_T * t = lex1(in, ctx, h, 0, s);
                switch (t->type) {
                case TOK_WORD:
                case TOK_ASSIGNMENT_WORD: {
                        char array_name[256];
                        bool array_append = false;
                        if (word_bare_assignment_name(&t->data.word,
                                                      array_name,
                                                      sizeof(array_name),
                                                      &array_append)) {
                                TOKEN_T * peek = lex1(in, ctx, h, 0, s);
                                if (peek->type == TOK_LPAREN) {
                                        WE_T * array = stalloc(s, sizeof(WE_T));
                                        memset(array, 0, sizeof(WE_T));
                                        array->type = WE_ARRAY;
                                        if (array_append)
                                                array->flags |=
                                                    (WE_FLAGS)WE_F_ARRAY_APPEND;
                                        array->data.array.name.elements =
                                            heredoc_literal(s,
                                                            array_name,
                                                            strlen(array_name));
                                        WORD_LIST_T ** array_tail =
                                            &array->data.array.words;
                                        for (;;) {
                                                TOKEN_T * element =
                                                    lex1(in, ctx, h, 0, s);
                                                if (element->type == TOK_RPAREN)
                                                        break;
                                                if (element->type == TOK_EOF) {
                                                        syntax_fail();
                                                        break;
                                                }
                                                if (element->type ==
                                                    TOK_NEWLINE)
                                                        continue;
                                                WORD_LIST_T * node = stalloc(
                                                    s, sizeof(WORD_LIST_T));
                                                memset(node, 0, sizeof(*node));
                                                if (element->type == TOK_WORD)
                                                        node->word =
                                                            element->data.word;
                                                else
                                                        node->word
                                                            .elements = heredoc_literal(
                                                            s,
                                                            element->start,
                                                            (size_t)(element
                                                                         ->end -
                                                                     element
                                                                         ->start));
                                                *array_tail = node;
                                                array_tail  = &node->next;
                                        }
                                        WORD_LIST_T * node =
                                            stalloc(s, sizeof(WORD_LIST_T));
                                        memset(node, 0, sizeof(*node));
                                        node->word.elements = array;
                                        *wt                 = node;
                                        wt                  = &node->next;
                                        continue;
                                }
                                unlex(in, ctx, h, peek->start);
                        }
                        WORD_LIST_T * wl = stalloc(s, sizeof(WORD_LIST_T));
                        const char * fd_name = NULL;
                        size_t fd_len        = 0;
                        if (fd_var_word(t->start, t->end, &fd_name, &fd_len)) {
                                TOKEN_T * peek = lex1(in, ctx, h, 0, s);
                                if (peek->type == TOK_REDIR) {
                                        char * name = strndup(fd_name, fd_len);
                                        parse_redirection(in, ctx, h, s, cmd, peek, name);
                                        free(name);
                                        continue;
                                }
                                unlex(in, ctx, h, peek->start);
                        }
                        wl->word         = t->data.word;
                        wl->next         = NULL;
                        *wt              = wl;
                        wt               = &wl->next;
                        continue;
                }
                case TOK_REDIR:
                        parse_redirection(in, ctx, h, s, cmd, t, NULL);
                        continue;
                default:
                        if (t->type == TOK_NEWLINE && had_pending) {
                                list_newline_pending = true;
                                goto done; /* heredoc body already consumed */
                        }
                        unlex(in, ctx, h, t->start);
                        goto done;
                }
        }
done:
        cmd->body.simple = sc;
        return cmd;
}

/* ── function_def ── */

static COMMAND_T * nullable parse_function_def(INPUT * nonnull in,
                                               TOKEN_T * nonnull ctx,
                                               size_t * nonnull h,
                                               STAREA_T * nonnull s,
                                               bool kw) {
        (void)kw;
        TOKEN_T * t              = lex1(in, ctx, h, 0, s);
        struct function_def * fd = stalloc(s, sizeof(struct function_def));
        memset(fd, 0, sizeof(struct function_def));
        fd->name = strndup(t->start, (size_t)(t->end - t->start));
        TOKEN_T *after_name = lex1(in, ctx, h, 0, s);
        if (after_name->type == TOK_LPAREN) {
                TOKEN_T *close = lex1(in, ctx, h, 0, s);
                if (close->type != TOK_RPAREN) syntax_fail();
        } else {
                unlex(in, ctx, h, after_name->start);
        }
        nl(in, ctx, h, s);
        fd->body = parse_shell_command(in, ctx, h, s);
        if (!fd->body) return NULL;
        for (;;) {
                TOKEN_T * tr = lex1(in, ctx, h, 0, s);
                if (tr->type == TOK_REDIR) {
                        REDIR_T * r = stalloc(s, sizeof(REDIR_T));
                        memset(r, 0, sizeof(REDIR_T));
                        r->instruction =
                            (enum redir_instruction)tr->data.redir.instruction;
                        TOKEN_T * rt = lex1(in, ctx, h, 0, s);
                        if (rt->type == TOK_WORD) {
                                WORD_T * wn        = stalloc(s, sizeof(WORD_T));
                                *wn                = rt->data.word;
                                r->redirectee.path = wn;
                        }
                        redir_add(fd->body, r);
                } else {
                        unlex(in, ctx, h, tr->start);
                        break;
                }
        }
        COMMAND_T * cmd    = cmd_new(CMD_FUNCTION_DEF, s);
        cmd->body.function = fd;
        return cmd;
}

/* ── shell_command ── */

static COMMAND_T * nullable parse_shell_command(INPUT * nonnull in,
                                                TOKEN_T * nonnull ctx,
                                                size_t * nonnull h,
                                                STAREA_T * nonnull s) {
        TOKEN_T * t = lex1(in, ctx, h, CHKKWD, s);
        if (token_is(t, "{")) return parse_group(in, ctx, h, s);
        switch (t->type) {
        case TOK_FOR:
                return parse_for(in, ctx, h, s);
        case TOK_WHILE:
                return parse_while(in, ctx, h, s);
        case TOK_UNTIL:
                return parse_until(in, ctx, h, s);
        case TOK_IF:
                return parse_if(in, ctx, h, s);
        case TOK_CASE:
                return parse_case(in, ctx, h, s);
        case TOK_SELECT:
                return parse_select(in, ctx, h, s);
        case TOK_LPAREN:
                return parse_subshell(in, ctx, h, s);
        case TOK_COND_START:
                return parse_cond(in, ctx, h, s);
        case TOK_ARITH_CMD:
                return parse_arith(in, ctx, h, s);
        default:
                unlex(in, ctx, h, t->start);
                return NULL;
        }
}

/* ── for ── */

static void
arith_for_append(WORD_LIST_T ** tail, TOKEN_T * token, STAREA_T * s) {
        WORD_LIST_T * node = stalloc(s, sizeof(WORD_LIST_T));
        memset(node, 0, sizeof(*node));
        if (token->type == TOK_WORD)
                node->word = token->data.word;
        else
                node->word.elements = heredoc_literal(
                    s, token->start, (size_t)(token->end - token->start));
        *tail = node;
}

static COMMAND_T * nullable parse_arith_for(INPUT * nonnull in,
                                            TOKEN_T * nonnull ctx,
                                            size_t * nonnull h,
                                            STAREA_T * nonnull s) {
        struct for_arith_cmd * loop = stalloc(s, sizeof(struct for_arith_cmd));
        WORD_LIST_T ** tails[3];
        int part  = 0;
        int depth = 0;

        memset(loop, 0, sizeof(*loop));
        tails[0] = &loop->init;
        tails[1] = &loop->test;
        tails[2] = &loop->step;

        for (;;) {
                TOKEN_T * t = lex1(in, ctx, h, 0, s);
                if (t->type == TOK_EOF) {
                        syntax_fail();
                        break;
                }
                if (t->type == TOK_LPAREN) {
                        depth++;
                } else if (t->type == TOK_RPAREN) {
                        if (depth > 0) {
                                depth--;
                        } else {
                                TOKEN_T * t2 = lex1(in, ctx, h, 0, s);
                                if (t2->type != TOK_RPAREN) syntax_fail();
                                break;
                        }
                } else if (t->type == TOK_SEMI && depth == 0) {
                        if (part < 2) part++;
                        continue;
                }
                arith_for_append(tails[part], t, s);
                tails[part] = &(*tails[part])->next;
        }

        TOKEN_T * t = lex1(in, ctx, h, CHKKWD, s);
        while (t->type == TOK_SEMI || t->type == TOK_NEWLINE)
                t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_DO) {
                loop->body = parse_compound_body(in, ctx, h, s);
                t          = lex1(in, ctx, h, CHKKWD, s);
                if (t->type != TOK_DONE) syntax_fail();
        } else if (token_is(t, "{")) {
                loop->body = parse_compound_body(in, ctx, h, s);
                t          = lex1(in, ctx, h, CHKKWD, s);
                if (!token_is(t, "}")) syntax_fail();
        } else {
                syntax_fail();
        }
        COMMAND_T * c     = cmd_new(CMD_ARITH_FOR, s);
        c->body.for_arith = loop;
        return c;
}

static COMMAND_T * nullable parse_for(INPUT * nonnull in,
                                      TOKEN_T * nonnull ctx,
                                      size_t * nonnull h,
                                      STAREA_T * nonnull s) {
        (void)cur_tok;
        TOKEN_T * t = lex1(in, ctx, h, 0, s);
        if (t->type == TOK_ARITH_CMD) return parse_arith_for(in, ctx, h, s);
        if (t->type != TOK_WORD) syntax_fail();
        struct for_cmd * fc = stalloc(s, sizeof(struct for_cmd));
        memset(fc, 0, sizeof(struct for_cmd));
        fc->var_name = strndup(t->start, (size_t)(t->end - t->start));
        if (!name_first_char((unsigned char)fc->var_name[0])) {
                syntax_fail();
        } else {
                for (const char * q = fc->var_name + 1; *q != '\0'; q++) {
                        if (!name_char((unsigned char)*q)) {
                                syntax_fail();
                                break;
                        }
                }
        }
        nl(in, ctx, h, s);
        t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_IN) {
                fc->has_in_list   = true;
                WORD_LIST_T ** wt = &fc->map_list;
                for (;;) {
                        t = lex1(in, ctx, h, 0, s);
                        if (t->type == TOK_SEMI || t->type == TOK_NEWLINE ||
                            t->type == TOK_EOF)
                                break;
                        WORD_LIST_T * wl = stalloc(s, sizeof(WORD_LIST_T));
                        wl->word         = t->data.word;
                        wl->next         = NULL;
                        *wt              = wl;
                        wt               = &wl->next;
                }
        } else if (t->type != TOK_SEMI && t->type != TOK_NEWLINE) {
                unlex(in, ctx, h, t->start);
        }
        nl(in, ctx, h, s);
        t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_DO) {
                fc->body = parse_compound_body(in, ctx, h, s);
                t        = lex1(in, ctx, h, CHKKWD, s);
                if (t->type != TOK_DONE) syntax_fail();
        } else if (token_is(t, "{")) {
                fc->body = parse_compound_body(in, ctx, h, s);
                t        = lex1(in, ctx, h, CHKKWD, s);
                if (!token_is(t, "}")) syntax_fail();
        } else {
                syntax_fail();
        }
        if (fc->body == NULL) syntax_fail();
        COMMAND_T * cmd   = cmd_new(CMD_FOR, s);
        cmd->body.for_cmd = fc;
        return cmd;
}

/* ── while / until ── */

static COMMAND_T * nullable parse_while(INPUT * nonnull in,
                                        TOKEN_T * nonnull ctx,
                                        size_t * nonnull h,
                                        STAREA_T * nonnull s) {
        COMMAND_T * cd = parse_compound_body(in, ctx, h, s);
        if (cd == NULL) syntax_fail();
        TOKEN_T * t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type != TOK_DO) syntax_fail();
        COMMAND_T * bd = parse_compound_body(in, ctx, h, s);
        if (bd == NULL) syntax_fail();
        t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type != TOK_DONE) syntax_fail();
        COMMAND_T * c         = cmd_new(CMD_WHILE, s);
        struct while_cmd * wc = stalloc(s, sizeof(struct while_cmd));
        wc->condition         = cd;
        wc->body              = bd;
        c->body.while_cmd     = wc;
        return c;
}
static COMMAND_T * nullable parse_until(INPUT * nonnull in,
                                        TOKEN_T * nonnull ctx,
                                        size_t * nonnull h,
                                        STAREA_T * nonnull s) {
        COMMAND_T * c = parse_while(in, ctx, h, s);
        if (c) c->type = CMD_UNTIL;
        return c;
}

/* ── if ── */

static COMMAND_T * nullable parse_if(INPUT * nonnull in,
                                     TOKEN_T * nonnull ctx,
                                     size_t * nonnull h,
                                     STAREA_T * nonnull s) {
        COMMAND_T * cd = parse_compound_body(in, ctx, h, s);
        if (cd == NULL) syntax_fail();
        TOKEN_T * t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type != TOK_THEN) syntax_fail();
        COMMAND_T * tb = parse_compound_body(in, ctx, h, s);
        if (tb == NULL) syntax_fail();
        COMMAND_T * eb = NULL;
        t              = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_ELSE) {
                eb = parse_compound_body(in, ctx, h, s);
                if (eb == NULL) syntax_fail();
                t = lex1(in, ctx, h, CHKKWD, s);
                if (t->type != TOK_FI) syntax_fail();
        } else if (t->type == TOK_ELIF) {
                eb = parse_if(in, ctx, h, s);
        } else if (t->type != TOK_FI) {
                syntax_fail();
        }
        /* else: t is FI already */
        COMMAND_T * c      = cmd_new(CMD_IF, s);
        struct if_cmd * ic = stalloc(s, sizeof(struct if_cmd));
        ic->condition      = cd;
        ic->then_branch    = tb;
        ic->else_branch    = eb;
        c->body.if_cmd     = ic;
        return c;
}

/* ── select ── */

static COMMAND_T * nullable parse_select(INPUT * nonnull in,
                                         TOKEN_T * nonnull ctx,
                                         size_t * nonnull h,
                                         STAREA_T * nonnull s) {
        TOKEN_T * t            = lex1(in, ctx, h, 0, s);
        struct select_cmd * sc = stalloc(s, sizeof(struct select_cmd));
        memset(sc, 0, sizeof(struct select_cmd));
        sc->var_name = strndup(t->start, (size_t)(t->end - t->start));
        nl(in, ctx, h, s);
        t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_IN) {
                WORD_LIST_T ** wt = &sc->map_list;
                for (;;) {
                        t = lex1(in, ctx, h, 0, s);
                        if (t->type == TOK_SEMI || t->type == TOK_NEWLINE ||
                            t->type == TOK_EOF)
                                break;
                        WORD_LIST_T * wl = stalloc(s, sizeof(WORD_LIST_T));
                        wl->word         = t->data.word;
                        wl->next         = NULL;
                        *wt              = wl;
                        wt               = &wl->next;
                }
        } else {
                unlex(in, ctx, h, t->start);
        }
        nl(in, ctx, h, s);
        lex1(in, ctx, h, CHKKWD, s);
        sc->body = parse_compound_body(in, ctx, h, s);
        lex1(in, ctx, h, CHKKWD, s);
        COMMAND_T * c  = cmd_new(CMD_SELECT, s);
        c->body.select = sc;
        return c;
}

/* ── case ── */

static COMMAND_T * nullable parse_case(INPUT * nonnull in,
                                       TOKEN_T * nonnull ctx,
                                       size_t * nonnull h,
                                       STAREA_T * nonnull s) {
        TOKEN_T * t          = lex1(in, ctx, h, 0, s);
        struct case_cmd * cc = stalloc(s, sizeof(struct case_cmd));
        memset(cc, 0, sizeof(struct case_cmd));
        WORD_T * ww = stalloc(s, sizeof(WORD_T));
        *ww         = t->data.word;
        cc->word    = ww;
        nl(in, ctx, h, s);
        t = lex1(in, ctx, h, CHKKWD, s); /* IN */
        if (t->type != TOK_IN) syntax_fail();
        nl(in, ctx, h, s);
        PATTERN_LIST_T ** pt = &cc->clauses;
        for (;;) {
                t = lex1(in, ctx, h, CHKKWD, s);
                if (t->type == TOK_ESAC) break;
                if (t->type == TOK_EOF) {
                        syntax_fail();
                        break;
                }
                unlex(in, ctx, h, t->start);
                PATTERN_LIST_T * pl = stalloc(s, sizeof(PATTERN_LIST_T));
                memset(pl, 0, sizeof(PATTERN_LIST_T));
                WORD_LIST_T ** wt = &pl->patterns;
                for (;;) {
                        t = lex1(in, ctx, h, 0, s);
                        if (t->type == TOK_RPAREN) break;
                        if (t->type == TOK_EOF) {
                                syntax_fail();
                                break;
                        }
                        if (t->type == TOK_PIPE)
                                continue; /* a|b) : alternatives share the
                                             clause */
                        if (t->type != TOK_WORD) continue;
                        WORD_LIST_T * wl = stalloc(s, sizeof(WORD_LIST_T));
                        wl->word         = t->data.word;
                        wl->next         = NULL;
                        *wt              = wl;
                        wt               = &wl->next;
                }
                pl->action = parse_compound_body(in, ctx, h, s);
                t          = lex1(in, ctx, h, CHKKWD, s);
                if (t->type == TOK_EOF) {
                        syntax_fail();
                        break;
                }
                if (t->type == TOK_RPAREN) {
                        syntax_fail();
                        unlex(in, ctx, h, t->start);
                        break;
                }
                if (t->type == TOK_DSEMI) {
                        /* ;; terminates this clause */
                } else if (t->type == TOK_SEMI_AMP) {
                        pl->flags = CASEPAT_FALLTHROUGH; /* ;& */
                } else if (t->type == TOK_DSEMI_AMP) {
                        pl->flags = CASEPAT_TESTNEXT; /* ;;& */
                } else {
                        unlex(in, ctx, h, t->start);
                }
                nl(in, ctx, h, s);
                *pt = pl;
                pt  = &pl->next;
        }
        COMMAND_T * c    = cmd_new(CMD_CASE, s);
        c->body.case_cmd = cc;
        return c;
}

/* ── subshell / group / coproc ── */

static COMMAND_T * nullable parse_subshell(INPUT * nonnull in,
                                           TOKEN_T * nonnull ctx,
                                           size_t * nonnull h,
                                           STAREA_T * nonnull s) {
        nl(in, ctx, h, s);
        COMMAND_T * bd = parse_compound_body(in, ctx, h, s);
        TOKEN_T * t    = lex1(in, ctx, h, CHKKWD, s);
        if (t->type != TOK_RPAREN) syntax_fail();
        COMMAND_T * c            = cmd_new(CMD_SUBSHELL, s);
        struct subshell_cmd * sc = stalloc(s, sizeof(struct subshell_cmd));
        sc->body                 = bd;
        c->body.subshell         = sc;
        return c;
}
static COMMAND_T * nullable parse_group(INPUT * nonnull in,
                                        TOKEN_T * nonnull ctx,
                                        size_t * nonnull h,
                                        STAREA_T * nonnull s) {
        nl(in, ctx, h, s);
        COMMAND_T * bd = parse_compound_body(in, ctx, h, s);
        TOKEN_T * t    = lex1(in, ctx, h, CHKKWD, s);
        if (!token_is(t, "}")) syntax_fail();
        COMMAND_T * c         = cmd_new(CMD_GROUP, s);
        struct group_cmd * gc = stalloc(s, sizeof(struct group_cmd));
        gc->body              = bd;
        c->body.group         = gc;
        return c;
}
static COMMAND_T * nullable parse_coproc(INPUT * nonnull in,
                                         TOKEN_T * nonnull ctx,
                                         size_t * nonnull h,
                                         STAREA_T * nonnull s) {
        struct coproc_cmd * cp = stalloc(s, sizeof(struct coproc_cmd));
        memset(cp, 0, sizeof(struct coproc_cmd));
        TOKEN_T * t = lex1(in, ctx, h, CHKKWD, s);
        if (t->type == TOK_WORD) {
                TOKEN_T * u = lex1(in, ctx, h, CHKKWD, s);
                bool compound = u->type == TOK_IF || u->type == TOK_WHILE
                             || u->type == TOK_UNTIL || u->type == TOK_FOR
                             || u->type == TOK_CASE || u->type == TOK_SELECT
                             || u->type == TOK_LPAREN || token_is(u, "{");
                if (compound) {
                        cp->name = strndup(t->start, (size_t)(t->end - t->start));
                        unlex(in, ctx, h, u->start);
                } else {
                        unlex(in, ctx, h, u->start);
                        unlex(in, ctx, h, t->start);
                }
        } else {
                unlex(in, ctx, h, t->start);
        }
        cp->body       = parse_command(in, ctx, h, s);
        COMMAND_T * c  = cmd_new(CMD_COPROC, s);
        c->body.coproc = cp;
        return c;
}

/* ── cond / arith (stubs) ── */

static COMMAND_T * nullable parse_cond(INPUT * nonnull in,
                                       TOKEN_T * nonnull ctx,
                                       size_t * nonnull h,
                                       STAREA_T * nonnull s) {
        (void)ctx;
        (void)h;
        const char * start = in->cursor;
        int quote          = 0;

        while (in->cursor < in->end) {
                char c = *in->cursor;
                if (quote != 0) {
                        if (c == quote)
                                quote = 0;
                        else if (c == '\\' && quote == '"' &&
                                 in->cursor + 1 < in->end)
                                in->cursor++;
                } else if (c == '\'' || c == '"') {
                        quote = c;
                } else if (c == '\\' && in->cursor + 1 < in->end) {
                        in->cursor++;
                } else if (c == ']' && in->cursor + 1 < in->end &&
                           in->cursor[1] == ']') {
                        break;
                }
                in->cursor++;
        }
        const char * stop = in->cursor;
        if (in->cursor + 1 >= in->end) {
                syntax_fail();
        } else {
                in->cursor += 2;
        }
        struct cond_cmd * cond = stalloc(s, sizeof(struct cond_cmd));
        memset(cond, 0, sizeof(*cond));
        cond->expression = arena_copy(s, start, (size_t)(stop - start));
        COMMAND_T * c    = cmd_new(CMD_COND, s);
        c->body.cond     = cond;
        return c;
}
static COMMAND_T * nullable parse_arith(INPUT * nonnull in,
                                        TOKEN_T * nonnull ctx,
                                        size_t * nonnull h,
                                        STAREA_T * nonnull s) {
        struct arith_cmd * arith = stalloc(s, sizeof(struct arith_cmd));
        WORD_LIST_T ** tail      = &arith->exp;
        int depth                = 0;

        memset(arith, 0, sizeof(*arith));
        for (;;) {
                TOKEN_T * t = lex1(in, ctx, h, 0, s);
                if (t->type == TOK_EOF) {
                        syntax_fail();
                        break;
                }
                if (t->type == TOK_LPAREN) {
                        depth++;
                } else if (t->type == TOK_RPAREN) {
                        if (depth > 0) {
                                depth--;
                        } else {
                                TOKEN_T * t2 = lex1(in, ctx, h, 0, s);
                                if (t2->type != TOK_RPAREN) syntax_fail();
                                break;
                        }
                }
                WORD_LIST_T * node = stalloc(s, sizeof(WORD_LIST_T));
                memset(node, 0, sizeof(*node));
                if (t->type == TOK_WORD) {
                        node->word = t->data.word;
                } else {
                        node->word.elements = heredoc_literal(
                            s, t->start, (size_t)(t->end - t->start));
                }
                *tail = node;
                tail  = &node->next;
        }
        COMMAND_T * c = cmd_new(CMD_ARITH, s);
        c->body.arith = arith;
        return c;
}

/* ── parse_main ── */

COMMAND_T * nullable parse_main(INPUT * nonnull in,
                                TOKEN_T * nonnull ctx,
                                STAREA_T * nonnull st) {
        size_t h              = 0;
        HEREDOC_FRAME_T frame = {0};
        memset(ctx, 0, sizeof(TOKEN_T) * 5);
        frame.prev    = heredoc_frame;
        heredoc_frame = &frame;
        COMMAND_T * r = parse_inputunit(in, ctx, &h, st);
        heredoc_consume(in, st); /* EOF without a trailing newline */
        heredoc_frame = frame.prev;
        return syntax_error ? NULL : r;
}
