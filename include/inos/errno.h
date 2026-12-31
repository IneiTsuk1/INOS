/* Error numbers. Inside the kernel a call fails by returning -E...; the
   C library turns that into -1 with errno set (user/lib/libc/errno.h). The
   values are Linux's, so they look familiar in a debugger. */
#pragma once

#define EPERM            1   /* not allowed                          */
#define ENOENT           2   /* no such file or directory            */
#define ESRCH            3   /* no such process                      */
#define EINTR            4   /* interrupted by a signal              */
#define EIO              5   /* the disk or device failed            */
#define E2BIG            7   /* argument list too long               */
#define ENOEXEC          8   /* not a program this kernel can run    */
#define EBADF            9   /* not an open file descriptor          */
#define ECHILD          10   /* no such child                        */
#define EAGAIN          11   /* try again (nothing ready yet)        */
#define ENOMEM          12   /* out of memory, or not mapped         */
#define EACCES          13   /* permission denied                    */
#define EFAULT          14   /* a bad pointer                        */
#define EBUSY           16   /* in use                               */
#define EEXIST          17   /* it already exists                    */
#define EXDEV           18   /* not on the same file system          */
#define ENODEV          19   /* no such device                       */
#define ENOTDIR         20   /* not a directory                      */
#define EISDIR          21   /* is a directory                       */
#define EINVAL          22   /* an argument makes no sense           */
#define EMFILE          24   /* too many open files                  */
#define ENOTTY          25   /* not a terminal                       */
#define EFBIG           27   /* file too big                         */
#define ENOSPC          28   /* no room left on the disk             */
#define ESPIPE          29   /* cannot seek on a pipe or socket      */
#define EROFS           30   /* read-only file system                */
#define EPIPE           32   /* nobody will read what is written     */
#define ERANGE          34   /* a result does not fit                */
#define ENAMETOOLONG    36   /* a path or name is too long           */
#define ENOSYS          38   /* no such system call                  */
#define ENOTEMPTY       39   /* directory not empty                  */
#define ELOOP           40   /* too many symbolic links              */
#define ENOTSOCK        88   /* not a socket                         */
#define EDESTADDRREQ    89   /* sendto needs an address              */
#define ENOPROTOOPT     92   /* no such socket option                */
#define EOPNOTSUPP      95   /* not supported                        */
#define EMSGSIZE        90   /* the message is too long                */
#define EADDRINUSE      98   /* that port is taken                   */
#define EAFNOSUPPORT    97   /* not an IPv4 or IPv6 address          */
#define ENETUNREACH    101   /* no way to that network               */
#define ECONNRESET     104   /* the other end broke the connection   */
#define EPROTOTYPE      91   /* a socket of another type is there    */
#define EPROTONOSUPPORT 93   /* no such type of socket               */
#define EOVERFLOW       75   /* the value would be too big           */
#define EISCONN        106   /* connected already                    */
#define ENOTCONN       107   /* not connected                        */
#define ETIMEDOUT      110   /* the time ran out                     */
#define ECONNREFUSED   111   /* nobody is listening there            */
#define EHOSTUNREACH   113   /* that machine does not answer         */
#define EALREADY       114   /* it is connecting already             */
#define EINPROGRESS    115   /* connecting: poll says when it is done */
#define EKEYREJECTED   129   /* no signature, or not a good one      */

#define ENOTSUP     EOPNOTSUPP
#define EWOULDBLOCK EAGAIN
#define ERRNO_MAX   4095    /* -1 to -4095 are errors; anything else is a result */
