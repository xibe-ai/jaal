// local_socket — the Windows half of jaal/platform/local_socket.hpp:
// AF_UNIX over Winsock (Windows 10 1803+). The reactor waits on these with
// WSAEventSelect (wait_reactor.cpp, kind::socket).

#include <jaal/platform/local_socket.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <afunix.h>

#include <algorithm>
#include <cstring>
#include <string>

namespace jaal::platform {

namespace {

/// Winsock, started once for the process and never stopped (WSACleanup at
/// exit would race every socket still being closed by other code).
bool winsock() noexcept {
    static const bool ok = [] {
        WSADATA d{};
        return ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
}

SOCKET as_socket(native_handle h) noexcept { return reinterpret_cast<SOCKET>(h); }
native_handle as_handle(SOCKET s) noexcept { return reinterpret_cast<native_handle>(s); }

std::errc errc_of(int e) noexcept {
    switch (e) {
        case WSAEWOULDBLOCK:  return std::errc::operation_would_block;
        case WSAECONNREFUSED: return std::errc::connection_refused;
        case WSAEADDRINUSE:   return std::errc::address_in_use;
        case WSAECONNRESET:
        case WSAECONNABORTED:
        case WSAESHUTDOWN:    return std::errc::broken_pipe;
        case WSAETIMEDOUT:    return std::errc::timed_out;
        case WSAENAMETOOLONG: return std::errc::filename_too_long;
        case WSAEACCES:       return std::errc::permission_denied;
        case WSAEAFNOSUPPORT: return std::errc::address_family_not_supported;
        default:              return std::errc::io_error;
    }
}

error wsa_error(const char* what, int e = ::WSAGetLastError()) {
    return error{errc_of(e), static_cast<std::int32_t>(e), what};
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

result<sockaddr_un> address(const std::string& path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof a.sun_path)
        return std::unexpected(error::make(std::errc::filename_too_long, "local socket: path too long"));
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return a;
}

/// A stream socket no child inherits.
result<socket_handle> stream_socket() {
    if (!winsock()) return std::unexpected(error::make(std::errc::not_supported, "local socket: WSAStartup"));
    const SOCKET s = ::WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return std::unexpected(wsa_error("local socket: socket"));
    return socket_handle{as_handle(s)};
}

void nonblocking(SOCKET s) noexcept {
    u_long one = 1;
    ::ioctlsocket(s, static_cast<long>(static_cast<unsigned long>(FIONBIO)), &one);
}

/// Wait for one socket to be readable (or writable): select(), which every
/// Windows that has AF_UNIX supports for it. -1 waits forever.
int wait_for(SOCKET s, bool write, int timeout_ms) noexcept {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    fd_set ex;
    FD_ZERO(&ex);
    FD_SET(s, &ex);
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    return ::select(0, write ? nullptr : &set, write ? &set : nullptr, &ex, timeout_ms < 0 ? nullptr : &tv);
}

}  // namespace

void socket_handle::reset() noexcept {
    if (is_valid(h_)) ::closesocket(as_socket(h_));
    h_ = invalid_handle;
}

bool can_pass_handles() noexcept { return false; }
void remove_socket_path(const std::string& path) noexcept { ::DeleteFileW(widen(path).c_str()); }
std::size_t max_socket_path() noexcept { return sizeof(sockaddr_un{}.sun_path) - 1; }

// ── stream ──────────────────────────────────────────────────────────────

local_stream local_stream::adopt(native_handle h) noexcept {
    if (is_valid(h)) {
        nonblocking(as_socket(h));
        ::SetHandleInformation(static_cast<HANDLE>(h), HANDLE_FLAG_INHERIT, 0);
    }
    return local_stream{socket_handle{h}};
}

result<peer_identity> local_stream::peer() const {
    return std::unexpected(error::make(std::errc::not_supported, "local socket: Windows doesn't say who the peer is"));
}

result<local_stream> local_stream::connect(const std::string& path) {
    auto a = address(path);
    if (!a) return std::unexpected(a.error());
    // No file, nobody listening: say so as POSIX does (ENOENT), not as the
    // WSAECONNREFUSED Windows gives either way.
    if (::GetFileAttributesW(widen(path).c_str()) == INVALID_FILE_ATTRIBUTES)
        return std::unexpected(error::make(std::errc::no_such_file_or_directory, "local socket: connect"));
    auto s = stream_socket();
    if (!s) return std::unexpected(s.error());
    if (::connect(as_socket(s->get()), reinterpret_cast<const sockaddr*>(&*a), sizeof *a) != 0)
        return std::unexpected(wsa_error("local socket: connect"));
    nonblocking(as_socket(s->get()));
    return local_stream{std::move(*s)};
}

result<std::pair<local_stream, local_stream>> local_stream::pair() {
    // No socketpair(): a listener on a unique temporary path, for a moment.
    wchar_t dir[MAX_PATH];
    const DWORD n = ::GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n >= MAX_PATH) return std::unexpected(error::make(std::errc::io_error, "local socket: GetTempPath"));
    LARGE_INTEGER t{};
    ::QueryPerformanceCounter(&t);
    std::wstring wpath = std::wstring(dir) + L"jaal-" + std::to_wstring(::GetCurrentProcessId()) + L"-"
                       + std::to_wstring(t.QuadPart) + L".sock";
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, wpath.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string path(static_cast<std::size_t>(len > 0 ? len - 1 : 0), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wpath.c_str(), -1, path.data(), len, nullptr, nullptr);
    auto l = local_listener::listen(path);
    if (!l) return std::unexpected(l.error());
    auto c = connect(path);
    std::optional<local_stream> a;
    if (c) {
        for (int i = 0; i < 100 && !a; ++i) {
            auto got = l->accept();
            if (!got) break;
            if (*got) a = std::move(**got);
            else wait_for(as_socket(l->handle().get()), false, 20);
        }
    }
    l->close();
    ::DeleteFileW(wpath.c_str());
    if (!c) return std::unexpected(c.error());
    if (!a) return std::unexpected(error::make(std::errc::timed_out, "local socket: pair accept"));
    return std::pair{std::move(*a), std::move(*c)};
}

result<std::size_t> local_stream::read_some(char* buf, std::size_t cap) {
    const int n = ::recv(as_socket(h_.get()), buf, static_cast<int>(std::min<std::size_t>(cap, 1u << 30)), 0);
    if (n >= 0) return static_cast<std::size_t>(n);
    const int e = ::WSAGetLastError();
    if (e == WSAECONNRESET || e == WSAECONNABORTED || e == WSAESHUTDOWN) return std::size_t{0};
    return std::unexpected(wsa_error("local socket: read", e));
}

result<std::size_t> local_stream::read_some(char* buf, std::size_t cap, std::vector<owned_handle>&) {
    return read_some(buf, cap);   // nothing rides along on Windows
}

result<std::size_t> local_stream::write_some(const char* buf, std::size_t len) {
    const int n = ::send(as_socket(h_.get()), buf, static_cast<int>(std::min<std::size_t>(len, 1u << 30)), 0);
    if (n >= 0) return static_cast<std::size_t>(n);
    return std::unexpected(wsa_error("local socket: write"));
}

result<std::size_t> local_stream::send_with(std::span<const borrowed_handle>, const char*, std::size_t) {
    return std::unexpected(error::make(std::errc::not_supported, "local socket: handles don't travel on Windows"));
}

void local_stream::set_buffers(int bytes) noexcept {
    const SOCKET s = as_socket(h_.get());
    ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bytes), sizeof bytes);
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bytes), sizeof bytes);
}

result<std::size_t> local_stream::read_blocking(char* buf, std::size_t cap, int timeout_ms) {
    for (;;) {
        auto r = read_some(buf, cap);
        if (r || r.error().code != std::errc::operation_would_block) return r;
        const int n = wait_for(as_socket(h_.get()), false, timeout_ms);
        if (n == 0) return std::unexpected(error::make(std::errc::timed_out, "local socket: read"));
        if (n < 0) return std::unexpected(wsa_error("local socket: select"));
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
        if (wait_for(as_socket(h_.get()), true, 5000) <= 0)
            return std::unexpected(error::make(std::errc::timed_out, "local socket: write"));
    }
    return {};
}

// ── listener ────────────────────────────────────────────────────────────

result<local_listener> local_listener::listen(const std::string& path) {
    auto a = address(path);
    if (!a) return std::unexpected(a.error());
    auto s = stream_socket();
    if (!s) return std::unexpected(s.error());
    const SOCKET so = as_socket(s->get());
    if (::bind(so, reinterpret_cast<const sockaddr*>(&*a), sizeof *a) != 0)
        return std::unexpected(wsa_error("local socket: bind"));
    if (::listen(so, SOMAXCONN) != 0) return std::unexpected(wsa_error("local socket: listen"));
    nonblocking(so);
    return local_listener{std::move(*s)};
}

local_listener local_listener::adopt(native_handle h) noexcept {
    if (is_valid(h)) nonblocking(as_socket(h));
    return local_listener{socket_handle{h}};
}

result<std::optional<local_stream>> local_listener::accept() {
    const SOCKET c = ::accept(as_socket(h_.get()), nullptr, nullptr);
    if (c == INVALID_SOCKET) {
        const int e = ::WSAGetLastError();
        if (e == WSAEWOULDBLOCK || e == WSAECONNRESET) return std::optional<local_stream>{};
        return std::unexpected(wsa_error("local socket: accept", e));
    }
    // An accepted socket takes the listener's event selection (and its
    // non-blocking mode with it): drop the selection, keep the mode. The
    // reactor makes its own when the socket is watched.
    ::WSAEventSelect(c, nullptr, 0);
    nonblocking(c);
    ::SetHandleInformation(reinterpret_cast<HANDLE>(c), HANDLE_FLAG_INHERIT, 0);
    return std::optional<local_stream>{local_stream{socket_handle{as_handle(c)}}};
}

}  // namespace jaal::platform
