include(JaalCompileFail)

# One helper so every test target gets the same flags and ctest entry.
function(jaal_test name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE jaal::jaal jaal_warnings)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# A static test's assertions run at COMPILE time, so "the test passed"
# means "the TU compiled". Running a leftover binary would report a pass
# for a build that just failed. So the ctest entry REBUILDS the target
# itself: if the current source doesn't compile, the test fails.
function(jaal_static_test name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE jaal::jaal jaal_warnings)
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                     --target ${name} --config $<CONFIG>)
    set_tests_properties(${name} PROPERTIES
        LABELS        "static"
        RESOURCE_LOCK jaal_build_tree)
endfunction()

# ── static tests: compiling IS passing ───────────────────────────────────
jaal_static_test(meta_list_test meta/list_test.cpp)
jaal_static_test(meta_declares_test meta/declares_test.cpp)
jaal_static_test(core_task_gate_test core/task_gate_test.cpp)
jaal_static_test(core_sendable_test core/sendable_test.cpp)
jaal_static_test(core_sync_test core/sync_test.cpp)

# Every layer umbrella (<jaal/core.hpp> and friends) must compile alone and
# export what it claims: a header added to a layer but not its umbrella fails
# here.
jaal_static_test(layering_umbrellas layering/umbrellas.cpp)

# Frozen/shared have static checks AND runtime behaviour (lifetime, many
# readers), so they're a normal test: build, then run.
jaal_test(core_frozen_test core/frozen_test.cpp)
jaal_test(core_loop_bound_test core/loop_bound_test.cpp)
# docs/reference.md's samples, compiled. A sample that doesn't build costs a
# reader more than no sample; this breaks in the same commit as the API.
jaal_test(docs_reference_examples docs/reference_examples.cpp)
# docs/manual.md's walkthrough app, compiled and run section by section.
jaal_test(docs_manual_examples docs/manual_examples.cpp)
jaal_test(core_cmd_test core/cmd_test.cpp)
jaal_test(core_loop_only_test core/loop_only_test.cpp)
jaal_test(core_flags_test core/flags_test.cpp)
jaal_test(core_sub_test core/sub_test.cpp)
jaal_test(core_routing_test core/routing_test.cpp)
jaal_test(core_child_test core/child_test.cpp)
jaal_test(core_rng_test core/rng_test.cpp)
jaal_test(core_children_test core/children_test.cpp)
jaal_test(core_report_test core/report_test.cpp)
jaal_test(core_debounce_test core/debounce_test.cpp)
jaal_test(core_flag_test core/flag_test.cpp)
jaal_test(kernel_parts_test kernel/kernel_parts_test.cpp)
jaal_test(kernel_test kernel/kernel_test.cpp)
jaal_test(kernel_scope_test kernel/scope_test.cpp)
# published<T> twice: the atomic<shared_ptr> path and the libc++ fallback.
jaal_test(kernel_cell_test kernel/cell_test.cpp)
jaal_test(kernel_published_test kernel/published_test.cpp)
jaal_test(kernel_published_mutex_test kernel/published_test.cpp)
target_compile_definitions(kernel_published_mutex_test PRIVATE JAAL_FORCE_PUBLISHED_MUTEX=1)
jaal_test(kernel_pool_isolated_wait_test kernel/pool_isolated_wait_test.cpp)
# delay_for: the cancellable wait every background job needs. Check 2 is the
# one that matters — a stop must CUT the wait short, not be noticed after it.
jaal_test(kernel_delay_test kernel/delay_test.cpp)
# stop_group: cancel + wait for work on threads jaal does not own. Check 2
# (admission closes with stop) and check 4 (an abandoned member leaves safely)
# are the two a hand-rolled registry gets wrong.
jaal_test(kernel_stop_group_test kernel/stop_group_test.cpp)
jaal_test(kernel_strays_test kernel/strays_test.cpp)
# worker_group: stop() is a barrier with no grace. Check 1 is the point.
jaal_test(kernel_worker_group_test kernel/worker_group_test.cpp)
jaal_test(kernel_lock_order_test kernel/lock_order_test.cpp)
# Keyed tasks (latest wins, cancel), perform and attempt.
jaal_test(kernel_keyed_task_test kernel/keyed_task_test.cpp)
# Input through on(const Model&, const Event&), composed too.
jaal_test(kernel_input_test kernel/input_test.cpp)
if(JAAL_PLATFORM_POSIX)
    # The audit's fixes: forged capabilities abort, shutdown is a barrier
    # every time, no blocking post under a lock, no wake after teardown.
    jaal_test(kernel_backstop_test kernel/backstop_test.cpp)
endif()
# snapshot<T>: the lock-free alternative for read-mostly values.
jaal_test(kernel_snapshot_test kernel/snapshot_test.cpp)
# A program that declares a Clock gets the step time as update's third
# argument. Pins: one `now` per step, sim advance moves it exactly, and a
# timed recording replays to the live model.
jaal_test(kernel_clocked_test kernel/clocked_test.cpp)
jaal_test(platform_conformance platform/conformance.cpp)
# Every process backend: posix_process here, windows_process under wine.
jaal_test(platform_process_conformance platform/process_conformance.cpp)
# The pty (forkpty / ConPTY) and the local socket (AF_UNIX everywhere), real.
jaal_test(platform_pty_socket_test platform/pty_socket_test.cpp)
if(JAAL_PLATFORM_POSIX)
    # The same suite with pidfd_open denied, so the fallback exit watcher
    # meets every check the pidfd path does. Without the fallback, a child's
    # exit was never observed there and every run waited out its deadline.
    if(JAAL_OS_LINUX)
        enable_language(C)
        add_library(jaal_no_pidfd_shim SHARED platform/no_pidfd_shim.c)
        target_link_libraries(jaal_no_pidfd_shim PRIVATE ${CMAKE_DL_LIBS})
        add_test(NAME platform_process_conformance_no_pidfd
                 COMMAND platform_process_conformance)
        # Under ASan the runtime must be first in the initial library list,
        # ahead of any LD_PRELOAD; ask the compiler where it lives.
        set(_no_pidfd_preload "$<TARGET_FILE:jaal_no_pidfd_shim>")
        if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=[^ ]*address")
            execute_process(
                COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libasan.so
                OUTPUT_VARIABLE _asan_rt OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
                execute_process(
                    COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libclang_rt.asan-x86_64.so
                    OUTPUT_VARIABLE _asan_rt OUTPUT_STRIP_TRAILING_WHITESPACE)
            endif()
            if(EXISTS "${_asan_rt}")
                set(_no_pidfd_preload "${_asan_rt}:${_no_pidfd_preload}")
            endif()
            if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
                # clang links ASan STATICALLY, and a static runtime can't sit
                # beside a preloaded shared one ("incompatible ASan runtimes").
                # The no-pidfd fallback is plain syscalls; it runs in every
                # non-ASan build. Here, skip it rather than report a false fail.
                set_tests_properties(platform_process_conformance_no_pidfd PROPERTIES DISABLED TRUE)
            endif()
        endif()
        set_tests_properties(platform_process_conformance_no_pidfd PROPERTIES
            ENVIRONMENT "LD_PRELOAD=${_no_pidfd_preload};JAAL_EXPECT_NO_PIDFD=1")
        add_dependencies(platform_process_conformance jaal_no_pidfd_shim)
    endif()
    # The cross-process critical section. Checks 9-13 FORK, because the only
    # statement a file lock makes is about the kernel arbitrating between
    # real processes — a sim that modelled that would assert its own map.
    jaal_test(platform_file_lock_conformance platform/file_lock_conformance.cpp)
endif()
# modify() against a real socket send buffer. POSIX: uses socketpair().
if(JAAL_PLATFORM_POSIX)
    jaal_test(platform_modify_test platform/modify_test.cpp)
    # A registration that outlives its fd can't silence a later watch.
    jaal_test(platform_fd_reuse_test platform/fd_reuse_test.cpp)
    jaal_test(platform_same_tty_test platform/same_tty_test.cpp)
    if(NOT JAAL_OS_APPLE)
        target_link_libraries(platform_same_tty_test PRIVATE util)
    endif()
    # owned_handle against real descriptors: closed exactly once, and
    # observably still open when it was moved, released or only borrowed.
    jaal_test(platform_handle_test platform/handle_test.cpp)
endif()
jaal_test(platform_signals_test platform/signals_test.cpp)
if(JAAL_PLATFORM_WINDOWS)
    # The wait reactor on pipes: idle costs no wakeups, interest is real.
    jaal_test(platform_windows_pipe_test platform/windows_pipe_test.cpp)
    # The wait reactor on the thread's window-message queue (GUI loops).
    jaal_test(platform_windows_message_test platform/windows_message_test.cpp)
    target_link_libraries(platform_windows_message_test PRIVATE user32)
endif()
jaal_test(kernel_run_test kernel/run_test.cpp)
jaal_test(kernel_pacing_test kernel/pacing_test.cpp)
jaal_test(kernel_mailbox_race_test kernel/mailbox_race_test.cpp)
jaal_test(kernel_fault_test kernel/fault_test.cpp)
jaal_test(kernel_mailbox_bound_test kernel/mailbox_bound_test.cpp)
jaal_test(kernel_features_test kernel/features_test.cpp)
jaal_test(kernel_answer_test kernel/answer_test.cpp)
jaal_test(kernel_sim_test kernel/sim_test.cpp)
jaal_test(kernel_timeline_test kernel/timeline_test.cpp)
jaal_test(kernel_given_test kernel/given_test.cpp)
jaal_test(kernel_resume_test kernel/resume_test.cpp)
jaal_test(kernel_stream_stop_test kernel/stream_stop_test.cpp)
jaal_test(kernel_teardown_test kernel/teardown_test.cpp)
jaal_test(kernel_time_cache_test kernel/time_cache_test.cpp)
jaal_test(kernel_subs_key_test kernel/subs_key_test.cpp)
jaal_test(kernel_idle_gate_test kernel/idle_gate_test.cpp)
# ^C during shutdown: needs fork() and a real signal, so POSIX only.
if(JAAL_PLATFORM_POSIX)
    jaal_test(kernel_signal_shutdown_test kernel/signal_shutdown_test.cpp)
endif()

# ── compile-fail tests ───────────────────────────────────────────────────
jaal_compile_fail(NAME meta_at_oob        SOURCE compile_fail/meta.cpp CASE 1)
jaal_compile_fail(NAME meta_concat_nonlist SOURCE compile_fail/meta.cpp CASE 2)
jaal_compile_fail(NAME meta_require_msg   SOURCE compile_fail/meta.cpp CASE 3
                  MATCH "jaal-test: duplicate effect in row")

# Sendable: each must fail AND name what's wrong. The regexes are the
# message jaal prints on C++26 compilers (computed static_assert text).
jaal_compile_fail(NAME sendable_hidden_view   SOURCE compile_fail/sendable.cpp CASE 1
                  MATCH "not Sendable: it contains '[^']*string_view[^']*', a view that borrows")
# Type names are spelled by the compiler (clang: 'const char *', gcc:
# 'const char*'), so the regexes allow for that.
jaal_compile_fail(NAME sendable_hidden_ptr    SOURCE compile_fail/sendable.cpp CASE 2
                  MATCH "not Sendable: it contains 'const char ?\\*', a pointer")
jaal_compile_fail(NAME sendable_shared_mut    SOURCE compile_fail/sendable.cpp CASE 3
                  MATCH "shared ownership of data another thread can change")
jaal_compile_fail(NAME sendable_opaque        SOURCE compile_fail/sendable.cpp CASE 4
                  MATCH "specialise jaal::sendable_opt_in")

# Frozen / shared<T>
jaal_compile_fail(NAME frozen_mutable     SOURCE compile_fail/frozen.cpp CASE 1
                  MATCH "is not Frozen: it has a `mutable` field of type 'int'")
jaal_compile_fail(NAME frozen_unique      SOURCE compile_fail/frozen.cpp CASE 2
                  MATCH "is not Frozen: it contains '[^']*unique_ptr[^']*', a pointer-like owner")
jaal_compile_fail(NAME frozen_view        SOURCE compile_fail/frozen.cpp CASE 3
                  MATCH "is not Sendable: it contains '[^']*string_view[^']*', a view")
# These three are ordinary type errors, not jaal diagnostics, but each is
# pinned to the reason anyway so a typo can't make them "pass".
jaal_compile_fail(NAME shared_no_write    SOURCE compile_fail/frozen.cpp CASE 4
                  MATCH "const std::(__cxx11::)?(basic_)?string")
jaal_compile_fail(NAME shared_no_null     SOURCE compile_fail/frozen.cpp CASE 5
                  MATCH "shared<Doc>::shared\\(\\)|no matching constructor")
jaal_compile_fail(NAME shared_no_rawptr   SOURCE compile_fail/frozen.cpp CASE 6
                  MATCH "const Doc ?\\*")

# Cmd / rows / tasks
jaal_compile_fail(NAME cmd_effect_not_in_row SOURCE compile_fail/cmd.cpp CASE 1
                  MATCH "jaal: this effect is not in the Cmd's row")
jaal_compile_fail(NAME cmd_no_narrowing      SOURCE compile_fail/cmd.cpp CASE 2
                  MATCH "jaal: can't convert to a Cmd with fewer effects")
jaal_compile_fail(NAME task_no_capture       SOURCE compile_fail/cmd.cpp CASE 3
                  MATCH "jaal: a task body must not capture anything")
jaal_compile_fail(NAME task_arg_sendable     SOURCE compile_fail/cmd.cpp CASE 4
                  MATCH "jaal: a task argument is not Sendable")
jaal_compile_fail(NAME task_map_captureless  SOURCE compile_fail/cmd.cpp CASE 5
                  MATCH "jaal: Cmd::map on a Cmd holding a task needs a captureless mapper")

# task_isolated is a SEPARATE factory from task. It must carry the same
# contract — "isolated" is about which thread runs it, not about how much
# is checked. These would pass silently if a refactor relaxed one and not
# the other.
jaal_compile_fail(NAME isolated_no_capture   SOURCE compile_fail/task_isolated.cpp CASE 1
                  MATCH "jaal: a task body must not capture anything")
jaal_compile_fail(NAME isolated_arg_sendable SOURCE compile_fail/task_isolated.cpp CASE 2
                  MATCH "jaal: a task argument is not Sendable")
jaal_compile_fail(NAME isolated_body_shape   SOURCE compile_fail/task_isolated.cpp CASE 3
                  MATCH "jaal: a task body must be callable as")
jaal_compile_fail(NAME sink_msg_sendable     SOURCE compile_fail/cmd.cpp CASE 6
                  MATCH "jaal: a Sink's Msg must be Postable")
jaal_compile_fail(NAME perform_no_capture    SOURCE compile_fail/cmd.cpp CASE 7
                  MATCH "jaal: a perform body must not capture anything")
jaal_compile_fail(NAME perform_arg_sendable  SOURCE compile_fail/cmd.cpp CASE 8
                  MATCH "jaal: a perform argument is not Sendable")
jaal_compile_fail(NAME perform_ok_wraps      SOURCE compile_fail/cmd.cpp CASE 9
                  MATCH "jaal: perform<Ok>: can't build the message Ok")
jaal_compile_fail(NAME perform_callable      SOURCE compile_fail/cmd.cpp CASE 10
                  MATCH "jaal: a perform body must be callable as")
jaal_compile_fail(NAME attempt_fail_case     SOURCE compile_fail/cmd.cpp CASE 11
                  MATCH "jaal: attempt<Ok, Fail>: Fail must be a case of Msg")

# Jobs on pool / worker_group follow the task rule: no captures, Sendable
# arguments, and shared state only as co_owned<T> of a Sync T.
jaal_compile_fail(NAME job_no_capture        SOURCE compile_fail/job.cpp CASE 1
                  MATCH "jaal: a job body must not capture anything")
jaal_compile_fail(NAME job_arg_sendable      SOURCE compile_fail/job.cpp CASE 2
                  MATCH "jaal: a job argument is not Sendable")
jaal_compile_fail(NAME job_group_no_capture  SOURCE compile_fail/job.cpp CASE 3
                  MATCH "jaal: a job body must not capture anything")
jaal_compile_fail(NAME job_submit_no_capture SOURCE compile_fail/job.cpp CASE 4
                  MATCH "jaal: a job body must not capture anything")
jaal_compile_fail(NAME co_owned_needs_sync   SOURCE compile_fail/job.cpp CASE 5
                  MATCH "is not Sync")
jaal_compile_fail(NAME job_body_shape        SOURCE compile_fail/job.cpp CASE 6
                  MATCH "jaal: a job body must be callable as")

# A Sink is a weak handle to the loop's mailbox, minted only by the kernel.
# Forging one would hand a worker a route into loop state that the loop
# never agreed to — so the private ctor and private member are the
# guarantee, and these are what say so.
jaal_compile_fail(NAME sink_ctor_private     SOURCE compile_fail/sink.cpp CASE 1
                  MATCH "private|is not accessible|no matching function")
jaal_compile_fail(NAME sink_box_private      SOURCE compile_fail/sink.cpp CASE 2
                  MATCH "private|is not accessible|no member named")
jaal_compile_fail(NAME sink_box_no_upgrade   SOURCE compile_fail/sink.cpp CASE 3
                  MATCH "private|is not accessible|no member named")
jaal_compile_fail(NAME sink_loop_only      SOURCE compile_fail/sink.cpp CASE 4
                  MATCH "is loop-only")

# owned_handle: the double-close and raw-int paths must not compile. These
# are ordinary type errors rather than jaal diagnostics, so each is pinned
# to the reason — otherwise a typo would make the case "pass".
jaal_compile_fail(NAME handle_no_copy       SOURCE compile_fail/handle.cpp CASE 1
                  MATCH "deleted (function|constructor)[^\n]*owned_handle")
jaal_compile_fail(NAME handle_no_copy_assign SOURCE compile_fail/handle.cpp CASE 2
                  MATCH "deleted[^\n]*operator ?'?=|use of deleted function")
jaal_compile_fail(NAME handle_no_implicit_move SOURCE compile_fail/handle.cpp CASE 3
                  MATCH "deleted (function|constructor)|no (known conversion|matching function)")
jaal_compile_fail(NAME handle_no_adopt_int  SOURCE compile_fail/handle.cpp CASE 4
                  MATCH "could not convert|no (known conversion|matching function)")
jaal_compile_fail(NAME handle_no_decay_int  SOURCE compile_fail/handle.cpp CASE 5
                  MATCH "cannot convert|no viable conversion")
jaal_compile_fail(NAME handle_borrow_no_close SOURCE compile_fail/handle.cpp CASE 6
                  MATCH "no member named")
jaal_compile_fail(NAME handle_borrow_no_release SOURCE compile_fail/handle.cpp CASE 7
                  MATCH "no member named")
jaal_compile_fail(NAME handle_borrow_not_owner SOURCE compile_fail/handle.cpp CASE 8
                  MATCH "could not convert|no (known conversion|matching function)")
jaal_compile_fail(NAME handle_owner_not_borrow SOURCE compile_fail/handle.cpp CASE 9
                  MATCH "could not convert|no (known conversion|matching function)")

# loop_bound / loop_token — state only the loop thread may touch.
# The guarantee is that a worker cannot name it: get() demands a token, the
# key's ctor is private so only the kernel and the checked on_loop() can mint
# one, and a token can't be copied or moved out.
jaal_compile_fail(NAME loop_bound_needs_token   SOURCE compile_fail/loop_bound.cpp CASE 1
                  MATCH "no matching (member )?function|too few arguments")
jaal_compile_fail(NAME loop_token_not_forgeable SOURCE compile_fail/loop_bound.cpp CASE 2
                  MATCH "converting to .*loop_key|no matching function|explicit")
# CASE 3 is the forge that USED to compile: loop_key's ctor was public, so
# `loop_token t{loop_key{}}` handed any worker proof. Private ctor now.
jaal_compile_fail(NAME loop_key_ctor_private    SOURCE compile_fail/loop_bound.cpp CASE 3
                  MATCH "is private within this context|private")
jaal_compile_fail(NAME loop_token_not_movable   SOURCE compile_fail/loop_bound.cpp CASE 4
                  MATCH "deleted (function|constructor)")
jaal_compile_fail(NAME loop_token_not_copyable  SOURCE compile_fail/loop_bound.cpp CASE 5
                  MATCH "deleted (function|constructor)")
# on_loop() lends access the same way guarded<T>::with does, so it refuses to
# let a reference into the protected data escape the callback.
jaal_compile_fail(NAME loop_bound_no_escape     SOURCE compile_fail/loop_bound.cpp CASE 6
                  MATCH "returns a reference or pointer into loop-bound state")
# A loop_bound is pinned to one thread, so it must not ride into a worker.
jaal_compile_fail(NAME loop_bound_not_sendable  SOURCE compile_fail/loop_bound.cpp CASE 7
                  MATCH "not Sendable|thread-bound")
# Only the kernel arms a thread as the loop (it holds the key).
jaal_compile_fail(NAME loop_identity_needs_key  SOURCE compile_fail/loop_bound.cpp CASE 8
                  MATCH "no matching function|arm_key")

# scope / guarded
jaal_compile_fail(NAME guarded_no_escape  SOURCE compile_fail/scope.cpp CASE 1
                  MATCH "jaal: guarded::with/read returns something that points into")
# gcc: "use of deleted function 'jaal::handle<T>::handle(jaal::handle<T>&&) [with T = int]'"
# clang: "call to deleted constructor of ... 'jaal::handle<int>'"
jaal_compile_fail(NAME scope_handle_pinned SOURCE compile_fail/scope.cpp CASE 2
                  MATCH "deleted (function|constructor)[^\n]*jaal::handle<")
jaal_compile_fail(NAME scope_nursery_private SOURCE compile_fail/scope.cpp CASE 3
                  MATCH "private")
jaal_compile_fail(NAME guarded_no_nested_capture SOURCE compile_fail/scope.cpp CASE 4
                  MATCH "jaal: guarded::with/read takes a CAPTURELESS body")
jaal_compile_fail(NAME guarded_no_nested_arg SOURCE compile_fail/scope.cpp CASE 5
                  MATCH "jaal: an argument to guarded::with/read is not Sendable")
jaal_compile_fail(NAME scope_helper_no_capture SOURCE compile_fail/scope.cpp CASE 6
                  MATCH "jaal: a scope helper must not capture anything")
jaal_compile_fail(NAME scope_helper_no_pointer_arg SOURCE compile_fail/scope.cpp CASE 7
                  MATCH "jaal: a scope helper argument is not Sendable")
jaal_compile_fail(NAME scope_helper_no_nursery SOURCE compile_fail/scope.cpp CASE 8
                  MATCH "jaal: a scope helper argument is not Sendable")
jaal_compile_fail(NAME scope_helper_no_view SOURCE compile_fail/scope.cpp CASE 9
                  MATCH "jaal: a scope helper argument is not Sendable")
jaal_compile_fail(NAME scope_loan_private SOURCE compile_fail/scope.cpp CASE 10
                  MATCH "private")

# cell: a leaf lock's body reaches nothing but its value and owned arguments
jaal_compile_fail(NAME cell_capturing_body SOURCE compile_fail/cell.cpp CASE 1 MATCH "CAPTURELESS")
jaal_compile_fail(NAME cell_lock_argument  SOURCE compile_fail/cell.cpp CASE 2 MATCH "not Sendable")
jaal_compile_fail(NAME cell_pointer_escape SOURCE compile_fail/cell.cpp CASE 3 MATCH "outlive the lock")
jaal_compile_fail(NAME cell_view_escape    SOURCE compile_fail/cell.cpp CASE 4 MATCH "outlive the lock")
jaal_compile_fail(NAME cell_borrowed_arg   SOURCE compile_fail/cell.cpp CASE 5 MATCH "not Sendable")

# capabilities: every lock-order shape and every smuggle fails to build
# (compile_fail/capability.cpp). The conversion failures name below<R>, the
# rule they broke; deleted operations name the capability.
jaal_compile_fail(NAME cap_order_inversion   SOURCE compile_fail/capability.cpp CASE 1
                  MATCH "below<[^\n]*test.outer|below<rank<10")
jaal_compile_fail(NAME cap_two_leaves        SOURCE compile_fail/capability.cpp CASE 2
                  MATCH "below<jaal::leaf>")
jaal_compile_fail(NAME cap_reentry           SOURCE compile_fail/capability.cpp CASE 3
                  MATCH "below<[^\n]*test.outer|below<rank<10")
jaal_compile_fail(NAME cap_wait_under_lock   SOURCE compile_fail/capability.cpp CASE 4
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_scope_under_lock  SOURCE compile_fail/capability.cpp CASE 5
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_shutdown_under_lock SOURCE compile_fail/capability.cpp CASE 6
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_below_violated    SOURCE compile_fail/capability.cpp CASE 7
                  MATCH "below<[^\n]*test.outer|below<rank<10")
jaal_compile_fail(NAME cap_missing           SOURCE compile_fail/capability.cpp CASE 8
                  MATCH "no matching (member )?function")
jaal_compile_fail(NAME cap_forged            SOURCE compile_fail/capability.cpp CASE 9
                  MATCH "private|protected")
jaal_compile_fail(NAME cap_copied            SOURCE compile_fail/capability.cpp CASE 10
                  MATCH "deleted")
jaal_compile_fail(NAME cap_addressed         SOURCE compile_fail/capability.cpp CASE 11
                  MATCH "deleted")
jaal_compile_fail(NAME cap_sent_to_job       SOURCE compile_fail/capability.cpp CASE 12
                  MATCH "not Sendable")
jaal_compile_fail(NAME cap_captured          SOURCE compile_fail/capability.cpp CASE 13
                  MATCH "CAPTURELESS body")
jaal_compile_fail(NAME cap_joiner_in_lock    SOURCE compile_fail/capability.cpp CASE 14
                  MATCH "can't own a pool, worker_group")
jaal_compile_fail(NAME cap_bad_rank          SOURCE compile_fail/capability.cpp CASE 15
                  MATCH "jaal::rank: values are 1..65534")
jaal_compile_fail(NAME cap_delay_under_lock  SOURCE compile_fail/capability.cpp CASE 16
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_stop_group_under_lock SOURCE compile_fail/capability.cpp CASE 17
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_stop_group_wait_under_lock SOURCE compile_fail/capability.cpp CASE 18
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
# The std waits behind jaal's types (kernel/waits_for.hpp, pool's job_result).
jaal_compile_fail(NAME cap_job_result_under_lock SOURCE compile_fail/capability.cpp CASE 19
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_job_result_raw_get    SOURCE compile_fail/capability.cpp CASE 20
                  MATCH "no matching (member )?function|too few arguments")
jaal_compile_fail(NAME cap_atomic_wait_under_lock SOURCE compile_fail/capability.cpp CASE 21
                  MATCH "held<jaal::detail::cap::nothing>|unlocked")
jaal_compile_fail(NAME cap_foreign_out_of_order  SOURCE compile_fail/capability.cpp CASE 22
                  MATCH "below<[^\n]*test.outer|below<rank<10")
# published<T> checks what it hands out: Sync for T, Frozen for const T.
jaal_compile_fail(NAME published_needs_sync      SOURCE compile_fail/capability.cpp CASE 23
                  MATCH "T must be Sync")
jaal_compile_fail(NAME published_const_needs_frozen SOURCE compile_fail/capability.cpp CASE 24
                  MATCH "T must be Frozen")

# kernel / hosts
jaal_compile_fail(NAME on_event_not_sent SOURCE compile_fail/kernel.cpp CASE 1
                  MATCH "jaal: P::on is declared, but no overload takes an event this host sends")
jaal_compile_fail(NAME event_kind_unhandled SOURCE compile_fail/kernel.cpp CASE 20
                  MATCH "jaal: P::Event lists a kind of input with no on\\(\\) for it")
jaal_compile_fail(NAME timeline_needs_frozen_model SOURCE compile_fail/kernel.cpp CASE 2
                  MATCH "is not Frozen: it contains '[^']*shared_ptr[^']*', a pointer-like owner")
jaal_compile_fail(NAME child_wrap_not_in_parent SOURCE compile_fail/kernel.cpp CASE 3
                  MATCH "Wrap must be a case of Parent::Msg")
# the program shape: a missing case is named, with the line to add
jaal_compile_fail(NAME program_missing_case SOURCE compile_fail/kernel.cpp CASE 4
                  MATCH "has no update for message '[^']*Reset'; add: static Cmd update\\(Model&, [^)]*Reset\\)")
jaal_compile_fail(NAME program_effect_not_declared SOURCE compile_fail/kernel.cpp CASE 5
                  MATCH "jaal: this effect is not in the Cmd's row")
# shutdown order: the kernel can only be finished BY teardown, in order
jaal_compile_fail(NAME kernel_no_bare_finish SOURCE compile_fail/kernel.cpp CASE 6
                  MATCH "(too few arguments|no matching (member )?function|candidate function not viable)")
# nested Msg: the error names the leaf AND the path to it
jaal_compile_fail(NAME program_missing_leaf_in_group SOURCE compile_fail/kernel.cpp CASE 8
                  MATCH "has no update for message '[^']*CSubmit' \\(reached as .*CEnter.*-> .*CSubmit\\)")
jaal_compile_fail(NAME teardown_key_not_forgeable SOURCE compile_fail/kernel.cpp CASE 7
                  MATCH "(private|calling a private constructor|is private)")
# a host effect that answers must answer with the program's Msg
jaal_compile_fail(NAME host_answer_not_msg SOURCE compile_fail/kernel.cpp CASE 9
                  MATCH "jaal: a host handle\\(\\) that returns something must return the program's Msg")
# a child's reports (D41): they can't be lost by forgetting to wire them,
# and a child reports only what its Out lists
jaal_compile_fail(NAME child_reports_need_from SOURCE compile_fail/kernel.cpp CASE 10
                  MATCH "jaal::child: this child can report")
jaal_compile_fail(NAME report_not_in_out SOURCE compile_fail/kernel.cpp CASE 11
                  MATCH "jaal: this report isn't one of the child's Out cases")

# optional-hook near-miss (init/subscribe/subs_key with drifted signature).
# Without check_hooks<P>() these would silently pass and the kernel would
# use the default (blank Model, no subs) — the XibeApp::init bug. The
# static_assert names the hook by name so the message is actionable.
jaal_compile_fail(NAME hook_drifted_init     SOURCE compile_fail/kernel.cpp CASE 12
                  MATCH "P::init is declared but its signature doesn't match")
jaal_compile_fail(NAME hook_drifted_subscribe SOURCE compile_fail/kernel.cpp CASE 13
                  MATCH "P::subscribe is declared but its signature doesn't")
jaal_compile_fail(NAME hook_drifted_subs_key SOURCE compile_fail/kernel.cpp CASE 14
                  MATCH "P::subs_key is declared but doesn't satisfy HasSubsKey")

# host optional hooks: the exact scar that hit maya's terminal_host::attach
# (took host_context<base>& instead of the derived context, silently
# skipped by jaal::run, xibe took no keys). Same near-miss trick as
# check_hooks, applied to the host side.
jaal_compile_fail(NAME host_drifted_attach   SOURCE compile_fail/kernel.cpp CASE 15
                  MATCH "H::attach is declared but its signature doesn't accept")
jaal_compile_fail(NAME host_drifted_wait_hint SOURCE compile_fail/kernel.cpp CASE 16
                  MATCH "H::wait_hint is declared but its signature doesn't match")

# The shapes an address-of probe CANNOT see: a member template and an
# overload set. `requires { &H::present; }` is false for both, so the three
# cases above passed while these silently did not — and present() is a
# template on every real renderer, so the host-side check was blind to its
# most important hook. meta/declares.hpp probes the NAME (poison-pill
# ambiguity), which is shape-blind by construction. Case 19 pins the
# inherited-hook path, the general form of the maya/xibe scar.
jaal_compile_fail(NAME hook_drifted_present  SOURCE compile_fail/kernel.cpp CASE 17
                  MATCH "H::present is declared but its signature doesn't match")
jaal_compile_fail(NAME hook_overloaded_view  SOURCE compile_fail/kernel.cpp CASE 18
                  MATCH "P::view is declared but its signature doesn't match")
jaal_compile_fail(NAME hook_inherited_warmup SOURCE compile_fail/kernel.cpp CASE 19
                  MATCH "P::needs_warmup is declared but its signature doesn't")

# ── layering: a header may only include its own layer or layers below ───
add_test(NAME layering
         COMMAND ${CMAKE_COMMAND}
                 -DROOT=${PROJECT_SOURCE_DIR}/include/jaal
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/layering/check.cmake)
set_tests_properties(layering PROPERTIES LABELS "static")

# ── bottom layer: jaal names nothing above it (maya, xibe) ─────────────────
add_test(NAME layering_upward
         COMMAND ${CMAKE_COMMAND}
                 -DROOT=${PROJECT_SOURCE_DIR}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/layering.cmake)
set_tests_properties(layering_upward PROPERTIES LABELS "static")

# ── banlist: raw threads/locks/atomics only where jaal implements them ───
add_test(NAME banlist
         COMMAND ${CMAKE_COMMAND}
                 -DROOT=${PROJECT_SOURCE_DIR}/include/jaal
                 -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/lint/allowlist.txt
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/banlist.cmake)
set_tests_properties(banlist PROPERTIES LABELS "static")

# Same rule for the compiled backends in src/, against their own allowlist.
add_test(NAME banlist_src
         COMMAND ${CMAKE_COMMAND}
                 -DROOT=${PROJECT_SOURCE_DIR}/src
                 -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/lint/allowlist_src.txt
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/banlist.cmake)
set_tests_properties(banlist_src PROPERTIES LABELS "static")

# ── one_os: the OS is read in one file (platform/target.hpp) ───────────────────────
add_test(NAME one_os
         COMMAND ${CMAKE_COMMAND}
                 "-DROOTS=${PROJECT_SOURCE_DIR}/include;${PROJECT_SOURCE_DIR}/src;${PROJECT_SOURCE_DIR}/tests"
                 -DSOURCE=${PROJECT_SOURCE_DIR}/include/jaal/meta/target.hpp
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/one_os.cmake)
# ...and the build asks it of the headers: no if(WIN32 / APPLE / UNIX) in a
# CMakeLists (jaal_target_is, cmake/JaalTarget.cmake).
add_test(NAME one_os_cmake
         COMMAND ${CMAKE_COMMAND}
                 "-DFILES=${PROJECT_SOURCE_DIR}/CMakeLists.txt;${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/one_os_cmake.cmake)
set_tests_properties(one_os one_os_cmake PROPERTIES LABELS "static")

# ── allowlist rot: a grant that no longer earns its keep ──────────────────
#
# prune_allowlist.cmake lived here but was never REGISTERED, so nothing ran
# it — and three grants had already gone stale unnoticed (kernel.hpp's
# sink_access, mailbox.hpp's and waits.hpp's thread). That is the exact rot
# the script exists to catch, sitting in the tree that owns the script.
#
# The banlist only ever LOOKS UP the allowlist, so a stale grant is silently
# ignored rather than reported: the next person to add a std::mutex to one of
# those files inherits a pass nobody granted them. Both halves have to run.
add_test(NAME allowlist_tight
         COMMAND ${CMAKE_COMMAND}
                 -DROOT=${PROJECT_SOURCE_DIR}/include/jaal
                 -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/lint/allowlist.txt
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/prune_allowlist.cmake)
set_tests_properties(allowlist_tight PROPERTIES LABELS "static")

add_test(NAME allowlist_tight_src
         COMMAND ${CMAKE_COMMAND}
                 -DROOT=${PROJECT_SOURCE_DIR}/src
                 -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/lint/allowlist_src.txt
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/lint/prune_allowlist.cmake)
set_tests_properties(allowlist_tight_src PROPERTIES LABELS "static")

# ── macOS compile check ──────────────────────────────────────────────────
# There's no Mac here, so the darwin backends can't RUN in this suite. zig
# ships macOS libc headers, so they can at least COMPILE for arm64 macOS on
# every build. That catches missing includes and wrong kqueue calls; it
# proves nothing about behaviour.
if(NOT JAAL_OS_APPLE)
    find_program(JAAL_ZIG zig)
    if(JAAL_ZIG)
        foreach(src darwin/kqueue_reactor posix/poll_reactor posix/signals)
            string(REPLACE "/" "_" tname "${src}")
            add_test(NAME macos_compile.${tname}
                     COMMAND ${JAAL_ZIG} c++ -target aarch64-macos -std=c++2c
                             -I${PROJECT_SOURCE_DIR}/include -Wall -Wextra
                             -c ${PROJECT_SOURCE_DIR}/src/platform/${src}.cpp
                             -o ${CMAKE_CURRENT_BINARY_DIR}/macos_${tname}.o)
            set_tests_properties(macos_compile.${tname} PROPERTIES LABELS "cross")
        endforeach()
    endif()
endif()
