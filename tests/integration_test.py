"""End-to-end tests: real sockets, a real proxy process and small origin servers.

Run with `make test`, or point PROXY at another binary.
"""

import base64
import contextlib
import hashlib
import os
import re
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest

PROXY = os.path.abspath(os.environ.get("PROXY", "./proxy-server"))
TIMEOUT = 10


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def has_ipv6():
    try:
        with socket.socket(socket.AF_INET6) as s:
            s.bind(("::1", 0))
        return True
    except OSError:
        return False


class Reader:
    """Reads HTTP messages from a socket without losing bytes between them."""

    def __init__(self, sock):
        self.sock = sock
        self.data = b""

    def fill(self):
        chunk = self.sock.recv(65536)
        self.data += chunk
        return bool(chunk)

    def until(self, mark):
        while mark not in self.data:
            if not self.fill():
                raise EOFError("closed while waiting for %r, got %r" % (mark, self.data[:200]))
        part, self.data = self.data.split(mark, 1)
        return part + mark

    def exactly(self, n):
        while len(self.data) < n:
            if not self.fill():
                raise EOFError("closed %d bytes early" % (n - len(self.data)))
        part, self.data = self.data[:n], self.data[n:]
        return part

    def rest(self):
        while self.fill():
            pass
        part, self.data = self.data, b""
        return part

    def head(self):
        lines = self.until(b"\r\n\r\n").decode("latin-1").split("\r\n")
        headers = {}
        for line in lines[1:]:
            if line:
                name, value = line.split(":", 1)
                headers.setdefault(name.lower(), []).append(value.strip())
        return lines[0], {k: ", ".join(v) for k, v in headers.items()}

    def chunked(self):
        body = b""
        while True:
            size = int(self.until(b"\r\n").split(b";")[0], 16)
            if size == 0:
                while self.until(b"\r\n") != b"\r\n":
                    pass  # trailers
                return body
            body += self.exactly(size)
            self.exactly(2)

    def body(self, headers):
        if headers.get("transfer-encoding") == "chunked":
            return self.chunked()
        if "content-length" in headers:
            return self.exactly(int(headers["content-length"]))
        return self.rest()

    def response(self, method="GET"):
        line, headers = self.head()
        status = int(line.split()[1])
        if method == "HEAD" or status in (204, 304) or status < 200:
            return status, headers, b""
        return status, headers, self.body(headers)


class Origin:
    """Runs handler(sock, reader) in a thread for every connection."""

    def __init__(self, handler, host="127.0.0.1"):
        family = socket.AF_INET6 if ":" in host else socket.AF_INET
        self.sock = socket.socket(family)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((host, 0))
        self.sock.listen(512)
        self.port = self.sock.getsockname()[1]
        self.address = "%s:%d" % ("[%s]" % host if ":" in host else host, self.port)
        self.url = "http://%s" % self.address
        self.handler = handler
        self.connections = 0
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            try:
                sock, _ = self.sock.accept()
            except OSError:
                return
            self.connections += 1
            threading.Thread(target=self.handle, args=(sock,), daemon=True).start()

    def handle(self, sock):
        with sock:
            sock.settimeout(TIMEOUT)
            with contextlib.suppress(OSError, EOFError):
                self.handler(sock, Reader(sock))

    def close(self):
        # A blocked accept() can keep a listening socket alive, so wake it first.
        with contextlib.suppress(OSError):
            self.sock.shutdown(socket.SHUT_RDWR)
        self.sock.close()


def reply(sock, body, status="200 OK", extra=""):
    sock.sendall(("HTTP/1.1 %s\r\nContent-Length: %d\r\n%s\r\n" % (status, len(body), extra)).encode() + body)


def echo_requests(sock, reader):
    """Answers every request on the connection with a description of what arrived."""
    while True:
        line, headers = reader.head()
        body = reader.body(headers) if {"content-length", "transfer-encoding"} & set(headers) else b""
        text = line + "\n" + "".join("%s: %s\n" % item for item in sorted(headers.items()))
        text += "body-sha256: %s\n" % hashlib.sha256(body).hexdigest()
        reply(sock, text.encode())


def echo_bytes(sock, reader):
    while True:
        data = sock.recv(65536)
        if not data:
            return
        sock.sendall(data)


class ProxyProcess:
    def __init__(self, *args, config=None):
        self.dir = tempfile.TemporaryDirectory()
        self.port = free_port()
        self.log = os.path.join(self.dir.name, "log")
        command = [PROXY, "--listen", "127.0.0.1:%d" % self.port, "--threads", "2", "--connect-port", "any", "--log-file", self.log]
        if config is not None:
            path = os.path.join(self.dir.name, "proxy.conf")
            with open(path, "w") as f:
                f.write(config)
            command += ["-c", path]
        self.stderr = open(os.path.join(self.dir.name, "stderr"), "w+")
        self.process = subprocess.Popen(command + list(args), stderr=self.stderr)
        deadline = time.time() + TIMEOUT
        while "started with" not in self.read_log():
            if self.process.poll() is not None or time.time() > deadline:
                raise RuntimeError("proxy did not start: " + self.read_stderr() + self.read_log())
            time.sleep(0.02)

    def read_log(self):
        with contextlib.suppress(FileNotFoundError), open(self.log) as f:
            return f.read()
        return ""

    def wait_log(self, pattern):
        """Log lines are written just after the response they describe."""
        deadline = time.time() + TIMEOUT
        while not re.search(pattern, self.read_log()):
            if time.time() > deadline:
                raise AssertionError("no %r in log:\n%s" % (pattern, self.read_log()))
            time.sleep(0.02)
        return self.read_log()

    def read_stderr(self):
        self.stderr.seek(0)
        return self.stderr.read()

    def connect(self):
        sock = socket.create_connection(("127.0.0.1", self.port), timeout=TIMEOUT)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return sock

    def rss_kb(self):
        return int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(self.process.pid)]))

    def stop(self):
        """Returns the exit code. Sanitizers report problems on stderr."""
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(TIMEOUT)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        errors = self.read_stderr()
        self.stderr.close()
        self.dir.cleanup()
        return self.process.returncode, errors


class ProxyTest(unittest.TestCase):
    def proxy(self, *args, **kwargs):
        proxy = ProxyProcess(*args, **kwargs)

        def check():
            code, errors = proxy.stop()
            self.assertEqual((code, errors), (0, ""), "the proxy did not exit cleanly")

        self.addCleanup(check)
        return proxy

    def origin(self, handler=echo_requests, **kwargs):
        origin = Origin(handler, **kwargs)
        self.addCleanup(origin.close)
        return origin

    def connect(self, proxy):
        sock = proxy.connect()
        self.addCleanup(sock.close)
        return sock, Reader(sock)

    def request(self, proxy, data, method="GET"):
        sock, reader = self.connect(proxy)
        sock.sendall(data)
        return reader.response(method)

    def get(self, proxy, url, extra=""):
        return self.request(proxy, ("GET %s HTTP/1.1\r\nHost: ignored\r\n%s\r\n" % (url, extra)).encode())

    def tunnel(self, proxy, address):
        sock, reader = self.connect(proxy)
        sock.sendall(("CONNECT %s HTTP/1.1\r\n\r\n" % address).encode())
        self.assertEqual(reader.head()[0], "HTTP/1.1 200 Connection Established")
        return sock, reader


class HttpTests(ProxyTest):
    def test_get(self):
        origin = self.origin()
        proxy = self.proxy()
        status, headers, body = self.get(proxy, origin.url + "/a?b=c")
        self.assertEqual(status, 200)
        self.assertIn(b"GET /a?b=c HTTP/1.1\nhost: %s\nvia: 1.1 proxy-server\n" % origin.address.encode(), body)
        self.assertEqual(headers["via"], "1.1 proxy-server")
        proxy.wait_log(r'127\.0\.0\.1 - - \[[^]]+\] "GET http://\S+/a\?b=c HTTP/1\.1" 200 %d \d+ms\n' % len(body))

    def test_relative_url_uses_host_header(self):
        origin = self.origin()
        status, _, body = self.request(self.proxy(), b"GET /x HTTP/1.1\r\nHost: %s\r\n\r\n" % origin.address.encode())
        self.assertEqual(status, 200)
        self.assertIn(b"GET /x ", body)

    def test_large_bodies_both_ways(self):
        data = os.urandom(1 << 20) * 20

        def handler(sock, reader):
            _, headers = reader.head()
            self.assertEqual(reader.body(headers), data)
            reply(sock, data)

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"POST %s/ HTTP/1.1\r\nContent-Length: %d\r\n\r\n" % (origin.url.encode(), len(data)) + data)
        self.assertEqual(hashlib.sha256(reader.response()[2]).digest(), hashlib.sha256(data).digest())

    def test_chunked_request_and_response(self):
        def handler(sock, reader):
            _, headers = reader.head()
            body = reader.body(headers)
            sock.sendall(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n")
            for byte in body:
                sock.sendall(b"1\r\n%c\r\n" % byte)
            sock.sendall(b"0\r\nX-Trailer: 1\r\n\r\n")

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        for _ in range(2):  # the client connection must stay usable
            sock.sendall(b"POST %s/ HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n" % origin.url.encode())
            time.sleep(0.05)
            sock.sendall(b"6;x=y\r\n world\r\n0\r\n\r\n")
            line, headers = reader.head()
            self.assertEqual(headers["transfer-encoding"], "chunked")
            body = b""
            while True:
                size = int(reader.until(b"\r\n"), 16)
                if size == 0:
                    self.assertEqual(reader.until(b"\r\n\r\n"), b"X-Trailer: 1\r\n\r\n")
                    break
                body += reader.exactly(size)
                reader.exactly(2)
            self.assertEqual(body, b"hello world")

    def test_http10_client_gets_plain_body(self):
        def handler(sock, reader):
            reader.head()
            sock.sendall(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n")

        origin = self.origin(handler)
        status, headers, body = self.request(self.proxy(), b"GET %s/ HTTP/1.0\r\nConnection: keep-alive\r\n\r\n" % origin.url.encode())
        self.assertEqual((status, body), (200, b"hello"))
        self.assertNotIn("transfer-encoding", headers)
        self.assertEqual(headers["connection"], "close")

    def test_head_and_no_content(self):
        def handler(sock, reader):
            while True:
                line, _ = reader.head()
                sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 99\r\n\r\n" if line.startswith("HEAD") else b"HTTP/1.1 204 No Content\r\n\r\n")

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        for method, status in (("HEAD", 200), ("GET", 204), ("HEAD", 200)):
            sock.sendall(("%s %s/ HTTP/1.1\r\n\r\n" % (method, origin.url)).encode())
            self.assertEqual(reader.response(method)[0], status)

    def test_expect_continue(self):
        def handler(sock, reader):
            _, headers = reader.head()
            self.assertEqual(headers["expect"], "100-continue")
            sock.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
            reply(sock, reader.body(headers))

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"PUT %s/ HTTP/1.1\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n" % origin.url.encode())
        self.assertEqual(reader.response()[0], 100)
        sock.sendall(b"hello")
        self.assertEqual(reader.response()[2], b"hello")

    def test_websocket_upgrade(self):
        def handler(sock, reader):
            _, headers = reader.head()
            self.assertEqual((headers["upgrade"], headers["connection"]), ("websocket", "upgrade"))
            sock.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\nfirst")
            sock.sendall(reader.exactly(5))

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"GET %s/ HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n" % origin.url.encode())
        self.assertEqual(reader.head()[0], "HTTP/1.1 101 Switching Protocols")
        self.assertEqual(reader.exactly(5), b"first")
        sock.sendall(b"frame")
        self.assertEqual(reader.exactly(5), b"frame")

    def test_early_response_to_large_upload(self):
        def handler(sock, reader):
            reader.head()
            reply(sock, b"too big", "413 Payload Too Large", "Connection: close\r\n")

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"POST %s/ HTTP/1.1\r\nContent-Length: 100000000\r\n\r\n" % origin.url.encode())
        with contextlib.suppress(OSError):
            for _ in range(20):
                sock.sendall(bytes(65536))
                time.sleep(0.01)
        self.assertEqual(reader.response()[0], 413)


class ReportedBugTests(ProxyTest):
    """One test for each bug found in the first version."""

    def test_response_followed_by_immediate_close_is_complete(self):
        data = os.urandom(300000)

        def handler(sock, reader):
            reader.head()
            sock.sendall(b"HTTP/1.1 200 OK\r\n\r\n" + data)

        origin = self.origin(handler)
        proxy = self.proxy()
        for _ in range(20):
            self.assertEqual(self.get(proxy, origin.url + "/")[2], data)

    def test_request_arriving_byte_by_byte(self):
        origin = self.origin()
        sock, reader = self.connect(self.proxy())
        for byte in b"GET %s/slow HTTP/1.1\r\nX-Test: 1\r\n\r\n" % origin.url.encode():
            sock.sendall(bytes([byte]))
            time.sleep(0.001)
        status, _, body = reader.response()
        self.assertEqual(status, 200)
        self.assertIn(b"x-test: 1", body)

    def test_request_head_larger_than_one_read(self):
        origin = self.origin()
        proxy = self.proxy()
        status, _, body = self.get(proxy, origin.url + "/", "X-Big: %s\r\n" % ("a" * 50000))
        self.assertEqual(status, 200)
        self.assertIn(b"a" * 50000, body)
        self.assertEqual(self.get(proxy, origin.url + "/", "X-Big: %s\r\n" % ("a" * 70000))[0], 431)

    def test_one_connection_reaches_several_hosts(self):
        origins = [self.origin(), self.origin()]
        sock, reader = self.connect(self.proxy())
        for i in range(6):
            origin = origins[i % 2]
            sock.sendall(b"GET %s/%d HTTP/1.1\r\n\r\n" % (origin.url.encode(), i))
            self.assertIn(b"GET /%d HTTP/1.1\nhost: %s\n" % (i, origin.address.encode()), reader.response()[2])
        self.assertEqual([o.connections for o in origins], [1, 1], "server connections should be reused")

    def test_disconnects_do_not_stop_the_proxy(self):
        def handler(sock, reader):
            reader.head()
            with contextlib.suppress(OSError):
                sock.sendall(b"HTTP/1.1 200 OK\r\n\r\n")
                for _ in range(100):
                    sock.sendall(bytes(65536))

        origin = self.origin(handler)
        proxy = self.proxy()
        for i in range(100):
            sock = proxy.connect()
            sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
            if i % 2:
                sock.recv(1000)
            if i % 3 == 0:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            sock.close()
        echo = self.origin()
        self.assertEqual(self.get(proxy, echo.url + "/")[0], 200)

    def test_both_sides_closing_at_once(self):
        def handler(sock, reader):
            sock.recv(1)

        origin = self.origin(handler)
        proxy = self.proxy()
        for _ in range(10):
            socks = [self.tunnel(proxy, origin.address)[0] for _ in range(20)]
            for sock in socks:
                sock.sendall(b"x")
                sock.close()
        self.assertEqual(self.get(proxy, self.origin().url + "/")[0], 200)

    def test_port_option(self):
        port = free_port()
        process = subprocess.Popen([PROXY, "-p", str(port), "--threads", "1"], stderr=subprocess.PIPE)
        try:
            for line in process.stderr:
                if b"started with 1 thread" in line:
                    break
            families = ["127.0.0.1"] + (["::1"] if has_ipv6() else [])
            for host in families:
                socket.create_connection((host, port), TIMEOUT).close()
        finally:
            process.terminate()
            process.stderr.close()
            self.assertEqual(process.wait(TIMEOUT), 0)


class ConnectionTests(ProxyTest):
    def test_pipelining(self):
        origin = self.origin()
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"".join(b"GET %s/%d HTTP/1.1\r\n\r\n" % (origin.url.encode(), i) for i in range(50)))
        for i in range(50):
            self.assertIn(b"GET /%d " % i, reader.response()[2])

    def test_client_that_stops_sending_still_gets_its_response(self):
        def handler(sock, reader):
            reader.head()
            time.sleep(0.3)
            reply(sock, b"late")

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
        sock.shutdown(socket.SHUT_WR)
        self.assertEqual(reader.response()[2], b"late")

    def test_reused_connection_closed_by_server(self):
        def handler(sock, reader):
            reader.head()
            reply(sock, b"one")
            reader.head()  # takes a second request, then closes without an answer

        origin = self.origin(handler)
        proxy = self.proxy("--threads", "1")
        for _ in range(4):
            self.assertEqual(self.get(proxy, origin.url + "/")[::2], (200, b"one"))

    def test_post_is_never_sent_twice(self):
        seen = []

        def handler(sock, reader):
            while True:
                line, headers = reader.head()
                seen.append(line.split()[0])
                if line.startswith("POST"):
                    return
                reply(sock, b"ok")

        origin = self.origin(handler)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
        self.assertEqual(reader.response()[0], 200)
        sock.sendall(b"POST %s/ HTTP/1.1\r\nContent-Length: 0\r\n\r\n" % origin.url.encode())
        self.assertEqual(reader.response()[0], 502)
        self.assertEqual(seen, ["GET", "POST"])

    def test_cut_off_response_is_an_error_for_the_client(self):
        def handler(sock, reader):
            reader.head()
            sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort")

        origin = self.origin(handler)
        with self.assertRaises((ConnectionResetError, EOFError)):
            self.get(self.proxy(), origin.url + "/")

    def test_slow_reader_does_not_fill_memory(self):
        def handler(sock, reader):
            reader.head()
            sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n" % (200 << 20))
            for _ in range(200):
                sock.sendall(bytes(1 << 20))

        origin = self.origin(handler)
        proxy = self.proxy()
        before = proxy.rss_kb()
        sock, reader = self.connect(proxy)
        sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
        reader.head()
        time.sleep(1)
        self.assertLess(proxy.rss_kb() - before, 20000)
        total = len(reader.data)
        while total < 200 << 20:
            total += len(sock.recv(1 << 20))

    def test_many_clients(self):
        origin = self.origin()
        proxy = self.proxy()
        clients = [self.connect(proxy) for _ in range(300)]
        for _ in range(3):
            # In groups, because macOS lets only 128 connections wait for the origin.
            for group in (clients[i : i + 100] for i in range(0, 300, 100)):
                for i, (sock, _) in enumerate(group):
                    sock.sendall(b"GET %s/%d HTTP/1.1\r\n\r\n" % (origin.url.encode(), i))
                for i, (_, reader) in enumerate(group):
                    self.assertIn(b"GET /%d " % i, reader.response()[2])

    def test_max_connections_makes_clients_wait(self):
        origin = self.origin()
        proxy = self.proxy("--max-connections", "2")
        held = [self.connect(proxy)[0] for _ in range(2)]
        time.sleep(0.2)
        sock, reader = self.connect(proxy)
        sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
        sock.settimeout(0.5)
        with self.assertRaises(socket.timeout):
            sock.recv(1)
        held[0].close()
        sock.settimeout(TIMEOUT)
        self.assertEqual(reader.response()[0], 200)
        proxy.wait_log("max-connections reached")


class TunnelTests(ProxyTest):
    def test_large_transfer(self):
        origin = self.origin(echo_bytes)
        sock, reader = self.tunnel(self.proxy(), origin.address)
        data = os.urandom(1 << 20) * 20
        sender = threading.Thread(target=lambda: (sock.sendall(data), sock.shutdown(socket.SHUT_WR)))
        sender.start()
        self.assertEqual(hashlib.sha256(reader.rest()).digest(), hashlib.sha256(data).digest())
        sender.join()

    def test_data_sent_with_connect(self):
        origin = self.origin(echo_bytes)
        sock, reader = self.connect(self.proxy())
        sock.sendall(b"CONNECT %s HTTP/1.1\r\n\r\nearly" % origin.address.encode())
        reader.head()
        self.assertEqual(reader.exactly(5), b"early")

    def test_one_direction_can_end_first(self):
        def handler(sock, reader):
            request = reader.rest()
            time.sleep(0.2)
            sock.sendall(b"got " + request)

        origin = self.origin(handler)
        sock, reader = self.tunnel(self.proxy(), origin.address)
        sock.sendall(b"everything")
        sock.shutdown(socket.SHUT_WR)
        self.assertEqual(reader.rest(), b"got everything")

    @unittest.skipUnless(has_ipv6(), "no IPv6")
    def test_ipv6(self):
        origin = self.origin(echo_bytes, host="::1")
        sock, reader = self.tunnel(self.proxy(), origin.address)
        sock.sendall(b"six")
        self.assertEqual(reader.exactly(3), b"six")
        web = self.origin(host="::1")
        self.assertEqual(self.get(self.proxy(), web.url + "/")[0], 200)


class RefusalTests(ProxyTest):
    def status(self, proxy, data):
        return self.request(proxy, data)[0]

    def test_malformed_and_ambiguous_requests(self):
        origin = self.origin()
        proxy = self.proxy()
        url = origin.url.encode()
        self.assertEqual(self.status(proxy, b"nonsense\r\n\r\n"), 400)
        self.assertEqual(self.status(proxy, b"GET %s/ HTTP/1.1\n\n" % url), 400)
        self.assertEqual(self.status(proxy, b"GET https://example.com/ HTTP/1.1\r\n\r\n"), 400)
        self.assertEqual(self.status(proxy, b"POST %s/ HTTP/1.1\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n" % url), 400)
        self.assertEqual(self.status(proxy, b"POST %s/ HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nxyz\r\n" % url), 400)
        self.assertEqual(self.status(proxy, b"PRI * HTTP/2.0\r\n\r\n"), 505)

    def test_authentication(self):
        origin = self.origin()
        with tempfile.NamedTemporaryFile("w", suffix=".users") as users:
            users.write("# users\nalice:s3cret\n")
            users.flush()
            proxy = self.proxy(config="auth-file %s\n" % users.name)
        status, headers, _ = self.get(proxy, origin.url + "/")
        self.assertEqual((status, headers["proxy-authenticate"]), (407, 'Basic realm="proxy-server"'))
        self.assertEqual(self.request(proxy, b"CONNECT %s HTTP/1.1\r\n\r\n" % origin.address.encode())[0], 407)

        def login(text):
            return "Proxy-Authorization: Basic %s\r\n" % base64.b64encode(text.encode()).decode()

        self.assertEqual(self.get(proxy, origin.url + "/", login("alice:wrong"))[0], 407)
        status, _, body = self.get(proxy, origin.url + "/", login("alice:s3cret"))
        self.assertEqual(status, 200)
        self.assertNotIn(b"authorization", body, "the login must not reach the destination")
        self.assertNotIn("s3cret", proxy.wait_log(r"127\.0\.0\.1 - alice \["))

    def test_client_rules(self):
        origin = self.origin()
        self.assertEqual(self.get(self.proxy("--deny", "127.0.0.0/8"), origin.url + "/")[0], 403)
        self.assertEqual(self.get(self.proxy("--allow", "10.0.0.0/8"), origin.url + "/")[0], 403)
        self.assertEqual(self.get(self.proxy("--allow", "127.0.0.1"), origin.url + "/")[0], 200)

    def test_destination_rules(self):
        origin = self.origin()
        port = origin.port
        proxy = self.proxy("--deny-dest", "127.0.0.0/8", "--deny-host", "example.com")
        # Different spellings of the same address must not get around the rule.
        for host in ("127.0.0.1", "localhost", "127.1", "2130706433", "0x7f000001", "[::ffff:127.0.0.1]"):
            status = self.get(proxy, "http://%s:%d/" % (host, port))[0]
            self.assertIn(status, (403, 502), host)
        self.assertEqual(origin.connections, 0)
        self.assertEqual(self.get(proxy, "http://www.EXAMPLE.com/")[0], 403)

    def test_connect_ports(self):
        origin = self.origin(echo_bytes)
        port = free_port()
        process = subprocess.Popen([PROXY, "--listen", "127.0.0.1:%d" % port, "--threads", "1"], stderr=subprocess.PIPE)
        try:
            for line in process.stderr:
                if b"started" in line:
                    break
            with socket.create_connection(("127.0.0.1", port), TIMEOUT) as sock:
                sock.sendall(b"CONNECT %s HTTP/1.1\r\n\r\n" % origin.address.encode())
                self.assertEqual(Reader(sock).response()[0], 403)
        finally:
            process.terminate()
            process.stderr.close()
            process.wait(TIMEOUT)

    def test_request_to_the_proxy_itself(self):
        proxy = self.proxy()
        address = b"127.0.0.1:%d" % proxy.port
        self.assertEqual(self.status(proxy, b"GET / HTTP/1.1\r\nHost: %s\r\n\r\n" % address), 508)
        self.assertEqual(self.status(proxy, b"CONNECT %s HTTP/1.1\r\n\r\n" % address), 508)

    def test_unreachable_destinations(self):
        proxy = self.proxy()
        self.assertEqual(self.get(proxy, "http://127.0.0.1:%d/" % free_port())[0], 502)
        status, _, body = self.get(proxy, "http://does-not-exist.invalid/")
        self.assertEqual(status, 502)
        self.assertIn(b"DNS lookup failed", body)

    def test_log_entries_cannot_be_forged(self):
        proxy = self.proxy()
        self.request(proxy, b'GET /"\x1b[31m HTTP/1.1\r\nHost: a\r\n\r\n')
        proxy.wait_log(re.escape(r'"GET /\x22\x1b[31m HTTP/1.1" 400'))


class TimeoutTests(ProxyTest):
    def test_slow_request_head(self):
        proxy = self.proxy("--header-timeout", "1")
        sock, reader = self.connect(proxy)
        start = time.time()
        with contextlib.suppress(OSError):
            for byte in b"GET http://a/ HTTP/1.1\r\n" * 2:
                sock.sendall(bytes([byte]))
                time.sleep(0.05)
        self.assertEqual(reader.response()[0], 408)
        self.assertLess(time.time() - start, 5)

    def test_silent_clients_are_dropped(self):
        origin = self.origin()
        proxy = self.proxy("--header-timeout", "1", "--keepalive-timeout", "1")
        sock, _ = self.connect(proxy)
        self.assertEqual(sock.recv(1), b"")
        sock, reader = self.connect(proxy)
        sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
        self.assertEqual(reader.response()[0], 200)
        self.assertEqual(sock.recv(1), b"")

    def test_silent_server(self):
        origin = self.origin(lambda sock, reader: time.sleep(5))
        proxy = self.proxy("--idle-timeout", "1")
        self.assertEqual(self.get(proxy, origin.url + "/")[0], 504)
        sock, _ = self.tunnel(proxy, origin.address)
        self.assertEqual(sock.recv(1), b"")

    def test_stalled_response_is_not_mistaken_for_a_whole_one(self):
        def handler(sock, reader):
            reader.head()
            sock.sendall(b"HTTP/1.1 200 OK\r\n\r\npart")
            time.sleep(5)

        origin = self.origin(handler)
        with self.assertRaises(ConnectionResetError):
            self.get(self.proxy("--idle-timeout", "1"), origin.url + "/")


class ProcessTests(ProxyTest):
    def test_stop_lets_requests_finish(self):
        def handler(sock, reader):
            reader.head()
            time.sleep(0.7)
            reply(sock, b"finished")

        origin = self.origin(handler)
        proxy = self.proxy()
        idle, _ = self.connect(proxy)
        sock, reader = self.connect(proxy)
        sock.sendall(b"GET %s/ HTTP/1.1\r\n\r\n" % origin.url.encode())
        time.sleep(0.2)
        proxy.process.send_signal(signal.SIGTERM)
        time.sleep(0.2)
        with self.assertRaises(OSError):
            proxy.connect()
        status, headers, body = reader.response()
        self.assertEqual((status, body, headers["connection"]), (200, b"finished", "close"))
        self.assertEqual(proxy.process.wait(2), 0)

    def test_stop_has_a_time_limit(self):
        origin = self.origin(echo_bytes)
        proxy = self.proxy("--shutdown-timeout", "1")
        self.tunnel(proxy, origin.address)
        proxy.process.send_signal(signal.SIGTERM)
        self.assertEqual(proxy.process.wait(4), 0)

    def test_log_rotation(self):
        origin = self.origin()
        proxy = self.proxy()
        self.get(proxy, origin.url + "/before")
        os.rename(proxy.log, proxy.log + ".1")
        proxy.process.send_signal(signal.SIGHUP)
        deadline = time.time() + TIMEOUT
        while not os.path.exists(proxy.log) and time.time() < deadline:
            time.sleep(0.02)
        self.get(proxy, origin.url + "/after")
        self.assertRegex(proxy.wait_log("/after"), r"^[^\n]*/after[^\n]*\n$")

    def test_second_copy_cannot_take_the_port(self):
        proxy = self.proxy()
        second = subprocess.run([PROXY, "--listen", "127.0.0.1:%d" % proxy.port], stderr=subprocess.PIPE, timeout=TIMEOUT)
        self.assertEqual(second.returncode, 1)
        self.assertIn(b"cannot listen on", second.stderr)

    def test_bad_options(self):
        for args in (["--port", "x"], ["--unknown", "1"], ["-c", "/nonexistent"], ["--auth-file", "/nonexistent"]):
            result = subprocess.run([PROXY] + args, stderr=subprocess.PIPE, timeout=TIMEOUT)
            self.assertEqual(result.returncode, 2, args)
            self.assertTrue(re.search(b"proxy-server: ", result.stderr))


if __name__ == "__main__":
    unittest.main(verbosity=int(os.environ.get("VERBOSE", "1")))
