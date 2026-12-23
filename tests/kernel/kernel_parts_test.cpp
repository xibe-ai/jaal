// tests/kernel/kernel_parts_test.cpp — mailbox, timers, pool, loop_bound.
// Runtime behaviour; the tricky bits get their own check.

#include <jaal/core/co_owned.hpp>
#include <jaal/core/program.hpp>
#include <jaal/kernel/loop.hpp>
#include <jaal/kernel/mailbox.hpp>
#include <jaal/kernel/pool.hpp>
#include <jaal/kernel/timer_heap.hpp>
#include <jaal/platform/clock.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace k = jaal::kernel;
using jaal::platform::sim_clock;

struct Msg { int v; };

// ── loop_bound: a token can't be copied, moved, or forged ────────────────
static_assert(!std::is_copy_constructible_v<k::loop_token>);
static_assert(!std::is_move_constructible_v<k::loop_token>);
static_assert(!std::is_default_constructible_v<k::loop_token>);
static_assert(!std::is_constructible_v<k::loop_token>);
// loop_key's ctor is PRIVATE. It used to be public-and-explicit, and the
// justification was "you have to name loop_key, which is grep-able" — but
// grep-able is not a guarantee, and `loop_token t{loop_key{}}` was two
// characters of worker code away from forged proof. Now only the kernel
// (loop_detail::minter, loop_key's one friend) and the thread-CHECKED
// on_loop() can mint one.
static_assert(!std::is_default_constructible_v<k::loop_key>);
static_assert(!std::is_convertible_v<decltype(""), k::loop_key>);
// There is still no UNCHECKED static accessor: a captureless task body can
// call any function, so a loop_token::current() would hand a worker a token.
// on_loop() is the checked form — it aborts off the loop rather than
// returning proof — and loop_identity::token() is the kernel's own path,
// callable only from inside an armed region.
template <class T> concept has_current = requires { T::current(); };
static_assert(!has_current<k::loop_token>);
// A loop_identity is not itself proof — it ARMS the thread; proof comes from
// loop_identity::token(), which is only meaningful inside an armed region.
static_assert(!std::is_constructible_v<k::loop_token, k::loop_identity>);

static int mailbox_tests() {
    // wake fires only on empty → non-empty
    std::atomic<int> wakes{0};
    k::inbox<Msg> in([&] { ++wakes; });
    auto sink = in.sink();
    if (!sink.send(Msg{1})) return 1;
    if (!sink.send(Msg{2})) return 2;
    if (!sink.send(Msg{3})) return 3;
    if (wakes != 1) return 4;                       // coalesced

    std::vector<Msg> out;
    in.drain(out);
    if (out.size() != 3 || out[0].v != 1 || out[2].v != 3) return 5;
    if (!in.empty()) return 6;

    sink.send(Msg{4});
    if (wakes != 2) return 7;                       // empty again → wakes again
    in.drain(out);

    // many producers, no lost messages
    {
        k::inbox<Msg> multi;
        auto s = multi.sink();
        std::vector<std::jthread> ts;
        for (int t = 0; t < 8; ++t)
            ts.emplace_back([s, t] { for (int i = 0; i < 100; ++i) s.send(Msg{t * 100 + i}); });
        ts.clear();
        std::vector<Msg> all;
        multi.drain(all);
        if (all.size() != 800) return 8;
    }

    // close: later sends fail, nothing crashes
    in.close();
    if (sink.send(Msg{5})) return 9;

    // a sink outliving its inbox: send returns false
    jaal::Sink<Msg> orphan;
    {
        k::inbox<Msg> tmp;
        orphan = tmp.sink();
        if (!orphan.open()) return 10;
    }
    if (orphan.open() || orphan.send(Msg{1})) return 11;
    return 0;
}

static int timer_tests() {
    sim_clock c;
    k::timer_heap<sim_clock, Msg> h;
    std::vector<Msg> fired;

    // one-shot: not before its deadline
    h.after(c.now(), 100ms, Msg{1});
    c.advance(99ms);
    h.collect_due(c.now(), fired);
    if (!fired.empty()) return 20;
    c.advance(2ms);
    h.collect_due(c.now(), fired);
    if (fired.size() != 1 || fired[0].v != 1 || !h.empty()) return 21;

    // repeating: fires once per period, and a long stall does NOT produce
    // a catch-up storm
    fired.clear();
    auto id = h.every(c.now(), 10ms, Msg{2});
    c.advance(10ms);
    h.collect_due(c.now(), fired);
    if (fired.size() != 1) return 22;
    fired.clear();
    c.advance(1s);                                  // stalled for 100 periods
    h.collect_due(c.now(), fired);
    if (fired.size() != 1) return 23;               // once, not 100 times

    // replace_payload keeps the phase: the timer does NOT restart
    fired.clear();
    c.advance(5ms);
    if (!h.replace_payload(id, Msg{99})) return 24;
    c.advance(5ms);
    h.collect_due(c.now(), fired);
    if (fired.size() != 1 || fired[0].v != 99) return 25;

    if (!h.cancel(id) || !h.empty()) return 26;
    if (h.cancel(id)) return 27;                    // already gone

    // repeating, noticed LATE every time (the loop's wait rounds up, a
    // step takes time): it must still fire at its own rate. It used to
    // re-arm from `now`, adding the lateness to every period: a 16 ms
    // timer noticed 1.3 ms late ran every 17.3 ms (57.8 Hz, not 62.5).
    {
        fired.clear();
        auto t = h.every(c.now(), 16ms, Msg{5});
        const auto t0 = c.now();
        for (int i = 0; i < 1000; ++i) {
            const auto due = *h.next_deadline();
            c.advance((due - c.now()) + 1300us);   // always 1.3 ms late
            h.collect_due(c.now(), fired);
        }
        const auto elapsed = c.now() - t0;
        // 1000 ticks at 16 ms = 16 s; lateness must not accumulate.
        if (fired.size() != 1000) return 40;
        if (elapsed > 16s + 2ms) return 41;
        (void)h.cancel(t);
    }

    // ordering: earliest first, whatever order they were armed in
    fired.clear();
    h.after(c.now(), 30ms, Msg{3});
    h.after(c.now(), 10ms, Msg{1});
    h.after(c.now(), 20ms, Msg{2});
    if (h.next_deadline() != c.now() + 10ms) return 28;
    c.advance(30ms);
    h.collect_due(c.now(), fired);
    if (fired.size() != 3 || fired[0].v != 1 || fired[1].v != 2 || fired[2].v != 3) return 29;

    // ...and timers armed for the same instant, in the order they were armed
    // (a heap alone gives A, C, B; and with one cancelled in the middle)
    fired.clear();
    for (int i = 1; i <= 7; ++i) h.after(c.now(), 5ms, Msg{i});
    const auto gone = h.after(c.now(), 5ms, Msg{99});
    for (int i = 8; i <= 12; ++i) h.after(c.now(), 5ms, Msg{i});
    (void)h.cancel(gone);
    c.advance(5ms);
    h.collect_due(c.now(), fired);
    if (fired.size() != 12) return 131;
    for (int i = 0; i < 12; ++i)
        if (fired[static_cast<std::size_t>(i)].v != i + 1) return 132;
    // "fire never" must not overflow into the past
    h.after(c.now(), sim_clock::duration::max(), Msg{0});
    if (h.next_deadline() != sim_clock::time_point::max()) return 30;

    // ...including through a UNIT conversion: milliseconds::max() in a
    // nanosecond clock used to wrap to -1 ms and fire immediately.
    h.clear();
    fired.clear();
    h.after(c.now(), std::chrono::milliseconds::max(), Msg{7});
    if (h.next_deadline() != sim_clock::time_point::max()) return 31;
    c.advance(std::chrono::hours(24 * 365));
    h.collect_due(c.now(), fired);
    if (!fired.empty()) return 32;
    static_assert(k::saturate_cast<std::chrono::nanoseconds>(std::chrono::milliseconds::max())
                  == std::chrono::nanoseconds::max());
    static_assert(k::saturate_cast<std::chrono::nanoseconds>(std::chrono::milliseconds(5))
                  == std::chrono::nanoseconds(5'000'000));

    // timeout_from is exact, and a deadline in the future never becomes 0:
    // rounding down made maya wake just before the timer, find nothing due,
    // compute 0 ms, and spin. The reactor rounds UP to what its OS can wait.
    {
        using namespace std::chrono;
        const auto t = c.now();
        auto to = k::timeout_from<sim_clock>(t, t + microseconds(300));
        if (!to || *to != microseconds(300)) return 33;
        to = k::timeout_from<sim_clock>(t, t + nanoseconds(16'666'667));
        if (!to || *to != nanoseconds(16'666'667)) return 34;  // a 60 Hz frame
        to = k::timeout_from<sim_clock>(t, t + milliseconds(7));
        if (!to || *to != milliseconds(7)) return 35;          // exact stays exact
        to = k::timeout_from<sim_clock>(t, t);
        if (!to || *to != nanoseconds(0)) return 36;           // due now: don't wait
        to = k::timeout_from<sim_clock>(t, t - milliseconds(5));
        if (!to || *to != nanoseconds(0)) return 37;           // overdue: don't wait
        if (k::timeout_from<sim_clock>(t, std::nullopt)) return 38;   // no deadline
        to = k::timeout_from<sim_clock>(t, t + nanoseconds(1));
        if (!to || to->count() <= 0) return 39;                // future is never 0
    }
    return 0;
}

namespace {
// What jobs and the test share. Atomics only, so it is Sync.
struct Counters {
    std::atomic<int>  ran{0};
    std::atomic<bool> started{false};
    std::atomic<bool> saw_stop{false};
};
using counters_t = jaal::co_owned<Counters>;
}  // namespace

static int pool_tests(const jaal::unlocked& cap) {
    // jobs run, and the pool reuses workers rather than one thread per job
    {
        k::pool p(4);
        auto c = counters_t::make();
        for (int i = 0; i < 64; ++i) p.post([](std::stop_token, counters_t job) { ++job->ran; }, c);
        while (c->ran < 64) std::this_thread::sleep_for(1ms);
        if (p.worker_count() > 4) return 40;
    }

    // a throwing task is reported, not fatal, and the pool keeps working
    {
        std::atomic<int> errors{0};
        k::pool p(2, [&](std::exception_ptr) { ++errors; });
        p.post([](std::stop_token) { throw std::runtime_error("boom"); });
        auto c = counters_t::make();
        p.post([](std::stop_token, counters_t job) { job->started = true; }, c);
        while (!c->started || errors == 0) std::this_thread::sleep_for(1ms);
        if (errors != 1) return 41;
    }

    // shutdown asks running work to stop and joins: no hang, no leak
    {
        k::pool p(2);
        auto c = counters_t::make();
        p.post([](std::stop_token st, counters_t job) {
            job->started = true;
            while (!st.stop_requested()) std::this_thread::sleep_for(1ms);
            job->saw_stop = true;
        }, c);
        while (!c->started) std::this_thread::sleep_for(1ms);
        p.shutdown(cap);                             // must return
        if (!c->saw_stop) return 42;
        p.shutdown(cap);                             // idempotent
        p.post([](std::stop_token) {});              // ignored after shutdown
        if (p.queued() != 0) return 43;
    }

    // an isolated task runs on its own thread and is asked to stop at
    // shutdown, but is never joined (so a wedged one can't hang us)
    {
        auto c = counters_t::make();
        {
            k::pool p(2);
            p.post_isolated([](std::stop_token st, counters_t job) {
                job->started = true;
                while (!st.stop_requested()) std::this_thread::sleep_for(1ms);
                job->saw_stop = true;
            }, c);
            while (!c->started) std::this_thread::sleep_for(1ms);
        }                                            // ~pool: request stop, don't join
        for (int i = 0; i < 2000 && !c->saw_stop; ++i) std::this_thread::sleep_for(1ms);
        if (!c->saw_stop) return 44;
    }
    return 0;
}

int main() {
    // Arm this thread the way the kernel arms its own, then the loop-bound
    // accessors work. There is no longer a way to get a token WITHOUT being
    // on an armed thread, which is the point.
    const auto arm = k::loop_identity::for_tests();
    k::loop_bound<std::string> state("hi");
    const int bad = k::on_loop([&](const k::loop_token& tok) {
        if (state.get(tok) != "hi") return 50;
        state.with(tok, [](std::string& s) { s += "!"; });
        if (state.get(tok) != "hi!") return 51;
        return 0;
    });
    if (bad) return bad;
    // The token-free form checks the thread for itself.
    state.with([](std::string& s) { s += "?"; });
    if (state.with([](const std::string& s) { return s; }) != "hi!?") return 52;

    if (int r = mailbox_tests()) return r;
    if (int r = timer_tests())   return r;
    return jaal::thread_root([](const jaal::unlocked& cap) { return pool_tests(cap); });
}
