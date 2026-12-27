#include "worker.h"

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <mutex>
#include <system_error>

#include "buffer.h"

namespace Proxy {

constexpr size_t IO_SIZE = 64 * 1024;
constexpr int MAX_EVENTS = 256;
constexpr int TURN_ROUNDS = 16;  // rounds one session gets before others have a turn
constexpr int ACCEPT_BATCH = 64;
constexpr int ACCEPT_RETRY_MS = 100;
constexpr int ATTEMPT_MS = 1500; // per address, when there is another one to try
constexpr int LINGER_MS = 2000;
constexpr int POOL_MS = 30000;
constexpr size_t POOL_SIZE = 512;
constexpr size_t MAX_ADDRESSES = 8;
constexpr size_t DNS_CACHE_SIZE = 4096;

constexpr ssize_t WOULD_BLOCK = -1;
constexpr ssize_t IO_ERROR = -2;

static const char CONNECT_OK[] = "HTTP/1.1 200 Connection Established\r\n\r\n";

enum Worker::Timer : int {
	T_HEAD,
	T_KEEPALIVE,
	T_ATTEMPT,
	T_CONNECT,
	T_IDLE,
	T_LINGER,
	T_POOL,
	T_COUNT,
};

// Every timer in a list has the same duration, so the list stays sorted by just
// appending, and restarting a timer costs a few pointer writes.
struct Worker::TimerNode {
	TimerNode* prev = nullptr;
	TimerNode* next = nullptr;
	int64_t since = 0;

	void unlink() {
		if (!next)
			return;
		prev->next = next;
		next->prev = prev;
		prev = next = nullptr;
	}
};

struct Worker::TimerList {
	std::unique_ptr<TimerNode> head = std::make_unique<TimerNode>();
	int64_t duration;

	explicit TimerList(int64_t duration) : duration(duration) {
		head->prev = head->next = head.get();
	}
	TimerNode* first() const {
		return head->next == head.get() ? nullptr : head->next;
	}
	void push(TimerNode* node, int64_t now) {
		node->unlink();
		node->since = now;
		node->prev = head->prev;
		node->next = head.get();
		head->prev->next = node;
		head->prev = node;
	}
};

struct Worker::Source {
	enum class Kind {
		Wake,
		Listener,
		Conn,
	};
	Kind kind;

	explicit Source(Kind kind) : kind(kind) {
	}
};

struct Worker::Listener : Source {
	std::shared_ptr<ListenSocket> socket;
	bool pending = false; // clients may be waiting that no new event will announce
	int64_t retry_at = 0;

	explicit Listener(std::shared_ptr<ListenSocket> socket) : Source(Kind::Listener), socket(std::move(socket)) {
	}
};

// Lets other threads hand work to this one. Shared, since a slow DNS lookup can finish
// after the worker is gone.
struct Worker::Mailbox {
	std::mutex mutex;
	std::vector<Lookup> lookups;
	std::atomic<bool> stop{false};
	int pipe_fds[2] = {-1, -1};

	Mailbox() {
		if (pipe(pipe_fds) != 0 || !set_nonblocking(pipe_fds[0]) || !set_nonblocking(pipe_fds[1]))
			throw std::system_error(errno, std::generic_category(), "pipe");
	}
	~Mailbox() {
		close(pipe_fds[0]);
		close(pipe_fds[1]);
	}
	void wake() {
		// A full pipe already means a wake-up is on its way.
		[[maybe_unused]] ssize_t n = write(pipe_fds[1], "", 1);
	}
};

// One socket, to a client or to an upstream server.
struct Worker::Conn : Source, TimerNode {
	int fd;
	Session* session; // null while idle in the pool
	Address remote;
	Buffer in;  // received, not used yet
	Buffer out; // waiting for the socket to accept it
	std::string pool_key;

	bool can_read = false;
	bool can_write = false;
	bool hangup = false;     // the other side is done sending, though bytes may remain
	bool eof = false;        // read everything it sent
	bool broken = false;     // a write failed
	bool shut_write = false; // told the other side we are done sending
	bool dead = false;

	Conn(int fd, Session* session) : Source(Kind::Conn), fd(fd), session(session) {
	}

	// Returns 0 at the end of the stream, WOULD_BLOCK or IO_ERROR.
	ssize_t receive(char* p, size_t n) {
		if (!can_read)
			return WOULD_BLOCK;
		ssize_t r;
		do {
			r = recv(fd, p, n, 0);
		} while (r < 0 && errno == EINTR);
		if (r > 0) {
			// A short read emptied the socket; more data will raise a new event. After a
			// hangup there is no further event, so keep reading until the end.
			if (static_cast<size_t>(r) < n && !hangup)
				can_read = false;
			return r;
		}
		can_read = false;
		if (r == 0) {
			eof = true;
			return 0;
		}
		return errno == EAGAIN || errno == EWOULDBLOCK ? WOULD_BLOCK : IO_ERROR;
	}

	size_t send_now(const char* p, size_t n) {
		size_t sent = 0;
		while (sent < n && can_write) {
			ssize_t r = ::send(fd, p + sent, n - sent, 0);
			if (r >= 0) {
				sent += r;
			} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
				can_write = false;
			} else if (errno != EINTR) {
				broken = true;
				can_write = false;
			}
		}
		return sent;
	}

	// Sends what it can and keeps the rest.
	void send(const char* p, size_t n) {
		size_t sent = out.empty() ? send_now(p, n) : 0;
		if (sent < n && !broken)
			out.append(p + sent, n - sent);
	}

	// True once nothing is waiting to be sent.
	bool flush() {
		if (!out.empty())
			out.consume(send_now(out.data(), out.size()));
		if (broken)
			out.clear();
		return out.empty();
	}
};

struct Worker::Session : TimerNode {
	enum class State {
		Head,       // waiting for a request
		Resolving,  // waiting for DNS
		Connecting, // waiting for the upstream connection
		Exchange,   // relaying one request and its response
		Tunnel,     // relaying bytes both ways
		Closing,    // sending the last bytes to the client
		Linger,     // letting the client read them before the socket goes away
	};

	State state = State::Head;
	Conn* client = nullptr;
	Conn* upstream = nullptr;
	std::string client_name;
	Ip client_ip;
	bool queued = false;
	bool dead = false;
	size_t head_pos = 0; // how far the current message head has been scanned

	// The current request.
	std::string method;
	std::string head; // as sent upstream, kept in case it must be sent again
	Authority target;
	Body request_body;
	Body response_body;
	std::vector<Address> addresses;
	size_t next_address = 0;
	std::string connect_error;
	bool is_connect = false;
	bool websocket = false;
	bool http10 = false;
	bool keep_alive = false;
	bool upstream_keep_alive = false;
	bool can_retry = false; // safe to send twice: idempotent, and there is no body to lose
	bool reused = false;    // the upstream connection came from the pool
	bool responding = false;

	// Its line in the access log.
	bool logging = false;
	std::string request_line;
	std::string user;
	std::string error;
	int status = 0;
	uint64_t bytes = 0;
	int64_t started = 0;
};

static int64_t monotonic_ms() {
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

ListenSocket::~ListenSocket() {
	close(fd);
}

Worker::Worker(const Config& config, Resolver& resolver, std::atomic<int>& connections, const std::vector<std::shared_ptr<ListenSocket>>& sockets)
    : config_(config), resolver_(resolver), connections_(connections), mailbox_(std::make_shared<Mailbox>()), wake_(std::make_unique<Source>(Source::Kind::Wake)), now_(monotonic_ms()), buffer_(IO_SIZE) {
	const int64_t durations[T_COUNT] = {
	    config.header_timeout * 1000LL,
	    config.keepalive_timeout * 1000LL,
	    ATTEMPT_MS,
	    config.connect_timeout * 1000LL,
	    config.idle_timeout * 1000LL,
	    LINGER_MS,
	    POOL_MS,
	};
	for (int64_t duration : durations)
		timers_.emplace_back(duration);

	bool ok = poller_.add_read_only(mailbox_->pipe_fds[0], wake_.get());
	for (const auto& socket : sockets) {
		listeners_.push_back(std::make_unique<Listener>(socket));
		ok = ok && poller_.add_read_only(socket->fd, static_cast<Source*>(listeners_.back().get()));
	}
	if (!ok)
		throw std::system_error(errno, std::generic_category(), "cannot watch sockets");
}

Worker::~Worker() {
	free_dead();
}

void Worker::stop() {
	mailbox_->stop = true;
	mailbox_->wake();
}

void Worker::run() {
	Event events[MAX_EVENTS];
	std::vector<Session*> turn;
	while (true) {
		int n = poller_.wait(events, MAX_EVENTS, poll_timeout());
		now_ = monotonic_ms();
		for (int i = 0; i < n; i++)
			dispatch(events[i]);

		turn.swap(ready_);
		for (Session* s : turn) {
			s->queued = false;
			drive(s);
		}
		turn.clear();

		for (auto& listener : listeners_)
			if (listener->pending && now_ >= listener->retry_at)
				accept_clients(*listener);
		expire_timers();
		free_dead();
		if (!log_.empty()) {
			Log::write_raw(log_);
			log_.clear();
		}

		if (mailbox_->stop && !stopping_)
			begin_stop();
		if (stopping_ && (sessions_ == 0 || now_ >= stop_deadline_))
			break;
	}

	for (TimerList& list : timers_) {
		while (TimerNode* node = list.first()) {
			if (&list == &timers_[T_POOL])
				close_conn(static_cast<Conn*>(node));
			else
				kill(static_cast<Session*>(node));
		}
	}
	free_dead();
	Log::write_raw(log_);
	log_.clear();
}

// Stops taking clients and drops the ones that are not in the middle of anything.
void Worker::begin_stop() {
	stopping_ = true;
	stop_deadline_ = now_ + config_.shutdown_timeout * 1000LL;
	for (auto& listener : listeners_)
		poller_.remove(listener->socket->fd);
	listeners_.clear();
	while (TimerNode* node = timers_[T_POOL].first())
		close_conn(static_cast<Conn*>(node));
	while (TimerNode* node = timers_[T_KEEPALIVE].first())
		kill(static_cast<Session*>(node));
	for (TimerNode *node = timers_[T_HEAD].first(), *next; node && node != timers_[T_HEAD].head.get(); node = next) {
		next = node->next;
		auto* s = static_cast<Session*>(node);
		if (s->client->in.empty())
			kill(s);
	}
	free_dead();
}

void Worker::dispatch(const Event& event) {
	auto* source = static_cast<Source*>(event.data);
	if (source->kind == Source::Kind::Wake)
		return read_mailbox();
	if (source->kind == Source::Kind::Listener)
		return accept_clients(*static_cast<Listener*>(source));

	auto* c = static_cast<Conn*>(source);
	if (c->dead)
		return; // closed by an earlier event of this batch
	c->can_read = c->can_read || event.readable;
	c->can_write = c->can_write || event.writable;
	c->hangup = c->hangup || event.hangup;
	if (c->session)
		drive(c->session);
	else if (event.readable)
		close_conn(c); // an idle server either closed or sent something nobody asked for
}

void Worker::accept_clients(Listener& listener) {
	listener.pending = false;
	const char* problem = nullptr;
	for (int i = 0; i < ACCEPT_BATCH && !problem; i++) {
		if (connections_.fetch_add(1) >= config_.max_connections) {
			connections_--;
			problem = "max-connections reached";
			break;
		}
		Address peer;
		int fd = accept_tcp(listener.socket->fd, peer);
		if (fd < 0) {
			int err = errno;
			connections_--;
			if (err == EAGAIN || err == EWOULDBLOCK)
				return;
			if (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM)
				problem = strerror(err);
			continue; // anything else is one client that gave up early
		}

		set_tcp_options(fd);
		auto* s = new Session;
		s->client = new Conn(fd, s);
		s->client->remote = peer;
		s->client_ip = Ip::from(peer);
		s->client_name = s->client_ip.str();
		sessions_++;
		set_timer(s, T_HEAD);
		if (!poller_.add(fd, static_cast<Source*>(s->client)))
			kill(s);
	}

	// Events are only reported once, so remember to come back for the rest.
	listener.pending = true;
	listener.retry_at = problem ? now_ + ACCEPT_RETRY_MS : now_;
	if (problem && now_ - accept_warned_ > 10000) {
		accept_warned_ = now_;
		Log::warn(std::string("new clients have to wait: ") + problem);
	}
}

void Worker::read_mailbox() {
	char drain[64];
	while (read(mailbox_->pipe_fds[0], drain, sizeof(drain)) > 0) {
	}
	std::vector<Lookup> lookups;
	{
		std::lock_guard<std::mutex> lock(mailbox_->mutex);
		lookups.swap(mailbox_->lookups);
	}
	for (Lookup& lookup : lookups) {
		if (config_.dns_ttl > 0 && !lookup.addresses.empty()) {
			if (dns_cache_.size() >= DNS_CACHE_SIZE)
				dns_cache_.clear();
			dns_cache_[lookup.host] = {lookup.addresses, now_ + config_.dns_ttl * 1000LL};
		}
		auto it = dns_waiters_.find(lookup.host);
		if (it == dns_waiters_.end())
			continue;
		std::vector<Session*> waiters = std::move(it->second);
		dns_waiters_.erase(it);
		for (Session* s : waiters) {
			if (lookup.addresses.empty())
				reply_error(s, 502, "DNS lookup failed: " + lookup.error);
			else
				connect_to(s, lookup.addresses);
			drive(s);
		}
	}
}

// ---- Session steps ----

// Each step returns true if it did something and should run again.
void Worker::drive(Session* s) {
	using State = Session::State;
	for (int round = 0; !s->dead; round++) {
		if (round == TURN_ROUNDS) {
			if (!s->queued) {
				s->queued = true;
				ready_.push_back(s);
			}
			return;
		}
		bool progress = false;
		switch (s->state) {
			case State::Head:
				progress = step_head(s);
				break;
			case State::Resolving:
				progress = read_ahead(s);
				break;
			case State::Connecting:
				progress = step_connecting(s);
				break;
			case State::Exchange:
				progress = step_exchange(s);
				break;
			case State::Tunnel:
				progress = step_tunnel(s);
				break;
			case State::Closing:
				progress = step_closing(s);
				break;
			case State::Linger:
				progress = step_linger(s);
				break;
		}
		if (!progress)
			return;
	}
}

bool Worker::step_head(Session* s) {
	Conn* c = s->client;
	if (!c->flush()) // the previous response goes out first
		return false;
	if (c->broken) {
		kill(s);
		return false;
	}

	// Some old clients send an extra line break after a request body.
	while (s->head_pos == 0 && c->in.size() >= 2 && memcmp(c->in.data(), "\r\n", 2) == 0)
		c->in.consume(2);
	switch (scan_head(c->in.view(), s->head_pos)) {
		case HeadScan::Complete:
			begin_request(s, s->head_pos);
			return true;
		case HeadScan::Invalid:
			start_log(s, c->in.view());
			reply_error(s, 400, "malformed request");
			return true;
		case HeadScan::TooLarge:
			start_log(s, c->in.view());
			reply_error(s, 431, "request head is too large");
			return true;
		case HeadScan::Incomplete:
			break;
	}

	bool first_bytes = c->in.empty();
	ssize_t r = c->eof ? 0 : c->receive(buffer_.data(), buffer_.size());
	if (r > 0) {
		c->in.append(buffer_.data(), r);
		if (first_bytes)
			set_timer(s, T_HEAD); // runs from the first byte, so trickling does not extend it
		return true;
	}
	if (r != WOULD_BLOCK)
		kill(s);
	return false;
}

void Worker::begin_request(Session* s, size_t head_size) {
	Conn* c = s->client;
	std::string_view head = c->in.view().substr(0, head_size);
	start_log(s, head);

	Request& req = request_;
	std::string error;
	int status = parse_request(head, req, error);
	s->method.assign(req.method);
	if (status != 0)
		return reply_error(s, status, error);
	if (!config_.client_allowed(s->client_ip))
		return reply_error(s, 403, "client address not allowed");
	if (!config_.users.empty() && !config_.users.check(find_header(req.headers, "Proxy-Authorization"), s->user))
		return reply_error(s, 407, "login required", "Proxy-Authenticate: Basic realm=\"proxy-server\"\r\n");
	if (req.is_connect && !config_.connect_ports.empty() && !config_.connect_ports.count(req.authority.port))
		return reply_error(s, 403, "CONNECT to this port not allowed");
	if (config_.host_denied(req.authority.host))
		return reply_error(s, 403, "destination not allowed");

	s->target = req.authority;
	s->is_connect = req.is_connect;
	s->websocket = req.websocket;
	s->http10 = req.http10;
	s->keep_alive = req.keep_alive;
	s->request_body = req.body;
	s->can_retry = !req.is_connect && !req.websocket && req.body.done() &&
	               (s->method == "GET" || s->method == "HEAD" || s->method == "OPTIONS");
	if (!req.is_connect)
		s->head = build_request_head(req, {config_.via, config_.forwarded_for ? s->client_name : ""});
	c->in.consume(head_size);
	s->head_pos = 0;
	find_upstream(s);
}

void Worker::find_upstream(Session* s) {
	// Only requests that can be sent again use an idle connection, because the server may
	// be closing it at this very moment.
	Conn* idle = s->can_retry ? take_idle(s) : nullptr;
	if (!idle)
		return resolve(s);
	s->upstream = idle;
	s->reused = true;
	connected(s);
}

void Worker::resolve(Session* s) {
	const std::string& host = s->target.host;
	Address numeric;
	if (parse_numeric_host(host, numeric))
		return connect_to(s, {numeric});

	auto cached = dns_cache_.find(host);
	if (cached != dns_cache_.end()) {
		if (cached->second.expires > now_)
			return connect_to(s, cached->second.addresses);
		dns_cache_.erase(cached);
	}

	s->state = Session::State::Resolving;
	set_timer(s, T_CONNECT);
	auto& waiters = dns_waiters_[host];
	waiters.push_back(s);
	if (waiters.size() > 1)
		return; // the same lookup is already running
	resolver_.submit(host, [mailbox = mailbox_](Lookup lookup) {
		{
			std::lock_guard<std::mutex> lock(mailbox->mutex);
			mailbox->lookups.push_back(std::move(lookup));
		}
		mailbox->wake();
	});
}

// Rules on destinations apply here, to the address really used, so that a harmless name
// pointing at a forbidden address does not get through.
void Worker::connect_to(Session* s, const std::vector<Address>& addresses) {
	bool client_is_local = is_loopback(s->client_ip);
	s->addresses.clear();
	s->next_address = 0;
	s->connect_error.clear();
	for (Address addr : addresses) {
		if (s->addresses.size() == MAX_ADDRESSES)
			break;
		if (config_.dest_denied(Ip::from(addr), client_is_local))
			continue;
		addr.set_port(s->target.port);
		s->addresses.push_back(addr);
	}
	if (s->addresses.empty())
		return reply_error(s, 403, "destination not allowed");
	connect_next(s);
}

void Worker::connect_next(Session* s) {
	while (s->next_address < s->addresses.size()) {
		const Address& addr = s->addresses[s->next_address++];
		int fd = open_tcp_socket(addr.family());
		if (fd < 0) {
			s->connect_error = strerror(errno);
			continue;
		}
		set_tcp_options(fd);
		int rc = connect(fd, addr.sa(), addr.len);
		if (rc != 0 && errno != EINPROGRESS) {
			s->connect_error = strerror(errno);
			close(fd);
			continue;
		}
		s->upstream = new Conn(fd, s);
		s->upstream->remote = addr;
		s->state = Session::State::Connecting;
		set_timer(s, s->next_address < s->addresses.size() ? T_ATTEMPT : T_CONNECT);
		// Registered only now: an unconnected socket would report a false hangup.
		if (!poller_.add(fd, static_cast<Source*>(s->upstream)))
			return reply_error(s, 502, strerror(errno));
		return;
	}
	dns_cache_.erase(s->target.host); // the addresses may have changed
	reply_error(s, 502, "cannot connect: " + s->connect_error);
}

// True if the socket leads back to this proxy, which would make a request go round
// until every connection is used up.
bool Worker::leads_to_self(int fd) const {
	Address local, remote;
	local.len = remote.len = sizeof(local.ss);
	if (getsockname(fd, reinterpret_cast<sockaddr*>(&local.ss), &local.len) != 0 ||
	    getpeername(fd, reinterpret_cast<sockaddr*>(&remote.ss), &remote.len) != 0)
		return false;
	Ip to = Ip::from(remote);
	if (!is_loopback(to) && !(Ip::from(local) == to))
		return false;
	return std::any_of(listeners_.begin(), listeners_.end(), [&](const auto& listener) {
		const Address& ours = listener->socket->address;
		return ours.port() == remote.port() && (is_unspecified(Ip::from(ours)) || Ip::from(ours) == to);
	});
}

bool Worker::step_connecting(Session* s) {
	Conn* u = s->upstream;
	if (!u->can_write)
		return read_ahead(s);

	int err = 0;
	socklen_t len = sizeof(err);
	if (getsockopt(u->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
		err = errno;
	if (err != 0) {
		s->connect_error = strerror(err);
		close_conn(u);
		s->upstream = nullptr;
		connect_next(s);
		return true;
	}
	if (leads_to_self(u->fd))
		reply_error(s, 508, "this request leads back to the proxy");
	else
		connected(s);
	return true;
}

void Worker::connected(Session* s) {
	set_timer(s, T_IDLE);
	s->head_pos = 0;
	if (s->is_connect) {
		s->status = 200;
		s->responding = true;
		s->client->out.append(CONNECT_OK);
		s->state = Session::State::Tunnel;
	} else {
		s->upstream->out.append(s->head);
		s->state = Session::State::Exchange;
	}
}

// Notices a client that goes away while it waits, and keeps early data within limits.
bool Worker::read_ahead(Session* s) {
	Conn* c = s->client;
	if (c->eof || c->in.size() >= IO_SIZE)
		return false;
	ssize_t r = c->receive(buffer_.data(), buffer_.size());
	if (r > 0)
		c->in.append(buffer_.data(), r);
	else if (r == IO_ERROR)
		kill(s);
	return r > 0;
}

bool Worker::step_exchange(Session* s) {
	bool progress = step_request(s);
	if (!s->dead && s->state == Session::State::Exchange)
		progress = step_response(s) || progress;
	if (s->dead)
		return false;
	if (progress && s->state == Session::State::Exchange)
		set_timer(s, T_IDLE);
	return progress;
}

bool Worker::step_request(Session* s) {
	Conn* c = s->client;
	Conn* u = s->upstream;
	if (!u->flush())
		return false;
	if (u->broken)
		return false; // the server stopped listening, but may still have sent a response
	if (s->request_body.done())
		return read_ahead(s);

	if (!c->in.empty()) {
		std::string early(c->in.view());
		c->in.clear();
		feed_request(s, early.data(), early.size());
		return true;
	}
	ssize_t r = c->eof ? 0 : c->receive(buffer_.data(), buffer_.size());
	if (r == WOULD_BLOCK)
		return false;
	if (r > 0)
		feed_request(s, buffer_.data(), r);
	else
		kill(s); // gone in the middle of its request
	return true;
}

void Worker::feed_request(Session* s, const char* p, size_t n) {
	size_t used = s->request_body.consume(p, n);
	if (s->request_body.failed()) {
		if (s->responding)
			return abort(s);
		return reply_error(s, 400, "malformed chunked body");
	}
	s->upstream->send(p, used);
	s->client->in.append(p + used, n - used); // the start of the next request
}

bool Worker::step_response(Session* s) {
	Conn* c = s->client;
	Conn* u = s->upstream;
	if (!c->flush())
		return false;
	if (c->broken) {
		kill(s);
		return false;
	}

	if (s->responding) {
		if (s->response_body.done()) {
			finish_response(s);
			return true;
		}
	} else {
		HeadScan scan = scan_head(u->in.view(), s->head_pos);
		if (scan == HeadScan::Complete) {
			begin_response(s, s->head_pos);
			return true;
		}
		if (scan != HeadScan::Incomplete) {
			reply_error(s, 502, "invalid response from server");
			return true;
		}
	}

	ssize_t r = u->receive(buffer_.data(), buffer_.size());
	if (r == WOULD_BLOCK)
		return false;
	if (r > 0) {
		if (s->responding)
			feed_response(s, buffer_.data(), r);
		else
			u->in.append(buffer_.data(), r);
	} else if (!s->responding) {
		upstream_failed(s, r == 0 ? "server closed the connection without a response" : strerror(errno));
	} else if (r == 0 && s->response_body.kind() == Body::Kind::UntilClose) {
		finish_response(s);
	} else {
		s->error = "server closed the connection in the middle of a response";
		abort(s);
	}
	return true;
}

void Worker::begin_response(Session* s, size_t head_size) {
	Conn* c = s->client;
	Conn* u = s->upstream;
	Response& res = response_;
	ForwardOptions opts{config_.via, ""};
	if (!parse_response(u->in.view().substr(0, head_size), s->method, res))
		return reply_error(s, 502, "invalid response from server");
	s->head_pos = 0;

	if (res.status == 101) {
		if (!s->websocket || !res.websocket)
			return reply_error(s, 502, "unexpected protocol switch by server");
		c->out.append(build_response_head(res, opts, true, false));
		u->in.consume(head_size);
		s->status = 101;
		s->responding = true;
		s->state = Session::State::Tunnel;
		return;
	}
	if (res.status < 200) {
		// Interim, such as 100 Continue; the real response is still to come.
		if (!s->http10)
			c->out.append(build_response_head(res, opts, true, false));
		u->in.consume(head_size);
		return;
	}

	bool unframed = res.body.kind() == Body::Kind::UntilClose || (s->http10 && res.body.kind() == Body::Kind::Chunked);
	s->keep_alive = s->keep_alive && !unframed && !stopping_;
	s->upstream_keep_alive = res.keep_alive;
	s->response_body = res.body;
	s->status = res.status;
	s->responding = true;
	c->out.append(build_response_head(res, opts, s->keep_alive, s->http10));
	u->in.consume(head_size);

	// Usually the body, or its start, came along; sending both together saves a packet.
	if (!u->in.empty()) {
		std::string early(u->in.view());
		u->in.clear();
		feed_response(s, early.data(), early.size());
	}
}

void Worker::feed_response(Session* s, const char* p, size_t n) {
	std::string payload;
	bool unwrap = s->http10 && s->response_body.kind() == Body::Kind::Chunked;
	size_t used = s->response_body.consume(p, n, unwrap ? &payload : nullptr);
	if (s->response_body.failed()) {
		s->error = "malformed chunked body from server";
		return abort(s);
	}
	if (unwrap) {
		p = payload.data();
		s->bytes += payload.size();
		s->client->send(p, payload.size());
	} else {
		s->bytes += used;
		s->client->send(p, used);
	}
	if (used < n)
		s->upstream_keep_alive = false; // sent more than it announced, so do not trust it again
}

void Worker::upstream_failed(Session* s, const std::string& reason) {
	bool stale = s->reused && s->upstream->in.empty();
	if (!stale)
		return reply_error(s, 502, reason);
	// The server closed an idle connection just as it was picked. Try a new one.
	close_conn(s->upstream);
	s->upstream = nullptr;
	s->reused = false;
	resolve(s);
}

void Worker::finish_response(Session* s) {
	log_request(s);
	Conn* u = s->upstream;
	s->upstream = nullptr;
	bool request_sent = s->request_body.done() && u->out.empty() && !u->broken;
	if (s->upstream_keep_alive && request_sent && !u->can_read && !u->hangup && !stopping_)
		park(u);
	else
		close_conn(u);
	if (s->keep_alive && request_sent && !stopping_)
		next_request(s);
	else
		begin_close(s);
}

void Worker::next_request(Session* s) {
	s->state = Session::State::Head;
	s->head_pos = 0;
	s->reused = false;
	s->responding = false;
	set_timer(s, s->client->in.empty() ? T_KEEPALIVE : T_HEAD);
}

void Worker::begin_close(Session* s) {
	s->state = Session::State::Closing;
	set_timer(s, T_IDLE);
}

bool Worker::step_closing(Session* s) {
	Conn* c = s->client;
	if (!c->flush())
		return false;
	if (c->broken || (c->in.empty() && !c->can_read && s->request_body.done())) {
		kill(s);
		return false;
	}
	// Closing a socket with unread data resets the connection, which can destroy the
	// response before the client has seen it. So say goodbye, then read a little longer.
	shutdown(c->fd, SHUT_WR);
	s->state = Session::State::Linger;
	set_timer(s, T_LINGER);
	return true;
}

bool Worker::step_linger(Session* s) {
	ssize_t r = s->client->eof ? 0 : s->client->receive(buffer_.data(), buffer_.size());
	if (r == 0 || r == IO_ERROR)
		kill(s);
	return r > 0;
}

bool Worker::step_tunnel(Session* s) {
	bool progress = pump(s, s->client, s->upstream);
	if (!s->dead)
		progress = pump(s, s->upstream, s->client) || progress;
	if (s->dead)
		return false;
	if (s->client->shut_write && s->upstream->shut_write) {
		kill(s);
		return false;
	}
	if (progress)
		set_timer(s, T_IDLE);
	return progress;
}

// Reads only once everything before it was written, so a slow reader slows down the
// sender instead of filling memory.
bool Worker::pump(Session* s, Conn* from, Conn* to) {
	if (!to->flush())
		return false;
	if (to->broken) {
		kill(s);
		return false;
	}
	if (!from->in.empty()) {
		to->out.append(from->in.view());
		if (to == s->client)
			s->bytes += from->in.size();
		from->in.clear();
		return true;
	}
	if (from->eof) {
		// Pass on only this direction's end: the other side may still be sending.
		if (to->shut_write)
			return false;
		shutdown(to->fd, SHUT_WR);
		to->shut_write = true;
		return true;
	}
	ssize_t r = from->receive(buffer_.data(), buffer_.size());
	if (r > 0) {
		to->send(buffer_.data(), r);
		if (to == s->client)
			s->bytes += r;
	} else if (r == IO_ERROR) {
		kill(s);
	}
	return r >= 0;
}

static const char* reason_phrase(int status) {
	switch (status) {
		case 400:
			return "Bad Request";
		case 403:
			return "Forbidden";
		case 407:
			return "Proxy Authentication Required";
		case 408:
			return "Request Timeout";
		case 431:
			return "Request Header Fields Too Large";
		case 501:
			return "Not Implemented";
		case 502:
			return "Bad Gateway";
		case 504:
			return "Gateway Timeout";
		case 505:
			return "HTTP Version Not Supported";
		case 508:
			return "Loop Detected";
		default:
			return "Error";
	}
}

void Worker::reply_error(Session* s, int status, const std::string& reason, const char* extra_header) {
	if (s->upstream) {
		close_conn(s->upstream);
		s->upstream = nullptr;
	}
	std::string title = std::to_string(status) + " " + reason_phrase(status);
	std::string body = title + ": " + reason + "\n";
	std::string head = "HTTP/1.1 " + title + "\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
	                   "\r\nConnection: close\r\n" + extra_header + "\r\n";
	s->client->out.append(head);
	if (s->method != "HEAD") {
		s->client->out.append(body);
		s->bytes = body.size();
	}
	s->status = status;
	s->error = reason;
	log_request(s);
	begin_close(s);
}

// ---- Lifetime ----

// Nothing is freed until the end of the loop, since later events may still refer to it.
void Worker::kill(Session* s) {
	if (s->dead)
		return;
	log_request(s);
	stop_waiting(s);
	s->unlink();
	close_conn(s->client);
	if (s->upstream)
		close_conn(s->upstream);
	if (s->queued)
		ready_.erase(std::find(ready_.begin(), ready_.end(), s));
	s->dead = true;
	dead_sessions_.push_back(s);
	sessions_--;
	connections_--;
}

// Resets the client's connection, so it cannot take a cut-off response for a whole one.
void Worker::abort(Session* s) {
	linger reset{1, 0};
	setsockopt(s->client->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
	kill(s);
}

void Worker::stop_waiting(Session* s) {
	if (s->state != Session::State::Resolving)
		return;
	auto it = dns_waiters_.find(s->target.host);
	if (it == dns_waiters_.end())
		return;
	auto& waiters = it->second;
	waiters.erase(std::remove(waiters.begin(), waiters.end(), s), waiters.end());
}

void Worker::close_conn(Conn* c) {
	if (c->dead)
		return;
	if (!c->session) {
		auto it = idle_.find(c->pool_key);
		auto& conns = it->second;
		conns.erase(std::find(conns.begin(), conns.end(), c));
		if (conns.empty())
			idle_.erase(it);
		idle_count_--;
	}
	c->unlink();
	close(c->fd);
	c->dead = true;
	dead_conns_.push_back(c);
}

void Worker::free_dead() {
	for (Conn* c : dead_conns_)
		delete c;
	for (Session* s : dead_sessions_)
		delete s;
	dead_conns_.clear();
	dead_sessions_.clear();
}

// ---- Idle upstream connections ----

static std::string pool_key(const Authority& target) {
	return target.host + ":" + std::to_string(target.port);
}

void Worker::park(Conn* c) {
	if (idle_count_ >= POOL_SIZE)
		close_conn(static_cast<Conn*>(timers_[T_POOL].first()));
	c->pool_key = pool_key(c->session->target);
	c->session = nullptr;
	idle_[c->pool_key].push_back(c);
	idle_count_++;
	set_timer(c, T_POOL);
}

Worker::Conn* Worker::take_idle(Session* s) {
	auto it = idle_.find(pool_key(s->target));
	if (it == idle_.end())
		return nullptr;
	// Another client opened it, and this one may not be allowed to go there.
	auto& conns = it->second;
	Conn* c = conns.back();
	if (config_.dest_denied(Ip::from(c->remote), is_loopback(s->client_ip)))
		return nullptr;
	conns.pop_back();
	if (conns.empty())
		idle_.erase(it);
	idle_count_--;
	c->unlink();
	c->session = s;
	return c;
}

// ---- Timers ----

void Worker::set_timer(TimerNode* node, Timer timer) {
	timers_[timer].push(node, now_);
}

int Worker::poll_timeout() const {
	if (!ready_.empty())
		return 0;
	int64_t wake_at = INT64_MAX;
	for (const TimerList& list : timers_)
		if (const TimerNode* node = list.first())
			wake_at = std::min(wake_at, node->since + list.duration);
	for (const auto& listener : listeners_)
		if (listener->pending)
			wake_at = std::min(wake_at, listener->retry_at);
	if (stopping_)
		wake_at = std::min(wake_at, stop_deadline_);
	if (wake_at == INT64_MAX)
		return -1;
	return static_cast<int>(std::clamp<int64_t>(wake_at - monotonic_ms(), 0, 60000));
}

void Worker::expire_timers() {
	for (int timer = 0; timer < T_COUNT; timer++) {
		TimerList& list = timers_[timer];
		while (TimerNode* node = list.first()) {
			if (node->since + list.duration > now_)
				break;
			if (timer == T_POOL)
				close_conn(static_cast<Conn*>(node));
			else
				expire_session(static_cast<Session*>(node), static_cast<Timer>(timer));
		}
	}
}

// Always kills the session or restarts a timer, so expire_timers() moves on.
void Worker::expire_session(Session* s, Timer timer) {
	using State = Session::State;
	if (timer == T_HEAD && !s->client->in.empty()) {
		start_log(s, s->client->in.view());
		reply_error(s, 408, "request took too long");
	} else if (timer == T_ATTEMPT) {
		s->connect_error = strerror(ETIMEDOUT);
		close_conn(s->upstream);
		s->upstream = nullptr;
		connect_next(s);
	} else if (timer == T_CONNECT) {
		bool resolving = s->state == State::Resolving;
		stop_waiting(s);
		reply_error(s, 504, resolving ? "DNS lookup timed out" : "connection timed out");
	} else if (timer == T_IDLE && s->state == State::Exchange) {
		if (s->responding) {
			s->error = "response stalled";
			return abort(s);
		}
		reply_error(s, 504, "server did not respond in time");
	} else {
		return kill(s);
	}
	drive(s);
}

// ---- Access log ----

// Keeps quotes and control characters from forging log entries.
static void append_escaped(std::string& out, std::string_view text) {
	static const char hex[] = "0123456789abcdef";
	for (char c : text) {
		unsigned char u = c;
		if (u < 0x20 || u >= 0x7f || c == '"' || c == '\\') {
			out += "\\x";
			out += hex[u >> 4];
			out += hex[u & 15];
		} else {
			out += c;
		}
	}
}

void Worker::start_log(Session* s, std::string_view head) {
	s->logging = true;
	s->request_line.assign(head.substr(0, std::min<size_t>(head.find('\r'), 4096)));
	s->method.clear();
	s->user.clear();
	s->error.clear();
	s->status = 0;
	s->bytes = 0;
	s->started = now_;
}

// Common Log Format, followed by the duration and, if there was one, the error.
void Worker::log_request(Session* s) {
	if (!s->logging)
		return;
	s->logging = false;
	if (!Log::enabled(LogLevel::Info))
		return;

	time_t now = time(nullptr);
	if (now != log_second_) {
		char stamp[64];
		tm parts{};
		localtime_r(&now, &parts);
		strftime(stamp, sizeof(stamp), " [%d/%b/%Y:%H:%M:%S %z] \"", &parts);
		log_second_ = now;
		log_time_ = stamp;
	}
	log_.append(s->client_name).append(" - ");
	if (s->user.empty())
		log_ += '-';
	for (char& c : s->user)
		c = c == ' ' ? '_' : c;
	append_escaped(log_, s->user);
	log_.append(log_time_);
	append_escaped(log_, s->request_line);
	log_.append("\" ").append(std::to_string(s->status ? s->status : 499)); // 499: the client left first
	log_.append(" ").append(std::to_string(s->bytes)).append(" ").append(std::to_string(now_ - s->started)).append("ms");
	if (!s->error.empty()) {
		log_.append(" \"");
		append_escaped(log_, s->error);
		log_ += '"';
	}
	log_ += '\n';
}

} // namespace Proxy
