#include "config.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>

#include "http.h"

namespace Proxy {

static const char* const VERSION = "1.0.0";

using Setter = std::function<bool(Config&, const std::string&)>;

// One table serves both the command line (--name value) and the config file (name value).
struct Option {
	const char* name;
	const char* value;
	const char* help;
	Setter set;
};

static Setter number(int Config::* field, int min, int max) {
	return [=](Config& c, const std::string& text) {
		uint64_t value = 0;
		if (!parse_number(text, max, value) || static_cast<int>(value) < min)
			return false;
		c.*field = static_cast<int>(value);
		return true;
	};
}

static Setter on_off(bool Config::* field) {
	return [=](Config& c, const std::string& text) {
		c.*field = text == "on";
		return text == "on" || text == "off";
	};
}

static Setter cidr_list(std::vector<Cidr> Config::* field) {
	return [=](Config& c, const std::string& text) {
		Cidr cidr;
		if (!Cidr::parse(text, cidr))
			return false;
		(c.*field).push_back(cidr);
		return true;
	};
}

static bool parse_port(const std::string& text, uint16_t& out) {
	uint64_t value = 0;
	if (!parse_number(text, 65535, value) || value == 0)
		return false;
	out = static_cast<uint16_t>(value);
	return true;
}

static std::string normalize_host(std::string host) {
	std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) {
		return static_cast<char>(tolower(c));
	});
	while (!host.empty() && host.back() == '.')
		host.pop_back();
	return host;
}

static const std::vector<Option>& options() {
	static const std::vector<Option> table = {
	    {"port", "PORT", "Port to listen on (default 8080)", [](Config& c, const std::string& v) {
		     return parse_port(v, c.port);
	     }},
	    {"listen", "ADDR[:PORT]", "Address to listen on; repeatable (default all addresses)", [](Config& c, const std::string& v) {
		     c.listen.push_back(v);
		     return !v.empty();
	     }},
	    {"threads", "N", "Worker threads; 0 means one per CPU (default 0)", number(&Config::threads, 0, 1024)},
	    {"max-connections", "N", "Most clients served at once (default 10000)", number(&Config::max_connections, 1, 10000000)},
	    {"allow", "CIDR", "Client addresses that may connect; repeatable", cidr_list(&Config::allow)},
	    {"deny", "CIDR", "Client addresses to refuse, checked before allow; repeatable", cidr_list(&Config::deny)},
	    {"auth-file", "FILE", "Require a login from this file of user:password lines", [](Config& c, const std::string& v) {
		     std::string error;
		     bool ok = c.users.load(v, error);
		     if (!ok)
			     Log::error(error);
		     return ok;
	     }},
	    {"connect-port", "PORT|any", "Ports CONNECT may reach; repeatable (default 443 and 563)", [](Config& c, const std::string& v) {
		     // The first value replaces the defaults, which load_config() adds if there is none.
		     uint16_t port = 0;
		     if (v == "any")
			     c.connect_ports = {0};
		     else if (parse_port(v, port))
			     c.connect_ports.insert(port);
		     else
			     return false;
		     return true;
	     }},
	    {"deny-host", "DOMAIN", "Refuse this domain and its subdomains; repeatable", [](Config& c, const std::string& v) {
		     std::string host = normalize_host(v);
		     host.erase(0, host.find_first_not_of('.'));
		     c.deny_hosts.push_back(host);
		     return !host.empty();
	     }},
	    {"deny-dest", "CIDR", "Refuse destinations in this range; repeatable", cidr_list(&Config::deny_dests)},
	    {"local-dest", "on|off", "Let remote clients reach this machine's loopback and link-local addresses (default off)", on_off(&Config::local_dest)},
	    {"header-timeout", "SEC", "Time a client has to send its request head (default 30)", number(&Config::header_timeout, 1, 86400)},
	    {"keepalive-timeout", "SEC", "Time an unused connection is kept between requests (default 60)", number(&Config::keepalive_timeout, 1, 86400)},
	    {"connect-timeout", "SEC", "Time for a DNS lookup, and then for connecting (default 10)", number(&Config::connect_timeout, 1, 86400)},
	    {"idle-timeout", "SEC", "Time a request or tunnel may go without any data (default 600)", number(&Config::idle_timeout, 1, 86400)},
	    {"shutdown-timeout", "SEC", "Time to let requests finish when stopping (default 5)", number(&Config::shutdown_timeout, 0, 86400)},
	    {"dns-ttl", "SEC", "Time to remember a DNS answer; 0 turns this off (default 60)", number(&Config::dns_ttl, 0, 86400)},
	    {"dns-threads", "N", "DNS lookups that can run at once (default 8)", number(&Config::dns_threads, 1, 256)},
	    {"via", "on|off", "Add a Via header (default on)", on_off(&Config::via)},
	    {"forwarded-for", "on|off", "Tell destinations the client's address (default off)", on_off(&Config::forwarded_for)},
	    {"log-file", "FILE", "Log to this file instead of stderr; SIGHUP reopens it", [](Config& c, const std::string& v) {
		     c.log_file = v;
		     return !v.empty();
	     }},
	    {"log-level", "LEVEL", "error, warn, info or debug; info logs every request (default info)", [](Config& c, const std::string& v) {
		     static const char* const names[] = {"error", "warn", "info", "debug"};
		     for (int i = 0; i < 4; i++) {
			     if (v == names[i]) {
				     c.log_level = static_cast<LogLevel>(i);
				     return true;
			     }
		     }
		     return false;
	     }},
	};
	return table;
}

static bool apply(Config& config, const std::string& name, const std::string& value, std::string& error) {
	for (const Option& option : options()) {
		if (name != option.name)
			continue;
		if (option.set(config, value))
			return true;
		error = "invalid value for " + name + ": \"" + value + "\" (expected " + option.value + ")";
		return false;
	}
	error = "unknown option: " + name;
	return false;
}

static bool load_file(const std::string& path, Config& config, std::string& error) {
	std::ifstream in(path);
	if (!in) {
		error = "cannot read " + path + ": " + strerror(errno);
		return false;
	}
	const char* const blanks = " \t\r";
	std::string line;
	for (int number = 1; std::getline(in, line); number++) {
		line.erase(0, line.find_first_not_of(blanks));
		line.erase(line.find_last_not_of(blanks) + 1);
		if (line.empty() || line[0] == '#')
			continue;
		auto split = line.find_first_of(blanks);
		std::string name = line.substr(0, split);
		std::string value = split == std::string::npos ? "" : line.substr(line.find_first_not_of(blanks, split));
		if (!apply(config, name, value, error)) {
			error = path + ":" + std::to_string(number) + ": " + error;
			return false;
		}
	}
	return true;
}

static void print_help() {
	std::cout << "Usage: proxy-server [options]\n\nOptions:\n";
	auto print = [](std::string left, const std::string& help) {
		left.resize(std::max<size_t>(left.size() + 2, 30), ' ');
		std::cout << "  " << left << help << "\n";
	};
	print("-c, --config FILE", "Read options from a file: one \"name value\" per line");
	for (const Option& option : options())
		print((option.name == std::string("port") ? "-p, --" : "    --") + std::string(option.name) + " " + option.value, option.help);
	print("-h, --help", "Show this help");
	print("-V, --version", "Show the version");
	std::cout << "\nThe command line overrides the file, except that repeatable options add to it.\n";
}

ConfigResult load_config(int argc, const char* const* argv, Config& out, std::string& error) {
	std::vector<std::pair<std::string, std::string>> given;
	for (int i = 1; i < argc; i++) {
		std::string arg = argv[i];
		if (arg == "-h" || arg == "--help") {
			print_help();
			return ConfigResult::Exit;
		}
		if (arg == "-V" || arg == "--version") {
			std::cout << "proxy-server " << VERSION << "\n";
			return ConfigResult::Exit;
		}
		if (arg == "-c")
			arg = "--config";
		else if (arg == "-p")
			arg = "--port";
		if (arg.compare(0, 2, "--") != 0) {
			error = "unexpected argument: " + arg;
			return ConfigResult::Error;
		}
		arg.erase(0, 2);
		auto equals = arg.find('=');
		if (equals != std::string::npos) {
			given.emplace_back(arg.substr(0, equals), arg.substr(equals + 1));
		} else if (i + 1 < argc) {
			given.emplace_back(arg, argv[++i]);
		} else {
			error = "--" + arg + " needs a value";
			return ConfigResult::Error;
		}
	}

	for (const auto& [name, value] : given)
		if (name == "config" && !load_file(value, out, error))
			return ConfigResult::Error;
	for (const auto& [name, value] : given)
		if (name != "config" && !apply(out, name, value, error))
			return ConfigResult::Error;

	if (out.connect_ports.empty())
		out.connect_ports = {443, 563};
	else if (out.connect_ports.count(0))
		out.connect_ports.clear();
	return ConfigResult::Ok;
}

static bool any_contains(const std::vector<Cidr>& list, const Ip& ip) {
	return std::any_of(list.begin(), list.end(), [&](const Cidr& cidr) {
		return cidr.contains(ip);
	});
}

bool Config::client_allowed(const Ip& ip) const {
	if (any_contains(deny, ip))
		return false;
	if (!allow.empty())
		return any_contains(allow, ip);
	return !users.empty() || is_loopback(ip);
}

bool Config::host_denied(const std::string& host) const {
	if (deny_hosts.empty())
		return false;
	std::string name = normalize_host(host);
	return std::any_of(deny_hosts.begin(), deny_hosts.end(), [&](const std::string& denied) {
		if (name.size() == denied.size())
			return name == denied;
		return name.size() > denied.size() && name[name.size() - denied.size() - 1] == '.' &&
		       name.compare(name.size() - denied.size(), denied.size(), denied) == 0;
	});
}

bool Config::dest_denied(const Ip& dest, bool client_is_local) const {
	if (!local_dest && !client_is_local && is_host_local(dest))
		return true;
	return any_contains(deny_dests, dest);
}

} // namespace Proxy
