#pragma once
// Little-endian binary writer/reader for snapshots and checkpoints.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace kx::core {

class ByteWriter {
public:
    template <class T>
        requires std::is_trivially_copyable_v<T>
    void put(const T& v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        buf_.insert(buf_.end(), p, p + sizeof(T));
    }

    void put_bytes(const void* data, std::size_t len) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        buf_.insert(buf_.end(), p, p + len);
    }

    void put_string(std::string_view s) {
        put(static_cast<std::uint32_t>(s.size()));
        put_bytes(s.data(), s.size());
    }

    template <class T>
        requires std::is_trivially_copyable_v<T>
    void put_vector(const std::vector<T>& v) {
        put(static_cast<std::uint64_t>(v.size()));
        if (!v.empty()) {
            put_bytes(v.data(), v.size() * sizeof(T));
        }
    }

    const std::vector<std::uint8_t>& bytes() const noexcept { return buf_; }
    std::vector<std::uint8_t> take() noexcept { return std::move(buf_); }
    std::size_t size() const noexcept { return buf_.size(); }

private:
    std::vector<std::uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const void* data, std::size_t len) noexcept
        : p_(static_cast<const std::uint8_t*>(data)), end_(p_ + len) {}

    template <class T>
        requires std::is_trivially_copyable_v<T>
    T get() {
        need(sizeof(T));
        T v;
        std::memcpy(&v, p_, sizeof(T));
        p_ += sizeof(T);
        return v;
    }

    void get_bytes(void* out, std::size_t len) {
        need(len);
        std::memcpy(out, p_, len);
        p_ += len;
    }

    std::string get_string() {
        const auto n = get<std::uint32_t>();
        need(n);
        std::string s(reinterpret_cast<const char*>(p_), n);
        p_ += n;
        return s;
    }

    template <class T>
        requires std::is_trivially_copyable_v<T>
    std::vector<T> get_vector() {
        const auto n = get<std::uint64_t>();
        if (n > static_cast<std::uint64_t>(end_ - p_) / (sizeof(T) == 0 ? 1 : sizeof(T))) {
            throw std::runtime_error("snapshot truncated (vector)");
        }
        std::vector<T> v(static_cast<std::size_t>(n));
        if (n > 0) {
            get_bytes(v.data(), v.size() * sizeof(T));
        }
        return v;
    }

    bool at_end() const noexcept { return p_ == end_; }
    std::size_t remaining() const noexcept { return static_cast<std::size_t>(end_ - p_); }

private:
    void need(std::size_t n) const {
        if (static_cast<std::size_t>(end_ - p_) < n) {
            throw std::runtime_error("snapshot truncated");
        }
    }
    const std::uint8_t* p_;
    const std::uint8_t* end_;
};

}  // namespace kx::core
