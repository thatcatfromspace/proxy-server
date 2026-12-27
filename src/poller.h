#pragma once

namespace Proxy {

struct Event {
	void* data = nullptr;
	bool readable = false;
	bool writable = false;
	bool hangup = false; // the other side has finished sending; unread bytes may remain
};

// Edge-triggered readiness: an event is reported once when a socket becomes ready, so
// callers must remember it until a read or write says "would block". Each socket is
// registered once and never modified. Implemented by poller_epoll.cpp (Linux) and
// poller_kqueue.cpp (macOS, BSD).
class Poller {
public:
	Poller();
	~Poller();
	Poller(const Poller&) = delete;
	Poller& operator=(const Poller&) = delete;

	bool add(int fd, void* data);
	bool add_read_only(int fd, void* data);
	// Only needed for sockets that stay open; closing a socket removes it by itself.
	void remove(int fd);

	// Returns the number of events stored in `out`; 0 on timeout or interruption.
	int wait(Event* out, int max, int timeout_ms);

private:
	int fd_;
};

} // namespace Proxy
