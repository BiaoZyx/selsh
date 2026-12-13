/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_LINEEDIT_H
#define SH_LINEEDIT_H

#include "evilgeneral.h"

/* Read one line with editing, completion, suggestions and highlighting.
   Returns a malloc'ed line without the newline, or NULL on EOF. */
char * nullable evil_readline(const char * nonnull prompt);

/* Like evil_readline, but starts the edit buffer with `initial` (read -e -i). */
char * nullable evil_readline_initial(const char * nonnull prompt,
                                      const char * nonnull initial);

/* History access for the fc builtin. */
size_t evil_history_count(void);
const char * nullable evil_history_at(size_t index);
void evil_history_push(const char * nonnull line);
void evil_history_clear(void);
bool evil_history_delete(size_t index);
void evil_history_write_file(const char * nonnull path);
size_t evil_history_read_file(const char * nonnull path);

#endif /* SH_LINEEDIT_H */
