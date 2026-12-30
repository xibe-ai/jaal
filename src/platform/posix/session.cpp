// src/platform/posix/session.cpp — per-user directories, this binary, and a
// detached daemon, the POSIX way.

#include <jaal/meta/target.hpp>
#include "jaal/platform/session.hpp"

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <fcntl.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// (Android has the header always and the calls from 13 on; its own crash report has the stack)
#if __has_include(<execinfo.h>) && !JAAL_OS_ANDROID
#  include <execinfo.h>
#  define JAAL_HAVE_BACKTRACE 1
#else
#  define JAAL_HAVE_BACKTRACE 0
#endif

#if JAAL_OS_APPLE
#  include <mach-o/dyld.h>   // _NSGetExecutablePath
#endif

extern "C" char** environ;

namespace jaal::platform {

namespace {
std::string env(const char* k) {
    const char* v = std::getenv(k);
    return v && *v ? std::string(v) : std::string{};
}
}  // namespace

std::string home_dir() {
    if (auto h = env("HOME"); !h.empty()) return h;
    if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_dir) return pw->pw_dir;
    return "/";
}

std::string state_dir() {
    if (auto x = env("XDG_STATE_HOME"); !x.empty()) return x;
    return home_dir() + "/.local/state";
}

std::string config_dir() {
    if (auto x = env("XDG_CONFIG_HOME"); !x.empty()) return x;
    return home_dir() + "/.config";
}

std::string runtime_dir(const std::string& app) {
    if (auto x = env("XDG_RUNTIME_DIR"); !x.empty()) return x + "/" + app;
    return "/tmp/" + app + "-" + std::to_string(::getuid());
}

void make_parent_dirs(const std::string& path) noexcept {
    for (std::size_t i = 1; i < path.size(); ++i)
        if (path[i] == '/') ::mkdir(path.substr(0, i).c_str(), 0700);
}

result<void> ensure_private_dir(const std::string& dir) {
    make_parent_dirs(dir);
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return std::unexpected(error::from_errno(errno, "mkdir"));
    struct stat st{};
    if (::stat(dir.c_str(), &st) != 0) return std::unexpected(error::from_errno(errno, "stat"));
    if (st.st_uid != ::getuid()) return std::unexpected(error::make(std::errc::permission_denied, "not owned by this user"));
    // Ours but open to others (a umask, an ACL default): close it.
    if ((st.st_mode & 077) != 0 && (::chmod(dir.c_str(), 0700) != 0 || ::stat(dir.c_str(), &st) != 0 || (st.st_mode & 077) != 0))
        return std::unexpected(error::make(std::errc::permission_denied, "not private to this user"));
    return {};
}

result<void> write_file_atomic(const std::string& path, const std::string& bytes) {
    make_parent_dirs(path);
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return std::unexpected(error::from_errno(errno, "open"));
    const char* p = bytes.data();
    std::size_t left = bytes.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n > 0) { p += n; left -= static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        const int e = errno;
        ::close(fd);
        ::unlink(tmp.c_str());
        return std::unexpected(error::from_errno(e, "write"));
    }
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0) return std::unexpected(error::from_errno(errno, "rename"));
    return {};
}

std::string current_exe() {
    char buf[PATH_MAX];
#if JAAL_OS_APPLE
    std::uint32_t size = sizeof buf;
    char real[PATH_MAX];
    if (::_NSGetExecutablePath(buf, &size) != 0 || !::realpath(buf, real)) return {};
    std::string p(real);
#else
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return {};
    std::string p(buf, static_cast<std::size_t>(n));
#endif
    // replaced since it started (an upgrade): the path is the new binary's
    if (constexpr std::string_view gone = " (deleted)"; p.ends_with(gone)) p.resize(p.size() - gone.size());
    return p;
}

std::uint64_t current_pid() noexcept { return static_cast<std::uint64_t>(::getpid()); }

std::string current_dir() {
    char buf[PATH_MAX];
    return ::getcwd(buf, sizeof buf) ? std::string(buf) : std::string();
}

result<std::uint64_t> spawn_detached(const std::vector<std::string>& argv, const std::string& log,
                                     const std::vector<std::pair<std::string, std::string>>& extra) {
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "spawn_detached: no argv"));
    // Before fork: the child can't allocate.
    std::vector<std::string> args = argv;
    std::vector<char*> cargv;
    for (auto& a : args) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    std::vector<std::string> env_store;
    for (char** e = environ; e && *e; ++e) {
        const std::string_view kv{*e};
        bool replaced = false;
        for (const auto& [k, v] : extra)
            if (kv.size() > k.size() && kv.starts_with(k) && kv[k.size()] == '=') { replaced = true; break; }
        if (!replaced) env_store.emplace_back(kv);
    }
    for (const auto& [k, v] : extra) env_store.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& e : env_store) envp.push_back(e.data());
    envp.push_back(nullptr);
    const std::string logp = log.empty() ? std::string("/dev/null") : log;

    int pp[2];
    if (::pipe(pp) != 0) return std::unexpected(error::from_errno(errno, "pipe"));
    ::fcntl(pp[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(pp[1], F_SETFD, FD_CLOEXEC);
    const ::pid_t mid = ::fork();
    if (mid < 0) {
        const int e = errno;
        ::close(pp[0]);
        ::close(pp[1]);
        return std::unexpected(error::from_errno(e, "fork"));
    }
    if (mid == 0) {
        ::setsid();
        const ::pid_t child = ::fork();
        if (child != 0) {
            const int v = child > 0 ? static_cast<int>(child) : -1;
            (void)!::write(pp[1], &v, sizeof v);
            ::_exit(0);
        }
        const int in = ::open("/dev/null", O_RDONLY);
        const int out = ::open(logp.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (in >= 0) ::dup2(in, 0);
        if (out >= 0) { ::dup2(out, 1); ::dup2(out, 2); }
        ::umask(077);
        (void)!::chdir("/");
        environ = envp.data();
        ::execv(cargv[0], cargv.data());
        ::_exit(127);
    }
    ::close(pp[1]);
    int st = 0;
    while (::waitpid(mid, &st, 0) < 0 && errno == EINTR) {}
    int pid = -1;
    const bool got = ::read(pp[0], &pid, sizeof pid) == static_cast<ssize_t>(sizeof pid);
    ::close(pp[0]);
    if (!got || pid <= 0) return std::unexpected(error::make(std::errc::resource_unavailable_try_again, "fork"));
    return static_cast<std::uint64_t>(pid);
}

bool std_is_terminal(int which) noexcept { return ::isatty(which) != 0; }

cells std_terminal_size(int which) noexcept {
    winsize ws{};
    if (::ioctl(which, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) return {};
    return {ws.ws_col, ws.ws_row};
}

void std_write(int which, std::string_view bytes) noexcept {
    const char* p = bytes.data();
    std::size_t left = bytes.size();
    while (left > 0) {
        const ssize_t n = ::write(which, p, left);
        if (n > 0) { p += n; left -= static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

result<owned_handle> anonymous_file(std::string_view bytes) {
#if JAAL_OS_LINUX
    int fd = ::memfd_create("jaal-anon", 0);
#else
    int fd = -1;
#endif
    if (fd < 0) {
        const char* t = std::getenv("TMPDIR");
        std::string tmpl = std::string(t && *t ? t : "/tmp") + "/jaal-anon-XXXXXX";
        fd = ::mkstemp(tmpl.data());
        if (fd >= 0) ::unlink(tmpl.c_str());
    }
    if (fd < 0) return std::unexpected(error::from_errno(errno, "anonymous_file"));
    owned_handle h{fd};
    const char* p = bytes.data();
    std::size_t left = bytes.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n > 0) { p += n; left -= static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return std::unexpected(error::from_errno(errno, "anonymous_file: write"));
    }
    if (::lseek(fd, 0, SEEK_SET) != 0) return std::unexpected(error::from_errno(errno, "anonymous_file: lseek"));
    return h;
}

result<std::string> read_all(owned_handle h) {
    std::string out;
    char buf[65536];
    for (;;) {
        const ssize_t n = ::read(h.get(), buf, sizeof buf);
        if (n > 0) { out.append(buf, static_cast<std::size_t>(n)); continue; }
        if (n == 0) return out;
        if (errno == EINTR) continue;
        return std::unexpected(error::from_errno(errno, "read_all"));
    }
}

void set_close_on_exec(native_handle h) noexcept {
    if (h >= 0) ::fcntl(h, F_SETFD, ::fcntl(h, F_GETFD) | FD_CLOEXEC);
}

result<void> exec_keeping(const std::vector<std::string>& argv, const std::vector<native_handle>& keep) {
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "exec_keeping: no argv"));
    std::vector<std::string> args = argv;
    std::vector<char*> cargv;
    for (auto& a : args) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    for (const int fd : keep)
        if (fd >= 0) ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) & ~FD_CLOEXEC);
    std::fflush(nullptr);
    ::execv(cargv[0], cargv.data());
    const int e = errno;   // still here: it didn't run -- everything back as it was
    for (const int fd : keep) set_close_on_exec(fd);
    return std::unexpected(error::from_errno(e, "exec"));
}

namespace {
const char* g_who = "process";
constexpr int kFatal[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};

void crashed(int sig) {
    // async-signal-safe: write(2), backtrace_symbols_fd
    char msg[160];
    std::size_t n = 0;
    auto put = [&](const char* s) { while (*s && n < sizeof msg - 1) msg[n++] = *s++; };
    put(g_who);
    put(": crashed (signal ");
    if (sig >= 10) msg[n++] = static_cast<char>('0' + sig / 10);
    msg[n++] = static_cast<char>('0' + sig % 10);
    put(")\n");
    (void)!::write(2, msg, n);
#if JAAL_HAVE_BACKTRACE
    void* frames[48];
    ::backtrace_symbols_fd(frames, ::backtrace(frames, 48), 2);
#endif
    std::signal(sig, SIG_DFL);
    ::raise(sig);
}
}  // namespace

void log_crashes(const char* who) noexcept {
    g_who = who ? who : "process";
    std::signal(SIGPIPE, SIG_IGN);
#if JAAL_HAVE_BACKTRACE
    { void* warm[1]; (void)::backtrace(warm, 1); }   // loads libgcc now, not in the handler
#endif
    for (const int s : kFatal) std::signal(s, crashed);
}

namespace {

/// write(2) whose reader may be gone: EPIPE, never a SIGPIPE that ends the
/// program. send(MSG_NOSIGNAL) is a socket's alone; here the fd may be a pipe
/// (a child's stdin), and a library may not ignore the signal for everyone.
ssize_t write_unsignalled(int fd, const char* buf, std::size_t len) noexcept {
#ifdef F_SETNOSIGPIPE
    // macOS sends it to the process, not the thread: blocking it here would
    // leave it for another thread. The descriptor can say never instead.
    // A socket whose other end has closed takes no options any more (EINVAL):
    // the write would raise it, so say what the write would have said.
    if (::fcntl(fd, F_SETNOSIGPIPE, 1) != 0 && errno == EINVAL) {
        errno = EPIPE;
        return -1;
    }
    return ::write(fd, buf, len);
#else
    // Sent to this thread: blocked for the write, and taken back if the write
    // raised it. One that was pending before stays pending.
    sigset_t pipe_only, before, pending;
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    ::pthread_sigmask(SIG_BLOCK, &pipe_only, &before);
    sigemptyset(&pending);
    ::sigpending(&pending);
    const bool    had = sigismember(&pending, SIGPIPE) == 1;
    const ssize_t n   = ::write(fd, buf, len);
    const int     e   = errno;
    if (n < 0 && e == EPIPE && !had) {
        sigemptyset(&pending);
        ::sigpending(&pending);   // (not there when the program ignores it)
        int sig = 0;
        if (sigismember(&pending, SIGPIPE) == 1) (void)::sigwait(&pipe_only, &sig);
    }
    ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
    errno = e;
    return n;
#endif
}

}  // namespace

result<std::size_t> write_some_to(borrowed_handle h, const char* buf, std::size_t len) {
    const int fd = h.get();
    if (const int fl = ::fcntl(fd, F_GETFL); fl >= 0 && !(fl & O_NONBLOCK)) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    for (;;) {
        const ssize_t n = write_unsignalled(fd, buf, len);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return std::unexpected(error::make(std::errc::operation_would_block, "write"));
        if (errno == EPIPE) return std::unexpected(error::make(std::errc::broken_pipe, "write"));
        return std::unexpected(error::from_errno(errno, "write"));
    }
}

result<std::size_t> read_some_from(borrowed_handle h, char* buf, std::size_t cap) {
    for (;;) {
        const ssize_t n = ::read(h.get(), buf, cap);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return std::unexpected(error::make(std::errc::operation_would_block, "read"));
        if (errno == EIO) return std::size_t{0};
        return std::unexpected(error::from_errno(errno, "read"));
    }
}

bool path_exists(const std::string& path) noexcept {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

std::vector<std::string> opener_argv(const std::string& what) {
#if JAAL_OS_APPLE
    return {"open", what};
#else
    return {"xdg-open", what};
#endif
}

result<void> exec_replace(const std::vector<std::string>& argv) {
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "exec: no argv"));
    std::vector<std::string> args = argv;
    std::vector<char*> cargv;
    for (auto& a : args) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    std::fflush(nullptr);
    ::execvp(cargv[0], cargv.data());
    return std::unexpected(error::from_errno(errno, "exec"));
}

std::string find_program(const std::string& name) {
    if (name.empty()) return {};
    if (name.find('/') != std::string::npos) return ::access(name.c_str(), X_OK) == 0 ? name : std::string{};
    const char* path = std::getenv("PATH");
    std::string_view rest = path ? path : "/usr/bin:/bin";
    while (!rest.empty()) {
        const auto colon = rest.find(':');
        std::string dir(rest.substr(0, colon));
        rest = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
        if (dir.empty()) dir = ".";
        const std::string p = dir + "/" + name;
        if (::access(p.c_str(), X_OK) == 0) return p;
    }
    return {};
}

void set_env(const std::string& name, const std::string& value) noexcept {
    if (value.empty()) ::unsetenv(name.c_str());
    else ::setenv(name.c_str(), value.c_str(), 1);
}

std::vector<std::string> editor_argv(const std::string& file) {
    return {"/bin/sh", "-c", "exec ${VISUAL:-${EDITOR:-vi}} \"$0\"", file};
}

std::vector<std::string> utf8_args(int argc, char** argv) {
    std::vector<std::string> out;
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i] ? argv[i] : "");
    return out;
}

void utf8_console() noexcept {}

}  // namespace jaal::platform
