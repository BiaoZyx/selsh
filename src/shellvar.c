/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#include "selshgeneral.h"

#include "shellvar.h"

#include <stdlib.h>
#include <string.h>

typedef struct var_elem {
        char * key;
        char * value;
} VAR_ELEM_T;

typedef struct shell_var {
        char * name;
        char * value; /* NULL means set but valueless (e.g. export x) */
        bool exported;
        bool readonly;
        bool nameref;
        bool integer_attr;
        bool lower_attr;
        bool upper_attr;
        bool is_array;
        bool is_assoc;
        VAR_ELEM_T * elems;
        size_t elem_count;
        size_t elem_cap;
        struct shell_var * next;
} SHELL_VAR_T;

typedef struct var_frame {
        SHELL_VAR_T * vars;
        struct var_frame * next;
} VAR_FRAME_T;

static SHELL_VAR_T * global_vars;
static VAR_FRAME_T * frames; /* innermost function frame first */

static bool name_valid(const char * name) {
        if (name == NULL || name[0] == '\0') return false;
        if (!((name[0] >= 'A' && name[0] <= 'Z') ||
              (name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
                return false;
        for (const char * p = name + 1; *p != '\0'; p++) {
                if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                      (*p >= '0' && *p <= '9') || *p == '_'))
                        return false;
        }
        return true;
}

static SHELL_VAR_T * find_in(SHELL_VAR_T * list, const char * name) {
        for (SHELL_VAR_T * var = list; var != NULL; var = var->next) {
                if (strcmp(var->name, name) == 0) return var;
        }
        return NULL;
}

static VAR_ELEM_T * array_find(SHELL_VAR_T * var, const char * key);
bool shellvar_array_set(const char * name,
                        const char * key,
                        const char * value);

static SHELL_VAR_T * find(const char * name) {
        if (name == NULL) return NULL;
        for (VAR_FRAME_T * frame = frames; frame != NULL; frame = frame->next) {
                SHELL_VAR_T * var = find_in(frame->vars, name);
                if (var != NULL) return var;
        }
        return find_in(global_vars, name);
}

static SHELL_VAR_T * create_in(SHELL_VAR_T ** list, const char * name) {
        SHELL_VAR_T * var = malloc(sizeof(*var));

        if (var == NULL) return NULL;
        var->name = strdup(name);
        if (var->name == NULL) {
                free(var);
                return NULL;
        }
        var->value      = NULL;
        var->exported   = false;
        var->readonly   = false;
        var->nameref      = false;
        var->integer_attr = false;
        var->lower_attr   = false;
        var->upper_attr   = false;
        var->is_array     = false;
        var->is_assoc   = false;
        var->elems      = NULL;
        var->elem_count = 0;
        var->elem_cap   = 0;
        var->next       = *list;
        *list           = var;
        return var;
}

static SHELL_VAR_T * resolve(SHELL_VAR_T * var) {
        int depth = 0;
        while (var != NULL && var->nameref && var->value != NULL &&
               depth++ < 32) {
                var = find(var->value);
        }
        return var;
}

static SHELL_VAR_T * resolve_for_write(SHELL_VAR_T * var) {
        int depth = 0;
        while (var != NULL && var->nameref && var->value != NULL &&
               depth++ < 32) {
                const char * target = var->value;
                SHELL_VAR_T * next  = find(target);
                if (next == NULL) next = create_in(&global_vars, target);
                var = next;
        }
        return var;
}

static void free_var_list(SHELL_VAR_T * list) {
        while (list != NULL) {
                SHELL_VAR_T * next = list->next;
                free(list->name);
                free(list->value);
                for (size_t i = 0; i < list->elem_count; i++) {
                        free(list->elems[i].key);
                        free(list->elems[i].value);
                }
                free(list->elems);
                free(list);
                list = next;
        }
}

void shellvar_shutdown(void) {
        free_var_list(global_vars);
        global_vars = NULL;
        while (frames != NULL) {
                VAR_FRAME_T * next = frames->next;
                free_var_list(frames->vars);
                free(frames);
                frames = next;
        }
}

void shellvar_init(char * const * environ) {
        shellvar_shutdown();
        if (environ == NULL) return;
        for (size_t i = 0; environ[i] != NULL; i++) {
                const char * equals = strchr(environ[i], '=');
                if (equals == NULL) continue;
                char * name =
                    strndup(environ[i], (size_t)(equals - environ[i]));
                if (name == NULL) continue;
                (void)shellvar_set_exported(name, equals + 1, true);
                free(name);
        }
}

void shellvar_push_frame(void) {
        VAR_FRAME_T * frame = malloc(sizeof(*frame));

        if (frame == NULL) return;
        frame->vars = NULL;
        frame->next = frames;
        frames      = frame;
}

void shellvar_pop_frame(void) {
        if (frames == NULL) return;
        VAR_FRAME_T * dead = frames;
        frames             = dead->next;
        free_var_list(dead->vars);
        free(dead);
}

bool shellvar_has_frame(void) {
        return frames != NULL;
}

bool shellvar_local(const char * name, const char * value) {
        if (!name_valid(name) || frames == NULL) return false;
        SHELL_VAR_T * var = find_in(frames->vars, name);
        if (var == NULL) var = create_in(&frames->vars, name);
        if (var == NULL || var->readonly) return false;
        if (value == NULL) return true;
        char * copy = strdup(value);
        if (copy == NULL) return false;
        free(var->value);
        var->value = copy;
        return true;
}

bool shellvar_attr(const char * name, char flag) {
        SHELL_VAR_T * var = find(name);
        if (var == NULL) return false;
        switch (flag) {
        case 'i': return var->integer_attr;
        case 'l': return var->lower_attr;
        case 'u': return var->upper_attr;
        default: return false;
        }
}

bool shellvar_set_attr(const char * name, char flag, bool enable) {
        if (!name_valid(name)) return false;
        SHELL_VAR_T * var = find(name);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL) return false;
        switch (flag) {
        case 'i': var->integer_attr = enable; return true;
        case 'l':
                var->lower_attr = enable;
                if (enable) var->upper_attr = false;
                return true;
        case 'u':
                var->upper_attr = enable;
                if (enable) var->lower_attr = false;
                return true;
        default: return false;
        }
}

const char * shellvar_get(const char * name) {
        SHELL_VAR_T * var = resolve(find(name));
        if (var == NULL) return NULL;
        if (var->is_array) {
                VAR_ELEM_T * elem = array_find(var, "0");
                return elem == NULL ? NULL : elem->value;
        }
        return var->value;
}

bool shellvar_set(const char * name, const char * value) {
        SHELL_VAR_T * var;

        if (!name_valid(name) || value == NULL) return false;
        var = find(name);
        if (var != NULL) var = resolve_for_write(var);
        if (var != NULL && var->is_array)
                return shellvar_array_set(name, "0", value);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL || var->readonly) return false;
        char * copy = strdup(value);
        if (copy == NULL) return false;
        free(var->value);
        var->value = copy;
        return true;
}

bool shellvar_set_exported(const char * name,
                           const char * value,
                           bool export_it) {
        SHELL_VAR_T * var;

        if (!name_valid(name)) return false;
        var = find(name);
        if (var != NULL) var = resolve_for_write(var);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL || var->readonly) return false;
        char * copy = value == NULL ? NULL : strdup(value);
        if (value != NULL && copy == NULL) return false;
        free(var->value);
        var->value = copy;
        if (export_it) var->exported = true;
        return true;
}

bool shellvar_export(const char * name, bool enable) {
        if (!name_valid(name)) return false;
        SHELL_VAR_T * var = find(name);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL) return false;
        var->exported = enable;
        return true;
}

bool shellvar_readonly(const char * name) {
        if (!name_valid(name)) return false;
        SHELL_VAR_T * var = find(name);
        if (var != NULL) var = resolve_for_write(var);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL) return false;
        var->readonly = true;
        return true;
}

bool shellvar_is_readonly(const char * name) {
        SHELL_VAR_T * var = resolve(find(name));
        return var != NULL && var->readonly;
}

bool shellvar_is_exported(const char * name) {
        SHELL_VAR_T * var = find(name);
        return var != NULL && var->exported;
}

bool shellvar_exists(const char * name) {
        return resolve(find(name)) != NULL;
}

bool shellvar_nameref(const char * name, bool enable) {
        if (!name_valid(name)) return false;
        SHELL_VAR_T * var = find(name); /* the nameref itself, not its target */
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL) return false;
        var->nameref = enable;
        return true;
}

bool shellvar_is_nameref(const char * name) {
        SHELL_VAR_T * var = find(name);
        return var != NULL && var->nameref;
}

const char * shellvar_nameref_value(const char * name) {
        SHELL_VAR_T * var = find(name);
        return var != NULL && var->nameref ? var->value : NULL;
}

/* ── arrays ── */

static void normalize_key(const char * key, char * out, size_t cap) {
        char * end      = NULL;
        long long index = strtoll(key, &end, 10);
        if (end != key && *end == '\0')
                snprintf(out, cap, "%lld", index);
        else
                snprintf(out, cap, "%s", key);
}

static void
resolve_key(SHELL_VAR_T * var, const char * key, char * out, size_t cap) {
        normalize_key(key, out, cap);
        if (var == NULL || !var->is_array || var->is_assoc || out[0] != '-')
                return;
        char * end      = NULL;
        long long index = strtoll(out, &end, 10);
        if (end == out || *end != '\0') return;
        long long max_index = -1;
        for (size_t i = 0; i < var->elem_count; i++) {
                char * e        = NULL;
                long long value = strtoll(var->elems[i].key, &e, 10);
                if (e != var->elems[i].key && *e == '\0' && value > max_index)
                        max_index = value;
        }
        index = max_index + 1 + index;
        if (index >= 0) snprintf(out, cap, "%lld", index);
}

static VAR_ELEM_T * array_find(SHELL_VAR_T * var, const char * key) {
        char normalized[64];
        resolve_key(var, key, normalized, sizeof(normalized));
        for (size_t i = 0; i < var->elem_count; i++) {
                if (strcmp(var->elems[i].key, normalized) == 0)
                        return &var->elems[i];
        }
        return NULL;
}

bool shellvar_make_array(const char * name, bool assoc) {
        SHELL_VAR_T * var = find(name);
        if (var != NULL) var = resolve_for_write(var);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL || var->readonly) return false;
        if (!var->is_array) {
                var->is_array = true;
                var->is_assoc = assoc;
        }
        return true;
}

bool shellvar_is_array(const char * name) {
        SHELL_VAR_T * var = resolve(find(name));
        return var != NULL && var->is_array;
}

bool shellvar_is_assoc(const char * name) {
        SHELL_VAR_T * var = resolve(find(name));
        return var != NULL && var->is_array && var->is_assoc;
}

bool shellvar_array_set(const char * name,
                        const char * key,
                        const char * value) {
        SHELL_VAR_T * var = find(name);
        if (var == NULL) var = create_in(&global_vars, name);
        if (var == NULL || var->readonly) return false;
        if (!var->is_array) {
                var->is_array = true;
                var->is_assoc = false;
        }
        char normalized[64];
        resolve_key(var, key, normalized, sizeof(normalized));
        VAR_ELEM_T * elem = array_find(var, normalized);
        if (elem == NULL) {
                if (var->elem_count == var->elem_cap) {
                        size_t cap = var->elem_cap == 0 ? 8 : var->elem_cap * 2;
                        VAR_ELEM_T * grown =
                            realloc(var->elems, cap * sizeof(*grown));
                        if (grown == NULL) return false;
                        var->elems    = grown;
                        var->elem_cap = cap;
                }
                elem        = &var->elems[var->elem_count++];
                elem->key   = strdup(normalized);
                elem->value = NULL;
        }
        char * copy = value == NULL ? NULL : strdup(value);
        if (value != NULL && copy == NULL) return false;
        free(elem->value);
        elem->value = copy;
        return true;
}

const char * shellvar_array_get(const char * name, const char * key) {
        SHELL_VAR_T * var = resolve(find(name));
        if (var == NULL || !var->is_array) return NULL;
        VAR_ELEM_T * elem = array_find(var, key);
        return elem == NULL ? NULL : elem->value;
}

bool shellvar_array_unset(const char * name, const char * key) {
        SHELL_VAR_T * var = resolve(find(name));
        if (var == NULL || !var->is_array) return false;
        char normalized[64];
        resolve_key(var, key, normalized, sizeof(normalized));
        for (size_t i = 0; i < var->elem_count; i++) {
                if (strcmp(var->elems[i].key, normalized) == 0) {
                        free(var->elems[i].key);
                        free(var->elems[i].value);
                        memmove(&var->elems[i],
                                &var->elems[i + 1],
                                (var->elem_count - i - 1) *
                                    sizeof(var->elems[0]));
                        var->elem_count--;
                        return true;
                }
        }
        return false;
}

size_t shellvar_array_next_index(const char * name) {
        SHELL_VAR_T * var   = resolve(find(name));
        long long max_index = -1;
        if (var == NULL || !var->is_array) return 0;
        for (size_t i = 0; i < var->elem_count; i++) {
                char * end      = NULL;
                long long value = strtoll(var->elems[i].key, &end, 10);
                if (end != var->elems[i].key && *end == '\0' &&
                    value > max_index)
                        max_index = value;
        }
        return (size_t)(max_index + 1);
}

size_t shellvar_array_count(const char * name) {
        SHELL_VAR_T * var = resolve(find(name));
        return var != NULL && var->is_array ? var->elem_count : 0;
}

static int elem_compare(const void * left, const void * right) {
        const VAR_ELEM_T * a = left;
        const VAR_ELEM_T * b = right;
        char *ea = NULL, *eb = NULL;
        long long ia = strtoll(a->key, &ea, 10);
        long long ib = strtoll(b->key, &eb, 10);
        if (ea && *ea == '\0' && eb && *eb == '\0')
                return (ia > ib) - (ia < ib);
        return strcmp(a->key, b->key);
}

void shellvar_array_each(const char * name,
                         bool (*callback)(const char * key,
                                          const char * value,
                                          void * arg),
                         void * arg) {
        SHELL_VAR_T * var = resolve(find(name));
        if (var == NULL || !var->is_array) return;
        VAR_ELEM_T * sorted = malloc(
            (var->elem_count == 0 ? 1 : var->elem_count) * sizeof(*sorted));
        if (sorted == NULL) return;
        memcpy(sorted, var->elems, var->elem_count * sizeof(*sorted));
        if (!var->is_assoc)
                qsort(sorted, var->elem_count, sizeof(*sorted), elem_compare);
        for (size_t i = 0; i < var->elem_count; i++) {
                if (!callback(sorted[i].key, sorted[i].value, arg)) break;
        }
        free(sorted);
}

void shellvar_array_clear(const char * name) {
        SHELL_VAR_T * var = resolve(find(name));
        if (var == NULL || !var->is_array) return;
        for (size_t i = 0; i < var->elem_count; i++) {
                free(var->elems[i].key);
                free(var->elems[i].value);
        }
        var->elem_count = 0;
}

static void unlink_from(SHELL_VAR_T ** list, SHELL_VAR_T * target) {
        while (*list != NULL) {
                if (*list == target) {
                        *list = target->next;
                        return;
                }
                list = &(*list)->next;
        }
}

static void destroy_var(SHELL_VAR_T * var) {
        free(var->name);
        free(var->value);
        for (size_t i = 0; i < var->elem_count; i++) {
                free(var->elems[i].key);
                free(var->elems[i].value);
        }
        free(var->elems);
        free(var);
}

static bool detach_var(SHELL_VAR_T * var) {
        for (VAR_FRAME_T * frame = frames; frame != NULL; frame = frame->next) {
                if (find_in(frame->vars, var->name) == var) {
                        unlink_from(&frame->vars, var);
                        return true;
                }
        }
        if (find_in(global_vars, var->name) == var) {
                unlink_from(&global_vars, var);
                return true;
        }
        return false;
}

bool shellvar_unset(const char * name) {
        if (name == NULL) return false;
        SHELL_VAR_T * var = resolve(find(name));
        if (var == NULL) return true;
        if (var->readonly) return false;
        if (!detach_var(var)) return false;
        destroy_var(var);
        return true;
}

bool shellvar_unset_self(const char * name) {
        if (name == NULL) return false;
        SHELL_VAR_T * var = find(name);
        if (var == NULL) return true;
        if (var->readonly) return false;
        if (!detach_var(var)) return false;
        destroy_var(var);
        return true;
}

/* Build the list of visible variables (inner frames shadow outer ones). */
static size_t name_hash(const char * name) {
        size_t hash = 1469598103934665603ULL;
        while (*name != '\0') {
                hash ^= (unsigned char)*name++;
                hash *= 1099511628211ULL;
        }
        return hash;
}

static bool
seen_add(const char ** buckets, size_t bucket_count, const char * name) {
        size_t index = name_hash(name) & (bucket_count - 1);
        while (buckets[index] != NULL) {
                if (strcmp(buckets[index], name) == 0) return false;
                index = (index + 1) & (bucket_count - 1);
        }
        buckets[index] = name;
        return true;
}

static void seen_grow(const char *** buckets_ptr, size_t * bucket_count) {
        size_t old_count    = *bucket_count;
        const char ** old   = *buckets_ptr;
        size_t new_count    = old_count == 0 ? 64 : old_count * 2;
        const char ** fresh = calloc(new_count, sizeof(*fresh));

        if (fresh == NULL) return;
        for (size_t i = 0; i < old_count; i++) {
                if (old[i] != NULL) (void)seen_add(fresh, new_count, old[i]);
        }
        free(old);
        *buckets_ptr  = fresh;
        *bucket_count = new_count;
}

typedef struct {
        SHELL_VAR_T ** list;
        size_t cap;
        size_t used;
        const char ** buckets;
        size_t bucket_count;
} VISIBLE_T;

static void visible_add(VISIBLE_T * visible, SHELL_VAR_T * var) {
        bool fresh;

        if ((visible->used + 1) * 10 > visible->bucket_count * 7)
                seen_grow(&visible->buckets, &visible->bucket_count);
        if (visible->buckets != NULL) {
                fresh = seen_add(
                    visible->buckets, visible->bucket_count, var->name);
        } else {
                fresh = true;
                for (size_t i = 0; i < visible->used; i++) {
                        if (strcmp(visible->list[i]->name, var->name) == 0) {
                                fresh = false;
                                break;
                        }
                }
        }
        if (!fresh) return;
        if (visible->used == visible->cap) {
                visible->cap *= 2;
                visible->list = realloc(visible->list,
                                        visible->cap * sizeof(*visible->list));
        }
        visible->list[visible->used++] = var;
}

static SHELL_VAR_T ** visible_vars(size_t * count) {
        VISIBLE_T visible = {.cap = 16};

        visible.list = malloc(visible.cap * sizeof(*visible.list));
        if (visible.list == NULL) {
                *count = 0;
                return NULL;
        }
        for (VAR_FRAME_T * frame = frames; frame != NULL; frame = frame->next) {
                for (SHELL_VAR_T * var = frame->vars; var != NULL;
                     var               = var->next)
                        visible_add(&visible, var);
        }
        for (SHELL_VAR_T * var = global_vars; var != NULL; var = var->next)
                visible_add(&visible, var);

        free(visible.buckets);
        *count = visible.used;
        return visible.list;
}

void shellvar_each(bool (*callback)(const char * name,
                                    const char * value,
                                    void * arg),
                   void * arg) {
        size_t count;
        SHELL_VAR_T ** list = visible_vars(&count);

        for (size_t i = 0; i < count; i++) {
                if (!callback(list[i]->name, list[i]->value, arg)) break;
        }
        free(list);
}

char ** shellvar_env(void) {
        size_t count;
        SHELL_VAR_T ** list = visible_vars(&count);
        size_t exported     = 0;

        for (size_t i = 0; i < count; i++) {
                if (list[i]->exported) exported++;
        }
        char ** env  = calloc(exported + 1, sizeof(*env));
        size_t index = 0;
        for (size_t i = 0; i < count && env != NULL; i++) {
                if (!list[i]->exported || list[i]->is_array || list[i]->nameref)
                        continue;
                const char * value =
                    list[i]->value == NULL ? "" : list[i]->value;
                size_t len = strlen(list[i]->name) + strlen(value) + 2;
                env[index] = malloc(len);
                if (env[index] == NULL) continue;
                snprintf(env[index], len, "%s=%s", list[i]->name, value);
                index++;
        }
        free(list);
        return env;
}

void shellvar_free_env(char ** env) {
        if (env == NULL) return;
        for (size_t i = 0; env[i] != NULL; i++) free(env[i]);
        free(env);
}

static void print_quoted(const char * value) {
        putchar('\'');
        for (const char * p = value; *p != '\0'; p++) {
                if (*p == '\'')
                        fputs("'\\''", stdout);
                else
                        putchar(*p);
        }
        putchar('\'');
}

static void print_declare_quoted(const char * value) {
        bool control = false;
        for (const char * p = value; *p != '\0'; p++) {
                unsigned char c = (unsigned char)*p;
                if (c < 32 || c == 127) control = true;
        }
        if (control) {
                fputs("$'", stdout);
                for (const char * p = value; *p != '\0'; p++) {
                        unsigned char c = (unsigned char)*p;
                        switch (c) {
                        case '\n': fputs("\\n", stdout); break;
                        case '\t': fputs("\\t", stdout); break;
                        case '\r': fputs("\\r", stdout); break;
                        case '\\': fputs("\\\\", stdout); break;
                        case '\'': fputs("\\'", stdout); break;
                        default:
                                if (c < 32 || c == 127) printf("\\%03o", c);
                                else putchar(c);
                                break;
                        }
                }
                putchar('\'');
        } else {
                putchar('"');
                for (const char * p = value; *p != '\0'; p++) {
                        if (*p == '"' || *p == '\\' || *p == '$' || *p == '`')
                                putchar('\\');
                        putchar(*p);
                }
                putchar('"');
        }
}

static void print_declare_var(SHELL_VAR_T * var) {
        char flags[8];
        size_t flag_count = 0;
        if (var->exported) flags[flag_count++] = 'x';
        if (var->readonly) flags[flag_count++] = 'r';
        if (var->nameref) flags[flag_count++] = 'n';
        if (var->integer_attr) flags[flag_count++] = 'i';
        if (var->lower_attr) flags[flag_count++] = 'l';
        if (var->upper_attr) flags[flag_count++] = 'u';
        if (var->is_array) flags[flag_count++] = var->is_assoc ? 'A' : 'a';
        flags[flag_count] = '\0';
        printf("declare -%s%s %s", flag_count == 0 ? "-" : "", flags, var->name);
        if (var->is_array) {
                fputs("=(", stdout);
                for (size_t i = 0; i < var->elem_count; i++) {
                        if (i != 0) putchar(' ');
                        printf("[%s]=", var->elems[i].key);
                        print_declare_quoted(
                            var->elems[i].value == NULL ? "" : var->elems[i].value);
                }
                fputs(")", stdout);
        } else if (var->value != NULL) {
                putchar('=');
                print_declare_quoted(var->value);
        }
        putchar('\n');
}

void shellvar_print_declare(const char * name) {
        if (name != NULL) {
                SHELL_VAR_T * var = find(name);
                if (var != NULL) print_declare_var(var);
                return;
        }
        size_t count;
        SHELL_VAR_T ** list = visible_vars(&count);
        for (size_t i = 0; i < count; i++) print_declare_var(list[i]);
        free(list);
}

void shellvar_print(bool exported_only, bool readonly_only) {
        size_t count;
        SHELL_VAR_T ** list = visible_vars(&count);

        for (size_t i = 0; i < count; i++) {
                SHELL_VAR_T * var = list[i];
                if (exported_only && !var->exported) continue;
                if (readonly_only && !var->readonly) continue;
                printf(
                    "%s %s", readonly_only ? "readonly" : "export", var->name);
                if (var->value != NULL) {
                        putchar('=');
                        print_quoted(var->value);
                }
                putchar('\n');
        }
        free(list);
}
