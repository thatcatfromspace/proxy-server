#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace Proxy {

// Byte queue: append at the back, consume from the front without shifting the rest.
class Buffer {
public:
	bool empty() const {
		return pos_ == data_.size();
	}
	size_t size() const {
		return data_.size() - pos_;
	}
	const char* data() const {
		return data_.data() + pos_;
	}
	std::string_view view() const {
		return {data(), size()};
	}

	void append(const char* p, size_t n) {
		if (pos_ > 0 && pos_ >= data_.size() / 2) {
			data_.erase(0, pos_);
			pos_ = 0;
		}
		data_.append(p, n);
	}
	void append(std::string_view s) {
		append(s.data(), s.size());
	}

	void consume(size_t n) {
		pos_ += n;
		if (pos_ == data_.size())
			clear();
	}

	// Large blocks are given back, so an idle connection holds almost no memory.
	void clear() {
		pos_ = 0;
		if (data_.capacity() > KEEP_CAPACITY)
			std::string().swap(data_);
		else
			data_.clear();
	}

private:
	static constexpr size_t KEEP_CAPACITY = 4096;

	std::string data_;
	size_t pos_ = 0;
};

} // namespace Proxy
