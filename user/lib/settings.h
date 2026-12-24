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
   program (EVENT_THEME). */
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define THEME_FILE   ".theme"
#define DESKTOP_FILE ".desktop"

/* The value of `name`; false if neither file has it, and `out` is "". */
bool setting_get(const char *file, const char *name, char *out, size_t size);
/* The same for on and off. */
bool setting_is_on(const char *file, const char *name, bool otherwise);
/* Change that line of the user's own file, or add it; every other line
   stays. value NULL takes it out. 0, or -1 (errno). */
int setting_set(const char *file, const char *name, const char *value);
int settings_changed(void);

/* The volume now, 0 to 100, or -1: there is no sound card. */
int volume_get(void);
void volume_set(int volume);        /* for now; "volume" in .desktop is for the next time */
