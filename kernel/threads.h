// SPDX-License-Identifier: GPL-3.0-or-later

// Guest threads: pthreads (bsdthread_create/terminate) and the workqueue
// (workq_kernreturn), each a host thread running guest code natively.
#pragma once
#include <fcntl.h>
#include <cstdint>
#include <ucontext.h>

#include "trap.h"

namespace idroid::threads {

struct GuestRegs {
  uint64_t x[8];
  uint64_t sp, pc, x18;
};

// Values from bsdthread_register.
struct Registration {
  uint64_t thread_start, wqthread, pthread_size;
  uint64_t dispatchqueue_offset;
  uint32_t tsd_offset;
  uint32_t mach_thread_self_offset;  // the kernel stores the thread port in this TSD slot
};
extern Registration g_reg;

// arm_thread_state64 (mach/arm/_structs.h): x0..x28, fp, lr, sp, pc, cpsr, flags.
struct GuestState {
  uint64_t x[29];
  uint64_t fp, lr, sp, pc;
  uint32_t cpsr, flags;
};
static_assert(sizeof(GuestState) == 68 * 4, "ARM_THREAD_STATE64_COUNT words");

// Publishes a guest thread's port before returning, or returns a host pthread error.
// `suspended`: the thread waits for thread_resume before it runs guest code (PTHREAD_START_SUSPENDED).
// `qos`: initial XNU thread QoS class (1..6, or 0 for default/unspecified).
int spawn(const GuestRegs& r, uint32_t thread_port, bool suspended = false, uint32_t qos = 0);
// thread_create_running: a thread of no pthread, starting at the state given (TSD base 0, as
// XNU leaves TPIDRRO_EL0 of a thread it makes). Same contract as spawn.
int spawn_state(const GuestState& st, uint32_t thread_port);

trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a);
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a);
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a);

// In a new process (fork) or after exec: forget the workqueue and workers of
// the old image (their host threads are gone).
void reset_after_fork();
// exec: other guest threads of the process end.
void kill_others();

// iOS's quality of service as the host's niceness (--no-qos-nice: off): a workqueue thread
// serving background or maintenance work runs at nice +6, utility at +2, default at 0,
// user-initiated at -2, user-interactive (and app main threads) at -4, and the compositor's
// swap thread at -6 (clamped to RLIMIT_NICE); a thread that sets PRIO_DARWIN_BG on itself
// goes to +6 until it clears it. Under load the screen's threads (backboardd's render
// server, the apps' main threads) then preempt background indexers and analysers while
// staying below gpu-host and the display link (nice -8).
extern bool g_qos_nice;
// main: the niceness the process started with, and whether it may go back to it.
void qos_nice_init();
// QoS niceness hooks (installed by qos_nice_init() in threads.cpp; null in standalone host
// unit tests that link iokit/bsd/bsd_fs/mig/gpu without threads.cpp, or when --no-qos-nice is set).
inline void (*g_qos_nice_apply_fn)(uint32_t) = nullptr;
inline void (*g_qos_nice_compositor_fn)() = nullptr;
inline void (*g_qos_nice_background_fn)(bool) = nullptr;
inline void (*g_qos_nice_apply_tid_fn)(int32_t, uint32_t) = nullptr;
inline void (*g_qos_nice_compositor_tid_fn)(int32_t) = nullptr;
inline void (*g_qos_nice_background_tid_fn)(int32_t, bool) = nullptr;
// Extracts XNU thread QoS class (1 maintenance .. 6 user interactive, 0 unspecified) from a
// pthread_priority_t (or bsdthread_create flags when PTHREAD_START_QOSCLASS is set).
inline uint32_t qos_class_from_pthread_priority(uint64_t prio) {
  const uint32_t bits = static_cast<uint32_t>((prio >> 8) & 0x3fu);
  return bits ? static_cast<uint32_t>(32 - __builtin_clz(bits)) : 0u;
}
// The calling thread's niceness for XNU thread QoS `qos` (1 maintenance .. 6 user
// interactive; 0: none, the process's own).
inline void qos_nice_apply(uint32_t qos) {
  if (__builtin_expect(g_qos_nice_apply_fn != nullptr, 1)) g_qos_nice_apply_fn(qos);
}
// The calling thread gives the compositor's swaps (backboardd render server).
inline void qos_nice_compositor() {
  if (__builtin_expect(g_qos_nice_compositor_fn != nullptr, 1)) g_qos_nice_compositor_fn();
}
// The calling thread is background (setpriority PRIO_DARWIN_THREAD, PRIO_DARWIN_BG) or not.
inline void qos_nice_background(bool background) {
  if (__builtin_expect(g_qos_nice_background_fn != nullptr, 1)) g_qos_nice_background_fn(background);
}
// Target-TID variants for cross-thread QoS / policy updates (bsdthread_ctl, thread_policy_set).
inline void qos_nice_apply_tid(int32_t tid, uint32_t qos) {
  if (__builtin_expect(g_qos_nice_apply_tid_fn != nullptr, 1)) g_qos_nice_apply_tid_fn(tid, qos);
}
inline void qos_nice_compositor_tid(int32_t tid) {
  if (__builtin_expect(g_qos_nice_compositor_tid_fn != nullptr, 1)) g_qos_nice_compositor_tid_fn(tid);
}
inline void qos_nice_background_tid(int32_t tid, bool background) {
  if (__builtin_expect(g_qos_nice_background_tid_fn != nullptr, 1))
    g_qos_nice_background_tid_fn(tid, background);
}

// The workqueue kqueue has deliverable events: make sure a worker will collect them.
void kevent_request(bool manager);
// A workloop has events or a thread request: make sure a thread will serve it.
void workloop_request(uint64_t id, int32_t qos);

// Active constrained-worker tracking (installed by threads.cpp; null in standalone host
// unit tests that link shm/kevent/bsd modules without threads.cpp). Entering a blocking
// host wait on a constrained worker releases its runnable concurrency slot and wakes a
// queued constrained request so capping runnable workers near ncpu cannot deadlock.
inline thread_local bool t_constrained_worker = false;
inline thread_local bool t_workqueue_worker = false;
inline void (*g_blocking_enter)(bool*) = nullptr;
inline void (*g_blocking_leave)(bool) = nullptr;

// Returns true iff this constrained worker's descriptor may block (checks O_NONBLOCK only
// on constrained workers so non-constrained threads pay zero fcntl overhead).
inline bool fd_may_block(int fd) {
  if (__builtin_expect(!t_constrained_worker || g_blocking_enter == nullptr, 1)) return false;
  const int fl = fcntl(fd, F_GETFL);
  return fl >= 0 && !(fl & O_NONBLOCK);
}

struct BlockingGuard {
  bool active = false;
  explicit BlockingGuard(bool may_block = true) {
    if (__builtin_expect(may_block && t_constrained_worker && g_blocking_enter != nullptr, 0))
      g_blocking_enter(&active);
  }
  ~BlockingGuard() {
    if (__builtin_expect(active && g_blocking_leave != nullptr, 0))
      g_blocking_leave(active);
  }
  BlockingGuard(const BlockingGuard&) = delete;
  BlockingGuard& operator=(const BlockingGuard&) = delete;
};

// Test hooks for deterministic workqueue concurrency and error-path testing.
extern int g_max_active_constrained_override;  // 0 = host ncpu
extern int g_fail_worker_create_count;         // >0: simulate create_host_thread failure
int active_constrained_count();
int worker_count();

}  // namespace idroid::threads
