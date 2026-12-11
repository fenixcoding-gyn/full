// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef WOC_LOG_H
#define WOC_LOG_H

#include <cstdarg>
#include <cstdio>

namespace woc {

inline void log_info(const char *fmt, ...)
{
    (void)fmt;
}

inline void log_warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}

}  // namespace woc

#endif
