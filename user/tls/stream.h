/* A connection to a server, plain or with TLS, for programs that fetch
   something (docs/tls.md). With TLS nobody on the way can read or change
   what passes, and the server has shown that it is the one that was asked
   for: a certificate for its name, from an authority in /etc/certificates.
   There is no way to go on without that. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct stream;

/* What stream_read returns when nothing came. */
enum {
    STREAM_END    = 0,              /* the server closed: that was all */
    STREAM_QUIET  = -1,             /* it said nothing for so long */
    STREAM_BROKEN = -2,             /* the connection is gone, or somebody changed something on the way */
    STREAM_CUT    = -3,             /* it ended, but not as the server ends it: there may be more */
    STREAM_STOPPED = -4,            /* *stop was set */
};

/* Connect to `host` (a name or an address). `stop`: NULL, or what another
   thread sets to end every wait. NULL: it did not work, and `problem` says
   why, as a sentence. *refused, if not NULL: whether nobody answered there. */
struct stream *stream_open(const char *host, int port, bool secure, const volatile bool *stop,
                           char *problem, size_t size, bool *refused);

/* Read what is there, at most `size` bytes: as soon as something is. */
ssize_t stream_read(struct stream *s, void *data, size_t size, int quiet_ms);

/* Write all of it. False: the connection is broken. */
bool stream_write(struct stream *s, const void *data, size_t size);

void stream_close(struct stream *s);

/* How many authorities this computer trusts (/etc/certificates). */
int stream_authorities(void);

/* "TLSv1.3", or NULL for a plain one. */
const char *stream_version(const struct stream *s);
