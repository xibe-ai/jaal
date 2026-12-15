# jaal — concurrency and memory safety

This is the deep version of how jaal stops memory and concurrency bugs. It
starts from what maya does today, found by reading every thread, lock,
atomic and `thread_local` in maya's source, and builds up from there.

It's a companion to [design.md](design.md). Where the two disagree, this file
is newer and wins; design.md sections 3.6, 3.7, 4.5 and 4.6 point here.

## 1. What maya does today

### 1.1 The inventory

Counted across `maya/src` and `maya/include`:

| thing | count | where it lives |
|---|---|---|
| `thread_local` | 68 | caches, registries, scratch buffers, reactive scopes |
| `std::atomic` | 36 | counters, theme slot, markdown async flags, emergency state |
| `std::mutex` | 18 | BackgroundQueue, markdown async, signal install, theme projections |
| `std::thread` / `jthread` | 11 | BackgroundQueue workers, isolated tasks, markdown async |
| `.detach()` | 3 | isolated tasks, markdown async worker |
| `volatile sig_atomic_t` | 3 | resize pipe fd, emergency handler re-entry |

Only a few of these are real concurrency. They sort into seven patterns.

### 1.2 The seven patterns

**P1. The UI thread owns the world** (68 `thread_local`s).
maya's real concurrency model is "almost everything happens on one thread".
The component cache, layout scratch pools, the scroll-state registry, hit
regions, focus scope, reactive scopes (`Signal`), animation requests,
syntax-highlight cache and more are all `thread_local`. The comments say it
directly: *"cache is thread_local (renderer is single-threaded per app
instance)"*.

This works, and it's why maya has so few races. But the rule is **implicit**.
Nothing stops a worker from calling `render_tree` or touching a `Signal`,
and if it did, it would silently get a separate, empty copy of every cache.
That's not a crash, it's a wrong answer, which is worse.

**P2. Messages into the loop** (`BackgroundQueue`).
Workers send Msgs through a mutex-protected vector, and a wake fd rouses the
loop. The comment block on it records three real bugs and their fixes:

- a strong capture of the queue inside a task made a cycle, so the queue
  leaked at shutdown
- worse, the last reference was then held by a task, so a worker destroyed
  the queue and joined itself: `std::terminate`
- a worker could re-lock a mutex after the queue destroying it had freed it

The fix is `sink()`, which holds a `weak_ptr`, plus careful ordering in the
worker loop. It's correct now, and documented as *"READ THIS BEFORE ADDING
A CAPTURE"*. That warning is the problem: the safety depends on the next
person reading a comment.

**P3. Fire-and-forget threads** (`IsolatedTask`, markdown async).
`std::thread(...).detach()`. Chosen on purpose, so a hung syscall leaks one
thread instead of blocking the pool. But a detached thread can't be waited
for, and it outlives anything it borrowed. maya handles this by moving
everything the thread needs into a `shared_ptr` it owns. Correct, but by
convention.

**P4. Single-flight offload with a result slot** (markdown `set_content_async`).
The most intricate one:

- a `shared_ptr<AsyncSlot>` holds the source, an `atomic<bool> cancelled` and
  an `atomic<bool> ready`
- a detached worker parses, checks `cancelled` at safe points, then does a
  release-store on `ready`
- `build()` (UI thread) does an acquire-load, adopts the result, and
  `const_cast`s `this` to write it into the widget
- a newer request made while one is in flight is kept in
  `async_latest_source_` and started when the current one lands

It's hand-rolled message passing: an atomic flag standing in for a Msg, a
`const_cast` standing in for `update`. It works, but every piece of it
(orderings, the cancel checks, the const_cast) is something a reviewer has
to re-verify by hand.

**P5. Shared read-mostly state** (theme `live_slot`, projections).
`std::atomic<const Theme*>` with acquire/release, plus an epoch counter. This
is sound only because the pointed-to `Theme` is never freed while
readers might hold it. The theme commits on this branch (*"the live slot
borrowed, and trusted, and both were wrong"*) were exactly that bug: the slot
held a pointer to a `Theme` the caller could destroy.

**P6. Signal handlers** (resize pipe, emergency restore).
`volatile sig_atomic_t`, self-pipe, a `pthread_sigmask` bracket around
teardown, `SA_NODEFER` re-entry guard, an alt stack for stack overflows. All
carefully reasoned, all in comments, all platform-specific.

**P7. Relaxed counters** (component generation, pool ids, stats).
`fetch_add(relaxed)` for "a number nobody else has". Harmless and correct.

### 1.3 What that tells us

1. maya is mostly safe **because it's single-threaded**, not because the types
   make it safe. The one-thread rule should become a type, not a comment.
2. Every real cross-thread path (P2, P3, P4, P5) is **message passing done by
   hand**. Each one reinvented a mailbox, and each one had bugs that were
   later fixed and written up.
3. The recurring bug is **lifetime**: something on one thread holding a
   pointer to something another thread can free (P2 self-join, P5 theme
   slot). Races on plain data are rare. Lifetime across threads is the real
   enemy.
4. Signal handling is **its own world** and should stay walled off in the
   platform layer.

So jaal's job is: make the single-owner rule a type, make message passing the
only built-in way across threads, and make it impossible for a thread to
hold something it doesn't own.

## 2. What "impossible" can mean in C++

Being honest up front. C++ has no borrow checker and no `Send` trait. There
are three levels:

- **Level A, rejected by the compiler.** The wrong program doesn't build.
- **Level B, caught by tooling.** It builds, but CI fails: a lint, TSan, ASan.
- **Level C, convention.** Documented, reviewed, not checked.

One more, between A and B:

- **A-runtime, made unreachable by the runtime.** The wrong program
  compiles, but the bad outcome can't happen: the runtime refuses the
  operation (and says so, or counts it) instead of letting it race or hang.
  Used where the type system can't see the cause (C++ can't stop `[&]` from
  reaching a nursery) but the runtime can decide it exactly, on every call,
  in every build. Never a debug-only check.

The goal: **everything in jaal's API is Level A**. Getting around it
requires something visible (a raw pointer, `std::thread`, `const_cast`,
`reinterpret_cast`), and those are Level B through a ban-list check. Level C
is kept for the few things no tool can check (async-signal-safety of a
callback), and each one is listed in section 9.

## 3. The model

jaal has exactly three ways for code on different threads to relate, and no
fourth:

1. **Owned**: data belongs to one thread. Only that thread can touch it.
2. **Moved**: data is handed from one thread to another. The sender gives it
   up.
3. **Shared immutable**: data nobody can change is shared by reference count.

Mutable data shared between threads is **not** one of the three. When it
seems necessary, it becomes an owner (a program or service) that others send
messages to.

Everything below is how the types enforce those three.

## 4. Building blocks

### 4.1 `affine<T>`: may cross threads, by move, once

A plain `Sendable` check (design.md 3.7) says what a type is. It doesn't
stop two threads from using the same object. The ownership part comes from
how jaal APIs take their arguments:

- every cross-thread API takes `T&&` of a **non-copyable** or by-value type
  and moves from it
- `Msg` is required to be `std::movable`, and jaal never copies a Msg after
  handing it off
- `Sink<Msg>::send(Msg)` takes by value, so the caller's object is moved in
  and the caller keeps nothing

What C++ can't do is stop the caller from using the moved-from object
afterwards. `-Wuse-after-move` (clang-tidy `bugprone-use-after-move`) is on in
CI, which makes that Level B.

### 4.2 `Sendable`, deep

design.md 3.7 listed `Sendable` as a shallow lint. It can now look inside
structs. C++26 structured binding packs (P1061) let a template name every
field type of an aggregate without reflection. Tested and working on GCC 16,
clang 22 and llvm-mingw clang 23:

```cpp
template <class T>
auto fields(const T& t) {
    auto& [...xs] = t;
    return meta::list<std::remove_reference_t<decltype(xs)>...>{};
}
```

So `Sendable<T>` is defined by structure:

| T | Sendable when |
|---|---|
| arithmetic, enum, `std::byte`, `bool` | always |
| `std::string`, `std::vector<U>`, `std::optional<U>`, `std::variant<Us...>`, `std::pair`, `std::tuple`, `std::array`, `std::map`, `std::unordered_map`, `std::unique_ptr<U>` | when every `U` is |
| `std::complex<U>` | when `U` is |
| `std::shared_ptr<const U>` | when `U` is `Frozen` (4.3) |
| `std::shared_ptr<U>` (non-const) | never |
| `T*`, `T&`, `std::string_view`, `std::span`, `std::ranges::subrange`, iterators, `std::function` | never |
| `std::move_only_function<Sig>` | never as data. Tasks use a separate path (4.6) |
| an aggregate struct | when every field is, checked recursively |
| a class with private fields | never, unless it opts in |
| any other class with a tuple protocol (`std::tuple_size<T>`) | never, unless it opts in: a binding then yields what `get<I>()` declares, not the class's state |

Opt-in for classes jaal can't look inside:

```cpp
template <> inline constexpr bool jaal::sendable_opt_in<MyHandle> = true;
```

A class with its own tuple protocol is in that group even when every member
is public: `auto& [...xs] = t` then binds what `get<I>()` returns, and the
class decides what that is, so a private pointer or `mutable` cache need not
appear. jaal reads the protocol as an interface, never as an inventory. Opt
in, and on a reflection build back the claim with `audit::claim` (core/
audit.hpp), which walks the real members. The std tuple-likes (`pair`,
`tuple`, `array`, `complex`, ...) have rules of their own in the table above.

An opt-in is grep-able and shows up in review. It's the one Level C hole in
this table.

With this, the example that defeated the shallow version is now rejected:

```cpp
struct GotLine { std::string_view text; };   // borrowed view hidden in a struct
using Msg = std::variant<GotLine>;
// error: jaal: Msg is not Sendable: field 'GotLine::text' is std::string_view,
//        which borrows memory another thread may free
```

**Where binding packs aren't available** (MSVC today; GCC and clang accept
them in C++23 mode as an extension, with a warning): `Sendable` falls back
to the shallow rules for aggregates, so it still rejects pointers, views and
non-const `shared_ptr` at the top level and in std containers, but it can't
see inside a user struct. That's a real weakening on that one toolchain.
The CI matrix builds on GCC and clang too, so a violation added on Windows
still fails CI on Linux. The feature is chosen by
`__cpp_structured_bindings >= 202411L`, never by compiler name.

### 4.3 `Frozen` and `shared<T>`: shared, never mutated

Some data really should be shared without copying: a parsed document, a
theme, a large config. `jaal::shared<T>` is the only built-in way:

```cpp
template <Frozen T>
class shared {
public:
    template <class... A> static shared make(A&&...);     // builds, then freezes
    auto operator->() const noexcept -> const T*;
    auto get() const noexcept -> const T&;
    // no non-const access, no .reset() that could free under a reader
};
```

`Frozen<T>` means "nothing in T can change through a const reference":

- `T` is `Sendable`
- no field is declared `mutable` (checked: structured bindings on a
  `const T&` give non-const types for `mutable` fields, tested on all three
  compilers)
- recursively, the same for every field
- no `std::atomic`, no mutex (those exist to allow changes)

This fixes the theme slot bug (P5) by construction. `live_slot` becomes an
atomic `shared<const Theme>`, and a reader's copy keeps the theme alive for
as long as it holds it. Nobody can free a theme out from under a reader,
because nobody holds a raw pointer.

### 4.4 `Sink<Msg>`: the only way back into a loop

As in design.md 3.6, plus what the maya bugs teach:

```cpp
template <Sendable Msg>
class Sink {
public:
    auto send(Msg m) const -> bool;               // false once the kernel is gone
private:
    std::weak_ptr<detail::mailbox<Msg>> box_;
    explicit Sink(std::weak_ptr<...>);            // only the kernel mints sinks
    friend struct kernel_access;
};
```

- **Weak by type.** There's no API that turns a Sink into a strong reference,
  so a task can never keep the mailbox alive. The P2 cycle, leak and
  self-join can't be written.
- **The mailbox is never destroyed on a worker.** The kernel holds the only
  strong reference and destroys it on the kernel thread during `finish()`.
  A `static_assert` in the mailbox's destructor path can't check threads,
  so a debug-build assert does (Level B), and the type makes it unreachable
  (Level A).
- **Msg must be Sendable**, so nothing borrowed rides along.

### 4.5 `loop_bound<T>`: the one-thread rule as a type

P1 is maya's real safety net, and today it's a comment. `loop_bound<T>`
makes it a type:

```cpp
template <class T>
class loop_bound {
public:
    auto get(loop_token) -> T&;               // need proof you're on the loop
    auto get(loop_token) const -> const T&;
};

class loop_key {                              // the kernel's minting key
    loop_key() = default;                     // PRIVATE: naming it is the forge
    friend struct loop_detail::minter;        // the one place a key is born
};

class loop_token {                            // proof "this code runs on the loop thread"
public:
    explicit loop_token(loop_key);            // so: kernel or on_loop() only
    loop_token(const loop_token&) = delete;   // can't be copied into a lambda
    loop_token(loop_token&&) = delete;        // or moved into one
};
```

- `loop_key`'s constructor is **private**. Only the kernel can mint a token
  directly, through the one `friend` the key has. This was the hole: the ctor
  used to be public-and-explicit, which stops `loop_token t{{}}` (brace
  elision) but not `loop_token t{loop_key{}}` — two more characters, and any
  worker had forged proof. `explicit` defeats elision, not naming.
- A task body never receives one, and it can't capture one: the token is
  neither copyable nor movable, and a lambda that captures it by reference is
  rejected because task bodies must be captureless (4.6).
- **There is no UNCHECKED static accessor.** No `loop_token::current()`, no
  singleton. This matters: a captureless lambda can still call any function
  and read any global, so an unchecked accessor would hand the token straight
  to a worker.
- `on_loop(f)` is the **checked** accessor, and it is how consumer code gets a
  token at all. It asks the kernel's per-thread identity "is this a loop
  thread?" and either runs `f` with a token or **aborts**, naming the rule. So
  the off-loop call is not quietly wrong; it is loud.

### Why there is an `on_loop()`, and the grade it costs

The three bullets above, minus the last one, were the original design. They
are sound, and they made `loop_bound<T>` **unusable**: a token could only come
from the kernel, and the kernel passed one to nothing. Across jaal, maya and
xibe the number of `loop_bound<T>` in production code was **zero**. All 68
of maya's `thread_local`s and all 25 of xibe's stayed raw, each asserting
P1 in a comment — exactly the state §1.2 calls the problem.

A guarantee nothing can adopt protects nothing. So the kernel now arms a
per-thread `loop_identity` for its whole lifetime (not just inside `step()` —
a host calls `view()` *between* steps, and `view()` is the code with the
caches worth protecting), and `on_loop()` mints proof only after checking it.

That trades Level A for Level B on one axis: an off-loop call is caught at
runtime, not compile time. It is still **A** for every route that mattered
before — the token can't be forged, copied, moved, captured, or sent — and
the failure it replaces is the one §1.2 names as *worse than a crash*: a
worker silently getting its own empty cache. A Level B rule with real
adopters beats a Level A rule with none.

`on_loop()` also refuses to let a reference or pointer into loop-bound state
escape the callback, since these are usually evicting caches and the handle
would dangle at the next mutation. Note this is NOT `guarded<T>`'s rule:
`guarded` requires `Sendable` because its data crosses a thread, while
`loop_bound` only ever hands data to the loop thread, so an owning
`shared_ptr<const T>` return is correct here and must keep compiling.

What changes for maya: its `thread_local` caches become `loop_bound` state
reached through `with()`. A worker that touches one aborts with a message
instead of silently rendering from an empty copy.

This is the largest migration item and doesn't need to happen at once.
`thread_local` keeps working. `loop_bound` is how new code, and code that's
touched, gets the check. xibe has started: the four render-path
`thread_local`s in `agent_timeline.cpp` and `tool_body_preview.cpp` are
`loop_bound<T>` now, and their allowlist grants are gone.

### 4.6 Task bodies: captureless, arguments by move

The P2 and P3 bugs came from what a task captured. jaal removes captures
entirely:

```cpp
// a task is a captureless function plus the values it's given, by move
template <Sendable Msg, class... Args>
    requires (Sendable<Args> && ...)
auto task(Args... args, auto body) -> Cmd<...>
    requires captureless<decltype(body), Sink<Msg>, std::stop_token, Args...>;

// in update:
return fx::task<Msg>(path, [](Sink<Msg> out, std::stop_token st, std::string path) {
    out.send(Loaded{read_file(path, st)});
});
```

- **Captureless** is checked by the standard's own rule: a lambda with any
  capture (even an unused `[&]`) is not default-constructible, and one with
  none is empty and is. A plain function pointer is the other accepted
  shape. This lets bodies take `const T&` and be generic, which a
  function-pointer conversion couldn't. Verified on all three compilers.
- **Everything the body needs is an argument**, and every argument must be
  `Sendable`. The body owns its inputs outright.
- So a task can't hold `this`, a reference to the model, a raw pointer,
  a `loop_token`, or the mailbox. None of those can be named inside a
  captureless lambda except through its arguments, and the arguments are
  checked.

The hole, stated plainly: a captureless lambda can still read and write
**globals and statics**. Captureless-ness stops borrowing from the caller;
it does not stop sharing through a global. That's why jaal itself has no
global mutable state reachable from user code (the `loop_token` point in
4.5), and why the ban-list check (section 7) flags `static` mutable
variables and `thread_local` in app code. TSan catches what slips through.
(Prototyped on GCC 16, clang 22 and llvm-mingw clang 23.)

That rules out every lifetime bug in maya's history of tasks, at compile
time.

The cost: slightly more verbose task code than `[&]`. That's the trade.

#### Jobs follow the same rule

`pool::post`, `pool::post_isolated`, `pool::submit` and `worker_group::post`
take a body of the same shape, `body(stop_token, args...)`: captureless,
every argument Sendable. So a background job can't borrow `this` or a local
and outlive it either. The kernel's own executor posts already-erased task
bodies through `pool_access`, a key app code has no reason to name.

When a job and its owner really must share one object, it goes in a
`co_owned<T>` (core/co_owned.hpp): reference counted, never null, a move
copies, and built only by `make()`, which requires `Sync<T>`.

`Sync<T>` (core/sync.hpp) means many threads may use the same `T&` at once.
On a plain struct it is checked field by field, as declared:

| field | Sync when |
|---|---|
| `const F` | F is Frozen |
| `guarded<U>`, `published<U>` | always |
| `std::atomic` of a number or enum | always |
| `const std::stop_source`, `const co_owned<U>` | always |
| `const shared_ptr<U>`, `const unique_ptr<U>` | U is Sync |
| a nested plain struct | its fields are |
| `std::pair`, `std::tuple`, `std::array` | each element is, checked as a field |
| a class with its own tuple protocol | never, unless it opts in |
| anything else | never: a writable field is a race |

A class jaal can't see inside opts in with `sync_opt_in` (xibe spells it
`MAYA_SYNC`). An opted-in field still has to be const unless the type can't
be assigned, because assigning the whole field is a write.

```cpp
struct Conn {
    const std::string             url;
    jaal::guarded<Session>        session;
    std::atomic<bool>             alive{true};
};
auto c = jaal::co_owned<Conn>::make(url);
workers.post([](std::stop_token, jaal::co_owned<Conn> c, std::string frame) {
    c->post(frame);
}, c, std::move(frame));
```

`scope` keeps `[&]`: it joins before returning, so its helpers can't outlive
what they borrow.

### 4.7 `scope`: structured concurrency for helpers

Sometimes a blocking job needs helper threads: read stdout and stderr at
once, run a watchdog next to a request, split a scan across cores.
`jaal::scope` runs a block, lets it start helpers, and joins every one
before it returns. A helper follows the same rule as a task (D45): the body
is captureless, and everything it uses is passed after it, by value, and
must be `Sendable`. State the owner shares with its helpers goes in a
`co_owned<T>` with a `Sync` T.

```cpp
const auto [lines, words] = jaal::scope(cap, [&](jaal::nursery& n) {
    auto a = n.spawn([](std::string t) { return std::ranges::count(t, '\n'); }, text);
    auto b = n.spawn([](std::string t) { return count_words(t); }, text);
    return std::pair{a.join(), b.join()};
});   // every helper has finished by this line, even on exception
```

- A helper can't capture, so it can't reach a local of the block or the
  caller: it can't outlive one, and it can't race on one. Each of these is a
  compile error with a sentence naming the rule.
- `nursery`, `handle<T>` and the capabilities aren't `Sendable`, so a helper
  can't be given one. It can't spawn, join a sibling, or wait on its owner:
  the only waits are the owner waiting on its own helpers, so the wait graph
  is a tree and can't deadlock. (These used to be runtime checks.)
- `scope` joins every helper before it returns, and a `handle` joins its
  helper when destroyed, so `(void)n.spawn(...)` waits at the end of that
  statement. `n.spawn_n(count, body, args...)` starts helpers that run side
  by side; each gets the index and its own copy of the args.
- `nursery` is neither copyable nor movable and only lives inside the block.
- The block itself may still capture `[&]`: it runs on the owner's thread,
  inside `scope`.
- If a helper throws, the others are asked to stop, all are joined, and the
  first exception is re-thrown. The parent's stop token propagates.
- For a data-parallel loop, `jaal::parallel_for(cap, n, width, body)` runs
  `body(i)` for every index across `width` threads, the caller included.
  It is the one place a helper uses a borrow: `body` is passed by
  reference, and every helper is joined before the call returns, so the
  borrow can't outlive it. Nothing escapes the call. `body` must be safe to
  call from several threads at once.

This is the Trio/Kotlin "nursery" pattern with Rust's `Send`/`Sync` split
made into concepts. What no type can see: a captureless helper can still
touch a global or a static. The banlist lint flags mutable statics.

### 4.8 `guarded<T, R>`: when there must be a lock

Sometimes a lock is the right answer (a cache shared by many workers).
`guarded<T, R>` makes the unsafe forms impossible to write, and its rank `R`
makes lock order a type:

```cpp
using cache_rank = jaal::rank<40, "app.cache">;
jaal::guarded<std::map<std::string, int>, cache_rank> cache;

void bump(const jaal::below<cache_rank>& cap, std::string k) {
    cache.with(cap, [](auto& m, std::string k) { ++m[k]; }, std::move(k));
}
```

- **The data is only reachable while the lock is held.** There's no getter,
  no raw mutex, nothing to forget to lock.
- **Nothing escapes the lock.** The body's result must be Sendable, which
  bans references, pointers and views into `T`. You get a copy out, never a
  handle in.
- **Locks are taken in rank order, or not at all (Level A).** See below.
- **Nothing that joins threads lives inside one.** `guarded<T>` requires
  `JoinFree<T>`: no part of `T` is a pool, a `worker_group`, or another
  `joins_on_destroy` type, because a destructor that waits would be a
  blocking wait under the lock that no signature shows. JoinFree is
  opt-out (a class it can't see into passes), so unlike Sendable it also
  walks the elements a tuple protocol declares: they can only add a joiner
  to find.
- Used rarely. The preferred answer is always an owner you send messages
  to, and a value read far more often than it changes is a `published<T>`,
  which has no lock and no rank.

#### Lock order is a type (core/capability.hpp)

Every lock-order deadlock is one thread holding A and taking B while another
holds B and takes A. jaal makes that program fail to compile.

Each `guarded` has a **rank**, a type: `jaal::rank<N, "name">`, or
`jaal::leaf` (the default, taken last). A thread may only take a lock ranked
strictly above everything it holds. Ranks are a strict total order, so
threads following the rule can't wait on each other in a cycle.

The rule is enforced with **capabilities**, values that prove what the
current thread holds:

| capability | means | made by |
|---|---|---|
| `const jaal::unlocked&` | holds no lock | thread entry (job, task, stream, scope helper), `thread_root` |
| `const jaal::held<R>&` | holds a lock ranked `R`, nothing higher | `guarded<T, R>` hands it to the body |
| `const jaal::below<R>&` | a *parameter*: "caller holds only ranks < R" | converts from the two above |

Taking a lock ranked `R` needs a `below<R>`. `unlocked` and `held<Q>` with
`Q < R` convert to it; nothing else does. So, each a compile error with a
compile-fail test (`tests/compile_fail/capability.cpp`):

- a lower-ranked lock inside a higher one (`cap_order_inversion`)
- two leaves held together (`cap_two_leaves`)
- re-entering the lock you hold (`cap_reentry`)
- a function declared `below<R>`, called under a lock ranked `>= R`
  (`cap_below_violated`)
- `wait_with`, `scope()`, `pool::shutdown`, `worker_group::stop` with any
  lock held: they take exactly `unlocked` (`cap_wait_under_lock`,
  `cap_scope_under_lock`, `cap_shutdown_under_lock`)
- taking a lock with no capability (`cap_missing`), forging one
  (`cap_forged`), copying, moving or addressing one (`cap_copied`,
  `cap_addressed`), sending one into a job (`cap_sent_to_job`), capturing one
  into a lock body (`cap_captured`)

A function that takes locks says so in its signature, and the requirement
flows up the call graph like any other parameter:

```cpp
Token fresh_token(const jaal::below<auth_refresh>& cap);   // takes auth_refresh, then higher
```

Capabilities can't be copied, moved, stored, addressed or sent, so one can't
outlive the frame that proved it or reach another thread. A lock body is
captureless with Sendable arguments, so the only capability it has is the
`held<R>` it was handed.

**Where they come from.** Only jaal makes them, only where it knows what the
thread holds: a job, task, stream body or scope helper may take
`const jaal::unlocked&` first and gets a fresh one (a fresh thread holds
nothing); a lock body gets `held<R>`; and `jaal::thread_root(f)` makes the
root one for a thread jaal didn't start (main, a test). `thread_root` and
jaal's internal `cap_access` are banned outside allowlisted files by the lint
(`ban_cap_mint`), so every root is a reviewed line.

**What stays runtime.** Shutting a pool down from one of its own jobs is a
wait for itself. The job legitimately holds `unlocked`; only "which pool am I
a job of" says it's wrong, so `pool::shutdown` checks that identity and
throws `lock_order_error` (noexcept paths print and abort).

**What it can't see.** A raw `std::mutex` (banned outside jaal by the lint),
a destructor that joins in a type jaal can't walk into and that isn't marked
`joins_on_destroy`, and a wait on something that isn't a jaal primitive (a
socket read). Those stay a matter of care.

This replaced a runtime checker (a per-thread stack of held levels that threw
`lock_order_error`). That found an inversion only after a thread walked into
it, and only on paths a test ran; xibe shipped two that way.

### 4.9 `once<T>` and `latch`-style results

For P4 (single-flight offload with a result slot), jaal gives the pieces so
nobody hand-rolls atomics again:

- **The result is a Msg.** The worker sends `Parsed{doc}` through a Sink. The
  loop's `update` adopts it. No `atomic<bool> ready`, no acquire/release, no
  `const_cast` into a widget.
- **Single-flight** is a keyed source: the key is "parse for widget X", so
  starting a new parse for the same key cancels the old one (its stop token
  fires) and the reconciler starts the new one. That's exactly
  `async_latest_source_` coalescing, done by the kernel.
- **Cancellation checks** use the task's `stop_token`, which is also what the
  kernel triggers at shutdown.

So maya's markdown async path becomes a task plus a Msg, with no atomics in
widget code at all.

### 4.10 Signals stay in the platform layer

P6 is correct and it stays where it is, moved into `jaal/platform/<os>/`.
The rule from design.md 6.7 holds: user code never runs inside a signal
handler, it only ever sees signals as events. The async-signal-safety
reasoning stays in one place, maintained by one person, tested by the
conformance suite.

`restore_guard` callbacks are the one place user code does run at crash
time. They must be `noexcept` (Level A) and async-signal-safe (Level C,
documented).

## 5. What each maya pattern becomes

| maya today | jaal | level |
|---|---|---|
| P1 `thread_local` caches | `loop_bound<T>` reached via `on_loop()`; token unforgeable, a worker aborts | A for forge/copy/move/send, B for the off-loop call |
| P2 BackgroundQueue + weak sink | `Sink<Msg>`, weak by type, mailbox destroyed only on the loop | A |
| P3 detached isolated threads | `isolated_task`: captureless body, Sendable args, owned by jaal's detach path | A |
| P4 markdown async slot | task + Msg, single-flight as a keyed source | A |
| P5 theme `atomic<const Theme*>` | atomic `shared<const Theme>`, readers hold a reference | A |
| P6 signal handlers | unchanged, moved into `platform/` | C (documented) |
| P7 relaxed counters | unchanged; jaal provides `id_source<Tag>` so the pattern has one home | A |

## 6. The bug classes, one by one

| bug | how it's prevented | level |
|---|---|---|
| use-after-free across threads | tasks own all inputs (captureless, Sendable args); `shared<T>` refcounts; Sink is weak | A |
| a thread outlives what it borrowed | only `scope` allows borrowing, and it joins first | A |
| data race on plain data | nothing mutable is shared: owned, moved, or frozen. `guarded<T>` for the rare lock | A |
| forgot to lock | `guarded<T>` has no unlocked access | A |
| reference escapes a lock | `with`/`read` results must be Sendable | A |
| lock-order deadlock | lock ranks are types; taking a lock needs a capability proving every held lock ranks lower (`below<R>`), and a body only has its own `held<R>` | A |
| wait / join / shutdown under a lock | they take exactly `unlocked`; `guarded<T>` refuses a `T` whose destructor joins | A |
| pool shut down from its own job | identity check in `pool::shutdown`, throws `lock_order_error` | A-runtime |
| waiting on a sibling helper (join cycle) | `nursery` and `handle` aren't `Sendable`, so a helper can't be given one: only the scope's own thread can `spawn`/`join`, and the wait graph is a tree | A |
| helper blocks sending to the loop that is joining it | the mailbox knows who waits on the sender (`kernel/waits.hpp`) and refuses instead of blocking; counted in `loop_full` | A-runtime |
| loop blocks sending to its own full mailbox | refused and counted in `loop_full` | A-runtime |
| a stopped subscription's message reaches `update` | every message carries its ORIGIN; the loop drops a stopped origin's messages at drain AND re-checks at fold time, after re-subscribing (so a stop earlier in the same batch counts) | A-runtime |
| shutdown waits out the grace on a blocked sender | the mailbox is closed before workers are joined, releasing blocked senders | A-runtime |
| cycle keeps runtime alive (P2) | Sink can't be upgraded to strong | A |
| worker destroys runtime, self-join (P2) | mailbox's only strong owner is the kernel | A |
| exception kills process from a worker | every thread body is wrapped (from xibe's `isolated_thread`) | A |
| detached thread leaks work at exit | isolated tasks get the stop token; the kernel requests stop | A |
| stale state read from another thread | loop state is `loop_bound`; a worker can't get a token and aborts if it asks | A/B |
| borrowed view inside a Msg | deep `Sendable` via structured binding packs | A |
| mutable field inside "immutable" shared data | `Frozen` rejects `mutable` fields | A |
| a task shares data through a global or static | ban-list flags mutable statics; jaal exposes none | B |
| a wait jaal can't see (condition variable, semaphore, latch, barrier) | ban-list: `condvar`, `semaphore`, `latch` outside jaal's own primitives (granted per file) | B |
| `volatile` used as synchronisation | ban-list `volatile` | B |
| a slow `update` stalls the loop (a dropped frame, a stuck key) | `options::fold_budget_time` (8 ms): every fold over it -- update plus the rollback copy -- is reported by message, trace or not, and counted (`slow_folds()`) | A-runtime |
| use after move | `bugprone-use-after-move` | B |
| raw `std::thread` / `.detach()` / `std::async` in app code | ban-list test | B |
| race on a global or captured local jaal can't see | TSan in CI | B |
| async-signal-unsafe code in a restore callback | documented | C |

## 7. The escape hatches, and keeping them honest

C++ lets anyone reach around a type with a raw pointer or a cast. jaal can't
stop that. It can make it visible:

1. **A ban-list check** (like the layering test): fails on `std::thread`,
   `.detach()`, `std::async`, `std::mutex`, `std::atomic`, `const_cast` and
   `thread_local` outside an allowlist file. The allowlist is the list of
   places a human has checked by hand. jaal's own `platform/` and `kernel/`
   are on it. In maya and xibe, that list starts long and shrinks.

   Point it at **every tree in the chain**, not just jaal's. jaal running
   the check over its own sources says nothing about a consumer: maya can
   park render state in a `thread_local` and xibe can spawn a bare
   thread beside the loop, and jaal will never see either. Both were
   audited in 2026-09; xibe had been running it for a while, maya had
   not, and maya is the layer with by far the most raw primitives (123
   uses: the render caches, the palette publish, the markdown async
   worker). Every one turned out to be deliberate and correct — which is
   exactly the state in which a gate is cheap to adopt and worth having,
   because the next one now has to be argued for.

   Pair it with a **rot check** (`prune_allowlist.cmake`). The ban-list
   only ever LOOKS UP the allowlist, so a grant whose justification is gone
   is silently ignored rather than reported — the exemption outlives the
   code, and the next person to add a mutex to that file inherits a pass
   nobody granted them. Measured in xibe when it was added: 4 entries
   named files that no longer existed, 28 granted primitives the file had
   stopped using.
2. **TSan and ASan presets** run the whole test suite. They already exist in
   CMakePresets.json.

   Drive the **real** subsystems, not just models of them. A harness that
   exercises a hand-written stand-in for a shared seam catches a mistake in
   the PATTERN; only linking the actual translation units catches a mistake
   in the CODE, and the two drift. xibe keeps both
   (`race_harness_test` and `real_subsystem_race_test`) for that reason.
3. **The simulated platform** runs concurrent tests under a seeded scheduler,
   so a race that shows up once in a thousand real runs shows up on a
   specific seed, every time.
4. **`sendable_opt_in`** is grep-able, and each use needs a comment saying
   why the type is safe to send.

## 8. Costs

- **Verbosity.** Captureless tasks with explicit arguments are wordier than
  `[&]`. That's the price of the lifetime guarantee, and it only applies to
  code that crosses threads.
- **Compile time.** Deep `Sendable` walks every field of every Msg type. It's
  one expansion per struct and memoised, but xibe's Msg is big. Measure at
  migration step 5 (design.md 12).
- **Copies.** Moving data across threads instead of sharing it costs moves,
  and occasionally copies. `shared<T>` covers the cases where that matters.
- **Aggregates only.** Deep `Sendable` works on plain structs. Classes with
  private fields, or with their own tuple protocol, need an opt-in, and
  that's a real hole a careless opt-in opens. `audit::claim` checks the
  claim on reflection builds.

## 9. What's still convention (Level C)

Kept short on purpose:

1. `restore_guard` callbacks must be async-signal-safe.
2. `sendable_opt_in` and `sync_opt_in` must only be used for types that are
   actually safe to move between threads / use from many at once.
3. `update` and `view` must be pure. (design.md 3.1.)
4. Code outside jaal that uses raw threads anyway, if it's on the allowlist.

## 10. Build order

These go into `core/` and `kernel/`, in order:

1. `core/sendable.hpp`: deep Sendable with structured binding packs, opt-in
2. `core/frozen.hpp` and `core/shared.hpp`
3. `core/sink.hpp`, weak by type, only minted by the kernel
4. `core/fx/task.hpp`: captureless body, Sendable arguments
5. `kernel/loop.hpp`: `loop_token`, `loop_bound<T>`
6. `kernel/scope.hpp`: `scope` and `nursery`
7. `kernel/guarded.hpp`
8. `tests/lint/`: the ban-list check
9. Compile-fail tests for every Level A row in section 6. Each row gets a
   program that tries the bug and must not build.

Row 9 is what makes this real. A guarantee without a compile-fail test is a
claim.
