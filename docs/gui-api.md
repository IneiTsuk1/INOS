# The application API

What a program with windows uses, and what it can rely on.
[desktop.md](desktop.md) describes how each part behaves, and [app-api.md](app-api.md) what
there is besides windows: sound, files, devices, settings, power.

| Header | What is in it |
| --- | --- |
| `inos.h` | Windows, the clipboard, drag and drop |
| `gui.h` | Events, keys, and simple drawing |
| `ui.h` | The toolkit: widgets and their loop |
| `dialog.h` | Messages, questions, choosing a file |
| `canvas.h`, `font.h`, `utf8.h` | Drawing, smooth text, UTF-8 |
| `theme.h` | The user's colours and text size |

`display_protocol.h` is what these say to the desktop. Programs do not include it.

## A program

Save this as `user/commands/greet.c` and build: every file there becomes a program in `/bin`.

```c
#include "libc.h"
#include "dialog.h"
#include "ui.h"

int main(void) {
    struct ui ui;
    struct ui_widget name = UI_TEXTBOX_INIT, greet = UI_BUTTON_INIT("Greet");
    if (ui_open(&ui, "Hello", 300, 60, 0) < 0) return 1;    /* no desktop */
    ui_add(&ui, &name);
    ui_add(&ui, &greet);
    ui_place(&name, 12, 16, 180, 28);
    ui_place(&greet, 204, 16, 84, 28);
    ui_draw(&ui);
    for (;;) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_CLICKED || a.kind == UI_ENTERED) dialog_message(&ui, "Hello", ui_text(&name));
    }
    ui_close(&ui);
    return 0;
}
```

Its icon is `/icons/greet-16.bmp` and `-32.bmp`, if there are such files
(`tools/make_icons.py`).

Without the toolkit: `window_create`, draw in what `window_map` gives,
`window_update`, and wait with `window_event`. `user/desktop/clock.c` does that. Such a
program draws everything again when `EVENT_THEME` comes: the user chose other colours.

To tell the user something while they do something else:
`notify("Greet", "Your tea is ready", "greet")`. It works without a window too.

## What stays the same

**A program that is already built keeps working on a newer desktop.** The
library is part of each program, so what must not change is the protocol:

- A message keeps its size, every field its place, and every number its
  meaning. New things get new numbers or the spare fields, and raise
  `DISPLAY_VERSION`.
- A program says which version it speaks. The desktop speaks that one and all
  before it, and never sends an event that is newer than the program.
- A program newer than the desktop gets no window, and `errno` is `EOPNOTSUPP`.

`user/tests/apitest.c` acts as a program of each version, with every number written out
in it, and does not compile if one changes. The self-test runs it.

**A program's source keeps compiling**, for everything in the headers above:

- Functions keep their arguments and meaning, and constants their names.
- Structures may get new fields, where 0 means "as before". So set them with
  the `UI_..._INIT` macros or by field name, never by position.
- `window_event` and `ui_wait` may give new kinds of events and actions. Ignore
  those you do not know.

**Not promised:** how things look (sizes, colours, the font), `ui_internal.h`,
and the messages from 100 up, which only the `windows` command, the panels
(`panel.h`) and `settings.h` use.

| Version | What is new |
| --- | --- |
| 1 | Windows, dialogs, the clipboard, titles, drag and drop |
| 2 | `window_icon`, `window_frame` |
| 3 | `notify`; `EVENT_THEME`, and `UI_THEME` from `ui_wait` |
| 4 | `app_setting_get`, `app_setting_set`; `notify` works for apps with few permissions too |
| 5 | `clipboard_cut`; `DRAG_TAB`, and the kind in `EVENT_DRAG_END`; `KEY_F2` and `KEY_F5` |

## Changing it

1. Add a new number at the end, or use a spare field that is 0 in older programs.
2. Raise `DISPLAY_VERSION`, and in the desktop send new events only to
   programs of that version.
3. Add a part to `apitest` for the new version. Leave the parts before it alone.
