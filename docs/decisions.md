# Design decisions

Each entry is a choice that shaped jaal: what was decided, what else was on
the table, why, and what it costs. Where a decision came from a real bug, the
bug is named. Newer entries at the bottom.

For the full technical design see [design.md](design.md); for the threading
model see [concurrency.md](concurrency.md); for scope see
[scope.md](scope.md).

---

## D1. jaal is a runtime, not a framework

**Decision.** jaal is the Elm loop plus the platform layer. No rendering, no
widgets, no protocols.

**Alternatives.** Grow maya's loop into a full application framework
(rendering + networking + storage), or ship "batteries included".

**Why.** The loop, the timers and the OS waiting are the same for a
terminal app, a GUI and a server; the drawing and the protocols aren't.
Pulling the shared part out lets maya stay a renderer and lets a server use
jaal without a terminal library. Batteries are easier to add later as
separate libraries (they're just effects) than to remove from a core.

**Cost.** Anyone building a real app needs a host: maya for terminals, their
own for servers. That's more pieces than one framework.

## D2. Effects live in the type (rows)

**Decision.** A `Cmd` carries the set of effects it may contain:
`Cmd<Msg, row<quit, after, beep>>`. A host must handle every effect in the
program's row or it doesn't compile.

**Alternatives.** One closed `Cmd` variant (maya's), or type-erased effects
checked at runtime.

**Why.** maya's closed variant forced its generic `Cmd` to know about
terminal scrollback, and made any other host impossible. Runtime-checked
effects fail in production instead of at build time. Rows let each host
bring its own effects, and let a component say "I only use `after`", which
the compiler then holds it to.

**Cost.** Longer types (mitigated: `jaal::Cmd<Msg, extra...>` names only the extras), and every
`Cmd` type is an instantiation. Rows are canonicalised (sorted by name,
deduplicated) so spelling and order never create distinct types.

## D3. Rows widen, never narrow

**Decision.** `Cmd<Msg, A>` converts to `Cmd<Msg, B>` when A ⊆ B, implicitly.
The other direction is `= delete("reason")`.

**Why.** It's subtyping: a child component using fewer effects fits into a
parent that allows more. Narrowing would let a parent smuggle effects past a
component's declared set.

## D4. The kernel never owns the thread

**Decision.** The kernel is a value you drive: `start`, `route(event)`,
`step`, `next_deadline`, `finish`. `run<P>()` is a thin loop over it.

**Alternatives.** A `run()` that owns `main()`, as maya's does.

**Why.** GUI toolkits own the main thread (and macOS requires it). Servers
may already have an event loop. Tests want to step by hand. A kernel that
owns the thread can't be embedded in any of them.

**Cost.** Hosts write a little more glue. `run<P>(host)` covers the common
case.

## D5. The kernel is not movable

**Decision.** `kernel` can't be copied or moved; `start()` returns it by
guaranteed copy elision.

**Why.** Tasks, streams and the host hold references into it (sinks point at
its mailbox). A move would leave them pointing at the old address. Making it
immovable turns that into a compile error.

## D6. One message at a time, on one thread

**Decision.** `update` runs on the loop thread, one message at a time. Work
off the loop comes back only as messages through a `Sink`.

**Why.** It's what makes `update` lock-free by construction, and replay
possible. maya already worked this way informally (68 `thread_local`s
relying on it); jaal makes it the only way.

**Cost.** Heavy computation in `update` blocks the loop. The answer is a
task or stream, which is the Elm answer anyway.

## D7. Deep `Sendable`, via structured binding packs

**Decision.** Before a value crosses threads, jaal checks it holds nothing
borrowed, looking inside plain structs field by field (C++26 P1061).

**Alternatives.** A shallow check (pointers and views at the top level only),
or no check.

**Why.** The shallow version missed a `string_view` one struct deep, which
is exactly how real bugs hide. P1061 made the deep check possible without
reflection. Classes jaal can't see inside must opt in explicitly, so every
unchecked type is a visible, commented claim.

**Cost.** Needs GCC 16 / clang 22. It found a real race in xibe
(`LazyBytes`, 19 TSan reports → 0) on its first run against real code.

*Refined by [D47](#d47-a-tuple-protocol-is-an-interface-not-a-list-of-fields):
a class's own tuple protocol is not taken as its list of fields.*

## D8. `Frozen` is separate from `Sendable`

**Decision.** Two properties: `Sendable` (safe to *move* to another thread)
and `Frozen` (can't change through `const`). Sharing requires both.

**Why.** They really are different: a `unique_ptr<T>` is safe to move but not
to share (every holder could mutate `*p`); a `string_view` is immutable
through itself but borrows memory. One property can't express both.

## D9. Task bodies can't capture

**Decision.** A task or stream body must be captureless; everything it
needs is passed as `Sendable` arguments.

**Alternatives.** Allow captures and trust the author.

**Why.** Every lifetime bug in maya's background queue came from what a task
captured (a strong reference to the queue caused a cycle, then a worker
joining itself at shutdown). Checked by conversion to a function pointer,
which the standard only allows for captureless lambdas.

**Cost.** Slightly wordier task code. The one hole: a captureless function
can still touch globals, which the banlist lint and TSan cover.

## D10. `Sink` is weak by type

**Decision.** A `Sink` holds a `weak_ptr` to the mailbox and can't be made
strong. Only the kernel creates sinks.

**Why.** maya's queue-owns-task-owns-queue cycle. Here it can't be written:
a task can never keep the runtime alive, and a send after shutdown just
returns `false`.

## D11. Subscriptions are reconciled by key

**Decision.** `subscribe(model)` returns a description; the kernel diffs it
against what's running by key. Same key: kept (a timer keeps its phase). Key
gone: stopped. New key: started.

**Why.** This is Elm's model, and it's what makes long-lived work
declarative: the program says what should be running, never "start" or
"stop". maya keyed timers by interval only, which silently starved every
second timer with the same interval; jaal keys `every` by (interval,
position).

## D12. Routers vs sources

*Superseded by [D43](#d43-input-is-onmodel-event-not-a-subscription).*

**Decision.** Two kinds of subscription. Routers are stateless filters over
host events, rebuilt every `subscribe()`, and may capture. Sources have a key
and a lifetime.

**Why.** They have different lifetimes and different safety rules. A router
runs on the loop thread inside dispatch, so capturing is safe. A source runs
work that outlives a single call, so it follows the task rules.

## D13. Re-subscribe between events

*Superseded by [D43](#d43-input-is-onmodel-event-not-a-subscription): the
rule holds by construction now.*

**Decision.** Host events are routed one at a time; the program is
re-subscribed between them.

**Why.** maya's "^T m o" bug: a fast terminal delivers `^T m o` in one read.
Routing all three through the subscription from before `^T` sends `m` and
`o` to the editor instead of the picker `^T` just opened.

## D14. One reactor concept, per-OS backends, one conformance suite

**Decision.** Waiting is a `Reactor` concept with backends (epoll, kqueue,
poll, Windows); every backend runs the same conformance suite.

**Alternatives.** `#ifdef` per call site, or one lowest-common-denominator
backend.

**Why.** Per-OS behaviour is where the bugs are (a timeout cast that wraps,
EINTR ending a wait early, a hangup that looks like "readable"). One suite
that every backend must pass turns "works on my OS" into a test.

**Cost.** macOS is compiled but not yet run; Windows is run under wine.

## D15. Level-triggered readiness

**Decision.** Every reactor reports a handle as ready for as long as it is,
not only on the edge.

**Why.** Edge-triggered loses data if a caller doesn't drain a handle fully.
The suite first missed this (epoll with `EPOLLET` passed); a dedicated check
now fails it.

## D16. Timeouts round up, and conversions saturate

**Decision.** A deadline becomes a wait timeout by rounding up, in one
function; duration conversions clamp instead of overflowing.

*Refined by [D46](#d46-waits-are-in-nanoseconds): the round-up now happens
in the reactor, at the OS's own resolution, not at a whole millisecond.*

**Why.** Rounding down made maya wake just before a timer, find nothing, and
spin. And `duration_cast<nanoseconds>(milliseconds::max())` wraps to −1 ms,
so a "never" timer fired at once — found by a test, one step before the
overflow-safe addition that was already there.

## D17. Signals are events

**Decision.** No user code runs inside a signal handler. Signals become
events on the loop thread. A program that doesn't handle Ctrl+C still stops
(exit 130).

**Why.** Async-signal-safety is hard and belongs in one place. And a program
must never become un-killable because it forgot to ask for Ctrl+C.

## D18. The mailbox wakes under its lock

**Decision.** `post()` signals the waker while holding the mailbox lock.

**Why.** A poster paused between unlocking and waking could run its wake
after shutdown closed the reactor fd and the OS reused the number, writing
into the wrong file. TSan didn't see it (a use-after-close, not a data race);
a test holding the poster in that window did: 20/20 rounds before, 0/20
after.

## D19. Faults are contained, with a policy

**Decision.** A throwing `update`, `subscribe`, effect or task is caught and
reported. `stop` (default) quits with 70; `skip` restores the model exactly
and drops the message.

**Why.** `update` takes the model by value; a throw left it moved-from (a
3-line model came back with 0). Tasks' exceptions were swallowed, so the
program waited forever. Keeping the model needs a copy before each `update`,
which is only paid under `skip`, and only for copyable models.

## D20. Shutdown is bounded

**Decision.** Shutdown waits a grace period for workers, then abandons
stragglers and reports them.

**Why.** A task ignoring its stop token hung `finish()` forever. Abandoning
is only safe because the pool's state is co-owned by every worker, so an
abandoned worker returning later touches memory it still owns (checked
under ASan/TSan).

## D21. Streams are core sources

**Decision.** `Sub::stream(key, body, args...)`: long-running work that runs
while subscribed and is cancelled when not. The kernel runs it; no host code.

**Why.** "Keep this running while I'm in this state" is the most common
thing real apps need (downloads, watchers, readers), and tasks can't be
cancelled per call. A stopped stream's late sends are dropped by generation,
so a cancelled stream can't land a message in a model that no longer
expects it.

## D22. Hosts produce a variant of event kinds

*Partly superseded by [D43](#d43-input-is-onmodel-event-not-a-subscription):
the variant stays; routers are replaced by `on()` overloads.*

**Decision.** A host's event type can be a `std::variant`; each router takes
one alternative. A router for a kind the host never produces is a compile
error.

**Why.** A real host has several kinds (keys, mouse, resize). The first
version only matched one type, so `on_key` and `on_mouse` couldn't coexist.

## D23. Replay folds messages, not effects

**Decision.** Record the messages `update` folds; replay them straight
through `update` with no effects run.

**Why.** Effects are the run's outputs; re-running them (network, files) is
what a replay must not do. The recorded messages already hold what those
effects produced. It works because `update` is pure, and fails loudly when
it isn't, which is useful in itself.

## D24. No hosted CI

**Decision.** `scripts/check.sh` runs the whole matrix locally.

**Why.** The maintainer's choice. The script covers gcc, clang, ASan, TSan
and Windows under wine in about two minutes, and exits non-zero on any
failure.

## D25. The smallest core that can express everything

**Decision.** An effect or source is built in only if it can't be written
outside jaal, because it needs the kernel's clock, worker pool, fold or
subscription lifecycle. The core is: `quit`, `send`, `after`, `task` (pool
or isolated, optionally keyed), `cancel`, `now`, `random`, `every`,
`stream`, plus input through `on(model, event)`.

**Alternatives.** Ship common effects (HTTP, files, processes, logging) in
the core.

**Why.** Every built-in is a permanent promise that must behave the same on
every OS and in the test host. With `task` and `stream` in the core, a
watcher, a socket reader or a download is a library, not a kernel change.
`isolated_task` was merged into `task` as a placement, since it differed
only in which thread runs it. `now` was added because a task reading
`std::chrono` reads the real clock, which the test host can't control.
`random` was added for the same reason: a program drawing from its own
generator isn't reproducible, so a sim seed wouldn't reproduce a run and a
bug found by `explore()` couldn't be replayed. The kernel owns the stream
and reports the seed it used (`seed_used()`), so a real crash comes back.
`send` was added because the fold is the kernel's: the alternative,
`after(0ms, m)`, goes through the timer heap and doesn't arrive until the
next step, so every "and also do this" cost a frame and made tests wait on a
clock for something that isn't about time.

By the same rule, `debounce<T>`, `throttle`, `child<>` and `children<>` are
NOT effects. They need no clock, thread or subscription of their own, so
they're plain values and type aliases in `core/` — which means they replay,
fold under `given`, and cost nothing at runtime.

## D26. Invalid states are unrepresentable

**Decision.** Where a struct allowed combinations that mean nothing, it
becomes a type that can only hold valid ones.

**Examples.**
- `turn` had `bool quit` and `int exit_code`. An exit code without a quit
  was representable. It's now `std::optional<int> exit`: set exactly when
  quitting, with its code. The kernel's own `quit_` + `exit_code_` pair
  became one `std::optional<int>` the same way.
- Task placement is a closed enum (`pool` / `isolated`) rather than a bool,
  so the choice is spelled at the call site.
- The kernel isn't movable, a `loop_token` can't be copied or made, a
  `nursery` can't escape its `scope`, and a `shared<T>` can't be null.

## D27. Fast paths are measured, then built

**Decision.** Optimisations go where a profile says, and the before/after
number is recorded where the change is.

**Examples.**
- An idle `step` took the task-fault lock and the mailbox lock every time:
  75% of its cost. Both now check an atomic hint first and only lock when
  there's work. 36 ns → 3.6 ns.
- Reconciling a subscription built three hash maps and five vectors per
  call. Subscription sets are small, so it now uses flat vectors reused
  across calls. 1150 ns → 660 ns for an 8-timer Sub.

**Cost.** Two more atomics (on the allowlist, with reasons). The lock-free
checks are hints: a false "empty" is corrected by the wake that came with
the message, so nothing is delayed or lost (TSan-clean).

## D28. Simulation runs background work on the loop thread

**Decision.** `sim<P>` swaps the kernel's executor for one that runs each
task body on the loop thread at `now + random latency`. One seed picks the
latencies, breaks ties between things due at the same instant, and decides
injected crashes and hangs. Stream bodies aren't run; the test feeds them.

**Why.** The bugs worth finding are ordering bugs: a result arriving after
a newer one, a timer firing between two replies. With real threads they
show up once a month in production. With the seed in charge, `explore()`
tries hundreds of orders in milliseconds and hands back one seed that
breaks, which reproduces every time and replays through `update`.

**Alternatives.**
- Real threads with random sleeps: slow, and a failure can't be replayed.
- Deterministic threads (a scheduler that hands out turns): would run
  blocking bodies, but needs every lock and wait to go through it. jaal's
  task bodies can call anything, so that can't be enforced.
- `<random>` distributions: their output differs between standard
  libraries, so a seed from a Linux CI run wouldn't reproduce on Windows.
  jaal uses splitmix64 and its own range reduction.

**Cost.** A task body that blocks (waits on its stop token, reads a
socket) hangs the sim; such work is tested by scripting its result
messages with `at()`. The kernel got one indirection: tasks go through a
virtual `executor` call. The host picks it (`make_executor`), so the
default path is still the pool and nothing in `options` changed.

**Measured.** A full run (kernel start, 3 inputs, 3 tasks, 2 invariants,
shutdown) is ~1.1 us: about 900k seeds a second on one core.

## D29. Composition carries the id by value, not in a capture

**Decision.** `Cmd::map` and `Sub::map` take a mapper that must be a plain
function pointer whenever the effect holds background work, because that
mapper runs on the worker or stream thread. To make a keyed LIST of children
possible, `map_with(id, f)` calls `f(id, msg)` with an owned, `Sendable` id
stored in the effect. `children<Child, Parent, Wrap>` is built on it.

**Alternatives.**
- Let `map` capture. That's the obvious fix and it's wrong: the capture
  would have to cross a thread, and `Sendable` exists precisely to stop
  that. A captured `this` or a reference into the model is a use-after-free
  the moment the child is removed.
- Make the id part of `Child::Msg`, so the child stamps its own id. Then
  every child has to know its position in its parent, which is backwards,
  and a child reused in two places needs two Msg types.
- Type-erase the mapper into a `std::function`. Allocates per effect, and
  still permits a capture that isn't `Sendable`.

**Why.** The id is data, so it can travel like data: by value, as a task
argument does. That keeps one rule ("nothing crosses a thread unless it's
`Sendable`") instead of carving an exception into it. The check is local: an
effect provides `fmap_with` or it can't be mapped with an id, and the error
says which effect is missing it.

**Cost.** Every effect that carries a `Msg` now needs `fmap_with` beside its
`fmap` — five lines for a data effect, and for `task`/`stream` a second
`static_assert` pair. A host adding its own effect only needs it if that
effect should work inside a `children<>` list.

**The bug it prevents.** Two children subscribing to the same stream key.
The reconciler keys streams by string, so unprefixed they reconcile to ONE
subscription: one child's feed silently drives the other, and closing either
stops both. `children<>` prefixes each child's keys with its id, so they
stay distinct and stop independently (`tests/core/children_test.cpp`).

## D30. Resume from a model; the journal is the app's

**Decision.** `kernel::start_from(host, model, resume_cmd)` starts a kernel
from a model the caller already has, instead of `init()`. `run<P>` takes it
through `durable<P>{resume, resume_cmd, journal}`; `headless` through the
`resume_from` tag. `replay_from(model, msgs)` folds a journal tail onto a
snapshot.

**Why it's core (D25).** Everything else a durable program needs can be
written outside jaal: the journal hook already existed (`record`), and
storage is the app's. Starting a live kernel from a given model could not:
`start()` always ran `init()`. So this is the only piece jaal adds.

**The rules.** `init()` and its Cmd are not re-run: they are outputs of the
run that produced the model, and effects are never re-run (the replay
rule). `subscribe(model)` does run, so timers, streams and routers the
model asks for are live again: subscriptions are a function of the model,
not history. Work a restart must redo is explicit, in `resume_cmd`.

**Not done.** No journal format, no serializer, no fsync policy. Those
depend on the app's storage and its Msg, and a generic codec would have to
guess at both. (`tests/kernel/resume_test.cpp`)

## D31. One program shape: per-case update, in-place model, declared Cmd

**Decision.** A program is written exactly one way:

```cpp
struct Model { ... };  using Msg = std::variant<A, B>;
using Cmd = jaal::Cmd<Msg, extra...>;   using Sub = jaal::Sub<Msg, extra...>;   // Sub optional
static Cmd init(Model&);                // optional
static Cmd update(Model&, A);  static Cmd update(Model&, B);
static Sub subscribe(const Model&);     // optional
```

Removed, because each was a second way to say the same thing:
`jaal::program<Model, Msg, fx_list<>, src_list<>>` (a base class that
generated the aliases), `step` (a second return type), by-value
`std::pair<Model, Cmd> update(Model, Msg)`, two `init` signatures,
`CoreCmd`/`CoreSub` (a third spelling of `Cmd<Msg, core_fx>`), row-taking
`Cmd<Msg, row_union<core_fx, make_row<...>>>` in programs, `overload{}`,
and `child::match` / `children::match` (routing is an update overload now).

**Why.**
- *Single source of truth.* The effect set is stated once, in `Cmd`.
  Before, it was deduced from whatever `update` returned, so a program's
  row lived in its return type and in `program<>`'s lists and in any
  `row_union` a user spelled by hand; they could disagree.
- *The compiler does the dispatch.* A `Msg` case is matched to its `update`
  by overload resolution. The hand-written `std::visit` (or chain of
  `get_if`) was the most repeated boilerplate in every program and the
  place a case got silently dropped. Now a missing case is a compile error
  that names it: `'Counter' has no update for message 'Counter::Reset';
  add: static Cmd update(Model&, Counter::Reset)`.
- *Nothing to forget to return.* With `pair<Model, Cmd>` by value, every
  branch rebuilt `{m, cmd}`; returning a stale copy of the model was a
  real bug class. In place, the model is simply what `update` left.
- *Encapsulation.* One internal namespace, `prog::init/update/subscribe`,
  is the only code that calls a program. Kernel, `given`, `replay`,
  `timeline`, `child` and `children` all go through it, so the shape can't
  drift between them. The class templates are `basic_cmd`/`basic_sub`
  (exact row, for generic code); apps see only the `Cmd`/`Sub` aliases.

**What in-place costs.** `update` taking `Model&` looks less functional.
Purity in jaal was always "no effects except the returned Cmd", which is
unchanged: `update` still can't reach the world, and replay/sim still
reproduce a run exactly. What changed is fault handling: a throwing
`update` may leave the model half-changed. `fault_policy::skip` already
copied the model first and restores it; under `stop` the program is
quitting anyway (kernel/fault.hpp). Measured by the existing fault tests,
which pass unchanged.

**Alternatives.**
- Keep both shapes. Rejected: two ways to write a program means two ways
  to read one, two sets of diagnostics, and docs that have to explain when
  to use which.
- `update(const Model&, Msg) -> pair<Model, Cmd>` (pure by signature).
  Rejected: it keeps the copy-and-return ceremony and the stale-copy bug,
  and C++ can't enforce purity through a signature anyway.
- A single `update(Model&, Msg)` with the user visiting. Rejected: it's the
  boilerplate this removes, and it can't name a missing case.

(`tests/compile_fail/kernel.cpp` cases 4 and 5 pin the two diagnostics a
newcomer hits first.)

## D32. Deadlocks and stale messages: unrepresentable, or refused at runtime

**Decision.** Every way jaal knows of to deadlock, or to deliver a message
from a stopped subscription, is either a compile error or refused by the
runtime on every call, in every build. No debug-only checks.

**The four holes, and what closed each.**

1. *A stopped stream's message reached `update` (a real bug, reproduced:
   `features_test` failed 75 runs in 300 on clang).* Two windows. (A) The
   message was still in the mailbox when the stream stopped; liveness had
   been checked by the SENDER, at send time, which can never close that
   window. (B) The message had been drained into the same fold batch as the
   message that stopped its stream: `[Rekey, Item(0)]` folded `Rekey`, then
   `Item(0)`, and only re-subscribed after the batch. Fix: every message
   carries its ORIGIN (a stream run or `every` timer gets one). The mailbox
   drops a retired origin's messages at drain; the kernel carries the
   origin to the fold, re-subscribes first if an earlier message in the
   batch changed the model, and drops the message if its subscription is
   gone. Liveness is loop state and is decided on the loop, at the last
   moment, so no thread interleaving reaches `update`. The cross-thread
   `live_streams_` set and its lock are gone. `stream_stop_test` reproduces
   both windows deterministically; the old kernel fails it.

2. *Lock-order deadlock through `guarded<T>` (was Level B, debug only).*
   `with`/`read` now take a captureless function plus Sendable arguments.
   A second `guarded` can't be captured, and can't be passed (it isn't
   Sendable; neither is a pointer, reference or `reference_wrapper`). The
   second lock has no name inside the first. Compile-fail tests pin both
   routes.

   *Superseded: lock order is now a type.* The body rule left one route,
   a global or static `guarded` named from inside another's body, and a
   runtime level checker (a per-thread stack, `lock_order_error`) closed
   it. That checker only fired after a thread walked into an inversion, on
   a path a test happened to run. xibe shipped two that way: a leaf
   cache whose body refreshed a token behind a ranked lock, and a logger
   whose rotation lock was taken from inside any other lock's body once
   the log reached 32 MB. Both aborted users' sessions, neither in CI.

   Now every `guarded<T, R>` has a rank TYPE, and taking it needs a
   capability (core/capability.hpp) proving every held lock ranks lower;
   blocking calls need `unlocked`. Capabilities are made only at thread
   entry, in a lock body, or by `thread_root` (lint-allowlisted), and can't
   be copied, moved, addressed or sent. A function that takes locks says so
   in its signature (`below<R>`), so the requirement travels up the call
   graph like any parameter: the static named from the wrong body is now a
   compile error at that call. The runtime checker is deleted; only the
   identity check "is this pool's own job shutting it down" remains.
   `tests/compile_fail/capability.cpp` pins fifteen shapes.

3. *Join cycle in a scope.* A helper could reach a sibling's `handle`
   through `[&]` and join it while the sibling joined back. Now only the
   thread that opened the scope may `spawn` or `join`, so the only waits
   are owner → helper: a tree, no cycle. The same rule gives the nursery's
   helper list a single writer, which removes a data race. A helper that
   tries gets `scope_misuse`, surfaced from `scope()`. (Since D45 a helper
   can't capture or be given a nursery or handle, so this is a compile
   error and `scope_misuse` is gone.)

4. *A scope helper blocking on the full mailbox of the loop that joins it.*
   Only the loop drains; the loop waits for the helper. The mailbox already
   refused a blocking post from the loop thread itself; it now also refuses
   one from any thread the loop is (transitively) waiting on, tracked by
   `kernel/waits.hpp` (each helper inherits its owner's waiters plus the
   owner). Counted in `mailbox_stats::loop_full`. A thread the loop is NOT
   waiting on still gets real backpressure.

**Why runtime for 3 and 4.** C++ can't forbid a `[&]` lambda from reaching
the nursery without forbidding the borrowing `scope` exists for, and it
can't see which thread a Sink is used on. But the runtime can decide both
exactly, every time, at O(depth) cost. That's "A-runtime" in
docs/concurrency.md §2: the program compiles, the bad outcome can't happen.

**Measured.** `features_test` + `stream_stop_test`, 200 runs each on clang
and tsan: 0 failures (was 75/300 on clang, ~1/40 on tsan).

## D33. `registration::modify(interest)` is part of the Reactor concept

**Decision.** A registration can change what its handle waits for, keeping
its token: `reg.modify(interest::read_write)`. It's in the `Reactor`
concept, so every backend has it and the conformance suite holds all four to
the same behaviour.

**Why.** Found by writing a real socket host (`examples/server.cpp`). A
write to a socket takes what fits and returns `EAGAIN`; the host must then
wait for writability, and stop waiting once its buffer drains. Without
`modify` the only way is to drop the registration and watch again, which:

- costs two syscalls instead of one, per direction change, per connection;
- leaves the handle unwatched in between, so readiness arriving in the gap
  is lost;
- forces the host to re-derive the token and re-insert into its own map.

Every non-trivial socket host hits this on its first partial write, so it
belongs in the concept rather than in each host.

**On the registration, not the reactor.** The registration already owns the
handle's place in the reactor (its slot, its token, its lifetime). Putting
`modify` on the reactor would mean naming the handle again, and would let a
host modify a registration it doesn't own.

**Per backend.** kqueue: delete the filters no longer wanted, then add the
new ones (delete first, so a failed add can't leave the old filter live).
epoll: one `EPOLL_CTL_MOD`, same `data.u64`. poll: the pollfd array is built
per `wait()`, so it's a field update. Windows
(`WaitForMultipleObjects`): there is no read/write interest, so it validates
the registration and succeeds, changing nothing — host code that adds write
interest on `EAGAIN` stays portable and simply keeps being woken.

**The trap it introduces, and the test for it.** An idle socket is always
writable, so a host that adds write interest and forgets to remove it spins
at 100% CPU. That's a symptom nobody notices in a unit test, so
`tests/platform/modify_test.cpp` fills a real socket buffer, checks
writability is reported after `modify`, and then checks the reactor goes
QUIET after modifying back — plus that pending readability survives a
modify (which a drop-and-re-watch can lose).

## D34. Signal handlers come off before shutdown

**Decision.** `run()` drops its signal source when the loop ends, *before*
`host.release()` and `kernel::finish()`. From then on every signal has the
disposition it had before jaal started, so a second Ctrl+C kills the process
the ordinary way.

**The bug.** Handlers used to stay installed for the whole of `run()`,
shutdown included. Shutdown is not instant: `finish()` waits up to
`options::shutdown_grace` (2 s by default) for workers, and a task that
ignores its stop token holds it for all of it. During that window the
handler was still catching SIGINT and writing it into a pipe that nothing
drained any more. Measured: 20 SIGINTs over a 10 s shutdown, every one
swallowed, with the process unkillable by ^C throughout.

That contradicted the promise at the top of `kernel/run.hpp` — "a program
that doesn't subscribe to interrupt/terminate/hangup stops with 128 + signo,
so it's never left un-killable because it forgot to ask". A program that DID
subscribe was left un-killable during its own exit, which is exactly when a
user reaches for ^C a second time.

**Why this is the right split.** While the loop runs, a signal is the
program's to interpret (D17) — that's what lets an editor ask "save before
quitting?" on ^C. Once the loop has ended, there is no program left to ask:
the decision to exit has been made, and the only meaning a further ^C can
have is "stop waiting". Handing it back to the OS is both simpler and what
every other program does.

**Test.** `tests/kernel/signal_shutdown_test.cpp` forks a program whose task
never stops, waits for `release()` to announce that shutdown has begun (so
the test isn't racing a window), sends a second SIGINT, and requires the
child to die *by the signal* (`WIFSIGNALED`, `WTERMSIG == SIGINT`) rather
than exit tidily. It fails deterministically against the old code.

**Still true afterwards.** An inherited `SIG_IGN` (nohup, a background job
in a non-interactive shell) stays ignored — `release()` restores the
*previous* disposition, not the default, so jaal never makes a program more
killable than it was when it started.

## D35. Shutdown order is a destructor, not a convention

**Decision.** `jaal::kernel::teardown` owns the order in which a running
program is given up — signal handlers off, `host.release()`, then
`kernel::finish()` — and it does it in its destructor. `kernel::finish()`
takes a `teardown_key` that only `teardown` can construct, so the last step
cannot be taken by hand, early, or alone.

**Why the previous fix wasn't enough.** D34 put those three steps in the
right order at the end of `run()`. That fixed the bug I had measured and left
the *class* of bug open, in two ways:

- **Any early exit skipped them.** A host callback that throws (`present`,
  `on_ready`) unwinds straight past the statements. Measured on the D34
  code: `release()` never ran, and the kernel then shut down for the full
  grace with the handlers still installed — the same unkillable process,
  reached by a different path.
- **Every other driver had to repeat it.** `docs/hosts.md` invites a host to
  own the loop and call `finish()` itself. Nothing said "signals first", and
  nothing stopped a driver from getting it wrong. `headless` was already a
  second copy of the sequence.

A comment can't prevent either. A destructor prevents both: C++ runs it on
every path out of the scope, and the key makes the ordered path the only one
that compiles.

**Cost.** One more type, and a driver must name it (`teardown guard{k, host,
std::move(sigs)}`). The signal source is taken by value, so the caller gives
up ownership; an lvalue won't bind, which is what stops a second owner from
keeping the handlers installed.

**`release()` may throw.** The guard catches it. The host is program code, so
it can fail, and if that skipped `finish()` a wedged worker would outlive the
process's last chance to stop it. A throwing `release()` is reported by its
own exception escaping `run()`, not by silently abandoning shutdown.

**Tests.** `tests/compile_fail/kernel.cpp` case 6 is `std::move(k).finish()`
(no key: doesn't compile) and case 7 forges a `teardown_key` (private ctor).
`tests/kernel/teardown_test.cpp` checks the runtime half: a host whose
callback throws still gets `release()`, in order, with the signals already
restored.

## D36. Routing is a tree; groups opt in by name

**Decision.** `Msg` may be a `std::variant` of `std::variant`s. jaal routes a
message down that tree to its leaf, and each leaf needs its own
`update(Model&, Leaf)`. A whole domain can instead be handled by one
`update(Model&, DomainMsg)`, but only if the domain says so:

```cpp
template <> inline constexpr bool jaal::handled_as_group<StreamMsg> = true;
```

**Why a tree at all.** Measured on xibe's real shape (232 message types).
A flat `Msg` with every leaf inline was what xibe had first, and their own
comment records the cost: `sizeof(Msg)` pinned by the heaviest leaf, an N×N
dispatch table, and **~19 s to rebuild after touching one leaf**. So they
hand-grouped the leaves into 20 domain variants with a reducer per TU. A
runtime that can't express that shape can't host the app. Reproduced with a
200-message program: one domain TU rebuilds in **1.19 s**, and the TU holding
the loop went from 6.9 s (flat) to **1.77 s** (tree), because dispatch became
a tree of small visits instead of one wide one.

**Why groups opt in by NAME, not by having a handler.** This is the part I
got wrong twice before measuring. A catch-all
`template <class M> update(Model&, M)` matches a *group* type as happily as a
leaf. If "has a handler for this group" were inferred, that catch-all would
claim every domain: the program's own leaf handlers would silently never run,
and every exhaustiveness check below the group would be switched off. The
code compiles, the dispatch is wrong, and the check that should have caught
it is the thing that got disabled. I hit exactly that while writing
`routing_test.cpp` — a Catchall program sent `Enter` and the generic handler
took it.

And C++ can't distinguish the two cases: `static_cast<Cmd(*)(Model&, G)>(&P::update)`
succeeds whether the overload is a template or not (verified). So inference
can't be made safe, and a name is better anyway: "this whole domain is
handled in one place" is a decision about an app's structure and deserves a
line that says so.

**The root is always descended.** `Msg` is the message *set*, not a message.
A handler for the whole `Msg` would be a program with no cases, and a generic
handler matches `Msg` too — so the root is folded over its alternatives
unconditionally, and the concept and the dispatcher agree by construction.

**One plan, read twice.** `plan_of<P, C>` answers "leaf, group, or descend?"
as a type. The `Program` concept walks it to check reachability; `prog::route`
walks it to dispatch. Neither reimplements the other, so "it compiled" and
"it dispatches there" cannot drift apart — the property that makes a 232-case
program safe to refactor.

**Diagnostics.** A missing leaf carries the path it was reached by:
`jaal: 'App' has no update for message 'CSubmit' (reached as
variant<variant<CEnter, CBack, CSubmit>> -> variant<CEnter, CBack, CSubmit>
-> CSubmit); add: static Cmd update(Model&, CSubmit)` — which is the domain
whose file you open. (`tests/compile_fail/kernel.cpp` case 8.)

## D37. Re-subscribe is linear, and the benchmark says so

**Decision.** Every per-subscription lookup on the reconcile path is O(1),
and `bench/bench.cpp` measures ns-per-subscription at 16 / 64 / 256 so a
regression shows up as a rising column rather than a slow app.

**What was wrong.** Three independent quadratic terms, all with the same
symptom: a UI whose model drives one subscription per visible row got slower
the more it showed. Measured 8 → 256 timers: 32x the work, **295x the time**
(79 → 728 ns per timer).

1. `running_sources::reconcile` scanned `want_` for each source to find
   duplicates, and `running_` for each source to decide keep-vs-start.
2. `next_ordinal` scanned a flat list of ordinal bases per source. Invisible
   in the old benchmark because its 8 timers all had *distinct* intervals and
   the list stayed short; with hundreds it dominated. Isolating it was the
   turn of the investigation: with one shared base the cost was flat at
   41 ns/sub, with N distinct bases it rose to 349 ns/sub.
3. `timer_heap::replace_payload` scanned the heap for an id, and `reconcile`
   calls it once per KEPT timer — so n timers meant n scans of n entries.
   `cancel` was worse: an O(n) erase plus a `make_heap` over everything.

**What fixed it.** Flat, open-addressed indexes beside the existing vectors
above a threshold (16), and an id→slot map in the timer heap so
`replace_payload` is O(1) and `cancel` is O(log n) (swap the hole with the
last entry, sift it). Below the threshold nothing changes: a linear scan of a
handful of contiguous keys beats any hash, and small subscription sets are
the common case.

**The mistake worth recording.** My first index used `std::unordered_map` and
`clear()` + `reserve()` each cycle. That turned 0.14 allocations per reconcile
into **196** — three per subscription, every cycle — because `clear()` frees
every node and `reserve()` re-allocates the buckets. It was *slower* than the
quadratic scan it replaced at small sizes. A node-based map is the wrong shape
for a table rebuilt every frame; the flat vector reuses its buffer and
allocates nothing in a steady state.

**Result.** Per-timer cost is flat and slightly *improves* with scale (86 →
71 ns), because the work per source is now cache-friendly rather than a
scan. At 256 timers: **186 us → 18 us, 10x.** `fold` is ~10 ns (was ~19 in
the docs, and 68 ns before in-place update, D31).

## D38. `subs_key`: subscribe() runs only when what it reads has changed

**Decision.** A program may declare `static auto subs_key(const Model&)` —
the fields `subscribe()` reads. After a model change the kernel compares it
with the last key and calls `subscribe()` only if it moved. Optional; a
program without it behaves exactly as before.

**Why.** A model changes far more often than its subscriptions. A keystroke
edits the composer text; it doesn't open a panel or start a stream. But
every model change re-ran `subscribe()`, rebuilding the Sub and diffing it
against the running set — and almost always finding nothing to do.
Measured, one timer, real clock:

| | ns/msg |
|---|---|
| `subscribe()` after every change | 78.8 |
| with `subs_key` | **28.2** |
| no `subscribe()` at all (the ceiling) | 23.7 |

2.8x, and within 4.5 ns of a program with no subscriptions. The profiling
that led here: `subscribe()` itself cost 0.0 ns (inlined away) and each part
of the diff was ~1 ns, so no micro-optimisation of the diff could have
closed a 55 ns gap. The only win was not doing the work.

**Why a key and not a hash.** A hash can collide, and a collision here keeps
a STALE subscription running — a timer that should have stopped, a router
for a closed panel — silently. Equality can't be wrong in that direction.
It's the same shape xibe's `subscribe()` already has: it reads about a
dozen fields of a 665-line model.

**The rule, and the part that bites.** `subs_key` must cover everything
`subscribe()` reads, *including anything a router captures*. Routers may
capture the model freely because they're rebuilt on every subscribe; skip
the rebuild and a captured copy goes stale. (D43 removed routers, so only
the first half of the rule remains, and debug builds check it.)

**How it stays honest.** Debug builds, on every call the key says is
unchanged, run `subscribe()` anyway and check the running sources would be
the same. A too-narrow key is reported as a subscribe fault naming the rule
("subs_key leaves out a field subscribe() reads"), the kernel re-subscribes
for real on the spot, and the key is distrusted for the rest of the run — so
the program stays correct while the developer fixes it. Release trusts the
key; that's the point of it. The check compares source KEYS, not payloads
(a payload holds a Msg, which needn't be equality-comparable), and can't see
inside a router's captures — which is why that half of the rule is stated in
words.

`tests/kernel/subs_key_test.cpp` covers the skip, a key change still
starting and stopping timers, the too-narrow key being caught, and a
program without `subs_key` being unaffected. It passes in debug and release.

## D39. A host effect may answer with a Msg

**Decision.** A host's `handle(effect)` may return the program's `Msg` (or
`std::optional<Msg>`) instead of `void`. The kernel folds the answer in the
same step, in the order the effects were returned, the same way it handles
`send`, `now` and `random`. A `void` handle() is unchanged. A handle()
that returns anything else is a compile error that names the rule.

**Why.** Moving xibe onto jaal turned up one effect that doesn't fit
"describe it and forget it": running a code block on the real tty. The
terminal is torn down, the child (sudo, an editor, a pager) gets the tty,
the user interacts with it, and the program needs to know how it exited.
maya spells that `Cmd::suspend(std::function<Msg()>)`, a callback the
runtime calls on the UI thread. Putting a callback in an effect gives up
what D2 and D23 rely on: an effect as data that a test host can record and
a replay can skip.

The other options were worse:

- A task can't do it: it runs off the loop, and the tty is the loop's.
- A source can't do it either: it's long-lived and keyed, and this is a
  single blocking call.
- `Cmd::now` already has a loop-thread callback, but it's for pure mappers.
  Running a child process inside one would hide an effect inside a map.

Answering keeps the effect a value (`RunChild{cmd}`) and the result a
message (`ChildExited{code}`), so the model sees the result the same way it
sees everything else. A replay folds `ChildExited` like any other message
and never runs the child again (D23). A headless host records `RunChild` and
doesn't answer, so a test sends `ChildExited` itself.

**Scope.** The answer is folded in this step, so a host effect can't
answer twice or answer later. Anything asynchronous is still a task or a
source. `tests/kernel/answer_test.cpp` pins the ordering
(`send`, answer, `send`) and shows that an unanswering and an answering
effect can live on one host. A mutation that drops the answer fails it.
`compile_fail.host_answer_not_msg` pins the diagnostic.

## D40. Drawing can be paced, and a paced frame is owed, not dropped

**Decision.** `run_options::min_present_interval` sets the shortest gap
between two `present()` calls. Zero (the default) keeps today's
behaviour: draw after every step that changed the model. When it's set, a
frame that comes too soon is *owed*: the loop treats the moment the gap is
up as a deadline, like a timer, wakes for it even if nothing else happens,
and `present()` then draws the model as it is at that moment. The first
frame and the frame after quit are never held back.

**Why.** A program's model can change far more often than anyone can see.
A terminal app streaming a build log gets a message per chunk of output,
each on its own wakeup, and drew a full frame for every one: hundreds of
frames a second, each a diff and a write the user never saw. A host can
throttle itself, but then it has to know when to come back, and the
"came back" part is the bug: a throttle that drops the frame instead of
deferring it leaves the screen one or two changes stale until some
unrelated event happens to draw again. That is maya's old "the last line
of output shows up when I press a key" report.

Pacing belongs in the loop because only the loop knows when it would
otherwise sleep. The owed frame is one more deadline next to the timers,
so it costs nothing when nothing is owed and can't be forgotten when
something is.

**Considered.**
- *Leave it to the host.* Every drawing host would reimplement it, and
  the version that drops frames is the easy one to write.
- *Pace by skipping steps.* Delays the program's handling of input to save
  drawing, which is backwards: update is cheap, drawing is not.
- *vsync / an external clock.* A host that has one (a compositor's page
  flip, a GPU swap) already paces itself with its own events and leaves
  this at zero.

(`tests/kernel/pacing_test.cpp`: unpaced draws every change; paced draws
few frames, never two inside the gap; and a burst followed by silence is
still drawn about one gap later, with no event to prompt it.)

## D41. A child reports to its parent through an effect, typed by the child

**Decision.** A child that has something to tell whoever embeds it lists
what in its type, `using Out = std::variant<Saved, Closed>;`, adds
`jaal::fx::report<Out>` to its Cmd, and returns `Cmd::report(Saved{...})`.
`child<>` and `children<>` take a fourth argument, the case of the parent's
Msg a report arrives as (`struct FromEditor { Editor::Out out; };`, or with
`int id;` for a list), and turn each report into a send of that message,
folded into the parent in the same step. The parent handles it with an
ordinary `update` overload.

**Why.** child<> and children<> routed messages down and nothing up. A
parent that needed to know "the editor saved" had to look inside the
child's model after each message and notice the change. That was the most
repeated workaround in component code and a real bug class: look too early
and you miss it, look on every message and you see it twice.

Why these shapes:

- *An effect, not a callback.* A report is data the child returns, like
  every other effect, so `given` records it, replay skips nothing, and the
  child is still tested alone.
- *Resolved at the embedding, not in the kernel.* Only child<> knows the
  parent's Msg, so that's where a report becomes one. `Cmd::resolve<D>`
  replaces every `report` with a `send` and takes `report` out of the row,
  so the result fits the parent's Cmd, which never mentioned it. The kernel
  didn't change.
- *Can't be dropped silently.* A child whose row has `report`, embedded
  without saying where reports go, is a compile error that names the fix.
  A report of something the child didn't list in `Out` is a compile error
  too.
- *Same step.* A report folds before the next message, like `Cmd::send`,
  so the parent sees the child as of the report.
- *One level at a time.* A parent that wants to tell ITS parent reports in
  turn. Nothing skips a level, so each boundary decides what goes up.

A program run at the root has no parent; reports it returns are dropped by
the kernel. That's the one place a report goes nowhere, and it's the
program's own choice to be embedded or not.

**Considered.**
- *Mark some Msg cases as outgoing.* Mixes the child's input and output in
  one type, and the parent can't tell from the types which is which.
- *Parent polls the child model (what people did).* The bug class above.
- *A report callback given to the child.* Capture of the parent in the
  child, which D2 and the task rules exist to prevent.

(`tests/core/report_test.cpp`: a report reaches the parent with the
child's state as of the report; a report next to another effect doesn't
lose either; children<> says which child; two levels deep works. A
mutation that resolves reports into nothing fails it.
`compile_fail.child_reports_need_from` and `compile_fail.report_not_in_out`
pin the two diagnostics.)


---

## D42. An optional hook is detected by NAME, and a drifted one is an error

**Decision.** Every optional hook — `init`, `subscribe`, `subs_key`,
`view`, `visual_hash`, `needs_warmup` on a program; `attach`, `on_ready`,
`on_signal`, `present`, `release`, `wait_hint`, `owes_frame` on a host — is
detected twice. Once for its SHAPE, which is what decides whether jaal
calls it, and once for its NAME, which is what decides whether the program
meant to have one. `check_hooks<P>()` and `check_hosts<H,P,K>()` run at
kernel construction and static_assert that `declares && !shape` is
impossible: a hook that exists but doesn't fit is a build error naming the
hook, not a silent absence.

The name probe is `JAAL_DECLARES_MEMBER` (`meta/declares.hpp`). It mixes
the type with a base declaring the same name and asks whether lookup is
ambiguous. Ambiguity means the type declared it too — and because ambiguity
doesn't care what the member looks like, the probe sees plain members,
member templates, overload sets, inherited members, and drifted ones
alike.

**Why.** Optional hooks are detected with a requires-test, so a hook jaal
can't call is indistinguishable from one that was never written. Both read
as "this program opted out", and jaal proceeds quietly with a default. That
is the worst failure shape available: the code is right there, it looks
called, and the symptom lands somewhere else entirely.

It shipped twice in the same month. xibe's `init` kept an older
`pair<Model,Cmd> init()` signature after the hook became `Cmd init(Model&)`;
the kernel value-initialised a blank Model and every setting and thread
`init()` had just loaded was discarded. maya's `terminal_host::attach` took
a `host_context` keyed on the host type, so a host deriving from it never
matched the probe, `attach` never ran, and the program took no keyboard
input. Neither was a typo a reviewer would catch — both were *stale*, correct
against the previous version of the contract.

The first attempt at this check probed the name with `requires { &P::f; }`,
and that spelling is wrong in the one direction that matters. You cannot
take the address of a member template (there's no single address) or of an
overload set (it's ambiguous), so both report "no such member". jaal's own
terminal host declares `present`, `present_frame` and `handle` as
templates. The check was therefore blind to `present` on every real
renderer: a host whose `present` drifted compiled clean and silently never
drew a frame, which is precisely the bug the check existed to prevent. The
poison-pill probe answers on the name alone and has no such hole.

**Considered.**
- *Make every hook required.* Kills the point of optional hooks — a program
  with no subscriptions shouldn't write an empty `subscribe`.
- *Reflection (P2996).* The direct way to ask "does this name exist", and
  the right answer once it's broadly available. Not in our compiler floor.
- *A concept per hook that programs opt into explicitly.* Opt-in checks are
  not applied by the code that forgets them; a drifted hook is exactly the
  case where nobody remembers to declare the opt-in.
- *Leave it to tests.* A missing hook is invisible at runtime until the
  behaviour it drives is exercised, and the symptom (a blank model, a dead
  keyboard) points nowhere near the signature.

(`compile_fail.hook_drifted_init` / `_subscribe` / `_subs_key` pin the
program side, `_present` the member-template shape the address-of probe
could not see, `_overloaded_view` the overload-set shape, and
`_inherited_warmup` a hook drifted in a base. `host_drifted_attach` and
`host_drifted_wait_hint` pin the host side.)

## D43. Input is on(model, event), not a subscription

**Decision.** A program turns host input into messages with overloads,
`static std::optional<Msg> on(const Model&, const E&)`, one per event kind,
signals included. The kernel calls the one for the event's type with the
model as it is at that moment. Routers, `Sub::on`, `Sub::on_signal` and
`router<>` are gone.

**Alternatives.** Keep routers (D12) and live with their two traps; give
routers the model as an extra parameter.

**Why.** Routers captured state when `subscribe()` ran, so they could go
stale. That is why D13 had to re-subscribe between events, and why
`subs_key` had to cover what routers captured, a rule no check could
enforce. Reading the live model removes both: there's nothing captured to
go stale, `^T m o` is right by construction, and `subs_key` only covers
what `subscribe()` reads, which debug builds do check. It's also the same
shape as `update` (overload per type), one concept less to learn, and
faster: an event costs ~14 ns end to end, against ~51 ns through a router
rebuilt by `subscribe()`. Hosts get simpler too: an event is a plain struct,
with no descriptor to write. A program whose `on` takes nothing the host
sends is a compile error, so mismatched event types still can't fail
silently. `child::on` / `children::on` forward input to a child, on its own
model.

**Cost.** Breaking: every program that used routers or `on_signal` moves
its filters into `on` overloads. The filters themselves move over
unchanged.

## D44. Tasks can be keyed: latest wins, and cancel

**Decision.** Every way to run work (`task`, `perform`, `attempt`) takes an
optional key. Starting a key that's running stops the old task and drops
everything it sends, even messages already queued. `Cmd::cancel(key)` does
the same without starting one. `perform<Ok>` / `attempt<Ok, Fail>` deliver
the body's return value (or its exception) as a message.

**Alternatives.** Point people at `Sub::stream` for anything cancellable
(what D21 said); a cancellation token in the model.

**Why.** A one-shot task's stop_token fired only at shutdown, so "stop this
when the user hits Esc" had no answer short of a stream, and search-as-you-
type needed a debounce token checked by hand. A keyed task reuses the
stream machinery (an origin the loop retires), so a replaced task's late
result is dropped on the loop thread whatever the timing; `explore` checks
it across seeds. Keys are per child, so two tabs' `"search"` don't collide.

## D45. Scope helpers follow the task rule: captureless, Sendable args

**Decision.** A `scope` helper is a captureless body plus arguments passed
after it, each `Sendable`. State shared with the owner goes in a
`co_owned<T>` with a `Sync` T. `nursery`, `handle` and `helper_group` are
not Sendable, so a helper can't be given one. A `handle` joins its helper
when destroyed; `spawn_n` runs helpers side by side.

**Alternatives.** Keep `[&]` helpers and join in `scope()` (the old rule);
join each handle on destruction and rely on capture order (tried first).

**Why.** ASan found a helper reading a dead stack frame: it borrowed a
local of the block, and `scope()` only joined after the block's frame was
gone. Joining in the handle's destructor fixed that case, but not a
pointer to a later local stored into a captured slot: no ordering rule can
follow an address once it's been copied. Taking captures away closes it,
and gives scope the same guarantees tasks already had: no borrow can
dangle, no shared write can race (Sync), and no helper can spawn or join,
so the runtime `scope_misuse` checks became compile errors.

**Cost.** Breaking: a helper that borrowed now takes its inputs as
arguments, and a shared counter or flag moves into a `co_owned` struct.

## D46. Waits are in nanoseconds

**Decision.** `Reactor::wait` takes a `wait_timeout`, built from any
duration and kept in nanoseconds. `timeout_from` is exact. Each backend
waits with the finest call its OS has and rounds UP to it: `epoll_pwait2`
or `ppoll` on Linux, a `kevent` timespec on macOS, a high-resolution
waitable timer on Windows. Where none exists (an old kernel, plain
`poll`), it falls back to whole milliseconds, rounded up.

**Why.** A frame pacer at 60 Hz needs 16.67 ms. Rounding to a whole
millisecond made every frame 17 ms: 2% slow, and always on a millisecond
edge, so a wallpaper drifts against the display's vblank and judders
(neowall had carried its own timerfd pacer to avoid exactly this).
Rounding was in the right direction (D16) at the wrong layer: the kernel
can't know the OS's granularity, the backend can.

**Why a type, not `optional<nanoseconds>`.** Converting
`milliseconds::max()` to nanoseconds multiplies by a million and wraps
negative, so "wait forever" became "don't wait". `wait_timeout`
saturates on construction: anything too large to say in nanoseconds
means indefinitely. Every caller that passed `milliseconds` still
compiles.

**The rule that stayed.** A deadline in the future never becomes a 0
timeout (`timeout_from` returns at least 1 ns), and no backend may wake
early. The conformance suite checks both: twenty 16.67 ms waits, none
short, and on Linux the best of them under 17 ms.

**Cost.** Breaking for anything that implements `Reactor` outside jaal
(none known). Windows uses one more of WaitForMultipleObjects' 64 slots,
so `max_watched` is 62. (Since: pipes share one event and don't count
against it; it is 61, for everything else.) `wait_hint()` may return any duration.

## D47. A tuple protocol is an interface, not a list of fields

**Decision.** `Sendable`, `Frozen` and `Sync` never walk a class through
its own tuple protocol (`std::tuple_size`, `get<I>()`). Such a class is
opaque and opts in like one with private members. The std tuple-likes
(`pair`, `tuple`, `array`, `complex`, `integer_sequence`,
`ranges::subrange`) get rules in the shape table instead. Walks that may
trust `get<I>()` keep doing so: `diff`, and `JoinFree`, which is opt-out.

**Alternatives.** Trust the protocol (what D7's walker did by accident).
Check that the declared arity matches the data members: no portable way to
count them without reflection. Bind a class derived from `T`, which has no
`tuple_size` and so exposes `T`'s real public members: keeps deep checks
for honest all-public tuple-likes, but GCC 16 only gets it right if the
derived class is instantiated first, a `final` class still can't be
checked, and no user needs it yet.

**Why.** A binding through the protocol yields what `get<I>()` returns,
chosen by the class's author. A class could hold a raw pointer, a `mutable`
cache or writable state, declare one harmless element, and pass all three
checks with no opt-in: worse than an opt-in, because nothing in the code
claims it is safe. The comment in `fields.hpp` already said tuple-likes
were excluded; the code didn't check.

**Cost.** An all-public struct that also publishes a tuple protocol now
needs an opt-in (none known in jaal, maya or xibe). `stdshape.hpp`
includes `<complex>` and `<ranges>`: about 13k more preprocessed lines
through `jaal.hpp`. Any tuple-like std type a future standard adds is
opaque until it gets a line in the shape table.
