#include "log.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <ctime>

namespace Proxy {
namespace Log {

static int g_fd = STDERR_FILENO;
static LogLevel g_level = LogLevel::Info;
static std::string g_path;

static int open_file(const std::string& path) {
	return ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
}

bool open(const std::string& path, LogLevel level) {
	g_level = level;
	g_path = path;
	if (path.empty())
		return true;
	int fd = open_file(path);
	if (fd < 0)
		return false;
	g_fd = fd;
	return true;
}

bool reopen() {
	if (g_path.empty())
		return true;
	int fd = open_file(g_path);
	if (fd < 0)
		return false;
	// Swaps the file behind the same descriptor, so other threads never see it closed.
	bool ok = dup2(fd, g_fd) >= 0;
	fcntl(g_fd, F_SETFD, FD_CLOEXEC);
	close(fd);
	return ok;
}

bool enabled(LogLevel level) {
	return level <= g_level;
}

void write_raw(const std::string& lines) {
	size_t done = 0;
	while (done < lines.size()) {
		ssize_t n = ::write(g_fd, lines.data() + done, lines.size() - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return;
		done += n;
	}
}

void write(LogLevel level, const std::string& message) {
	if (!enabled(level))
		return;
	static const char* const names[] = {"ERROR", "WARN", "INFO", "DEBUG"};
	char stamp[32];
	time_t now = time(nullptr);
	tm parts{};
	localtime_r(&now, &parts);
	strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S%z", &parts);
	write_raw(std::string(stamp) + " " + names[static_cast<int>(level)] + " " + message + "\n");
}

void error(const std::string& message) {
	write(LogLevel::Error, message);
}
void warn(const std::string& message) {
	write(LogLevel::Warn, message);
}
void info(const std::string& message) {
	write(LogLevel::Info, message);
}
void debug(const std::string& message) {
	write(LogLevel::Debug, message);
}

} // namespace Log
} // namespace Proxy
