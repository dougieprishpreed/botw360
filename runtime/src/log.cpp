// Logging (botw360): lines go to the platform's sink (stderr + runtime.log on the test host,
// botw360.log beside default.xex on the console). Derived from BotW-Native's log.cpp (MIT).
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

#include "platform.h"

int g_log_level = 0;

void log_set_file(const char*) {}

static double now_s() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

void log_write(const char* fmt, ...) {
    static const double t0 = now_s();
    char buf[1024];
    int n = snprintf(buf, sizeof buf, "[%8.3f] ", now_s() - t0);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    plat::log_line(buf);
}
