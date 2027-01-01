#pragma once

namespace emboss {

// Optional file logging, enabled only when EMBOSS_LOG names a file. Never writes
// to the terminal (its stdout/stderr belong to the graphics session).
void log_line(const char* format, ...) __attribute__((format(printf, 1, 2)));

}  // namespace emboss
