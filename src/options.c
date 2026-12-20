/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#include "selshgeneral.h"

#include "options.h"

#include <string.h>

typedef struct {
        const char * name;
        bool value;
} OPTION_ENTRY_T;

static OPTION_ENTRY_T options[OPT_COUNT] = {
    [OPT_LINEEDIT]            = {"lineedit",            true },
    [OPT_COMPLETE]            = {"complete",            true },
    [OPT_COMPLETE_COMMAND]    = {"complete_command",    true },
    [OPT_COMPLETE_PATH]       = {"complete_path",       true },
    [OPT_COMPLETE_VAR]        = {"complete_var",        true },
    [OPT_COMPLETE_MENU]       = {"complete_menu",       true },
    [OPT_COMPLETE_FUZZY]      = {"complete_fuzzy",      false},
    [OPT_COMPLETE_CASE]       = {"complete_case",       false},
    [OPT_AUTOSUGGEST]         = {"autosuggest",         true },
    [OPT_AUTOSUGGEST_HISTORY] = {"autosuggest_history", true },
    [OPT_HIGHLIGHT]           = {"highlight",           true },
    [OPT_HIGHLIGHT_COMMAND]   = {"highlight_command",   true },
    [OPT_HIGHLIGHT_STRING]    = {"highlight_string",    true },
    [OPT_HIGHLIGHT_VAR]       = {"highlight_var",       true },
    [OPT_HIGHLIGHT_REDIR]     = {"highlight_redir",     true },
    [OPT_HIGHLIGHT_ERROR]     = {"highlight_error",     true },
    [OPT_HISTORY]             = {"history",             true },
    [OPT_HISTSEARCH]         = {"histsearch",           true },
    [OPT_VIM]                 = {"vim",                 false},
};

bool option_get(OPTION_ID id) {
        if (id < 0 || id >= OPT_COUNT) return false;
        return options[id].value;
}

void option_set(OPTION_ID id, bool value) {
        if (id >= 0 && id < OPT_COUNT) options[id].value = value;
}

const char * option_name(OPTION_ID id) {
        if (id < 0 || id >= OPT_COUNT) return NULL;
        return options[id].name;
}

bool option_by_name(const char * name, OPTION_ID * out) {
        if (name == NULL) return false;
        for (int i = 0; i < OPT_COUNT; i++) {
                if (strcmp(options[i].name, name) == 0) {
                        if (out != NULL) *out = (OPTION_ID)i;
                        return true;
                }
        }
        return false;
}

void option_print(bool enabled_only) {
        for (int i = 0; i < OPT_COUNT; i++) {
                if (enabled_only && !options[i].value) continue;
                printf(
                    "%s%s\n", options[i].name, options[i].value ? "" : " off");
        }
}
