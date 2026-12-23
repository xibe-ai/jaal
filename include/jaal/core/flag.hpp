#pragma once
// jaal::flag, jaal::id_source, jaal::shm — the three lock-free shapes programs
// kept reaching for std::atomic to get, each with its memory orders inside.
//
//   flag        one bit several threads (or a signal handler) share
//   id_source   numbers no two callers ever get twice
//   shm::*      a word in memory ANOTHER PROCESS maps too: no lock of ours can
//               cover it, so its orders are named at each use
//
// For anything with more than one word of state use guarded<T> or cell<T>.
// The banlist bans the raw spellings outside allowlisted files.

#include <atomic>
#include <cstdint>

#include "sync.hpp"

namespace jaal {

/// One shared bit. What a thread wrote before raise() / lower() is visible to
/// a thread that then sees the change with up().
///
/// Safe in a signal handler: always lock-free.
class flag {
public:
    constexpr flag() noexcept = default;
    constexpr explicit flag(bool up) noexcept : v_(up) {}
    flag(const flag&)            = delete;
    flag& operator=(const flag&) = delete;

    void raise() noexcept { v_.store(true, std::memory_order_release); }
    void lower() noexcept { v_.store(false, std::memory_order_release); }
    [[nodiscard]] bool up() const noexcept { return v_.load(std::memory_order_acquire); }
    /// Raise it; true for the one caller that found it down.
    [[nodiscard]] bool raise_first() noexcept { return !v_.exchange(true, std::memory_order_acq_rel); }
    /// Lower it; true if it was up. A raise that lands after is kept.
    [[nodiscard]] bool take() noexcept { return v_.exchange(false, std::memory_order_acq_rel); }

private:
    std::atomic<bool> v_{false};
    static_assert(std::atomic<bool>::is_always_lock_free, "jaal::flag must be usable in a signal handler");
};

/// 1, 2, 3, ... from any thread, never the same twice. A name, not a
/// synchronisation point: it says nothing about what other threads wrote.
class id_source {
public:
    constexpr id_source() noexcept = default;
    id_source(const id_source&)            = delete;
    id_source& operator=(const id_source&) = delete;

    [[nodiscard]] std::uint64_t next() noexcept { return n_.fetch_add(1, std::memory_order_relaxed); }

private:
    std::atomic<std::uint64_t> n_{1};
};

// Every member function is one atomic operation on the one field.
template <> inline constexpr bool sync_opt_in<flag>      = true;
template <> inline constexpr bool sync_opt_in<id_source> = true;

/// Words in memory shared with another process. `w` must be 8-byte aligned
/// and touched only through these while the other side may be running.
namespace shm {
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free, "a locked atomic_ref does not reach across processes");

[[nodiscard]] inline std::uint64_t load_acquire(std::uint64_t& w) noexcept {
    return std::atomic_ref<std::uint64_t>{w}.load(std::memory_order_acquire);
}
[[nodiscard]] inline std::uint64_t load_relaxed(std::uint64_t& w) noexcept {
    return std::atomic_ref<std::uint64_t>{w}.load(std::memory_order_relaxed);
}
inline void store_release(std::uint64_t& w, std::uint64_t v) noexcept {
    std::atomic_ref<std::uint64_t>{w}.store(v, std::memory_order_release);
}
inline void store_relaxed(std::uint64_t& w, std::uint64_t v) noexcept {
    std::atomic_ref<std::uint64_t>{w}.store(v, std::memory_order_relaxed);
}
/// Between a relaxed store and the plain writes it announces (a seqlock's writer).
inline void fence_release() noexcept { std::atomic_thread_fence(std::memory_order_release); }
/// Between plain reads and the relaxed load that checks them (its reader).
inline void fence_acquire() noexcept { std::atomic_thread_fence(std::memory_order_acquire); }
}  // namespace shm

}  // namespace jaal
