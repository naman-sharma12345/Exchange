#pragma once
// Hashes used across KernelX:
//   fnv1a64  - cheap 64-bit state fingerprints (state_hash of a snapshot)
//   crc32c   - per-record corruption check in the journal (SSE4.2 instruction when available)
//   Sha256   - the journal's tamper-evident hash chain
//   Sha1     - only for the WebSocket handshake (RFC 6455 requires it)

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace kx::core {

using Digest256 = std::array<std::uint8_t, 32>;
using Digest160 = std::array<std::uint8_t, 20>;

inline constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

inline std::uint64_t fnv1a64(const void* data, std::size_t len, std::uint64_t h = kFnvOffset) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= kFnvPrime;
    }
    return h;
}

std::uint32_t crc32c(const void* data, std::size_t len, std::uint32_t crc = 0) noexcept;

class Sha256 {
public:
    Sha256() noexcept { reset(); }
    void reset() noexcept;
    void update(const void* data, std::size_t len) noexcept;
    Digest256 finish() noexcept;

    static Digest256 hash(const void* data, std::size_t len) noexcept {
        Sha256 h;
        h.update(data, len);
        return h.finish();
    }

private:
    void compress(const std::uint8_t* block) noexcept;
    std::uint32_t state_[8]{};
    std::uint8_t buffer_[64]{};
    std::uint64_t total_len_{0};
    std::size_t buffer_len_{0};
};

class Sha1 {
public:
    Sha1() noexcept { reset(); }
    void reset() noexcept;
    void update(const void* data, std::size_t len) noexcept;
    Digest160 finish() noexcept;

    static Digest160 hash(const void* data, std::size_t len) noexcept {
        Sha1 h;
        h.update(data, len);
        return h.finish();
    }

private:
    void compress(const std::uint8_t* block) noexcept;
    std::uint32_t state_[5]{};
    std::uint8_t buffer_[64]{};
    std::uint64_t total_len_{0};
    std::size_t buffer_len_{0};
};

std::string to_hex(std::span<const std::uint8_t> bytes);
std::string base64_encode(std::span<const std::uint8_t> bytes);

}  // namespace kx::core
