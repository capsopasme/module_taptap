// Event log: one line per tap, plus start / reload / errors. Written only when something
// happens (never on a timer), capped at LOG_MAX and rotated once, so flash wear is negligible.
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "taptap.h"

static int log_fd = -1;
static bool log_stderr;

static void log_reopen(void) {
    if (log_fd >= 0) close(log_fd);
    log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
}

void log_init(bool to_stderr) {
    log_stderr = to_stderr;
    mkdir(DATA_DIR, 0700);
    log_reopen();
}

void logmsg(const char *fmt, ...) {
    char line[768];
    struct timeval tv;
    struct tm tm;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &tm);
    int n = (int)strftime(line, sizeof line, "%m-%d %H:%M:%S", &tm);
    n += snprintf(line + n, sizeof line - (size_t)n, ".%03d ", (int)(tv.tv_usec / 1000));
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';

    if (log_stderr) (void)!write(STDERR_FILENO, line, (size_t)n);
    if (log_fd < 0) return;
    struct stat st;
    if (fstat(log_fd, &st) == 0 && st.st_size + n > LOG_MAX) {
        rename(LOG_PATH, LOG_OLD);
        log_reopen();
        if (log_fd < 0) return;
    }
    (void)!write(log_fd, line, (size_t)n);
}
