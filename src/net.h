#pragma once

#include <netinet/in.h>
#include <sys/socket.h>

#include <array>
#include <cstdint>
#include <string>

namespace Proxy {

struct Address {
	sockaddr_storage ss{};
	socklen_t len = 0;

	int family() const {
		return ss.ss_family;
	}
	const sockaddr* sa() const {
		return reinterpret_cast<const sockaddr*>(&ss);
	}
	uint16_t port() const;
	void set_port(uint16_t port);
};

// An IP address without a port. IPv4-mapped IPv6 addresses are stored as IPv4, so
// ::ffff:127.0.0.1 cannot slip past a rule written for 127.0.0.1.
struct Ip {
	bool v4 = true;
	std::array<uint8_t, 16> bytes{};

	static Ip from(const Address& addr);
	static bool parse(const std::string& text, Ip& out);
	std::string str() const;
	bool operator==(const Ip& other) const {
		return v4 == other.v4 && bytes == other.bytes;
	}
};

struct Cidr {
	Ip ip;
	int prefix = 0;

	// Accepts "10.0.0.0/8", "fd00::/8" or a single address.
	static bool parse(const std::string& text, Cidr& out);
	bool contains(const Ip& other) const;
};

bool is_loopback(const Ip& ip);
bool is_unspecified(const Ip& ip); // 0.0.0.0 or ::

// Addresses that only mean something on the proxy's own machine: loopback, unspecified
// (which connects to loopback) and link-local, where cloud metadata services live.
bool is_host_local(const Ip& ip);

// Turns a numeric address into an Address; false if `host` is a name.
bool parse_numeric_host(const std::string& host, Address& out);

// Both return a non-blocking, close-on-exec socket, or -1 with errno set.
int open_tcp_socket(int family);
int accept_tcp(int listen_fd, Address& peer);

void set_tcp_options(int fd);
bool set_nonblocking(int fd);

} // namespace Proxy
