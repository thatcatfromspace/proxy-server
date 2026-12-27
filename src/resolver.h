#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "net.h"

namespace Proxy {

struct Lookup {
	std::string host;
	std::vector<Address> addresses; // empty if the lookup failed
	std::string error;
};

// Runs getaddrinfo on its own threads, because it blocks and has no timeout of its own.
class Resolver {
public:
	explicit Resolver(int threads);
	~Resolver();

	// `done` is called on a resolver thread, possibly after the Resolver is gone, so it
	// must own whatever it uses.
	void submit(const std::string& host, std::function<void(Lookup)> done);

private:
	struct Queue;
	std::shared_ptr<Queue> queue_;
};

} // namespace Proxy
