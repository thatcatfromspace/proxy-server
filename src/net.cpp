#include "net.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <unistd.h>

#include <cstring>

namespace Proxy {

uint16_t Address::port() const {
	if (family() == AF_INET)
		return ntohs(reinterpret_cast<const sockaddr_in*>(&ss)->sin_port);
	return ntohs(reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_port);
}

void Address::set_port(uint16_t port) {
	if (family() == AF_INET)
		reinterpret_cast<sockaddr_in*>(&ss)->sin_port = htons(port);
	else
		reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port = htons(port);
}

static Ip ip_from_v6(const uint8_t* raw) {
	static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
	Ip ip;
	ip.v4 = memcmp(raw, mapped, sizeof(mapped)) == 0;
	if (ip.v4)
		memcpy(ip.bytes.data(), raw + 12, 4);
	else
		memcpy(ip.bytes.data(), raw, 16);
	return ip;
}

Ip Ip::from(const Address& addr) {
	if (addr.family() == AF_INET6)
		return ip_from_v6(reinterpret_cast<const sockaddr_in6*>(&addr.ss)->sin6_addr.s6_addr);
	Ip ip;
	memcpy(ip.bytes.data(), &reinterpret_cast<const sockaddr_in*>(&addr.ss)->sin_addr, 4);
	return ip;
}

bool Ip::parse(const std::string& text, Ip& out) {
	Address addr;
	if (!parse_numeric_host(text, addr))
		return false;
	out = from(addr);
	return true;
}

std::string Ip::str() const {
	char buf[INET6_ADDRSTRLEN] = "";
	inet_ntop(v4 ? AF_INET : AF_INET6, bytes.data(), buf, sizeof(buf));
	return buf;
}

bool Cidr::parse(const std::string& text, Cidr& out) {
	auto slash = text.find('/');
	if (!Ip::parse(text.substr(0, slash), out.ip))
		return false;
	int max = out.ip.v4 ? 32 : 128;
	out.prefix = max;
	if (slash == std::string::npos)
		return true;

	std::string digits = text.substr(slash + 1);
	if (digits.empty() || digits.size() > 3 || digits.find_first_not_of("0123456789") != std::string::npos)
		return false;
	out.prefix = std::stoi(digits);
	return out.prefix <= max;
}

bool Cidr::contains(const Ip& other) const {
	if (ip.v4 != other.v4)
		return false;
	int whole = prefix / 8;
	int rest = prefix % 8;
	if (memcmp(ip.bytes.data(), other.bytes.data(), whole) != 0)
		return false;
	return rest == 0 || ((ip.bytes[whole] ^ other.bytes[whole]) >> (8 - rest)) == 0;
}

bool is_loopback(const Ip& ip) {
	if (ip.v4)
		return ip.bytes[0] == 127;
	Ip one;
	one.v4 = false;
	one.bytes[15] = 1;
	return ip == one;
}

bool is_unspecified(const Ip& ip) {
	return ip.bytes == std::array<uint8_t, 16>{};
}

bool is_host_local(const Ip& ip) {
	const auto& b = ip.bytes;
	if (is_loopback(ip) || is_unspecified(ip))
		return true;
	if (ip.v4)
		return b[0] == 0 || (b[0] == 169 && b[1] == 254);
	return b[0] == 0xfe && (b[1] & 0xc0) == 0x80;
}

bool parse_numeric_host(const std::string& host, Address& out) {
	out = Address{};
	auto* in4 = reinterpret_cast<sockaddr_in*>(&out.ss);
	if (inet_pton(AF_INET, host.c_str(), &in4->sin_addr) == 1) {
		out.ss.ss_family = AF_INET;
		out.len = sizeof(sockaddr_in);
		return true;
	}
	out = Address{};
	auto* in6 = reinterpret_cast<sockaddr_in6*>(&out.ss);
	if (inet_pton(AF_INET6, host.c_str(), &in6->sin6_addr) == 1) {
		out.ss.ss_family = AF_INET6;
		out.len = sizeof(sockaddr_in6);
		return true;
	}
	return false;
}

bool set_nonblocking(int fd) {
	int flags = fcntl(fd, F_GETFL, 0);
	return flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1 && fcntl(fd, F_SETFD, FD_CLOEXEC) != -1;
}

static int make_nonblocking(int fd) {
	if (fd >= 0 && !set_nonblocking(fd)) {
		close(fd);
		return -1;
	}
	return fd;
}

int open_tcp_socket(int family) {
	return make_nonblocking(socket(family, SOCK_STREAM, 0));
}

int accept_tcp(int listen_fd, Address& peer) {
	peer.len = sizeof(peer.ss);
	auto* sa = reinterpret_cast<sockaddr*>(&peer.ss);
#ifdef __linux__
	return accept4(listen_fd, sa, &peer.len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
	return make_nonblocking(accept(listen_fd, sa, &peer.len));
#endif
}

void set_tcp_options(int fd) {
	int on = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
}

} // namespace Proxy
