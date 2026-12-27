#pragma once

#include <string>
#include <string_view>
#include <unordered_map>

namespace Proxy {

// User names and passwords for Basic proxy authentication.
class Credentials {
public:
	bool empty() const {
		return passwords_.empty();
	}

	// Reads "user:password" lines; blank lines and lines starting with # are skipped.
	bool load(const std::string& path, std::string& error);
	void add(const std::string& user, const std::string& password);

	// Checks a Proxy-Authorization value and stores the user name if it is valid.
	bool check(std::string_view header, std::string& user) const;

private:
	std::unordered_map<std::string, std::string> passwords_;
};

} // namespace Proxy
