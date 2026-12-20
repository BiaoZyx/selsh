/* vim: set ft=c ts=8 sw=8 sts=8 et: */
#include "parse_word.h"
#include "selshgeneral.h"
#include <string.h>

static bool word_error;

enum { WORD_NORMAL, WORD_HEREDOC, WORD_PARAM, WORD_PARAM_DQ, WORD_ARITH };

bool parse_word_had_error(void) {
        return word_error;
}
void parse_word_clear_error(void) {
        word_error = false;
}

static bool is_sep(char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '|' || c == '&' ||
               c == ';' || c == '(' || c == ')' || c == '<' || c == '>';
}

static WE_T * nonnull we_alloc(STAREA_T * nonnull st, WE_TYPE type) {
        WE_T * we = stalloc(st, sizeof(WE_T));
        memset(we, 0, sizeof(WE_T));
        we->type = type;
        return we;
}

static WE_T * nonnull we_literal(STAREA_T * nonnull st,
                                 const char * nonnull start,
                                 size_t len) {
        WE_T * we = we_alloc(st, WE_LITERAL);
        char * s  = stalloc(st, len + 1);
        memcpy(s, start, len);
        s[len]           = '\0';
        we->data.literal = s;
        return we;
}

static void we_append(WE_T * nullable * nonnull tail, WE_T * nonnull we) {
        we->next = NULL;
        *tail    = we;
}

/* skip ${}, handling nested quotes/braces */
static bool skip_param(INPUT * nonnull in) {
        int depth = 1;
        bool dq   = false;
        while (in->cursor < in->end && depth > 0) {
                char c = *in->cursor++;
                if (c == '\\' && in->cursor < in->end) {
                        in->cursor++;
                        continue;
                }
                if (c == '\'') {
                        while (in->cursor < in->end && *in->cursor != '\'')
                                in->cursor++;
                        if (in->cursor < in->end) in->cursor++;
                        continue;
                }
                if (c == '"') {
                        dq = !dq;
                        continue;
                }
                if (!dq) {
                        if (c == '{') depth++;
                        if (c == '}') depth--;
                }
        }
        return depth == 0;
}

/* read a NAME char: [a-zA-Z_][a-zA-Z0-9_]* */
static const char * nonnull read_name(const char * nonnull start,
                                      const char * nonnull end) {
        const char * p = start;
        if (p >= end) return p;
        if (*p != '_' &&
            !((unsigned char)*p >= 'a' && (unsigned char)*p <= 'z') &&
            !((unsigned char)*p >= 'A' && (unsigned char)*p <= 'Z'))
                return p;
        p++;
        while (p < end) {
                char c = *p;
                if (c == '_' ||
                    ((unsigned char)c >= 'a' && (unsigned char)c <= 'z') ||
                    ((unsigned char)c >= 'A' && (unsigned char)c <= 'Z') ||
                    ((unsigned char)c >= '0' && (unsigned char)c <= '9'))
                        p++;
                else
                        break;
        }
        return p;
}

static int ansi_hex(int ch) {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
}

static size_t ansi_utf8(char * out, unsigned long cp) {
        if (cp < 0x80) {
                out[0] = (char)cp;
                return 1;
        }
        if (cp < 0x800) {
                out[0] = (char)(0xC0 | (cp >> 6));
                out[1] = (char)(0x80 | (cp & 0x3F));
                return 2;
        }
        if (cp < 0x10000) {
                out[0] = (char)(0xE0 | (cp >> 12));
                out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[2] = (char)(0x80 | (cp & 0x3F));
                return 3;
        }
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
}

static size_t ansi_c_decode(const char * start, const char * end, char * out) {
        size_t n       = 0;
        const char * p = start;
        while (p < end) {
                if (*p != '\\') {
                        out[n++] = *p++;
                        continue;
                }
                p++;
                if (p >= end) {
                        out[n++] = '\\';
                        break;
                }
                char c = *p++;
                switch (c) {
                case 'a':
                        out[n++] = '\a';
                        break;
                case 'b':
                        out[n++] = '\b';
                        break;
                case 'e':
                        out[n++] = 27;
                        break;
                case 'f':
                        out[n++] = '\f';
                        break;
                case 'n':
                        out[n++] = '\n';
                        break;
                case 'r':
                        out[n++] = '\r';
                        break;
                case 't':
                        out[n++] = '\t';
                        break;
                case 'v':
                        out[n++] = '\v';
                        break;
                case '\\':
                        out[n++] = '\\';
                        break;
                case '\'':
                        out[n++] = '\'';
                        break;
                case '"':
                        out[n++] = '"';
                        break;
                case '?':
                        out[n++] = '?';
                        break;
                case 'c':
                        if (p < end) {
                                char ctrl = *p++;
                                out[n++]  = (char)(ctrl & 0x1f);
                        }
                        break;
                case 'x': {
                        int value = 0, digits = 0;
                        while (digits < 2 && p < end &&
                               ansi_hex((unsigned char)*p) >= 0) {
                                value =
                                    value * 16 + ansi_hex((unsigned char)*p++);
                                digits++;
                        }
                        if (digits == 0) {
                                out[n++] = '\\';
                                out[n++] = 'x';
                        } else
                                out[n++] = (char)value;
                        break;
                }
                case 'u':
                case 'U': {
                        int max_digits      = c == 'u' ? 4 : 8;
                        unsigned long value = 0;
                        int digits          = 0;
                        while (digits < max_digits && p < end &&
                               ansi_hex((unsigned char)*p) >= 0) {
                                value = value * 16 + (unsigned long)ansi_hex(
                                                         (unsigned char)*p++);
                                digits++;
                        }
                        if (digits == 0) {
                                out[n++] = '\\';
                                out[n++] = c;
                        } else
                                n += ansi_utf8(out + n, value);
                        break;
                }
                default:
                        if (c >= '0' && c <= '7') {
                                int value = c - '0', digits = 1;
                                while (digits < 3 && p < end && *p >= '0' &&
                                       *p <= '7') {
                                        value = value * 8 + (*p++ - '0');
                                        digits++;
                                }
                                out[n++] = (char)value;
                        } else {
                                out[n++] = '\\';
                                out[n++] = c;
                        }
                        break;
                }
        }
        return n;
}

static WORD_T * nullable parse_word_mode(INPUT * nonnull in,
                                         TOKEN_T * nonnull ctx,
                                         STAREA_T * nonnull st,
                                         int mode,
                                         bool tilde_boundaries) {
        (void)ctx;
        bool heredoc  = mode == WORD_HEREDOC;
        WORD_T * word = stalloc(st, sizeof(WORD_T));
        memset(word, 0, sizeof(WORD_T));
        WE_T * nullable * tail                = &word->elements;
        bool in_quote                         = false;
        bool word_start                       = true;
        bool tilde_prefix                     = true;
        bool assignment_word                  = false;
        WE_T * nullable * nullable quote_tail = NULL;

        if (mode == WORD_NORMAL || tilde_boundaries) {
                const char * name_end = read_name(in->cursor, in->end);
                if (tilde_boundaries ||
                    (name_end > in->cursor && name_end < in->end &&
                     *name_end == '='))
                        assignment_word = true;
        }

        while (in->cursor < in->end) {
                char c = *in->cursor;

                if (c == '\'' || c == '"' || c == '\\')
                        word->flags |= WE_F_QUOTED;

                /* unquoted separator → word end */
                bool process_sub = (c == '<' || c == '>') &&
                                   in->cursor + 1 < in->end &&
                                   in->cursor[1] == '(';
                if (!in_quote) {
                        bool extglob_group =
                            c == '(' && selsh_shopt_get("extglob")
                            && in->cursor > in->source
                            && strchr("@?*+!", in->cursor[-1]) != NULL;
                        if (!process_sub && !extglob_group && mode == WORD_NORMAL
                            && is_sep(c))
                                break;
                        if ((mode == WORD_PARAM || mode == WORD_PARAM_DQ) &&
                            (c == ' ' || c == '\t' || c == '\n'))
                                break;
                }

                if (assignment_word && (c == '=' || c == ':')) {
                        WE_T * separator = we_literal(st, in->cursor, 1);
                        in->cursor++;
                        we_append(tail, separator);
                        tail         = &separator->next;
                        tilde_prefix = true;
                        word_start   = false;
                        continue;
                }

                if (mode == WORD_ARITH && c != '$' && c != '`') {
                        const char * literal_start = in->cursor;
                        while (in->cursor < in->end && *in->cursor != '$' &&
                               *in->cursor != '`')
                                in->cursor++;
                        WE_T * literal =
                            we_literal(st,
                                       literal_start,
                                       (size_t)(in->cursor - literal_start));
                        we_append(tail, literal);
                        tail       = &literal->next;
                        word_start = false;
                        continue;
                }

                if (!in_quote && !heredoc && mode == WORD_NORMAL && c == '('
                    && in->cursor > in->source && strchr("@?*+!", in->cursor[-1]) != NULL
                    && selsh_shopt_get("extglob")) {
                        const char *start = in->cursor;
                        int depth = 0;
                        while (in->cursor < in->end) {
                                if (*in->cursor == '(') depth++;
                                else if (*in->cursor == ')') {
                                        depth--;
                                        in->cursor++;
                                        if (depth == 0) break;
                                        continue;
                                }
                                in->cursor++;
                        }
                        WE_T *literal = we_literal(st, start, (size_t)(in->cursor - start));
                        we_append(tail, literal);
                        tail = &literal->next;
                        word_start = false;
                        tilde_prefix = false;
                        continue;
                }
                WE_T * we         = NULL;
                bool force_quoted = false;

                switch (c) {
                case '\\': {
                        if (heredoc) {
                                in->cursor++;
                                if (in->cursor >= in->end) {
                                        we = we_literal(st, "\\", 1);
                                        break;
                                }
                                char hc = *in->cursor;
                                if (hc == '\n') {
                                        in->cursor++; /* line continuation */
                                        break;
                                }
                                if (hc == '$' || hc == '`' || hc == '\\') {
                                        we = we_literal(st, in->cursor, 1);
                                        in->cursor++;
                                        break;
                                }
                                we = we_literal(st, "\\", 1);
                                break;
                        }
                        in->cursor++;
                        if (in->cursor >= in->end) {
                                we           = we_literal(st, "\\", 1);
                                force_quoted = true;
                                break;
                        }
                        char escaped = *in->cursor;
                        if (escaped == '\n') {
                                in->cursor++; /* line continuation */
                                break;
                        }
                        if (in_quote && escaped != '$' && escaped != '`' &&
                            escaped != '"' && escaped != '\\') {
                                we           = we_literal(st, "\\", 1);
                                force_quoted = true;
                                break;
                        }
                        we           = we_literal(st, in->cursor, 1);
                        force_quoted = true;
                        in->cursor++;
                        break;
                }

                case '\'': {
                        if (mode == WORD_PARAM_DQ) {
                                we = we_literal(st, in->cursor, 1);
                                in->cursor++;
                                break;
                        }
                        if (heredoc) {
                                we = we_literal(st, in->cursor, 1);
                                in->cursor++;
                                break;
                        }
                        in->cursor++;
                        if (!in_quote) {
                                const char * s = in->cursor;
                                while (in->cursor < in->end &&
                                       *in->cursor != '\'')
                                        in->cursor++;
                                we = we_literal(st, s, in->cursor - s);
                                if (in->cursor < in->end)
                                        in->cursor++; /* skip ' */
                                else
                                        word_error = true;
                                we->flags |= WE_F_QUOTED;
                        } else {
                                we = we_literal(st, "'", 1);
                        }
                        break;
                }

                case '"': {
                        if (heredoc) {
                                we = we_literal(st, in->cursor, 1);
                                in->cursor++;
                                break;
                        }
                        in->cursor++;
                        if (!in_quote) {
                                quote_tail = tail; /* remember where this quoted
                                                      section starts */
                        } else if (tail == quote_tail) {
                                /* "" contributes an explicit empty field. */
                                WE_T * empty = we_literal(st, "", 0);
                                empty->flags |= WE_F_QUOTED;
                                we_append(tail, empty);
                                tail = &empty->next;
                        }
                        in_quote = !in_quote;
                        continue;
                }

                case '$': {
                        in->cursor++;
                        if (in->cursor >= in->end) {
                                we = we_literal(st, "$", 1);
                                break;
                        }
                        switch (*in->cursor) {
                        case '\'':
                                if (!in_quote) {
                                        in->cursor++;
                                        const char * ansi_start = in->cursor;
                                        while (in->cursor < in->end &&
                                               *in->cursor != '\'') {
                                                if (*in->cursor == '\\' &&
                                                    in->cursor + 1 < in->end)
                                                        in->cursor += 2;
                                                else
                                                        in->cursor++;
                                        }
                                        const char * ansi_end = in->cursor;
                                        if (in->cursor < in->end)
                                                in->cursor++;
                                        else
                                                word_error = true;
                                        char * decoded = malloc(
                                            (size_t)(ansi_end - ansi_start) +
                                            1);
                                        size_t decoded_len = ansi_c_decode(
                                            ansi_start, ansi_end, decoded);
                                        we = we_literal(
                                            st, decoded, decoded_len);
                                        we->flags |= WE_F_QUOTED;
                                        free(decoded);
                                        break;
                                }
                                /* inside double quotes: $' is not ANSI-C
                                 * quoting */
                                we = we_literal(st, "$", 1);
                                break;
                        case '"':
                                if (!in_quote) {
                                        /* $"..." is a translated double-quoted
                                         * string; drop the $. */
                                        break;
                                }
                                we = we_literal(st, "$", 1);
                                break;
                        case '(': {
                                in->cursor++;
                                if (in->cursor < in->end &&
                                    *in->cursor == '(') {
                                        /* $(( arith )) */
                                        in->cursor++;
                                        const char * as = in->cursor;
                                        const char * ae = NULL;
                                        int d           = 0;
                                        while (in->cursor < in->end) {
                                                char ac = *in->cursor++;
                                                if (ac == '(') d++;
                                                if (ac == ')') {
                                                        if (d == 0) {
                                                                ae =
                                                                    in->cursor -
                                                                    1;
                                                                break;
                                                        }
                                                        d--;
                                                }
                                        }
                                        if (in->cursor < in->end)
                                                in->cursor++; /* skip 2nd ) */
                                        we = we_alloc(st, WE_ARITH);
                                        if (ae != NULL) {
                                                while (as < ae && (*as == ' ' ||
                                                                   *as == '\t'))
                                                        as++;
                                                while (ae > as &&
                                                       (ae[-1] == ' ' ||
                                                        ae[-1] == '\t'))
                                                        ae--;
                                                we->data.arith = we_literal(
                                                    st, as, (size_t)(ae - as));
                                        }
                                } else {
                                        /* $( cmdsubst ): let the recursive
                                         * parser find the closing ) */
                                        const char * cs = in->cursor;
                                        we          = we_alloc(st, WE_CMDSUBST);
                                        INPUT inner = {.source = cs,
                                                       .cursor = cs,
                                                       .end    = in->end};
                                        TOKEN_T ictx[5];
                                        COMMAND_T * inner_cmd =
                                            parse_main(&inner, ictx, st);
                                        const char * close = inner.cursor;
                                        for (;;) {
                                                while (close < in->end &&
                                                       (*close == ' ' ||
                                                        *close == '\t' ||
                                                        *close == '\n'))
                                                        close++;
                                                if (close < in->end &&
                                                    *close == '#') {
                                                        while (close <
                                                                   in->end &&
                                                               *close != '\n')
                                                                close++;
                                                        continue;
                                                }
                                                break;
                                        }
                                        if (close < in->end && *close == ')') {
                                                we->data.cmd = inner_cmd;
                                                in->cursor   = close + 1;
                                        } else {
                                                word_error = true;
                                                in->cursor = in->end;
                                        }
                                }
                                break;
                        }
                        case '{': {
                                /* ${param}, ${#param}, ${param:-word},
                                 * ${param#pattern}, ... */
                                const char * interior_start;
                                const char * interior_end;
                                const char * p;
                                const char * name_start;
                                const char * name_end;
                                WORD_T * wname;

                                in->cursor++; /* { */
                                interior_start = in->cursor;
                                if (!skip_param(
                                        in)) { /* advances past matching } */
                                        word_error   = true;
                                        interior_end = in->cursor;
                                } else {
                                        interior_end = in->cursor - 1;
                                }
                                if (interior_end < interior_start)
                                        interior_end = interior_start;

                                we         = we_alloc(st, WE_VAR);
                                we->sub_op = V_NONE;
                                p          = interior_start;

                                bool bang = false;
                                if (p + 1 < interior_end && *p == '!' &&
                                    p[1] != '}') {
                                        bang = true;
                                        p++;
                                }
                                if (p < interior_end && *p == '#' &&
                                    p + 1 < interior_end) {
                                        we->sub_op = V_LEN;
                                        p++;
                                }
                                name_start = p;
                                if (p < interior_end &&
                                    (isalpha((unsigned char)*p) || *p == '_')) {
                                        p++;
                                        while (p < interior_end &&
                                               (isalnum((unsigned char)*p) ||
                                                *p == '_'))
                                                p++;
                                } else if (p < interior_end) {
                                        p++; /* one-character special parameter
                                              */
                                }
                                name_end = p;
                                if (name_end == name_start) word_error = true;

                                wname = stalloc(st, sizeof(WORD_T));
                                memset(wname, 0, sizeof(WORD_T));
                                if (name_end > name_start)
                                        wname->elements = we_literal(
                                            st,
                                            name_start,
                                            (size_t)(name_end - name_start));

                                bool have_subscript = false;
                                if (p < interior_end && *p == '[') {
                                        const char * sub_start = p + 1;
                                        const char * sub_end   = sub_start;
                                        int level              = 0;
                                        while (sub_end < interior_end) {
                                                if (*sub_end == '[')
                                                        level++;
                                                else if (*sub_end == ']') {
                                                        if (level == 0) break;
                                                        level--;
                                                }
                                                sub_end++;
                                        }
                                        if (sub_end >= interior_end) {
                                                word_error = true;
                                        } else {
                                                WORD_LIST_T * node = stalloc(
                                                    st, sizeof(WORD_LIST_T));
                                                memset(node, 0, sizeof(*node));
                                                if (sub_end > sub_start)
                                                        node->word
                                                            .elements = we_literal(
                                                            st,
                                                            sub_start,
                                                            (size_t)(sub_end -
                                                                     sub_start));
                                                we->data.var_word.name = *wname;
                                                we->data.var_word.words = node;
                                                we->sub_op = we->sub_op == V_LEN
                                                                 ? V_ARRAY_LEN
                                                                 : V_ARRAY;
                                                have_subscript = true;
                                                p              = sub_end + 1;
                                                if (p < interior_end && *p == ':') {
                                                        we->data.var_pair.name = *wname;
                                                        we->data.var_pair.a = node->word.elements;
                                                        we->data.var_pair.b = we_literal(
                                                            st, p + 1,
                                                            (size_t)(interior_end - p - 1));
                                                        we->sub_op = V_ARRAY_SLICE;
                                                        p = interior_end;
                                                } else if (p < interior_end) {
                                                        word_error =
                                                            true; /* operators
                                                                     on elements
                                                                     later */
                                                        p = interior_end;
                                                }
                                        }
                                }

                                bool substring = false;
                                if (!have_subscript && p < interior_end &&
                                    *p == ':' &&
                                    (p + 1 >= interior_end ||
                                     strchr("-=?+", p[1]) == NULL)) {
                                        const char * offset_start = p + 1;
                                        const char * colon2 =
                                            memchr(offset_start,
                                                   ':',
                                                   (size_t)(interior_end -
                                                            offset_start));
                                        const char * offset_end =
                                            colon2 == NULL ? interior_end
                                                           : colon2;
                                        we->data.var_pair.name = *wname;
                                        we->data.var_pair.a =
                                            we_literal(st,
                                                       offset_start,
                                                       (size_t)(offset_end -
                                                                offset_start));
                                        we->data.var_pair.b =
                                            colon2 == NULL
                                                ? NULL
                                                : we_literal(
                                                      st,
                                                      colon2 + 1,
                                                      (size_t)(interior_end -
                                                               colon2 - 1));
                                        we->sub_op = V_SUBSTR;
                                        substring  = true;
                                        p          = interior_end;
                                }

                                bool case_sub = false;
                                if (!have_subscript && !substring && p < interior_end
                                    && (*p == '^' || *p == ',')) {
                                        bool upper = *p == '^';
                                        p++;
                                        bool all = false;
                                        if (p < interior_end && (*p == '^' || *p == ',')) {
                                                all = true;
                                                p++;
                                        }
                                        we->sub_op = V_CASE;
                                        we->data.var_word.name = *wname;
                                        we->data.var_word.words = NULL;
                                        if (p < interior_end) {
                                                WORD_LIST_T * node =
                                                    stalloc(st, sizeof(WORD_LIST_T));
                                                memset(node, 0, sizeof(*node));
                                                node->word.elements = we_literal(
                                                    st, p, (size_t)(interior_end - p));
                                                we->data.var_word.words = node;
                                                p = interior_end;
                                        }
                                        if (all)
                                                we->flags |= (WE_FLAGS)WE_F_PARAM_LONG;
                                        if (upper)
                                                we->flags |= (WE_FLAGS)WE_F_CASE_UPPER;
                                        case_sub = true;
                                        p = interior_end;
                                }

                                bool prefix_names = false;
                if (bang && !have_subscript && p < interior_end
                    && (*p == '*' || *p == '@') && p + 1 == interior_end) {
                        we->sub_op = V_PREFIX_NAMES;
                        we->data.var_word.name = *wname;
                        WORD_LIST_T *node = stalloc(st, sizeof(WORD_LIST_T));
                        memset(node, 0, sizeof(*node));
                        node->word.elements = we_literal(st, p, 1);
                        we->data.var_word.words = node;
                        prefix_names = true;
                        p = interior_end;
                }

                bool transform = false;
                                if (!have_subscript && !substring && !case_sub && p < interior_end
                                    && *p == '@' && p + 1 < interior_end) {
                                        we->sub_op = V_TRANSFORM;
                                        we->data.var_word.name = *wname;
                                        WORD_LIST_T *node = stalloc(st, sizeof(WORD_LIST_T));
                                        memset(node, 0, sizeof(*node));
                                        node->word.elements = we_literal(st, p + 1, 1);
                                        we->data.var_word.words = node;
                                        transform = true;
                                        p = interior_end;
                                }

                                bool patsubst = false;
                                if (!have_subscript && !substring &&
                                    p < interior_end && *p == '/') {
                                        p++;
                                        bool global = false;
                                        if (p < interior_end && *p == '/') {
                                                global = true;
                                                p++;
                                        }
                                        we->sub_op             = V_PATSUBST;
                                        we->data.var_word.name = *wname;
                                        WORD_LIST_T * node =
                                            stalloc(st, sizeof(WORD_LIST_T));
                                        memset(node, 0, sizeof(*node));
                                        node->word.elements = we_literal(
                                            st, p, (size_t)(interior_end - p));
                                        we->data.var_word.words = node;
                                        if (global)
                                                we->flags |=
                                                    (WE_FLAGS)WE_F_PARAM_LONG;
                                        patsubst = true;
                                        p        = interior_end;
                                }

                                if (have_subscript || substring || patsubst || case_sub || transform || prefix_names) {
                                        /* stored in the union above */
                                } else if (p < interior_end) {
                                        bool colon = false;
                                        char op;
                                        VAR_SUBOP sub = V_NONE;
                                        if (*p == ':') {
                                                colon = true;
                                                p++;
                                        }
                                        op = p < interior_end ? *p : '\0';
                                        switch (op) {
                                        case '-':
                                                sub = V_DEFAULT;
                                                break;
                                        case '=':
                                                sub = V_ASSIGN;
                                                break;
                                        case '?':
                                                sub = V_ERROR;
                                                break;
                                        case '+':
                                                sub = V_ALT;
                                                break;
                                        case '#':
                                                sub = V_PREFIX;
                                                p++;
                                                if (p < interior_end &&
                                                    *p == '#') {
                                                        we->flags |= (WE_FLAGS)
                                                            WE_F_PARAM_LONG;
                                                        p++;
                                                }
                                                break;
                                        case '%':
                                                sub = V_SUFFIX;
                                                p++;
                                                if (p < interior_end &&
                                                    *p == '%') {
                                                        we->flags |= (WE_FLAGS)
                                                            WE_F_PARAM_LONG;
                                                        p++;
                                                }
                                                break;
                                        case '/':
                                                sub = V_PATSUBST;
                                                break;
                                        case '[':
                                                sub = V_SUBSTR;
                                                break;
                                        default:
                                                word_error = true;
                                                sub        = V_NONE;
                                                break;
                                        }
                                        if (sub != V_NONE) {
                                                const char * operand_start;
                                                const char * operand_end =
                                                    interior_end;

                                                if (op != '#' && op != '%' &&
                                                    p < interior_end)
                                                        p++; /* skip the
                                                                operator */

                                                operand_start = p;
                                                if (colon)
                                                        we->flags |= (WE_FLAGS)
                                                            WE_F_PARAM_COLON;
                                                we->sub_op             = sub;
                                                we->data.var_word.name = *wname;
                                                we->data.var_word.words = NULL;
                                                if (operand_end >
                                                    operand_start) {
                                                        INPUT sub_in = {
                                                            .source =
                                                                operand_start,
                                                            .cursor =
                                                                operand_start,
                                                            .end = operand_end};
                                                        TOKEN_T sub_ctx[5];
                                                        WORD_LIST_T **
                                                            tail_words =
                                                                &we->data
                                                                     .var_word
                                                                     .words;
                                                        while (sub_in.cursor <
                                                               sub_in.end) {
                                                                while (
                                                                    sub_in.cursor <
                                                                        sub_in
                                                                            .end &&
                                                                    (*sub_in.cursor ==
                                                                         ' ' ||
                                                                     *sub_in.cursor ==
                                                                         '\t' ||
                                                                     *sub_in.cursor ==
                                                                         '\n'))
                                                                        sub_in
                                                                            .cursor++;
                                                                if (sub_in
                                                                        .cursor >=
                                                                    sub_in.end)
                                                                        break;
                                                                WORD_T * operand =
                                                                    parse_word_mode(
                                                                        &sub_in,
                                                                        sub_ctx,
                                                                        st,
                                                                        in_quote
                                                                            ? WORD_PARAM_DQ
                                                                            : WORD_PARAM,
                                                                        assignment_word);
                                                                WORD_LIST_T *
                                                                    node = stalloc(
                                                                        st,
                                                                        sizeof(
                                                                            WORD_LIST_T));
                                                                node->word =
                                                                    *operand;
                                                                node->next =
                                                                    NULL;
                                                                *tail_words =
                                                                    node;
                                                                tail_words =
                                                                    &node->next;
                                                        }
                                                }
                                        } else {
                                                we->sub_op = V_NONE;
                                                we->data.var_simple.name =
                                                    *wname;
                                        }
                                } else {
                                        we->data.var_simple.name = *wname;
                                }
                                if (bang) {
                                        if (have_subscript)
                                                we->sub_op = V_ARRAY_KEYS;
                                                else if (!prefix_names)
                                                        we->sub_op = V_INDIRECT;
                                }
                                break;
                        }
                        default: {
                                /* $name or a one-character special parameter */
                                const char * ns = in->cursor;
                                const char * ne = read_name(ns, in->end);
                                bool special =
                                    *in->cursor == '?' || *in->cursor == '#' ||
                                    *in->cursor == '$' || *in->cursor == '@' ||
                                    *in->cursor == '*' || *in->cursor == '!' ||
                                    *in->cursor == '-' ||
                                    (*in->cursor >= '0' && *in->cursor <= '9');
                                if (ne > ns || special) {
                                        if (ne == ns)
                                                ne = in->cursor +
                                                     1; /* $?, $$, $1, $@ ... */
                                        we         = we_alloc(st, WE_VAR);
                                        we->sub_op = V_NONE;
                                        WORD_T * wname =
                                            stalloc(st, sizeof(WORD_T));
                                        memset(wname, 0, sizeof(WORD_T));
                                        wname->elements =
                                            we_literal(st, ns, ne - ns);
                                        we->data.var_simple.name = *wname;
                                        in->cursor               = ne;
                                } else {
                                        we = we_literal(st, "$", 1);
                                }
                                break;
                        }
                        }
                        break;
                }

                case '`': {
                        in->cursor++;
                        const char * cs = in->cursor;
                        while (in->cursor < in->end && *in->cursor != '`') {
                                if (*in->cursor == '\\' &&
                                    in->cursor + 1 < in->end)
                                        in->cursor += 2;
                                else
                                        in->cursor++;
                        }
                        const char * ce = in->cursor;
                        if (in->cursor < in->end)
                                in->cursor++;
                        else
                                word_error = true;
                        we = we_alloc(st, WE_CMDSUBST);
                        if (ce > cs) {
                                /* Backquote quoting: backslash is special only
                                 * before $, ` and \. */
                                char * copy =
                                    stalloc(st, (size_t)(ce - cs) + 1);
                                size_t n = 0;
                                for (const char * q = cs; q < ce;) {
                                        if (*q == '\\' && q + 1 < ce &&
                                            (q[1] == '$' || q[1] == '`' ||
                                             q[1] == '\\' ||
                                             (in_quote && q[1] == '"'))) {
                                                copy[n++] = q[1];
                                                q += 2;
                                        } else {
                                                copy[n++] = *q++;
                                        }
                                }
                                copy[n]     = '\0';
                                INPUT inner = {.source = copy,
                                               .cursor = copy,
                                               .end    = copy + n};
                                TOKEN_T ictx[5];
                                we->data.cmd = parse_main(&inner, ictx, st);
                        }
                        break;
                }

                case '~': {
                        if ((word_start || tilde_prefix) && !in_quote &&
                            !heredoc && mode != WORD_ARITH) {
                                in->cursor++;
                                char *candidate =
                                    stalloc(st, (size_t)(in->end - in->cursor) + 1);
                                size_t n = 0;
                                const char *q = in->cursor;
                                while (q < in->end && *q != '/' &&
                                       !(assignment_word && *q == ':')) {
                                        if (*q == '\\' && q + 1 < in->end) {
                                                candidate[n++] = q[1];
                                                q += 2;
                                                continue;
                                        }
                                        if (*q == '\'' || *q == '"') {
                                                char quote = *q++;
                                                while (q < in->end && *q != quote) {
                                                        if (quote == '"' && *q == '\\'
                                                            && q + 1 < in->end) {
                                                                q++;
                                                                candidate[n++] = *q++;
                                                        } else {
                                                                candidate[n++] = *q++;
                                                        }
                                                }
                                                if (q < in->end) q++;
                                                continue;
                                        }
                                        candidate[n++] = *q++;
                                }
                                candidate[n] = '\0';
                                we = we_alloc(st, WE_TILDE);
                                bool consume = true;
                                if (n == 0) {
                                        we->data.prefix = NULL;
                                } else if (strcmp(candidate, "+") == 0
                                           || strcmp(candidate, "-") == 0
                                           || getpwnam(candidate) != NULL) {
                                        we->data.prefix = candidate;
                                } else {
                                        consume = false;
                                }
                                if (consume) {
                                        in->cursor = q;
                                } else {
                                        we->type = WE_LITERAL;
                                        we->data.literal = "~";
                                }
                        } else {
                                in->cursor++;
                                we = we_literal(st, "~", 1);
                        }
                        break;
                }

                case '<':
                case '>': {
                        if (process_sub && !in_quote && !heredoc) {
                                bool input = c == '<';
                                in->cursor += 2; /* <( or >( */
                                const char * cs = in->cursor;
                                INPUT inner     = {
                                    .source = cs, .cursor = cs, .end = in->end};
                                TOKEN_T ictx[5];
                                COMMAND_T * inner_cmd =
                                    parse_main(&inner, ictx, st);
                                const char * close = inner.cursor;
                                for (;;) {
                                        while (close < in->end &&
                                               (*close == ' ' ||
                                                *close == '\t' ||
                                                *close == '\n'))
                                                close++;
                                        if (close < in->end && *close == '#') {
                                                while (close < in->end &&
                                                       *close != '\n')
                                                        close++;
                                                continue;
                                        }
                                        break;
                                }
                                if (close < in->end && *close == ')') {
                                        we = we_alloc(st, WE_PROCFIL);
                                        we->data.procsub.input = input;
                                        we->data.procsub.cmd   = inner_cmd;
                                        in->cursor             = close + 1;
                                } else {
                                        word_error = true;
                                        in->cursor = in->end;
                                }
                                break;
                        }
                        we = we_literal(st, in->cursor, 1);
                        in->cursor++;
                        break;
                }

                default: {
                        const char * s = in->cursor;
                        if (heredoc) {
                                while (in->cursor < in->end &&
                                       *in->cursor != '\\' &&
                                       *in->cursor != '$' && *in->cursor != '`')
                                        in->cursor++;
                        } else {
                                while (
                                    in->cursor < in->end &&
                                    (in_quote ||
                                     (mode == WORD_PARAM
                                          ? !(*in->cursor == ' ' ||
                                              *in->cursor == '\t' ||
                                              *in->cursor == '\n')
                                          : !is_sep(*in->cursor))) &&
                                    *in->cursor != '\\' && *in->cursor != '$' &&
                                    *in->cursor != '`' &&
                                    (mode == WORD_PARAM_DQ ||
                                     *in->cursor != '\'') &&
                                    *in->cursor != '"' &&
                                    (!(word_start || tilde_prefix) ||
                                     *in->cursor != '~') &&
                                    (!assignment_word || (*in->cursor != '=' &&
                                                          *in->cursor != ':')))
                                        in->cursor++;
                        }
                        if (in->cursor == s) {
                                /* Never spin on a character this branch cannot
                                 * consume. */
                                in->cursor++;
                        }
                        we = we_literal(st, s, in->cursor - s);
                        break;
                }
                }

                word_start   = false;
                tilde_prefix = false;
                if (we) {
                        if (in_quote || force_quoted) we->flags |= WE_F_QUOTED;
                        we_append(tail, we);
                        tail = &we->next;
                }
        }

        if (in_quote && !heredoc) word_error = true;
        return word;
}

WORD_T * nullable parse_word(INPUT * nonnull in,
                             TOKEN_T * nonnull ctx,
                             STAREA_T * nonnull st) {
        return parse_word_mode(in, ctx, st, WORD_NORMAL, false);
}

WORD_T * nullable parse_heredoc_word(INPUT * nonnull in,
                                     STAREA_T * nonnull st) {
        TOKEN_T ctx[5];
        memset(ctx, 0, sizeof(ctx));
        return parse_word_mode(in, ctx, st, WORD_HEREDOC, false);
}

WORD_T * nullable parse_arith_word(INPUT * nonnull in, STAREA_T * nonnull st) {
        TOKEN_T ctx[5];
        memset(ctx, 0, sizeof(ctx));
        return parse_word_mode(in, ctx, st, WORD_ARITH, false);
}
