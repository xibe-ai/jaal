// tests/core/flag_test.cpp — flag, id_source, shm words, and pause_for.
//
//   * what is written before raise() is seen by whoever sees the flag up
//   * raise_first() has exactly one winner; take() never loses a raise
//   * id_source hands no number out twice, from any number of threads
//   * a seqlock built on the shm words never returns a torn value as good
//   * pause_for waits its time, and aborts under a lock instead of stalling it

#include <jaal/core/co_owned.hpp>
#include <jaal/core/flag.hpp>
#include <jaal/kernel/cell.hpp>
#include <jaal/kernel/delay.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "../support/child_abort.hpp"

namespace {
int failures = 0;
void ok(bool c, const char* what) {
    if (!c) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

static_assert(jaal::Sync<jaal::flag> && jaal::Sync<jaal::id_source>);
struct shared_state { jaal::flag ready; jaal::id_source ids; const int n = 0; };
static_assert(jaal::Sync<shared_state>, "a struct of them is proven, not claimed");

jaal::cell<int> g_cell;
}  // namespace

int main(int argc, char** argv) {
    using jaal_test::aborts;
    using namespace std::chrono_literals;
    if (jaal_test::run_child(argc, argv, std::map<std::string, void (*)()>{
            {"pause-locked", [] { g_cell.with([](int&) { jaal::kernel::pause_for(1ms); }); }},
        }))
        return 0;
    {
        jaal::flag f;
        int payload = 0;
        std::jthread t{[&] { payload = 7; f.raise(); }};
        while (!f.up()) std::this_thread::yield();
        ok(payload == 7, "a write before raise() is seen after up()");
    }
    {
        jaal::flag f;
        std::array<int, 8> won{};
        { std::vector<std::jthread> ts; for (auto& w : won) ts.emplace_back([&f, &w] { w = f.raise_first(); }); }
        ok(std::ranges::count(won, 1) == 1, "raise_first() has one winner");
        ok(f.take() && !f.take() && !f.up(), "take() lowers it, once");
    }
    {
        jaal::id_source ids;
        std::array<std::vector<std::uint64_t>, 4> got;
        { std::vector<std::jthread> ts; for (auto& g : got) ts.emplace_back([&ids, &g] { for (int i = 0; i < 5000; ++i) g.push_back(ids.next()); }); }
        std::vector<std::uint64_t> all;
        for (auto& g : got) all.insert(all.end(), g.begin(), g.end());
        std::ranges::sort(all);
        ok(all.size() == 20000 && all.front() == 1 && all.back() == 20000 && std::ranges::adjacent_find(all) == all.end(),
           "id_source: every number once");
    }
    {
        // the writer announces (relaxed + release fence) before it overwrites,
        // the reader checks (acquire fence + relaxed) after it copies
        alignas(8) std::uint64_t next = 0, end = 0;
        alignas(8) std::array<std::uint64_t, 4> data{};
        jaal::flag stop;
        std::jthread w{[&] {
            for (std::uint64_t v = 1; v <= 200000; ++v) {
                jaal::shm::store_relaxed(next, v);
                jaal::shm::fence_release();
                for (auto& d : data) jaal::shm::store_relaxed(d, v);
                jaal::shm::store_release(end, v);
            }
            stop.raise();
        }};
        bool torn = false;
        while (!stop.up()) {
            const auto e = jaal::shm::load_acquire(end);
            std::array<std::uint64_t, 4> copy{};
            for (std::size_t i = 0; i < copy.size(); ++i) copy[i] = jaal::shm::load_relaxed(data[i]);
            jaal::shm::fence_acquire();
            if (jaal::shm::load_relaxed(next) != e) continue;   // lapped: known bad
            for (const auto c : copy) torn = torn || c != e;
        }
        ok(!torn, "shm: a copy that passes the check is whole");
    }
    {
        const auto t0 = std::chrono::steady_clock::now();
        jaal::kernel::pause_for(20ms);
        ok(std::chrono::steady_clock::now() - t0 >= 20ms, "pause_for waits its time");
    }
    ok(aborts("pause-locked"), "pause_for under a lock aborts");
    if (failures == 0) std::puts("flag: all checks OK");
    return failures == 0 ? 0 : 1;
}
