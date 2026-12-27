#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "http.h"
#include "poller.h"
#include "resolver.h"

namespace Proxy {

struct ListenSocket {
	int fd;
	Address address;

	ListenSocket(int fd, const Address& address) : fd(fd), address(address) {
	}
	~ListenSocket();
	ListenSocket(const ListenSocket&) = delete;
	ListenSocket& operator=(const ListenSocket&) = delete;
};

// One event loop, run by one thread. A client stays with the worker that accepted it,
// so nothing below needs a lock except the mailbox other threads use to reach it.
class Worker {
public:
	Worker(const Config& config, Resolver& resolver, std::atomic<int>& connections, const std::vector<std::shared_ptr<ListenSocket>>& sockets);
	~Worker();

	void run();
	void stop(); // finish current requests, then return from run(); callable from any thread

private:
	struct Source;
	struct Listener;
	struct Conn;
	struct Session;
	struct Mailbox;
	struct TimerNode;
	struct TimerList;
	enum Timer : int;

	struct CachedLookup {
		std::vector<Address> addresses;
		int64_t expires;
	};

	void dispatch(const Event& event);
	void accept_clients(Listener& listener);
	void read_mailbox();

	// Moves a session as far as it can go without blocking.
	void drive(Session* s);
	bool step_head(Session* s);
	bool step_connecting(Session* s);
	bool step_exchange(Session* s);
	bool step_request(Session* s);
	bool step_response(Session* s);
	bool step_tunnel(Session* s);
	bool step_closing(Session* s);
	bool step_linger(Session* s);
	bool pump(Session* s, Conn* from, Conn* to);
	bool read_ahead(Session* s);

	void begin_request(Session* s, size_t head_size);
	void find_upstream(Session* s);
	void resolve(Session* s);
	void connect_to(Session* s, const std::vector<Address>& addresses);
	void connect_next(Session* s);
	void connected(Session* s);
	bool leads_to_self(int fd) const;
	void begin_response(Session* s, size_t head_size);
	void feed_request(Session* s, const char* p, size_t n);
	void feed_response(Session* s, const char* p, size_t n);
	void upstream_failed(Session* s, const std::string& reason);
	void finish_response(Session* s);
	void next_request(Session* s);
	void begin_close(Session* s);
	void reply_error(Session* s, int status, const std::string& reason, const char* extra_header = "");

	void kill(Session* s);
	void abort(Session* s);
	void close_conn(Conn* c);
	void stop_waiting(Session* s);

	void park(Conn* c);
	Conn* take_idle(Session* s);

	void set_timer(TimerNode* node, Timer timer);
	void expire_timers();
	void expire_session(Session* s, Timer timer);
	int poll_timeout() const;
	void begin_stop();
	void free_dead();

	void start_log(Session* s, std::string_view head);
	void log_request(Session* s);

	const Config& config_;
	Resolver& resolver_;
	std::atomic<int>& connections_; // shared by all workers
	Poller poller_;
	std::shared_ptr<Mailbox> mailbox_;
	std::unique_ptr<Source> wake_;
	std::vector<std::unique_ptr<Listener>> listeners_;

	int64_t now_ = 0; // milliseconds, read once per loop
	int sessions_ = 0;
	bool stopping_ = false;
	int64_t stop_deadline_ = 0;
	int64_t accept_warned_ = 0;

	std::vector<TimerList> timers_;
	std::vector<Session*> ready_; // used up their turn with work left
	std::vector<Session*> dead_sessions_;
	std::vector<Conn*> dead_conns_;

	std::unordered_map<std::string, std::vector<Conn*>> idle_;
	size_t idle_count_ = 0;
	std::unordered_map<std::string, CachedLookup> dns_cache_;
	std::unordered_map<std::string, std::vector<Session*>> dns_waiters_;

	std::vector<char> buffer_;
	Request request_;
	Response response_;
	std::string log_;
	time_t log_second_ = 0;
	std::string log_time_;
};

} // namespace Proxy
