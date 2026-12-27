#include "auth.h"

#include <sys/stat.h>

#include <cerrno>
#include <cstring>
#include <fstream>

#include "http.h"
#include "log.h"

namespace Proxy {

bool Credentials::load(const std::string& path, std::string& error) {
	std::ifstream in(path);
	if (!in) {
		error = "cannot read " + path + ": " + strerror(errno);
		return false;
	}
	struct stat info{};
	if (stat(path.c_str(), &info) == 0 && (info.st_mode & S_IROTH))
		Log::warn(path + " holds passwords but every user on this machine can read it; run chmod 640 on it");

	std::string line;
	for (int number = 1; std::getline(in, line); number++) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty() || line[0] == '#')
			continue;
		auto colon = line.find(':');
		if (colon == std::string::npos || colon == 0 || colon + 1 == line.size()) {
			error = path + ":" + std::to_string(number) + ": expected user:password";
			return false;
		}
		add(line.substr(0, colon), line.substr(colon + 1));
	}
	if (empty()) {
		// Starting without users would silently turn authentication off.
		error = path + " has no users in it";
		return false;
	}
	return true;
}

void Credentials::add(const std::string& user, const std::string& password) {
	passwords_[user] = password;
}

static bool decode_base64(std::string_view in, std::string& out) {
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	while (!in.empty() && in.back() == '=')
		in.remove_suffix(1);
	unsigned bits = 0;
	int count = 0;
	for (char c : in) {
		const char* hit = c ? strchr(alphabet, c) : nullptr;
		if (!hit)
			return false;
		bits = (bits << 6) | static_cast<unsigned>(hit - alphabet);
		count += 6;
		if (count >= 8) {
			count -= 8;
			out.push_back(static_cast<char>((bits >> count) & 0xff));
		}
	}
	return true;
}

// Takes the same time wherever the first difference is, so timing reveals nothing.
static bool equal_constant_time(const std::string& given, const std::string& expected) {
	unsigned diff = given.size() != expected.size();
	for (size_t i = 0; i < given.size(); i++)
		diff |= static_cast<unsigned char>(given[i]) ^ static_cast<unsigned char>(expected[i % expected.size()]);
	return diff == 0;
}

bool Credentials::check(std::string_view header, std::string& user) const {
	auto space = header.find(' ');
	if (space == std::string_view::npos || !iequals(header.substr(0, space), "Basic"))
		return false;
	std::string_view encoded = header.substr(space);
	while (!encoded.empty() && encoded.front() == ' ')
		encoded.remove_prefix(1);

	std::string decoded;
	if (!decode_base64(encoded, decoded))
		return false;
	auto colon = decoded.find(':');
	if (colon == std::string::npos)
		return false;
	std::string name = decoded.substr(0, colon);
	std::string password = decoded.substr(colon + 1);

	auto it = passwords_.find(name);
	bool known = it != passwords_.end();
	if (!equal_constant_time(password, known ? it->second : std::string("-")) || !known)
		return false;
	user = name;
	return true;
}

} // namespace Proxy
