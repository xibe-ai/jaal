// tests/kernel/pacing_test.cpp — run_options::min_present_interval (D40).
//
// A host that records every present(), driving a program whose model changes
// every millisecond. The claims:
//
//   1. unpaced (the default), every change is a frame
//   2. paced at 20ms, a 200ms run is about 10 frames, not ~200
//   3. the LAST change still reaches the screen: the final frame draws the
//      final model, even though it came inside the pacing window
//   4. the first frame is not held back
//   5. a host's frame deadline is held to: a host that re-decides its
//      deadline from every wake-up ("past it: the next one") still gets its
//      present() once the deadline it gave has passed (frame_deadline)
#include <jaal/jaal.hpp>

#include <chrono>
#include <cstdio>
#include <optional>
#include <thread>
#include <variant>
#include <vector>

using namespace std::chrono_literals;

namespace {

struct Counter {
    struct Model {
        int ticks = 0;
    };
    struct Tick {};
    struct Stop {};
    using Msg = std::variant<Tick, Stop>;
    using Cmd = jaal::Cmd<Msg>;
    using Sub = jaal::Sub<Msg>;

    // Stop after 200ms; tick every millisecond until then.
    static Cmd init(Model&) { return Cmd::after(200ms, Stop{}); }
    static Cmd update(Model& m, Tick) {
        ++m.ticks;
        return {};
    }
    static Cmd update(Model&, Stop) { return Cmd::quit(0); }
    static Sub subscribe(const Model&) { return Sub::every(1ms, Tick{}); }
};

/// Records what was drawn, and when.
struct Recorder {
    std::vector<int> drawn;  // the model each present() saw
    std::vector<std::chrono::steady_clock::time_point> at;

    template <class K>
    void present(K& k) {
        drawn.push_back(k.model().ticks);
        at.push_back(std::chrono::steady_clock::now());
    }
};

int unpaced_draws_every_change() {
    Recorder host;
    if (jaal::run<Counter>(host) != 0) return 101;
    // Every tick that changed the model was drawn (timer ticks can coalesce
    // into one step, so "about one per tick", not exactly).
    if (host.drawn.size() < 50) return 102;
    return 0;
}

int paced_draws_few_and_the_last() {
    Recorder host;
    jaal::run_options opt;
    opt.min_present_interval = 20ms;
    if (jaal::run<Counter>(host, opt) != 0) return 201;

    // ~200ms / 20ms = ~10 frames, plus the first and the last. Generous
    // bounds: a loaded CI machine stretches the gaps, never shrinks them.
    if (host.drawn.size() < 3 || host.drawn.size() > 20) {
        std::fprintf(stderr, "  paced: %zu frames\n", host.drawn.size());
        return 202;
    }
    // No two frames closer than the interval, except the very last one
    // (the frame after quit is never held back).
    for (std::size_t i = 1; i + 1 < host.at.size(); ++i)
        if (host.at[i] - host.at[i - 1] < 19ms) return 203;

    if (host.drawn.front() != 0) return 204;   // the first frame, at once
    // The final count, not a stale one. The model ticks on a 1 ms `every`
    // over a ~200 ms run, so ~200 on Linux. Windows' realized WaitFor*
    // sleep floor sits a little above 1 ms even with timeBeginPeriod(1), so
    // the same run lands ~90-100 ticks. The bound only needs to prove the
    // paced host kept advancing the model between throttled draws (not that
    // it drew each tick), so a floor well clear of the throttle count is
    // what matters, not the exact Linux number.
    if (host.drawn.back() < 75) return 205;
    return 0;
}

/// Changes in a burst, then goes quiet: nothing else wakes the loop. If the
/// frame owed at the end of the burst were not a deadline of its own, it would
/// never be drawn, and the screen would show a model several changes old
/// until something unrelated happened.
struct Burst {
    struct Model {
        int n = 0;
    };
    struct Bump {};
    struct Stop {};
    using Msg = std::variant<Bump, Stop>;
    using Cmd = jaal::Cmd<Msg>;

    // 30 changes, one per millisecond (so each is its own step, and all
    // but the first land inside the pacing window), then nothing at all
    // until Stop at 150ms.
    static Cmd init(Model&) {
        return Cmd::batch(Cmd::after(150ms, Stop{}), Cmd::after(1ms, Bump{}));
    }
    static Cmd update(Model& m, Bump) {
        ++m.n;
        if (m.n < 30) return Cmd::after(1ms, Bump{});
        return {};
    }
    static Cmd update(Model&, Stop) { return Cmd::quit(0); }
};

/// Records the model at each present(), and the time.
struct BurstRecorder {
    std::vector<int> drawn;
    std::vector<std::chrono::steady_clock::time_point> at;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    template <class K>
    void present(K& k) {
        drawn.push_back(k.model().n);
        at.push_back(std::chrono::steady_clock::now());
    }
};

int owed_frame_is_drawn_without_another_event() {
    BurstRecorder host;
    jaal::run_options opt;
    opt.min_present_interval = 40ms;
    if (jaal::run<Burst>(host, opt) != 0) return 301;

    // The final count was on screen well BEFORE the quit at 150ms: the owed
    // frame woke the loop on its own, about one interval after the burst.
    bool shown_early = false;
    for (std::size_t i = 0; i < host.drawn.size(); ++i)
        if (host.drawn[i] == 30 && host.at[i] - host.start < 120ms) shown_early = true;
    if (!shown_early) return 302;
    return 0;
}

/// Sits still: the model never changes until Stop at 150 ms.
struct Still {
    struct Model {};
    struct Stop {};
    using Msg = std::variant<Stop>;
    using Cmd = jaal::Cmd<Msg>;
    static Cmd init(Model&) { return Cmd::after(150ms, Stop{}); }
    static Cmd update(Model&, Stop) { return Cmd::quit(0); }
};

/// The bug, as a host. 20 ms in, its presentation changes under the model (a
/// hover highlight) and it owes a frame on a 5 ms grid -- but it re-decides
/// the deadline from `now` every time it is asked: the next grid point
/// strictly AFTER now. Asked from the wake-up for a deadline, a hair late,
/// that is always the NEXT one, so owes_frame() is never true. mayag's Win32
/// host did this (the late-latch point); its hover waited p50 450 ms.
struct Redecider {
    using clock = std::chrono::steady_clock;
    clock::time_point start = clock::now();
    std::optional<clock::time_point> drawn_at;   // when present() drew the change

    [[nodiscard]] clock::time_point changes_at() const { return start + 20ms; }
    [[nodiscard]] bool dirty(clock::time_point now) const { return now >= changes_at() && !drawn_at; }
    [[nodiscard]] clock::time_point next_grid(clock::time_point now) const {
        return start + ((now - start) / 5ms + 1) * 5ms;
    }
    [[nodiscard]] bool owes_frame() const {
        const auto now = clock::now();
        return dirty(now) && now >= next_grid(now);   // never: the bug
    }
    [[nodiscard]] std::optional<clock::time_point> present_due() const {
        const auto now = clock::now();
        if (!dirty(now)) return std::nullopt;   // the change isn't announced ahead (input)
        return next_grid(now);                  // re-decided from now, every ask
    }
    /// A look at 20 ms (input arriving), then the frame's deadline -- the
    /// pair a host had before present_due(), and all the old loop believed.
    [[nodiscard]] std::optional<std::chrono::nanoseconds> wait_hint() const {
        const auto now = clock::now();
        if (now < changes_at()) return changes_at() - now;
        if (dirty(now)) return next_grid(now) - now;
        return std::nullopt;
    }
    template <class K>
    void present(K&) {
        if (dirty(clock::now())) drawn_at = clock::now();
    }
};

int deadline_held_against_a_host_that_redecides() {
    Redecider host;
    if (jaal::run<Still>(host) != 0) return 401;
    // Drawn at its first deadline, ~20-25 ms in: not at the quit (150 ms),
    // which is the only other present() the loop would make.
    if (!host.drawn_at) return 402;
    const auto after = *host.drawn_at - host.start;
    if (after > 80ms) {
        std::fprintf(stderr, "  re-deciding host drawn %lld ms in\n",
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(after).count()));
        return 403;
    }
    return 0;
}

/// frame_deadline's rules, on their own.
int frame_deadline_rules() {
    using tp = std::chrono::steady_clock::time_point;
    const tp t0{};
    jaal::frame_deadline<tp> d;
    if (d.passed(t0 + 1h) || d.at()) return 501;         // nothing armed: nothing owed
    d.arm(t0 + 10ms);
    if (d.passed(t0 + 9ms)) return 502;                  // not yet
    if (!d.passed(t0 + 10ms)) return 503;                // on the dot
    d.arm(t0 + 25ms);                                    // re-asked: "later" -- not believed
    if (!d.passed(t0 + 11ms) || *d.at() != t0 + 10ms) return 504;
    d.arm(t0 + 4ms);                                     // sooner is
    if (*d.at() != t0 + 4ms) return 505;
    d.arm(std::nullopt);                                 // "nothing" doesn't disarm either
    if (!d.at()) return 506;
    d.presented();                                       // present() ran: asked afresh
    if (d.at() || d.passed(t0 + 1h)) return 507;
    d.arm(t0 + 30ms);
    if (*d.at() != t0 + 30ms) return 508;
    return 0;
}

}  // namespace

int main() {
    std::jthread watchdog([](std::stop_token st) {
        for (int i = 0; i < 100 && !st.stop_requested(); ++i) std::this_thread::sleep_for(100ms);
        if (!st.stop_requested()) {
            std::fprintf(stderr, "pacing_test: hung\n");
            std::_Exit(2);
        }
    });
    int (*const checks[])() = {unpaced_draws_every_change, paced_draws_few_and_the_last,
                               owed_frame_is_drawn_without_another_event,
                               deadline_held_against_a_host_that_redecides, frame_deadline_rules};
    for (auto f : checks)
        if (int r = f()) {
            std::fprintf(stderr, "pacing_test: check %d failed\n", r);
            return 1;
        }
    return 0;
}
