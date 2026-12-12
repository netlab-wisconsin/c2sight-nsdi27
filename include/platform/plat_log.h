/**
 * File: include/platform/plat_log.h
 * Author: Peichen Guo
 * Description:
 *   Leveled debug output on stderr.
 *
 *   Moved here from the old include/util.h "junk drawer". Logging is an L0
 *   concern: every layer above may use it, and it depends on nothing.
 *
 *   STDERR, NEVER STDOUT. Every experiment's stdout is a machine-readable
 *   surface that a Python sweeper parses; a debug line landing there silently
 *   corrupts a run. That is the whole reason these macros exist as macros
 *   rather than as a printf the author picks a stream for.
 *
 *   DEBUG_EFFORT controls how much chatter you get. Override from the build
 *   (e.g. `make EXTRA_CFLAGS=-DDEBUG_EFFORT=2`); defaults to 0 under NDEBUG
 *   and 1 otherwise.
 *
 *     0 - silent (no debug output)
 *     1 - main flow only          (step markers, status transitions)
 *     2 - main flow + function detail (per-helper traces, register dumps)
 *     3 - everything              (inner-loop heartbeats, per-iter dumps)
 *
 *   Use DEBUGn(level, fmt, ...) to gate by output level. A message prints
 *   when its level is strictly less than DEBUG_EFFORT:
 *
 *     DEBUGn(0, ...)  - main flow,        prints when DEBUG_EFFORT >= 1
 *     DEBUGn(1, ...)  - function detail,  prints when DEBUG_EFFORT >= 2
 *     DEBUGn(2, ...)  - inner-loop spam,  prints when DEBUG_EFFORT >= 3
 *
 *   Plain DEBUG(...) is an alias for DEBUGn(0, ...).
 */

#ifndef __PLAT_LOG_H__
#define __PLAT_LOG_H__

#include <stdio.h>

#ifndef DEBUG_EFFORT
#  ifdef NDEBUG
#    define DEBUG_EFFORT 0
#  else
#    define DEBUG_EFFORT 1
#  endif
#endif

#define DEBUGn(level, fmt, ...) \
    do { if ((level) < DEBUG_EFFORT) fprintf(stderr, fmt, ##__VA_ARGS__); } while (0)

#define DEBUG(fmt, ...) DEBUGn(0, fmt, ##__VA_ARGS__)

#endif /* __PLAT_LOG_H__ */
