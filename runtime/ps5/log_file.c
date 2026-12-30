// The log file: <data root>/log.txt, this session's; log.1.txt .. log.5.txt, the ones before it (ps5_log_file_open).
// Everything the title prints ends in sceKernelDebugOutText - ps5_logf's lines (log.c), stderr's (the SDK's pipe thread) -
// and the link sends that through here (--wrap, ps5/tools/build-odyssey.sh). The console's own log holds 64 KB, minutes of
// play, and is gone with the title: a session ended on its 257th guest thread and nothing was left to say so (14.42,
// 2026-12-30). Written by the logger's and the pipe's threads: the game's never wait for it.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../platform.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { SESSIONS = 5, LINE = 2400 };
#define FILE_BYTES (24ull << 20)  // (past it the file goes on as a new one; the part before it: log.part.txt)

int __real_sceKernelDebugOutText(int channel, const char *text);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char folder[256], path[300];
static char early[8192];  // (the lines from before the file)
static size_t early_n;
static uint64_t bytes, t0;
static int fd = -1;

const char *ps5_log_file(void) { return path; }

// (lock)
static void put(const char *s, size_t n) {
    if (fd < 0) {
        if (n > sizeof early - early_n) n = sizeof early - early_n;
        memcpy(early + early_n, s, n);
        early_n += n;
    } else if (write(fd, s, n) == (ssize_t)n) bytes += n;
}

// (lock)
static void file_new(void) {
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0666);
    bytes = 0;
}

int __wrap_sceKernelDebugOutText(int channel, const char *text) {
    const char *s = text;
    if (!strncmp(s, "odyssey: ", 9)) s += 9;
    else if (!strncmp(s, "savagewind: ", 12)) s += 12;
    char line[LINE];
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&lock);
    if (!t0) t0 = now;
    int n = snprintf(line, sizeof line, "%9.3f %s", (double)(now - t0) / 1e9, s);
    if (n >= (int)sizeof line) n = (int)sizeof line - 1, line[n - 1] = '\n';
    if (n > 0) put(line, (size_t)n);
    if (bytes > FILE_BYTES) {
        char part[300];
        snprintf(part, sizeof part, "%s/log.part.txt", folder);
        close(fd);
        unlink(part);
        rename(path, part);
        file_new();
    }
    pthread_mutex_unlock(&lock);
    return __real_sceKernelDebugOutText(channel, text);
}

void ps5_log_file_open(const char *dir) {
    char from[300], to[300], date[64];
    pthread_mutex_lock(&lock);
    snprintf(folder, sizeof folder, "%s", dir);
    snprintf(path, sizeof path, "%s/log.txt", dir);
    for (int i = SESSIONS; i > 0; i--) {
        snprintf(to, sizeof to, "%s/log.%d.txt", dir, i);
        if (i > 1) snprintf(from, sizeof from, "%s/log.%d.txt", dir, i - 1);
        else snprintf(from, sizeof from, "%s", path);
        if (access(from, F_OK)) continue;
        unlink(to);
        rename(from, to);
    }
    file_new();
    if (fd >= 0) {
        time_t now = time(NULL);
        struct tm utc;
        gmtime_r(&now, &utc);
        put(date, strftime(date, sizeof date, "started %Y-%m-%d %H:%M:%S UTC\n", &utc));
        put(early, early_n);
    } else path[0] = 0;
    early_n = 0;
    pthread_mutex_unlock(&lock);
    if (!path[0]) ps5_logf("[log] no log file in %s\n", dir);
}

// The corner pop-up: why the title closes
void ps5_notify(const char *format, ...) {
    struct { char reserved[45]; char message[3075]; } request;
    memset(&request, 0, sizeof request);
    va_list args;
    va_start(args, format);
    vsnprintf(request.message, sizeof request.message, format, args);
    va_end(args);
    fprintf(stderr, "[ps5] %s\n", request.message);
    sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
}
