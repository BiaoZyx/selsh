/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_ALIAS_H
#define SH_ALIAS_H

#include "selshgeneral.h"

bool alias_set(const char * name, const char * value);
const char * nullable alias_get(const char * name);
bool alias_remove(const char * name);
void alias_clear(void);
const char * nullable alias_next_name(const char * previous);

#endif /* SH_ALIAS_H */
