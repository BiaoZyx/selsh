/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_MAIN_H
#define SH_MAIN_H

#include "selshgeneral.h"

struct user_str {
        uid_t uid, euid, saveuid;
        gid_t gid, egid, savegid;
        char * nullable user;
        char * nullable passwd_shell;
        char * nullable home;
};

extern char * nullable selsh_cwd;
extern int selsh_gnu_error_format;
extern char * nullable * nullable environ;
extern struct user_str selsh_user;

#endif /* SH_MAIN_H */
