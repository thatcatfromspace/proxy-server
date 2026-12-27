#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "auth.h"
#include "log.h"
#include "net.h"

namespace Proxy {

struct Config {
	uint16_t port = 8080;
	std::vector<std::string> listen; // empty means every IPv4 and IPv6 address
	int threads = 0;                 // 0 means one per CPU
	int max_connections = 10000;

	// Who may use the proxy. With no rule and no users, only this machine may.
	std::vector<Cidr> allow;
	std::vector<Cidr> deny;
	Credentials users;

	// Where they may go.
	std::set<uint16_t> connect_ports; // empty means any
	std::vector<std::string> deny_hosts;
	std::vector<Cidr> deny_dests;
	bool local_dest = false;

	// Seconds.
	int header_timeout = 30;
	int keepalive_timeout = 60;
	int connect_timeout = 10;
	int idle_timeout = 600;
	int shutdown_timeout = 5;
	int dns_ttl = 60;
	int dns_threads = 8;

	bool via = true;
	bool forwarded_for = false;
	std::string log_file;
	LogLevel log_level = LogLevel::Info;

	bool client_allowed(const Ip& ip) const;
	bool host_denied(const std::string& host) const;
	bool dest_denied(const Ip& dest, bool client_is_local) const;
};

enum class ConfigResult {
	Ok,
	Exit, // --help or --version was handled
	Error,
};

ConfigResult load_config(int argc, const char* const* argv, Config& out, std::string& error);

} // namespace Proxy
