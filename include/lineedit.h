/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_LINEEDIT_H
#define SH_LINEEDIT_H

#include "selshgeneral.h"

/* Read one line with editing, completion, suggestions and highlighting.
   Returns a malloc'ed line without the newline, or NULL on EOF. */
char * nullable selsh_readline(const char * nonnull prompt);

/* Like selsh_readline, but starts the edit buffer with `initial` (read -e -i). */
char * nullable selsh_readline_initial(const char * nonnull prompt,
                                      const char * nonnull initial);

/* History access for the fc builtin. */
size_t selsh_history_count(void);
const char * nullable selsh_history_at(size_t index);
void selsh_history_push(const char * nonnull line);
void selsh_history_clear(void);
bool selsh_history_delete(size_t index);
void selsh_history_write_file(const char * nonnull path);
size_t selsh_history_read_file(const char * nonnull path);

#endif /* SH_LINEEDIT_H */
