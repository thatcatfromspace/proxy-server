#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "src/auth.h"
#include "src/buffer.h"
#include "src/config.h"
#include "src/http.h"
#include "src/net.h"

using namespace Proxy;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(condition)                                                        \
	do {                                                                        \
		g_checks++;                                                             \
		if (!(condition)) {                                                     \
			g_failures++;                                                       \
			std::cerr << __FILE__ << ":" << __LINE__ << ": " #condition "\n"; \
		}                                                                       \
	} while (0)

// What the parsers return points into their input, so that has to outlive the checks.
static std::string g_head;

static int parse(const std::string& head, Request& req) {
	std::string error;
	g_head = head;
	return parse_request(g_head, req, error);
}

static int status_of(const std::string& head) {
	Request req;
	return parse(head, req);
}

static void test_buffer() {
	Buffer b;
	b.append("hello world");
	b.consume(6);
	CHECK(b.view() == "world");
	b.append("!");
	CHECK(b.view() == "world!");
	b.consume(6);
	CHECK(b.empty());
}

static void test_scan_head() {
	const std::string head = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
	size_t pos = 0;
	for (size_t n = 0; n < head.size(); n++)
		CHECK(scan_head(head.substr(0, n), pos) == HeadScan::Incomplete);
	CHECK(scan_head(head + "body", pos) == HeadScan::Complete);
	CHECK(pos == head.size());

	pos = 0;
	CHECK(scan_head("GET / HTTP/1.1\nHost: a\n\n", pos) == HeadScan::Invalid);
	pos = 0;
	CHECK(scan_head(std::string(MAX_HEAD_SIZE, 'a'), pos) == HeadScan::TooLarge);
	pos = 0;
	CHECK(scan_head(std::string(MAX_HEAD_SIZE, 'a') + "\r\n\r\n", pos) == HeadScan::TooLarge);
}

static void test_request_targets() {
	Request req;
	CHECK(parse("GET http://example.com/a?b=c HTTP/1.1\r\nHost: other\r\n\r\n", req) == 0);
	CHECK(req.authority.host == "example.com" && req.authority.port == 80);
	CHECK(req.path == "/a?b=c");
	CHECK(req.host_header == "example.com"); // the URL wins over the Host header

	CHECK(parse("GET HTTP://example.com:8081 HTTP/1.1\r\n\r\n", req) == 0);
	CHECK(req.authority.port == 8081 && req.path == "/" && req.host_header == "example.com:8081");
	CHECK(parse("GET http://example.com?q=/ HTTP/1.1\r\n\r\n", req) == 0);
	CHECK(req.path == "/?q=/");
	CHECK(parse("OPTIONS http://example.com HTTP/1.1\r\n\r\n", req) == 0);
	CHECK(req.path == "*");
	CHECK(parse("GET http://[::1]:81/ HTTP/1.1\r\n\r\n", req) == 0);
	CHECK(req.authority.host == "::1" && req.authority.port == 81);
	CHECK(parse("GET /x HTTP/1.1\r\nHost: example.com:82\r\n\r\n", req) == 0);
	CHECK(req.authority.host == "example.com" && req.authority.port == 82);

	CHECK(parse("CONNECT example.com:443 HTTP/1.1\r\n\r\n", req) == 0);
	CHECK(req.is_connect && req.authority.port == 443);
	CHECK(parse("CONNECT [2001:db8::1]:443 HTTP/1.1\r\n\r\n", req) == 0);
	CHECK(req.authority.host == "2001:db8::1" && req.authority.port == 443);

	for (const char* target : {"example.com", "example.com:", "example.com:0", "example.com:65536", "example.com:443x", ":443", "[::1:443", "[1.2.3.4]:443", "a@b:443"})
		CHECK(status_of("CONNECT " + std::string(target) + " HTTP/1.1\r\n\r\n") == 400);
	for (const char* target : {"https://example.com/", "ftp://example.com/", "http://", "http:///x", "http://u:p@example.com/", "http://a:99999/", "example.com", "*"})
		CHECK(status_of("GET " + std::string(target) + " HTTP/1.1\r\n\r\n") == 400);
	CHECK(status_of("GET / HTTP/1.1\r\n\r\n") == 400);
	CHECK(status_of("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n") == 400);
}

static void test_request_syntax() {
	const std::string start = "POST http://a/ HTTP/1.1\r\n";
	CHECK(status_of("GET\r\n\r\n") == 400);
	CHECK(status_of("GET http://a/\r\n\r\n") == 400);
	CHECK(status_of("GET http://a/ b HTTP/1.1\r\n\r\n") == 400);
	CHECK(status_of("GET http://a/ HTTP/2.0\r\n\r\n") == 505);
	CHECK(status_of("G(T http://a/ HTTP/1.1\r\n\r\n") == 400);
	CHECK(status_of(start + "Name : x\r\n\r\n") == 400);
	CHECK(status_of(start + "A: x\r\n folded\r\n\r\n") == 400);
	CHECK(status_of(start + "A: x\ry\r\n\r\n") == 400);
	CHECK(status_of(start + "no colon\r\n\r\n") == 400);

	CHECK(status_of(start + "Content-Length: 5\r\nContent-Length: 5\r\n\r\n") == 0);
	CHECK(status_of(start + "Content-Length: 5\r\nContent-Length: 6\r\n\r\n") == 400);
	for (const char* length : {"", "-1", "+5", "5, 5", "0x5", "5 5", "99999999999999999999"})
		CHECK(status_of(start + "Content-Length: " + length + "\r\n\r\n") == 400);
	CHECK(status_of(start + "Transfer-Encoding: chunked\r\n\r\n") == 0);
	CHECK(status_of(start + "Transfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n") == 400);
	CHECK(status_of(start + "Transfer-Encoding: gzip, chunked\r\n\r\n") == 501);
	CHECK(status_of(start + "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n") == 501);
	CHECK(status_of("POST http://a/ HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n") == 400);
	CHECK(status_of("CONNECT a:443 HTTP/1.1\r\nContent-Length: 5\r\n\r\n") == 400);
}

static void test_keep_alive() {
	Request req;
	parse("GET http://a/ HTTP/1.1\r\n\r\n", req);
	CHECK(req.keep_alive);
	parse("GET http://a/ HTTP/1.1\r\nConnection: x, Close\r\n\r\n", req);
	CHECK(!req.keep_alive);
	parse("GET http://a/ HTTP/1.0\r\n\r\n", req);
	CHECK(!req.keep_alive);
	parse("GET http://a/ HTTP/1.0\r\nProxy-Connection: keep-alive\r\n\r\n", req);
	CHECK(req.keep_alive);
}

static void test_request_forwarding() {
	Request req;
	parse("GET http://a:81/x HTTP/1.1\r\nHost: evil\r\nProxy-Authorization: Basic eDp5\r\nProxy-Connection: keep-alive\r\n"
	      "Connection: X-Private, content-length, host\r\nX-Private: 1\r\nContent-Length: 3\r\nContent-Length: 3\r\nAccept: */*\r\nTE: trailers\r\n\r\n",
	      req);
	CHECK(build_request_head(req, {true, "10.0.0.1"}) ==
	      "GET /x HTTP/1.1\r\nHost: a:81\r\nContent-Length: 3\r\nAccept: */*\r\nVia: 1.1 proxy-server\r\nX-Forwarded-For: 10.0.0.1\r\n\r\n");

	parse("GET http://a/ HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Key: k\r\n\r\n", req);
	CHECK(req.websocket);
	CHECK(build_request_head(req, {false, ""}) ==
	      "GET / HTTP/1.1\r\nHost: a\r\nSec-WebSocket-Key: k\r\nConnection: upgrade\r\nUpgrade: websocket\r\n\r\n");
	parse("GET http://a/ HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n\r\n", req);
	CHECK(!req.websocket);
}

static void test_responses() {
	Response res;
	auto kind = [&](const std::string& head, const char* method) {
		g_head = head;
		CHECK(parse_response(g_head, method, res));
		return res.body.kind();
	};
	CHECK(kind("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n", "GET") == Body::Kind::Length);
	CHECK(res.keep_alive && res.reason == "OK");
	CHECK(kind("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n", "HEAD") == Body::Kind::None);
	CHECK(kind("HTTP/1.1 304 Not Modified\r\nContent-Length: 5\r\n\r\n", "GET") == Body::Kind::None);
	CHECK(kind("HTTP/1.1 204\r\n\r\n", "GET") == Body::Kind::None);
	CHECK(kind("HTTP/1.1 200 OK\r\n\r\n", "GET") == Body::Kind::UntilClose);
	CHECK(!res.keep_alive);
	CHECK(kind("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", "GET") == Body::Kind::UntilClose);

	// With both, the encoding counts and the length must not be passed on.
	CHECK(kind("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n", "GET") == Body::Kind::Chunked);
	CHECK(build_response_head(res, {false, ""}, true, false) == "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
	CHECK(build_response_head(res, {false, ""}, false, true) == "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");

	for (const char* bad : {"HTTP/2 200 OK\r\n\r\n", "HTTP/1.1 20 OK\r\n\r\n", "HTTP/1.1 2000 OK\r\n\r\n", "SSH-2.0-OpenSSH\r\n\r\n",
	                        "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n"})
		CHECK(!parse_response(bad, "GET", res));
}

static void test_bodies() {
	const std::string chunked = "5;ext=1\r\nhello\r\nA\r\n0123456789\r\n0\r\nTrailer: x\r\n\r\n";
	// However the bytes are split up, the result has to be the same.
	for (size_t step = 1; step <= chunked.size(); step++) {
		Body body(Body::Kind::Chunked);
		std::string payload;
		std::string input = chunked + "NEXT";
		size_t used = 0;
		for (size_t i = 0; i < input.size() && !body.done(); i += step)
			used += body.consume(input.data() + i, std::min(step, input.size() - i), &payload);
		CHECK(body.done() && used == chunked.size() && payload == "hello0123456789");
	}
	for (std::string bad : {"x\r\n", "\r\n", "5\nhello", "5\r\nhelloX", "-5\r\n", "5;a\nb\r\n", "FFFFFFFFFFFFFFFFF\r\n", "0\r\n\n", "0 1\r\n", "5\t0\r\n", " 5\r\n"}) {
		Body body(Body::Kind::Chunked);
		body.consume(bad.data(), bad.size());
		CHECK(body.failed());
	}
	Body padded(Body::Kind::Chunked);
	const std::string blanks = "1  \r\nx\r\n0 ;a=b\r\n\r\n";
	CHECK(padded.consume(blanks.data(), blanks.size()) == blanks.size() && padded.done());

	Body body(Body::Kind::Length, 5);
	CHECK(body.consume("abc", 3) == 3 && !body.done());
	CHECK(body.consume("defg", 4) == 2 && body.done());
	CHECK(Body().done() && Body(Body::Kind::Length, 0).done());
}

static Ip ip(const std::string& text) {
	Ip out;
	CHECK(Ip::parse(text, out));
	return out;
}

static bool in_range(const std::string& range, const std::string& address) {
	Cidr cidr;
	CHECK(Cidr::parse(range, cidr));
	return cidr.contains(ip(address));
}

static void test_addresses() {
	CHECK(in_range("10.0.0.0/8", "10.255.0.1") && !in_range("10.0.0.0/8", "11.0.0.1"));
	CHECK(in_range("192.168.1.128/25", "192.168.1.200") && !in_range("192.168.1.128/25", "192.168.1.100"));
	CHECK(in_range("10.1.2.3", "10.1.2.3") && !in_range("10.1.2.3", "10.1.2.4"));
	CHECK(in_range("0.0.0.0/0", "8.8.8.8") && !in_range("0.0.0.0/0", "::1") && !in_range("::/0", "8.8.8.8"));
	CHECK(in_range("fd00::/8", "fd12::1") && !in_range("fd00::/8", "fe80::1"));
	CHECK(in_range("127.0.0.0/8", "::ffff:127.0.0.1"));
	Cidr cidr;
	for (const char* bad : {"", "10.0.0.0/33", "10.0.0.0/", "10.0.0.0/-1", "10.0.0/8", "::/129", "host/8"})
		CHECK(!Cidr::parse(bad, cidr));

	for (const char* local : {"127.0.0.1", "127.9.9.9", "::1", "0.0.0.0", "::", "169.254.169.254", "fe80::1", "::ffff:127.0.0.1"})
		CHECK(is_host_local(ip(local)));
	for (const char* other : {"10.0.0.1", "8.8.8.8", "fd00::1", "2001:db8::1"})
		CHECK(!is_host_local(ip(other)));
}

static void test_credentials() {
	Credentials users;
	users.add("alice", "s3cret:with:colons");
	std::string user;
	CHECK(users.check("Basic YWxpY2U6czNjcmV0OndpdGg6Y29sb25z", user) && user == "alice");
	CHECK(users.check("basic   YWxpY2U6czNjcmV0OndpdGg6Y29sb25z", user));
	CHECK(!users.check("", user));
	CHECK(!users.check("Basic", user));
	CHECK(!users.check("Basic !!!!", user));
	CHECK(!users.check("Bearer YWxpY2U6czNjcmV0OndpdGg6Y29sb25z", user));
	CHECK(!users.check("Basic YWxpY2U6", user));     // alice, empty password
	CHECK(!users.check("Basic YWxpY2U6czM=", user)); // alice, start of the password
	CHECK(!users.check("Basic Ym9iOi0=", user));     // unknown user
}

static ConfigResult load(std::vector<const char*> args, Config& config, std::string& error) {
	args.insert(args.begin(), "proxy-server");
	return load_config(static_cast<int>(args.size()), args.data(), config, error);
}

static void test_config() {
	std::string error;
	{
		Config c;
		CHECK(load({}, c, error) == ConfigResult::Ok);
		CHECK(c.connect_ports == (std::set<uint16_t>{443, 563}));
		CHECK(c.client_allowed(ip("127.0.0.1")) && c.client_allowed(ip("::1")) && !c.client_allowed(ip("10.0.0.1")));
		CHECK(c.dest_denied(ip("127.0.0.1"), false) && !c.dest_denied(ip("127.0.0.1"), true));
	}
	{
		const std::string file = (std::filesystem::temp_directory_path() / "proxy-server-unit-test.conf").string();
		const char* path = file.c_str();
		std::ofstream(path) << "# comment\n\nport 9000\n  allow\t10.0.0.0/8  \ndeny 10.6.6.6\nconnect-port any\nvia off\n";
		Config c;
		CHECK(load({"--port=9001", "-c", path, "--allow", "192.168.0.0/16", "--deny-host", ".Example.com."}, c, error) == ConfigResult::Ok);
		CHECK(c.port == 9001 && !c.via && c.connect_ports.empty() && c.allow.size() == 2);
		CHECK(c.client_allowed(ip("10.1.1.1")) && !c.client_allowed(ip("10.6.6.6")) && !c.client_allowed(ip("127.0.0.1")));
		CHECK(c.host_denied("example.com") && c.host_denied("a.EXAMPLE.com.") && !c.host_denied("notexample.com"));

		std::ofstream(path) << "port 9000\nbogus 1\n";
		CHECK(load({"-c", path}, c, error) == ConfigResult::Error && error.find(":2: unknown option: bogus") != std::string::npos);
		std::remove(path);
	}
	for (std::vector<const char*> bad : std::vector<std::vector<const char*>>{
	         {"--port", "0"}, {"--port", "70000"}, {"--port"}, {"--threads", "-1"}, {"--via", "yes"}, {"--allow", "x"}, {"--nope", "1"}, {"stray"}, {"-c", "/nonexistent"}}) {
		Config c;
		CHECK(load(bad, c, error) == ConfigResult::Error);
	}
}

int main() {
	test_buffer();
	test_scan_head();
	test_request_targets();
	test_request_syntax();
	test_keep_alive();
	test_request_forwarding();
	test_responses();
	test_bodies();
	test_addresses();
	test_credentials();
	test_config();
	std::cout << g_checks << " unit checks, " << g_failures << " failed\n";
	return g_failures == 0 ? 0 : 1;
}
