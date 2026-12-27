#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#include "src/config.h"
#include "src/log.h"
#include "src/net.h"
#include "src/resolver.h"
#include "src/worker.h"

using namespace Proxy;

using Sockets = std::vector<std::shared_ptr<ListenSocket>>;

static std::string describe(const Address& addr) {
	std::string ip = Ip::from(addr).str();
	return (addr.family() == AF_INET6 ? "[" + ip + "]" : ip) + ":" + std::to_string(addr.port());
}

// Accepts "8080", ":8080", "10.0.0.1", "10.0.0.1:8080", "::1", "[::1]" and "[::1]:8080".
static bool parse_listen(const std::string& text, uint16_t default_port, std::vector<Address>& out) {
	std::string host = text;
	std::string port;
	if (text.find_first_not_of("0123456789") == std::string::npos) {
		host = "";
		port = text;
	} else if (text[0] == '[') {
		auto end = text.find(']');
		if (end == std::string::npos || (end + 1 < text.size() && text[end + 1] != ':'))
			return false;
		host = text.substr(1, end - 1);
		port = end + 1 < text.size() ? text.substr(end + 2) : "";
	} else if (std::count(text.begin(), text.end(), ':') == 1) {
		host = text.substr(0, text.find(':'));
		port = text.substr(text.find(':') + 1);
	}

	uint64_t number = default_port;
	if (!port.empty() && (!parse_number(port, 65535, number) || number == 0))
		return false;
	for (const std::string& name : host.empty() ? std::vector<std::string>{"0.0.0.0", "::"} : std::vector<std::string>{host}) {
		Address addr;
		if (!parse_numeric_host(name, addr))
			return false;
		addr.set_port(static_cast<uint16_t>(number));
		out.push_back(addr);
	}
	return true;
}

// Returns a socket bound to the address, or -1 with errno set.
static int bind_socket(const Address& addr, bool share_port) {
	int fd = open_tcp_socket(addr.family());
	if (fd < 0)
		return -1;
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	// IPv4 has its own socket. Not every system can serve both from one.
	if (addr.family() == AF_INET6)
		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
	if (share_port)
		setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
	if (bind(fd, addr.sa(), addr.len) != 0) {
		int err = errno;
		close(fd);
		errno = err;
		return -1;
	}
	return fd;
}

static std::shared_ptr<ListenSocket> listen_on(const Address& addr, bool share_port) {
	int fd = bind_socket(addr, share_port);
	if (fd < 0)
		return nullptr;
	auto socket = std::make_shared<ListenSocket>(fd, addr);
	return listen(fd, 4096) == 0 ? socket : nullptr;
}

// Opens one address for every worker. Linux spreads clients over sockets that share a
// port. Other systems do not, so there all workers accept from the same socket.
static bool open_address(const Address& addr, std::vector<Sockets>& workers) {
#ifdef __linux__
	// Sharing would also let a second copy of the proxy take half the clients of the
	// first one, so check that the port is free before sharing it.
	int probe = bind_socket(addr, false);
	if (probe < 0)
		return false;
	close(probe);
	for (Sockets& sockets : workers) {
		sockets.push_back(listen_on(addr, true));
		if (!sockets.back())
			return false;
	}
#else
	auto shared = listen_on(addr, false);
	if (!shared)
		return false;
	for (Sockets& sockets : workers)
		sockets.push_back(shared);
#endif
	return true;
}

static bool open_listeners(const Config& config, std::vector<Sockets>& workers) {
	std::vector<Address> addresses;
	std::vector<std::string> entries = config.listen;
	if (entries.empty())
		entries.push_back(":" + std::to_string(config.port));
	for (const std::string& entry : entries) {
		std::vector<Address> parsed;
		if (!parse_listen(entry, config.port, parsed)) {
			Log::error("invalid listen address: " + entry);
			return false;
		}
		addresses.insert(addresses.end(), parsed.begin(), parsed.end());
	}

	for (const Address& addr : addresses) {
		if (open_address(addr, workers)) {
			Log::info("listening on " + describe(addr));
			continue;
		}
		if (addr.family() == AF_INET6 && is_unspecified(Ip::from(addr)) && (errno == EAFNOSUPPORT || errno == EADDRNOTAVAIL)) {
			Log::info("IPv6 is not available, using IPv4 only");
			continue;
		}
		Log::error("cannot listen on " + describe(addr) + ": " + strerror(errno));
		return false;
	}
	return !workers.front().empty();
}

// Each client needs up to two sockets, and the usual limit of 256 or 1024 is far too low.
static void raise_file_limit(Config& config) {
	const rlim_t spare = 1024;
	rlimit limit{};
	if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
		return;
	rlim_t wanted = static_cast<rlim_t>(config.max_connections) * 2 + spare;
	if (limit.rlim_cur >= wanted)
		return;
	rlim_t before = limit.rlim_cur;
	limit.rlim_cur = std::min(wanted, limit.rlim_max);
	if (setrlimit(RLIMIT_NOFILE, &limit) != 0)
		limit.rlim_cur = before;
	if (limit.rlim_cur < wanted) {
		rlim_t usable = limit.rlim_cur > 2 * spare ? limit.rlim_cur - spare : limit.rlim_cur / 2;
		config.max_connections = std::max(1, static_cast<int>(usable / 2));
		Log::warn("open file limit is " + std::to_string(limit.rlim_cur) + ", so max-connections is lowered to " + std::to_string(config.max_connections));
	}
}

// Sent by the process to itself once every worker has stopped.
constexpr int WORKERS_DONE = SIGUSR1;

int main(int argc, char** argv) {
	Config config;
	std::string error;
	switch (load_config(argc, argv, config, error)) {
		case ConfigResult::Exit:
			return 0;
		case ConfigResult::Error:
			std::cerr << "proxy-server: " << error << "\nTry --help for the list of options.\n";
			return 2;
		case ConfigResult::Ok:
			break;
	}
	if (!Log::open(config.log_file, config.log_level)) {
		std::cerr << "proxy-server: cannot open " << config.log_file << ": " << strerror(errno) << "\n";
		return 1;
	}

	// Writing to a closed connection must be an error, not the end of the process.
	signal(SIGPIPE, SIG_IGN);
	// Threads inherit this mask, so only the loop at the bottom receives these.
	sigset_t signals;
	sigemptyset(&signals);
	for (int sig : {SIGINT, SIGTERM, SIGHUP, WORKERS_DONE})
		sigaddset(&signals, sig);
	pthread_sigmask(SIG_BLOCK, &signals, nullptr);

	raise_file_limit(config);
	size_t threads = config.threads > 0 ? config.threads : std::max(1u, std::thread::hardware_concurrency());
	std::vector<Sockets> sockets(threads);
	if (!open_listeners(config, sockets))
		return 1;
	if (config.allow.empty() && config.users.empty())
		Log::warn("only clients on this machine are served; use --allow or --auth-file to let others in");

	Resolver resolver(config.dns_threads);
	std::atomic<int> connections{0};
	std::vector<std::unique_ptr<Worker>> workers;
	for (Sockets& own : sockets)
		workers.push_back(std::make_unique<Worker>(config, resolver, connections, own));
	sockets.clear();
	std::vector<std::thread> running;
	for (auto& worker : workers)
		running.emplace_back([&worker] {
			worker->run();
		});
	Log::info("started with " + std::to_string(threads) + (threads == 1 ? " thread" : " threads"));

	bool stopping = false;
	std::thread finisher;
	while (true) {
		int sig = 0;
		if (sigwait(&signals, &sig) != 0)
			continue;
		if (sig == SIGHUP) {
			if (!Log::reopen())
				Log::error(std::string("cannot reopen the log file: ") + strerror(errno));
			continue;
		}
		if (sig == WORKERS_DONE) {
			if (!stopping)
				continue;
			finisher.join();
			Log::info("stopped");
			return 0;
		}
		if (stopping) {
			Log::warn("stopping now");
			_exit(1);
		}
		stopping = true;
		Log::info("stopping");
		for (auto& worker : workers)
			worker->stop();
		// Wait for the workers elsewhere, so that a second signal can still cut it short.
		finisher = std::thread([&running] {
			for (std::thread& thread : running)
				thread.join();
			kill(getpid(), WORKERS_DONE);
		});
	}
}
