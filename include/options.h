/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_OPTIONS_H
#define SH_OPTIONS_H

#include "selshgeneral.h"

typedef enum option_id {
        OPT_LINEEDIT,
        OPT_COMPLETE,
        OPT_COMPLETE_COMMAND,
        OPT_COMPLETE_PATH,
        OPT_COMPLETE_VAR,
        OPT_COMPLETE_MENU,
        OPT_COMPLETE_FUZZY,
        OPT_COMPLETE_CASE,
        OPT_AUTOSUGGEST,
        OPT_AUTOSUGGEST_HISTORY,
        OPT_HIGHLIGHT,
        OPT_HIGHLIGHT_COMMAND,
        OPT_HIGHLIGHT_STRING,
        OPT_HIGHLIGHT_VAR,
        OPT_HIGHLIGHT_REDIR,
        OPT_HIGHLIGHT_ERROR,
        OPT_HISTORY,
        OPT_HISTSEARCH,
        OPT_VIM,
        OPT_COUNT
} OPTION_ID;

bool option_get(OPTION_ID id);
void option_set(OPTION_ID id, bool value);
const char * option_name(OPTION_ID id);
bool option_by_name(const char * name, OPTION_ID * out);
void option_print(bool enabled_only);

#endif /* SH_OPTIONS_H */
