#include "vars.h"
#include "string.h"

struct variable {
    bool used;                      /* is this slot in use? */
    bool exported;
    char name[VAR_NAME_MAX];
    char value[VAR_VALUE_MAX];
};

static struct variable vars[MAX_VARS];

static bool is_letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool var_valid_name(const char *name, size_t length) {
    if (length == 0 || length >= VAR_NAME_MAX || !is_letter(name[0])) return false;
    for (size_t i = 1; i < length; i++) {
        if (!is_letter(name[i]) && !(name[i] >= '0' && name[i] <= '9')) return false;
    }
    return true;
}

static struct variable *find(const char *name, size_t length) {
    for (int i = 0; i < MAX_VARS; i++) {
        if (vars[i].used && strncmp(vars[i].name, name, length) == 0 &&
            vars[i].name[length] == '\0') return &vars[i];
    }
    return NULL;
}

const char *var_get(const char *name, size_t length) {
    struct variable *v = find(name, length);
    return v ? v->value : NULL;
}

bool var_set(const char *name, const char *value, bool exported) {
    size_t length = strlen(name), value_length = strlen(value);
    if (!var_valid_name(name, length) || value_length >= VAR_VALUE_MAX) return false;
    struct variable *v = find(name, length);
    for (int i = 0; v == NULL && i < MAX_VARS; i++) {
        if (!vars[i].used) {                      /* a free slot: make it */
            v = &vars[i];
            *v = (struct variable){ .used = true };
            memcpy(v->name, name, length + 1);
        }
    }
    if (v == NULL) return false;                  /* the table is full */
    memcpy(v->value, value, value_length + 1);
    if (exported) v->exported = true;
    return true;
}

bool var_export(const char *name) {
    struct variable *v = find(name, strlen(name));
    if (v) v->exported = true;
    return v != NULL;
}

bool var_unset(const char *name) {
    struct variable *v = find(name, strlen(name));
    if (v) v->used = false;
    return v != NULL;
}

void var_each(var_visit visit) {
    for (int i = 0; i < MAX_VARS; i++) {
        if (vars[i].used) visit(vars[i].name, vars[i].value, vars[i].exported);
    }
}
