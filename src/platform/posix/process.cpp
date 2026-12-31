// src/platform/posix/process.cpp — fork, exec, and an exit you can watch.
//
// The child half of a fork is a hostile place: between fork() and exec()
// only async-signal-safe calls are legal, there is no allocation, and a
// failure has nowhere to report to. So the child does the minimum, in a
// fixed order, and reports failure through a close-on-exec pipe: if exec
// succeeds the pipe closes empty, and if it fails the child writes errno and
// _exit()s. The parent reads that pipe to tell "never ran" from "ran and
// failed", which is a distinction the caller can act on and a bare exit code
// cannot express.

#include <jaal/meta/target.hpp>
#include "jaal/platform/posix/process.hpp"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#if JAAL_OS_LINUX
#  include <sys/syscall.h>
#  ifndef SYS_pidfd_send_signal
#    define SYS_pidfd_send_signal 424
#  endif
#  ifndef SYS_pidfd_open
#    define SYS_pidfd_open 434
#  endif
#endif

// POSIX requires the program to declare environ itself; glibc leaks it from
// <unistd.h> under _GNU_SOURCE, macOS and the BSDs do not.
extern "C" char** environ;

namespace jaal::platform {
namespace {

/// In the forked child: close every fd above stderr except `a` and `b`
/// (-1 for none). Async-signal-safe. close_range where the kernel has it,
/// a bounded loop otherwise.
void close_fds_above_stderr(int a, int b) noexcept {
    if (a > b) { const int t = a; a = b; b = t; }   // a <= b; -1 sorts first
#if JAAL_OS_LINUX && defined(SYS_close_range)
    unsigned lo = 3;
    bool ok = true;
    for (int k : {a, b}) {
        if (k < static_cast<int>(lo)) continue;
        if (static_cast<unsigned>(k) > lo)
            ok = ok && ::syscall(SYS_close_range, lo, static_cast<unsigned>(k) - 1, 0u) == 0;
        lo = static_cast<unsigned>(k) + 1;
    }
    ok = ok && ::syscall(SYS_close_range, lo, ~0u, 0u) == 0;
    if (ok) return;
#endif
    const long top_l = ::sysconf(_SC_OPEN_MAX);
    const int  top   = top_l > 0 && top_l < (1 << 16) ? static_cast<int>(top_l) : (1 << 16);
    for (int fd = 3; fd < top; ++fd)
        if (fd != a && fd != b) ::close(fd);
}

/// A pipe as two owned ends, so a half-built spawn cannot leak one.
struct pipe_pair {
    native_handle r = invalid_handle;
    native_handle w = invalid_handle;

    [[nodiscard]] bool open(bool cloexec) {
        int fds[2];
#if JAAL_OS_LINUX
        if (::pipe2(fds, cloexec ? O_CLOEXEC : 0) != 0) return false;
#else
        if (::pipe(fds) != 0) return false;
        if (cloexec) {
            ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        }
#endif
        r = fds[0];
        w = fds[1];
        return true;
    }
    void close_read()  { if (is_valid(r)) { close_handle(r); r = invalid_handle; } }
    void close_write() { if (is_valid(w)) { close_handle(w); w = invalid_handle; } }
    void close_both()  { close_read(); close_write(); }
};

#if JAAL_OS_LINUX
/// In the forked child: every disposition back to the default, async-signal-
/// safe. Linux takes the kernel call directly, because glibc's signal() and
/// sigaction() refuse the signals NPTL reserves for itself (32, 33): a
/// container runtime that hands those over ignored -- seen on GitHub's
/// containers -- left every child of ours with them ignored too.
void default_every_signal() noexcept {
    struct kernel_sigaction {
        void (*handler)(int);
        unsigned long flags;
        void (*restorer)();
        unsigned long mask;
    };
    for (int sig = 1; sig < 65; ++sig) {
        if (sig == SIGKILL || sig == SIGSTOP) continue;
        kernel_sigaction sa{};
        sa.handler = SIG_DFL;
        ::syscall(SYS_rt_sigaction, sig, &sa, nullptr, sizeof sa.mask);
    }
}
#else
void default_every_signal() noexcept {
    for (int sig = 1; sig < NSIG; ++sig)
        if (sig != SIGKILL && sig != SIGSTOP) ::signal(sig, SIG_DFL);
}
#endif

#if JAAL_OS_LINUX
[[nodiscard]] int open_pidfd(::pid_t pid) {
    return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0u));
}

/// Signal through the pidfd. Names THIS child: no pid-reuse race, and no
/// dependence on what a pid means in whatever namespace it came from.
[[nodiscard]] bool signal_via_pidfd(int pidfd, int sig) {
    if (pidfd < 0) return false;
    return ::syscall(SYS_pidfd_send_signal, pidfd, sig, nullptr, 0u) == 0;
}
#endif

/// The exit as a handle, exactly: the LEADER's exit, not "every process
/// that inherited a pipe let go". Linux uses a pidfd when it has one; every
/// other POSIX system (and Linux without pidfd_open: kernel < 5.3, seccomp)
/// uses this, the one portable design. (Off Linux it replaced a "death pipe"
/// the child inherited, which a backgrounded grandchild -- `(sleep 20 &)` --
/// held open: the exit handle then fired only when the grandchild died, and
/// every caller waited out its deadline.)
///
/// A thread blocks in waitid(WNOWAIT) on this one pid and then writes a
/// byte to a pipe. That keeps every property a pidfd has:
///   * exact: waitid names the leader, so a grandchild still holding the
///     output pipe can't hold the exit back
///   * level-triggered: nobody reads the byte, so it stays readable
///   * WNOWAIT leaves the child waitable, so reap() still gets the status;
///     reap() only calls waitpid once the event fired, so the pid can't be
///     freed and reused while the watcher still waits on it
///
/// Ownership of the reap: the process object reaps, unless it is destroyed
/// first. Either way it tells the watcher through `gone`: a byte means "I
/// reaped it", EOF means "I let go, you reap it". So exactly one side calls
/// waitpid, and only after the exit, so the pid is never freed under a
/// watcher still waiting on it.
///
/// Returns our read end and the "gone" write end, or {-1,-1}.
struct exit_watch { int ev = -1; int gone = -1; };
/// A channel for the watcher that can NEVER raise SIGPIPE: a socketpair,
/// written with send(MSG_NOSIGNAL) where the OS has it (Linux) and with
/// SO_NOSIGPIPE set on the socket where it has that instead (macOS, BSDs).
/// A plain pipe raises SIGPIPE on a write after its reader closed (the owner
/// destroyed first); blocking the signal in the writing thread does not
/// help on macOS -- a thread-pending SIGPIPE left when the detached thread
/// ends is re-delivered to the PROCESS, which then dies at its next fork.
[[nodiscard]] bool quiet_channel(int fds[2]) {
#if JAAL_OS_LINUX
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return false;
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return false;
    for (int i = 0; i < 2; ++i) {
        ::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        const int one = 1;
        (void)::setsockopt(fds[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    return true;
}
/// One byte down a quiet channel: EPIPE, never a signal.
void quiet_write(int fd) {
    const char one = 1;
#if JAAL_OS_LINUX
    while (::send(fd, &one, 1, MSG_NOSIGNAL) < 0 && errno == EINTR) {}
#else
    while (::write(fd, &one, 1) < 0 && errno == EINTR) {}
#endif
}
[[nodiscard]] exit_watch start_exit_watcher(::pid_t pid) {
    exit_watch w;
    int ev[2] = {-1, -1}, gone[2] = {-1, -1};
    if (!quiet_channel(ev)) return w;
    if (!quiet_channel(gone)) { ::close(ev[0]); ::close(ev[1]); return w; }
    ::fcntl(ev[0], F_SETFL, O_NONBLOCK);
    try {
        // Detached on purpose: it ends when the child does, and a destructor
        // that joined it could hang on a child that won't die.
        std::thread([pid, ev_theirs = ev[1], gone_r = gone[0]] {
            siginfo_t si{};
            while (::waitid(P_PID, static_cast<id_t>(pid), &si, WEXITED | WNOWAIT) < 0
                   && errno == EINTR) {}
            // Fired on ECHILD too: whatever happened, nobody can wait for it
            // now, and a handle that never fires is the bug this replaces.
            quiet_write(ev_theirs);
            ::close(ev_theirs);
            // Now the owner may reap. If it already let go, nobody will:
            // the zombie is ours to collect. Wait for the owner to decide.
            pollfd pfd{gone_r, POLLIN, 0};
            while (::poll(&pfd, 1, -1) < 0 && errno == EINTR) {}
            char b = 0;
            const auto n = ::read(gone_r, &b, 1);
            ::close(gone_r);
            if (n == 0) {   // EOF: owner destroyed without reaping
                int st = 0;
                while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            }               // a byte: the owner reaped it
        }).detach();
    } catch (...) {
        for (int fd : {ev[0], ev[1], gone[0], gone[1]}) ::close(fd);
        return w;
    }
    w.ev = ev[0];
    w.gone = gone[1];
    return w;
}

/// Has the watcher seen the exit? Non-blocking.
[[nodiscard]] bool watcher_fired(int fd) {
    pollfd pfd{fd, POLLIN, 0};
    return ::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN);
}

/// A spec's argv and environment as exec wants them, built BEFORE fork: the
/// child cannot allocate. Mutable copies rather than casting away const on
/// the caller's strings -- execvp takes char* for historical reasons, not
/// because it writes.
class exec_image {
public:
    explicit exec_image(const process_spec& spec) : args_(spec.argv) {
        argv_.reserve(args_.size() + 1);
        for (auto& a : args_) argv_.push_back(a.data());
        argv_.push_back(nullptr);
        if (spec.env.empty() && !spec.env_is_complete) return;   // ours, as it is
        // spec.env layers on top: a name it sets REPLACES the parent's. Both
        // in the block would leave it to the child which one it reads
        // (getenv takes the first -- the parent's -- most shells the last).
        if (!spec.env_is_complete)
            for (char** e = environ; e && *e; ++e) {
                const std::string_view kv{*e};
                const std::string_view name = kv.substr(0, kv.find('='));
                bool set = false;
                for (const auto& [k, v] : spec.env) set = set || k == name;
                if (!set) vars_.emplace_back(kv);
            }
        for (const auto& [k, v] : spec.env) vars_.push_back(k + "=" + v);
        envp_.reserve(vars_.size() + 1);
        for (auto& e : vars_) envp_.push_back(e.data());
        envp_.push_back(nullptr);
    }
    exec_image(const exec_image&)            = delete;
    exec_image& operator=(const exec_image&) = delete;

    /// In the forked child: become it. Returns only on failure (errno says).
    void run() noexcept {
        if (envp_.empty()) { ::execvp(argv_[0], argv_.data()); return; }
#if JAAL_OS_LINUX
        ::execvpe(argv_[0], argv_.data(), envp_.data());
#else
        // No execvpe off glibc. Swapping environ is a single pointer
        // store -- async-signal-safe -- and execvp both searches PATH
        // and hands the new environment to the program. PATH lookup
        // then uses the child's PATH, same as execvpe on glibc.
        environ = envp_.data();
        ::execvp(argv_[0], argv_.data());
#endif
    }

private:
    std::vector<std::string> args_, vars_;
    std::vector<char*>       argv_, envp_;
};

/// In the forked child: every signal at its default and none blocked. exec
/// keeps SIG_IGN and the blocked set, and a host's threads routinely block or
/// ignore signals (SIGPIPE, SIGINT while a foreground command runs).
/// Inheriting them makes a child that Ctrl-C cannot stop, or one that writes
/// into a closed pipe forever instead of dying.
void clean_signals() noexcept {
    default_every_signal();
    sigset_t none;
    sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
}

/// Write all of `n` bytes, retrying EINTR. Async-signal-safe: no allocation,
/// no stdio.
void write_all(int fd, const void* buf, std::size_t n) {
    const auto* p = static_cast<const char*>(buf);
    while (n > 0) {
        const auto w = ::write(fd, p, n);
        if (w > 0) { p += w; n -= static_cast<std::size_t>(w); continue; }
        if (w < 0 && errno == EINTR) continue;
        return;
    }
}

}  // namespace

struct posix_process::impl {
    ::pid_t pid = -1;

    pipe_pair out;       ///< child stdout (we hold the read end)
    pipe_pair err;       ///< child stderr
    pipe_pair in;        ///< child stdin (we hold the write end)

    native_handle pidfd = invalid_handle;   ///< Linux: the exit as a pidfd
    /// Without a pidfd (every other POSIX system; old Linux): the pipe the
    /// exit watcher writes, and the pipe that tells it who reaps (a byte:
    /// we did; EOF: it must).
    native_handle exit_ev   = invalid_handle;
    native_handle exit_gone = invalid_handle;

    bool        merged     = false;
    /// Only meaningful for an adopted child, where the caller asserts it.
    /// For one we forked we ASK instead -- see leads_own_group().
    bool        claimed_group = false;
    bool        adopted       = false;
    bool        reaped     = false;
    bool        outlives   = false;   ///< dropped, it goes on (process_spec::outlives)
    bool        exit_exact = false;
    exit_status status{};

    ~impl() {
        out.close_both();
        err.close_both();
        in.close_both();
        // A child we never reaped would become a zombie held by this
        // process for its lifetime. Best effort: ask it to go, then reap
        // without blocking. We do NOT wait — a destructor that can hang is
        // worse than a zombie. The pidfd is closed only after: signalling a
        // closed fd number could hit whatever another thread opened there.
        if (pid > 0 && !reaped && outlives) {
            int st = 0;
            if (!is_valid(exit_gone)) ::waitpid(pid, &st, WNOHANG);
        } else if (pid > 0 && !reaped) {
            if (leads_own_group()) ::kill(-pid, SIGKILL);
#if JAAL_OS_LINUX
            if (!signal_via_pidfd(pidfd, SIGKILL)) ::kill(pid, SIGKILL);
#else
            ::kill(pid, SIGKILL);
#endif
            // A watcher waits on this pid with WNOWAIT and reaps it itself
            // once we let go (the exit_gone EOF below), so we must not: a
            // reap here would free the number while it still waits on it.
            int st = 0;
            if (!is_valid(exit_gone)) {
#if JAAL_OS_LINUX
                // Killed is not dead yet: reaping at once finds it running and
                // leaves the zombie this was written to prevent. Its pidfd
                // reads ready the moment it has died -- microseconds for a
                // SIGKILL; bounded, for a process the kernel cannot end.
                if (is_valid(pidfd)) {
                    pollfd p{static_cast<int>(pidfd), POLLIN, 0};
                    int r;
                    do r = ::poll(&p, 1, 100); while (r < 0 && errno == EINTR);
                }
#endif
                ::waitpid(pid, &st, WNOHANG);
            }
        }
        if (is_valid(pidfd)) close_handle(pidfd);
        if (is_valid(exit_ev)) close_handle(exit_ev);
        // Last: EOF on this hands any unreaped zombie to the watcher.
        if (is_valid(exit_gone)) close_handle(exit_gone);
    }

    /// Asked, not remembered: setsid() fails when the caller already leads a
    /// group, so storing the request would claim a group we may not lead and
    /// kill(-pid) would signal a stranger.
    [[nodiscard]] bool leads_own_group() const {
        if (pid <= 0) return false;
        if (adopted) return claimed_group;   // we did not fork it; take the word
        return ::getpgid(pid) == pid;
    }

    [[nodiscard]] native_handle exit_fd() const {
        if (is_valid(pidfd)) return pidfd;
        return exit_ev;
    }

    /// Make the exit watchable, exactly: the pidfd where Linux gives one,
    /// else the watcher (every other POSIX system). False only when neither
    /// could be had.
    [[nodiscard]] bool watch_exit(int given_pidfd) {
#if JAAL_OS_LINUX
        pidfd = given_pidfd >= 0 ? given_pidfd : open_pidfd(pid);
#else
        if (given_pidfd >= 0) close_handle(given_pidfd);   // no pidfds here
#endif
        if (!is_valid(pidfd)) {
            const auto w = start_exit_watcher(pid);
            exit_ev   = w.ev;
            exit_gone = w.gone;
        }
        // Both mean "the leader ended", not "the tree let go".
        exit_exact = is_valid(pidfd) || is_valid(exit_ev);
        return exit_exact;
    }

    /// We reaped it: tell the watcher, so it doesn't reap a reused pid.
    void reaped_by_us() {
        if (!is_valid(exit_gone)) return;
        quiet_write(exit_gone);
        close_handle(exit_gone);
        exit_gone = invalid_handle;
    }
};

posix_process::posix_process() : p_(std::make_unique<impl>()) {}
posix_process::posix_process(posix_process&&) noexcept            = default;
posix_process& posix_process::operator=(posix_process&&) noexcept = default;
posix_process::~posix_process()                                   = default;

result<posix_process> posix_process::spawn(const process_spec& spec) {
    if (spec.argv.empty())
        return std::unexpected(error::make(std::errc::invalid_argument,
                                           "posix_process: empty argv"));

    posix_process self;
    auto& s = *self.p_;
    s.merged = spec.merge_stderr;
    s.outlives = spec.outlives;

    const bool want_out = spec.stdout_to == stream_to::pipe;
    const bool want_err = spec.stderr_to == stream_to::pipe && !s.merged;
    const bool want_in  = spec.stdin_from == stream_to::pipe;

    // Our ends are close-on-exec so the child never inherits them; the
    // child's ends are dup2'd into place and therefore survive deliberately.
    if (want_out && !s.out.open(true))
        return std::unexpected(error::from_errno(errno, "posix_process: pipe"));
    if (want_err && !s.err.open(true))
        return std::unexpected(error::from_errno(errno, "posix_process: pipe"));
    if (want_in && !s.in.open(true))
        return std::unexpected(error::from_errno(errno, "posix_process: pipe"));

    // The exec-failure channel: closed-empty on success, carries errno on
    // failure. CLOEXEC is what makes "closed empty" mean "exec happened".
    pipe_pair report;
    if (!report.open(true))
        return std::unexpected(error::from_errno(errno, "posix_process: pipe"));


    exec_image image{spec};
    const char* cwd = spec.cwd.empty() ? nullptr : spec.cwd.c_str();

    const ::pid_t pid = ::fork();
    if (pid < 0) {
        report.close_both();
        return std::unexpected(error::from_errno(errno, "posix_process: fork"));
    }

    if (pid == 0) {
        // ── child: async-signal-safe only from here ──────────────────────
        const auto die = [&](int e) {
            write_all(report.w, &e, sizeof e);
            ::_exit(127);
        };

        if (spec.new_session && ::setsid() < 0) { /* not fatal */ }
        if (cwd && ::chdir(cwd) != 0) die(errno);

        const int devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);

        if (want_in)                       { if (::dup2(s.in.r, 0) < 0) die(errno); }
        else if (spec.stdin_from == stream_to::null && devnull >= 0)
                                           { ::dup2(devnull, 0); }

        if (want_out)                      { if (::dup2(s.out.w, 1) < 0) die(errno); }
        else if (spec.stdout_to == stream_to::null && devnull >= 0)
                                           { ::dup2(devnull, 1); }

        if (s.merged && want_out)          { if (::dup2(1, 2) < 0) die(errno); }
        else if (want_err)                 { if (::dup2(s.err.w, 2) < 0) die(errno); }
        else if (spec.stderr_to == stream_to::null && devnull >= 0)
                                           { ::dup2(devnull, 2); }

        clean_signals();

        // Close everything above stderr. A descriptor the parent opened
        // without O_CLOEXEC (a log, a credential store, another library's
        // socket) would otherwise reach the program. One is kept: the report
        // pipe (close-on-exec, so a failed exec can still say why).
        {
            close_fds_above_stderr(report.w, -1);
        }

        image.run();
        die(errno);
    }

    // ── parent ──────────────────────────────────────────────────────────
    s.pid = pid;
    report.close_write();          // so our read sees EOF when exec succeeds
    s.out.close_write();
    s.err.close_write();
    s.in.close_read();

    // Did exec happen? Empty ⇒ yes. errno ⇒ it never ran.
    int child_errno = 0;
    for (;;) {
        const auto n = ::read(report.r, &child_errno, sizeof child_errno);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) child_errno = 0;   // EOF: exec succeeded
        break;
    }
    report.close_read();

    if (child_errno != 0) {
        int st = 0;
        ::waitpid(pid, &st, 0);        // it already _exit()ed; no hang
        s.reaped = true;
        s.pid    = -1;
        return std::unexpected(error::from_errno(child_errno,
                                                 "posix_process: exec"));
    }

    // Only now, with exec confirmed: a watcher started earlier would race
    // the failed-exec reap above for the same pid.
    const bool watched = s.watch_exit(-1);
    if (!watched) {
        // Never hand back a child whose exit can't be observed: every caller
        // would wait for it until a deadline, or forever. ~impl kills it.
        return std::unexpected(error::make(
            std::errc::resource_unavailable_try_again,
            "posix_process: no way to watch the child's exit"));
    }

    // Non-blocking reads: a drain must never block past what is there.
    if (is_valid(s.out.r)) ::fcntl(s.out.r, F_SETFL, O_NONBLOCK);
    if (is_valid(s.err.r)) ::fcntl(s.err.r, F_SETFL, O_NONBLOCK);

    return self;
}

result<posix_process> posix_process::adopt(adopted_child c) {
    if (c.pid <= 0) {
        // Close what we were handed anyway: the caller passed ownership, and
        // leaking on the error path is how a refusal becomes a leak.
        for (int fd : {c.pidfd, c.stdout_fd, c.stderr_fd, c.stdin_fd})
            if (fd >= 0) close_handle(fd);
        return std::unexpected(error::make(std::errc::invalid_argument,
                                           "posix_process::adopt: no pid"));
    }

    posix_process self;
    auto& s = *self.p_;
    s.pid           = c.pid;
    s.merged        = c.merged;
    s.claimed_group = c.leads_own_group;
    s.adopted       = true;
    s.out.r  = c.stdout_fd;
    s.err.r  = c.merged ? invalid_handle : c.stderr_fd;
    s.in.w   = c.stdin_fd;

    // Prefer the spawner's pidfd (Linux); open one, or start a watcher.
    // All three name THIS child and survive pid reuse, which matters more
    // here than for our own fork(): an adopted pid came from code we did not
    // write. (The watcher works because a spawner that forks or clones hands
    // us its own child, which waitid can wait for.)
    const bool watched = s.watch_exit(c.pidfd);

    if (!watched) {
        // No watchable exit (no pidfd, and no thread for a watcher). Refuse
        // rather than hand back a
        // process whose exit_handle() never fires -- a caller waiting on it
        // would hang forever, which is worse than a clear failure here.
        return std::unexpected(error::make(
            std::errc::not_supported,
            "posix_process::adopt: the exit is not watchable"));
    }

    if (is_valid(s.out.r)) ::fcntl(s.out.r, F_SETFL, O_NONBLOCK);
    if (is_valid(s.err.r)) ::fcntl(s.err.r, F_SETFL, O_NONBLOCK);
    return self;
}

borrowed_handle posix_process::exit_handle() const {
    return borrowed_handle{p_->exit_fd()};
}

std::optional<borrowed_handle> posix_process::stdout_handle() const {
    if (!is_valid(p_->out.r)) return std::nullopt;
    return borrowed_handle{p_->out.r};
}

std::optional<borrowed_handle> posix_process::stderr_handle() const {
    if (p_->merged || !is_valid(p_->err.r)) return std::nullopt;
    return borrowed_handle{p_->err.r};
}

std::optional<borrowed_handle> posix_process::stdin_handle() const {
    if (!is_valid(p_->in.w)) return std::nullopt;
    return borrowed_handle{p_->in.w};
}

void posix_process::close_stdin() noexcept { p_->in.close_write(); }

result<void> posix_process::stop(stop_mode mode, stop_scope scope) {
    if (p_->pid <= 0 || p_->reaped) return {};   // already gone: not an error
    const int sig = (mode == stop_mode::graceful) ? SIGTERM : SIGKILL;

    // Signalling does not require anyone to be draining: a full pipe blocks
    // the CHILD's write, not our kill.
    // The group, but only when we KNOW the pid leads one here. For an
    // adopted child from a PID namespace the number means something else on
    // this host, and kill(-n) would signal a stranger.
    if (scope == stop_scope::tree && p_->leads_own_group()) {
        if (::kill(-p_->pid, sig) == 0) return {};
        if (errno != ESRCH)
            return std::unexpected(error::from_errno(errno, "posix_process: killpg"));
    }
#if JAAL_OS_LINUX
    // Preferred for the leader: unambiguous, and correct across namespaces.
    if (signal_via_pidfd(p_->pidfd, sig)) return {};
#endif
    if (::kill(p_->pid, sig) != 0 && errno != ESRCH)
        return std::unexpected(error::from_errno(errno, "posix_process: kill"));
    return {};
}

result<exit_status> posix_process::reap() {
    if (p_->reaped) return p_->status;
    if (p_->pid <= 0)
        return std::unexpected(error::make(std::errc::no_such_process,
                                           "posix_process: nothing to reap"));
    int st = 0;
    // With a watcher, the pid may only be reaped once it has seen the exit:
    // reaping first frees the pid while the watcher still waits on it, and a
    // new process could take the number. Before that, the child is running.
    // Once it fired, waitid(WNOWAIT) has already seen the child waitable, so
    // the reap below cannot miss it (the old death pipe fired BEFORE that and
    // needed a blocking reap). A pidfd likewise fires only once waitable.
    if (!is_valid(p_->pidfd) && is_valid(p_->exit_ev) && !watcher_fired(p_->exit_ev))
        return std::unexpected(error::make(std::errc::operation_would_block,
                                           "posix_process: still running"));
    const int flags = WNOHANG;
    for (;;) {
        const auto r = ::waitpid(p_->pid, &st, flags);
        if (r < 0 && errno == EINTR) continue;
        if (r == 0)
            return std::unexpected(error::make(std::errc::operation_would_block,
                                               "posix_process: still running"));
        if (r < 0)
            return std::unexpected(error::from_errno(errno, "posix_process: waitpid"));
        break;
    }
    if (WIFEXITED(st))
        p_->status = exit_status{exit_status::kind::exited, WEXITSTATUS(st)};
    else if (WIFSIGNALED(st))
        p_->status = exit_status{exit_status::kind::signalled, WTERMSIG(st)};
    p_->reaped = true;
    p_->reaped_by_us();
    return p_->status;
}

result<std::uint64_t> start_detached(const process_spec& spec) {
    if (spec.argv.empty() || spec.argv[0].empty())
        return std::unexpected(error::make(std::errc::invalid_argument, "start_detached: no program"));
    exec_image image{spec};
    const char* cwd = spec.cwd.empty() ? nullptr : spec.cwd.c_str();
    // What the child says before it is the program: its pid, then the errno
    // that stopped it. The exec closes the pipe: the pid alone means it runs.
    pipe_pair report;
    if (!report.open(true)) return std::unexpected(error::from_errno(errno, "start_detached: pipe"));
    const ::pid_t mid = ::fork();
    if (mid < 0) {
        const int e = errno;
        report.close_both();
        return std::unexpected(error::from_errno(e, "start_detached: fork"));
    }
    if (mid == 0) {
        // ── child: async-signal-safe only from here ──────────────────────
        ::setsid();
        const ::pid_t child = ::fork();
        if (child != 0) {   // between: gone at once, so init adopts the program
            if (child < 0) {
                const int said[2] = {-1, errno};
                write_all(report.w, said, sizeof said);
            }
            ::_exit(0);
        }
        const int me = static_cast<int>(::getpid());
        write_all(report.w, &me, sizeof me);
        const auto die = [&](int e) {
            write_all(report.w, &e, sizeof e);
            ::_exit(127);
        };
        if (cwd && ::chdir(cwd) != 0) die(errno);
        const int devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        const stream_to to[3] = {spec.stdin_from, spec.stdout_to, spec.stderr_to};
        for (int k = 0; k < 3; ++k)
            if (to[k] != stream_to::inherit && devnull >= 0) ::dup2(devnull, k);
        clean_signals();
        close_fds_above_stderr(report.w, -1);
        image.run();
        die(errno);
    }
    report.close_write();
    int st = 0;
    while (::waitpid(mid, &st, 0) < 0 && errno == EINTR) {}   // it leaves at once
    int         said[2] = {-1, 0};   // pid, errno
    std::size_t got     = 0;
    while (got < sizeof said) {
        const auto n = ::read(report.r, reinterpret_cast<char*>(said) + got, sizeof said - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    report.close_both();
    if (got == sizeof said) return std::unexpected(error::from_errno(said[1], "start_detached: exec"));
    if (got < sizeof said[0] || said[0] <= 0)
        return std::unexpected(error::make(std::errc::resource_unavailable_try_again, "start_detached: fork"));
    return static_cast<std::uint64_t>(said[0]);
}

result<std::uint64_t> start_child(const process_spec& spec, const given_streams& streams) {
    if (spec.argv.empty() || spec.argv[0].empty())
        return std::unexpected(error::make(std::errc::invalid_argument, "start_child: no program"));
    exec_image image{spec};
    const char* cwd = spec.cwd.empty() ? nullptr : spec.cwd.c_str();
    pipe_pair report;   // empty at its end: it runs; an errno: why it does not
    if (!report.open(true)) return std::unexpected(error::from_errno(errno, "start_child: pipe"));
    const ::pid_t pid = ::fork();
    if (pid < 0) {
        const int e = errno;
        report.close_both();
        return std::unexpected(error::from_errno(e, "start_child: fork"));
    }
    if (pid == 0) {
        // ── child: async-signal-safe only from here ──────────────────────
        const auto die = [&](int e) {
            write_all(report.w, &e, sizeof e);
            ::_exit(127);
        };
        if (spec.new_session) ::setsid();
        if (cwd && ::chdir(cwd) != 0) die(errno);
        const int       devnull  = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        const stream_to to[3]    = {spec.stdin_from, spec.stdout_to, spec.stderr_to};
        int             given[3] = {streams.in, streams.out, streams.err};
        // One of them may be 0, 1 or 2 itself (a parent with those closed):
        // out of the way first, or putting one in place overwrites another.
        for (int& fd : given)
            if (fd >= 0 && fd <= 2 && (fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 3)) < 0) die(errno);
        for (int k = 0; k < 3; ++k) {
            const int from = given[k] >= 0 ? given[k] : to[k] != stream_to::inherit ? devnull : -1;
            if (from >= 0 && ::dup2(from, k) < 0) die(errno);
        }
        clean_signals();
        if (!streams.others_too) close_fds_above_stderr(report.w, -1);
        image.run();
        die(errno);
    }
    report.close_write();
    int     e = 0;
    ssize_t n;
    do n = ::read(report.r, &e, sizeof e);
    while (n < 0 && errno == EINTR);
    report.close_both();
    if (n == static_cast<ssize_t>(sizeof e)) {
        (void)wait_child(static_cast<std::uint64_t>(pid));   // it has left already
        return std::unexpected(error::from_errno(e, "start_child: exec"));
    }
    return static_cast<std::uint64_t>(pid);
}

result<std::uint64_t> start_copy(const std::function<int()>& body) {
    std::fflush(nullptr);   // what is buffered is written once, by this one
    const ::pid_t pid = ::fork();
    if (pid < 0) return std::unexpected(error::from_errno(errno, "start_copy: fork"));
    if (pid == 0) {
        int code = 1;
        try {
            code = body();
        } catch (...) {   // (nobody above it in this copy may run)
        }
        ::_exit(code);
    }
    return static_cast<std::uint64_t>(pid);
}

namespace {
result<exit_status> child_end(std::uint64_t id, int flags) {
    const auto pid = static_cast<::pid_t>(id);
    if (pid <= 0) return std::unexpected(error::make(std::errc::no_child_process, "reap_child"));   // (0, -1: any child)
    int st = 0;
    ::pid_t r;
    do r = ::waitpid(pid, &st, flags);
    while (r < 0 && errno == EINTR);
    if (r < 0) return std::unexpected(error::from_errno(errno, "reap_child: waitpid"));
    if (r == 0) return std::unexpected(error::make(std::errc::operation_would_block, "reap_child"));
    if (WIFSIGNALED(st)) return exit_status{exit_status::kind::signalled, WTERMSIG(st)};
    return exit_status{exit_status::kind::exited, WEXITSTATUS(st)};
}
}  // namespace

result<exit_status> reap_child(std::uint64_t id) { return child_end(id, WNOHANG); }
result<exit_status> wait_child(std::uint64_t id) { return child_end(id, 0); }
result<exit_status> end_child(std::uint64_t id) {
    signal_child(id, child_signal::kill);
    return wait_child(id);
}

void signal_child(std::uint64_t id, child_signal what, stop_scope scope) noexcept {
    const auto pid = static_cast<::pid_t>(id);
    if (pid <= 1) return;   // (-1: everyone; 0: our own group)
    int sig = SIGKILL;
    switch (what) {
        case child_signal::hang_up:   sig = SIGHUP; break;
        case child_signal::go_on:     sig = SIGCONT; break;
        case child_signal::terminate: sig = SIGTERM; break;
        case child_signal::kill:      break;
    }
    (void)::kill(scope == stop_scope::tree ? -pid : pid, sig);
}

bool posix_process::tree_is_exact() const noexcept { return false; }
bool posix_process::exit_is_exact() const noexcept { return p_->exit_exact; }
std::uint64_t posix_process::id() const noexcept {
    return static_cast<std::uint64_t>(p_->pid);
}

}  // namespace jaal::platform
