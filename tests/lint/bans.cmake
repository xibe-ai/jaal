# bans.cmake — name → regex for the raw primitives code above jaal must not
# use. The ONE list: banlist.cmake finds the uses, prune_allowlist.cmake finds
# the grants nobody uses any more. Names are what an allowlist refers to.

# ban_thread catches jthread/thread references EXCEPT `std::thread::id` /
# `std::thread::hardware_concurrency()` (using the class as a namespace).
# Everything else — declarations, constructors, container element types,
# emplace_back<std::jthread> — is a thread the file is managing.
set(ban_thread      "std::j?thread([^_:]|$)")
# The OS's own ways to run code on another thread: no lane, no Sink, no
# lock order -- the same escape as std::thread, spelled in C.
set(ban_os_thread   "(^|[^A-Za-z0-9_])(CreateThread|CreateRemoteThread|_beginthreadex?|pthread_create|QueueUserWorkItem|CreateThreadpool(Work|Timer|Wait|Io)|SubmitThreadpoolWork|TrySubmitThreadpoolCallback|RegisterWaitForSingleObject|CreateTimerQueueTimer|dispatch_(async|after|group_async|barrier_async|apply)[_f]*)[ \t]*[(]")
set(ban_detach      "\\.detach\\(\\)")
set(ban_async       "std::async[^_]")
# pthread locks are the same thing spelled in C.
set(ban_mutex       "std::(shared_|recursive_|timed_|shared_timed_|recursive_timed_)?mutex[^_]|(^|[^A-Za-z0-9_])pthread_(mutex|rwlock|spin)_[a-z]+[ \t]*[(]")
# std::atomic<T>, the typedefs that are one (atomic_bool, atomic_uint64_t, ...),
# atomic_ref, atomic_flag and the fences: the same tool under other names.
set(ban_atomic      "std::atomic(_ref|_flag|_thread_fence|_signal_fence|_bool|_u?(char|short|int|long|llong)|_s?char|_char(8|16|32)_t|_wchar_t|_u?int(_least|_fast)?(8|16|32|64)_t|_u?int(ptr|max)_t|_size_t|_ptrdiff_t|_(un)?signed_lock_free)?([^_A-Za-z0-9]|$)")
set(ban_thread_local "thread_local")
set(ban_const_cast  "const_cast")
set(ban_sink_access "sink_access")
set(ban_loop_key    "loop_key")
# `[(]`, not `\\(`: MSYS grep's argv parsing eats the backslash.
set(ban_cap_mint    "cap_access::|thread_root[(]")
set(ban_call_once   "std::call_once")
# A future's get()/wait() blocks; holding one is how a file reaches them.
# A promise or packaged_task is the other end of the same wait.
set(ban_future      "std::(shared_)?future<|std::(promise|packaged_task)<")
# atomic::wait(old, order) or atomic<bool>::wait(true|false). A reactor's
# wait(timeout) has neither shape. Same rule hidden_locks.py used.
set(ban_atomic_wait "(\\.|->)wait[(]([^,()]+, *std::memory_order[_a-z:]*|true|false)[)]")
set(ban_loop_arm    "arm_key_access|loop_identity::for_tests|arm_loop_for_tests")
# The other ways to block or to share: a condition variable / semaphore /
# latch / barrier is a wait jaal cannot see (no lock order, no wait graph);
# volatile is not synchronisation in C++ and only ever hides a race.
set(ban_condvar     "std::condition_variable(_any)?[^_]")
set(ban_semaphore   "std::(counting_|binary_)semaphore")
set(ban_latch       "std::(latch|barrier)[^_]")
set(ban_volatile    "(^|[^A-Za-z0-9_])volatile[ \t]")
# A bare sleep: nothing can cut it short and nothing sees it taken under a
# lock. delay_for (stoppable) or pause_for (checked). poll() on no handles is
# a sleep too.
set(ban_sleep       "sleep_for[ \t]*[(]|sleep_until[ \t]*[(]|(^|[^A-Za-z0-9_])(usleep|nanosleep|Sleep|SleepEx)[ \t]*[(]|poll[(](nullptr|NULL),")
# Mutable statics ("a task shares data through a global or static",
# docs/concurrency.md §6) are NOT banned by pattern: their shapes are too many
# for a line regex to be exact. ThreadSanitizer finds the ones threads
# actually share (the `tsan` preset / CI job); a reviewed list lives in
# docs/concurrency.md §7.
set(ban_names thread os_thread detach async mutex atomic thread_local const_cast sink_access loop_key cap_mint
              call_once future atomic_wait loop_arm condvar semaphore latch volatile sleep)
