#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Shell variables, such as HOME=/home. A variable that is "exported" is
   also given to the programs the shell starts (step 28). */

#define VAR_NAME_MAX  32            /* longest name, with the '\0'  */
#define VAR_VALUE_MAX 128           /* longest value, with the '\0' */
#define MAX_VARS      32

/* The value of the variable called `name` (the first `length` characters
   of it), or NULL if there is no such variable. */
const char *var_get(const char *name, size_t length);

/* Set a variable, making it if needed. `exported` true marks it for
   programs; false leaves the mark as it was. False if the name is not
   valid, the value is too long, or the table is full. */
bool var_set(const char *name, const char *value, bool exported);

/* Mark an existing variable for programs. False if there is none. */
bool var_export(const char *name);

/* Remove a variable. False if there was none. */
bool var_unset(const char *name);

/* Is `name` a valid name: a letter or '_', then letters, digits or '_'? */
bool var_valid_name(const char *name, size_t length);

/* Call `visit` for every variable, in the order they were made. */
typedef void (*var_visit)(const char *name, const char *value, bool exported);
void var_each(var_visit visit);
