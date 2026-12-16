// tests/kernel/fault_test.cpp — what happens when program code throws.
//
// Each check is a bug the kernel used to have (or would have without the
// fault layer), and each was checked against the bug put back.

#include <jaal/core/core_fx.hpp>
#include <jaal/host/headless.hpp>
#include <jaal/kernel/fault.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace std::chrono_literals;
using jaal::Sink;
using jaal::fault;
using jaal::fault_policy;
using jaal::fault_site;

namespace {

// A program whose update throws on one message.
struct Fragile {
    struct Model { std::vector<std::string> lines{"a", "b", "c"}; };
    struct Add { std::string s; }; struct Boom {};
    using Msg = std::variant<Add, Boom>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model& m, Add a) { m.lines.push_back(a.s); return {}; }
    static Cmd update(Model& m, Boom) {
        m.lines.push_back("half-done");            // partially mutated...
        throw std::runtime_error("update failed");
    }
};

struct recorded {
    std::vector<fault> faults;
    jaal::fault_handler handler() {
        return [this](const fault& f) { faults.push_back(f); };
    }
};

// ── 1. skip: the model is EXACTLY as before the throwing message ─────────
// update() mutates the model in place. Under skip the kernel copies the
// (copyable) model first and restores it on a throw, so the "half-done"
// line pushed before the throw must NOT survive.
int skip_keeps_model() {
    recorded rec;
    jaal::kernel::options opt;
    opt.on_fault = fault_policy::skip;
    opt.faults   = rec.handler();
    jaal::headless<Fragile> h(opt);
    h.send(Fragile::Add{"d"});
    h.send(Fragile::Boom{});
    h.send(Fragile::Add{"e"});                      // keeps going after
    const auto& l = h.model().lines;
    if (l != std::vector<std::string>{"a", "b", "c", "d", "e"}) return 101;
    if (h.quit()) return 102;
    if (rec.faults.size() != 1) return 103;
    if (rec.faults[0].site != fault_site::update) return 104;
    if (!rec.faults[0].model_kept || rec.faults[0].stopping) return 105;
    if (rec.faults[0].what != "update failed") return 106;
    return 0;
}

// ── 1b. carry_on: no copy per message; a throw leaves the model as it was
// left (the half-done line stays), reported, and the program keeps going.
struct Counted {
    static inline int copies = 0;
    struct Model {
        std::vector<std::string> lines;
        Model() = default;
        Model(const Model& o) : lines(o.lines) { ++copies; }
        Model(Model&&) noexcept = default;
        Model& operator=(const Model& o) { lines = o.lines; ++copies; return *this; }
        Model& operator=(Model&&) noexcept = default;
    };
    struct Add { std::string s; }; struct Boom {};
    using Msg = std::variant<Add, Boom>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model& m, Add a) { m.lines.push_back(a.s); return {}; }
    static Cmd update(Model& m, Boom) { m.lines.push_back("half-done"); throw std::runtime_error("update failed"); }
};

int carry_on_keeps_going() {
    recorded rec;
    jaal::kernel::options opt;
    opt.on_fault = fault_policy::carry_on;
    opt.faults   = rec.handler();
    jaal::headless<Counted> h(opt);
    const int before = Counted::copies;
    h.send(Counted::Add{"a"});
    h.send(Counted::Boom{});
    h.send(Counted::Add{"b"});
    if (Counted::copies != before) return 151;      // the point: no copy per message
    if (h.quit()) return 152;
    if (h.model().lines != std::vector<std::string>{"a", "half-done", "b"}) return 153;
    if (rec.faults.size() != 1 || rec.faults[0].model_kept || rec.faults[0].stopping) return 154;
    return 0;
}

// ── 2. stop (the default): quits with 70, reported, no crash ────────────
int stop_quits() {
    recorded rec;
    jaal::kernel::options opt;
    opt.faults = rec.handler();                     // on_fault defaults to stop
    jaal::headless<Fragile> h(opt);
    h.send(Fragile::Boom{});
    if (!h.quit()) return 201;
    if (std::move(h).finish() != jaal::fault_exit_code) return 202;
    if (rec.faults.size() != 1 || !rec.faults[0].stopping) return 203;
    return 0;
}

// ── 3. a throwing TASK is reported, not swallowed ───────────────────────
// Before: the kernel built its pool with no error callback, so a task
// that threw vanished and the program waited forever for its result.
struct TaskThrows {
    struct Model { int done = 0; };
    struct Go {}; struct Done {};
    using Msg = std::variant<Go, Done>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, Go) {
        return Cmd::batch(
            Cmd::task([](Sink<Msg>, std::stop_token) { throw std::logic_error("task failed"); }),
            Cmd::task([](Sink<Msg> out, std::stop_token) { out.send(Done{}); }));
    }
    static Cmd update(Model& m, Done) { ++m.done; return {}; }
};

int task_fault_reported() {
    recorded rec;
    jaal::kernel::options opt;
    opt.on_fault = fault_policy::skip;
    opt.faults   = rec.handler();
    jaal::headless<TaskThrows> h(opt);
    h.send(TaskThrows::Go{});
    if (!h.run_until_idle(2s)) return 301;
    if (h.model().done != 1) return 302;            // the good task still landed
    if (rec.faults.size() != 1) return 303;
    if (rec.faults[0].site != fault_site::task) return 304;
    if (rec.faults[0].what != "task failed") return 305;
    return 0;
}

int task_fault_stops_by_default() {
    recorded rec;
    jaal::kernel::options opt;
    opt.faults = rec.handler();
    jaal::headless<TaskThrows> h(opt);
    h.send(TaskThrows::Go{});
    for (int i = 0; i < 200 && !h.quit(); ++i) {
        std::this_thread::sleep_for(5ms);
        h.kernel().step(h.record());
    }
    if (!h.quit()) return 311;
    return 0;
}

// ── 4. a throwing subscribe() keeps the running subscriptions ───────────
struct SubThrows {
    struct Model { int ticks = 0; bool bad = false; };
    struct Tick {}; struct Break {};
    using Msg = std::variant<Tick, Break>;
    using Cmd = jaal::Cmd<Msg>;
    using Sub = jaal::Sub<Msg>;
    static Cmd update(Model& m, Tick)  { ++m.ticks; return {}; }
    static Cmd update(Model& m, Break) { m.bad = true; return {}; }
    static Sub subscribe(const Model& m) {
        if (m.bad) throw std::runtime_error("subscribe failed");
        return Sub::every(10ms, Tick{});
    }
};

int subscribe_fault_keeps_subs() {
    recorded rec;
    jaal::kernel::options opt;
    opt.on_fault = fault_policy::skip;
    opt.faults   = rec.handler();
    jaal::headless<SubThrows> h(opt);
    h.advance(25ms);
    if (h.model().ticks != 2) return 401;
    h.send(SubThrows::Break{});                     // next subscribe() throws
    if (rec.faults.size() != 1 || rec.faults[0].site != fault_site::subscribe) return 402;
    h.advance(30ms);
    // the timer kept running: the last good subscription set survived
    if (h.model().ticks != 5) return 403;
    return 0;
}

// ── 4b. a view fault: the host drew and it threw ────────────────────────
// jaal never calls the view, so only the host can report this. The model is
// untouched by a failed draw: skip keeps the program running (the last good
// frame stays on screen), stop quits with fault_exit_code.

int view_fault_skips_and_stops() {
    {   // skip: reported, model kept, program alive
        recorded rec;
        jaal::kernel::options opt;
        opt.on_fault = fault_policy::skip;
        opt.faults   = rec.handler();
        jaal::headless<Fragile> h(opt);
        h.send(Fragile::Add{"x"});
        h.kernel().view_faulted(std::make_exception_ptr(std::runtime_error("draw blew up")));
        if (rec.faults.size() != 1)                         return 451;
        if (rec.faults[0].site != fault_site::view)         return 452;
        if (!rec.faults[0].model_kept)                      return 453;
        if (rec.faults[0].stopping)                         return 454;
        if (h.model().lines.size() != 4)                    return 455;
        h.send(Fragile::Add{"y"});                          // still running
        if (h.model().lines.size() != 5)                    return 456;
    }
    {   // stop (the default): quits with fault_exit_code
        recorded rec;
        jaal::kernel::options opt;
        opt.faults = rec.handler();
        jaal::headless<Fragile> h(opt);
        h.kernel().view_faulted(std::make_exception_ptr(std::runtime_error("draw blew up")));
        if (rec.faults.size() != 1)                         return 461;
        if (rec.faults[0].site != fault_site::view)         return 462;
        if (!rec.faults[0].stopping)                         return 463;
        if (!h.kernel().quitting())                          return 464;
    }
    return 0;
}

// ── 5. shutdown can't hang on a task that ignores its stop token ────────
struct Stubborn {
    struct Model {};
    struct Go {};
    using Msg = std::variant<Go>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, Go) {
        return Cmd::task([](Sink<Msg>, std::stop_token) {
            // ignores the stop token: a stuck syscall, a bad loop
            std::this_thread::sleep_for(1500ms);
        });
    }
};

int shutdown_bounded() {
    recorded rec;
    jaal::kernel::options opt;
    opt.shutdown_grace = 100ms;
    opt.faults         = rec.handler();
    const auto t0 = std::chrono::steady_clock::now();
    {
        jaal::headless<Stubborn> h(opt);
        h.send(Stubborn::Go{});
        std::this_thread::sleep_for(20ms);          // the task is running
        std::move(h).finish();
    }
    const auto took = std::chrono::steady_clock::now() - t0;
    if (took > 800ms) return 501;                   // didn't wait out the 1.5 s task
    if (rec.faults.empty()) return 502;             // the abandonment was reported
    // The abandoned worker still wakes later and returns into memory it
    // co-owns (pool::core). Let it: ASan/TSan watch this.
    std::this_thread::sleep_for(1600ms);
    return 0;
}

// ── 6. a throwing fault handler doesn't take the loop down ──────────────
int throwing_handler() {
    jaal::kernel::options opt;
    opt.on_fault = fault_policy::skip;
    opt.faults   = [](const fault&) { throw std::runtime_error("handler failed"); };
    jaal::headless<Fragile> h(opt);
    h.send(Fragile::Boom{});
    h.send(Fragile::Add{"x"});
    if (h.model().lines.back() != "x") return 601;
    return 0;
}

// ── 7. a slow update is reported, by message, with or without trace ──────
// The loop thread is the UI: an update over budget is a dropped frame. It
// must name itself (its message) instead of hiding in a profile.
struct Slowpoke {
    struct Model { int n = 0; };
    struct Quick {}; struct Slow {};
    using Msg = std::variant<Quick, Slow>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model& m, Quick) { ++m.n; return {}; }
    static Cmd update(Model& m, Slow) { std::this_thread::sleep_for(6ms); ++m.n; return {}; }
};

int slow_fold_reported() {
    std::vector<std::size_t> which;
    std::string leaf;
    jaal::kernel::options opt;
    opt.fold_budget_time = 3ms;
    opt.slow = [&](std::string_view name, std::size_t i, std::chrono::nanoseconds took) {
        if (took >= 3ms) { which.push_back(i); leaf = name; }
    };
    jaal::headless<Slowpoke> h(opt);
    h.send(Slowpoke::Quick{});
    h.send(Slowpoke::Slow{});
    h.send(Slowpoke::Quick{});
    if (h.model().n != 3) return 701;
    if (which != std::vector<std::size_t>{1}) return 702;   // the Slow alternative, only
    if (h.kernel().slow_folds() != 1) return 703;
    if (leaf.find("Slow") == std::string::npos) return 704;   // the hook gets the name too
    return 0;
}

// ── 8. ...and the report names the LEAF, through a variant of variants ──
// "message #9" sent a reader to count alternatives in a 17-domain tree
// (and to the wrong one: hand's #9 was a domain, not the dropdown it looked
// like). The name is the type the update() overload took.
namespace names {
struct Open {}; struct Close {};
using Inner = std::variant<Open, Close>;
struct Root : std::variant<int, Inner> { using variant::variant; };
}  // namespace names

int slow_fold_named() {
    namespace m = jaal::detail::msgname;
    if (m::name(names::Root{names::Inner{names::Close{}}}).find("Close") == std::string_view::npos) return 801;
    if (m::name(names::Root{7}) != "int") return 802;
    if (m::name(names::Inner{names::Open{}}).find("names::Open") == std::string_view::npos) return 803;
    return 0;
}

}  // namespace

int main() {
    int (*const checks[])() = {skip_keeps_model, carry_on_keeps_going, stop_quits, task_fault_reported,
                               task_fault_stops_by_default, subscribe_fault_keeps_subs,
                               view_fault_skips_and_stops,
                               shutdown_bounded, throwing_handler, slow_fold_reported, slow_fold_named};
    for (auto f : checks)
        if (int r = f()) {
            std::fprintf(stderr, "fault_test: check %d failed\n", r);
            return 1;
        }
    return 0;
}
