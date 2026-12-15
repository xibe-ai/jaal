// Compile-fail cases for the kernel's host checks.

#include <jaal/core/core_fx.hpp>
#include <jaal/core/child.hpp>
#include <jaal/core/program.hpp>
#include <jaal/host/headless.hpp>
#include <jaal/kernel/run.hpp>
#include <jaal/kernel/teardown.hpp>
#include <jaal/kernel/timeline.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <variant>

struct Key { char c; };
struct Click { int x, y; };
struct Scroll { int dy; };

struct App {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
    static Msg on(const Model&, const Scroll&) { return S{}; }
};

#if JAAL_CASE == 1
// the program handles scroll events; the host only sends keys and clicks,
// so every event would be dropped
jaal::headless<App, std::variant<Key, Click>> h;
#elif JAAL_CASE == 20
// Event lists Click, but there is no on() for it: clicks would be dropped
struct Partial {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    using Event = std::variant<Key, Click>;
    static Cmd update(Model&, S) { return {}; }
    static Msg on(const Model&, const Key&) { return S{}; }
};
jaal::headless<Partial> h;
#elif JAAL_CASE == 2
// a model that shares a mutable Doc: a copy isn't a snapshot, so a
// timeline over it would show the wrong past
struct Shared {
    struct Doc { int words = 0; };
    struct Model { std::shared_ptr<Doc> doc = std::make_shared<Doc>(); };
    struct Edit {};
    using Msg = std::variant<Edit>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model& m, Edit) { ++m.doc->words; return {}; }
};
jaal::timeline<Shared> t({});
#elif JAAL_CASE == 3
// Wrap isn't a case of the parent's Msg: the child's messages would have
// nowhere to go
struct Stray { App::Msg msg; };
struct Parent {
    struct Model { App::Model child; };
    using Msg = std::variant<int>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, int) { return {}; }
};
auto c = jaal::child<App, Parent, Stray>::init(*new App::Model);
#elif JAAL_CASE == 4
// a Msg case with no update: the error names the case and the line to add
struct Counter {
    struct Model { int n = 0; };
    struct Inc {};
    struct Reset {};
    using Msg = std::variant<Inc, Reset>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model& m, Inc) { ++m.n; return {}; }
};
jaal::headless<Counter> h;
#elif JAAL_CASE == 5
// update returns an effect the program's Cmd doesn't list
struct Beep {};
using beep = jaal::pure_fx<Beep, "beep">;
struct Noisy {
    struct Model {};
    struct Go {};
    using Msg = std::variant<Go>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, Go) { return Beep{}; }
};
#elif JAAL_CASE == 6
// shutting the kernel down by hand: finish() needs a teardown_key, and only
// kernel::teardown can make one, so the order (signals off, host.release(),
// finish) can't be taken apart. A kernel that shuts down with its signal
// handlers still installed is unkillable by ^C for the whole grace (D34/D35).
void f() {
    struct Counter {
        struct Model { int n = 0; };
        struct Inc {};
        using Msg = std::variant<Inc>;
        using Cmd = jaal::Cmd<Msg>;
        static Cmd update(Model& m, Inc) { ++m.n; return {}; }
    };
    jaal::recorder rec;
    auto k = jaal::kernel::kernel<Counter>::start(rec);
    (void)std::move(k).finish();
}
#elif JAAL_CASE == 7
// forging the key: its constructor is private, so a caller can't make one
// to get at finish().
void f() { (void)jaal::kernel::teardown_key{}; }
#elif JAAL_CASE == 8
// a missing leaf two levels down: the error must name the LEAF and the PATH
// it was reached by, not just "Msg".
struct CEnter {}; struct CBack {}; struct CSubmit {};
using ComposerMsg = std::variant<CEnter, CBack, CSubmit>;
struct Nested {
    struct Model { int n = 0; };
    using Msg = std::variant<ComposerMsg>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, CEnter) { return {}; }
    static Cmd update(Model&, CBack)  { return {}; }
    // CSubmit: no handler, and ComposerMsg didn't opt into group handling
};
jaal::headless<Nested> h;
#elif JAAL_CASE == 9
// a host effect that answers with something that isn't the program's Msg:
// named, rather than a wall of std::optional template errors.
struct Ping {};
using ping = jaal::pure_fx<Ping, "ping">;
struct Pinger {
    struct Model { int n = 0; };
    struct Go {};
    using Msg = std::variant<Go>;
    using Cmd = jaal::Cmd<Msg, ping>;
    static Cmd update(Model&, Go) { return Cmd(Ping{}); }
};
struct bad_host { std::string handle(Ping) { return "pong"; } };
void f() {
    bad_host h;
    auto k = jaal::kernel::kernel<Pinger, jaal::kernel::no_events,
                                  jaal::platform::sim_clock>::start(h);
    k.dispatch(Pinger::Go{});
    k.step(h);
}
#elif JAAL_CASE == 10 || JAAL_CASE == 11
// A child that reports (D41).
struct Kid {
    struct Model { int n = 0; };
    struct Poke {};
    using Msg = std::variant<Poke>;
    struct Done {};
    struct Other {};
    using Out = std::variant<Done>;
    using Cmd = jaal::Cmd<Msg, jaal::fx::report<Out>>;
#  if JAAL_CASE == 10
    static Cmd update(Model&, Poke) { return Cmd::report(Done{}); }
#  else
    // 11: reporting something the child's Out doesn't list
    static Cmd update(Model&, Poke) { return Cmd::report(Other{}); }
#  endif
};
struct Parent {
    struct ToKid { Kid::Msg msg; };
    struct FromKid { Kid::Out out; };
    using Msg = std::variant<ToKid, FromKid>;
    using Cmd = jaal::Cmd<Msg>;
#  if JAAL_CASE == 10
    // 10: embedded WITHOUT saying where its reports go
    using K = jaal::child<Kid, Parent, ToKid>;
#  else
    using K = jaal::child<Kid, Parent, ToKid, FromKid>;
#  endif
    struct Model { Kid::Model kid; };
    static Cmd update(Model& m, ToKid t) { return K::update(m.kid, std::move(t)); }
    static Cmd update(Model&, FromKid) { return {}; }
};
void f() {
    Parent::Model m;
    (void)Parent::update(m, Parent::ToKid{Kid::Poke{}});
}
#elif JAAL_CASE == 12
// A drifted init: pair-returning shape from an older jaal. Without the
// near-miss check this compiles and the kernel silently value-initialises
// the Model — the exact bug that hit XibeApp.
struct DriftInit {
    struct Model { int n = 0; };
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
    static std::pair<Model, Cmd> init() { return {Model{42}, {}}; }
};
template void jaal::detail::prog::check_hooks<DriftInit>();
#elif JAAL_CASE == 13
// A drifted subscribe: takes Model& (mutable), not const&. Const Model&
// won't bind, so has_subscribe fails and jaal thinks the program has no
// subscriptions — every timer/stream silently doesn't arm.
struct DriftSub {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    using Sub = jaal::Sub<Msg>;
    static Cmd update(Model&, S) { return {}; }
    static Sub subscribe(Model&) { return {}; }  // wrong: must accept const&
};
template void jaal::detail::prog::check_hooks<DriftSub>();
#elif JAAL_CASE == 14
// A drifted subs_key: takes Model& (mutable) instead of const&. The
// concept fails, subs_key gets ignored, subscribe() re-runs every message.
struct DriftKey {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    using Sub = jaal::Sub<Msg>;
    static Cmd update(Model&, S) { return {}; }
    static Sub subscribe(const Model&) { return {}; }
    static int subs_key(Model&) { return 0; }  // wrong: must be const Model&
};
template void jaal::detail::prog::check_hooks<DriftKey>();
#elif JAAL_CASE == 15
// A drifted host attach: takes host_context<BaseHost>& where BaseHost has
// a DIFFERENT event_type. Since host_context is now aliased on the event
// type, this is the true "wrong context" drift — still silently skipped
// without the check, still caught by check_hosts.
struct BaseHost { using event_type = std::variant<double>; };
struct DriftHost {
    using event_type = std::variant<int>;
    void attach(jaal::host_context<BaseHost>&) {}  // wrong event_type
};
struct HostApp {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
};
template void jaal::detail::run::check_hosts<
    DriftHost, HostApp, jaal::kernel::kernel<HostApp, std::variant<int>>>();
#elif JAAL_CASE == 16
// A drifted wait_hint: returns bare int instead of
// std::optional<milliseconds>. Silently skipped by the `if constexpr`
// probe today — the loop won't wake for the host's deferred frames, so
// keystrokes draw the PREVIOUS model.
struct WHHost {
    using event_type = std::variant<int>;
    int wait_hint() const { return 0; }            // wrong: must be optional<ms>
};
struct HostApp16 {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
};
template void jaal::detail::run::check_hosts<
    WHHost, HostApp16, jaal::kernel::kernel<HostApp16, std::variant<int>>>();
#elif JAAL_CASE == 17
// A drifted present(): the hook is a TEMPLATE, which is the shape every
// real renderer uses (it takes the kernel type). The original probe was
// `requires { &H::present; }`, and you cannot take the address of a member
// template — so the probe answered "no such member" for EVERY host with a
// present(), drifted or not, and this case compiled clean while the host
// silently never drew a single frame. meta/declares.hpp probes the name
// instead of its address, so the drift is visible now.
struct PresentHost {
    using event_type = std::variant<int>;
    template <class K> void present(K&, int) {}   // wrong: present(K&)
};
struct HostApp17 {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
};
template void jaal::detail::run::check_hosts<
    PresentHost, HostApp17, jaal::kernel::kernel<HostApp17, std::variant<int>>>();
#elif JAAL_CASE == 18
// The same blind spot on the PROGRAM side, and via the other shape that
// defeats an address-of probe: an OVERLOAD SET. `&P::view` is ambiguous
// when view is overloaded, so the old probe read this program as having
// no view() at all — and a program that cannot draw is not a program.
struct OverloadView {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
    // Neither overload is the required `static Out view(const Model&)`.
    static int view(int) { return 0; }
    static int view(double) { return 0; }
};
template void jaal::detail::prog::check_hooks<OverloadView>();
#elif JAAL_CASE == 19
// A hook INHERITED from a base, drifted there. This is the maya/xibe
// scar in its most general form: the drift is not even in the class you
// are looking at. Name lookup finds a base's member, so the pill collides
// with it and the check still fires.
struct WarmupBase {
    static int needs_warmup() { return 0; }   // wrong: bool(const Model&)
};
struct InheritedWarmup : WarmupBase {
    struct Model {};
    struct S {};
    using Msg = std::variant<S>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd update(Model&, S) { return {}; }
};
template void jaal::detail::prog::check_hooks<InheritedWarmup>();
#else
#  error "unknown JAAL_CASE"
#endif
