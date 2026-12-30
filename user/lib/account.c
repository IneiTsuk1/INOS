#include "account.h"
#include "crypt.h"
#include "ctype.h"
#include "errno.h"
#include "shadow.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "termios.h"
#include "unistd.h"
#include "fcntl.h"
#include "sys/stat.h"

#define FIRST_PERSON 1000               /* people's ids start here (adduser.c) */
#define NOBODY       65534

int account_read_line(const char *prompt, char *out, size_t size, bool secret) {
    struct termios saved, quiet;
    bool restore = false;
    if (prompt) fputs(prompt, stderr);
    if (secret && tcgetattr(0, &saved) == 0) {
        quiet = saved;
        quiet.c_lflag &= ~(tcflag_t)ECHO;
        quiet.c_lflag |= ECHONL;                        /* but still go to the next line */
        restore = tcsetattr(0, TCSAFLUSH, &quiet) == 0;
    }
    size_t n = 0;
    int result = -1;
    for (;;) {
        char c;
        if (read(0, &c, 1) != 1) break;                 /* end of input */
        if (c == '\n') {
            result = 0;
            break;
        }
        if (n + 1 < size) out[n++] = c;
        else result = -2;                               /* too long: read the rest, then fail */
    }
    if (restore) tcsetattr(0, TCSANOW, &saved);
    out[n] = '\0';
    if (result != 0) {
        memset(out, 0, size);
        return -1;
    }
    return 0;
}

bool account_check(const char *name, const char *password) {
    struct spwd *sp = getspnam(name);
    bool ok = false;
    if (sp && sp->sp_pwdp[0] == '$') {                 /* "!", "*" and "" lock the account */
        char *hash = crypt(password, sp->sp_pwdp);
        ok = hash != NULL && crypt_equal(hash, sp->sp_pwdp);
        if (hash) memset(hash, 0, strlen(hash));
    }
    if (sp) memset(sp->sp_pwdp, 0, strlen(sp->sp_pwdp));
    if (!ok) sleep(1);
    return ok;
}

int account_set_password(const char *name, const char *password) {
    char *hash = NULL;
    if (password) {
        char *setting = crypt_new_setting();
        hash = setting ? crypt(password, setting) : NULL;
        if (hash == NULL) {
            errno = EIO;
            return -1;
        }
    }
    FILE *in = fopen("/etc/shadow", "r");
    if (in == NULL) return -1;
    int fd = open("/etc/shadow.new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (out == NULL) {
        if (fd >= 0) close(fd);
        fclose(in);
        return -1;
    }
    char line[512];
    bool found = false, ok = true;
    size_t length = strlen(name);
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, name, length) == 0 && line[length] == ':') {
            /* name:hash:rest -> name:new hash:rest */
            char *rest = strchr(line + length + 1, ':');
            if (fprintf(out, "%s:%s%s", name, hash ? hash : "!", rest ? rest : "::::::\n") < 0) ok = false;
            found = true;
        } else if (fputs(line, out) < 0) {
            ok = false;
        }
    }
    if (!found && fprintf(out, "%s:%s::::::\n", name, hash ? hash : "!") < 0) ok = false;
    if (hash) memset(hash, 0, strlen(hash));
    memset(line, 0, sizeof(line));
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (!ok || rename("/etc/shadow.new", "/etc/shadow") != 0) {
        int saved = errno ? errno : EIO;
        unlink("/etc/shadow.new");
        errno = saved;
        return -1;
    }
    return 0;
}

bool account_valid_name(const char *name) {
    if (strlen(name) > 31 || !(islower((unsigned char)*name) || *name == '_')) return false;
    for (const char *p = name; *p; p++) {
        if (!islower((unsigned char)*p) && !isdigit((unsigned char)*p) && *p != '_' && *p != '-') return false;
    }
    return true;
}

bool account_is_person(uid_t id) {
    return id >= FIRST_PERSON && id < NOBODY;
}

/* Write `path` again without the line that begins with "name:". */
static int drop_line(const char *path, const char *name, mode_t mode) {
    char fresh[64], line[512];
    size_t length = strlen(name);
    bool ok = true, starts = true, dropping = false;
    snprintf(fresh, sizeof(fresh), "%s.new", path);
    FILE *in = fopen(path, "re");
    if (in == NULL) return -1;
    int fd = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    FILE *out = fd >= 0 && fchmod(fd, mode) == 0 ? fdopen(fd, "w") : NULL;
    if (out == NULL) {
        int saved = errno;
        if (fd >= 0) close(fd);
        fclose(in);
        unlink(fresh);
        errno = saved;
        return -1;
    }
    while (fgets(line, sizeof(line), in)) {             /* a long line comes in pieces */
        if (starts) dropping = strncmp(line, name, length) == 0 && line[length] == ':';
        starts = strchr(line, '\n') != NULL;
        if (!dropping && fputs(line, out) < 0) ok = false;
    }
    if (ferror(in)) ok = false;
    memset(line, 0, sizeof(line));
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (ok && rename(fresh, path) == 0) return 0;
    int saved = errno ? errno : EIO;
    unlink(fresh);
    errno = saved;
    return -1;
}

int account_remove(const char *name) {
    if (drop_line("/etc/passwd", name, 0644) != 0) return -1;
    if (drop_line("/etc/shadow", name, 0600) != 0) return -1;
    return drop_line("/etc/group", name, 0644);
}

int account_become(const struct passwd *pw) {
    if (setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0) return -1;
    if (chdir(pw->pw_dir) != 0) chdir("/");             /* no home: start at the top */
    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("LOGNAME", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell[0] ? pw->pw_shell : "/bin/sh", 1);
    return 0;
}
