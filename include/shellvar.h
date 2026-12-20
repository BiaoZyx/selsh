/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#ifndef SH_SHELLVAR_H
#define SH_SHELLVAR_H

#include "selshgeneral.h"

/* Shell variable table: value (may be unset), export and readonly attributes.
 */
void shellvar_init(char * const * environ);

/* Function-local variable frames (dynamic scoping). */
void shellvar_push_frame(void);
void shellvar_pop_frame(void);
bool shellvar_has_frame(void);
bool shellvar_local(const char * nonnull name, const char * nullable value);
void shellvar_shutdown(void);

const char * nullable shellvar_get(const char * nonnull name);

/* Set a value. Existing export/readonly attributes are preserved.
   Returns false for an invalid name or a readonly variable. */
bool shellvar_set(const char * nonnull name, const char * nonnull value);

/* Set a value and optionally mark the variable for export. */
bool shellvar_set_exported(const char * nonnull name,
                           const char * nullable value,
                           bool export_it);

bool shellvar_export(const char * nonnull name, bool enable);
bool shellvar_readonly(const char * nonnull name);
bool shellvar_is_readonly(const char * nonnull name);
bool shellvar_is_exported(const char * nonnull name);
bool shellvar_exists(const char * nonnull name);
bool shellvar_attr(const char * nonnull name, char flag);
bool shellvar_set_attr(const char * nonnull name, char flag, bool enable);

/* nameref (declare -n) */
bool shellvar_nameref(const char * nonnull name, bool enable);
bool shellvar_is_nameref(const char * nonnull name);
const char * nullable shellvar_nameref_value(const char * nonnull name);
bool shellvar_unset_self(const char * nonnull name);

/* Arrays (indexed or associative). */
bool shellvar_make_array(const char * nonnull name, bool assoc);
bool shellvar_is_array(const char * nonnull name);
bool shellvar_is_assoc(const char * nonnull name);
bool shellvar_array_set(const char * nonnull name,
                        const char * nonnull key,
                        const char * nullable value);
const char * nullable shellvar_array_get(const char * nonnull name,
                                         const char * nonnull key);
bool shellvar_array_unset(const char * nonnull name, const char * nonnull key);
size_t shellvar_array_count(const char * nonnull name);
size_t shellvar_array_next_index(const char * nonnull name);
void shellvar_array_clear(const char * nonnull name);
void shellvar_array_each(const char * nonnull name,
                         bool (*nonnull callback)(const char * key,
                                                  const char * value,
                                                  void * arg),
                         void * nullable arg);

/* Remove one variable. Returns false for a readonly variable. */
bool shellvar_unset(const char * nonnull name);

/* Iterate all variables. Callback returns false to stop. */
void shellvar_each(bool (*callback)(const char * name,
                                    const char * value,
                                    void * arg),
                   void * arg);

/* Build a NULL-terminated environment array (caller frees with
 * shellvar_free_env). */
char ** shellvar_env(void);
void shellvar_free_env(char ** env);

/* Print export -p / readonly -p style output. */
void shellvar_print(bool exported_only, bool readonly_only);

/* Print bash-style `declare` output for one name, or all visible names. */
void shellvar_print_declare(const char * nullable name);

#endif /* SH_SHELLVAR_H */
