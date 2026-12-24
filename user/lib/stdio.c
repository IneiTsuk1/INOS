/* Buffered files (stdio.h). A FILE has one buffer, used for reading or
   for writing at a time: switching from one to the other writes out what
   is waiting, or seeks back over what was read ahead. Each stream has a
   mutex, so threads may share one. */
#include "libc.h"
#include "stdio_impl.h"

static struct __file std_in  = { .fd = 0, .flags = FILE_READ | FILE_STATIC,  .mode = _IOFBF, .ungot = -1 };
static struct __file std_out = { .fd = 1, .flags = FILE_WRITE | FILE_STATIC, .mode = _IONBF, .ungot = -1 };
static struct __file std_err = { .fd = 2, .flags = FILE_WRITE | FILE_STATIC, .mode = _IONBF, .ungot = -1 };
FILE *stdin = &std_in, *stdout = &std_out, *stderr = &std_err;

/* Every stream fopen made, after the three standard ones. */
static pthread_mutex_t streams_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *streams;

/* A stream's lock can be taken again by the thread that holds it, as
   POSIX's flockfile needs: Lua locks a stream, then calls ungetc. */
void __stdio_lock(FILE *f) {
    pthread_t self = pthread_self();
    if (__atomic_load_n(&f->owner, __ATOMIC_RELAXED) == self) {
        f->depth++;
        return;
    }
    pthread_mutex_lock(&f->lock);
    __atomic_store_n(&f->owner, self, __ATOMIC_RELAXED);
    f->depth = 1;
}

void __stdio_unlock(FILE *f) {
    if (--f->depth > 0) return;
    __atomic_store_n(&f->owner, NULL, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&f->lock);
}

/* ---- Buffers ---- */

static bool have_buffer(FILE *f) {
    if (f->buffer) return true;
    if (f->mode != _IONBF) {
        size_t size = f->size ? f->size : BUFSIZ;
        f->buffer = malloc(size);
        if (f->buffer) {
            f->size = size;
            f->flags |= FILE_OWN_BUFFER;
            return true;
        }
        f->mode = _IONBF;                       /* no memory: work without */
    }
    f->buffer = f->one;
    f->size = sizeof(f->one);
    return true;
}

static bool write_all(FILE *f, const char *data, size_t n) {
    while (n > 0) {
        ssize_t done = write(f->fd, data, n);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) {
            f->flags |= FILE_ERROR;
            return false;
        }
        data += done;
        n -= (size_t)done;
    }
    return true;
}

/* Write out what is waiting; give back what was read ahead, by seeking
   the descriptor back to where the program has read up to. */
static int flush_locked(FILE *f) {
    int result = 0;
    if (f->write_used) {
        if (!write_all(f, f->buffer, f->write_used)) result = EOF;
        f->write_used = 0;
    }
    size_t ahead = f->read_end - f->read_pos + (f->ungot >= 0);
    if (ahead) {
        lseek(f->fd, -(off_t)ahead, SEEK_CUR);  /* fails on a pipe: then it is lost */
        f->read_pos = f->read_end = 0;
        f->ungot = -1;
    }
    return result;
}

size_t __stdio_write(FILE *f, const char *data, size_t n) {
    if (!(f->flags & FILE_WRITE)) {
        f->flags |= FILE_ERROR;
        errno = EBADF;
        return 0;
    }
    if (f->read_end > f->read_pos || f->ungot >= 0) flush_locked(f);
    if (n == 0) return 0;
    have_buffer(f);
    if (f->mode == _IONBF) return write_all(f, data, n) ? n : 0;
    if (f->write_used + n > f->size) {
        if (flush_locked(f) == EOF) return 0;
        if (n >= f->size) return write_all(f, data, n) ? n : 0;
    }
    memcpy(f->buffer + f->write_used, data, n);
    f->write_used += n;
    if (f->mode == _IOLBF && memchr(data, '\n', n) && flush_locked(f) == EOF) return 0;
    return n;
}

/* Fill the buffer; false at the end or on an error (which it marks). */
static bool refill(FILE *f) {
    if (!(f->flags & FILE_READ)) {
        f->flags |= FILE_ERROR;
        errno = EBADF;
        return false;
    }
    if (f->write_used && flush_locked(f) == EOF) return false;
    if (f->flags & FILE_EOF) return false;      /* until clearerr: Ctrl+D ends a terminal's input once */
    /* About to wait for input: show what was printed first (a prompt). */
    if (f == stdin && stdout->write_used) fflush(stdout);
    have_buffer(f);
    ssize_t n;
    do n = read(f->fd, f->buffer, f->size); while (n < 0 && errno == EINTR);
    if (n <= 0) {
        f->flags |= n == 0 ? FILE_EOF : FILE_ERROR;
        return false;
    }
    f->read_pos = 0;
    f->read_end = (size_t)n;
    return true;
}

int __stdio_getc(FILE *f) {
    if (f->ungot >= 0) {
        int c = f->ungot;
        f->ungot = -1;
        return c;
    }
    if (f->read_pos == f->read_end && !refill(f)) return EOF;
    return (unsigned char)f->buffer[f->read_pos++];
}

/* ---- Opening and closing ---- */

/* "r", "w", "a", each with an optional "+", and "b", "x" and "e"
   anywhere after the first letter. */
static int open_flags(const char *mode, unsigned *flags) {
    int o;
    switch (mode[0]) {
    case 'r': o = O_RDONLY; *flags = FILE_READ; break;
    case 'w': o = O_WRONLY | O_CREAT | O_TRUNC; *flags = FILE_WRITE; break;
    case 'a': o = O_WRONLY | O_CREAT | O_APPEND; *flags = FILE_WRITE; break;
    default: errno = EINVAL; return -1;
    }
    for (const char *p = mode + 1; *p; p++) {
        if (*p == '+') {
            o = (o & ~(O_RDONLY | O_WRONLY)) | O_RDWR;
            *flags = FILE_READ | FILE_WRITE;
        } else if (*p == 'x') {
            o |= O_EXCL;
        } else if (*p == 'e') {
            o |= O_CLOEXEC;
        }
    }
    return o;
}

static FILE *new_stream(int fd, unsigned flags) {
    FILE *f = calloc(1, sizeof(*f));
    if (f == NULL) return NULL;
    f->fd = fd;
    f->flags = flags;
    f->mode = isatty(fd) ? _IOLBF : _IOFBF;
    f->ungot = -1;
    pthread_mutex_lock(&streams_lock);
    f->next = streams;
    streams = f;
    pthread_mutex_unlock(&streams_lock);
    return f;
}

FILE *fopen(const char *path, const char *mode) {
    unsigned flags;
    int o = open_flags(mode, &flags);
    if (o < 0) return NULL;
    int fd = open(path, o, 0666);
    if (fd < 0) return NULL;
    FILE *f = new_stream(fd, flags);
    if (f == NULL) close(fd);
    return f;
}

FILE *fdopen(int fd, const char *mode) {
    unsigned flags;
    if (open_flags(mode, &flags) < 0) return NULL;
    if (fcntl(fd, F_GETFD) < 0) return NULL;   /* EBADF */
    return new_stream(fd, flags);
}

static void unlink_stream(FILE *f) {
    pthread_mutex_lock(&streams_lock);
    for (FILE **p = &streams; *p; p = &(*p)->next) {
        if (*p == f) {
            *p = f->next;
            break;
        }
    }
    pthread_mutex_unlock(&streams_lock);
}

int fclose(FILE *f) {
    __stdio_lock(f);
    int result = f->flags & FILE_WRITE ? flush_locked(f) : 0;
    if (close(f->fd) < 0) result = EOF;
    if (f->remove_path) {
        unlink(f->remove_path);
        free(f->remove_path);
    }
    if (f->flags & FILE_OWN_BUFFER) free(f->buffer);
    __stdio_unlock(f);
    if (f->flags & FILE_STATIC) {
        f->buffer = NULL;
        f->flags = FILE_STATIC;                 /* closed: every call fails */
        f->fd = -1;
    } else {
        unlink_stream(f);
        free(f);
    }
    return result;
}

FILE *freopen(const char *path, const char *mode, FILE *f) {
    unsigned flags;
    int o = open_flags(mode, &flags);
    if (o < 0) return NULL;
    __stdio_lock(f);
    if (f->flags & FILE_WRITE) flush_locked(f);
    f->read_pos = f->read_end = 0;
    f->ungot = -1;
    int fd = path ? open(path, o, 0666) : dup(f->fd);
    if (fd < 0) {
        __stdio_unlock(f);
        return NULL;
    }
    /* Keep the descriptor number: freopen("x", "r", stdin) must be fd 0. */
    if (f->fd >= 0 && fd != f->fd) {
        dup2(fd, f->fd);
        close(fd);
        fd = f->fd;
    }
    f->fd = fd;
    f->flags = (f->flags & (FILE_STATIC | FILE_OWN_BUFFER)) | flags;
    __stdio_unlock(f);
    return f;
}

int fflush(FILE *f) {
    if (f == NULL) {
        int result = 0;
        FILE *standard[] = { stdout, stderr };
        for (int i = 0; i < 2; i++) if (fflush(standard[i]) == EOF) result = EOF;
        pthread_mutex_lock(&streams_lock);
        for (FILE *s = streams; s; s = s->next) {
            if (!(s->flags & FILE_WRITE) || s->write_used == 0) continue;
            __stdio_lock(s);
            if (flush_locked(s) == EOF) result = EOF;
            __stdio_unlock(s);
        }
        pthread_mutex_unlock(&streams_lock);
        return result;
    }
    __stdio_lock(f);
    int result = flush_locked(f);
    __stdio_unlock(f);
    return result;
}

int setvbuf(FILE *f, char *buffer, int mode, size_t size) {
    if (mode != _IOFBF && mode != _IOLBF && mode != _IONBF) {
        errno = EINVAL;
        return -1;
    }
    __stdio_lock(f);
    flush_locked(f);
    if (f->flags & FILE_OWN_BUFFER) free(f->buffer);
    f->flags &= ~FILE_OWN_BUFFER;
    f->buffer = NULL;
    f->size = 0;
    f->mode = mode;
    if (mode != _IONBF && buffer && size) {
        f->buffer = buffer;
        f->size = size;
    } else if (mode != _IONBF && size) {
        f->size = size;                         /* malloc'd at first use */
    }
    __stdio_unlock(f);
    return 0;
}

void setbuf(FILE *f, char *buffer) {
    setvbuf(f, buffer, buffer ? _IOFBF : _IONBF, BUFSIZ);
}

int fileno(FILE *f) {
    return f->fd;
}

/* ---- Reading ---- */

size_t fread(void *to, size_t size, size_t count, FILE *f) {
    if (size == 0 || count == 0) return 0;
    size_t want = size * count, got = 0;
    if (want / size != count) return 0;
    char *out = to;
    __stdio_lock(f);
    if (f->ungot >= 0 && want > 0) {
        out[got++] = (char)f->ungot;
        f->ungot = -1;
    }
    while (got < want) {
        size_t buffered = f->read_end - f->read_pos;
        if (buffered) {
            size_t n = buffered < want - got ? buffered : want - got;
            memcpy(out + got, f->buffer + f->read_pos, n);
            f->read_pos += n;
            got += n;
            continue;
        }
        /* A big read goes straight into the caller's memory. */
        if (f->buffer && want - got >= f->size && (f->flags & FILE_READ) && f->write_used == 0 &&
            !(f->flags & FILE_EOF)) {
            ssize_t n;
            do n = read(f->fd, out + got, want - got); while (n < 0 && errno == EINTR);
            if (n <= 0) {
                f->flags |= n == 0 ? FILE_EOF : FILE_ERROR;
                break;
            }
            got += (size_t)n;
            continue;
        }
        if (!refill(f)) break;
    }
    __stdio_unlock(f);
    return got / size;
}

int fgetc(FILE *f) {
    __stdio_lock(f);
    int c = __stdio_getc(f);
    __stdio_unlock(f);
    return c;
}

int getc(FILE *f) { return fgetc(f); }
int getchar(void) { return fgetc(stdin); }

int ungetc(int c, FILE *f) {
    if (c == EOF) return EOF;
    __stdio_lock(f);
    int result = EOF;
    if (f->ungot < 0) {
        f->ungot = (unsigned char)c;
        f->flags &= ~FILE_EOF;
        result = (unsigned char)c;
    }
    __stdio_unlock(f);
    return result;
}

char *fgets(char *line, int size, FILE *f) {
    if (size <= 0) return NULL;
    int n = 0;
    __stdio_lock(f);
    while (n + 1 < size) {
        /* Copy straight from the buffer up to a newline. */
        if (f->ungot < 0 && f->read_pos < f->read_end) {
            size_t room = (size_t)(size - 1 - n), have = f->read_end - f->read_pos;
            size_t take = have < room ? have : room;
            char *start = f->buffer + f->read_pos;
            char *newline = memchr(start, '\n', take);
            if (newline) take = (size_t)(newline - start) + 1;
            memcpy(line + n, start, take);
            f->read_pos += take;
            n += (int)take;
            if (newline) break;
            continue;
        }
        int c = __stdio_getc(f);
        if (c == EOF) break;
        line[n++] = (char)c;
        if (c == '\n') break;
    }
    __stdio_unlock(f);
    if (n == 0) return NULL;
    line[n] = '\0';
    return line;
}

ssize_t getdelim(char **line, size_t *size, int delimiter, FILE *f) {
    if (line == NULL || size == NULL) {
        errno = EINVAL;
        return -1;
    }
    size_t n = 0;
    __stdio_lock(f);
    for (;;) {
        int c = __stdio_getc(f);
        if (c == EOF) break;
        if (n + 2 > *size || *line == NULL) {
            size_t bigger = *size < 64 ? 128 : *size * 2;
            char *p = realloc(*line, bigger);
            if (p == NULL) {
                __stdio_unlock(f);
                return -1;
            }
            *line = p;
            *size = bigger;
        }
        (*line)[n++] = (char)c;
        if (c == delimiter) break;
    }
    __stdio_unlock(f);
    if (n == 0) return -1;
    (*line)[n] = '\0';
    return (ssize_t)n;
}

ssize_t getline(char **line, size_t *size, FILE *f) {
    return getdelim(line, size, '\n', f);
}

int64_t read_line(char *line, size_t size) {
    size_t n = 0;
    int c;
    __stdio_lock(stdin);
    while ((c = __stdio_getc(stdin)) != EOF && c != '\n') {
        if (n + 1 < size) line[n++] = (char)c;
    }
    __stdio_unlock(stdin);
    if (size) line[n] = '\0';
    return c == EOF && n == 0 ? -1 : (int64_t)n;
}

/* ---- Writing ---- */

size_t fwrite(const void *from, size_t size, size_t count, FILE *f) {
    if (size == 0 || count == 0) return 0;
    size_t n = size * count;
    if (n / size != count) return 0;
    __stdio_lock(f);
    size_t done = __stdio_write(f, from, n);
    __stdio_unlock(f);
    return done / size;
}

int fputc(int c, FILE *f) {
    char ch = (char)c;
    __stdio_lock(f);
    size_t done = __stdio_write(f, &ch, 1);
    __stdio_unlock(f);
    return done == 1 ? (unsigned char)ch : EOF;
}

int putc(int c, FILE *f) { return fputc(c, f); }
int putchar(int c) { return fputc(c, stdout); }

int fputs(const char *s, FILE *f) {
    size_t n = strlen(s);
    return fwrite(s, 1, n, f) == n ? (int)n : EOF;
}

int puts(const char *s) {
    /* One write for an unbuffered stdout: the text and its newline. */
    size_t n = strlen(s);
    char small[256];
    __stdio_lock(stdout);
    size_t done;
    if (n < sizeof(small)) {
        memcpy(small, s, n);
        small[n] = '\n';
        done = __stdio_write(stdout, small, n + 1);
    } else {
        done = __stdio_write(stdout, s, n);
        if (done == n) done += __stdio_write(stdout, "\n", 1);
    }
    __stdio_unlock(stdout);
    return done == n + 1 ? (int)n + 1 : EOF;
}

/* ---- Unlocked, with flockfile ---- */

int getc_unlocked(FILE *f) { return __stdio_getc(f); }
int getchar_unlocked(void) { return __stdio_getc(stdin); }

int putc_unlocked(int c, FILE *f) {
    char ch = (char)c;
    return __stdio_write(f, &ch, 1) == 1 ? (unsigned char)ch : EOF;
}

int putchar_unlocked(int c) { return putc_unlocked(c, stdout); }
void flockfile(FILE *f) { __stdio_lock(f); }
void funlockfile(FILE *f) { __stdio_unlock(f); }
int ftrylockfile(FILE *f) {
    pthread_t self = pthread_self();
    if (__atomic_load_n(&f->owner, __ATOMIC_RELAXED) == self) {
        f->depth++;
        return 0;
    }
    if (pthread_mutex_trylock(&f->lock) != 0) return -1;
    __atomic_store_n(&f->owner, self, __ATOMIC_RELAXED);
    f->depth = 1;
    return 0;
}

/* ---- Where we are ---- */

off_t ftello(FILE *f) {
    __stdio_lock(f);
    off_t at = lseek(f->fd, 0, SEEK_CUR);
    if (at >= 0) at = at - (off_t)(f->read_end - f->read_pos) - (f->ungot >= 0) + (off_t)f->write_used;
    __stdio_unlock(f);
    return at;
}

long ftell(FILE *f) { return (long)ftello(f); }

int fseeko(FILE *f, off_t offset, int whence) {
    __stdio_lock(f);
    int result = 0;
    if (f->write_used && flush_locked(f) == EOF) result = -1;
    if (whence == SEEK_CUR) offset -= (off_t)(f->read_end - f->read_pos) + (f->ungot >= 0);
    f->read_pos = f->read_end = 0;
    f->ungot = -1;
    if (result == 0 && lseek(f->fd, offset, whence) < 0) result = -1;
    if (result == 0) f->flags &= ~FILE_EOF;
    __stdio_unlock(f);
    return result;
}

int fseek(FILE *f, long offset, int whence) { return fseeko(f, offset, whence); }

void rewind(FILE *f) {
    fseeko(f, 0, SEEK_SET);
    clearerr(f);
}

int fgetpos(FILE *f, fpos_t *position) {
    off_t at = ftello(f);
    if (at < 0) return -1;
    *position = at;
    return 0;
}

int fsetpos(FILE *f, const fpos_t *position) { return fseeko(f, *position, SEEK_SET); }
int feof(FILE *f) { return (f->flags & FILE_EOF) != 0; }
int ferror(FILE *f) { return (f->flags & FILE_ERROR) != 0; }

void clearerr(FILE *f) {
    __stdio_lock(f);
    f->flags &= ~(FILE_EOF | FILE_ERROR);
    __stdio_unlock(f);
}

/* ---- Files and programs ---- */

int remove(const char *path) {
    if (unlink(path) == 0) return 0;
    if (errno == EISDIR || errno == EPERM) return rmdir(path);
    return -1;
}

static void random_name(char *x) {
    static const char set[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    unsigned char bytes[6];
    if (getrandom(bytes, sizeof(bytes), 0) != sizeof(bytes)) {
        for (int i = 0; i < 6; i++) bytes[i] = (unsigned char)rand();
    }
    for (int i = 0; i < 6; i++) x[i] = set[bytes[i] % (sizeof(set) - 1)];
}

int mkstemp(char *template_name) {
    size_t n = strlen(template_name);
    if (n < 6 || strcmp(template_name + n - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }
    for (int tries = 0; tries < 100; tries++) {
        random_name(template_name + n - 6);
        int fd = open(template_name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

/* The same for a directory, which only we may use. */
char *mkdtemp(char *template_name) {
    size_t n = strlen(template_name);
    errno = EINVAL;
    if (n < 6 || strcmp(template_name + n - 6, "XXXXXX") != 0) return NULL;
    for (int tries = 0; tries < 100; tries++) {
        random_name(template_name + n - 6);
        if (mkdir(template_name, 0700) == 0) return template_name;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}

char *tmpnam(char *name) {
    static char own[L_tmpnam];
    if (name == NULL) name = own;
    for (int tries = 0; tries < 100; tries++) {
        memcpy(name, P_tmpdir "/tmp", 8);
        random_name(name + 8);
        name[14] = '\0';
        if (access(name, F_OK) < 0) return name;
    }
    return NULL;
}

FILE *tmpfile(void) {
    char path[] = P_tmpdir "/tmpXXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return NULL;
    FILE *f = new_stream(fd, FILE_READ | FILE_WRITE);
    if (f) f->remove_path = strdup(path);
    if (f == NULL || f->remove_path == NULL) {
        if (f) fclose(f);
        else close(fd);
        unlink(path);
        return NULL;
    }
    return f;
}

FILE *popen(const char *command, const char *mode) {
    bool reading = mode[0] == 'r';
    if ((mode[0] != 'r' && mode[0] != 'w')) {
        errno = EINVAL;
        return NULL;
    }
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return NULL;
    }
    if (pid == 0) {
        dup2(reading ? fds[1] : fds[0], reading ? STDOUT_FILENO : STDIN_FILENO);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    close(reading ? fds[1] : fds[0]);
    int fd = reading ? fds[0] : fds[1];
    FILE *f = new_stream(fd, reading ? FILE_READ : FILE_WRITE);
    if (f == NULL) {
        close(fd);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    f->pid = pid;
    return f;
}

int pclose(FILE *f) {
    pid_t pid = f->pid;
    fclose(f);
    int status;
    pid_t got;
    do got = waitpid(pid, &status, 0); while (got < 0 && errno == EINTR);
    return got < 0 ? -1 : status;
}
