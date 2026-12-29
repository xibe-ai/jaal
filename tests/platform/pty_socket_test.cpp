// tests/platform/pty_socket_test.cpp — the pty and local-socket capabilities
// on the native reactor, for real.
//
//   pty:    a child's output arrives through the reactor; keys written reach
//           it (it echoes them back); resize works; the END is the output's
//           (after the child exits the reactor reports hangup and
//           read_some says 0), and it never needs a reap.
//   socket: listen, connect, accept through the reactor's readiness, bytes
//           both ways, peer close is hangup/EOF, a second listener on the
//           same path is refused.

#include <jaal/meta/target.hpp>
#include <jaal/platform.hpp>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#if !JAAL_OS_WINDOWS
#  include <cerrno>
#  include <csignal>
#  include <fcntl.h>
#  include <sys/resource.h>
#  include <sys/time.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

using namespace std::chrono_literals;
namespace pf = jaal::platform;

#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            return 1;                                                     \
        }                                                                 \
    } while (0)

namespace {

/// Wait on `r` until `pred` (called with each readiness) says done, or 10 s.
template <class F>
bool pump(pf::native_reactor& r, F pred) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < end) {
        auto w = r.wait(pf::wait_timeout{100ms});
        if (!w) return false;
        for (std::size_t i = 0; i < w->count; ++i)
            if (pred(w->ready[i])) return true;
    }
    return false;
}

std::vector<std::string> echo_child() {
#if JAAL_OS_WINDOWS
    // cmd reads a line, echoes it with a marker, and ends.
    return {"cmd.exe", "/d", "/q", "/c", "set /p L= & call echo got:%L%"};
#else
    return {"/bin/sh", "-c", "stty -echo; read L; echo \"got:$L\"; stty size"};
#endif
}

int pty_test() {
    auto r = pf::native_reactor::create();
    CHECK(r.has_value());
    pf::pty_spec spec;
    spec.argv = echo_child();
    spec.cols = 100;
    spec.rows = 30;
    auto p = pf::native_pty::spawn(spec);
    if (!p) std::fprintf(stderr, "spawn: %s (%d)\n", std::string(p.error().what).c_str(), p.error().native);
    CHECK(p.has_value());
    CHECK(p->id() != 0);
    CHECK(p->resize(120, 40).has_value());

    std::string out;
    bool ended = false;
    {
        auto reg = r->watch(p->output().get(), pf::interest::read, 7);
        CHECK(reg.has_value());
        const std::string line = "hello\r";
        std::size_t sent = 0;
        while (sent < line.size()) {
            auto w = p->write_some(line.data() + sent, line.size() - sent);
            CHECK(w.has_value() || w.error().code == std::errc::operation_would_block);
            if (w) sent += *w;
        }
        char buf[4096];
        const bool ok = pump(*r, [&](const pf::readiness& rd) {
            if (rd.token != 7) return false;
            for (;;) {
                auto n = p->read_some(buf, sizeof buf);
                if (!n) return false;          // would block: wait again
                if (*n == 0) { ended = true; return true; }
                out.append(buf, *n);
            }
        });
        CHECK(ok);
    }
    std::fprintf(stderr, "pty said: [%s]\n", out.c_str());
    CHECK(ended);
    CHECK(out.find("got:hello") != std::string::npos);
#if !JAAL_OS_WINDOWS
    CHECK(out.find("40 120") != std::string::npos);
#endif
    return 0;
}

#if !JAAL_OS_WINDOWS
/// env_is_complete: the child has what it's given and nothing of ours.
int env_test() {
    ::setenv("JAAL_OURS", "1", 1);
    for (const bool complete : {true, false}) {
        auto r = pf::native_reactor::create();
        CHECK(r.has_value());
        pf::pty_spec spec;
        spec.argv = {"/bin/sh", "-c", "echo \"[$JAAL_OURS$JAAL_ITS]\""};
        spec.env = {{"JAAL_ITS", "2"}};
        spec.env_is_complete = complete;
        auto p = pf::native_pty::spawn(spec);
        CHECK(p.has_value());
        auto reg = r->watch(p->output().get(), pf::interest::read, 7);
        CHECK(reg.has_value());
        std::string out;
        char buf[4096];
        CHECK(pump(*r, [&](const pf::readiness&) {
            for (;;) {
                auto n = p->read_some(buf, sizeof buf);
                if (!n) return false;
                if (*n == 0) return true;
                out.append(buf, *n);
            }
        }));
        CHECK(out.find(complete ? "[2]" : "[12]") != std::string::npos);
    }
    return 0;
}
#endif

int socket_test() {
    auto r = pf::native_reactor::create();
    CHECK(r.has_value());
    const std::string dir = pf::runtime_dir("jaal-test-" + std::to_string(pf::current_pid()));
    // (ensure_private_dir's mode check is not this test's: MSYS mounts /tmp
    // noacl, where chmod does nothing.)
    const std::string path = pf::join_path(dir, "s.sock");
    pf::make_parent_dirs(path);
    pf::remove_socket_path(path);
    CHECK(!pf::local_stream::connect(path).has_value());   // nobody there yet
    auto l = pf::local_listener::listen(path);
    if (!l) std::fprintf(stderr, "listen: %s (%d)\n", std::string(l.error().what).c_str(), l.error().native);
    CHECK(l.has_value());
    CHECK(!pf::local_listener::listen(path).has_value());   // one listener per path
    auto lreg = r->watch(l->handle().get(), pf::interest::read, 1);
    CHECK(lreg.has_value());
    auto c = pf::local_stream::connect(path);
    CHECK(c.has_value());

    std::optional<pf::local_stream> a;
    CHECK(pump(*r, [&](const pf::readiness& rd) {
        if (rd.token != 1) return false;
        auto got = l->accept();
        if (got && *got) a = std::move(**got);
        return a.has_value();
    }));
    auto areg = r->watch(a->handle().get(), pf::interest::read, 2);
    CHECK(areg.has_value());
    CHECK(c->write_all("ping", 4).has_value());
    std::string heard;
    char buf[64];
    CHECK(pump(*r, [&](const pf::readiness& rd) {
        if (rd.token != 2) return false;
        auto n = a->read_some(buf, sizeof buf);
        if (n && *n > 0) heard.append(buf, *n);
        return heard.size() >= 4;
    }));
    CHECK(heard == "ping");
    // Idle: nothing ready for a while (no spurious readiness).
    auto quiet = r->wait(pf::wait_timeout{150ms});
    CHECK(quiet.has_value());
    for (std::size_t i = 0; i < quiet->count; ++i) CHECK(quiet->ready[i].token != 2);
    // The peer closes: readable with EOF.
    c->close();
    bool eof = false;
    CHECK(pump(*r, [&](const pf::readiness& rd) {
        if (rd.token != 2) return false;
        auto n = a->read_some(buf, sizeof buf);
        eof = n && *n == 0;
        return eof;
    }));
    areg = std::unexpected(jaal::error{});
    lreg = std::unexpected(jaal::error{});
    l->close();
    pf::remove_socket_path(path);
    return 0;
}

/// wait_once: nothing, one side, the same handle both ways, a hangup.
int once_test() {
    auto p = pf::local_stream::pair();
    CHECK(p.has_value());
    auto& [a, b] = *p;
    std::array<pf::wait_item, 3> set{{{.h = a.handle().get()}, {}, {.h = b.handle().get()}}};
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(pf::wait_once(set, 60ms).value() == 0);
    CHECK(std::chrono::steady_clock::now() - t0 >= 50ms);
    CHECK(!set[0].ready && !set[1].ready && !set[2].ready);
    CHECK(b.write_all("x", 1).has_value());
    CHECK(pf::wait_once(set, 5s).value() == 1);
    CHECK(set[0].ready && !set[1].ready && !set[2].ready);
    std::array<pf::wait_item, 2> both{{{.h = b.handle().get(), .what = pf::interest::read},
                                       {.h = b.handle().get(), .what = pf::interest::write}}};
    CHECK(pf::wait_once(both, 5s).value() == 1);
    CHECK(!both[0].ready && both[1].ready);
    b.close();
    char buf[8];
    CHECK(a.read_some(buf, sizeof buf).value() == 1);
    std::array<pf::wait_item, 1> gone{{{.h = a.handle().get()}}};
    CHECK(pf::wait_once(gone, 5s).value() == 1 && gone[0].ready);
    CHECK(a.read_some(buf, sizeof buf).value() == 0);
    return 0;
}

#if !JAAL_OS_WINDOWS
void on_alarm(int) {}

/// All a pty says until its end.
std::string all_of(pf::native_pty& p) {
    std::string out;
    char buf[4096];
    for (;;) {
        const auto n = p.read_some(buf, sizeof buf);
        if (n && *n > 0) { out.append(buf, *n); continue; }
        if (n || n.error().code != std::errc::operation_would_block) return out;
        std::array<pf::wait_item, 1> w{{{.h = p.output().get()}}};
        if (pf::wait_once(w, 10s).value_or(0) == 0) return out + "<silent>";
    }
}

/// keeps_exit: how the program ended is there to ask for, once; arg0 and
/// env_without reach it; one that isn't there leaves no zombie.
int exit_test() {
    ::setenv("JAAL_T_GONE", "still here", 1);
    pf::pty_spec s;
    s.argv        = {"/bin/sh", "-c", "echo \"$0:${JAAL_T_GONE-gone}\"; exit 7"};
    s.env_without = {"JAAL_T_GONE"};
    s.keeps_exit  = true;
    auto p = pf::native_pty::spawn(s);
    CHECK(p.has_value());
    CHECK(all_of(*p).find(":gone") != std::string::npos);
    auto st = pf::reap_child(p->id());
    for (int i = 0; i < 500 && !st && st.error().code == std::errc::operation_would_block; ++i) {
        ::usleep(10'000);
        st = pf::reap_child(p->id());
    }
    CHECK(st.has_value() && st->how == pf::exit_status::kind::exited && st->code == 7);
    CHECK(pf::reap_child(p->id()).error().code == std::errc::no_child_process);
    (void)p->release();   // reaped: its id is nobody's to signal

    s.argv = {"/bin/sh", "-c", "sleep 30"};
    auto h = pf::native_pty::spawn(s);
    CHECK(h.has_value());
    CHECK(pf::reap_child(h->id()).error().code == std::errc::operation_would_block);
    pf::signal_child(h->id(), pf::child_signal::hang_up);
    st = pf::reap_child(h->id());
    for (int i = 0; i < 500 && !st; ++i) {
        ::usleep(10'000);
        st = pf::reap_child(h->id());
    }
    CHECK(st.has_value() && st->how == pf::exit_status::kind::signalled && st->code == SIGHUP);
    (void)h->release();

    s.argv = {"/bin/sh"};
    s.arg0 = "named";
    auto n = pf::native_pty::spawn(s);
    CHECK(n.has_value());
    CHECK(n->write_some("echo \"<$0>\"; exit\n", 18).value() == 18);
    CHECK(all_of(*n).find("<named>") != std::string::npos);
    st = pf::reap_child(n->id());
    for (int i = 0; i < 500 && !st; ++i) {
        ::usleep(10'000);
        st = pf::reap_child(n->id());
    }
    CHECK(st.has_value() && st->code == 0);
    (void)n->release();

    s.argv = {"/nonexistent/jaal-shell"};
    CHECK(!pf::native_pty::spawn(s).has_value());

    // start_child: one socket as its stdin and stdout, stderr apart; nothing
    // else of ours reaches it, unless asked
    {
        auto io = pf::local_stream::pair();
        auto er = pf::local_stream::pair();
        CHECK(io.has_value() && er.has_value());
        const int theirs = io->second.handle().get(), said = er->second.handle().get();
        ::fcntl(theirs, F_SETFL, 0);
        const int open_fd = ::open("/dev/null", O_RDONLY);   // not close-on-exec
        CHECK(open_fd > 2);
        const std::string held = "[ -e /dev/fd/" + std::to_string(open_fd) + " ]";
        pf::process_spec c;
        c.argv = {"/bin/sh", "-c", "read x; echo \"got $x\"; echo why >&2; " + held + " && exit 5; exit 4"};
        auto id = pf::start_child(c, {.in = theirs, .out = theirs, .err = said});
        CHECK(id.has_value());
        io->second.close();
        er->second.close();
        char buf[32];
        CHECK(io->first.write_all("hey\n", 4).has_value());
        CHECK(io->first.read_blocking(buf, 8, 5000).value() == 8 && std::string(buf, 8) == "got hey\n");
        CHECK(er->first.read_blocking(buf, 4, 5000).value() == 4 && std::string(buf, 4) == "why\n");
        CHECK(pf::wait_child(*id).value().code == 4);
        c.argv = {"/bin/sh", "-c", held + " && exit 5; exit 4"};
        id     = pf::start_child(c, {.others_too = true});
        CHECK(id.has_value() && pf::wait_child(*id).value().code == 5);
        ::close(open_fd);
        c.argv = {"/nonexistent/jaal-program"};
        CHECK(pf::start_child(c, {}).error().code == std::errc::no_such_file_or_directory);
        c.argv = {"/bin/sh", "-c", "sleep 30"};
        id     = pf::start_child(c, {});
        CHECK(id.has_value());
        const auto end = pf::end_child(*id);
        CHECK(end.has_value() && end->how == pf::exit_status::kind::signalled && end->code == SIGKILL);
    }
    // start_copy: it sees what was here, changes nothing here, says its code
    {
        int here = 6;
        const auto id = pf::start_copy([&] { return ++here; });
        CHECK(id.has_value() && pf::wait_child(*id).value().code == 7 && here == 6);
        const auto thrown = pf::start_copy([]() -> int { throw 1; });
        CHECK(thrown.has_value() && pf::wait_child(*thrown).value().code == 1);
    }
    int left = 0;
    CHECK(::waitpid(-1, &left, WNOHANG) < 0 && errno == ECHILD);   // no child of ours is left
    return 0;
}

/// What only POSIX has: a signal ends wait_once, handles travel together and
/// in order, the peer is known, a socket is taken over, and a listener out of
/// descriptors turns one away instead of staying readable.
int posix_socket_test() {
    auto p = pf::local_stream::pair();
    CHECK(p.has_value());
    auto& [a, b] = *p;
    {
        struct sigaction sa{}, was{};
        sa.sa_handler = on_alarm;
        CHECK(::sigaction(SIGALRM, &sa, &was) == 0);
        const itimerval soon{{0, 20'000}, {0, 20'000}}, never{};   // (again and again: one before the wait is lost)
        ::setitimer(ITIMER_REAL, &soon, nullptr);
        std::array<pf::wait_item, 1> set{{{.h = a.handle().get()}}};
        const auto t0 = std::chrono::steady_clock::now();
        const auto n = pf::wait_once(set, 10s);
        ::setitimer(ITIMER_REAL, &never, nullptr);
        ::sigaction(SIGALRM, &was, nullptr);
        CHECK(n.has_value() && *n == 0 && std::chrono::steady_clock::now() - t0 < 5s);
    }
    const auto who = b.peer();
    CHECK(who.has_value() && who->same_user);
#if JAAL_OS_LINUX
    CHECK(who->process == static_cast<std::uint64_t>(::getpid()));
#endif
    // as many as may go at once: each one end of a pipe that holds its number
    std::vector<pf::owned_handle> mine;
    std::vector<pf::borrowed_handle> give;
    for (std::size_t i = 0; i < pf::local_stream::max_passed; ++i) {
        int fds[2];
        CHECK(::pipe(fds) == 0);
        const char c = static_cast<char>('0' + i);
        CHECK(::write(fds[1], &c, 1) == 1);
        ::close(fds[1]);
        mine.emplace_back(fds[0]);
        give.push_back(mine.back().borrow());
    }
    CHECK(a.send_with(give, "m", 1).value() == 1);
    give.push_back(give.front());
    CHECK(!a.send_with(give, "m", 1).has_value());
    mine.clear();
    std::vector<pf::owned_handle> got;
    char buf[8];
    CHECK(b.read_some(buf, sizeof buf, got).value() == 1 && buf[0] == 'm');
    CHECK(got.size() == pf::local_stream::max_passed);
    for (std::size_t i = 0; i < got.size(); ++i) {
        CHECK((::fcntl(got[i].get(), F_GETFD) & FD_CLOEXEC) != 0);
        CHECK(::read(got[i].get(), buf, 1) == 1 && buf[0] == static_cast<char>('0' + i));
    }
    got.clear();

    const auto fd = b.release();
    ::fcntl(fd, F_SETFL, 0);
    ::fcntl(fd, F_SETFD, 0);
    auto again = pf::local_stream::adopt(fd);
    CHECK((::fcntl(fd, F_GETFL) & O_NONBLOCK) != 0 && (::fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(a.write_all("y", 1).has_value() && again.read_some(buf, sizeof buf).value() == 1);

    const std::string path = pf::join_path(pf::runtime_dir("jaal-test-" + std::to_string(pf::current_pid())), "full.sock");
    pf::make_parent_dirs(path);
    pf::remove_socket_path(path);
    auto l = pf::local_listener::listen(path);
    CHECK(l.has_value());
    auto c = pf::local_stream::connect(path);
    CHECK(c.has_value());
    rlimit was{};
    CHECK(::getrlimit(RLIMIT_NOFILE, &was) == 0);
    std::vector<pf::owned_handle> all;
    const rlimit few{64, was.rlim_max};
    CHECK(::setrlimit(RLIMIT_NOFILE, &few) == 0);
    for (int f; (f = ::open("/dev/null", O_RDONLY | O_CLOEXEC)) >= 0;) all.emplace_back(f);
    const auto full = l->accept();
    std::array<pf::wait_item, 1> set{{{.h = l->handle().get()}}};
    const auto after = pf::wait_once(set, 50ms);
    all.clear();
    ::setrlimit(RLIMIT_NOFILE, &was);
    CHECK(!full.has_value() && full.error().code == std::errc::too_many_files_open);
    CHECK(after.has_value() && *after == 0);                            // nobody left waiting
    CHECK(c->read_blocking(buf, sizeof buf, 5000).value_or(9) == 0);   // it was told
    auto d = pf::local_stream::connect(path);
    CHECK(d.has_value());
    const auto next = l->accept();
    CHECK(next.has_value() && next->has_value());                       // and the next one is let in
    l->close();
    pf::remove_socket_path(path);
    return 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
    // `pty` / `socket`: one half (Cygwin's AF_UNIX is TCP underneath and
    // can't connect before an accept; its ptys are real).
    const std::string only = argc > 1 ? argv[1] : "";
    if (only != "pty") {
        if (int rc = socket_test()) return rc;
        if (int rc = once_test()) return rc;
#if !JAAL_OS_WINDOWS
        if (int rc = posix_socket_test()) return rc;
#endif
        std::fprintf(stderr, "socket ok\n");
    }
    if (only != "socket") {
        if (int rc = pty_test()) return rc;
#if !JAAL_OS_WINDOWS
        if (int rc = env_test()) return rc;
        if (int rc = exit_test()) return rc;
#endif
        std::fprintf(stderr, "pty ok\n");
    }
    return 0;
}
