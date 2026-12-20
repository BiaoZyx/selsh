/* vim: set ts=8 sw=8 nu rnu sts=8 et: */
#include "selshgeneral.h"

#include "alias.h"

#include <stdlib.h>
#include <string.h>

typedef struct alias_node {
    char *name;
    char *value;
    struct alias_node *next;
} ALIAS_NODE_T;

static ALIAS_NODE_T *aliases;

bool alias_set(const char *name, const char *value) {
    if (name == NULL || name[0] == '\0' || value == NULL)
        return false;
    for (ALIAS_NODE_T *node = aliases; node != NULL; node = node->next) {
        if (strcmp(node->name, name) == 0) {
            char *copy = strdup(value);
            if (copy == NULL)
                return false;
            free(node->value);
            node->value = copy;
            return true;
        }
    }
    ALIAS_NODE_T *node = malloc(sizeof(*node));
    if (node == NULL)
        return false;
    node->name = strdup(name);
    node->value = strdup(value);
    if (node->name == NULL || node->value == NULL) {
        free(node->name);
        free(node->value);
        free(node);
        return false;
    }
    node->next = aliases;
    aliases = node;
    return true;
}

const char *alias_get(const char *name) {
    if (name == NULL)
        return NULL;
    for (ALIAS_NODE_T *node = aliases; node != NULL; node = node->next) {
        if (strcmp(node->name, name) == 0)
            return node->value;
    }
    return NULL;
}

bool alias_remove(const char *name) {
    ALIAS_NODE_T **link = &aliases;

    while (*link != NULL) {
        if (strcmp((*link)->name, name) == 0) {
            ALIAS_NODE_T *dead = *link;
            *link = dead->next;
            free(dead->name);
            free(dead->value);
            free(dead);
            return true;
        }
        link = &(*link)->next;
    }
    return false;
}

const char *alias_next_name(const char *previous) {
    if (previous == NULL)
        return aliases == NULL ? NULL : aliases->name;
    for (ALIAS_NODE_T *node = aliases; node != NULL; node = node->next) {
        if (strcmp(node->name, previous) == 0)
            return node->next == NULL ? NULL : node->next->name;
    }
    return NULL;
}

void alias_clear(void) {
    while (aliases != NULL) {
        ALIAS_NODE_T *next = aliases->next;
        free(aliases->name);
        free(aliases->value);
        free(aliases);
        aliases = next;
    }
}
