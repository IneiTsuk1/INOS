/* What the user chose, in small text files of "name = value" lines that can
   be edited by hand too. Each is in their home directory, and what it does
   not say is in everyone's, in /etc:

       .theme     /etc/theme       light or dark, colours, text size (theme.h)
       .desktop   /etc/desktop     how the desktop behaves:

           wallpaper = dynamic     by the time of day; or the path of a .bmp file
           animations = on         or off
           icons = on              off: none on the wallpaper
           quiet = off             on: notifications do not pop up
           volume = 100            0 to 100

   After a change, settings_changed tells the desktop, which tells every
   program (EVENT_THEME). The volume itself is in audio.h.

   These are the user's, for the desktop and its Settings app. An app keeps its
   own with app_setting_set, below. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define THEME_FILE   ".theme"
#define DESKTOP_FILE ".desktop"
#define DEFAULTS_FILE ".defaults"          /* which app opens what (apps.h) */

/* The value of `name`; false if neither file has it, and `out` is "". */
bool setting_get(const char *file, const char *name, char *out, size_t size);
/* The same for on and off. */
bool setting_is_on(const char *file, const char *name, bool otherwise);
/* Change that line of the user's own file, or add it; every other line
   stays. value NULL takes it out. 0, or -1 (errno). */
int setting_set(const char *file, const char *name, const char *value);
int settings_changed(void);

/* ---- An app's own settings (docs/app-api.md) ----
   For a program in an app's folder (docs/apps.md), whatever its permissions: the
   desktop keeps them, in .settings/NAME in the user's home directory, and what is
   not there may be in /etc/settings/NAME. The app needs no permission for files,
   and cannot reach another's. A name is letters, digits, '.', '-' and '_', at most
   31; a value is a line of text, without spaces around it. */
#define APP_SETTING_MAX 88                  /* a value, with its '\0' */

/* False, and "" in `out`: it was never set, or there is no desktop. */
bool app_setting_get(const char *name, char *out, size_t size);
/* It is saved when this returns. value NULL: forget it. 0, or -1 with errno EINVAL:
   such a name or value cannot be; EPERM: we are no app that is installed; ENOSPC: it
   has too many; ECONNREFUSED: there is no desktop. */
int app_setting_set(const char *name, const char *value);
