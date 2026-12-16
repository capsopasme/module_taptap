// Fake libandroid for the host integration test (tests/integration.py): ALooper on epoll and
// the sensors taptapd uses. Built as libandroid.so; the daemon loads it with dlopen, as it
// loads the real one on the phone.
//
//   FAKE_TAP_FIFO      FIFO; each line "2" / "3" written to it becomes one dbtap event
//   FAKE_POCKET_FILE   read each time the pocket sensor is enabled: a distance to report at
//                      once, or empty for no answer (timeout path)
//   FAKE_SENSOR_LOG    enable / disable calls are appended here
//   FAKE_NO_WAKEUP=1   only the non-wake-up dbtap sensor exists
//   FAKE_AGE_FILE      milliseconds each dbtap event is reported to have waited (default 0; negative: stamped in
//                      the future; the word "zero": no timestamp at all)
//   FAKE_NO_MGR_FILE   while this file exists, ASensorManager_getInstanceForPackage fails (sensorservice not up yet)
#define _GNU_SOURCE
#include <android/looper.h>
#include <android/sensor.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h>

struct ALooper {
    int ep;
};
static struct ALooper L = {-1};

ALooper *ALooper_prepare(int opts) {
    (void)opts;
    if (L.ep < 0) L.ep = epoll_create1(EPOLL_CLOEXEC);
    return &L;
}

int ALooper_addFd(ALooper *l, int fd, int ident, int events, ALooper_callbackFunc cb, void *data) {
    (void)events, (void)cb, (void)data;
    struct epoll_event e = {.events = EPOLLIN, .data.u64 = ((uint64_t)(uint32_t)ident << 32) | (uint32_t)fd};
    return epoll_ctl(l->ep, EPOLL_CTL_ADD, fd, &e) ? -1 : 1;
}

int ALooper_pollOnce(int timeout, int *outFd, int *outEvents, void **outData) {
    struct epoll_event e;
    int n = epoll_wait(L.ep, &e, 1, timeout);
    if (n < 0) return errno == EINTR ? ALOOPER_POLL_WAKE : ALOOPER_POLL_ERROR;
    if (n == 0) return ALOOPER_POLL_TIMEOUT;
    int ev = 0;
    if (e.events & EPOLLIN) ev |= ALOOPER_EVENT_INPUT;
    if (e.events & EPOLLHUP) ev |= ALOOPER_EVENT_HANGUP;
    if (e.events & EPOLLERR) ev |= ALOOPER_EVENT_ERROR;
    if (outFd) *outFd = (int)(uint32_t)e.data.u64;
    if (outEvents) *outEvents = ev;
    if (outData) *outData = NULL;
    return (int)(e.data.u64 >> 32);
}

struct ASensor {
    int type;
    bool wakeup;
    const char *name;
    int handle;
};
static const struct ASensor DBTAP_W = {33171045, true, "dbtap_v2  Wakeup", 0x010005ac};
static const struct ASensor DBTAP_NW = {33171045, false, "dbtap_v2  Non-wakeup", 0x010005ab};
static const struct ASensor POCKET = {33171095, false, "pocket_mode  Non-wakeup", 0x0100079f};

struct ASensorManager {
    int dummy;
};
static struct ASensorManager M;

struct ASensorEventQueue {
    int fd;  // dbtap: the FIFO; pocket: read end of a socketpair
    int wr;
    bool pocket;
    const ASensor *enabled;
};

static void slog(const char *what, const ASensor *s) {
    const char *p = getenv("FAKE_SENSOR_LOG");
    if (!p) return;
    FILE *f = fopen(p, "a");
    if (!f) return;
    fprintf(f, "%s %s\n", what, s->name);
    fclose(f);
}

ASensorManager *ASensorManager_getInstanceForPackage(const char *pkg) {
    (void)pkg;
    const char *nm = getenv("FAKE_NO_MGR_FILE");
    if (nm && access(nm, F_OK) == 0) return NULL;
    return &M;
}

ASensor const *ASensorManager_getDefaultSensorEx(ASensorManager *m, int type, bool wakeUp) {
    (void)m;
    if (type == 33171045) return wakeUp ? (getenv("FAKE_NO_WAKEUP") ? NULL : &DBTAP_W) : &DBTAP_NW;
    if (type == 33171095) return wakeUp ? NULL : &POCKET;
    return NULL;
}

ASensor const *ASensorManager_getDefaultSensor(ASensorManager *m, int type) {
    return ASensorManager_getDefaultSensorEx(m, type, false);
}

ASensorEventQueue *ASensorManager_createEventQueue(ASensorManager *m, ALooper *l, int ident,
                                                   ALooper_callbackFunc cb, void *data) {
    (void)m, (void)cb, (void)data;
    static int n;
    struct ASensorEventQueue *q = calloc(1, sizeof *q);
    if (n++ == 0) {  // taptapd creates the dbtap queue first
        q->fd = open(getenv("FAKE_TAP_FIFO"), O_RDWR | O_NONBLOCK);  // like the real queue: no CLOEXEC
        q->wr = -1;
    } else {
        int sv[2];
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv);
        q->fd = sv[0];
        q->wr = sv[1];
        q->pocket = true;
    }
    if (q->fd < 0) return NULL;
    ALooper_addFd(l, q->fd, ident, ALOOPER_EVENT_INPUT, NULL, NULL);
    return q;
}

int ASensorEventQueue_registerSensor(ASensorEventQueue *q, ASensor const *s, int32_t a, int64_t b) {
    (void)a, (void)b;
    q->enabled = s;
    slog("enable", s);
    if (q->pocket) {
        const char *p = getenv("FAKE_POCKET_FILE");
        FILE *f = p ? fopen(p, "r") : NULL;
        char line[32] = "";
        if (f) {
            if (!fgets(line, sizeof line, f)) line[0] = 0;
            fclose(f);
        }
        if (line[0] && line[0] != '\n') {
            ASensorEvent ev = {.version = sizeof ev, .type = 33171095};
            ev.data[0] = strtof(line, NULL);
            (void)!write(q->wr, &ev, sizeof ev);
        }
    }
    return 0;
}

int ASensorEventQueue_enableSensor(ASensorEventQueue *q, ASensor const *s) {
    return ASensorEventQueue_registerSensor(q, s, 0, 0);
}

int ASensorEventQueue_disableSensor(ASensorEventQueue *q, ASensor const *s) {
    q->enabled = NULL;
    slog("disable", s);
    return 0;
}

ssize_t ASensorEventQueue_getEvents(ASensorEventQueue *q, ASensorEvent *events, size_t count) {
    if (q->pocket) {
        ssize_t n = read(q->fd, events, sizeof *events);
        return n == (ssize_t)sizeof *events ? 1 : 0;
    }
    // dbtap: one line per event; events while the sensor is disabled are lost, as on the hub
    char buf[64];
    size_t got = 0;
    ssize_t n;
    while (got < count && (n = read(q->fd, buf, 2)) == 2) {
        if (!q->enabled) continue;
        memset(&events[got], 0, sizeof events[got]);
        events[got].version = sizeof events[got];
        events[got].type = 33171045;
        events[got].data[0] = (float)(buf[0] - '0');
        {
            long age = 0;
            char tok[32] = "";
            const char *ap = getenv("FAKE_AGE_FILE");
            FILE *af = ap ? fopen(ap, "r") : NULL;
            if (af) { if (fscanf(af, "%31s", tok) != 1) tok[0] = '\0'; fclose(af); }
            age = atol(tok);
            struct timespec ts; clock_gettime(CLOCK_BOOTTIME, &ts);
            events[got].timestamp = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec - age * 1000000LL;
            // a freshly booted CI VM can have less uptime than the age asked for: stay positive, or the
            // event would count as "no timestamp"
            if (events[got].timestamp <= 0) events[got].timestamp = 1;
            if (strcmp(tok, "zero") == 0) events[got].timestamp = 0;  // an event without a timestamp
        }
        got++;
    }
    return (ssize_t)got;
}

const char *ASensor_getName(ASensor const *s) { return s->name; }
int ASensor_getHandle(ASensor const *s) { return s->handle; }
bool ASensor_isWakeUpSensor(ASensor const *s) { return s->wakeup; }
