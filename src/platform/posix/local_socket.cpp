// src/platform/posix/local_socket.cpp — AF_UNIX streams, never SIGPIPE.

#include <jaal/meta/target.hpp>
#include "jaal/platform/local_socket.hpp"

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace jaal::platform {

namespace {

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;   // SO_NOSIGPIPE is set on the socket instead
#endif

error errno_error(const char* what) { return error::from_errno(errno, what); }

/// A close-on-exec, non-blocking, SIGPIPE-free stream socket, on every OS
/// (macOS has no flags on socket(2)).
int stream_socket() noexcept {
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#else
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
    return fd;
#endif
}

void no_sigpipe(int fd) noexcept {
#if defined(SO_NOSIGPIPE)
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}

result<sockaddr_un> address(const std::string& path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof a.sun_path)
        return std::unexpected(error::make(std::errc::filename_too_long, "local socket: path too long"));
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return a;
}

bool would_block(int e) noexcept { return e == EAGAIN || e == EWOULDBLOCK; }

/// The descriptor a listener holds back (local_listener::accept).
owned_handle spare_handle() noexcept { return owned_handle{::open("/dev/null", O_RDONLY | O_CLOEXEC)}; }

}  // namespace

void socket_handle::reset() noexcept {
    if (h_ >= 0) ::close(h_);
    h_ = invalid_handle;
}

bool can_pass_handles() noexcept { return true; }
void remove_socket_path(const std::string& path) noexcept { ::unlink(path.c_str()); }
std::size_t max_socket_path() noexcept { return sizeof(sockaddr_un{}.sun_path) - 1; }

// ── stream ──────────────────────────────────────────────────────────────

local_stream local_stream::adopt(native_handle h) noexcept {
    if (h >= 0) {
        ::fcntl(h, F_SETFD, FD_CLOEXEC);
        ::fcntl(h, F_SETFL, ::fcntl(h, F_GETFL) | O_NONBLOCK);
        no_sigpipe(h);
    }
    return local_stream{socket_handle{h}};
}

result<peer_identity> local_stream::peer() const {
    peer_identity who;
#if JAAL_OS_LINUX
    ucred     c{};
    socklen_t n = sizeof c;
    if (::getsockopt(h_.get(), SOL_SOCKET, SO_PEERCRED, &c, &n) != 0)
        return std::unexpected(errno_error("local socket: SO_PEERCRED"));
    who.process   = c.pid > 0 ? static_cast<std::uint64_t>(c.pid) : 0;
    who.same_user = c.uid == ::getuid();
#else
    ::uid_t uid = 0;
    ::gid_t gid = 0;
    if (::getpeereid(h_.get(), &uid, &gid) != 0) return std::unexpected(errno_error("local socket: getpeereid"));
    who.same_user = uid == ::getuid();
#  if defined(LOCAL_PEERPID)
    ::pid_t   pid = 0;
    socklen_t n   = sizeof pid;
    if (::getsockopt(h_.get(), SOL_LOCAL, LOCAL_PEERPID, &pid, &n) == 0 && pid > 0) who.process = static_cast<std::uint64_t>(pid);
#  endif
#endif
    return who;
}

result<local_stream> local_stream::connect(const std::string& path) {
    auto a = address(path);
    if (!a) return std::unexpected(a.error());
    socket_handle s{stream_socket()};
    if (!s.valid()) return std::unexpected(errno_error("local socket: socket"));
    no_sigpipe(s.get());
    // A blocking connect: a local one lands in the listener's backlog at
    // once (or is refused); non-blocking from then on.
    ::fcntl(s.get(), F_SETFL, ::fcntl(s.get(), F_GETFL) & ~O_NONBLOCK);
    int rc;
    do rc = ::connect(s.get(), reinterpret_cast<const sockaddr*>(&*a), sizeof *a); while (rc != 0 && errno == EINTR);
    if (rc != 0) return std::unexpected(errno_error("local socket: connect"));
    ::fcntl(s.get(), F_SETFL, ::fcntl(s.get(), F_GETFL) | O_NONBLOCK);
    return local_stream{std::move(s)};
}

result<std::pair<local_stream, local_stream>> local_stream::pair() {
    int sv[2];
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) != 0)
        return std::unexpected(errno_error("local socket: socketpair"));
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return std::unexpected(errno_error("local socket: socketpair"));
    for (int fd : sv) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
#endif
    no_sigpipe(sv[0]);
    no_sigpipe(sv[1]);
    return std::pair{local_stream{socket_handle{sv[0]}}, local_stream{socket_handle{sv[1]}}};
}

result<std::size_t> local_stream::read_some(char* buf, std::size_t cap) {
    for (;;) {
        const ssize_t n = ::recv(h_.get(), buf, cap, 0);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) continue;
        if (would_block(errno)) return std::unexpected(error::make(std::errc::operation_would_block, "local socket: read"));
        if (errno == ECONNRESET) return std::size_t{0};
        return std::unexpected(errno_error("local socket: read"));
    }
}

result<std::size_t> local_stream::read_some(char* buf, std::size_t cap, std::vector<owned_handle>& got) {
    iovec iov{buf, cap};
    alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int) * max_passed)];
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    for (;;) {
        mh.msg_control = ctl;   // (recvmsg writes both back)
        mh.msg_controllen = sizeof ctl;
#if defined(MSG_CMSG_CLOEXEC)
        const ssize_t n = ::recvmsg(h_.get(), &mh, MSG_CMSG_CLOEXEC);
#else
        const ssize_t n = ::recvmsg(h_.get(), &mh, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            if (would_block(errno)) return std::unexpected(error::make(std::errc::operation_would_block, "local socket: read"));
            if (errno == ECONNRESET) return std::size_t{0};
            return std::unexpected(errno_error("local socket: recvmsg"));
        }
        for (cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
            const std::size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (std::size_t i = 0; i < k; ++i) {
                int fd;
                std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof fd);
#if !defined(MSG_CMSG_CLOEXEC)
                ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
                got.emplace_back(fd);
            }
        }
        return static_cast<std::size_t>(n);
    }
}

result<std::size_t> local_stream::write_some(const char* buf, std::size_t len) {
    for (;;) {
        const ssize_t n = ::send(h_.get(), buf, len, kSendFlags);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) continue;
        if (would_block(errno)) return std::unexpected(error::make(std::errc::operation_would_block, "local socket: write"));
        if (errno == EPIPE || errno == ECONNRESET)
            return std::unexpected(error::make(std::errc::broken_pipe, "local socket: write"));
        return std::unexpected(errno_error("local socket: write"));
    }
}

result<std::size_t> local_stream::send_with(std::span<const borrowed_handle> hs, const char* buf, std::size_t len) {
    if (len == 0) return std::unexpected(error::make(std::errc::invalid_argument, "local socket: send_with nothing"));
    if (hs.empty() || hs.size() > max_passed)
        return std::unexpected(error::make(std::errc::invalid_argument, "local socket: send_with too few or too many handles"));
    // sendmsg's iovec is non-const by history (the kernel only reads it):
    // the bytes go from a copy we own. (A frame is a few bytes.)
    std::string copy(buf, len);
    iovec iov{};
    iov.iov_base = copy.data();
    iov.iov_len = copy.size();
    alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int) * max_passed)]{};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl;
    mh.msg_controllen = CMSG_SPACE(sizeof(int) * hs.size());
    cmsghdr* cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * hs.size());
    for (std::size_t i = 0; i < hs.size(); ++i) {
        const int fd = hs[i].get();
        std::memcpy(CMSG_DATA(cm) + i * sizeof fd, &fd, sizeof fd);
    }
    for (;;) {
        const ssize_t n = ::sendmsg(h_.get(), &mh, kSendFlags);
        if (n > 0) return static_cast<std::size_t>(n);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && would_block(errno)) return std::unexpected(error::make(std::errc::operation_would_block, "local socket: sendmsg"));
        return std::unexpected(errno_error("local socket: sendmsg"));
    }
}

void local_stream::set_buffers(int bytes) noexcept {
    ::setsockopt(h_.get(), SOL_SOCKET, SO_SNDBUF, &bytes, sizeof bytes);
    ::setsockopt(h_.get(), SOL_SOCKET, SO_RCVBUF, &bytes, sizeof bytes);
}

result<std::size_t> local_stream::read_blocking(char* buf, std::size_t cap, int timeout_ms) {
    for (;;) {
        auto r = read_some(buf, cap);
        if (r || r.error().code != std::errc::operation_would_block) return r;
        pollfd p{h_.get(), POLLIN, 0};
        int n;
        do n = ::poll(&p, 1, timeout_ms < 0 ? -1 : timeout_ms); while (n < 0 && errno == EINTR);
        if (n == 0) return std::unexpected(error::make(std::errc::timed_out, "local socket: read"));
        if (n < 0) return std::unexpected(errno_error("local socket: poll"));
    }
}

result<void> local_stream::write_all(const char* buf, std::size_t len) {
    while (len > 0) {
        auto r = write_some(buf, len);
        if (r) {
            buf += *r;
            len -= *r;
            continue;
        }
        if (r.error().code != std::errc::operation_would_block) return std::unexpected(r.error());
        pollfd p{h_.get(), POLLOUT, 0};
        int n;
        do n = ::poll(&p, 1, 5000); while (n < 0 && errno == EINTR);
        if (n <= 0) return std::unexpected(error::make(std::errc::timed_out, "local socket: write"));
    }
    return {};
}

// ── listener ────────────────────────────────────────────────────────────

result<local_listener> local_listener::listen(const std::string& path) {
    auto a = address(path);
    if (!a) return std::unexpected(a.error());
    socket_handle s{stream_socket()};
    if (!s.valid()) return std::unexpected(errno_error("local socket: socket"));
    if (::bind(s.get(), reinterpret_cast<const sockaddr*>(&*a), sizeof *a) != 0)
        return std::unexpected(errno_error("local socket: bind"));
    if (::listen(s.get(), 64) != 0) return std::unexpected(errno_error("local socket: listen"));
    local_listener l{std::move(s)};
    l.spare_ = spare_handle();
    return l;
}

local_listener local_listener::adopt(native_handle h) noexcept {
    if (h >= 0) {
        ::fcntl(h, F_SETFD, FD_CLOEXEC);
        ::fcntl(h, F_SETFL, ::fcntl(h, F_GETFL) | O_NONBLOCK);
    }
    local_listener l{socket_handle{h}};
    l.spare_ = spare_handle();
    return l;
}

result<std::optional<local_stream>> local_listener::accept() {
    for (;;) {
#if JAAL_OS_LINUX
        const int fd = ::accept4(h_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        const int fd = ::accept(h_.get(), nullptr, nullptr);
        if (fd >= 0) {
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        }
#endif
        if (fd >= 0) {
            no_sigpipe(fd);
            return std::optional<local_stream>{local_stream{socket_handle{fd}}};
        }
        if (errno == EINTR) continue;
        if (would_block(errno) || errno == ECONNABORTED) return std::optional<local_stream>{};
        const error e = errno_error("local socket: accept");
        if ((errno == EMFILE || errno == ENFILE) && spare_) {
            spare_.reset();
            if (const int away = ::accept(h_.get(), nullptr, nullptr); away >= 0) ::close(away);
            spare_ = spare_handle();
        }
        return std::unexpected(e);
    }
}

}  // namespace jaal::platform
