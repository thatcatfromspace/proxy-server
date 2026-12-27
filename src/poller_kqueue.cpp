#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)

#include <sys/types.h>

#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <system_error>

#include "poller.h"

namespace Proxy {

Poller::Poller() : fd_(kqueue()) {
	if (fd_ < 0)
		throw std::system_error(errno, std::generic_category(), "kqueue");
}

Poller::~Poller() {
	close(fd_);
}

bool Poller::add(int fd, void* data) {
	struct kevent changes[2];
	EV_SET(&changes[0], fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, data);
	EV_SET(&changes[1], fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, data);
	return kevent(fd_, changes, 2, nullptr, 0, nullptr) == 0;
}

bool Poller::add_read_only(int fd, void* data) {
	struct kevent change;
	EV_SET(&change, fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, data);
	return kevent(fd_, &change, 1, nullptr, 0, nullptr) == 0;
}

void Poller::remove(int fd) {
	struct kevent change;
	EV_SET(&change, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
	kevent(fd_, &change, 1, nullptr, 0, nullptr);
}

// Reads and writes arrive as separate events here, so one socket can appear twice.
int Poller::wait(Event* out, int max, int timeout_ms) {
	struct kevent events[256];
	timespec ts{timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
	int n = kevent(fd_, nullptr, 0, events, std::min(max, 256), timeout_ms < 0 ? nullptr : &ts);
	for (int i = 0; i < n; i++) {
		bool eof = events[i].flags & EV_EOF;
		out[i].data = reinterpret_cast<void*>(events[i].udata);
		out[i].readable = events[i].filter == EVFILT_READ;
		out[i].writable = events[i].filter == EVFILT_WRITE;
		out[i].hangup = eof && out[i].readable;
	}
	return std::max(n, 0);
}

} // namespace Proxy

#endif
