/*
 * log.h — Lightweight logging macros for fservd/fget
 *
 * Four levels: DEBUG (verbose only), INFO, WARN, ERR.
 * All output goes to stderr so it doesn't interfere with data on stdout.
 */

#ifndef LOG_H
#define LOG_H

#include <stdio.h>
#include <time.h>

/* Set to 1 by -v flag to enable debug output */
extern int g_verbose;

#define LOG_DEBUG(fmt, ...) do {                                         \
    if (g_verbose) {                                                    \
        time_t _t = time(NULL);                                         \
        struct tm _tm;                                                  \
        localtime_r(&_t, &_tm);                                         \
        fprintf(stderr, "[DEBUG %02d:%02d:%02d %s:%d] " fmt "\n",       \
                _tm.tm_hour, _tm.tm_min, _tm.tm_sec,                    \
                __FILE__, __LINE__, ##__VA_ARGS__);                     \
    }                                                                   \
} while (0)

#define LOG_INFO(fmt, ...) do {                                         \
    time_t _t = time(NULL);                                             \
    struct tm _tm;                                                      \
    localtime_r(&_t, &_tm);                                             \
    fprintf(stderr, "[INFO  %02d:%02d:%02d] " fmt "\n",                 \
            _tm.tm_hour, _tm.tm_min, _tm.tm_sec, ##__VA_ARGS__);       \
} while (0)

#define LOG_ERR(fmt, ...) do {                                          \
    time_t _t = time(NULL);                                             \
    struct tm _tm;                                                      \
    localtime_r(&_t, &_tm);                                             \
    fprintf(stderr, "[ERROR %02d:%02d:%02d %s:%d] " fmt "\n",           \
            _tm.tm_hour, _tm.tm_min, _tm.tm_sec,                       \
            __FILE__, __LINE__, ##__VA_ARGS__);                         \
} while (0)

#define LOG_WARN(fmt, ...) do {                                         \
    time_t _t = time(NULL);                                             \
    struct tm _tm;                                                      \
    localtime_r(&_t, &_tm);                                             \
    fprintf(stderr, "[WARN  %02d:%02d:%02d] " fmt "\n",                 \
            _tm.tm_hour, _tm.tm_min, _tm.tm_sec, ##__VA_ARGS__);       \
} while (0)

#endif /* LOG_H */
