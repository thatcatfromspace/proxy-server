#pragma once

#include <string>

namespace Proxy {

enum class LogLevel {
	Error,
	Warn,
	Info,
	Debug,
};

// Process-wide log, written to stderr or a file. Safe to call from any thread.
namespace Log {

bool open(const std::string& path, LogLevel level); // an empty path means stderr
bool reopen();                                      // for log rotation
bool enabled(LogLevel level);

void write(LogLevel level, const std::string& message);
void error(const std::string& message);
void warn(const std::string& message);
void info(const std::string& message);
void debug(const std::string& message);

// Writes finished lines as they are; workers use it to log many requests in one call.
void write_raw(const std::string& lines);

} // namespace Log
} // namespace Proxy
