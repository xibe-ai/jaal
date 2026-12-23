// tests/kernel/worker_group_test.cpp — jaal::kernel::worker_group.
//
//   1. stop() is a barrier: it returns only after a running job has finished,
//      however long that takes (no grace, no abandon)
//   2. stop() requests stop on the job's token, so a cooperative job ends
//      promptly
//   3. post() after stop() is dropped, not run
//   4. the destructor stops too

#include <jaal/core/co_owned.hpp>
#include <jaal/kernel/delay.hpp>
#include <jaal/kernel/worker_group.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stop_token>
#include <thread>

using namespace std::chrono_literals;

namespace {
int failures = 0;
void ok(bool c, const char* w) {
    if (!c) { std::fprintf(stderr, "FAIL %s\n", w); ++failures; }
}

// What the jobs and the test share. Atomics only, so it is Sync.
struct Flags {
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::atomic<int>  ran{0};
};
using flags_t = jaal::co_owned<Flags>;
}  // namespace

static int run(const jaal::unlocked& cap) {
    // 1. barrier: a job that ignores its token still finishes before stop()
    //    returns.
    {
        auto f = flags_t::make();
        jaal::kernel::worker_group g;
        g.post([](std::stop_token, flags_t job) {
            job->started = true;
            std::this_thread::sleep_for(300ms);   // deliberately not cooperative
            job->finished = true;
        }, f);
        while (!f->started) std::this_thread::yield();
        g.stop(cap);
        ok(f->finished.load(), "1: stop() waited for the running job");
    }

    // 2. stop reaches the job's token.
    {
        auto f = flags_t::make();
        jaal::kernel::worker_group g;
        g.post([](const jaal::unlocked& job_cap, std::stop_token st, flags_t job) {
            job->started = true;
            if (jaal::kernel::delay_for(job_cap, st, 30s)) job->finished = true;
        }, f);
        // (running, not queued: stop() drops a job no worker has taken yet,
        // and on a loaded machine that was this one -- one run in twenty)
        while (!f->started) std::this_thread::yield();
        const auto t0 = std::chrono::steady_clock::now();
        g.stop(cap);
        ok(f->finished.load(), "2: the job's token was stopped");
        ok(std::chrono::steady_clock::now() - t0 < 5s, "2: and it ended promptly");
    }

    // 3. admission is closed after stop.
    {
        auto f = flags_t::make();
        jaal::kernel::worker_group g;
        g.stop(cap);
        g.post([](std::stop_token, flags_t job) { ++job->ran; }, f);
        g.stop(cap);
        ok(f->ran.load() == 0, "3: a post after stop() is dropped");
    }

    // 4. destructor is a barrier too.
    {
        auto f = flags_t::make();
        {
            jaal::kernel::worker_group g;
            g.post([](std::stop_token, flags_t job) {
                std::this_thread::sleep_for(100ms);
                job->finished = true;
            }, f);
        }
        ok(f->finished.load(), "4: destruction waited for the job");
    }

    if (failures) return 1;
    std::printf("worker_group: ok\n");
    return 0;
}

int main() {
    return jaal::thread_root([](const jaal::unlocked& cap) { return run(cap); });
}
