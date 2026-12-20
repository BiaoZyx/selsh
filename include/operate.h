/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_OPERATE_H
#define SH_OPERATE_H

#include "operation.h"

/* Execute one parsed command tree. Returns a shell exit status. */
int selsh_operate(COMMAND_T * nullable command);

/* Parse and execute one source string in the persistent shell arena. */
int selsh_run_string(const char * nonnull source);

/* Set $0 and positional parameters ($1...). Pointers must outlive the shell. */
void selsh_set_args(const char * arg0, int argc, char * const argv[]);

/* True once an `exit` builtin has run. */
bool selsh_exit_requested(void);

/* Release session arena and function definitions. */
int selsh_shutdown(void);

/* Read a shopt option (false when unknown). */
bool selsh_shopt_get(const char *name);

/* Programmable completion for a command line; returns false when no spec. */
bool selsh_complete_spec(const char *line, size_t cursor,
                        bool (*emit)(const char *name, void *arg), void *arg);

/* Whether the current programmable completion requested nospace. */
bool selsh_completion_nospace(void);

/* Custom key binding set by `bind -x`; NULL when unbound. */
const char * selsh_binding_lookup(int key);

/* Expand PS1/PS2 (backslash escapes and promptvars). Caller frees. */
char * selsh_expand_prompt(const char * text);

/* Shell is interactive (-i, or no -c/script and stdin is a terminal). */
void selsh_set_interactive(bool value);
bool selsh_is_interactive(void);

/* Apply command-line options (-e, -u, -x, -o name, ...). */
bool selsh_set_option_by_flag(char flag, bool enable);
bool selsh_set_option_by_name(const char * name, bool enable);

/* Set up terminal job control when running interactively. */
void selsh_init_interactive(void);

/* Whether the interactive shell should ignore EOF (set -o ignoreeof). */
bool selsh_option_ignoreeof(void);
bool selsh_option_vi_mode(void);

/* readline settings applied via bind "set ..." */
bool selsh_rl_completion_ignore_case(void);
bool selsh_rl_show_all_if_ambiguous(void);
int selsh_rl_bell_style(void);

/* Emit command-name completion candidates (builtins, functions, PATH). */
void selsh_complete_command(const char * prefix,
                           bool (*emit)(const char * name, void * arg),
                           void * arg);

#endif /* SH_OPERATE_H */
