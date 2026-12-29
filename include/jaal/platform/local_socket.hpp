#pragma once
// jaal::platform — the local socket capability: a stream between programs
// of one user on one machine, named by a path.
//
//   POSIX     AF_UNIX SOCK_STREAM. Non-blocking, close-on-exec, and never
//             SIGPIPE (MSG_NOSIGNAL / SO_NOSIGPIPE).
//   Windows   AF_UNIX too (afunix.h, Windows 10 1803+): the same path-named
//             socket, the same byte stream. Winsock is started on first use.
//             The reactor recognises a socket handle and waits on it with
//             WSAEventSelect, so it is level-triggered like everywhere else.
//
// The path is the address. Who may connect is who may reach the path: put it
// in a directory only its owner can enter (user_dir(), paths.hpp). A path
// left by a server that died refuses bind(); listen() does NOT remove it --
// only the caller knows whether nobody answers there (connect fails) and
// whether it holds the lock that makes removing it safe.
//
// Passing a handle along with bytes (SCM_RIGHTS) is POSIX only:
// can_pass_handles() says whether this OS has it, and send_with()/
// read_some(.., got) are not_supported where it doesn't.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../core/error.hpp"
#include "../core/sendable.hpp"
#include "handle.hpp"

namespace jaal::platform {

/// A socket as a linear resource. Not owned_handle: Windows closes a socket
/// with closesocket(), and CloseHandle on one leaks Winsock's side of it.
class socket_handle {
  public:
    socket_handle() = default;
    explicit socket_handle(native_handle h) noexcept : h_(h) {}
    socket_handle(socket_handle&& o) noexcept : h_(std::exchange(o.h_, invalid_handle)) {}
    socket_handle& operator=(socket_handle&& o) noexcept {
        if (this != &o) { reset(); h_ = std::exchange(o.h_, invalid_handle); }
        return *this;
    }
    socket_handle(const socket_handle&)            = delete;
    socket_handle& operator=(const socket_handle&) = delete;
    ~socket_handle() { reset(); }

    [[nodiscard]] native_handle get() const noexcept { return h_; }
    [[nodiscard]] borrowed_handle borrow() const noexcept { return borrowed_handle{h_}; }
    [[nodiscard]] bool valid() const noexcept { return is_valid(h_); }
    [[nodiscard]] native_handle release() noexcept { return std::exchange(h_, invalid_handle); }
    void reset() noexcept;

  private:
    native_handle h_ = invalid_handle;
};

/// Who is at the other end, as the OS says it (never the peer's own word).
struct peer_identity {
    std::uint64_t process   = 0;       ///< its pid when it connected; 0: not said here
    bool          same_user = false;   ///< it runs as the user this program runs as
};

class local_stream {
  public:
    local_stream() = default;
    explicit local_stream(socket_handle h) noexcept : h_(std::move(h)) {}

    /// A connected socket taken over (across an exec, or handed to us): made
    /// non-blocking, close-on-exec and SIGPIPE-free.
    [[nodiscard]] static local_stream adopt(native_handle h) noexcept;

    /// Connect to the listener at `path`. Blocking (a local connect is
    /// immediate or refused); the stream is non-blocking afterwards.
    /// connection_refused / no_such_file_or_directory: nobody listens there.
    [[nodiscard]] static result<local_stream> connect(const std::string& path);

    /// A connected pair (for tests, and a host talking to itself).
    [[nodiscard]] static result<std::pair<local_stream, local_stream>> pair();

    [[nodiscard]] borrowed_handle handle() const noexcept { return h_.borrow(); }
    [[nodiscard]] explicit operator bool() const noexcept { return h_.valid(); }

    /// would_block when nothing is there; 0 when the peer closed.
    [[nodiscard]] result<std::size_t> read_some(char* buf, std::size_t cap);
    /// The same, taking any handles that came with the bytes (POSIX).
    [[nodiscard]] result<std::size_t> read_some(char* buf, std::size_t cap, std::vector<owned_handle>& got);
    /// would_block when the peer's buffer is full; broken_pipe when it's gone.
    [[nodiscard]] result<std::size_t> write_some(const char* buf, std::size_t len);
    /// Write `buf` with `h` riding on its first byte. Returns bytes written
    /// (at least one, or an error): the handle went with them.
    [[nodiscard]] result<std::size_t> send_with(borrowed_handle h, const char* buf, std::size_t len) {
        return send_with(std::span<const borrowed_handle>{&h, 1}, buf, len);
    }
    /// The same with several, at most max_passed: they arrive together, in
    /// this order. The caller keeps its own either way.
    [[nodiscard]] result<std::size_t> send_with(std::span<const borrowed_handle> hs, const char* buf, std::size_t len);
    static constexpr std::size_t max_passed = 32;

    /// Who connected (or was connected to). not_supported where the OS
    /// doesn't say (Windows).
    [[nodiscard]] result<peer_identity> peer() const;

    /// Room for bursts in flight (each way), where the OS lets us ask.
    void set_buffers(int bytes) noexcept;

    /// Blocking reads/writes, for one-shot code before any loop (a CLI that
    /// asks and prints). With `timeout_ms` >= 0, a read waits at most that.
    [[nodiscard]] result<std::size_t> read_blocking(char* buf, std::size_t cap, int timeout_ms);
    [[nodiscard]] result<void> write_all(const char* buf, std::size_t len);

    /// Give the socket up without closing it (across exec, POSIX).
    [[nodiscard]] native_handle release() noexcept { return h_.release(); }
    void close() noexcept { h_.reset(); }

  private:
    socket_handle h_;
};

class local_listener {
  public:
    local_listener() = default;
    explicit local_listener(socket_handle h) noexcept : h_(std::move(h)) {}

    /// Bind and listen at `path`. address_in_use when the path exists.
    [[nodiscard]] static result<local_listener> listen(const std::string& path);
    /// A listening socket taken over (across an exec): made non-blocking
    /// and close-on-exec.
    [[nodiscard]] static local_listener adopt(native_handle h) noexcept;

    /// Readable on the reactor when a connection is waiting.
    [[nodiscard]] borrowed_handle handle() const noexcept { return h_.borrow(); }
    [[nodiscard]] explicit operator bool() const noexcept { return h_.valid(); }

    /// The next waiting connection, or nullopt when none is. Out of
    /// descriptors, the one waiting is turned away and that is the error: left
    /// in the queue it would keep the listener readable, and its loop spinning.
    [[nodiscard]] result<std::optional<local_stream>> accept();

    [[nodiscard]] native_handle release() noexcept { return h_.release(); }
    void close() noexcept { h_.reset(); spare_.reset(); }

  private:
    socket_handle h_;
    owned_handle  spare_;   ///< POSIX: a descriptor held back, to turn one away with
};

/// Can a handle travel with bytes on a local_stream here?
[[nodiscard]] bool can_pass_handles() noexcept;

/// Remove a socket path (a dead server's), ignoring "it isn't there".
void remove_socket_path(const std::string& path) noexcept;

/// The longest path listen()/connect() take on this OS.
[[nodiscard]] std::size_t max_socket_path() noexcept;

}  // namespace jaal::platform

template <> inline constexpr bool jaal::sendable_opt_in<jaal::platform::local_stream> = true;
template <> inline constexpr bool jaal::sendable_opt_in<jaal::platform::local_listener> = true;
