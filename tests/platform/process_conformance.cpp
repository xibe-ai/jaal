// tests/platform/process_conformance.cpp — one suite, every process backend.
//
// Each check is a template over a Process backend plus a fixture that knows
// how to make a child behave (a sim fixture scripts it; a real one spawns a
// shell). A backend is correct when it passes all of them; a new backend is
// added by instantiating the suite for it in main().
//
// The checks are the ORDERING RULES from platform/process.hpp, made
// executable. Prose in a header is a rule nobody can run.
//
//   1. exit readiness observed LATE is not lost (level-triggered)
//   2. exit readiness is idempotent: looking twice says the same thing
//   3. output written before the exit is readable AFTER the exit
//   4. stop() works with a full pipe and nobody draining
//   5. reap() before the end reports would_block, it does not block
//   6. exited(code) and signalled(sig) stay distinguishable
//   7. merge_stderr means ONE stream, not two handles onto one pipe
//   8. spawn+reap leaks no descriptors
//   9. stop() on an already-ended child is a no-op, not an error
//  10. a backend that cannot stop a real tree SAYS SO (tree_is_exact)
//
// Checks 1-9 are facts about a program's observable behaviour and every
// backend must pass them. Check 10 is about the kernel, and a backend that
// answers false is not failing — it is being honest, and the suite records
// which guarantee it actually has.
//
// The handles under test are real, so the reactor under test is real too:
// these checks go through poll_reactor exactly as a host would. A sim
// backend that invented its own readiness would agree with itself and prove
// nothing.

#include <jaal/meta/target.hpp>
#include <jaal/platform/concepts.hpp>
#include <jaal/platform/process.hpp>
#include <jaal/platform/session.hpp>
#if !JAAL_OS_WINDOWS
#  include <jaal/platform/sim/process.hpp>
#endif

#if JAAL_OS_WINDOWS
#  include <windows.h>
#  include <jaal/platform/windows/process.hpp>
#  include <jaal/platform/windows/wait_reactor.hpp>
#else
#  include <jaal/platform/posix/process.hpp>
#endif

#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if !JAAL_OS_WINDOWS
#  include <dirent.h>
#  include <jaal/platform/posix/poll_reactor.hpp>
#  include <csignal>
#  include <fcntl.h>
#  include <pthread.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#if JAAL_OS_LINUX
#  include <sys/syscall.h>
#  ifndef SYS_pidfd_open
#    define SYS_pidfd_open 434
#  endif
#endif

using namespace std::chrono_literals;
namespace pf = jaal::platform;

namespace {

#if JAAL_OS_WINDOWS
using native_reactor = pf::wait_reactor;
#else
using native_reactor = pf::poll_reactor;
#endif

// Defined with the helpers below; the real fixtures need it to wait.
template <pf::Reactor R>
bool readable_now(pf::borrowed_handle h);

// ── fixtures ────────────────────────────────────────────────────────────
//
// What a fixture owes the suite: a child that does a known thing, and a way
// to move it forward. "Forward" is a step for a scripted child and a short
// wait for a real one, which is the only place the two differ.

#if !JAAL_OS_WINDOWS
struct sim_fixture {
    using process = pf::sim_process;
    static constexpr const char* name = "sim_process";

    /// The script IS the argv, so a sim child is spawned exactly the way a
    /// real one is: by naming the program you want.
    static pf::process_spec script(std::vector<std::string> steps) {
        pf::process_spec s;
        s.argv = {"sim"};
        s.argv.insert(s.argv.end(), steps.begin(), steps.end());
        return s;
    }

    /// Emits `bytes`, then exits `code`.
    static process writes_then_exits(std::string bytes, int code) {
        return process::spawn(script({"out:" + bytes,
                                      "exit:" + std::to_string(code)})).value();
    }

    /// Fills its stdout pipe and then keeps running.
    static process fills_pipe_and_runs() {
        return process::spawn(script({"fill"})).value();
    }

    /// Runs forever, says nothing.
    static process runs_silently() {
        return process::spawn(script({})).value();
    }

    static process merged_streams() {
        auto spec = script({"err:to-stderr", "exit"});
        spec.merge_stderr = true;
        return process::spawn(spec).value();
    }

    /// Move the child forward by one observable action.
    static void advance(process& p) { p.step(); }
    static void run_out(process& p) { p.run_to_completion(); }
};
#endif

#if !JAAL_OS_WINDOWS
/// The same children, as real programs.
///
/// "Forward" is a short wait rather than a step: a real child runs on the
/// scheduler's terms, so the fixture waits for the thing the check is about
/// instead of pretending it can single-step the kernel. That is the ONLY
/// difference between the two fixtures, which is the point -- every check
/// below is written once and means the same thing on both.
struct posix_fixture {
    using process = pf::posix_process;
    static constexpr const char* name = "posix_process";

    static pf::process_spec sh(std::string script) {
        pf::process_spec s;
        s.argv = {"/bin/sh", "-c", std::move(script)};
        return s;
    }

    static process writes_then_exits(std::string bytes, int code) {
        return process::spawn(sh("printf '%s' \"" + bytes + "\"; exit "
                                 + std::to_string(code))).value();
    }

    static process fills_pipe_and_runs() {
        // Write far more than any pipe buffer, then idle. The write blocks
        // once the pipe is full, which is exactly the state under test.
        return process::spawn(sh("yes 2>/dev/null | head -c 10000000; sleep 30")).value();
    }

    static process runs_silently() { return process::spawn(sh("sleep 30")).value(); }

    static process merged_streams() {
        auto spec = sh("printf 'to-stderr' 1>&2");
        spec.merge_stderr = true;
        return process::spawn(spec).value();
    }

    /// Wait until it has ended, bounded. A check that needs the child to be
    /// finished says so by calling this; nothing here sleeps blindly.
    static void run_out(process& p) {
        for (int i = 0; i < 400; ++i) {
            if (readable_now<native_reactor>(p.exit_handle())) return;
            ::usleep(5000);
        }
    }
    static void advance(process& p) { ::usleep(50000); (void)p; }
};
#endif

#if JAAL_OS_WINDOWS
/// The same children on Windows, through cmd.exe.
struct windows_fixture {
    using process = pf::windows_process;
    static constexpr const char* name = "windows_process";

    static pf::process_spec cmd(std::string script) {
        pf::process_spec s;
        s.argv = {"cmd.exe", "/d", "/c", std::move(script)};
        return s;
    }

    static process writes_then_exits(std::string bytes, int code) {
        // `<nul set /p =x` prints x with no newline.
        std::string s = bytes.empty() ? std::string{}
                                      : "<nul set /p =" + bytes + "& ";
        return process::spawn(cmd(s + "exit /b " + std::to_string(code))).value();
    }

    static process fills_pipe_and_runs() {
        // Far more than the 64 KiB pipe, then idle.
        return process::spawn(cmd(
            "for /l %i in (1,1,20000) do @echo xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
            " & ping -n 30 127.0.0.1 >nul")).value();
    }

    static process runs_silently() {
        return process::spawn(cmd("ping -n 30 127.0.0.1 >nul")).value();
    }

    static process merged_streams() {
        // Redirect first: `... =x 1>&2` would print "x ".
        auto spec = cmd("1>&2 <nul set /p =to-stderr");
        spec.merge_stderr = true;
        return process::spawn(spec).value();
    }

    static void run_out(process& p) {
        for (int i = 0; i < 400; ++i) {
            if (readable_now<native_reactor>(p.exit_handle())) return;
            std::this_thread::sleep_for(5ms);
        }
    }
    static void advance(process& p) { std::this_thread::sleep_for(200ms); (void)p; }
};
#endif

// ── helpers ─────────────────────────────────────────────────────────────

/// Is this handle readable right now, through a real reactor?
template <pf::Reactor R>
bool readable_now(pf::borrowed_handle h) {
    auto r = R::create().value();
    auto reg = r.watch(h.get(), pf::interest::read, 7);
    if (!reg) return false;
    auto res = r.wait(0ms);          // poll, never block
    if (!res || res->timeout) return false;
    for (std::uint8_t i = 0; i < res->count; ++i)
        if (res->ready[i].token == 7)
            return res->ready[i].readable || res->ready[i].hangup;
    return false;
}

#if JAAL_OS_WINDOWS
std::string drain(pf::borrowed_handle h) {
    std::string out;
    char buf[1024];
    for (;;) {
        bool eof = false;
        const auto n = pf::read_some(h, buf, sizeof buf, eof);
        if (n > 0) { out.append(buf, n); continue; }
        break;
    }
    return out;
}

int open_fd_count() { return -1; }   // no /proc: the leak check skips itself
#else
std::string drain(pf::borrowed_handle h) {
    std::string out;
    char buf[1024];
    for (;;) {
        const auto n = ::read(h.get(), buf, sizeof buf);
        if (n > 0) { out.append(buf, static_cast<std::size_t>(n)); continue; }
        break;   // 0 = EOF, <0 = EAGAIN with nothing left
    }
    return out;
}

int open_fd_count() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (::readdir(d)) ++n;
        ::closedir(d);
        return n;
    }
    return -1;   // not Linux; the check skips itself
}
#endif

// ── the checks ──────────────────────────────────────────────────────────

template <class Fx>
int exit_seen_late_is_not_lost() {
    auto p = Fx::writes_then_exits("hi", 0);
    Fx::run_out(p);                       // it ends while nobody is watching
    for (int i = 0; i < 5; ++i) {}        // ...and we look well afterwards
    if (!readable_now<native_reactor>(p.exit_handle())) return 101;
    return 0;
}

template <class Fx>
int exit_readiness_is_idempotent() {
    auto p = Fx::writes_then_exits("hi", 0);
    Fx::run_out(p);
    if (!readable_now<native_reactor>(p.exit_handle())) return 102;
    if (!readable_now<native_reactor>(p.exit_handle())) return 103;
    return 0;
}

template <class Fx>
int output_before_exit_survives_it() {
    auto p = Fx::writes_then_exits("the-last-bytes", 7);
    Fx::run_out(p);                       // wrote AND exited, nothing drained
    auto st = p.reap();
    if (!st) return 104;
    auto outh = p.stdout_handle();
    if (!outh) return 105;
    if (drain(*outh) != "the-last-bytes") return 106;   // reaped, still there
    return 0;
}

template <class Fx>
int stop_works_with_a_full_pipe() {
    auto p = Fx::fills_pipe_and_runs();
    Fx::advance(p);                       // pipe is now full, nobody reading
    if (!p.stop(pf::stop_mode::forceful, pf::stop_scope::tree)) return 107;
    // "It ended" is observable through the CONCEPT -- the exit handle goes
    // ready -- not through a backend's own bookkeeping. An earlier draft
    // asked the sim object whether it had ended, which compiled against one
    // backend and made the suite sim-shaped.
    Fx::run_out(p);
    if (!readable_now<native_reactor>(p.exit_handle())) return 108;
    auto st = p.reap();
    if (!st) return 109;
    return 0;
}

template <class Fx>
int reap_before_the_end_does_not_block() {
    auto p = Fx::runs_silently();
    auto st = p.reap();                   // must answer, not wait
    if (st) return 110;                   // it had not ended; a status is wrong
    return 0;
}

template <class Fx>
int exited_and_signalled_stay_distinct() {
    auto a = Fx::writes_then_exits("", 3);
    Fx::run_out(a);
    auto sa = a.reap();
    if (!sa) return 111;
    if (sa->how != pf::exit_status::kind::exited || sa->code != 3) return 112;
    if (sa->ok()) return 113;             // 3 is not success

    auto b = Fx::runs_silently();
    if (!b.stop(pf::stop_mode::forceful, pf::stop_scope::leader)) return 114;
    // Stopping is a REQUEST; the end is observed, not assumed. sim's stop is
    // synchronous so an earlier draft reaped straight after it and passed --
    // on a real OS the kill has not landed yet and reap() correctly says
    // would_block. The contract is "reap after the exit handle is ready",
    // and the check now honours it.
    Fx::run_out(b);
    if (!readable_now<native_reactor>(b.exit_handle())) return 115;
    auto sb = b.reap();
    if (!sb) return 116;
    if (sb->how != pf::exit_status::kind::signalled) return 117;
    return 0;
}

template <class Fx>
int merged_streams_are_one_handle() {
    auto p = Fx::merged_streams();
    if (p.stderr_handle()) return 118;    // merged ⇒ there is no second stream
    if (!p.stdout_handle()) return 119;
    Fx::run_out(p);
    if (drain(*p.stdout_handle()) != "to-stderr") return 120;
    return 0;
}

template <class Fx>
int spawn_and_reap_leak_nothing() {
    const int before = open_fd_count();
    if (before < 0) return 0;             // not Linux: skip, don't pretend
    {
        auto p = Fx::writes_then_exits("x", 0);
        Fx::run_out(p);
        (void)p.reap();
        (void)drain(*p.stdout_handle());
    }
    // Without a pidfd the exit watcher thread closes its own ends just after
    // the reap, so give it a moment. A real leak never settles.
    int after = open_fd_count();
    for (int i = 0; i < 200 && after > before; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        after = open_fd_count();
    }
    if (after > before) return 121;
    return 0;
}

template <class Fx>
int stopping_an_ended_child_is_fine() {
    auto p = Fx::writes_then_exits("", 0);
    Fx::run_out(p);
    if (!p.stop(pf::stop_mode::forceful, pf::stop_scope::tree)) return 122;
    auto st = p.reap();
    if (!st) return 123;
    if (st->how != pf::exit_status::kind::exited) return 124;  // not rewritten
    return 0;
}

template <class Fx>
int tree_guarantee_is_declared_honestly() {
    auto p = Fx::runs_silently();
    const bool exact = p.tree_is_exact();
    // Nothing to assert about the VALUE — both answers are legitimate. What
    // matters is that it is answerable without spawning anything, so a host
    // can report the boundary it has before it needs it.
    (void)exact;
    (void)p.stop(pf::stop_mode::forceful, pf::stop_scope::leader);
    return 0;
}

template <class Fx>
int suite(const char* name) {
    int (*const checks[])() = {
        exit_seen_late_is_not_lost<Fx>,
        exit_readiness_is_idempotent<Fx>,
        output_before_exit_survives_it<Fx>,
        stop_works_with_a_full_pipe<Fx>,
        reap_before_the_end_does_not_block<Fx>,
        exited_and_signalled_stay_distinct<Fx>,
        merged_streams_are_one_handle<Fx>,
        spawn_and_reap_leak_nothing<Fx>,
        stopping_an_ended_child_is_fine<Fx>,
        tree_guarantee_is_declared_honestly<Fx>,
    };
    int n = 0;
    for (auto f : checks) {
        if (int r = f()) {
            std::fprintf(stderr, "process conformance[%s]: check %d failed\n", name, r);
            return 1;
        }
        ++n;
    }
    std::printf("process conformance[%s]: %d checks passed\n", name, n);
    return 0;
}

}  // namespace

int main() {
#if JAAL_OS_WINDOWS
    // sim_process is POSIX-only (its handles are pipes), so here the suite
    // runs the real backend alone.
    int r = suite<windows_fixture>(windows_fixture::name);

    // One that may outlive us, dropped while it runs: it goes on.
    {
        auto s = windows_fixture::cmd("ping -n 30 127.0.0.1 >nul");
        s.outlives = true;
        HANDLE h = nullptr;
        {
            auto p = windows_fixture::process::spawn(s).value();
            h = ::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(p.id()));
        }
        if (!h || ::WaitForSingleObject(h, 100) != WAIT_TIMEOUT) {
            std::fputs("process conformance[windows_process]: a child that may outlive us was killed\n", stderr);
            r |= 1;
        } else {
            std::puts("process conformance[windows_process]: a child that may outlive us goes on");
        }
        if (h) {
            ::TerminateProcess(h, 0);
            ::CloseHandle(h);
        }
    }

    // close_stdin() is EOF for the child: `findstr` ends by itself.
    {
        auto spec = windows_fixture::cmd("findstr x & <nul set /p =done");
        spec.stdin_from = pf::stream_to::pipe;
        auto p = windows_fixture::process::spawn(spec).value();
        p.close_stdin();
        windows_fixture::run_out(p);
        const std::string got = drain(*p.stdout_handle());
        auto st = p.reap();
        if (got != "done" || !st) {
            std::fprintf(stderr, "process conformance[windows_process]: close_stdin did not end findstr (%s)\n",
                         got.c_str());
            r |= 1;
        } else {
            std::puts("process conformance[windows_process]: close_stdin gives the child EOF");
        }
    }

    // Our ends of a child's pipes are never inheritable, so nothing spawned
    // later can hold them open.
    {
        auto spec = windows_fixture::cmd("exit /b 0");
        spec.stdin_from = pf::stream_to::pipe;
        auto p = windows_fixture::process::spawn(spec).value();
        DWORD fo = 0, fi = 0;
        ::GetHandleInformation(static_cast<HANDLE>(p.stdout_handle()->get()), &fo);
        ::GetHandleInformation(static_cast<HANDLE>(p.stdin_handle()->get()), &fi);
        windows_fixture::run_out(p);
        (void)p.reap();
        if ((fo | fi) & HANDLE_FLAG_INHERIT) {
            std::fputs("process conformance[windows_process]: our pipe end is inheritable\n", stderr);
            r |= 1;
        } else {
            std::puts("process conformance[windows_process]: our pipe ends are not inheritable");
        }
    }

    // A child gets its std handles and nothing else. An inheritable handle
    // this process holds -- standing in for another thread's spawn caught
    // between CreatePipe and CreateProcess -- must not reach it, or that
    // pipe's reader sees no EOF until our unrelated child exits.
    {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE rd = nullptr, wr = nullptr;
        ::CreatePipe(&rd, &wr, &sa, 0);
        auto kid = windows_fixture::runs_silently();
        ::CloseHandle(wr);                // ours was the only writer
        // EOF (broken pipe) at once, unless the child holds a copy.
        DWORD avail = 0;
        const bool eof = !::PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)
                         && ::GetLastError() == ERROR_BROKEN_PIPE;
        ::CloseHandle(rd);
        (void)kid.stop(pf::stop_mode::forceful, pf::stop_scope::tree);
        windows_fixture::run_out(kid);
        (void)kid.reap();
        if (!eof) {
            std::fputs("process conformance[windows_process]: a child inherited an unrelated handle\n", stderr);
            r |= 1;
        } else {
            std::puts("process conformance[windows_process]: a child inherits only its std handles");
        }
    }
    return r;
#else
    // The same checks, both backends. That is the contract: a backend is
    // correct when it passes the suite, and sim is not exempt from it.
    int r = suite<sim_fixture>(sim_fixture::name);
    r |= suite<posix_fixture>(posix_fixture::name);

    // The exit is the LEADER's, and it is seen promptly. A background
    // grandchild keeps stdout open long after the shell returns; the exit
    // handle must not wait for it. This is the shape of nearly every real
    // tool command, and it hung until the caller's deadline when the exit
    // couldn't be watched at all (no pidfd, no fallback).
    {
        auto p = posix_fixture::process::spawn(
            posix_fixture::sh("(sleep 20 &); printf bg")).value();
        const auto t0 = std::chrono::steady_clock::now();
        bool fired = false;
        while (std::chrono::steady_clock::now() - t0 < 3s) {
            if (readable_now<native_reactor>(p.exit_handle())) { fired = true; break; }
            ::usleep(2000);
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        const bool exact = p.exit_is_exact();
        auto st = p.reap();
        if (!fired || !st || !exact) {
            std::fprintf(stderr, "process conformance[posix_process]: leader exit not seen "
                         "promptly (fired=%d after %lldms, exact=%d, reaped=%d)\n",
                         int(fired), static_cast<long long>(ms), int(exact), int(bool(st)));
            r |= 1;
        } else {
            std::printf("process conformance[posix_process]: leader exit seen in %lldms "
                        "with a grandchild holding stdout\n", static_cast<long long>(ms));
        }
    }

#if JAAL_OS_LINUX
    // The no-pidfd lane must actually BE one: if the shim silently stopped
    // working, this run would just repeat the pidfd path and prove nothing.
    if (const char* e = std::getenv("JAAL_EXPECT_NO_PIDFD"); e && *e == '1') {
        errno = 0;
        const long fd = ::syscall(SYS_pidfd_open, ::getpid(), 0u);
        if (fd >= 0 || errno != ENOSYS) {
            if (fd >= 0) ::close(static_cast<int>(fd));
            std::fputs("process conformance[posix_process]: expected pidfd_open to be "
                       "denied (LD_PRELOAD shim not active)\n", stderr);
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: running without pidfd_open");
        }
    }

    // A process dropped before reap leaves no zombie behind, on either
    // path. With the fallback watcher, it is the watcher that reaps then.
    {
        ::pid_t pid = -1;
        {
            auto p = posix_fixture::process::spawn(posix_fixture::sh("exit 0")).value();
            pid = static_cast<::pid_t>(p.id());
            posix_fixture::run_out(p);
        }   // destroyed unreaped
        bool gone = false;
        for (int i = 0; i < 400 && !gone; ++i) {
            const std::string stat = "/proc/" + std::to_string(pid) + "/stat";
            const int fd = ::open(stat.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) { gone = true; break; }
            char buf[256] = {};
            const auto n = ::read(fd, buf, sizeof buf - 1);
            ::close(fd);
            // "pid (comm) Z ...": still a zombie, or the pid already reused
            // by something else (then it's not ours, which also means gone).
            const char* rp = std::strrchr(buf, ')');
            if (n <= 0 || !rp || rp[1] != ' ' || rp[2] != 'Z') { gone = true; break; }
            ::usleep(5000);
        }
        if (!gone) {
            std::fprintf(stderr, "process conformance[posix_process]: unreaped child %d left a zombie\n", pid);
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: a dropped child leaves no zombie");
        }
    }

    // ...and one dropped while it still RUNS: killed is not dead yet, and a
    // reap that does not wait for the death left it a zombie for good.
    {
        ::pid_t pid = -1;
        {
            auto p = posix_fixture::runs_silently();
            pid = static_cast<::pid_t>(p.id());
        }   // destroyed running
        bool gone = false;
        for (int i = 0; i < 400 && !gone; ++i) {
            const std::string stat = "/proc/" + std::to_string(pid) + "/stat";
            const int fd = ::open(stat.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) { gone = true; break; }
            ::close(fd);
            ::usleep(5000);
        }
        if (!gone) {
            std::fprintf(stderr, "process conformance[posix_process]: a running child %d, dropped, was never reaped\n", pid);
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: a running child dropped is killed and reaped");
        }
    }
#endif

    // One that may outlive us, dropped while it runs: it goes on.
    {
        auto s = posix_fixture::sh("sleep 5");
        s.outlives = true;
        ::pid_t pid = -1;
        {
            auto p = posix_fixture::process::spawn(s).value();
            pid = static_cast<::pid_t>(p.id());
        }
        ::usleep(50000);
        int st = 0;
        if (::waitpid(pid, &st, WNOHANG) != 0) {
            std::fputs("process conformance[posix_process]: a child that may outlive us was killed\n", stderr);
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: a child that may outlive us goes on");
        }
        ::kill(-pid, SIGKILL);
        ::waitpid(pid, &st, 0);
    }

    // start_detached: it runs, with our env layered on, and is not our child;
    // a program that is not there is an error, not a silent nothing.
    {
        const std::string at = "/tmp/jaal-detached-" + std::to_string(::getpid());
        pf::process_spec s;
        s.argv = {"/bin/sh", "-c", "printf \"$JAAL_T_ENV\" > " + at + ".part && mv " + at + ".part " + at};
        s.env  = {{"JAAL_T_ENV", "detached"}};
        const auto pid = pf::start_detached(s);
        std::string got;
        for (int i = 0; i < 400 && got.empty(); ++i) {
            if (const int fd = ::open(at.c_str(), O_RDONLY | O_CLOEXEC); fd >= 0) {
                char buf[64];
                const auto n = ::read(fd, buf, sizeof buf);
                ::close(fd);
                if (n > 0) got.assign(buf, static_cast<std::size_t>(n));
            }
            if (got.empty()) ::usleep(5000);
        }
        ::unlink(at.c_str());
        int st = 0;
        const bool not_ours = pid && ::waitpid(static_cast<::pid_t>(*pid), &st, WNOHANG) < 0 && errno == ECHILD;
        s.argv = {"/nonexistent/jaal-program"};
        const auto none = pf::start_detached(s);
        if (!pid || got != "detached" || !not_ours || none || none.error().code != std::errc::no_such_file_or_directory) {
            std::fprintf(stderr, "process conformance[posix_process]: start_detached (started=%d said=\"%s\" not ours=%d missing refused=%d)\n",
                         int(bool(pid)), got.c_str(), int(not_ours), int(!none));
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: a detached program runs, is nobody's child, and a missing one is an error");
        }
    }

    // write_some_to a pipe nobody reads: broken_pipe, and no SIGPIPE, though
    // this program leaves that signal at its default (it would end us here).
    {
        int fds[2];
        const bool made = ::pipe(fds) == 0;
        if (made) ::close(fds[0]);
        const auto n = pf::write_some_to(pf::borrowed_handle{fds[1]}, "x", 1);
        if (made) ::close(fds[1]);
        sigset_t pending;
        sigemptyset(&pending);
        ::sigpending(&pending);
        if (!made || n || n.error().code != std::errc::broken_pipe || sigismember(&pending, SIGPIPE) == 1) {
            std::fputs("process conformance[posix_process]: a write nobody reads was not broken_pipe\n", stderr);
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: a write nobody reads is broken_pipe, not a signal");
        }
    }

    // spec.env layers on the parent's environment: a name it sets REPLACES
    // the parent's. Both in the block would leave the child's getenv with
    // the parent's value (the first), whatever the shell on top did.
    {
        ::setenv("JAAL_T_ENV", "parent", 1);
        pf::process_spec s;
        s.argv = {"/usr/bin/env"};
        s.env = {{"JAAL_T_ENV", "child"}};
        auto p = posix_fixture::process::spawn(s);
        std::string out;
        if (p) {
            // (its output is small: read after it has ended)
            posix_fixture::run_out(*p);
            if (auto h = p->stdout_handle()) out = drain(*h);
        }
        std::size_t n = 0;
        for (std::size_t at = out.find("JAAL_T_ENV="); at != std::string::npos; at = out.find("JAAL_T_ENV=", at + 1))
            n += (at == 0 || out[at - 1] == '\n') ? 1 : 0;
        if (n != 1 || out.find("JAAL_T_ENV=child\n") == std::string::npos) {
            std::fprintf(stderr, "process conformance[posix_process]: spec.env did not replace the parent's value (%zu entries)\n", n);
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: spec.env replaces the parent's value");
        }
        ::unsetenv("JAAL_T_ENV");
    }

    // A descriptor the parent opened WITHOUT close-on-exec must still not
    // reach the child: hosts hold logs and credential files open while they
    // run tools. posix only; sim has no descriptors to inherit.
    {
        const int fd = ::open("/dev/null", O_RDONLY);   // no O_CLOEXEC
        const std::string probe = "test -e /proc/self/fd/" + std::to_string(fd)
                                + " && printf leaked || printf clean";
        auto p = posix_fixture::process::spawn(posix_fixture::sh(probe)).value();
        posix_fixture::run_out(p);
        const std::string got = drain(*p.stdout_handle());
        (void)p.reap();
        ::close(fd);
        if (got != "clean" && got != "") {   // "" where there is no /proc
            std::fprintf(stderr, "process conformance[posix_process]: child inherited fd %d (%s)\n",
                         fd, got.c_str());
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: inherited fds are closed");
        }
    }

    // The child starts with default signal handling and nothing blocked,
    // whatever the parent had. A host that ignores SIGINT or blocks SIGTERM
    // on its threads must not hand a child that nobody can stop.
    {
        struct sigaction ign{};
        ign.sa_handler = SIG_IGN;
        struct sigaction old_int{};
        ::sigaction(SIGINT, &ign, &old_int);
        sigset_t block, old_mask;
        sigemptyset(&block);
        sigaddset(&block, SIGTERM);
        ::pthread_sigmask(SIG_BLOCK, &block, &old_mask);
#if JAAL_OS_LINUX
        // What GitHub's containers hand a process: signal 32 (reserved by
        // NPTL, so glibc's own calls can't set it) already ignored.
        struct ksa { void (*h)(int); unsigned long flags; void (*r)(); unsigned long mask; };
        ksa ign32{}, old32{};
        ign32.h = SIG_IGN;
        ::syscall(SYS_rt_sigaction, 32, &ign32, &old32, sizeof ign32.mask);
#endif

        // SigIgn/SigBlk are hex masks in /proc; all zero means clean.
        auto p = posix_fixture::process::spawn(posix_fixture::sh(
            "grep -E '^Sig(Ign|Blk):' /proc/self/status 2>/dev/null | awk '{print $2}' | tr -d '0\\n'")).value();
        posix_fixture::run_out(p);
        const std::string got = drain(*p.stdout_handle());
        (void)p.reap();

        ::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
        ::sigaction(SIGINT, &old_int, nullptr);
#if JAAL_OS_LINUX
        ::syscall(SYS_rt_sigaction, 32, &old32, nullptr, sizeof old32.mask);
#endif
        if (!got.empty()) {
            std::fprintf(stderr, "process conformance[posix_process]: child inherited ignored/blocked signals (%s)\n",
                         got.c_str());
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: child signals start clean");
        }
    }

    // close_stdin() is EOF for the child: `cat` ends by itself.
    {
        auto spec = posix_fixture::sh("cat; printf done");
        spec.stdin_from = pf::stream_to::pipe;
        auto p = posix_fixture::process::spawn(spec).value();
        p.close_stdin();
        posix_fixture::run_out(p);
        const std::string got = drain(*p.stdout_handle());
        auto st = p.reap();
        if (got != "done" || !st) {
            std::fprintf(stderr, "process conformance[posix_process]: close_stdin did not end cat (%s)\n",
                         got.c_str());
            r |= 1;
        } else {
            std::puts("process conformance[posix_process]: close_stdin gives the child EOF");
        }
    }
    return r;
#endif
}
