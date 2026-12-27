# C++ Proxy Server

A fast, self-hosted HTTP and HTTPS forward proxy written in C++17, with no dependencies.
It runs on Linux (`epoll`) and macOS (`kqueue`).

Anything that can use an HTTP proxy can use it: browsers, `curl`, package managers, and
programs that read `http_proxy` and `https_proxy`.

## Features

- HTTP/1.0 and 1.1, HTTPS and other protocols through `CONNECT`, and WebSocket upgrades
- One event loop per CPU, with server connections reused for `GET`, `HEAD` and `OPTIONS`
- IPv4 and IPv6, for clients and for destinations
- DNS lookups that never hold up other clients
- Logins (407 Basic authentication), and rules for clients, destinations and ports
- Timeouts for every stage, a connection limit, and memory use that stays low with slow clients
- A log line for every request, log rotation, and a clean stop that lets requests finish

## Build

You need `make` and a C++17 compiler (GCC or Clang).

```sh
make
make install          # to /usr/local/bin; set PREFIX to change it
```

## Usage

```sh
./proxy-server
curl -x http://localhost:8080 https://example.com
```

**By default only this machine can use the proxy**, so that it is never open to the world by
accident. To let others in, say who, or require a login, or both:

```sh
./proxy-server --allow 192.168.0.0/16
./proxy-server --auth-file users      # lines of user:password
curl -x http://alice:secret@proxy.example:8080 https://example.com
```

Basic authentication does not encrypt the password between the client and the proxy. Use it on
networks you trust, and keep the file private (`chmod 640`).

Run `./proxy-server --help` for all options. They also work in a file, one `name value` per line:
see [proxy-server.conf.example](proxy-server.conf.example) and start it with `--config FILE`.

Two more limits are on by default:

- `CONNECT` only reaches ports 443 and 563. Use `--connect-port` to change that.
- Clients on other machines cannot reach the proxy's own loopback and link-local addresses,
  which is where private services and cloud credentials are. `--local-dest on` allows it.

They can still reach the rest of your network. Use `--deny-dest` to prevent that, as the example
configuration does.

### Docker

```sh
docker build -t proxy-server .
docker run -p 127.0.0.1:8080:8080 proxy-server --allow 172.16.0.0/12
```

Inside a container, clients seem to come from Docker's own network, so `--allow` is needed.

### Signals

| Signal | Effect |
| --- | --- |
| `SIGTERM`, `SIGINT` | Stop taking clients, let requests finish, then exit. A second one exits at once. |
| `SIGHUP` | Reopen the log file, for log rotation. |

### Log

Requests are logged in the Common Log Format, followed by the time taken and any error. The full
URL is included, so treat the log as private. `--log-level warn` turns request logging off.

## Moving from tinyproxy or Squid

Clients need no changes. Configuration files are not compatible, but the common settings have
an equivalent:

| tinyproxy | Squid | This proxy |
| --- | --- | --- |
| `Port`, `Listen` | `http_port` | `port`, `listen` |
| `Allow`, `Deny` | `acl … src`, `http_access` | `allow`, `deny` |
| `BasicAuth` | `auth_param basic` | `auth-file` |
| `ConnectPort` | `acl SSL_ports` | `connect-port` |
| `Filter` | `acl … dstdomain` | `deny-host` (a domain and its subdomains) |
| `MaxClients` | `max_filedescriptors` | `max-connections` |
| `Timeout` | `read_timeout` | `idle-timeout` |
| `XTinyproxy` | `forwarded_for` | `forwarded-for` |

Not supported: caching, SOCKS, sending traffic on to another proxy, decrypting HTTPS, HTTPS
between the client and the proxy, and logins other than Basic.

## Performance

Measured on Linux with 100 clients fetching a 1 KB file, and one 2 GB download through a `CONNECT`
tunnel. Request logging is off for all three, and Squid's cache is off.

| | Requests/s, connections kept open | Requests/s, new connection each time | CPU per request | Tunnel |
| --- | --- | --- | --- | --- |
| This proxy, 2 threads | 88,000 | 57,000 | 8–12 µs | 47 Gbit/s |
| Squid 5.7 | 38,000 | 14,000 | 26–47 µs | 32 Gbit/s |
| tinyproxy 1.11.1 | 14,000 (closes them anyway) | 14,000 | 50–52 µs | 11 Gbit/s |

This was a 2-CPU virtual machine on an Apple M5, with the web server and the load generator on the
same two CPUs. Compare the rows with each other; they are not limits, and they do not show how the
proxy scales to more CPUs. An idle client costs about 3 KB of memory. macOS has not been measured.

To repeat it on Linux, with `nginx`, `squid`, `tinyproxy` and `wrk` installed:

```sh
make && tests/benchmark.sh
```

## Tests

```sh
make test                                                              # needs Python 3
make BUILD=build/asan TARGET=build/asan-proxy SANITIZE=address,undefined test   # memory errors
make BUILD=build/tsan TARGET=build/tsan-proxy SANITIZE=thread test              # data races
```

## To-do

- FreeBSD: the `kqueue` code should work there, but it has not been tested
