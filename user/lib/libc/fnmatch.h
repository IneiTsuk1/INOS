/* Shell wildcards: * ? [a-z] [!x], and \ to quote. 0 if `name` fits
   `pattern`, FNM_NOMATCH if not. */
#pragma once

#define FNM_NOMATCH  1
#define FNM_NOESCAPE 1              /* \ is an ordinary character */
#define FNM_PATHNAME 2              /* * ? [ ] never match '/' */
#define FNM_PERIOD   4              /* nor a leading '.' */

int fnmatch(const char *pattern, const char *name, int flags);
