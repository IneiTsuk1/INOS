#include "network.h"
#include "net.h"
#include "pthread.h"

#define PINGS      4
#define PING_MS    1000
#define SOME_HOST  "example.com"        /* the check looks this up, and connects to its web server */

/* ---- The card ------------------------------------------------------------------------------ */

void card_look(struct card *out) {
    char line[80];
    memset(out, 0, sizeof(*out));
    FILE *f = fopen("/proc/netcard", "re");
    while (f && fgets(line, sizeof(line), f)) {
        char word[8];
        if (sscanf(line, "MAC: %17s", out->mac) == 1) out->there = true;
        if (sscanf(line, "Link: %7s", word) == 1) out->linked = strcmp(word, "up") == 0;
        sscanf(line, "Lease: %u", &out->lease);
        sscanf(line, "Sent: %lu", &out->sent);
        sscanf(line, "Received: %lu", &out->received);
    }
    if (f) fclose(f);
    f = fopen("/proc/net", "re");
    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "Address: %15s", out->address);
        sscanf(line, "Netmask: %15s", out->netmask);
        sscanf(line, "Gateway: %15s", out->router);
        sscanf(line, "DNS: %15s", out->dns);
    }
    if (f) fclose(f);
}

/* ---- The lines, which both threads use --------------------------------------------------------- */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct line lines[MOST_LINES];
static int line_count;
static char advice_text[200];
static bool busy;
static volatile bool stop;
static enum question what;
static char host[128];

/* Add a line that waits for its answer. Its number. */
static int begin(const char *text) {
    pthread_mutex_lock(&lock);
    if (line_count == MOST_LINES) line_count--;
    struct line *l = &lines[line_count++];
    memset(l, 0, sizeof(*l));
    snprintf(l->text, sizeof(l->text), "%s", text);
    int number = line_count - 1;
    pthread_mutex_unlock(&lock);
    return number;
}

static void end(int number, enum verdict verdict, const char *note) {
    pthread_mutex_lock(&lock);
    lines[number].verdict = verdict;
    snprintf(lines[number].note, sizeof(lines[number].note), "%s", note);
    pthread_mutex_unlock(&lock);
}

static void advise(const char *text) {
    pthread_mutex_lock(&lock);
    snprintf(advice_text, sizeof(advice_text), "%s", text);
    pthread_mutex_unlock(&lock);
}

int answers(struct line *out, int most, char *advice, size_t size) {
    pthread_mutex_lock(&lock);
    int count = line_count < most ? line_count : most;
    memcpy(out, lines, (size_t)count * sizeof(*out));
    snprintf(advice, size, "%s", advice_text);
    pthread_mutex_unlock(&lock);
    return count;
}

/* ---- The questions -------------------------------------------------------------------------------- */

static void time_words(char *out, size_t size, int64_t us) {
    snprintf(out, size, us < 10000 ? "%.2f ms" : "%.0f ms", (double)us / 1000);
}

/* From the card outwards: the first that fails is what is wrong. */
static void check(void) {
    struct card card;
    char note[48];
    uint32_t ip;
    card_look(&card);

    int line = begin("Network card");
    end(line, card.there ? GOOD : BAD, card.there ? card.mac : "None was found");
    if (!card.there) {
        advise("INOS found no network card that it has a driver for (Intel e1000e).");
        return;
    }
    line = begin("Cable");
    end(line, card.linked ? GOOD : BAD, card.linked ? "Connected" : "Not connected");
    if (!card.linked) {
        advise("Plug in the network cable, at both ends.");
        return;
    }
    line = begin("Address");
    end(line, card.address[0] ? GOOD : BAD, card.address[0] ? card.address : "None");
    if (!card.address[0]) {
        advise("The network gave this machine no address. Try \"New address\".");
        return;
    }
    line = begin("The router answers");
    if (!parse_ip(card.router, &ip) || ip == 0) {
        end(line, BAD, "There is none");
        advise("The network named no router, so only machines on this network can be reached.");
        return;
    }
    int64_t us = -1;
    for (int i = 0; i < 2 && us < 0 && !stop; i++) us = ping(ip, PING_MS, NULL);
    if (us >= 0) time_words(note, sizeof(note), us);
    end(line, us >= 0 ? GOOD : BAD, us >= 0 ? note : "No answer");
    bool router = us >= 0;                      /* some never answer: go on */
    if (stop) return;

    line = begin("Names are found (" SOME_HOST ")");
    struct net_address web;
    const char *error = resolve_address(SOME_HOST, &web);
    end(line, error ? BAD : GOOD, error ? error : address_text(&web, note));
    if (error) {
        advise(router ? "The router works, but the name server does not know the internet. The router may be offline."
                      : "The router does not answer. Restart it, or try \"New address\".");
        return;
    }
    if (stop) return;
    line = begin("The internet answers");
    web.port = 80;
    int s = socket(SOCKET_TCP);
    bool ok = s >= 0 && connect(s, &web) == 0;
    if (s >= 0) close(s);
    end(line, ok ? GOOD : BAD, ok ? "Connected" : "No answer");
    advise(ok ? "The network works." : "Names are found, but nothing outside answers. Something on the way may block it.");
}

static void ping_host(void) {
    char text[80], note[48], address[INET_TEXT];
    struct net_address ip;
    uint32_t ttl;
    int answered = 0, sent = 0;
    int64_t all = 0;
    int line;
    if (!parse_address(host, &ip)) {
        snprintf(text, sizeof(text), "Look up %.60s", host);
        line = begin(text);
        const char *error = resolve_address(host, &ip);
        end(line, error ? BAD : GOOD, error ? error : address_text(&ip, address));
        if (error) return;
    }
    for (int i = 0; i < PINGS && !stop; i++) {
        snprintf(text, sizeof(text), "%.60s, question %d", host, i + 1);
        line = begin(text);
        int64_t us = ping_address(&ip, PING_MS, &ttl);
        int why = errno;
        sent++;
        if (us >= 0) {
            time_words(note, sizeof(note), us);
            end(line, GOOD, note);
            answered++;
            all += us;
            for (int waited = 0; waited < 1000 && i + 1 < PINGS && !stop; waited += 50) usleep(50000);
        } else {
            end(line, BAD, why == ETIMEDOUT ? "No answer" : why == ENODEV ? "No network card" :
                           why == ENOTCONN ? "No address" : strerror(why));
            if (why != ETIMEDOUT) break;
        }
    }
    if (answered) {
        time_words(note, sizeof(note), all / answered);
        snprintf(text, sizeof(text), "%d of %d answered, in %s on average.", answered, sent, note);
        advise(text);
    } else {
        advise("It did not answer. It may be off, or it may ignore such questions, as many do.");
    }
}

static void look_up(void) {
    char text[80], address[INET_TEXT];
    struct net_address ip;
    snprintf(text, sizeof(text), "%.70s", host);
    int line = begin(text);
    const char *error = resolve_address(host, &ip);
    end(line, error ? BAD : GOOD, error ? error : address_text(&ip, address));
}

static void *work(void *unused) {
    (void)unused;
    if (what == CHECK) check();
    else if (what == PING) ping_host();
    else look_up();
    pthread_mutex_lock(&lock);
    if (stop) snprintf(advice_text, sizeof(advice_text), "Stopped.");
    busy = false;
    pthread_mutex_unlock(&lock);
    return NULL;
}

/* ---- For the window ---------------------------------------------------------------------------------- */

static pthread_t worker;
static bool to_join;

bool asking(void) {
    pthread_mutex_lock(&lock);
    bool now = busy;
    pthread_mutex_unlock(&lock);
    return now;
}

void ask_stop(void) {
    stop = true;
}

bool ask(enum question question, const char *name) {
    if (asking()) return false;
    if (to_join) pthread_join(worker, NULL);
    to_join = false;
    what = question;
    snprintf(host, sizeof(host), "%s", name);
    line_count = 0;
    advice_text[0] = '\0';
    stop = false;
    busy = true;
    if (pthread_create(&worker, NULL, work, NULL) != 0) {
        busy = false;
        return false;
    }
    to_join = true;
    return true;
}
