#pragma once
// jaal::kernel::pool — worker threads for tasks, with cancellation and a
// shutdown that can't hang.
//
// From maya's BackgroundQueue, plus what it lacks:
//
//   * workers start LAZILY, up to max(4, hardware_concurrency), and live
//     for the pool's lifetime, so a burst reuses warm threads instead of
//     paying thread creation per task
//   * every task body is wrapped: an exception can NEVER reach
//     std::terminate from a worker. It goes to the error callback, which
//     the kernel turns into a reported fault.
//   * isolated tasks get a dedicated thread. A wedged syscall (hung NFS,
//     dead FUSE mount) leaks ONE thread instead of blocking the pool; if
//     the OS refuses a thread (EAGAIN), it falls back to the pool.
//   * every task gets a std::stop_token, and shutdown requests stop on all
//     of them.
//   * shutdown is BOUNDED. A worker that doesn't return within the grace
//     period is abandoned (detached) instead of blocking forever. That
//     applies to isolated tasks too: they are waited for inside the same
//     grace, then abandoned if still stuck.
//
// Lifetime, the part that makes abandoning safe:
//   Everything a worker touches (the queue, the lock, the counters) lives
//   in a shared `core` that each worker co-owns through a shared_ptr. The
//   pool object holds one reference; each worker holds one. So an abandoned
//   worker that finally returns after the pool is gone touches only memory
//   it still owns. Without this, detaching would trade a hang for a
//   use-after-free.
//
//   That argument covers JAAL's memory, and only jaal's. An isolated task
//   is precisely where a program puts work that touches its OWN world --
//   a process-wide cache, a function-local static, an open handle -- and
//   jaal hands back no handle to join, so "never waited for" would make
//   those statics outlive-able by a thread the program cannot wait on.
//   Hence the bounded wait in shutdown(): a merely-busy task gets the
//   microseconds it needs to see its stop_token, and only a genuinely
//   wedged one is abandoned.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "../core/sendable.hpp"
#include "../core/sync.hpp"
#include "../core/unique_function.hpp"
#include "../core/capability.hpp"
#include "lock_order.hpp"
#include "strays.hpp"

namespace jaal::kernel {

// A job body: a CAPTURELESS function of (std::stop_token, Args...) or of
// (const jaal::unlocked&, std::stop_token, Args...), every Args Sendable.
// Same rule as Cmd::task (core/fx.hpp): the body can't borrow `this` or a
// local, it owns its inputs, and state two threads share has to be passed in
// as a co_owned<T> (core/co_owned.hpp), which requires Sync.
//
// A job runs on a thread that holds no lock, so a body that asks for the
// `unlocked` capability gets one: that is how background work takes locks
// (core/capability.hpp). A body that doesn't ask can't take any.
namespace detail_pool {
template <class F, class... Args>
concept cap_job = std::is_convertible_v<
    F, std::invoke_result_t<F&, const unlocked&, std::stop_token, Args...> (*)(
           const unlocked&, std::stop_token, Args...)>;
template <class F, class... Args>
concept plain_job = std::is_convertible_v<
    F, std::invoke_result_t<F&, std::stop_token, Args...> (*)(std::stop_token, Args...)>;
}  // namespace detail_pool

template <class F, class... Args>
concept JobBody = detail_pool::cap_job<F, Args...> || detail_pool::plain_job<F, Args...>;

template <class F, class... Args>
concept CheckedJob = JobBody<F, Args...> && (Sendable<Args> && ...);

/// What a job body returns.
template <class F, class... Args>
using job_result_t = typename std::conditional_t<
    detail_pool::cap_job<F, Args...>,
    std::invoke_result<F&, const unlocked&, std::stop_token, Args...>,
    std::invoke_result<F&, std::stop_token, Args...>>::type;

struct pool_access;   // the kernel's key for posting an already-erased job

namespace detail_pool {
template <class F, class... Args>
consteval void explain() {
    if constexpr (!(Sendable<Args> && ...))
        static_assert((Sendable<Args> && ...),
            "jaal: a job argument is not Sendable; pass owned values, and share "
            "state through jaal::co_owned<T> (a capability is never Sendable: a job "
            "asks for its own `const jaal::unlocked&` instead)");
    else if constexpr (!std::is_invocable_v<F&, std::stop_token, Args...>
                       && !std::is_invocable_v<F&, const unlocked&, std::stop_token, Args...>)
        static_assert(std::is_invocable_v<F&, std::stop_token, Args...>,
            "jaal: a job body must be callable as (std::stop_token, Args...) or "
            "(const jaal::unlocked&, std::stop_token, Args...)");
    else
        static_assert(JobBody<F, Args...>,
            "jaal: a job body must not capture anything; pass what it needs as "
            "arguments after the body (shared state as a jaal::co_owned<T>)");
}

template <class F, class... Args>
using job_fn_t = std::conditional_t<cap_job<F, Args...>,
    job_result_t<F, Args...> (*)(const unlocked&, std::stop_token, Args...),
    job_result_t<F, Args...> (*)(std::stop_token, Args...)>;

// Call an erased job body, handing it a fresh `unlocked` if it asks: the
// job runs on a pool thread, between jobs, where nothing is held.
template <class F, class... Args>
decltype(auto) invoke_job(job_fn_t<F, Args...> fp, std::stop_token st, Args&... a) {
    if constexpr (cap_job<F, Args...>) {
        const unlocked u = cap_access::fresh_thread();
        return fp(u, std::move(st), std::move(a)...);
    } else {
        return fp(std::move(st), std::move(a)...);
    }
}
}  // namespace detail_pool

/// The job rule as a check, for wrappers that forward a body type on.
template <class F, class... Args>
consteval void require_job() {
    if constexpr (!CheckedJob<F, Args...>) detail_pool::explain<F, Args...>();
}

/// What submit() returns: the job's eventual result. Reading it blocks, so
/// both readers take `unlocked`: a wait for a job under a lock doesn't
/// compile, and a forged capability aborts at the call. Dropping one
/// abandons the result; the job still runs and shutdown still waits for it.
template <class R>
class job_result {
public:
    job_result() = default;
    explicit job_result(std::future<R> f) noexcept : f_(std::move(f)) {}
    job_result(job_result&&) noexcept            = default;
    job_result& operator=(job_result&&) noexcept = default;

    /// Wait for the job and take its result (or rethrow what it threw).
    R get(const unlocked&) {
        detail::cap::require_unlocked("jaal::job_result::get");
        return f_.get();
    }
    /// Wait up to `d`. True when the result is ready.
    template <class Rep, class Period>
    [[nodiscard]] bool wait_for(const unlocked&, std::chrono::duration<Rep, Period> d) const {
        detail::cap::require_unlocked("jaal::job_result::wait_for");
        return f_.wait_for(d) == std::future_status::ready;
    }
    /// Non-blocking: has it finished? Needs nothing.
    [[nodiscard]] bool ready() const {
        return f_.valid() && f_.wait_for(std::chrono::seconds{0}) == std::future_status::ready;
    }
    /// The result if the job has finished, else nothing; never waits, so it
    /// needs no capability. Takes the result (rethrowing what the job threw).
    [[nodiscard]] std::optional<R> try_take() requires(!std::is_void_v<R>) {
        if (!ready()) return std::nullopt;
        return f_.get();
    }
    /// Block for the result from a thread's ROOT: startup code before any
    /// loop exists, holding no lock. jaal checks that at runtime (it aborts
    /// if a guarded lock is held), the same check thread_root makes, so a
    /// caller needs no capability of its own.
    R get_at_root() {
        detail::cap::require_unlocked("jaal::job_result::get_at_root");
        return f_.get();
    }
    /// Wait up to `d` from a thread's ROOT (as get_at_root): a bounded
    /// block, woken the moment the job finishes -- unlike a sleep-poll,
    /// whose sleeps round up to the OS timer tick (15.6 ms on Windows).
    template <class Rep, class Period>
    [[nodiscard]] bool wait_for_at_root(std::chrono::duration<Rep, Period> d) const {
        detail::cap::require_unlocked("jaal::job_result::wait_for_at_root");
        return f_.valid() && f_.wait_for(d) == std::future_status::ready;
    }
    [[nodiscard]] bool valid() const noexcept { return f_.valid(); }

private:
    std::future<R> f_;
};

class pool {
public:
    // A move-only callable, NOT std::function. A job is queued once, moved
    // once and invoked once — the queue never copies one (see worker_loop
    // and post_isolated, both of which only std::move) — so requiring
    // copy-constructibility buys nothing and costs the callers that matter
    // most. Owned background work captures owned things: a unique_ptr, a
    // promise, a response handle. std::function rejects every one of those,
    // which pushed a host into wrapping its body in a shared_ptr purely to
    // satisfy the signature — an allocation and a shared owner invented to
    // work around the type, on exactly the code path where single ownership
    // was the point. (xibe hit this with the ACP turn worker.)
    //
    // jaal::unique_function rather than std::move_only_function directly:
    // libc++ (Termux, Apple, llvm-mingw for Windows) doesn't ship the std
    // one, and naming it broke every one of those builds. See
    // core/unique_function.hpp.
    using job      = unique_function<void(std::stop_token)>;
    // on_error stays copyable: it is stored and invoked many times, once per
    // failing job, so it is a genuine std::function.
    using error_fn = std::function<void(std::exception_ptr)>;

    explicit pool(unsigned max_workers = 0, error_fn on_error = {})
        : c_(std::make_shared<core>()) {
        c_->max = max_workers ? max_workers
                              : std::max(4u, std::thread::hardware_concurrency());
        c_->on_error = std::move(on_error);
    }

    pool(const pool&)            = delete;
    pool& operator=(const pool&) = delete;

    // A pool already shut down (and maybe abandoned a wedged worker) isn't
    // waited for a second time here.
    ~pool() { (void)shutdown_unchecked(std::chrono::seconds(2), /*rewait=*/false); }

    /// shutdown() for noexcept callers (destructors, worker_group::stop): a
    /// self-join aborts with the reason instead of throwing.
    std::size_t shutdown_noexcept(std::optional<std::chrono::milliseconds> grace) noexcept {
        lock_order::check_or_abort(c_.get(), "pool shutdown");
        return shutdown_unchecked(grace, /*rewait=*/true);
    }

    /// Abort (with the reason) if the calling thread is one of this pool's
    /// own jobs: for anything that is about to WAIT on work posted here.
    void check_not_own_job(const char* what) const noexcept {
        lock_order::check_or_abort(c_.get(), what);
    }

    /// Queue `body(stop_token, args...)` for the shared workers. The body is
    /// captureless and the args Sendable (see JobBody).
    template <class F, class... Args>
    void post(F body, Args... args) {
        if constexpr (CheckedJob<F, Args...>)
            post_job(erase(body, std::move(args)...));
        else
            detail_pool::explain<F, Args...>();
    }

    /// Same, on a thread of its own. For work that may never return.
    template <class F, class... Args>
    void post_isolated(F body, Args... args) {
        if constexpr (CheckedJob<F, Args...>)
            post_isolated_job(erase(body, std::move(args)...));
        else
            detail_pool::explain<F, Args...>();
    }

private:
    friend struct pool_access;

    // An erased job: a function pointer plus its owned arguments.
    template <class F, class... Args>
    static job erase(F body, Args... args) {
        detail_pool::job_fn_t<F, Args...> fp = body;
        return [fp, tup = std::tuple<Args...>(std::move(args)...)](
                   std::stop_token st) mutable {
            std::apply([&](Args&... a) {
                (void)detail_pool::invoke_job<F, Args...>(fp, std::move(st), a...);
            }, tup);
        };
    }

    /// Queue a job for the shared workers. Spawns one if they're all busy
    /// and we're under the cap.
    void post_job(job j) {
        {
            std::lock_guard lk(c_->m);
            if (c_->stopping) return;
            c_->queue.push_back(std::move(j));
            // Idle workers that haven't woken yet still count as idle, so
            // compare against the queue, not just idle == 0.
            if (c_->queue.size() > c_->idle && workers_.size() < c_->max) spawn_worker();
        }
        c_->cv.notify_one();
    }

    /// Run on a thread of its own, detached. For work that may never return.
    void post_isolated_job(job j) {
        // The job lives in a box we keep a hold of: if the OS refuses the
        // thread, the half-built thread state is destroyed and would take
        // the job with it.
        auto box = std::make_shared<job>(std::move(j));
        // Its stop source is ours, listed before the thread exists and taken
        // off the list by the thread as it counts out. It used to be the
        // thread's own, pushed after the start and never removed: every
        // isolated job a long-lived pool ever ran left one behind.
        std::stop_source src;
        std::uint64_t id = 0;
        {
            std::lock_guard lk(c_->m);
            if (c_->stopping) return;
            id = ++c_->isolated_seq;
            c_->isolated.push_back({id, src});
            ++c_->isolated_running;      // counted BEFORE the thread exists,
                                         // so a shutdown racing this post
                                         // still waits for it
        }
        std::jthread t;
        try {
            // The thread co-owns the core, so it can report an error even
            // if it outlives the pool.
            t = std::jthread([c = c_, box, id, st = src.get_token()]() mutable {
                job mine = std::move(*box);
                box.reset();
                run_guarded(*c, mine, std::move(st));
                mine = nullptr;          // captures die before we count out
                {
                    std::lock_guard lk(c->m);
                    forget_isolated(*c, id);
                    --c->isolated_running;
                    if (c->abandoned) detail::strays::left();
                }
                c->exited_cv.notify_all();
            });
        } catch (...) {
            {
                std::lock_guard lk(c_->m);
                forget_isolated(*c_, id);
                --c_->isolated_running;  // no thread was created
                if (c_->abandoned) detail::strays::left();
            }
            post_job(std::move(*box));   // the OS refused a thread: use the pool
            return;
        }
        t.detach();
    }

public:

    /// Ask every running task to stop, wait up to `grace` for the pool's
    /// workers AND any isolated tasks to return, and refuse new work.
    /// Returns how many workers were ABANDONED (still running after the
    /// grace; detached, safely, see the lifetime note above). Safe to call
    /// twice.
    ///
    /// Isolated tasks are waited for too, inside the same grace.
    ///
    /// They used to be asked to stop and never waited for. That is safe for
    /// anything jaal owns -- an abandoned worker only touches the shared
    /// `core` it co-owns -- but an isolated task is where a program puts
    /// work that talks to ITS OWN world: a process-wide cache, a function-
    /// local static, a handle. Nothing in the type system says otherwise,
    /// and "never waited for" makes the program's statics outlive-able by a
    /// thread the program cannot join, because jaal hands back no handle.
    ///
    /// xibe hit exactly that: a `task_isolated` symbol scan walking a
    /// `static vector<std::regex>` while main() returned and the CRT
    /// destroyed it. TSan named it precisely -- `~_NFA` on the main thread
    /// against `_M_dfs` on the worker -- and it reached users as an
    /// intermittent abort on Linux and 0xC0000005 on Windows, at roughly
    /// 7 launches in 10 when stdin was already at EOF.
    ///
    /// The bound is what keeps the original promise: a wedged syscall still
    /// cannot hold the process open, it is abandoned at the deadline like
    /// any stuck pool worker. What changes is that a task which is merely
    /// BUSY now gets the microseconds it needs to notice its stop_token and
    /// leave, instead of racing teardown by design.
    /// Run `body` and hand back its result.
    ///
    /// THE FUTURE DOES NOT BLOCK IN ITS DESTRUCTOR, and that is the entire
    /// reason this exists rather than std::async.
    ///
    /// A future from std::async joins its task when the last reference to the
    /// shared state dies. So "I no longer want this result" silently means
    /// "block right here until it finishes" — at whatever line the future
    /// happens to go out of scope, which is usually an early return or an
    /// unwind. The only escape is to ship the future somewhere you can afford
    /// to block, and hosts do exactly that: xibe's MCP startup handed
    /// timed-out connect futures to a detached waiter whose whole job was to
    /// absorb a destructor stall. That is a workaround for the primitive, so
    /// the primitive should not need one.
    ///
    /// Built on a promise instead, whose future has no such behaviour:
    /// dropping it abandons the result and nothing more. The job keeps
    /// running on the pool and is waited for by shutdown() like any other.
    ///
    /// If the pool is already stopping the job is never run, the promise is
    /// destroyed unfulfilled, and get() throws broken_promise. That is the
    /// honest answer — a caller learns the work did not happen instead of
    /// waiting forever for a result nobody will produce.
    ///
    /// `body(stop_token, args...)`: captureless, args Sendable. The result
    /// isn't checked: the job has ended by the time the caller sees it.
    template <class F, class... Args>
    [[nodiscard]] auto submit(F body, Args... args) {
        return submit_impl(/*isolated=*/false, body, std::move(args)...);
    }

    /// submit() on a thread of its own, for work that may never return.
    /// Same future semantics.
    template <class F, class... Args>
    [[nodiscard]] auto submit_isolated(F body, Args... args) {
        return submit_impl(/*isolated=*/true, body, std::move(args)...);
    }

    /// No deadline. Wait for every job, however long it takes.
    ///
    /// The default bound is right for a pool whose jobs touch only what they
    /// CO-OWN: a wedged syscall must not hold the process open, so abandoning
    /// at the deadline is safe and correct. But a host also puts work in a
    /// pool that writes into state the HOST owns and destroys immediately
    /// after shutdown returns — an engine, a transport, an index. Abandoning
    /// there is a use-after-free, and a hang is the lesser harm, so that host
    /// must be able to say so rather than pick a grace it hopes is enough.
    ///
    /// A job that never returns hangs this forever. That is the point: it
    /// turns "silent corruption at exit" into "this subsystem's job ignored
    /// its own timeout", which is a bug with a stack trace.
    static constexpr std::optional<std::chrono::milliseconds> no_deadline{};

    /// Shutdown waits for other threads, which may need any lock this one
    /// holds, so it takes `unlocked`: a shutdown under a lock doesn't compile.
    std::size_t shutdown(const unlocked&, std::optional<std::chrono::milliseconds> grace
                                              = std::chrono::seconds(2)) {
        // Shutting down your OWN pool from one of its jobs would wait for
        // itself; that is a runtime error, every time.
        lock_order::require_not_own_job(c_.get(), "pool::shutdown");
        return shutdown_unchecked(grace, /*rewait=*/true);
    }

private:
    // `rewait`: a second call still waits for the jobs to finish (within its
    // own grace) rather than returning at once, so "returned = nothing is
    // running" holds for every caller, not just the first.
    std::size_t shutdown_unchecked(std::optional<std::chrono::milliseconds> grace,
                                   bool rewait) noexcept {
        std::vector<std::jthread> workers;
        std::deque<job> dropped;
        std::vector<isolated_entry> to_stop;
        {
            std::lock_guard lk(c_->m);
            if (c_->stopping) {
                if (!rewait) return 0;
            } else {
                c_->stopping = true;
                dropped.swap(c_->queue);     // destroyed below, outside the lock
                to_stop.swap(c_->isolated);
                workers.swap(workers_);
                c_->to_exit = workers.size();
            }
        }
        dropped.clear();
        // Outside the lock: request_stop() runs the jobs' stop callbacks
        // inline, and one that posts to this pool (or waits on a lock a
        // poster holds) would deadlock against us holding c_->m.
        for (auto& e : to_stop) e.src.request_stop();
        for (auto& w : workers) w.request_stop();
        c_->cv.notify_all();

        // Wait for every worker to leave its loop AND every isolated task to
        // return, or for the grace to end. One deadline covers both: the
        // grace is a bound on teardown, not a per-thread budget.
        bool all_out;
        std::size_t n;
        {
            std::unique_lock lk(c_->m);
            n = c_->to_exit;
            const auto done = [&] {
                return c_->exited >= n && c_->isolated_running == 0;
            };
            if (grace) {
                all_out = c_->exited_cv.wait_until(
                    lk, std::chrono::steady_clock::now() + *grace, done);
            } else {
                // No deadline: this returns only when every job is out, so
                // the caller's "nothing is running" is a fact, not a hope.
                c_->exited_cv.wait(lk, done);
                all_out = true;
            }
        }
        if (all_out) {
            workers.clear();                 // every one has left: join is instant
            return 0;
        }
        std::size_t abandoned;
        {
            std::lock_guard lk(c_->m);
            abandoned = (n - std::min(c_->exited, n)) + c_->isolated_running;
            // Counted once, in the same lock the threads count out under, so
            // jaal::strays() is exact. A second shutdown adds nothing.
            if (!c_->abandoned) {
                c_->abandoned = true;
                detail::strays::add(abandoned);
            }
        }
        // Some are stuck. Detach all: joining even the finished ones one by
        // one would risk blocking on a stuck one first. They co-own `core`.
        for (auto& w : workers) w.detach();
        return abandoned;
    }

public:
    [[nodiscard]] std::size_t worker_count() const {
        std::lock_guard lk(c_->m);
        return workers_.size();
    }

    [[nodiscard]] std::size_t queued() const {
        std::lock_guard lk(c_->m);
        return c_->queue.size();
    }

private:
    template <class F, class... Args>
    auto submit_impl(bool isolated, F body, Args... args) {
        if constexpr (!CheckedJob<F, Args...>) {
            detail_pool::explain<F, Args...>();
            return job_result<void>{};
        } else {
            using R = job_result_t<F, Args...>;
            detail_pool::job_fn_t<F, Args...> fp = body;
            auto pr  = std::make_shared<std::promise<R>>();
            auto fut = pr->get_future();
            job j = [pr, fp, tup = std::tuple<Args...>(std::move(args)...)](
                        std::stop_token st) mutable {
                try {
                    if constexpr (std::is_void_v<R>) {
                        std::apply([&](Args&... a) {
                            detail_pool::invoke_job<F, Args...>(fp, std::move(st), a...);
                        }, tup);
                        pr->set_value();
                    } else {
                        pr->set_value(std::apply([&](Args&... a) {
                            return detail_pool::invoke_job<F, Args...>(fp, std::move(st), a...);
                        }, tup));
                    }
                } catch (...) {
                    // The future carries the failure, so run_guarded's on_error
                    // net is not the reporting path here — the caller's get()
                    // rethrows at a place that has context for it.
                    try { pr->set_exception(std::current_exception()); } catch (...) {}
                }
            };
            if (isolated) post_isolated_job(std::move(j));
            else          post_job(std::move(j));
            return job_result<R>{std::move(fut)};
        }
    }

    // Everything a worker touches. Co-owned by the pool and every worker.
    struct isolated_entry {
        std::uint64_t    id;
        std::stop_source src;
    };
    struct core {
        std::mutex                    m;
        std::condition_variable       cv;
        std::condition_variable       exited_cv;
        std::deque<job>               queue;
        // The isolated jobs still running, so shutdown can ask each to stop.
        std::vector<isolated_entry>   isolated;
        std::uint64_t                 isolated_seq = 0;
        std::size_t                   idle     = 0;
        std::size_t                   exited   = 0;
        std::size_t                   to_exit  = 0;   // workers alive at shutdown
        // Isolated tasks currently running. shutdown() waits for this to
        // reach zero inside the SAME grace it gives pool workers, so a task
        // that co-owns nothing of jaal's -- an app static, a process-wide
        // cache -- is not still reading it while main() returns and the CRT
        // destroys it. See the note on shutdown().
        std::size_t                   isolated_running = 0;
        unsigned                      max      = 4;
        bool                          stopping = false;
        // Shutdown gave up waiting; threads still out are jaal::strays().
        bool                          abandoned = false;
        error_fn                      on_error;
    };

    // Call with c.m held. After a shutdown the list is already empty.
    static void forget_isolated(core& c, std::uint64_t id) noexcept {
        std::erase_if(c.isolated, [id](const isolated_entry& e) { return e.id == id; });
    }

    void spawn_worker() {                           // call with c_->m held
        try {
            workers_.emplace_back([c = c_](std::stop_token st) { worker_loop(c, std::move(st)); });
        } catch (...) {
            // Can't spawn: existing workers pick the job up. Never a crash.
        }
    }

    static void worker_loop(std::shared_ptr<core> c, std::stop_token st) {
        // A stop request made by any path must wake a worker asleep in
        // wait(); shutdown() also notifies, this covers every other path.
        std::stop_callback wake(st, [raw = c.get()] { raw->cv.notify_all(); });
        for (;;) {
            job j;
            {
                std::unique_lock lk(c->m);
                ++c->idle;
                c->cv.wait(lk, [&] { return c->stopping || st.stop_requested() || !c->queue.empty(); });
                --c->idle;
                if (c->stopping || st.stop_requested()) break;
                j = std::move(c->queue.front());
                c->queue.pop_front();
            }
            run_guarded(*c, j, st);
            j = nullptr;                // destroy captures outside the lock
        }
        {
            std::lock_guard lk(c->m);
            ++c->exited;
            if (c->abandoned) detail::strays::left();
        }
        c->exited_cv.notify_all();
    }

    static void run_guarded(core& c, job& j, std::stop_token st) noexcept {
        try {
            lock_order::running_job here{&c};
            j(std::move(st));
        } catch (...) {
            error_fn cb;
            {
                std::lock_guard lk(c.m);
                cb = c.on_error;
            }
            if (cb) {
                try { cb(std::current_exception()); } catch (...) {}
            }
            // Never rethrown: a throwing task must not take the process
            // down (xibe's isolated_thread learned this).
        }
    }

    std::shared_ptr<core>     c_;
    std::vector<std::jthread> workers_;
};

/// Posts a job that is already erased. For the kernel's executor (its task
/// and stream bodies were checked where they were made) and for hosts that
/// forward jobs checked one layer up. App code has no reason to; a ban-list
/// check flags it outside jaal.
struct pool_access {
    static void post(pool& p, pool::job j) { p.post_job(std::move(j)); }
    static void post_isolated(pool& p, pool::job j) { p.post_isolated_job(std::move(j)); }
};

}  // namespace jaal::kernel

// ~pool waits (bounded) for its workers: never owned by a guarded<T>.
template <> inline constexpr bool jaal::joins_on_destroy<jaal::kernel::pool> = true;
// Every member takes the core's lock, so many threads may post to one pool.
template <> inline constexpr bool jaal::sync_opt_in<jaal::kernel::pool> = true;
