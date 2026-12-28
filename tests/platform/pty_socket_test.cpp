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

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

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

}  // namespace

int main(int argc, char** argv) {
    // `pty` / `socket`: one half (Cygwin's AF_UNIX is TCP underneath and
    // can't connect before an accept; its ptys are real).
    const std::string only = argc > 1 ? argv[1] : "";
    if (only != "pty") {
        if (int rc = socket_test()) return rc;
        std::fprintf(stderr, "socket ok\n");
    }
    if (only != "socket") {
        if (int rc = pty_test()) return rc;
#if !JAAL_OS_WINDOWS
        if (int rc = env_test()) return rc;
#endif
        std::fprintf(stderr, "pty ok\n");
    }
    return 0;
}
