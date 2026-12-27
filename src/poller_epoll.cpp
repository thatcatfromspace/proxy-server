#ifdef __linux__

#include <sys/epoll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <system_error>

#include "poller.h"

namespace Proxy {

Poller::Poller() : fd_(epoll_create1(EPOLL_CLOEXEC)) {
	if (fd_ < 0)
		throw std::system_error(errno, std::generic_category(), "epoll_create1");
}

Poller::~Poller() {
	close(fd_);
}

static bool add_events(int epfd, int fd, void* data, uint32_t events) {
	epoll_event ev{};
	ev.events = events | EPOLLET;
	ev.data.ptr = data;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) == 0;
}

bool Poller::add(int fd, void* data) {
	return add_events(fd_, fd, data, EPOLLIN | EPOLLOUT | EPOLLRDHUP);
}

bool Poller::add_read_only(int fd, void* data) {
	return add_events(fd_, fd, data, EPOLLIN);
}

void Poller::remove(int fd) {
	epoll_event unused{};
	epoll_ctl(fd_, EPOLL_CTL_DEL, fd, &unused);
}

int Poller::wait(Event* out, int max, int timeout_ms) {
	epoll_event events[256];
	int n = epoll_wait(fd_, events, std::min(max, 256), timeout_ms);
	for (int i = 0; i < n; i++) {
		uint32_t e = events[i].events;
		out[i].data = events[i].data.ptr;
		out[i].hangup = e & (EPOLLRDHUP | EPOLLHUP | EPOLLERR);
		out[i].readable = (e & EPOLLIN) || out[i].hangup;
		out[i].writable = e & (EPOLLOUT | EPOLLHUP | EPOLLERR);
	}
	return std::max(n, 0);
}

} // namespace Proxy

#endif
