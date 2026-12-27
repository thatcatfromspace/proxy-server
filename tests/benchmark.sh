#!/bin/bash
# Compares this proxy with Squid and tinyproxy on one Linux machine.
# Needs nginx, squid, tinyproxy, wrk, curl and python3. Run from the repository root:
#   make && tests/benchmark.sh
#
# The load generator, web server and proxy share the machine's CPUs, so compare the rows
# with each other and do not read them as limits. "cpu/req" is the proxy's own CPU time.
# Extra binaries that listen on 8080 without options can be given as OTHER="name=path ...".
set -u
PROXY=$(realpath "${PROXY:-./proxy-server}")
SECONDS_EACH=${SECONDS_EACH:-6}
CLIENTS=${CLIENTS:-100}
DIR=$(mktemp -d)
ORIGIN=127.0.0.1:8099
chmod 755 "$DIR"
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$DIR"' EXIT

mkdir "$DIR/www"
head -c 1024 /dev/urandom > "$DIR/www/small"
head -c 2G /dev/zero > "$DIR/www/large"
cat > "$DIR/nginx.conf" <<CONF
worker_processes 1; daemon off; pid $DIR/nginx.pid; error_log /dev/null;
worker_rlimit_nofile 65536;
events { worker_connections 16384; }
http { access_log off; sendfile on; keepalive_requests 1000000000;
  server { listen $ORIGIN backlog=4096; root $DIR/www; } }
CONF
cat > "$DIR/squid.conf" <<CONF
http_port 127.0.0.1:8080
http_access allow all
cache deny all
cache_mem 8 MB
access_log none
cache_log /dev/null
pid_filename $DIR/squid.pid
shutdown_lifetime 0 seconds
pinger_enable off
CONF
cat > "$DIR/tinyproxy.conf" <<CONF
Port 8080
Listen 127.0.0.1
MaxClients 2000
Timeout 600
LogFile "/dev/null"
LogLevel Critical
CONF
for mode in keepalive close; do
  header=$([ $mode = close ] && echo '["Connection"] = "close"')
  echo "local r = wrk.format('GET', 'http://$ORIGIN/small', {$header}) request = function() return r end" > "$DIR/$mode.lua"
done

wait_port() {
  for _ in $(seq 100); do (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null && return; sleep 0.05; done
  echo "nothing listens on port $1" >&2; exit 1
}

# CPU time in microseconds used so far by a process and its children.
cpu_us() {
  local total=0 pid
  for pid in $1 $(pgrep -P "$1"); do
    total=$((total + $(awk '{print $14 + $15}' "/proc/$pid/stat" 2>/dev/null || echo 0)))
  done
  echo $((total * 1000000 / $(getconf CLK_TCK)))
}

load() {
  local pid=$1 mode=$2 before after out requests
  before=$(cpu_us "$pid")
  out=$(wrk -t1 -c"$CLIENTS" -d"${SECONDS_EACH}s" --latency -s "$DIR/$mode.lua" http://127.0.0.1:8080)
  after=$(cpu_us "$pid")
  requests=$(awk '/requests in/ {print $1}' <<<"$out")
  awk -v cpu=$((after - before)) -v n="$requests" '
    /99%/ {p99 = $2} /Requests\/sec/ {rate = $2} /Socket errors/ {split($0, e, /[ ,]+/); errors = e[5] + e[7] + e[9] + e[11]} /Non-2xx/ {errors += $NF}
    END {printf "%9.0f %8s %8.1f %7d", rate, p99, cpu / n, errors}' <<<"$out"
}

bench() {
  local name=$1; shift
  "$@" >/dev/null 2>&1 &
  local pid=$! before after speed
  wait_port 8080
  sleep 0.5
  printf "%-22s |%s |%s |" "$name" "$(load $pid keepalive)" "$(load $pid close)"
  before=$(cpu_us $pid)
  speed=$(curl -s -o /dev/null -p -x http://127.0.0.1:8080 -w '%{speed_download}' "http://$ORIGIN/large")
  after=$(cpu_us $pid)
  awk -v s="$speed" -v cpu=$((after - before)) 'BEGIN {printf "%7.1f %8.2f\n", s * 8 / 1e9, cpu / 1e6 / 2.147483648}'
  kill $pid; wait $pid 2>/dev/null
}

nginx -c "$DIR/nginx.conf" -p "$DIR" 2>/dev/null &
wait_port 8099

echo "$(nproc) CPUs, $CLIENTS clients, 1 KB responses; the tunnel moves one 2 GB file"
printf "%-22s |%35s |%35s |%16s\n" "" "connections kept open" "new connection per request" "tunnel"
printf "%-22s |%9s %8s %8s %7s |%9s %8s %8s %7s |%7s %8s\n" "" req/s p99 "cpu/req" errors req/s p99 "cpu/req" errors Gbit/s "cpu s/GB"
quiet=(--listen 127.0.0.1:8080 --connect-port any --log-level warn)
bench "this proxy, 1 thread" "$PROXY" "${quiet[@]}" --threads 1
bench "this proxy, 2 threads" "$PROXY" "${quiet[@]}" --threads 2
bench "  same, logging" "$PROXY" --listen 127.0.0.1:8080 --connect-port any --threads 2 --log-file "$DIR/log"
for other in ${OTHER:-}; do bench "${other%%=*}" "${other#*=}"; done
bench "squid, no cache" squid -N -f "$DIR/squid.conf"
bench "tinyproxy" tinyproxy -d -c "$DIR/tinyproxy.conf"
