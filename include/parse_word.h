/* vim: set ft=c ts=8 sw=8 sts=8 et: */
#ifndef SH_PARSE_WORD_H
#define SH_PARSE_WORD_H

#include "selshgeneral.h"
#include "parse_main.h"

WORD_T * nullable parse_word(INPUT * nonnull in,
                             TOKEN_T * nonnull ctx,
                             STAREA_T * nonnull st);

/* Heredoc body: quotes are literal; only $, \ and ` are special. */
WORD_T * nullable parse_heredoc_word(INPUT * nonnull in, STAREA_T * nonnull st);

/* Arithmetic text: only $ and backquote expansions are special. */
WORD_T * nullable parse_arith_word(INPUT * nonnull in, STAREA_T * nonnull st);

bool parse_word_had_error(void);
void parse_word_clear_error(void);

#endif /* SH_PARSE_WORD_H */
