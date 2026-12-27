#include "resolver.h"

#include <netdb.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace Proxy {

struct Resolver::Queue {
	std::mutex mutex;
	std::condition_variable ready;
	std::deque<std::pair<std::string, std::function<void(Lookup)>>> jobs;
	bool stopped = false;
};

static Lookup look_up(const std::string& host) {
	Lookup result;
	result.host = host;
	addrinfo hints{};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo* list = nullptr;
	int rc = getaddrinfo(host.c_str(), nullptr, &hints, &list);
	if (rc != 0) {
		result.error = gai_strerror(rc);
		return result;
	}
	for (addrinfo* ai = list; ai; ai = ai->ai_next) {
		if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6)
			continue;
		Address addr;
		memcpy(&addr.ss, ai->ai_addr, ai->ai_addrlen);
		addr.len = ai->ai_addrlen;
		result.addresses.push_back(addr);
	}
	freeaddrinfo(list);

	// Put the other address family second, so one broken family costs a single attempt.
	auto& all = result.addresses;
	auto other = std::find_if(all.begin(), all.end(), [&](const Address& a) {
		return a.family() != all.front().family();
	});
	if (other != all.end())
		std::rotate(all.begin() + 1, other, other + 1);
	if (all.empty())
		result.error = "no usable address";
	return result;
}

Resolver::Resolver(int threads) : queue_(std::make_shared<Queue>()) {
	for (int i = 0; i < threads; i++) {
		// Detached, because a lookup can hang for longer than anyone wants to wait at exit.
		std::thread([queue = queue_] {
			std::unique_lock<std::mutex> lock(queue->mutex);
			while (true) {
				queue->ready.wait(lock, [&] {
					return queue->stopped || !queue->jobs.empty();
				});
				if (queue->stopped)
					return;
				auto job = std::move(queue->jobs.front());
				queue->jobs.pop_front();
				lock.unlock();
				job.second(look_up(job.first));
				job = {};
				lock.lock();
			}
		}).detach();
	}
}

Resolver::~Resolver() {
	std::lock_guard<std::mutex> lock(queue_->mutex);
	queue_->stopped = true;
	queue_->jobs.clear();
	queue_->ready.notify_all();
}

void Resolver::submit(const std::string& host, std::function<void(Lookup)> done) {
	{
		std::lock_guard<std::mutex> lock(queue_->mutex);
		queue_->jobs.emplace_back(host, std::move(done));
	}
	queue_->ready.notify_one();
}

} // namespace Proxy
