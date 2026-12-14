/* sys/trace.h -- QNX's user events for the kernel trace, on NSK.
 *
 * Marks of your own in the trace, at the places you choose, with QNX's
 * names so the same code builds on both:
 *
 *     trace_logi(7, frame, budget_us);          code and two values
 *     trace_logs(8, "decoder start");           code and a text
 *     trace_logf(9, "queue %d full", q);        code and a formatted text
 *
 * The event code is 0 to 1023 (_NTO_TRACE_USERFIRST to _NTO_TRACE_USERLAST).
 * Each call is one kernel call; nothing is recorded unless tracing runs
 * ("trace start" or "trace run"), and then the cost is that of the call,
 * about a microsecond. The text is kept up to NSK_TRACE_STRING_MAX (96)
 * bytes, 8 bytes to a record. "trace list" and tools/nsktrace.py show them;
 * "trace trigger user <code>" stops the trace some records after one.
 *
 * Differences from QNX: the event class is always _NTO_TRACE_USER, and of
 * TraceEvent() only the two user insert modes are here.
 */
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include "errno.h"
#include "nsktrace.h"
#ifdef __cplusplus
extern "C" {
#endif

#define _NTO_TRACE_USER         6
#define _NTO_TRACE_USERFIRST    0
#define _NTO_TRACE_USERLAST     1023

/* TraceEvent() modes that NSK has */
#define _NTO_TRACE_INSERTSUSEREVENT  0x60   /* TraceEvent(mode, int code, int d0, int d1) */
#define _NTO_TRACE_INSERTUSRSTREVENT 0x61   /* TraceEvent(mode, int code, const char *text) */

static inline int __trace_result(long r)
{
    if (r < 0) {
        errno = (int)-r;
        return -1;
    }
    return 0;
}

static inline int __trace_code_ok(int code)
{
    if (code < _NTO_TRACE_USERFIRST || code > _NTO_TRACE_USERLAST) {
        errno = EINVAL;
        return 0;
    }
    return 1;
}

/* An event with a code and two values. */
static inline int trace_logi(int code, unsigned d1, unsigned d2)
{
    if (!__trace_code_ok(code))
        return -1;
    return __trace_result(nsk_trace(NSK_TRACE_USER_EVENT, code, (long)d1, (long)d2));
}

/* An event with a code and a block of bytes (the first 96 are kept). */
static inline int trace_logb(int code, size_t nbytes, const char *buf)
{
    if (!__trace_code_ok(code))
        return -1;
    return __trace_result(nsk_trace(NSK_TRACE_USER_STRING, code, (long)buf, (long)nbytes));
}

/* An event with a code and a text. */
static inline int trace_logs(int code, const char *str)
{
    size_t n = 0;
    while (n < NSK_TRACE_STRING_MAX && str[n])
        n++;
    return trace_logb(code, n, str);
}

/* An event with a code and a formatted text of at most max_chars characters. */
static inline int trace_vnlogf(int code, int max_chars, const char *fmt, va_list ap)
{
    char text[NSK_TRACE_STRING_MAX + 1];
    size_t room = max_chars >= 0 && (size_t)max_chars < NSK_TRACE_STRING_MAX ? (size_t)max_chars + 1 : sizeof(text);
    int n = vsnprintf(text, room, fmt, ap);
    if (n < 0)
        n = 0;
    if ((size_t)n >= room)
        n = (int)room - 1;
    return trace_logb(code, (size_t)n, text);
}

static inline int trace_nlogf(int code, int max_chars, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = trace_vnlogf(code, max_chars, fmt, ap);
    va_end(ap);
    return r;
}

static inline int trace_logf(int code, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = trace_vnlogf(code, NSK_TRACE_STRING_MAX, fmt, ap);
    va_end(ap);
    return r;
}

/* QNX's TraceEvent(), for the two user insert modes only. */
static inline int TraceEvent(int mode, ...)
{
    va_list ap;
    va_start(ap, mode);
    int r = -1;
    if (mode == _NTO_TRACE_INSERTSUSEREVENT) {
        const int code = va_arg(ap, int), d0 = va_arg(ap, int), d1 = va_arg(ap, int);
        r = trace_logi(code, (unsigned)d0, (unsigned)d1);
    } else if (mode == _NTO_TRACE_INSERTUSRSTREVENT) {
        const int code = va_arg(ap, int);
        r = trace_logs(code, va_arg(ap, const char *));
    } else
        errno = ENOTSUP;
    va_end(ap);
    return r;
}

#ifdef __cplusplus
}
#endif
