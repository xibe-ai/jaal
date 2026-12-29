// src/platform/posix/pty.cpp — a pseudo-terminal: posix_openpt + a double
// fork, the master as the host's one handle.
//
// Why not forkpty(3): it lives in libutil on older glibc and the BSDs (a link
// flag every consumer would have to know about), and it makes the child OURS,
// so its end is a SIGCHLD the host must hear and a zombie if it doesn't. The
// pieces it is made of are plain POSIX, and doing them by hand lets the child
// be started detached: the middle process exits at once, init adopts the
// session leader, and the pty ends -- as a terminal does -- when its output
// does.
//
// The fork rules from process.cpp hold here: everything the child needs is
// built before fork, the child makes only async-signal-safe calls, and a
// close-on-exec report pipe tells "exec failed" (errno) from "ran".

// posix_openpt/grantpt/unlockpt/ptsname are XSI: glibc's g++ defines
// _GNU_SOURCE (and with it everything); other libcs want it asked for.
#ifndef _GNU_SOURCE
#  define _GNU_SOURCE 1
#endif

#include <jaal/meta/target.hpp>
#include "jaal/platform/posix/pty.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if JAAL_OS_LINUX
#  include <sys/syscall.h>
#endif
#if JAAL_OS_APPLE
#  include <libproc.h>   // proc_name, proc_pidinfo: what /proc says on Linux
#endif

extern "C" char** environ;

namespace jaal::platform {

namespace {

error errno_error(const char* what) { return error::from_errno(errno, what); }

void set_cloexec(int fd) noexcept { ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC); }
void set_nonblocking(int fd) noexcept { ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK); }

/// In the forked child: close every fd above stderr but `keep`.
void close_above_stderr(int keep) noexcept {
#if JAAL_OS_LINUX && defined(SYS_close_range)
    if (keep > 3 && ::syscall(SYS_close_range, 3u, static_cast<unsigned>(keep) - 1, 0u) == 0
        && ::syscall(SYS_close_range, static_cast<unsigned>(keep) + 1, ~0u, 0u) == 0)
        return;
    if (keep == 3 && ::syscall(SYS_close_range, 4u, ~0u, 0u) == 0) return;
#endif
    const long top_l = ::sysconf(_SC_OPEN_MAX);
    const int  top   = top_l > 0 && top_l < (1 << 16) ? static_cast<int>(top_l) : (1 << 16);
    for (int fd = 3; fd < top; ++fd)
        if (fd != keep) ::close(fd);
}

/// The report: the middle process says the child's pid (or that its fork
/// failed); the child says errno if exec failed. Close-on-exec, so a
/// successful exec closes it with nothing more said.
struct report {
    int tag = 0;     // 1: pid, 2: fork failed, 3: exec failed
    int value = 0;
};

void say(int fd, int tag, int value) noexcept {
    const report r{tag, value};
    const char* p = reinterpret_cast<const char*>(&r);
    std::size_t left = sizeof r;
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n > 0) { p += n; left -= static_cast<std::size_t>(n); }
        else if (n < 0 && errno == EINTR) continue;
        else return;
    }
}

/// Read one report; false at EOF (the child exec'd) or on error.
bool hear(int fd, report& r) noexcept {
    char* p = reinterpret_cast<char*>(&r);
    std::size_t got = 0;
    while (got < sizeof r) {
        const ssize_t n = ::read(fd, p + got, sizeof r - got);
        if (n > 0) { got += static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

std::string home() {
    if (const char* h = std::getenv("HOME"); h && *h) return h;
    if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_dir) return pw->pw_dir;
    return "/";
}

}  // namespace

// ── the shell, and what a process is called ─────────────────────────────

std::string default_shell() {
    if (const char* s = std::getenv("SHELL"); s && *s) return s;
    if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_shell && *pw->pw_shell) return pw->pw_shell;
    // A static binary can't ask NSS: the file, as most systems keep it.
    std::ifstream f("/etc/passwd");
    const std::string uid = std::to_string(::getuid());
    for (std::string line; std::getline(f, line);) {
        std::string fields[7];
        std::size_t a = 0;
        for (int i = 0; i < 7; ++i) {
            const std::size_t b = i == 6 ? line.size() : line.find(':', a);
            if (b == std::string::npos) break;
            fields[i] = line.substr(a, b - a);
            a = b + 1;
        }
        if (fields[2] == uid && !fields[6].empty()) return fields[6];
    }
    return "/bin/sh";
}

std::string process_name(std::uint64_t id) {
    if (id == 0) return {};
    const auto pid = static_cast<::pid_t>(id);
#if JAAL_OS_APPLE
    char buf[256];
    const int n = ::proc_name(pid, buf, sizeof buf);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
#elif JAAL_OS_LINUX
    std::ifstream f("/proc/" + std::to_string(pid) + "/comm");
    std::string name;
    std::getline(f, name);
    return name;
#else
    (void)pid;
    return {};
#endif
}

std::string process_cwd(std::uint64_t id) {
    if (id == 0) return {};
    const auto pid = static_cast<::pid_t>(id);
#if JAAL_OS_APPLE
    proc_vnodepathinfo vpi{};
    if (::proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &vpi, sizeof vpi) != static_cast<int>(sizeof vpi)) return {};
    return vpi.pvi_cdir.vip_path;
#elif JAAL_OS_LINUX
    char buf[4096];
    const std::string link = "/proc/" + std::to_string(pid) + "/cwd";
    const ssize_t n = ::readlink(link.c_str(), buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
#else
    (void)pid;
    return {};
#endif
}

// ── the pty ─────────────────────────────────────────────────────────────

struct posix_pty::impl {
    int  master = -1;
    ::pid_t pid = -1;      // the session leader (not our child)
    bool hung   = false;

    ~impl() {
        if (pid > 0 && !hung) ::kill(-pid, SIGHUP);
        if (master >= 0) ::close(master);
    }
};

posix_pty::posix_pty() : p_(std::make_unique<impl>()) {}
posix_pty::posix_pty(posix_pty&&) noexcept            = default;
posix_pty& posix_pty::operator=(posix_pty&&) noexcept = default;
posix_pty::~posix_pty()                               = default;

result<posix_pty> posix_pty::spawn(const pty_spec& spec) {
    // ── everything the child needs, before any fork ──────────────────────
    std::vector<std::string> args = spec.argv;
    std::string arg0;
    if (args.empty()) {
        args.push_back(default_shell());
        // A leading '-' makes the shell a login shell, like a fresh terminal.
        const auto slash = args[0].rfind('/');
        arg0 = "-" + args[0].substr(slash == std::string::npos ? 0 : slash + 1);
    }
    const std::string path = args[0];
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    if (!arg0.empty()) argv[0] = arg0.data();
    else if (!spec.arg0.empty()) { arg0 = spec.arg0; argv[0] = arg0.data(); }

    std::vector<std::string> env_store;
    for (char** e = environ; !spec.env_is_complete && e && *e; ++e) {
        const std::string_view kv{*e};
        const auto eq = kv.find('=');
        bool replaced = false;
        for (const auto& [k, v] : spec.env)
            if (eq != std::string_view::npos && kv.substr(0, eq) == k) { replaced = true; break; }
        for (const auto& k : spec.env_without) replaced = replaced || kv.substr(0, eq) == k;
        if (!replaced) env_store.emplace_back(kv);
    }
    for (const auto& [k, v] : spec.env) env_store.push_back(k + "=" + v);
    std::vector<char*> envp;
    envp.reserve(env_store.size() + 1);
    for (auto& e : env_store) envp.push_back(e.data());
    envp.push_back(nullptr);

    const std::string fallback_dir = home();

    // ── the terminal ─────────────────────────────────────────────────────
    const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return std::unexpected(errno_error("posix_pty: posix_openpt"));
    posix_pty self;
    self.p_->master = master;
    set_cloexec(master);
    if (::grantpt(master) != 0 || ::unlockpt(master) != 0)
        return std::unexpected(errno_error("posix_pty: grantpt/unlockpt"));
    char name[256];
#if JAAL_OS_LINUX
    if (::ptsname_r(master, name, sizeof name) != 0) return std::unexpected(errno_error("posix_pty: ptsname_r"));
#else  // (not before fork: nothing else in this process opens ptys concurrently enough to matter)
    const char* pn = ::ptsname(master);
    if (!pn) return std::unexpected(errno_error("posix_pty: ptsname"));
    std::strncpy(name, pn, sizeof name - 1);
    name[sizeof name - 1] = '\0';
#endif
    const int slave = ::open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) return std::unexpected(errno_error("posix_pty: open slave"));
    set_cloexec(slave);
    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(spec.cols > 0 ? spec.cols : 80);
    ws.ws_row = static_cast<unsigned short>(spec.rows > 0 ? spec.rows : 24);
    ::ioctl(master, TIOCSWINSZ, &ws);
#ifdef IUTF8
    // Input is UTF-8: backspace at a line the tty edits (`read`, `cat`) takes a
    // whole character, not its last byte.
    if (termios t{}; ::tcgetattr(slave, &t) == 0) {
        t.c_iflag |= IUTF8;
        (void)::tcsetattr(slave, TCSANOW, &t);
    }
#endif

    int rp[2];
    if (::pipe(rp) != 0) {
        ::close(slave);
        return std::unexpected(errno_error("posix_pty: pipe"));
    }
    set_cloexec(rp[0]);
    set_cloexec(rp[1]);

    const ::pid_t middle = ::fork();
    if (middle < 0) {
        ::close(slave);
        ::close(rp[0]);
        ::close(rp[1]);
        return std::unexpected(errno_error("posix_pty: fork"));
    }
    if (middle == 0) {
        // ── the middle: start the child and leave at once ───────────────
        // (keeps_exit: there is none, this is the child)
        if (!spec.keeps_exit) {
            const ::pid_t child = ::fork();
            if (child < 0) { say(rp[1], 2, errno); ::_exit(0); }
            if (child > 0) { say(rp[1], 1, static_cast<int>(child)); ::_exit(0); }
        }

        // ── the child: a session of its own, the slave its terminal ─────
        ::setsid();
        ::ioctl(slave, TIOCSCTTY, 0);
        ::dup2(slave, 0);
        ::dup2(slave, 1);
        ::dup2(slave, 2);
        if (slave > 2) ::close(slave);
        // Every disposition a host may have changed, back to the default
        // (handlers reset on exec by themselves; SIG_IGN and the mask don't).
        for (int s = 1; s < NSIG; ++s)
            if (s != SIGKILL && s != SIGSTOP) ::signal(s, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        close_above_stderr(rp[1]);
        if (!spec.cwd.empty() && ::chdir(spec.cwd.c_str()) != 0) (void)!::chdir(fallback_dir.c_str());
        environ = envp.data();
        ::execvp(path.c_str(), argv.data());
        say(rp[1], 3, errno);
        ::_exit(127);
    }
    ::close(slave);
    ::close(rp[1]);
    int st = 0;
    if (spec.keeps_exit) {
        self.p_->pid = middle;
    } else {
        while (::waitpid(middle, &st, 0) < 0 && errno == EINTR) {}   // gone at once
        report r{};
        const bool heard = hear(rp[0], r);
        if (!heard || r.tag != 1) {
            ::close(rp[0]);
            const int e = heard ? r.value : EIO;
            return std::unexpected(error::from_errno(e, "posix_pty: fork"));
        }
        self.p_->pid = r.value;
    }
    report after{};
    const bool failed = hear(rp[0], after) && after.tag == 3;
    ::close(rp[0]);
    if (failed) {
        self.p_->hung = true;   // nothing to hang up: it never ran
        if (spec.keeps_exit)
            while (::waitpid(middle, &st, 0) < 0 && errno == EINTR) {}
        return std::unexpected(error::from_errno(after.value, "posix_pty: exec"));
    }
    set_nonblocking(master);
    return self;
}

result<posix_pty> posix_pty::adopt(int master, int pid) {
    if (master < 0) return std::unexpected(error::make(std::errc::bad_file_descriptor, "posix_pty::adopt"));
    posix_pty self;
    self.p_->master = master;
    self.p_->pid = pid;
    set_cloexec(master);
    set_nonblocking(master);
    return self;
}

borrowed_handle posix_pty::output() const noexcept { return borrowed_handle{p_ ? p_->master : -1}; }
borrowed_handle posix_pty::input() const noexcept { return borrowed_handle{p_ ? p_->master : -1}; }

result<std::size_t> posix_pty::read_some(char* buf, std::size_t cap) {
    for (;;) {
        const ssize_t n = ::read(p_->master, buf, cap);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return std::unexpected(error::make(std::errc::operation_would_block, "posix_pty: read"));
        if (errno == EIO) return std::size_t{0};   // Linux: every slave fd closed -- the end
        return std::unexpected(errno_error("posix_pty: read"));
    }
}

result<std::size_t> posix_pty::write_some(const char* buf, std::size_t len) {
    for (;;) {
        const ssize_t n = ::write(p_->master, buf, len);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return std::unexpected(error::make(std::errc::operation_would_block, "posix_pty: write"));
        return std::unexpected(errno_error("posix_pty: write"));
    }
}

result<void> posix_pty::resize(int cols, int rows) {
    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(cols > 0 ? cols : 1);
    ws.ws_row = static_cast<unsigned short>(rows > 0 ? rows : 1);
    if (::ioctl(p_->master, TIOCSWINSZ, &ws) != 0) return std::unexpected(errno_error("posix_pty: TIOCSWINSZ"));
    return {};
}

void posix_pty::hangup() noexcept {
    if (!p_ || p_->pid <= 0 || p_->hung) return;
    ::kill(-p_->pid, SIGHUP);   // the session leader's group: the terminal closing
    p_->hung = true;
}

std::uint64_t posix_pty::id() const noexcept {
    return p_ && p_->pid > 0 ? static_cast<std::uint64_t>(p_->pid) : 0;
}

std::uint64_t posix_pty::foreground() const {
    if (!p_ || p_->master < 0) return 0;
    const ::pid_t g = ::tcgetpgrp(p_->master);
    return g > 0 ? static_cast<std::uint64_t>(g) : 0;
}

int posix_pty::release() noexcept {
    if (!p_) return -1;
    p_->hung = true;   // not ours to hang up any more
    p_->pid = -1;
    return std::exchange(p_->master, -1);
}

}  // namespace jaal::platform
