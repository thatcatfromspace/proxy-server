#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Proxy {

constexpr size_t MAX_HEAD_SIZE = 64 * 1024;

// Finds where one message body ends in a stream of bytes.
class Body {
public:
	enum class Kind {
		None,
		Length,
		Chunked,
		UntilClose,
	};

	Body() : Body(Kind::None) {
	}
	explicit Body(Kind kind, uint64_t length = 0);

	Kind kind() const {
		return kind_;
	}
	bool done() const {
		return state_ == State::Done;
	}
	bool failed() const {
		return state_ == State::Failed;
	}

	// Returns how many of the `n` bytes belong to this body. For chunked bodies the
	// data without its chunk framing is also appended to `payload`, if given.
	size_t consume(const char* p, size_t n, std::string* payload = nullptr);

private:
	enum class State {
		Data,
		Size,
		SizeSpace,
		Extension,
		SizeLf,
		DataCr,
		DataLf,
		TrailerStart,
		Trailer,
		TrailerLf,
		EndLf,
		Done,
		Failed,
	};

	State step(char c);
	State after_size(char c);

	Kind kind_;
	State state_;
	uint64_t remaining_;  // bytes left in the body or in the current chunk
	int digits_ = 0;      // hex digits seen in the current chunk size
	size_t overhead_ = 0; // chunk extension and trailer bytes, which are limited
};

struct Header {
	std::string_view name;
	std::string_view value;
};

struct Authority {
	std::string host; // without the brackets of an IPv6 literal
	uint16_t port = 0;
};

// The string_views point into the buffer that was parsed.
struct Request {
	std::string_view method;
	std::string_view target;
	std::vector<Header> headers;

	bool http10 = false;
	bool is_connect = false;
	bool keep_alive = false;
	bool websocket = false;
	Authority authority;
	std::string host_header;
	std::string path;
	Body body;
};

struct Response {
	int status = 0;
	std::string_view reason;
	std::vector<Header> headers;

	bool keep_alive = false;
	bool websocket = false;
	Body body;
};

struct ForwardOptions {
	bool via = true;
	std::string forwarded_for; // the client address, or empty to leave the header out
};

enum class HeadScan {
	Incomplete,
	Complete,
	Invalid,
	TooLarge,
};

// Looks for the blank line that ends a message head. `pos` carries progress between
// calls as more bytes arrive, and holds the size of the head once it is complete.
HeadScan scan_head(std::string_view buf, size_t& pos);

// Returns 0, or the HTTP status to refuse the request with and a reason in `error`.
int parse_request(std::string_view head, Request& out, std::string& error);

// `method` is the request's method, since it decides whether a body follows.
bool parse_response(std::string_view head, std::string_view method, Response& out);

// `default_port` 0 means the port is required.
bool parse_authority(std::string_view text, uint16_t default_port, Authority& out);

std::string build_request_head(const Request& req, const ForwardOptions& opts);
std::string build_response_head(const Response& res, const ForwardOptions& opts, bool keep_alive, bool http10_client);

bool iequals(std::string_view a, std::string_view b);
std::string_view find_header(const std::vector<Header>& headers, std::string_view name);

// The whole string must be a decimal number no larger than `max`.
bool parse_number(std::string_view text, uint64_t max, uint64_t& out);

} // namespace Proxy
