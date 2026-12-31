# https: TLS, certificates and random numbers

With `https` nobody between inos and a server can read or change what passes,
and the server has proved that it is the one that was asked for. The browser,
`get` and `app install` use it.

```
 browser   get   app install
        \   |   /
     user/tls/stream.c     a connection, plain or safe: open, read, write, close
       |            \
 user/tls/trust.c    Mbed TLS 4.1      the protocol and the cryptography
       |                  |
 /etc/certificates     getrandom  ->  kernel/security/random.c in the kernel
```

All of TLS is in the programs; the kernel only carries the bytes. So a mistake in it is
a mistake in one program, with that program's rights: the browser has the network and
reading files, and no more ([apps.md](apps.md)).

## Why Mbed TLS

Cryptography that nobody else has looked at is not to be trusted, so inos does not have
its own. Mbed TLS is written in plain C, needs little of a system, knows TLS 1.3, and
its 4.1 branch gets security fixes until March 2029. `get-deps.sh` downloads one fixed
version and checks its SHA-256.

`user/tls/mbedtls_inos.h` and `crypto_inos.h` say what is built: only a client, and only what
is still good.

| | |
| --- | --- |
| Versions | TLS 1.3 and 1.2 |
| Agreeing on a key | X25519 and the curves P-256, P-384 and P-521, new for each connection |
| Encryption | AES-GCM (in hardware if the CPU has AES-NI) and ChaCha20-Poly1305 |
| Signatures | RSA of 2048 bits or more, and ECDSA; with SHA-256 or longer |
| Not there | TLS 1.1 and older, CBC, SHA-1, MD5, keys sent with RSA, renegotiation, going on with an old session, client certificates |

**A new version:** change `MBEDTLS_VERSION` and `MBEDTLS_SHA` in `mk/downloads.mk`, run `./get-deps.sh`
and `make test`. Look for one every few months: <https://github.com/Mbed-TLS/mbedtls/releases>.

## Who is trusted

Every certificate in a `.pem` file in `/etc/certificates`. `mozilla.pem` is Mozilla's list, as the Python
package certifi carries it (`CERTIFI_VERSION` in `mk/downloads.mk`). Only root can write
there. To trust an authority of your own, put its certificate beside it; to stop
trusting Mozilla's, delete the file.

A server is refused if

- no authority in `/etc/certificates` vouches for it, also not through others that it sends along,
- its certificate is for another name,
- it has expired or is not good yet. This needs a clock that is right: inos takes the
  computer's own, as UTC,
- its key or signature is too short or too old to be safe.

The browser then says why, and does not show the page. There is no button to go on.

## In a program

```c
#include "stream.h"

char problem[200];
struct stream *s = stream_open("example.com", 443, true, NULL, problem, sizeof(problem), NULL);
if (s == NULL) return complain(problem);          /* "This may not be example.com: ..." */
stream_write(s, request, strlen(request));
while ((n = stream_read(s, buffer, sizeof(buffer), 15000)) > 0) use(buffer, n);
stream_close(s);
```

- `STREAM_END` (0) is the end as the server said it. `STREAM_CUT` is an end that anybody on the way
  could have made: what came may be only a part. Some servers never say goodbye; what they
  send is only whole if they said how long it is.
- `stop` may point to a flag that another thread sets. It ends every wait but the one for the TCP
  connection itself (at most 8 seconds).
- The program needs the permission `network`. Everybody may read the certificates.
- Each connection takes about 40 KiB, and runs on the stack of who calls: a thread's 256 KiB are enough.

## In the browser

- What is typed without `http://` or `https://` becomes `https`. If nobody answers there, the browser tries
  `http`. It does not when somebody answers and has no good certificate: that may be an attack. Numbers (`10.0.2.2`),
  `localhost` and names with a port are `http`.
- Pictures of a safe page are always fetched safely, also if the page says `http`, and are not shown if that fails.
- The address shows which of the two it is, also after a server sent the browser on.

## Random numbers

Keys are only as good as the random numbers that they are made of. `kernel/security/random.c` makes all of
inos's; [security.md](security.md#random-numbers) says how.

## Tests

- `run tlstest` (self-test): the certificates, statistics on `getrandom`, and servers that
  speak http, hang up or say nothing.
- `test_https` in `tests/hwtest.py`: real servers with OpenSSL, and certificates made for the test. Good: TLS 1.3
  and 1.2, ECDSA and RSA, an authority in between, each cipher, a server by its name, an app from a
  catalogue, a page with pictures. Refused: unknown and forged authorities, a certificate for another
  name, expired, not good yet, with a short key, or signed by one that may not sign, TLS 1.1, a page
  that was changed on the way, and one that was cut off.
- `make unit`: ChaCha20 with the example of RFC 8439, and what a typed address becomes.

## Not there yet

- Certificates that were withdrawn before their time (OCSP, CRLs) are still accepted.
- Mozilla trusts some authorities only for certificates up to a certain date. The list does not say so,
  and inos does not know.
- A server is told the number, not a name, when an address is a number (`https://1.1.1.1`): most do not mind.
- HTTP/2: servers that speak nothing else cannot be reached. JPEG, style sheets and forms: see [apps.md](apps.md#web-browser).
