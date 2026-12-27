#include "http.h"

#include <algorithm>
#include <cstring>

#include "net.h"

namespace Proxy {

static const char* const VIA = "Via: 1.1 proxy-server\r\n";

static char lower(char c) {
	return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static bool is_digit(char c) {
	return c >= '0' && c <= '9';
}

static bool is_alnum(char c) {
	return is_digit(c) || (lower(c) >= 'a' && lower(c) <= 'z');
}

static bool is_control(char c) {
	unsigned char u = c;
	return u < 0x20 || u == 0x7f;
}

static bool is_token(std::string_view s) {
	return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
		return is_alnum(c) || (c != '\0' && strchr("!#$%&'*+-.^_`|~", c));
	});
}

static bool starts_with(std::string_view s, std::string_view prefix) {
	return s.substr(0, prefix.size()) == prefix;
}

static std::string_view trim(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
		s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
		s.remove_suffix(1);
	return s;
}

bool iequals(std::string_view a, std::string_view b) {
	return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
		       return lower(x) == lower(y);
	       });
}

bool parse_number(std::string_view text, uint64_t max, uint64_t& out) {
	if (text.empty())
		return false;
	uint64_t value = 0;
	for (char c : text) {
		if (!is_digit(c))
			return false;
		uint64_t digit = c - '0';
		if (value > (max - digit) / 10)
			return false;
		value = value * 10 + digit;
	}
	out = value;
	return true;
}

std::string_view find_header(const std::vector<Header>& headers, std::string_view name) {
	for (const Header& h : headers)
		if (iequals(h.name, name))
			return h.value;
	return {};
}

// Calls fn for every item of a comma-separated header, over all its occurrences.
template <typename Fn>
static void each_item(const std::vector<Header>& headers, std::string_view name, Fn fn) {
	for (const Header& h : headers) {
		if (!iequals(h.name, name))
			continue;
		std::string_view rest = h.value;
		while (true) {
			auto comma = rest.find(',');
			std::string_view item = trim(rest.substr(0, comma));
			if (!item.empty())
				fn(item);
			if (comma == std::string_view::npos)
				break;
			rest.remove_prefix(comma + 1);
		}
	}
}

static bool has_item(const std::vector<Header>& headers, std::string_view name, std::string_view item) {
	bool found = false;
	each_item(headers, name, [&](std::string_view x) {
		found = found || iequals(x, item);
	});
	return found;
}

// ---- Body ----

Body::Body(Kind kind, uint64_t length) : kind_(kind), state_(State::Data), remaining_(length) {
	if (kind == Kind::None || (kind == Kind::Length && length == 0))
		state_ = State::Done;
	else if (kind == Kind::Chunked)
		state_ = State::Size;
}

// Only blanks or an extension may follow the size. Taking "0 1" for a size of 0 would let
// a server that reads it as 1 disagree about where the body ends.
Body::State Body::after_size(char c) {
	if (c == '\r')
		return State::SizeLf;
	if (c == ';')
		return State::Extension;
	return (c == ' ' || c == '\t') && ++overhead_ <= MAX_HEAD_SIZE ? State::SizeSpace : State::Failed;
}

Body::State Body::step(char c) {
	switch (state_) {
		case State::Size: {
			int digit = is_digit(c) ? c - '0' : (lower(c) >= 'a' && lower(c) <= 'f' ? lower(c) - 'a' + 10 : -1);
			if (digit >= 0) {
				remaining_ = remaining_ * 16 + digit;
				return ++digits_ <= 15 ? State::Size : State::Failed;
			}
			if (digits_ == 0)
				return State::Failed;
			return after_size(c);
		}
		case State::SizeSpace:
			return after_size(c);
		case State::Extension:
			if (c == '\r')
				return State::SizeLf;
			return (is_control(c) && c != '\t') || ++overhead_ > MAX_HEAD_SIZE ? State::Failed : State::Extension;
		case State::SizeLf:
			if (c != '\n')
				return State::Failed;
			return remaining_ == 0 ? State::TrailerStart : State::Data;
		case State::DataCr:
			return c == '\r' ? State::DataLf : State::Failed;
		case State::DataLf:
			digits_ = 0;
			return c == '\n' ? State::Size : State::Failed;
		case State::TrailerStart:
			if (c == '\r')
				return State::EndLf;
			return is_control(c) ? State::Failed : State::Trailer;
		case State::Trailer:
			if (c == '\r')
				return State::TrailerLf;
			return (is_control(c) && c != '\t') || ++overhead_ > MAX_HEAD_SIZE ? State::Failed : State::Trailer;
		case State::TrailerLf:
			return c == '\n' ? State::TrailerStart : State::Failed;
		case State::EndLf:
			return c == '\n' ? State::Done : State::Failed;
		default:
			return state_;
	}
}

size_t Body::consume(const char* p, size_t n, std::string* payload) {
	if (kind_ == Kind::UntilClose)
		return n;

	size_t i = 0;
	while (i < n && !done() && !failed()) {
		if (state_ != State::Data) {
			state_ = step(p[i++]);
			continue;
		}
		size_t take = std::min<uint64_t>(remaining_, n - i);
		if (payload)
			payload->append(p + i, take);
		i += take;
		remaining_ -= take;
		if (remaining_ == 0)
			state_ = kind_ == Kind::Chunked ? State::DataCr : State::Done;
	}
	return i;
}

// ---- Parsing ----

HeadScan scan_head(std::string_view buf, size_t& pos) {
	while (pos < buf.size()) {
		const void* hit = memchr(buf.data() + pos, '\n', buf.size() - pos);
		if (!hit) {
			pos = buf.size();
			break;
		}
		size_t lf = static_cast<const char*>(hit) - buf.data();
		if (lf == 0 || buf[lf - 1] != '\r')
			return HeadScan::Invalid;
		pos = lf + 1;
		if (lf >= 3 && buf[lf - 2] == '\n')
			return pos <= MAX_HEAD_SIZE ? HeadScan::Complete : HeadScan::TooLarge;
	}
	return pos < MAX_HEAD_SIZE ? HeadScan::Incomplete : HeadScan::TooLarge;
}

static std::string_view next_line(std::string_view& rest) {
	auto end = rest.find("\r\n");
	std::string_view line = rest.substr(0, end);
	rest.remove_prefix(std::min(rest.size(), line.size() + 2));
	return line;
}

static bool parse_headers(std::string_view rest, std::vector<Header>& out) {
	out.clear();
	while (true) {
		std::string_view line = next_line(rest);
		if (line.empty())
			return true;
		auto colon = line.find(':');
		if (colon == std::string_view::npos)
			return false;
		// The name check also refuses folded lines and a space before the colon.
		Header h{line.substr(0, colon), trim(line.substr(colon + 1))};
		if (!is_token(h.name))
			return false;
		for (char c : h.value)
			if (is_control(c) && c != '\t')
				return false;
		out.push_back(h);
	}
}

struct Framing {
	bool has_length = false;
	uint64_t length = 0;
	bool has_encoding = false;
	bool chunked = false; // "chunked" is the only transfer coding
};

static bool parse_framing(const std::vector<Header>& headers, Framing& out) {
	for (const Header& h : headers) {
		if (!iequals(h.name, "Content-Length"))
			continue;
		uint64_t length = 0;
		if (!parse_number(h.value, INT64_MAX, length) || (out.has_length && length != out.length))
			return false;
		out.has_length = true;
		out.length = length;
	}
	int codings = 0;
	for (const Header& h : headers)
		out.has_encoding = out.has_encoding || iequals(h.name, "Transfer-Encoding");
	each_item(headers, "Transfer-Encoding", [&](std::string_view coding) {
		codings++;
		out.chunked = iequals(coding, "chunked");
	});
	out.chunked = out.chunked && codings == 1;
	return true;
}

static bool wants_keep_alive(const std::vector<Header>& headers, bool http10) {
	if (has_item(headers, "Connection", "close") || has_item(headers, "Proxy-Connection", "close"))
		return false;
	return !http10 || has_item(headers, "Connection", "keep-alive") || has_item(headers, "Proxy-Connection", "keep-alive");
}

static bool is_websocket_upgrade(const std::vector<Header>& headers) {
	return has_item(headers, "Connection", "upgrade") && iequals(find_header(headers, "Upgrade"), "websocket");
}

bool parse_authority(std::string_view text, uint16_t default_port, Authority& out) {
	std::string_view host, port;
	if (!text.empty() && text.front() == '[') {
		auto end = text.find(']');
		if (end == std::string_view::npos)
			return false;
		host = text.substr(1, end - 1);
		Ip ip;
		if (host.find(':') == std::string_view::npos || !Ip::parse(std::string(host), ip))
			return false;
		port = text.substr(end + 1);
	} else {
		auto colon = text.find(':');
		host = text.substr(0, colon);
		port = colon == std::string_view::npos ? std::string_view{} : text.substr(colon);
		if (host.empty() || host.size() > 255)
			return false;
		for (char c : host)
			if (!is_alnum(c) && c != '.' && c != '-' && c != '_')
				return false;
	}

	out.host.assign(host);
	out.port = default_port;
	if (port.empty())
		return default_port != 0;
	if (port.front() != ':')
		return false;
	port.remove_prefix(1);
	if (port.empty())
		return default_port != 0;
	uint64_t number = 0;
	if (!parse_number(port, 65535, number) || number == 0)
		return false;
	out.port = static_cast<uint16_t>(number);
	return true;
}

static int refuse(int status, const char* reason, std::string& error) {
	error = reason;
	return status;
}

// Fills authority, host_header and path from the request target and Host header.
static int parse_target(Request& out, std::string& error) {
	const std::string_view scheme = "http://";
	std::string_view host;
	int hosts = 0;
	for (const Header& h : out.headers) {
		if (iequals(h.name, "Host")) {
			host = h.value;
			hosts++;
		}
	}
	if (hosts > 1)
		return refuse(400, "more than one Host header", error);

	if (out.is_connect) {
		if (!parse_authority(out.target, 0, out.authority))
			return refuse(400, "CONNECT needs a valid host:port", error);
		return 0;
	}

	if (out.target.size() >= scheme.size() && iequals(out.target.substr(0, scheme.size()), scheme)) {
		std::string_view url = out.target.substr(scheme.size());
		auto end = url.find_first_of("/?#");
		host = url.substr(0, end);
		std::string_view rest = end == std::string_view::npos ? std::string_view{} : url.substr(end);
		if (rest.empty() && out.method == "OPTIONS")
			out.path = "*";
		else
			out.path = (starts_with(rest, "/") ? "" : "/") + std::string(rest);
	} else if (starts_with(out.target, "/") || (out.target == "*" && out.method == "OPTIONS")) {
		// Sent as if to a normal web server, so the Host header says where it goes.
		if (host.empty())
			return refuse(400, "relative URL without a Host header", error);
		out.path.assign(out.target);
	} else {
		return refuse(400, "unsupported URL; use http:// or the CONNECT method", error);
	}

	if (!parse_authority(host, 80, out.authority))
		return refuse(400, "invalid host in URL", error);
	out.host_header.assign(host);
	return 0;
}

int parse_request(std::string_view head, Request& out, std::string& error) {
	out = Request{};
	std::string_view rest = head;
	std::string_view line = next_line(rest);

	auto first = line.find(' ');
	auto last = line.rfind(' ');
	if (first == std::string_view::npos || first == last)
		return refuse(400, "malformed request line", error);
	out.method = line.substr(0, first);
	out.target = line.substr(first + 1, last - first - 1);
	std::string_view version = line.substr(last + 1);

	if (!is_token(out.method) || out.target.empty())
		return refuse(400, "malformed request line", error);
	for (char c : out.target)
		if (is_control(c) || c == ' ')
			return refuse(400, "malformed request line", error);
	if (version != "HTTP/1.1" && version != "HTTP/1.0")
		return refuse(starts_with(version, "HTTP/") ? 505 : 400, "unsupported HTTP version", error);
	out.http10 = version == "HTTP/1.0";

	if (!parse_headers(rest, out.headers))
		return refuse(400, "malformed header", error);

	out.is_connect = out.method == "CONNECT";
	int status = parse_target(out, error);
	if (status != 0)
		return status;

	// Two ways to state the length let two servers disagree about where a request ends.
	Framing framing;
	if (!parse_framing(out.headers, framing) || (framing.has_length && framing.has_encoding))
		return refuse(400, "conflicting or invalid message length", error);
	if (framing.has_encoding && (out.http10 || out.is_connect))
		return refuse(400, "unexpected Transfer-Encoding", error);
	if (framing.has_encoding && !framing.chunked)
		return refuse(501, "unsupported Transfer-Encoding", error);
	if (out.is_connect && framing.length > 0)
		return refuse(400, "CONNECT cannot have a body", error);
	if (framing.chunked)
		out.body = Body(Body::Kind::Chunked);
	else if (framing.length > 0)
		out.body = Body(Body::Kind::Length, framing.length);

	out.keep_alive = wants_keep_alive(out.headers, out.http10);
	out.websocket = !out.http10 && out.method == "GET" && out.body.done() && is_websocket_upgrade(out.headers);
	return 0;
}

bool parse_response(std::string_view head, std::string_view method, Response& out) {
	out = Response{};
	std::string_view rest = head;
	std::string_view line = next_line(rest);

	// "HTTP/1.x NNN reason"
	if (line.size() < 12 || !starts_with(line, "HTTP/1.") || !is_digit(line[7]) || line[8] != ' ' || (line.size() > 12 && line[12] != ' '))
		return false;
	uint64_t status = 0;
	if (!parse_number(line.substr(9, 3), 999, status) || status < 100)
		return false;
	out.status = static_cast<int>(status);
	out.reason = line.size() > 13 ? line.substr(13) : std::string_view{};
	for (char c : out.reason)
		if (is_control(c) && c != '\t')
			return false;

	Framing framing;
	if (!parse_headers(rest, out.headers) || !parse_framing(out.headers, framing))
		return false;

	out.websocket = status == 101 && is_websocket_upgrade(out.headers);
	out.keep_alive = wants_keep_alive(out.headers, line[7] == '0');

	if (method == "HEAD" || status < 200 || status == 204 || status == 304)
		out.body = Body();
	else if (framing.has_encoding)
		out.body = Body(framing.chunked ? Body::Kind::Chunked : Body::Kind::UntilClose);
	else if (framing.has_length)
		out.body = Body(Body::Kind::Length, framing.length);
	else
		out.body = Body(Body::Kind::UntilClose);
	if (out.body.kind() == Body::Kind::UntilClose)
		out.keep_alive = false;
	return true;
}

// ---- Building ----

static bool one_of(std::string_view name, std::initializer_list<std::string_view> names) {
	return std::any_of(names.begin(), names.end(), [&](std::string_view n) {
		return iequals(name, n);
	});
}

// Copies the headers meant for the far end, leaving out those that only concern one
// connection. A sender can list more of those in Connection, but not to hide the length.
static void copy_headers(const std::vector<Header>& headers, bool drop_length, std::string& out) {
	bool length_sent = false;
	for (const Header& h : headers) {
		if (iequals(h.name, "Content-Length")) {
			if (drop_length || length_sent)
				continue;
			length_sent = true;
		} else if (iequals(h.name, "Transfer-Encoding")) {
			// Kept: chunked bodies are passed on with their framing intact.
		} else if (one_of(h.name, {"Connection", "Proxy-Connection", "Keep-Alive", "TE", "Upgrade", "Host",
		                           "Proxy-Authorization", "Proxy-Authenticate", "Proxy-Authentication-Info"}) ||
		           has_item(headers, "Connection", h.name)) {
			continue;
		}
		out.append(h.name).append(": ").append(h.value).append("\r\n");
	}
}

std::string build_request_head(const Request& req, const ForwardOptions& opts) {
	std::string out;
	out.reserve(512);
	out.append(req.method).append(" ").append(req.path).append(" HTTP/1.1\r\nHost: ").append(req.host_header).append("\r\n");
	copy_headers(req.headers, false, out);
	if (req.websocket)
		out.append("Connection: upgrade\r\nUpgrade: websocket\r\n");
	if (opts.via)
		out.append(VIA);
	if (!opts.forwarded_for.empty())
		out.append("X-Forwarded-For: ").append(opts.forwarded_for).append("\r\n");
	out.append("\r\n");
	return out;
}

std::string build_response_head(const Response& res, const ForwardOptions& opts, bool keep_alive, bool http10_client) {
	bool chunked = res.body.kind() == Body::Kind::Chunked;
	std::string out;
	out.reserve(512);
	out.append("HTTP/1.1 ").append(std::to_string(res.status)).append(" ").append(res.reason).append("\r\n");

	if (chunked && http10_client) {
		// The body is sent without chunk framing, so the header must not announce it.
		std::vector<Header> kept;
		std::copy_if(res.headers.begin(), res.headers.end(), std::back_inserter(kept), [](const Header& h) {
			return !one_of(h.name, {"Transfer-Encoding", "Trailer"});
		});
		copy_headers(kept, true, out);
	} else {
		copy_headers(res.headers, chunked, out);
	}

	if (res.websocket)
		out.append("Connection: upgrade\r\nUpgrade: websocket\r\n");
	else if (res.status >= 200 && !keep_alive)
		out.append("Connection: close\r\n");
	else if (res.status >= 200 && http10_client)
		out.append("Connection: keep-alive\r\n");
	if (opts.via)
		out.append(VIA);
	out.append("\r\n");
	return out;
}

} // namespace Proxy
