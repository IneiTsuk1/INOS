#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* A pseudo-terminal: a terminal with a program where the screen and
   keyboard would be. A terminal window has the master end: it writes what
   is typed there and reads what to show. The shell and its programs have
   the slave end as their standard input and output, and see a terminal.
   Between the two sits what a Unix terminal does: collecting a line
   (Backspace, Ctrl+U, Ctrl+W, Ctrl+D), showing what is typed, and turning
   Ctrl+C and Ctrl+Z into signals. tcsetattr turns each of those off (struct termios). */

struct pty;

/* A new one, both ends open. NULL if out of memory. */
struct pty *pty_create(void);

/* Close one end. The foreground group and the leader of the session get SIGHUP
   when the master goes; the master reads 0 once the slave has gone. Never sleeps. */
void pty_close(struct pty *p, bool master);

/* Move bytes. -EAGAIN if it would have to wait and `nonblock` says not to,
   -EINTR if a signal came, -EIO for a slave whose master is closed. */
int64_t pty_read(struct pty *p, bool master, void *buffer, uint64_t length, bool nonblock);
int64_t pty_write(struct pty *p, bool master, const void *data, uint64_t length, bool nonblock);

int pty_poll(struct pty *p, bool master);

/* The terminal's settings. With `flush`, what was typed and not read yet
   is forgotten. */
void pty_get_settings(struct pty *p, struct termios *out);
void pty_set_settings(struct pty *p, const struct termios *settings, bool flush);

/* Its size in characters; a change sends the program group SIGWINCH. */
void pty_get_size(struct pty *p, struct winsize *out);
void pty_set_size(struct pty *p, const struct winsize *size);

/* Job control. The terminal belongs to a session, and one process group of it
   is in the foreground: that one gets the terminal's signals. pty_take gives
   the terminal to session `sid`, with `group` in the foreground. */
void pty_take(struct pty *p, int sid, int group);
int pty_group(struct pty *p);

/* Put `group` in the foreground, for a program of session `sid`: -ENOTTY if
   the terminal is not that session's, -EPERM if the group is not. */
int64_t pty_set_group(struct pty *p, int sid, int group);

/* What a program does to its terminal: from the background it may not. */
enum pty_use { PTY_READ, PTY_WRITE, PTY_CHANGE };

/* May the calling program do that now? 0 if so. Else its group was sent
   SIGTTIN or SIGTTOU, and the call gives -EINTR (it runs again when they are
   in the foreground); or -EIO, if that signal could not stop it. */
int64_t pty_may_use(struct pty *p, enum pty_use use);
