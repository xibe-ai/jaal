#pragma once
// jaal::run<P>() — run a program for real: kernel + native reactor + signals
// + whatever the host brings.
//
//   int main() { return jaal::run<Counter>(); }                // no host input
//   int main() { tui t; return jaal::run<Editor>(t); }         // a host
//
// The loop (docs/design.md §5.2), with nothing simulated:
//
//   1. start the kernel (init + init Cmd); its mailbox wakes the reactor
//   2. let the host register its handles (a tty fd, a listening socket, an
//      X11 connection) with the reactor
//   3. wait until the next deadline, a wake, a signal, or a host handle
//   4. signals and host events go to the program's on(model, event); step
//   5. let the host draw (if it draws); repeat until quit; finish()
//
// ── the host interface ───────────────────────────────────────────────────
// Everything is optional. A host provides what it needs:
//
//   struct my_host {
//       using event_type = std::variant<KeyEvent, MouseEvent>;   // what it emits
//
//       // 2. register handles; keep the registrations, they unwatch on drop
//       void attach(jaal::host_context<my_host>& cx);
//
//       // 3→4. one of the host's handles is ready: read it and emit events
//       void on_ready(jaal::host_context<my_host>& cx, const jaal::readiness& r);
//
//       // a signal arrived. Called BEFORE it's routed to the program, for
//       // signals that are the host's business: a terminal host answers
//       // sig::resize by asking the terminal its new size and emitting a
//       // resize event, since the program can't ask the terminal itself.
//       void on_signal(jaal::host_context<my_host>& cx, jaal::sig s);
//
//       // 5. after each step that changed the model: draw
//       template <class K> void present(K& kernel);
//
//       // optional: a frame present() couldn't finish (a renderer that
//       // backed off a congested terminal). While true, present() is called
//       // again even with no model change, and wait_hint() bounds how long
//       // the loop sleeps before that retry.
//       bool owes_frame() const;
//       std::optional<std::chrono::nanoseconds> wait_hint() const;  // any duration
//
//       // optional, for a host that paces its frames: when present() is
//       // next owed, as an absolute time (now or earlier = owed now). The
//       // loop sleeps until then and, once it has passed, calls present()
//       // whatever owes_frame() says on waking (frame_deadline, below): a
//       // deadline re-decided from a late wake-up can't lose a frame.
//       std::optional<std::chrono::steady_clock::time_point> present_due() const;
//
//       // effects/sources beyond core: handle(E), start_source/stop_source
//
//       // teardown, before the kernel finishes (restore the terminal, ...)
//       void release();
//   };
//
// The host emits events through host_context::emit(ev). Each goes to the
// program's on(model, ev) on the model as it is right then, and is folded
// before the next one (the ^T m o rule).
//
// Signals are input too: a program handles them with
// `static std::optional<Msg> on(const Model&, jaal::sig)`. A program that
// doesn't turn interrupt/terminate/hangup into a message stops with
// 128 + signo (130 for Ctrl+C), so it's never left un-killable because it
// forgot to ask. And once the loop has ended, the handlers come OFF before
// shutdown runs (D34): shutdown can take seconds, and a second ^C during it
// must kill the process, not queue a signal nobody is reading any more.

#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../core/program.hpp"
#include "../core/sub.hpp"
#include "../meta/declares.hpp"
#include "../platform/clock.hpp"
#include "../platform/select.hpp"
#include "../platform/signal.hpp"
#include "kernel.hpp"
#include "teardown.hpp"
#include "timer_heap.hpp"

namespace jaal {

using platform::sig;
using platform::signal_set;
using platform::readiness;
using platform::interest;

// ── host interface ───────────────────────────────────────────────────────

/// A host with no screen and no input of its own: signals only.
struct headless_host {};

namespace detail::run {

// The host's event type, or none for a host that emits nothing.
template <class H> struct host_events { using type = kernel::no_events; };
template <class H> requires requires { typename H::event_type; }
struct host_events<H> { using type = typename H::event_type; };

// The event type the KERNEL sees: the host's, with sig folded in, so one
// on() overload set takes both.
//   no events                         → sig
//   host event E (not a variant)      → variant<E, sig>
//   host event variant<A...>          → variant<A..., sig> (unless present)
template <class E> struct with_signals { using type = std::variant<E, sig>; };
template <> struct with_signals<kernel::no_events> { using type = sig; };
template <> struct with_signals<sig> { using type = sig; };
template <class... A> struct with_signals<std::variant<A...>> {
    using type = std::conditional_t<(std::same_as<A, sig> || ...),
                                    std::variant<A...>,
                                    std::variant<A..., sig>>;
};

inline constexpr signal_set all_signals{sig::interrupt, sig::terminate, sig::hangup,
                                        sig::resize, sig::child};

constexpr int exit_code_for(sig s) noexcept {
    switch (s) {
        case sig::interrupt: return 128 + 2;    // SIGINT
        case sig::terminate: return 128 + 15;   // SIGTERM
        case sig::hangup:    return 128 + 1;    // SIGHUP
        default:             return 128;
    }
}

// Tokens the driver owns; host tokens start above these.
inline constexpr std::uint64_t kSignalToken = 1;
inline constexpr std::uint64_t kFirstHostToken = 1u << 16;

// A host event, as the kernel's event type (which also carries signals).
template <class KE, class HE>
KE to_kernel_event(const HE& ev) {
    if constexpr (std::same_as<HE, KE>)
        return ev;                                  // same type: pass through
    else if constexpr (requires { std::variant_size<HE>::value; })
        return std::visit([](const auto& e) { return KE{e}; }, ev);   // variant → wider variant
    else
        return KE{ev};                              // one type → the variant holding it
}

// The kernel's host is an adapter over the user's host: it forwards
// effects and sources (handle / start_source / stop_source) when the user's
// host has them, and nothing else. kernel.hpp's HostFor checks the program's
// row against exactly these, so a missing handler is still a compile error.
template <class H, class KE>
struct forward_host {
    H& h;
    using event_type = KE;
    template <class E> requires requires(H& x, E e) { x.handle(std::move(e)); }
    decltype(auto) handle(E e) { return h.handle(std::move(e)); }   // keeps an answer
    template <class E, class Msg> requires requires(H& x, E e, Sink<Msg> s) { x.handle(std::move(e), std::move(s)); }
    decltype(auto) handle(E e, Sink<Msg> s) { return h.handle(std::move(e), std::move(s)); }   // answers later
    template <class Pay, class Key, class Msg>
        requires requires(H& x, const Pay& p, const Key& k, Sink<Msg> s) { x.start_source(p, k, s); }
    void start_source(const Pay& p, const Key& k, Sink<Msg> s) { h.start_source(p, k, std::move(s)); }
    template <class D, class Key>
        requires requires(H& x, std::type_identity<D> d, const Key& k) { x.stop_source(d, k); }
    void stop_source(std::type_identity<D> d, const Key& k) { h.stop_source(d, k); }
};

}  // namespace detail::run

template <class H>
using host_event_t = typename detail::run::host_events<H>::type;

template <class H>
using kernel_event_t = typename detail::run::with_signals<host_event_t<H>>::type;

namespace detail::run {
/// Does the host still owe a frame it tried to draw and couldn't finish?
/// A host that defers (a terminal renderer backing off a congested tty)
/// says so with owes_frame(); present() is then called again even though the
/// model hasn't changed, so the deferred frame gets its retry.
template <class H>
bool host_owes_frame(const H& h) {
    if constexpr (requires { { h.owes_frame() } -> std::convertible_to<bool>; })
        return h.owes_frame();
    else
        return false;
}

/// When the host next owes a present(): an ABSOLUTE time, so a wake-up a
/// little late still finds it passed. Optional; nullopt = nothing scheduled.
template <class H>
auto host_present_due(const H& h) {
    if constexpr (requires { h.present_due(); }) return h.present_due();
    else return std::optional<platform::steady_clock::time_point>{};
}
}  // namespace detail::run
using detail::run::host_owes_frame;
using detail::run::host_present_due;

/// A frame deadline, held to. A loop driving a host (run(), a foreign run
/// loop, a test driver) asks when the host's next frame is due, sleeps until
/// then, and wakes. The bug this type rules out is asking AGAIN on waking and
/// believing the answer: a host that re-decides its deadline from the wake-up
/// time ("past the latch point: the next refresh") says "not yet" to every
/// wake, each a hair late, and its frame is never drawn. Found in mayag on
/// Win32: a hover highlight (no model change) waited p50 450 ms, up to 1 s,
/// for some unrelated message to draw it.
///
/// So: an armed deadline is owed once it has passed, whatever the host says
/// after; and until present() runs it only moves EARLIER -- re-asking can't
/// push a frame back. present() is the host's chance to book a later one (hold
/// the draw for a vblank), and the loop re-arms from its answer.
template <class TimePoint>
class frame_deadline {
  public:
    /// Before sleeping: the host's answer to "when is the next frame due?".
    void arm(std::optional<TimePoint> due) noexcept {
        if (due && (!armed_ || *due < *armed_)) armed_ = due;
    }
    /// After waking: an armed deadline has come, so present() is owed.
    [[nodiscard]] bool passed(TimePoint now) const noexcept { return armed_ && now >= *armed_; }
    /// The armed deadline: a wake-up like a timer's.
    [[nodiscard]] std::optional<TimePoint> at() const noexcept { return armed_; }
    /// present() ran: the host had its chance, and is asked afresh.
    void presented() noexcept { armed_.reset(); }

  private:
    std::optional<TimePoint> armed_;
};

// ── for hosts that drive the kernel themselves ──────────────────────────────
//
// run() is the usual loop. A host that must turn the kernel from a loop it
// does not own (Cocoa's run loop, an engine's frame, a headless test driver)
// builds a kernel::kernel and steps it itself; these are the pieces run()
// uses to do that, public so such a host never reaches into detail::.

/// The kernel's view of a host: forwards effects and sources, nothing else.
template <class H, class KE>
using forward_host = detail::run::forward_host<H, KE>;

/// A host event as the kernel's event type (signals folded in).
template <class KE, class HE>
[[nodiscard]] KE to_kernel_event(const HE& ev) { return detail::run::to_kernel_event<KE>(ev); }

/// The signals run() listens for, and the exit code each ends a program with.
inline constexpr signal_set all_signals = detail::run::all_signals;
[[nodiscard]] constexpr int exit_code_for(sig s) noexcept { return detail::run::exit_code_for(s); }

struct run_options {
    kernel::options kernel{};
    /// Stop with 128+signo on interrupt/terminate/hangup that the program
    /// didn't handle. Turn off for a program that must never stop that way.
    bool default_signal_exit = true;

    /// Told the seed Cmd::random ran from, once, at start-up. A real run
    /// picks its own seed (kernel::options::random_seed == 0), so a program
    /// that wants its bugs to be reproducible logs it here and passes it
    /// back as random_seed to replay the same draws. Unset = not reported.
    std::function<void(std::uint64_t)> on_seed;

    /// The shortest gap between two present() calls. 0 = draw after every
    /// step that changed the model (the default). A draw that comes too
    /// soon is not dropped: it is OWED, the loop wakes when the gap is up,
    /// and present() then draws the model as it is at that moment. So a
    /// burst of output spread over many wakes is a few frames, not one per
    /// wake, and the last change always reaches the screen. 16ms caps a
    /// host at 60 frames a second. (docs/decisions.md D40)
    ///
    /// The first frame and the frame after quit are never held back: a
    /// program's first screen and its last one are both drawn at once.
    std::chrono::milliseconds min_present_interval{0};
};

/// Durability for run<P>(): a model to resume from, and a journal hook.
///
///   jaal::durable<App> d;
///   d.resume = jaal::replay<App>(load_journal());     // empty journal = fresh start
///   d.journal = [&](const App::Msg& m) { append(m); };
///   return jaal::run<App>(host, opt, std::move(d));
///
/// `journal` sees every message update() folds, in fold order, BEFORE it's
/// folded: write it durably there and replay<App>() of what you wrote
/// rebuilds the model exactly (update is pure). `resume` skips init();
/// `resume_cmd` is one-shot work a restarted program must redo.
template <Program P>
struct durable {
    std::optional<typename P::Model>                resume;
    cmd_of<P>                                       resume_cmd = cmd_of<P>::none();
    std::function<void(const typename P::Msg&)>     journal;
};

template <Program P, class H> int run(H& host, run_options opt, durable<P> d, prog::flags_t<P> flags = {});

/// What a host gets from run(): the reactor to watch its handles with, and
/// a way to hand events to the program.
///
/// Templated on the EVENT type, not on `H`. The scar this closes:
/// `host_context<H>` used to be an alias for `H`, so a derived host that
/// inherited `attach(host_context<Base>&)` from a base couldn't be called
/// with the `host_context<Derived>&` that jaal materialised — the
/// `if constexpr (requires { ... })` probe returned false and the hook was
/// silently skipped. Keying on the event type instead means every host in
/// the same hierarchy shares one `host_context` type (they all have the
/// same event_type, or they aren't in the same hierarchy), so inheritance
/// works the way you'd expect. check_hosts<H,P,K>() still catches
/// signature drift; this just removes the false conflict.
template <class Event>
class basic_host_context {
public:
    using reactor = platform::native_reactor;
    using event   = Event;
    /// Watch a handle. Keep the registration: dropping it unwatches. The
    /// token passed to on_ready() is `token` (host tokens can't collide
    /// with the driver's).
    [[nodiscard]] result<typename reactor::registration>
    watch(typename reactor::handle h, interest what, std::uint64_t token) {
        return r_.watch(h, what, token + detail::run::kFirstHostToken);
    }

    /// Hand one event to the program: on(model, event) runs now and its Msg
    /// is folded. Returns how many Msgs it produced (0 or 1), so a host can
    /// tell "handled" from "nobody wanted this": a terminal host stops on an
    /// unhandled Ctrl+C, which raw mode delivers as a key, not a SIGINT.
    std::size_t emit(const event& ev) { return emit_(ev); }

    /// End the program with an exit code (the terminal went away, ...).
    void stop(int code) { stop_(code); }

    [[nodiscard]] reactor& native_reactor() noexcept { return r_; }

private:
    template <Program P2, class H2> friend int run(H2&, run_options, durable<P2>, prog::flags_t<P2>);
    basic_host_context(reactor& r, std::function<std::size_t(const event&)> e, std::function<void(int)> s)
        : r_(r), emit_(std::move(e)), stop_(std::move(s)) {}
    reactor&                                  r_;
    std::function<std::size_t(const event&)>  emit_;
    std::function<void(int)>                  stop_;
};

/// The context type spelled the way host code writes it: `host_context<H>`.
/// It's an alias for `basic_host_context<H::event_type>`, so
/// `host_context<Base>` and `host_context<Derived>` are THE SAME TYPE when
/// Derived inherits Base's event_type — which fixes the derived-host
/// inheritance trap the review flagged.
template <class H>
using host_context = basic_host_context<host_event_t<H>>;

/// Run P on the native platform with host H. Returns the exit code.
// ── host optional hooks: near-miss detection ────────────────────────────
//
// Every hook below is called with `if constexpr (requires { ... })` —
// silently skipped when the callable shape doesn't fit. That once bit
// maya's `terminal_host::attach`: it took `host_context<base_host>&`
// instead of `host_context<terminal_host>&`, so a derived context never
// matched, attach never ran, and xibe took no keys until a user filed
// a bug.
//
// The trick from core/program.hpp's check_hooks: pair each
// `if constexpr (requires-shape)` with a separate "does H even name this
// member?" probe. Then, once, at kernel::run start, static_assert that
// (declares && !shape) is impossible — the host has this member but its
// signature has drifted. Missing entirely is fine (the host opted out).
//
// The probe is JAAL_DECLARES_MEMBER (meta/declares.hpp), which answers on
// the member's NAME and is blind to its shape. The obvious spelling,
// `requires { &H::present; }`, is not: a template member has no single
// address and an overload set is ambiguous, so both report "absent". Our
// own terminal host declares present / present_frame / handle as
// templates, so that spelling made the check structurally blind to
// exactly the hooks it was added to protect — a host whose present()
// drifted compiled clean and simply never drew a frame. See the header
// for the mechanism.

namespace detail::run {

/// std::optional of any std::chrono::duration: what wait_hint() may return.
template <class T> inline constexpr bool is_optional_duration = false;
template <class R, class Per>
inline constexpr bool is_optional_duration<std::optional<std::chrono::duration<R, Per>>> = true;
template <class T>
concept optional_duration = is_optional_duration<std::remove_cvref_t<T>>;

JAAL_DECLARES_MEMBER(host_declares_attach,     attach);
JAAL_DECLARES_MEMBER(host_declares_on_ready,   on_ready);
JAAL_DECLARES_MEMBER(host_declares_on_signal,  on_signal);
JAAL_DECLARES_MEMBER(host_declares_present,    present);
JAAL_DECLARES_MEMBER(host_declares_release,    release);
JAAL_DECLARES_MEMBER(host_declares_wait_hint,  wait_hint);
JAAL_DECLARES_MEMBER(host_declares_owes_frame, owes_frame);
JAAL_DECLARES_MEMBER(host_declares_present_due, present_due);

template <class H, class P, class K>
consteval void check_hosts() {
    if constexpr (host_declares_attach<H>) {
        static_assert(requires(H& h, host_context<H>& c) { h.attach(c); },
            "jaal: H::attach is declared but its signature doesn't accept "
            "host_context<H>&. Since host_context is aliased on event_type, "
            "this typically means the hook was written for a host whose "
            "event_type differs from H's, or the parameter list is otherwise "
            "wrong. Expected: void attach(jaal::host_context<H>&).");
    }
    if constexpr (host_declares_on_ready<H>) {
        static_assert(
            requires(H& h, host_context<H>& c, const readiness& r) { h.on_ready(c, r); },
            "jaal: H::on_ready is declared but its signature doesn't match. "
            "Expected: void on_ready(jaal::host_context<H>&, const jaal::readiness&).");
    }
    if constexpr (host_declares_on_signal<H>) {
        static_assert(
            requires(H& h, host_context<H>& c, sig s) { h.on_signal(c, s); },
            "jaal: H::on_signal is declared but its signature doesn't match. "
            "Expected: void on_signal(jaal::host_context<H>&, jaal::sig).");
    }
    if constexpr (host_declares_present<H>) {
        static_assert(requires(H& h, K& k) { h.present(k); },
            "jaal: H::present is declared but its signature doesn't match. "
            "Expected: template<class K> void present(K&) — K is the kernel "
            "type run<P>() constructs. A wrong shape means the host never "
            "draws.");
    }
    if constexpr (host_declares_release<H>) {
        static_assert(requires(H& h) { h.release(); },
            "jaal: H::release is declared but its signature doesn't match. "
            "Expected: void release() — no arguments. A wrong shape means "
            "teardown skips the host's shutdown step (leaves the terminal in "
            "a bad mode, closes the wrong handles).");
    }
    if constexpr (host_declares_wait_hint<H>) {
        static_assert(
            requires(H& h) {
                { h.wait_hint() } -> detail::run::optional_duration;
            },
            "jaal: H::wait_hint is declared but its signature doesn't match. "
            "Expected: std::optional<std::chrono::duration<...>> wait_hint() const "
            "(milliseconds, or nanoseconds for a frame pacer). "
            "A wrong shape means the loop won't wake for the host's deferred "
            "frames — keystrokes will draw the PREVIOUS model until an "
            "unrelated event arrives (real bug seen when maya ran on jaal).");
    }
    if constexpr (host_declares_owes_frame<H>) {
        static_assert(
            requires(const H& h) { { h.owes_frame() } -> std::convertible_to<bool>; },
            "jaal: H::owes_frame is declared but its signature doesn't match. "
            "Expected: bool owes_frame() const.");
    }
    if constexpr (host_declares_present_due<H>) {
        static_assert(
            requires(const H& h) {
                { h.present_due() } -> std::same_as<std::optional<platform::steady_clock::time_point>>;
            },
            "jaal: H::present_due is declared but its signature doesn't match. "
            "Expected: std::optional<std::chrono::steady_clock::time_point> present_due() const. "
            "A wrong shape means the loop can't hold the host to its frame "
            "deadlines, and a frame re-decided on a late wake-up is never drawn.");
    }
}

}  // namespace detail::run


template <Program P, class H>
int run(H& host, run_options opt, durable<P> d, prog::flags_t<P> flags) {
    using KE = kernel_event_t<H>;
    using K  = kernel::kernel<P, KE, platform::steady_clock>;
    namespace pf = platform;
    detail::run::check_hosts<H, P, K>();

    auto reactor = pf::native_reactor::create();
    if (!reactor) {
        std::fprintf(stderr, "jaal: can't create reactor: %.*s\n",
                     static_cast<int>(reactor.error().what.size()), reactor.error().what.data());
        return 70;                                  // EX_SOFTWARE
    }
    auto waker = reactor->waker();

    auto sigs = pf::native_signals::install(detail::run::all_signals);
    std::optional<typename pf::native_reactor::registration> sig_reg;
    if (sigs) {
        auto r = reactor->watch(sigs->handle(), interest::read, detail::run::kSignalToken);
        if (r) sig_reg.emplace(std::move(*r));
    }
    // The signal source the teardown guard will own. It has to be watchable
    // for as long as the loop runs and released before shutdown, and those
    // are the guard's job, not this function's.
    using sig_source = decltype(sigs);

    detail::run::forward_host<H, KE> fwd{host};

    auto wake = [waker] { waker.wake(); };
    // Not `K k = c ? K::start_from(...) : K::start(...)`: MSVC materialises
    // the conditional's operands and then wants kernel's deleted move
    // constructor (C2280). Each `return` of a prvalue is guaranteed elision
    // everywhere.
    K k = [&]() -> K {
        if (d.resume)
            return K::start_from(fwd, std::move(*d.resume), std::move(d.resume_cmd),
                                 platform::steady_clock{}, opt.kernel, wake, std::move(d.journal));
        return K::start(fwd, platform::steady_clock{}, opt.kernel, wake, std::move(d.journal), flags);
    }();

    // Shutdown order, owned by a destructor (kernel/teardown.hpp): signals
    // off, then host.release(), then kernel.finish(). Declared here so it
    // runs on EVERY path out of this function, including an exception thrown
    // by a host callback (which used to skip release() entirely and shut the
    // kernel down with the signal handlers still installed).
    kernel::teardown<K, H, sig_source> guard{k, host, std::move(sigs)};

    // Before any of the program's messages are folded: a crash in the first
    // step should still have the seed in the log.
    if (opt.on_seed) opt.on_seed(k.seed_used());

    // Host events arriving from on_ready() route immediately, one at a time.
    host_context<H> cx(
        *reactor,
        [&]([[maybe_unused]] const host_event_t<H>& ev) -> std::size_t {
            if constexpr (!std::same_as<host_event_t<H>, kernel::no_events>)
                return k.route(detail::run::to_kernel_event<KE>(ev), fwd);
            else
                return 0;
        },
        [&](int code) { k.stop(code); });

    if constexpr (requires { host.attach(cx); }) host.attach(cx);

    // The first frame is drawn unconditionally: a program whose init()
    // changed nothing still has a screen to show.
    bool first_frame = true;
    // Pacing (run_options::min_present_interval, D40). A frame that was due
    // but came too soon is owed, and drawn when `next_present` arrives.
    std::optional<platform::steady_clock::time_point> next_present;
    bool frame_owed = false;
    // The host's frame deadline, held to (frame_deadline): once one the loop
    // slept for has passed, present() is owed whatever the host says now.
    frame_deadline<platform::steady_clock::time_point> host_due;

    for (;;) {
        auto t = k.step(fwd);
        // Draw when the model changed, or when the host says it owes a frame
        // (an animation tick, a deferred write). NOT on every step that
        // folded nothing: that clause made every idle wakeup a frame, so an
        // event the program ignored (a key its on() maps to nullopt) was
        // drawn anyway. Measured with maya's host: 1500 frames for 1500
        // ignored keys, 67 us of CPU per key against the old loop's 20.
        if constexpr (requires { host.present(k); }) {
            const auto now = platform::steady_clock{}.now();
            if (t.model_changed || host_owes_frame(host) || host_due.passed(now)) frame_owed = true;
            const bool paced = opt.min_present_interval.count() > 0;
            const bool due = !paced || !next_present || now >= *next_present;
            if (first_frame || t.quit() || (frame_owed && due)) {
                first_frame = false;
                frame_owed = false;
                host.present(k);
                host_due.presented();
                if (paced) next_present = now + opt.min_present_interval;
            }
        }
        // present() can itself end the program: a host that reports a view
        // fault (kernel::view_faulted) with the stop policy calls stop() from
        // in there. Ask the kernel, not the stale turn — otherwise the loop
        // goes on to wait for input that will never come, and a program whose
        // draw throws hangs instead of quitting.
        if (t.quit() || k.quitting()) break;

        auto timeout = kernel::timeout_from<platform::steady_clock>(
            k.clock().now(), k.next_deadline());
        // An owed frame is a deadline like a timer: wake for it.
        if (frame_owed && next_present) {
            const auto w = kernel::timeout_from<platform::steady_clock>(
                platform::steady_clock{}.now(), *next_present);
            timeout = timeout ? std::min(*timeout, *w) : *w;
        }
        // The host's next frame, armed. Not while a frame is already owed and
        // waiting out the pacing interval: that wake is `next_present`, and a
        // passed deadline here would spin the loop until it came.
        if constexpr (requires { host.present(k); }) {
            host_due.arm(host_present_due(host));
            if (const auto at = host_due.at(); at && !frame_owed) {
                const auto w = kernel::timeout_from<platform::steady_clock>(
                    platform::steady_clock{}.now(), *at);
                timeout = timeout ? std::min(*timeout, *w) : *w;
            }
        }
        // The host may owe work of its own that no handle will announce: a
        // renderer that coalesced a frame (the terminal was congested) and
        // needs to be asked again shortly, or bytes still queued for a slow
        // tty. It says how soon with wait_hint(); the loop waits no longer.
        // Found running maya on jaal in a real pty: maya's renderer defers a
        // frame and relies on its own loop to retry within a few ms, so under
        // jaal every keystroke drew the PREVIOUS model — the owed frame sat
        // unpainted until the next event came along.
        //
        // Any duration works (milliseconds, or nanoseconds for a frame pacer).
        if constexpr (requires { host.wait_hint(); }) {
            if (const auto h = host.wait_hint()) {
                const auto ns = std::max(std::chrono::ceil<std::chrono::nanoseconds>(*h),
                                         std::chrono::nanoseconds{0});
                timeout = timeout ? std::min(*timeout, ns) : ns;
            }
        }
        auto res = reactor->wait(timeout);
        if (!res) {
            std::fprintf(stderr, "jaal: reactor wait failed: %.*s\n",
                         static_cast<int>(res.error().what.size()), res.error().what.data());
            k.stop(70);
            continue;
        }

        for (std::uint8_t i = 0; i < res->count; ++i) {
            const auto& r = res->ready[i];
            if (r.token == detail::run::kSignalToken) {
                if (!guard.signals()) continue;
                for (auto s : guard.signals()->take()) {
                    // The HOST sees it first. Some signals are the host's
                    // business before they're the program's: SIGWINCH means
                    // "the terminal changed size", and only the host can ask
                    // the terminal for its new size and hand the program a
                    // resize event it can use. Without this a terminal host
                    // had no way to learn about a resize at all — it only
                    // sees its own handles, and the signal pipe isn't one.
                    if constexpr (requires { host.on_signal(cx, s); }) host.on_signal(cx, s);
                    const auto produced = k.route(KE{s}, fwd);
                    if (produced == 0 && opt.default_signal_exit
                        && (s == sig::interrupt || s == sig::terminate || s == sig::hangup))
                        k.stop(detail::run::exit_code_for(s));
                }
            } else if (r.token >= detail::run::kFirstHostToken) {
                if constexpr (requires { host.on_ready(cx, r); }) {
                    readiness mine = r;
                    mine.token -= detail::run::kFirstHostToken;
                    host.on_ready(cx, mine);
                }
            }
        }
        // A wake just means "the mailbox has messages": step() drains it.
    }
    sig_reg.reset();              // unwatch the pipe before the source goes
    return guard.exit_code();     // signals off, release(), finish()
}

template <Program P, class H>
int run(H& host, run_options opt) { return run<P>(host, std::move(opt), durable<P>{}); }

template <Program P, class H>
int run(H& host) { return run<P>(host, run_options{}, durable<P>{}); }

/// Run P with no host of its own (signals, timers, tasks, streams).
template <Program P>
int run(run_options opt = {}) {
    headless_host h;
    return run<P>(h, opt);
}

}  // namespace jaal
