#pragma once
// Seqlock: one writer, any number of readers in any number of processes, no reader ever
// blocks the writer. The writer makes the sequence odd, writes, then makes it even again;
// a reader copies the data and retries if the sequence was odd or changed meanwhile.
// The payload is copied word by word through std::atomic_ref (relaxed), so torn reads are
// detected, not undefined behaviour.

#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace kx::ipc {

template <class T>
struct alignas(64) Seqlock {
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(sizeof(T) % 8 == 0, "seqlock payloads are copied in 8-byte words");
    static_assert(alignof(T) <= 8);

    std::atomic<std::uint64_t> seq{0};
    std::uint64_t pad_[7]{};
    alignas(64) T data{};

    // Single writer.
    void write(const T& value) noexcept {
        const std::uint64_t s = seq.load(std::memory_order_relaxed);
        seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        copy_in(value);
        seq.store(s + 2, std::memory_order_release);
    }

    // Returns false if the writer kept interfering for 'attempts' tries.
    bool read(T& out, int attempts = 1'000'000) const noexcept {
        for (int i = 0; i < attempts; ++i) {
            const std::uint64_t s1 = seq.load(std::memory_order_acquire);
            if (s1 & 1) {
                continue;
            }
            copy_out(out);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) == s1) {
                return true;
            }
        }
        return false;
    }

    std::uint64_t version() const noexcept { return seq.load(std::memory_order_acquire) / 2; }

private:
    static constexpr std::size_t kWords = sizeof(T) / 8;

    void copy_in(const T& value) noexcept {
        std::uint64_t words[kWords];
        std::memcpy(words, &value, sizeof(T));
        auto* dst = reinterpret_cast<std::uint64_t*>(&data);
        for (std::size_t i = 0; i < kWords; ++i) {
            std::atomic_ref<std::uint64_t>(dst[i]).store(words[i], std::memory_order_relaxed);
        }
    }

    void copy_out(T& out) const noexcept {
        std::uint64_t words[kWords];
        auto* src = const_cast<std::uint64_t*>(reinterpret_cast<const std::uint64_t*>(&data));
        for (std::size_t i = 0; i < kWords; ++i) {
            words[i] = std::atomic_ref<std::uint64_t>(src[i]).load(std::memory_order_relaxed);
        }
        std::memcpy(&out, words, sizeof(T));
    }
};

}  // namespace kx::ipc
