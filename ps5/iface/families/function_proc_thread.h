#ifndef PS5_IFACE_FUNCTION_PROC_THREAD_H
#define PS5_IFACE_FUNCTION_PROC_THREAD_H

#include "../runtime/callback_wait.h"

struct malloc_type;
typedef void (*ps5_lifecycle_body_fn)(void *argument, void *worker_thread);
struct ps5_lifecycle_observations {
    uintptr_t published_thread, observed_thread, observed_process;
    unsigned entered, thread_dtor, process_dtor, terminal_returned;
};
struct ps5_proc_callback_case {
    struct ps5_iface_callback_completion entered, thread_reaped, process_reaped;
    uintptr_t text_base, terminal_address;
    uintptr_t thread, process;
    ps5_lifecycle_body_fn body;
    unsigned char body_argument[128];
    unsigned terminal_process, returned;
};

static uintptr_t ps5_lifecycle_curthread(void)
{
    uintptr_t value;
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(value) :
        "r"(PS5_BINDING_KABI_OFFSET_PCPU_PC_CURTHREAD_FIELD_OFFSET));
    return value;
}

static void ps5_lifecycle_worker(void *arg)
{
    struct ps5_proc_callback_case *state = arg;
    uintptr_t thread = ps5_lifecycle_curthread();
    uintptr_t process = *(uintptr_t *)(thread +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    __atomic_store_n(&state->thread, thread, __ATOMIC_RELEASE);
    __atomic_store_n(&state->process, process, __ATOMIC_RELEASE);
    if (state->body)
        state->body(state->body_argument, (void *)thread);
    ps5_iface_callback_mark(&state->entered);
    if (state->terminal_process)
        ((void (*)(int))state->terminal_address)(0);
    else
        ((void (*)(void))state->terminal_address)();
    __atomic_store_n(&state->returned, 1u, __ATOMIC_RELEASE);
    ((void (*)(void))(state->text_base +
        PS5_BINDING_HELPERS_KTHREAD_EXIT_TEXT_OFFSET))();
}

static void ps5_lifecycle_thread_dtor(void *arg, void *thread)
{
    struct ps5_proc_callback_case *state = arg;
    if ((uintptr_t)thread == __atomic_load_n(&state->thread, __ATOMIC_ACQUIRE))
        ps5_iface_callback_mark(&state->thread_reaped);
}

static void ps5_lifecycle_process_dtor(void *arg, void *process)
{
    struct ps5_proc_callback_case *state = arg;
    if ((uintptr_t)process == __atomic_load_n(&state->process, __ATOMIC_ACQUIRE))
        ps5_iface_callback_mark(&state->process_reaped);
}

/* Target eventhandler_register has SIX parameters, including RCX metadata.
 * eventhandler_find_list returns a locked list and deregister drains its
 * active callbacks AND unlocks it. Never find a list without a live tag. */
static void *ps5_lifecycle_register(const uint64_t uap[6],
    const char *name, void (*callback)(void *, void *), void *state)
{
    return ((void *(*)(void *, const char *, void *, const void *, void *, int))
        (uintptr_t)(uap[1] + PS5_BINDING_HELPERS_EVENTHANDLER_REGISTER_TEXT_OFFSET))
        (NULL, name, (void *)callback, name, state, 10000);
}

static int ps5_lifecycle_deregister(const uint64_t uap[6],
                                   const char *name, void *tag)
{
    void *list = ((void *(*)(const char *))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_EVENTHANDLER_FIND_LIST_TEXT_OFFSET))(name);
    if (!list)
        return 0;
    ((void (*)(void *, void *))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_EVENTHANDLER_DEREGISTER_TEXT_OFFSET))
        (list, tag);
    return 1;
}

static void ps5_lifecycle_start(const uint64_t uap[6], void *thread,
                                uintptr_t sched_target)
{
    volatile uintptr_t *lock;
    ((void (*)(void *, int, const char *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_THREAD_LOCK_FLAGS_TEXT_OFFSET))
        (thread, 0, NULL, 0);
    ((void (*)(void *, int))(uintptr_t)
        (uap[1] + sched_target))(thread, 0);
    lock = (volatile uintptr_t *)(*(uintptr_t *)((uintptr_t)thread +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_LOCK_FIELD_OFFSET) +
        PS5_BINDING_KABI_OFFSET_MTX_MTX_LOCK_FIELD_OFFSET);
    ((void (*)(volatile uintptr_t *, int, const char *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_MTX_UNLOCK_SPIN_FLAGS_TEXT_OFFSET))
        (lock, 0, NULL, 0);
}

static uint64_t ps5_lifecycle_run(const uint64_t uap[6], void *td,
    uintptr_t target, unsigned mode, ps5_lifecycle_body_fn body,
    const void *argument, size_t argument_size,
    struct ps5_lifecycle_observations *observations)
{
    struct iface_checks checks = {0, 0};
    struct ps5_proc_callback_case *state;
    const char *thread_name, *process_name;
    void *thread_tag = NULL, *process_tag = NULL;
    void *new_thread = NULL, *new_process = NULL;
    int error = -1;
    if (argument_size > 128 || (argument_size && !argument))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    if (!iface_check(&checks, kernel_object((uintptr_t)td) &&
        (uintptr_t)td == ps5_lifecycle_curthread() &&
        uap[3] && (uap[3] & 0xfff) == 0 &&
        uap[1] && (uap[1] & 0xfff) == 0 &&
        uap[1] <= UINTPTR_MAX - target &&
        uap[3] <= UINTPTR_MAX - PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET,
        "callback case needs a live user-origin thread and relocated kernel bases"))
        return result_from_checks(checks);
    state = ((void *(*)(size_t, struct malloc_type *, int))(uintptr_t)
        (uap[1] + PS5_BINDING_HELPERS_MALLOC_TEXT_OFFSET))
        (sizeof(*state), (struct malloc_type *)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_M_TEMP_DATA_OFFSET), ps5_iface_value(PS5_FW_PS5_CONST_MALLOC_NOWAIT_ZERO));
    if (!iface_check(&checks, kernel_object((uintptr_t)state),
                     "persistent callback state allocation failed"))
        return result_from_checks(checks);
    __builtin_memset(state, 0, sizeof(*state));
    state->body = body;
    if (argument_size)
        __builtin_memcpy(state->body_argument, argument, argument_size);
    state->text_base = uap[1];
    state->terminal_process = mode >= 2 && mode <= 4;
    state->terminal_address = uap[1] + (mode == 4 || mode == 5 ? target :
        state->terminal_process ? PS5_BINDING_HELPERS_KPROC_EXIT_TEXT_OFFSET :
        PS5_BINDING_HELPERS_KTHREAD_EXIT_TEXT_OFFSET);
    thread_name = (const char *)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_THREAD_DTOR_NAME_DATA_OFFSET);
    process_name = (const char *)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_PROCESS_DTOR_NAME_DATA_OFFSET);
    thread_tag = ps5_lifecycle_register(uap, thread_name,
        ps5_lifecycle_thread_dtor, state);
    if (thread_tag && state->terminal_process)
        process_tag = ps5_lifecycle_register(uap, process_name,
            ps5_lifecycle_process_dtor, state);
    if (!thread_tag || (state->terminal_process && !process_tag))
        goto registration_failure;
    if (mode == 1 || mode == 5 || mode == 6 || mode == 7) {
        error = ((int (*)(void (*)(void *), void *, void *, void **,
                          int, int, const char *, ...))(uintptr_t)
            (uap[1] + PS5_BINDING_HELPERS_KTHREAD_ADD_TEXT_OFFSET))
            (ps5_lifecycle_worker, state, NULL, &new_thread, ps5_iface_value(PS5_FW_PS5_CONST_THREAD_CREATE_BOUND), 1,
             "iface-owned");
    } else if (mode == 3) {
        error = ((int (*)(void (*)(void *), void *, void **, void **,
                          int, int, const char *, const char *, ...))(uintptr_t)
            (uap[1] + target))
            (ps5_lifecycle_worker, state, &new_process, &new_thread,
             ps5_iface_value(PS5_FW_PS5_CONST_THREAD_CREATE_BOUND), 1, "iface-owned", "%s", "iface-worker");
    } else {
        error = ((int (*)(void (*)(void *), void *, void **,
                          int, int, const char *, ...))(uintptr_t)
            (uap[1] + (mode == 2 ? target :
                PS5_BINDING_HELPERS_KPROC_CREATE_TEXT_OFFSET)))
            (ps5_lifecycle_worker, state, &new_process, ps5_iface_value(PS5_FW_PS5_CONST_THREAD_CREATE_BOUND), 1,
             "%s", "iface-owned");
        if (!error && new_process)
            new_thread = *(void **)((uintptr_t)new_process +
                PS5_BINDING_KABI_OFFSET_PROC_P_THREADS_FIELD_OFFSET);
    }
    if (error || !kernel_object((uintptr_t)new_thread) ||
        (state->terminal_process && !kernel_object((uintptr_t)new_process))) {
        /* A successful constructor with missing identities cannot safely
         * relinquish a possibly queued worker: pin all callback state. */
        if (!error || new_thread || new_process)
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
        iface_check(&checks, 0, "native stopped worker constructor failed");
        goto cleanup;
    }
    if (!iface_check(&checks, *(uintptr_t *)((uintptr_t)new_thread +
        PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET) ==
        (state->terminal_process ? (uintptr_t)new_process :
         (uintptr_t)(uap[3] + PS5_BINDING_SYMBOL_PROC0_DATA_OFFSET)),
        "native worker belongs to its independent proc0/kernel process"))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
    if (mode == 1)
        ((void (*)(void *, void (*)(void *), void *))(uintptr_t)
            (uap[1] + target))(new_thread, ps5_lifecycle_worker, state);
    else if (mode == 7) {
        uintptr_t child = (uintptr_t)new_thread;
        uintptr_t stack = *(uintptr_t *)(child +
            PS5_BINDING_KABI_OFFSET_THREAD_TD_KSTACK_FIELD_OFFSET);
        uintptr_t pcb = *(uintptr_t *)(child +
            PS5_BINDING_KABI_OFFSET_THREAD_TD_PCB_FIELD_OFFSET);
        uintptr_t frame = *(uintptr_t *)(child +
            PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET);
        uint32_t pages = *(uint32_t *)(child +
            PS5_BINDING_KABI_OFFSET_THREAD_TD_KSTACK_PAGES_FIELD_OFFSET);
        uintptr_t high;
        if (!stack || (stack & (PS5_BINDING_LOADER_PAGE_SIZE_VALUE - 1)) ||
            pages != 1 ||
            stack > UINTPTR_MAX - PS5_BINDING_LOADER_PAGE_SIZE_VALUE)
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
        high = stack + PS5_BINDING_LOADER_PAGE_SIZE_VALUE;
        if (pcb < stack || pcb > high - ps5_iface_value(PS5_FW_PS5_SIZE_T2_PCB_SIZE) ||
            frame < stack || frame > high - ps5_iface_value(PS5_FW_KABI_SIZE_TRAPFRAME) ||
            !kernel_object(*(uintptr_t *)((uintptr_t)td +
                PS5_BINDING_KABI_OFFSET_THREAD_TD_PCB_FIELD_OFFSET)) ||
            !kernel_object(*(uintptr_t *)((uintptr_t)td +
                PS5_BINDING_KABI_OFFSET_THREAD_TD_FRAME_FIELD_OFFSET)))
            return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 4, 1);
        /* RDI is the stopped CHILD; RSI is the read-only 504 source.
         * Reinstall the worker entry before enqueueing the copied child. */
        ((void (*)(void *, void *))(uintptr_t)
            (uap[1] + target))(new_thread, td);
        ((void (*)(void *, void (*)(void *), void *))(uintptr_t)
            (uap[1] +
             PS5_BINDING_KIMPORTS_CPU_FORK_KTHREAD_HANDLER_TEXT_OFFSET))
            (new_thread, ps5_lifecycle_worker, state);
    }
    ps5_lifecycle_start(uap, new_thread,
        mode == 6 ? target : PS5_BINDING_HELPERS_SCHED_ADD_TEXT_OFFSET);
    if (!ps5_iface_callback_wait(uap[1], &state->entered, 3000))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 1, 1);
    iface_check(&checks, __atomic_load_n(&state->thread, __ATOMIC_ACQUIRE) ==
        (uintptr_t)new_thread, "callback did not run on the created kernel thread");
    if (state->terminal_process)
        iface_check(&checks, __atomic_load_n(&state->process, __ATOMIC_ACQUIRE) ==
            (uintptr_t)new_process, "callback did not run in owned kernel process");
    if (!ps5_iface_callback_wait(uap[1], &state->thread_reaped, 3000) ||
        (state->terminal_process &&
         !ps5_iface_callback_wait(uap[1], &state->process_reaped, 3000)))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 3, 1);
    iface_check(&checks, ps5_iface_callback_count(&state->entered) == 1 &&
        ps5_iface_callback_count(&state->thread_reaped) == 1 &&
        (!state->terminal_process ||
         ps5_iface_callback_count(&state->process_reaped) == 1) &&
        !__atomic_load_n(&state->returned, __ATOMIC_ACQUIRE),
        "worker fired exactly once, terminal did not return, native dtors ran");
cleanup:
    if (process_tag && !ps5_lifecycle_deregister(uap, process_name, process_tag))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    if (thread_tag && !ps5_lifecycle_deregister(uap, thread_name, thread_tag))
        return IFACE_WORD(IFACE_STATUS_CALLBACK_TIMEOUT, 2, 1);
    /* The dtor is an observation, not proof that native stack teardown has
     * ceased touching state; ownership remains pinned for the full session. */
    if (observations) {
        observations->published_thread = (uintptr_t)new_thread;
        observations->observed_thread =
            __atomic_load_n(&state->thread, __ATOMIC_ACQUIRE);
        observations->observed_process =
            __atomic_load_n(&state->process, __ATOMIC_ACQUIRE);
        observations->entered = ps5_iface_callback_count(&state->entered);
        observations->thread_dtor =
            ps5_iface_callback_count(&state->thread_reaped);
        observations->process_dtor =
            ps5_iface_callback_count(&state->process_reaped);
        observations->terminal_returned =
            __atomic_load_n(&state->returned, __ATOMIC_ACQUIRE);
    }
    return result_from_checks(checks);
registration_failure:
    iface_check(&checks, 0, "native thread/process dtor registration failed");
    goto cleanup;
}
/* Reusable bounded owned worker. Body sees an in-heap copy of its input and
 * may only use it during invocation; no pointer into the caller's stack is
 * stored in persistent callback state. Retired state intentionally stays
 * pinned even after its observed destructor and eventhandler drain. */
static uint64_t ps5_lifecycle_run_owned_thread(const uint64_t uap[6], void *td,
    ps5_lifecycle_body_fn body, const void *argument, size_t argument_size,
    struct ps5_lifecycle_observations *observations)
{
    return ps5_lifecycle_run(uap, td,
        PS5_BINDING_HELPERS_KTHREAD_EXIT_TEXT_OFFSET, 5, body,
        argument, argument_size, observations);
}

static uint64_t ps5_iface_function_proc_thread(unsigned index, void *td,
                                              const uint64_t uap[6])
{
    uintptr_t target;
    unsigned mode;
    switch (index) {
    case PS5_CASE_KIMPORTS_CPU_COPY_THREAD_INDEX:
        target = PS5_BINDING_KIMPORTS_CPU_COPY_THREAD_TEXT_OFFSET; mode = 7; break;
    case PS5_CASE_LOADER_CPU_COPY_THREAD_INDEX:
        target = PS5_BINDING_LOADER_CPU_COPY_THREAD_TEXT_OFFSET; mode = 7; break;
    case PS5_CASE_KIMPORTS_CPU_FORK_KTHREAD_HANDLER_INDEX:
        target = PS5_BINDING_KIMPORTS_CPU_FORK_KTHREAD_HANDLER_TEXT_OFFSET; mode = 1; break;
    case PS5_CASE_LOADER_CPU_FORK_KTHREAD_HANDLER_INDEX:
        target = PS5_BINDING_LOADER_CPU_FORK_KTHREAD_HANDLER_TEXT_OFFSET; mode = 1; break;
    case PS5_CASE_KIMPORTS_KPROC_CREATE_INDEX:
        target = PS5_BINDING_KIMPORTS_KPROC_CREATE_TEXT_OFFSET; mode = 2; break;
    case PS5_CASE_LOADER_KPROC_CREATE_INDEX:
        target = PS5_BINDING_LOADER_KPROC_CREATE_TEXT_OFFSET; mode = 2; break;
    case PS5_CASE_KIMPORTS_KPROC_KTHREAD_ADD_INDEX:
        target = PS5_BINDING_KIMPORTS_KPROC_KTHREAD_ADD_TEXT_OFFSET; mode = 3; break;
    case PS5_CASE_LOADER_KPROC_KTHREAD_ADD_INDEX:
        target = PS5_BINDING_LOADER_KPROC_KTHREAD_ADD_TEXT_OFFSET; mode = 3; break;
    case PS5_CASE_KIMPORTS_KPROC_EXIT_INDEX:
        target = PS5_BINDING_KIMPORTS_KPROC_EXIT_TEXT_OFFSET; mode = 4; break;
    case PS5_CASE_LOADER_KPROC_EXIT_INDEX:
        target = PS5_BINDING_LOADER_KPROC_EXIT_TEXT_OFFSET; mode = 4; break;
    case PS5_CASE_KIMPORTS_SCHED_ADD_INDEX:
        target = PS5_BINDING_KIMPORTS_SCHED_ADD_TEXT_OFFSET; mode = 6; break;
    case PS5_CASE_LOADER_SCHED_ADD_INDEX:
        target = PS5_BINDING_LOADER_SCHED_ADD_TEXT_OFFSET; mode = 6; break;
    case PS5_CASE_KIMPORTS_KTHREAD_EXIT_INDEX:
        target = PS5_BINDING_KIMPORTS_KTHREAD_EXIT_TEXT_OFFSET; mode = 5; break;
    case PS5_CASE_LOADER_KTHREAD_EXIT_INDEX:
        target = PS5_BINDING_LOADER_KTHREAD_EXIT_TEXT_OFFSET; mode = 5; break;
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    return ps5_lifecycle_run(uap, td, target, mode, NULL, NULL, 0, NULL);
}
#endif
