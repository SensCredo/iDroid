// SPDX-License-Identifier: GPL-3.0-or-later

// The host's part of each frame, timed against the panel's refresh for Android's performance
// hints (APerformanceHint, API 33).
//
// A frame of the compositor's crosses this process in stages: its command buffers, which the
// library takes from the guest, turns into Vulkan work and submits; their completion, which
// the guest's swap waits for; and the swap's present, whose surface the window draws. Each stage
// is short, and each runs on a thread of this process that wakes for it, on a CPU the kernel's
// governor keeps slow while each thread's load looks light. The compositor draws into two
// surfaces, and starts a frame only once the frame two before is off its surface: where the
// stages add up to more than a refresh, the next frame starts a refresh late.
//
// So this process keeps one hint session of its threads, the way a game's renderer does, and
// reports each present to it: for a frame the window drew, how long it took from the compositor's
// swap (ikernel's SwapEnd) to the window's picture of it; for a present whose wait timed out, the
// elapsed time until that timeout, which still tells ADPF that the frame stalled. Only confirmed
// draws enter the logged swap-to-picture times. The target is three quarters of the
// refresh period. After an idle gap the first report requests extra headroom (and notifies API
// 36+ PowerHAL of both CPU and GPU workload increases via APerformanceHint_notifyWorkloadIncrease),
// while the log keeps the measured time. A Pixel 11 Pro (PowerVR CXTP-48-1536) dragging its Home Screen
// at 120 Hz showed 83 to 93 frames a second
// with no session (--no-frame-hint) and 100 to 109 with one over this process's threads
// (**measured** 2026-12-11, docs/gpu/powervr.md); one over a single stage's threads did little,
// one of no thread of this process's (the GPU's headroom alone) nothing, and one over the
// compositor's threads in the guest no more than this one.
//
// This is an ordinary session. Try every thread first, even on devices that advertise a
// smaller limit for graphics pipeline sessions. Some devices refuse the full set (47 threads
// on a OnePlus CPH2651) but accept the advertised count (5). After a refusal, try that count if
// smaller, then halve down to one. Prefer the thread reporting the frame, then the window and
// core translation/display threads (`reims-vgpu.wind`, `m2v-submit`, `m2v-complete`,
// `gpu-service`, `display-link`), then frame-critical vGPU, display-reader, and GPU driver event
// threads (`rvg-control`, `rvg-refresh`, `rvg-ring0-*`, `rvg-queue-*`, `rvg-lane-*`,
// `rvg-helper`, `rvg-surfaces-*`, `ImageReader-*`, `mali-event-hand`), then the host's own
// threads, then the library's background workers (its shader compile pool and age timers): under
// a cap of five or six neither early-TID vGPU/driver threads nor workers displace core frame
// threads. Within `kVgpu`, sleeping daemon `rvg-queue-*` threads from boot can outnumber the
// remaining slots of a 31-thread session and carry lower TIDs than late foreground `rvg-lane-*`
// and `rvg-ring0-*` workers: rank active `kVgpu` threads (by `/proc/self/task/<tid>/stat`
// `utime + stime` delta, with hysteresis against single-tick rollover) ahead of held and freshly
// spawned `rvg-control`/`rvg-refresh`/`rvg-ring0-*` and `rvg-lane-*` workers, then held idle
// `kVgpu` members ahead of remaining unheld idle threads (with shared support, display-reader,
// and driver-event threads ahead of sleeping `rvg-queue-*` threads) so `setThreads` does not
// ping-pong when rendering pauses.
//
// iOS's own threads carry the frame too, and on a phone's slower cores they are most of its time:
// the compositor's render thread, and the main thread of the app the screen shows (SpringBoard
// drawing Home), whose layout of a page as it begins to move took 60 to 130 ms on a Pixel 9
// (Tensor G4), mostly on its middle cores at 0.6 to 2 GHz. ikernel names those threads
// (kernel/gpu_link.h's kFrameThread): the thread that gives the compositor's swaps, and the main
// thread of each process iOS spawned as an app, which XNU runs at user-interactive QoS. They go
// in a second session, so that they displace none of this process's, with the same target.
// An app can spend most of a refresh on its main thread before the compositor even swaps.
// For the guest session only, the CPU time of the busiest participating app main thread
// between reports bounds the reported work from below (guest_work.hpp). The original
// swap-to-picture reports alone (--no-guest-work-hint) already held SpringBoard's main
// thread and the thread that gives the swaps at a
// uclamp_min of about 700 while frames run long, where both had 0. Swipes across the Home
// Screen, App Library and Control Center on the Pixel 9's panel, held at 60 Hz, then showed a
// scroll's first frame 121 ms after the touch at the median against 142 ms, and missed 1.6% of
// refreshes while content moved against 2.7% (fifteen runs over five boots against eighteen
// over six, boots alternating; **measured** 2026-12-16).
//
// That session is kept as this process's is. iOS's threads are forgotten when they end (a name
// that changed is another thread's), and the session is asked for only when those that stand
// or their rank change, whatever came of asking the last time. Where the service takes fewer
// threads than stand, it gets the compositor's first, which every frame crosses and which is
// named only once, then the apps' from the one named last (a thread named an app's and then
// the compositor's goes before the apps from then on); a refusal is tried again with the
// advertised count if smaller, then halves down to one, for a session there is as for a first,
// and one refused all the way down leaves the session as it was.
//
// Never hand over more than 31 ids, however many threads there are: a refusal is recoverable,
// but one vendor's powerhal copies the ids into a 128-byte field (32 ids) without checking the
// count first, and a session of 45 overflowed it into a host kernel panic (#983), while MediaTek's
// powerhal (`mtkpower@impl`) checks `size >= 32` instead of `> 32` (rejecting 32 on create and
// silently dropping 32 on oneway `setThreads`). Over 31 the preferred order is tried truncated,
// and a refusal still falls back as below.
//
// Guest processes come and go with their threads. Scan at most once every two seconds and
// retry on a changed roster or a new reporter outside the accepted set. A refused handoff
// keeps the old session without retrying that reporter each scan. API 34 can update a live
// session with setThreads. API 33 needs a new session.
//
// Some phones' power HALs have no hint sessions at all. Their service reports a preferred
// update rate of -1 and refuses every session from every process, the foreground app's
// included (a Galaxy S21 Ultra, SM-G998B, Android 15: `dumpsys performance_hint` shows
// `HAL Support: false`; **measured** 2026-12-14). When a session is refused and that rate is
// negative, log the reason once and stop. The check runs only after even a single thread is
// refused. Do not scan threads again or ask for another session.
#pragma once
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "guest_work.hpp"

class FrameHint {
  using GetManager = void* (*)();
  using CreateSession = void* (*)(void* manager, const int32_t* tids, size_t size, int64_t target_ns);
  using UpdateTarget = int (*)(void* session, int64_t target_ns);
  using ReportActual = int (*)(void* session, int64_t actual_ns);
  using ReportActual2 = int (*)(void* session, void* work_duration);
  using WorkDurationCreate = void* (*)();
  using WorkDurationRelease = void (*)(void* work_duration);
  using WorkDurationSet = void (*)(void* work_duration, int64_t nanos);
  using CloseSession = void (*)(void* session);
  using SetThreads = int (*)(void* session, const pid_t* tids, size_t size);
  using MaxThreads = int (*)(void* manager);
  using NotifyWorkloadIncrease = int (*)(void* session, bool cpu, bool gpu, const char* debug_name);
  using PreferredRate = int64_t (*)(void* manager);
  using ConfigCreate = void* (*)();
  using ConfigRelease = void (*)(void* config);
  using ConfigSetTids = int (*)(void* config, const int32_t* tids, size_t size);
  using ConfigSetTarget = void (*)(void* config, int64_t target_ns);
  using ConfigSetGraphicsPipeline = void (*)(void* config, bool is_graphics_pipeline);
  using CreateSessionUsingConfig = int (*)(void* manager, void* config, void** session_out);

 public:
  // What a thread is, for the fallback ranking: the window that draws the frame, a core
  // translation/display thread, a frame-critical vGPU/block/display-reader/driver-event thread,
  // the host's other threads, and the library's background workers.
  enum class ThreadKind { kWindow, kFrame, kVgpu, kHost, kLibrary };

  // Sub-roles within ThreadKind::kVgpu so foreground control/ring0, decoder lanes, and shared
  // support/display-reader/driver-event threads outrank sleeping boot-time per-client queues
  // under the 31-thread session cap.
  enum class VgpuRole : uint8_t { kControl, kLane, kOther, kQueue };

  struct Thread {
    int32_t tid = 0;
    std::string comm;
    uint64_t ticks = 0;
    bool has_ticks = false;

    Thread() = default;
    Thread(int32_t id, std::string name) : tid(id), comm(std::move(name)) {}
    Thread(int32_t id, std::string name, uint64_t cpu_ticks)
        : tid(id), comm(std::move(name)), ticks(cpu_ticks), has_ticks(true) {}
  };

  // Includes 30 Hz animation and excludes the idle Home Screen's ~100 ms updates.
  static bool active_interval(int64_t gap_ns) { return gap_ns > 0 && gap_ns <= 50000000; }

  // At low frame rates distinguish a busy renderer from a cheap idle update.
  // Ignore stalls of a second or more, just as report() does.
  static bool busy_frame(int64_t gap_ns, int64_t actual_ns) {
    return actual_ns > gap_ns / 2 && actual_ns < kSecondNs;
  }

  // Accept numbered workers and the unnumbered names proposed in #1802.
  static ThreadKind classify_comm(const char* comm) {
    if (strncmp(comm, "reims-vgpu.wind", 15) == 0) return ThreadKind::kWindow;
    if (strncmp(comm, "m2v-submit", 10) == 0 || strncmp(comm, "m2v-complete", 12) == 0 ||
        strncmp(comm, "gpu-service", 11) == 0 || strncmp(comm, "display-link", 12) == 0)
      return ThreadKind::kFrame;
    if (strncmp(comm, "rvg-control", 11) == 0 || strncmp(comm, "rvg-refresh", 11) == 0 ||
        strncmp(comm, "rvg-ring0-", 10) == 0 || matches_worker(comm, "rvg-queue", 9) ||
        matches_worker(comm, "rvg-lane", 8) || matches_worker(comm, "rvg-helper", 10) ||
        strncmp(comm, "rvg-surfaces-", 13) == 0 || matches_worker(comm, "m2v-blocks", 10) ||
        strncmp(comm, "ImageReader-", 12) == 0 || strncmp(comm, "mali-event-hand", 15) == 0)
      return ThreadKind::kVgpu;
    if (strncmp(comm, "reims-vgpu", 10) == 0 || strncmp(comm, "rvg-", 4) == 0 ||
        matches_worker(comm, "m2v-reaper", 10))
      return ThreadKind::kLibrary;
    return ThreadKind::kHost;
  }

  static VgpuRole classify_vgpu_role(const char* comm) {
    if (!comm) return VgpuRole::kOther;
    if (strncmp(comm, "rvg-control", 11) == 0 || strncmp(comm, "rvg-refresh", 11) == 0 ||
        strncmp(comm, "rvg-ring0-", 10) == 0 || matches_worker(comm, "m2v-blocks", 10))
      return VgpuRole::kControl;
    if (matches_worker(comm, "rvg-lane", 8)) return VgpuRole::kLane;
    if (matches_worker(comm, "rvg-queue", 9)) return VgpuRole::kQueue;
    return VgpuRole::kOther;
  }

  // Extract comm (inside the outermost '(...)') and utime + stime (fields 14 and 15) from a
  // Linux /proc/self/task/<tid>/stat record. Uses strrchr(')') so comms containing spaces or
  // parentheses parse cleanly.
  static bool parse_proc_stat(const char* text, std::string* comm, uint64_t* ticks) {
    if (!text) return false;
    const char* lparen = strchr(text, '(');
    const char* rparen = lparen ? strrchr(lparen, ')') : nullptr;
    if (!rparen || rparen <= lparen) return false;
    const char* p = rparen + 1;
    if (*p != ' ' && *p != '\t') return false;
    uint64_t utime = 0, stime = 0;
    for (int field = 3; field <= 15; ++field) {
      while (*p == ' ' || *p == '\t') ++p;
      if (!*p || *p == '\n' || *p == '\r') return false;
      if (field == 14 || field == 15) {
        if (*p < '0' || *p > '9') return false;
        errno = 0;
        char* end = nullptr;
        const unsigned long long v = strtoull(p, &end, 10);
        if (end == p || errno == ERANGE ||
            (*end != ' ' && *end != '\t' && *end != '\n' && *end != '\r' && *end != '\0'))
          return false;
        (field == 14 ? utime : stime) = static_cast<uint64_t>(v);
        p = end;
      } else {
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
      }
    }
    if (comm) comm->assign(lparen + 1, static_cast<size_t>(rparen - lparen - 1));
    if (ticks) *ticks = utime <= UINT64_MAX - stime ? utime + stime : UINT64_MAX;
    return true;
  }

  static bool read_proc_stat(int32_t tid, std::string* comm, uint64_t* ticks) {
    char path[48];
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[512];
    const ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    return parse_proc_stat(buf, comm, ticks);
  }

  // Whether `tid` is currently a live thread in this process (avoids VFS /proc access and
  // rejects TIDs recycled into another process).
  static bool proc_thread_alive(int32_t tid) {
    return tid > 0 && syscall(SYS_tgkill, getpid(), static_cast<pid_t>(tid), 0) == 0;
  }

  // The hint service's functions, this process's threads and clock, and what each of those
  // threads is: the platform's below, a test's where it gives them.
  struct Seams {
    std::vector<int32_t> (*threads)() = nullptr;
    int64_t (*now)() = nullptr;
    int32_t (*self)() = nullptr;
    ThreadKind (*thread_kind)(int32_t tid) = nullptr;
    VgpuRole (*vgpu_role)(int32_t tid) = nullptr;
    bool (*thread_ticks)(int32_t tid, uint64_t* ticks) = nullptr;
    // Whether a thread of this process still exists before handing a cached snapshot to ADPF.
    bool (*thread_alive)(int32_t tid) = nullptr;
    // A guest thread's name, false where the thread is gone: one that is gone or now another's
    // leaves the guest's session.
    bool (*guest_comm)(int32_t tid, char (&comm)[64]) = nullptr;
    GuestWork::Read guest_runtime = nullptr;  // empty for swap-to-picture reports alone
    CreateSession create = nullptr;
    UpdateTarget update_target = nullptr;
    ReportActual report = nullptr;
    ReportActual2 report2 = nullptr;
    WorkDurationCreate work_duration_create = nullptr;
    WorkDurationRelease work_duration_release = nullptr;
    WorkDurationSet work_duration_set_start = nullptr;
    WorkDurationSet work_duration_set_total = nullptr;
    WorkDurationSet work_duration_set_cpu = nullptr;
    WorkDurationSet work_duration_set_gpu = nullptr;
    CloseSession close = nullptr;
    SetThreads set_threads = nullptr;
    MaxThreads max_threads = nullptr;
    NotifyWorkloadIncrease notify_workload_increase = nullptr;
    PreferredRate preferred_rate = nullptr;  // negative where the power HAL has no sessions
    ConfigCreate config_create = nullptr;
    ConfigRelease config_release = nullptr;
    ConfigSetTids config_set_tids = nullptr;
    ConfigSetTarget config_set_target = nullptr;
    ConfigSetGraphicsPipeline config_set_graphics_pipeline = nullptr;
    CreateSessionUsingConfig create_session_using_config = nullptr;
  };

  // `say` writes a line of the host's log.
  explicit FrameHint(void (*say)(const char* fmt, ...), bool guest_work = true) : say_(say) {
    defaults();
    if (guest_work) seams_.guest_runtime = &GuestWork::runtime;
  }

  // A test's: the service and the process as `seams` gives them, with `manager` its own.
  FrameHint(void (*say)(const char* fmt, ...), const Seams& seams, void* manager)
      : say_(say), seams_(seams), manager_(manager) {
    defaults();
    loaded_ = true;
  }

  ~FrameHint() {
    if (gpu_session_ && seams_.close) seams_.close(gpu_session_);
    if (work_duration_ && seams_.work_duration_release) seams_.work_duration_release(work_duration_);
  }

  // The placement scan has already read every comm. Pass its result to the
  // reporting thread, which owns the session and knows its own priority in it.
  // Queue creation must not wait for an Android hint call.
  void offer_threads(std::vector<Thread> threads) {
    if (threads.empty()) return;
    std::sort(threads.begin(), threads.end(), [](const Thread& a, const Thread& b) { return a.tid < b.tid; });
    std::unique_lock<std::mutex> hold(lock_, std::try_to_lock);
    if (!hold) return;
    pending_at_ = seams_.now();
    pending_.swap(threads);
  }

  // A present against a refresh of `period_ns`: `actual_ns` after the compositor's swap for a
  // frame the window drew (`drawn`), or the elapsed time until the present wait timed out. Both
  // durations reach the hint service; only confirmed draws are logged as swap-to-picture times.
  // When `gpu_ns` is positive and Android 15+ AWorkDuration / reportActualWorkDuration2 are
  // available, the GPU host's own session reports both CPU and GPU durations so the power HAL
  // can scale GPU clocks alongside CPU uclamp. `reporter_tid` and `at_ns` allow an async worker
  // thread to report on behalf of the presenting thread without blocking it on Binder IPC.
  // Nothing for a time of none, or one a second or more (a guest that stood still, not a frame).
  void report(int64_t actual_ns, int64_t period_ns, bool drawn = true, bool placement_scans = false,
              int64_t gpu_ns = 0, int32_t reporter_tid = 0, int64_t at_ns = 0) {
    if (actual_ns <= 0 || period_ns <= 0 || actual_ns >= kSecondNs) return;
    if (gpu_ns < 0 || gpu_ns >= kSecondNs) gpu_ns = 0;
    std::lock_guard<std::mutex> hold(lock_);
    if (unsupported_ || !load()) return;
    const int64_t now = at_ns > 0 ? at_ns : seams_.now();
    const int32_t self = reporter_tid > 0 ? reporter_tid : seams_.self();
    const int64_t effective_target = (period_ns * 3) / 4;
    // Record the panel-derived target before session creation so APerformanceHint_createSession
    // starts at the real refresh target (e.g. 6.25 ms at 120 Hz) rather than locking at 16.67 ms
    // on Android PowerHAL implementations that anchor session target on create.
    initial_target_ns_ = effective_target;
    const bool fast_core_admit =
        placement_scans && threads_at_ >= 0 && pending_at_ > threads_at_ &&
        now - threads_at_ >= kFastThreadRefreshNs && now - pending_at_ <= 500000000 &&
        pending_has_untracked_core(self);
    if (threads_at_ < 0 || now - threads_at_ >= kThreadRefreshNs || fast_core_admit) {
      // Start with a live scan. After idle, keep reporting on the old session
      // until a new placement scan arrives instead of walking /proc at resume.
      if (!placement_scans || threads_at_ < 0)
        update_threads(now, seams_.threads(), nullptr, self);
      else if (pending_at_ > threads_at_ && now - pending_at_ <= 500000000) {
        // Drop threads that exited after the placement scan before handing the snapshot to ADPF.
        if (seams_.thread_alive) {
          pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                        [&](const Thread& t) {
                                          return t.tid != self && !seams_.thread_alive(t.tid);
                                        }),
                         pending_.end());
        }
        std::vector<int32_t> ids;
        ids.reserve(pending_.size());
        for (const Thread& t : pending_) ids.push_back(t.tid);
        update_threads(now, std::move(ids), pending_.empty() ? nullptr : pending_.data(), self);
      }
    }
    if (unsupported_) return;
    // iOS's threads keep a clock of their own: this process's, once due, can wait frames on end
    // for a placement scan's snapshot, and theirs are not read again at each of those frames.
    if (guests_changed_ || guests_at_ < 0 || now - guests_at_ >= kThreadRefreshNs) {
      update_guests(now);
      if (seams_.guest_runtime) {
        std::vector<int32_t> apps;
        for (const auto& g : guests_)
          if (g.tier != kGuestCompositor && !is_shell_guest(g.comm) &&
              std::binary_search(guest_tids_.begin(), guest_tids_.end(), g.tid))
            apps.push_back(g.tid);
        guest_work_.members(apps);
      }
    }
    if (!session_ && !gpu_session_ && !guest_session_) return;
    if (session_ && effective_target != target_ns_ && seams_.update_target(session_, effective_target) == 0)
      target_ns_ = effective_target;
    if (gpu_session_ && effective_target != gpu_target_ns_ &&
        seams_.update_target(gpu_session_, effective_target) == 0)
      gpu_target_ns_ = effective_target;
    if (guest_session_ && effective_target != guest_target_ns_ &&
        seams_.update_target(guest_session_, effective_target) == 0)
      guest_target_ns_ = effective_target;
    if (gpu_ns > 0) {
      last_gpu_ns_ = gpu_ns;
      last_gpu_at_ = now;
    }
    int64_t reported_ns = actual_ns;
    // The Home Screen can keep sending small updates at 10 Hz. No single gap
    // reaches the idle threshold there. Request headroom once when the cadence
    // picks up, never for the idle updates themselves. A slow frame that spent
    // most of the interval drawing is still work, so it breaks the idle run.
    const int64_t gap = last_report_at_ < 0 ? 0 : now - last_report_at_;
    const bool active = active_interval(gap);
    const bool resume = gap > kIdleGapNs ||
        (active && sparse_since_ >= 0 && last_report_at_ - sparse_since_ > kIdleGapNs);
    if (gap <= 0 || active || gap > kIdleGapNs || busy_frame(gap, actual_ns))
      sparse_since_ = -1;
    else if (sparse_since_ < 0)
      sparse_since_ = last_report_at_;
    // Cheap sparse updates (50..250 ms gaps such as spring deceleration tails or 10 Hz clock
    // updates) are not running against the high-refresh target. Reporting sub-target durations
    // on them drives PowerHALs that couple uclamp.max to uclamp.min down to a low ceiling right
    // before the next gesture; skip the PowerHAL report while still updating idle tracking.
    const bool sparse_cheap = gap > 0 && !active && !resume && !busy_frame(gap, actual_ns);
    bool skip_report = sparse_cheap;
    if (resume) reported_ns = std::max(actual_ns, effective_target * 2);
    // actual_ns only measures SwapEnd -> picture inside gpu-host, omitting both guest CPU work
    // before SwapEnd and gpu-host's own pre-SwapEnd command translation, flushing, and surface
    // restoration. On PowerHALs that scale uclamp.max alongside uclamp.min, passing raw 1.5 ms
    // durations (or even 1.0x target on leaky-integrator PIDs) caps both gpu-host and guest UI
    // threads well below P-core capacity mid-animation. Hold active on-cadence frames at a
    // modest headroom floor (+12.5% over target, ~84% of refresh period) and boost cadence
    // misses up to 2x target, releasing cleanly for sustained steady half/quarter-rate playback.
    bool missed_cadence = false;
    const int64_t active_floor = effective_target + effective_target / 8;
    int64_t guest_reported_ns = reported_ns;
    if (!resume && active) {
      const int64_t missed_thresh = period_ns + period_ns / 4;
      if (gap > missed_thresh) {
        const bool steady_divisor =
            period_ns < 12000000 && actual_ns < effective_target &&
            ((gap >= (period_ns * 7) / 4 && gap <= (period_ns * 9) / 4) ||
             (gap >= (period_ns * 7) / 2 && gap <= (period_ns * 9) / 2));
        steady_half_rate_ = steady_divisor ? std::min(steady_half_rate_ + 1, 16) : 0;
        if (steady_half_rate_ < 8) {
          missed_cadence = true;
          const int64_t boost = std::min(gap, effective_target * 2);
          reported_ns = std::max(reported_ns, boost);
          guest_reported_ns = std::max(guest_reported_ns, boost);
        } else {
          // Sustained steady 60 Hz or 30 Hz playback on a high-refresh screen: skip sub-target
          // reports so PowerHAL releases boost cleanly instead of clamping uclamp.max.
          skip_report = true;
        }
      } else {
        steady_half_rate_ = 0;
        reported_ns = std::max(reported_ns, active_floor);
        guest_reported_ns = std::max(guest_reported_ns, active_floor);
      }
    } else {
      steady_half_rate_ = 0;
    }
    last_report_at_ = now;
    if (guest_session_ && seams_.guest_runtime) {
      const int64_t cpu = guest_work_.sample(now, period_ns, seams_.guest_runtime);
      if (drawn && !resume && cpu > 0) {
        guest_reported_ns = std::max(guest_reported_ns, cpu);
        ++guest_samples_;
        guest_cpu_ns_ += cpu;
        if (cpu > reported_ns) ++guest_bounds_;
      }
    }
    if (!skip_report) {
      if (gpu_session_) {
        // API 36 GraphicsPipeline session drives GPU DVFS directly via reportActualWorkDuration2.
        // Carry the most recent measured GPU duration across frames where present() runs before
        // m2v-complete drains the completion ring, and apply the active headroom floor so GPU
        // clocks do not drop mid-animation.
        const int64_t recent_gpu_ns =
            gpu_ns > 0 ? gpu_ns
                       : ((active && last_gpu_ns_ > 0 && now - last_gpu_at_ <= 50000000) ? last_gpu_ns_ : 0);
        const int64_t gpu_report_ns =
            resume ? std::max(recent_gpu_ns, effective_target * 2)
                   : (missed_cadence ? std::max(recent_gpu_ns, reported_ns)
                                     : (active ? std::max(recent_gpu_ns, active_floor) : recent_gpu_ns));
        if (resume && seams_.notify_workload_increase)
          seams_.notify_workload_increase(gpu_session_, true, true, "idroid-gpu-resume");
        if (!report_with_gpu(gpu_session_, now, actual_ns, reported_ns, gpu_report_ns, false, false,
                             effective_target))
          seams_.report(gpu_session_, reported_ns);
      }
      if (session_) {
        if (resume && seams_.notify_workload_increase)
          seams_.notify_workload_increase(session_, true, !gpu_session_, "idroid-resume");
        if (gpu_session_ ||
            !report_with_gpu(session_, now, actual_ns, reported_ns, gpu_ns, resume, missed_cadence,
                             effective_target))
          seams_.report(session_, reported_ns);
      }
      if (guest_session_) {
        if (resume && seams_.notify_workload_increase)
          seams_.notify_workload_increase(guest_session_, true, !gpu_session_, "idroid-resume");
        if (seams_.report(guest_session_, guest_reported_ns) && seams_.guest_runtime) ++guest_errors_;
      }
    }
    note(now, actual_ns, drawn);
  }

  // A thread of iOS's that carries the frame (kFrameThread), `compositor` where it is the one
  // that gives the compositor's swaps: it joins the guest's session at the next frame reported.
  // Named threads are kept for as long as they stand, kMaxGuests of them at most: past that the
  // app's named longest ago goes, and never the compositor's (named once) or the newest
  // SpringBoard thread. A thread named again as what it is keeps its place, and the compositor's
  // stays the compositor's; an app's thread named the compositor's is that from then on, before
  // the apps' in rank.
  // Guest thread ranking tiers for `guest_session_`:
  //   kGuestApp (0): app main thread registered at launch (includes background extensions).
  //   kGuestActive (1): GPU-active / real-time / interactive app thread (outranks idle extensions).
  //   kGuestCompositor (2): display compositor threads (always kept first, never evicted).
  static constexpr uint8_t kGuestApp = 0;
  static constexpr uint8_t kGuestActive = 1;
  static constexpr uint8_t kGuestCompositor = 2;

  void add_guest(int32_t tid, bool compositor = false) {
    add_guest_tier(tid, compositor ? kGuestCompositor : kGuestApp);
  }

  void add_guest_tier(int32_t tid, uint8_t tier) {
    if (tier > kGuestCompositor) tier = kGuestCompositor;
    char comm[64] = {};
    std::lock_guard<std::mutex> hold(lock_);
    if (!seams_.guest_comm(tid, comm)) return;
    for (auto it = guests_.begin(); it != guests_.end(); ++it) {
      if (it->tid != tid) continue;
      if (it->comm == comm && it->tier >= tier) {
        if (tier == kGuestActive && it->tier == kGuestActive) {
          const bool has_newer_active =
              std::any_of(std::next(it), guests_.end(),
                          [](const Guest& guest) { return guest.tier == kGuestActive; });
          if (has_newer_active) {
            Guest refreshed = std::move(*it);
            guests_.erase(it);
            guests_.push_back(std::move(refreshed));
            guests_changed_ = true;
          }
        }
        return;  // nothing new
      }
      if (seams_.guest_runtime) guest_work_.forget(tid);
      guests_.erase(it);
      break;
    }
    guests_.push_back({tid, comm, tier});
    if (guests_.size() > kMaxGuests) prune_guests();
    if (guests_.size() > kMaxGuests) {
      int32_t newest_shell = -1;
      for (auto it = guests_.rbegin(); it != guests_.rend(); ++it) {
        if (it->tier != kGuestCompositor && is_shell_guest(it->comm)) {
          newest_shell = it->tid;
          break;
        }
      }
      auto victim = guests_.end();
      for (uint8_t tier : {kGuestApp, kGuestActive}) {
        victim = std::find_if(guests_.begin(), guests_.end(), [&](const Guest& guest) {
          return guest.tier == tier && guest.tid != newest_shell;
        });
        if (victim != guests_.end()) break;
      }
      if (victim == guests_.end())
        victim = std::find_if(guests_.begin(), guests_.end(),
                              [](const Guest& guest) { return guest.tier != kGuestCompositor; });
      guests_.erase(victim != guests_.end() ? victim : guests_.begin());
    }
    guests_changed_ = true;
  }

 private:
  static constexpr int64_t kSecondNs = 1000000000;
  static constexpr int64_t kThreadRefreshNs = 2 * kSecondNs;
  static constexpr int64_t kFastThreadRefreshNs = 250000000;
  static constexpr int64_t kIdleGapNs = 250000000;
  static constexpr size_t kTimes = 256;  // the frames of a second the summary's median is of
  // The most ids a session is ever handed (see the header): below MediaTek's `>= 32` check and
  // within the 128-byte (32-id) vendor field.
  static constexpr size_t kMaxSessionThreads = 31;
  // Default cap for the API 36 GraphicsPipeline session when the platform advertises no limit.
  static constexpr size_t kDefaultGpuSessionThreads = 5;
  // The most of iOS's threads kept as named: more than a session takes, so that one left out
  // of it is still there to take once others end.
  static constexpr size_t kMaxGuests = 128;
  // Minimum /proc stat tick delta (utime + stime, 10 ms/tick at USER_HZ=100) over a refresh
  // window for a non-held kVgpu thread to displace a sleeping held peer, and the lower floor
  // that keeps an already-held active thread from dropping out on boundary jitter.
  static constexpr uint64_t kPromoteTickDelta = 2;
  static constexpr uint64_t kRetainTickDelta = 1;

  static bool matches_worker(const char* comm, const char* prefix, size_t length) {
    return strncmp(comm, prefix, length) == 0 &&
           (comm[length] == '-' || comm[length] == '\n' || comm[length] == '\0');
  }

  // What a test leaves out: the platform's own.
  void defaults() {
    const bool proc_threads = !seams_.thread_kind;
    const bool live_proc_threads = !seams_.threads && proc_threads;
    if (!seams_.threads) seams_.threads = &FrameHint::process_threads;
    if (!seams_.now) seams_.now = &FrameHint::now_ns;
    if (!seams_.self) seams_.self = &FrameHint::self_tid;
    if (!seams_.thread_kind) seams_.thread_kind = &FrameHint::thread_kind;
    if (proc_threads && !seams_.vgpu_role) seams_.vgpu_role = &FrameHint::proc_vgpu_role;
    if (proc_threads && !seams_.thread_ticks) seams_.thread_ticks = &FrameHint::proc_thread_ticks;
    if (live_proc_threads && !seams_.thread_alive) seams_.thread_alive = &FrameHint::proc_thread_alive;
    if (!seams_.guest_comm) seams_.guest_comm = &FrameHint::any_thread_comm;
  }

  static int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * kSecondNs + ts.tv_nsec;
  }

  static int32_t self_tid() { return static_cast<int32_t>(syscall(SYS_gettid)); }

  static bool thread_comm(int32_t tid, char (&comm)[64]) {
    char path[48];
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = read(fd, comm, sizeof comm - 1);
    const int err = n < 0 ? errno : (n == 0 ? ESRCH : 0);
    close(fd);
    if (n <= 0) {
      errno = err;
      return false;
    }
    return true;
  }

  // Any thread's name, by its id alone.
  static bool any_thread_comm(int32_t tid, char (&comm)[64]) {
    char path[48];
    snprintf(path, sizeof path, "/proc/%d/comm", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = read(fd, comm, sizeof comm - 1);
    close(fd);
    return n > 0;
  }

  // What `tid` is, from one comm read: `reims-vgpu.wind` draws the window; the translator's
  // submit and completion threads and this host's service and display threads carry the frame;
  // `reims-vgpu.graphics-*` control, refresh, ring0, queue, lane, helper, and surface threads
  // (shortened on Linux to `rvg-*` inside `thread_times.rs`), the `AImageReader` output listener
  // (`ImageReader-*`), and the Mali CSF event handler (`mali-event-hand`, spawned internally by
  // `libGLES_mali.so` during `vkCreateDevice`) form their own tier below core frame threads so
  // early TIDs cannot evict them on capped devices; the rest of the library's `rvg-*` /
  // `reims-vgpu*` threads are background workers.
  static ThreadKind thread_kind(int32_t tid) {
    char comm[64] = {};
    if (!thread_comm(tid, comm)) return ThreadKind::kHost;
    return classify_comm(comm);
  }

  static VgpuRole proc_vgpu_role(int32_t tid) {
    char comm[64] = {};
    return thread_comm(tid, comm) ? classify_vgpu_role(comm) : VgpuRole::kOther;
  }

  static bool proc_thread_ticks(int32_t tid, uint64_t* ticks) {
    return read_proc_stat(tid, nullptr, ticks);
  }

  // Whether the hint service's functions and manager are here: looked up once.
  bool load() {
    if (loaded_) return manager_ != nullptr;
    loaded_ = true;
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return false;
    auto get_manager = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
    seams_.create = reinterpret_cast<CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
    seams_.update_target = reinterpret_cast<UpdateTarget>(dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
    seams_.report = reinterpret_cast<ReportActual>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    seams_.close = reinterpret_cast<CloseSession>(dlsym(lib, "APerformanceHint_closeSession"));
    seams_.set_threads = reinterpret_cast<SetThreads>(dlsym(lib, "APerformanceHint_setThreads"));
    seams_.preferred_rate =
        reinterpret_cast<PreferredRate>(dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos"));
    // Introduced in API 35 (Android 15): CPU + GPU work duration breakdown.
    seams_.report2 =
        reinterpret_cast<ReportActual2>(dlsym(lib, "APerformanceHint_reportActualWorkDuration2"));
    seams_.work_duration_create =
        reinterpret_cast<WorkDurationCreate>(dlsym(lib, "AWorkDuration_create"));
    seams_.work_duration_release =
        reinterpret_cast<WorkDurationRelease>(dlsym(lib, "AWorkDuration_release"));
    seams_.work_duration_set_start = reinterpret_cast<WorkDurationSet>(
        dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos"));
    seams_.work_duration_set_total =
        reinterpret_cast<WorkDurationSet>(dlsym(lib, "AWorkDuration_setActualTotalDurationNanos"));
    seams_.work_duration_set_cpu =
        reinterpret_cast<WorkDurationSet>(dlsym(lib, "AWorkDuration_setActualCpuDurationNanos"));
    seams_.work_duration_set_gpu =
        reinterpret_cast<WorkDurationSet>(dlsym(lib, "AWorkDuration_setActualGpuDurationNanos"));
    // Introduced in API 36.
    seams_.max_threads =
        reinterpret_cast<MaxThreads>(dlsym(lib, "APerformanceHint_getMaxGraphicsPipelineThreadsCount"));
    seams_.notify_workload_increase = reinterpret_cast<NotifyWorkloadIncrease>(
        dlsym(lib, "APerformanceHint_notifyWorkloadIncrease"));
    seams_.config_create = reinterpret_cast<ConfigCreate>(dlsym(lib, "ASessionCreationConfig_create"));
    seams_.config_release = reinterpret_cast<ConfigRelease>(dlsym(lib, "ASessionCreationConfig_release"));
    seams_.config_set_tids = reinterpret_cast<ConfigSetTids>(dlsym(lib, "ASessionCreationConfig_setTids"));
    seams_.config_set_target =
        reinterpret_cast<ConfigSetTarget>(dlsym(lib, "ASessionCreationConfig_setTargetWorkDurationNanos"));
    seams_.config_set_graphics_pipeline =
        reinterpret_cast<ConfigSetGraphicsPipeline>(dlsym(lib, "ASessionCreationConfig_setGraphicsPipeline"));
    seams_.create_session_using_config = reinterpret_cast<CreateSessionUsingConfig>(
        dlsym(lib, "APerformanceHint_createSessionUsingConfig"));
    if (!get_manager || !seams_.create || !seams_.update_target || !seams_.report || !seams_.close) {
      say_("the frame hint: this Android has no performance hints");
      return false;
    }
    manager_ = get_manager();
    if (!manager_) {
      say_("the frame hint: no performance hint manager");
      return false;
    }
    return true;
  }

  // Reports CPU + GPU breakdown via API 35 reportActualWorkDuration2 when available and
  // gpu_ns > 0. Returns false if unavailable or refused so the caller falls back to report().
  bool report_with_gpu(void* session, int64_t now, int64_t actual_ns, int64_t reported_ns,
                       int64_t gpu_ns, bool resume, bool missed_cadence, int64_t effective_target) {
    if (report2_disabled_ || gpu_ns <= 0) return false;
    if (!seams_.report2 || !seams_.work_duration_create || !seams_.work_duration_release ||
        !seams_.work_duration_set_start || !seams_.work_duration_set_total ||
        !seams_.work_duration_set_cpu || !seams_.work_duration_set_gpu)
      return false;
    if (!work_duration_) {
      work_duration_ = seams_.work_duration_create();
      if (!work_duration_) {
        report2_disabled_ = true;
        return false;
      }
    }
    const int64_t start_ns = now > actual_ns ? now - actual_ns : 1;
    const int64_t reported_gpu_ns =
        resume ? std::max(gpu_ns, effective_target * 2)
               : (missed_cadence ? std::max(gpu_ns, reported_ns) : gpu_ns);
    const int64_t total_ns = std::max(reported_ns, reported_gpu_ns);
    seams_.work_duration_set_start(work_duration_, start_ns);
    seams_.work_duration_set_total(work_duration_, total_ns);
    seams_.work_duration_set_cpu(work_duration_, reported_ns);
    seams_.work_duration_set_gpu(work_duration_, reported_gpu_ns);
    if (seams_.report2(session, work_duration_) == 0) {
      report2_failures_ = 0;
      return true;
    }
    if (++report2_failures_ >= 3) {
      report2_disabled_ = true;
      say_("the frame hint: reportActualWorkDuration2 refused; using scalar reports");
    }
    return false;
  }

  // An optional fallback size for a refused session.
  size_t platform_limit() {
    if (!seams_.max_threads || !manager_) return 0;
    const int max = seams_.max_threads(manager_);
    return max > 0 ? static_cast<size_t>(max) : 0;
  }

  // This process's threads, in order.
  static std::vector<int32_t> process_threads() {
    std::vector<int32_t> tids;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return tids;
    while (dirent* e = readdir(dir))
      if (e->d_name[0] >= '0' && e->d_name[0] <= '9') tids.push_back(atoi(e->d_name));
    closedir(dir);
    std::sort(tids.begin(), tids.end());
    return tids;
  }

  struct ClassifiedThread {
    int32_t tid = 0;
    ThreadKind kind = ThreadKind::kHost;
    VgpuRole role = VgpuRole::kOther;
    uint64_t tick_delta = 0;
    bool is_self = false;
    bool fresh_vgpu = false;
  };

  // Eligible threads for an ADPF session: classifies each TID once per scan, captures kVgpu
  // sub-role, freshness and recent CPU tick delta, and excludes ThreadKind::kLibrary workers.
  std::vector<ClassifiedThread> classify_eligible(
      const std::vector<int32_t>& source, const std::vector<int32_t>& prev_all,
      const Thread* snapshot, int32_t self, std::unordered_map<int32_t, uint64_t>* next_ticks,
      bool* saw_ticks, bool* tick_source) const {
    if (next_ticks) next_ticks->clear();
    if (saw_ticks) *saw_ticks = false;
    const bool direct_proc_stat = !snapshot && seams_.thread_kind == &FrameHint::thread_kind &&
                                  seams_.vgpu_role == &FrameHint::proc_vgpu_role &&
                                  seams_.thread_ticks == &FrameHint::proc_thread_ticks;
    if (tick_source) *tick_source = direct_proc_stat || (!snapshot && seams_.thread_ticks != nullptr);
    std::vector<ClassifiedThread> eligible;
    eligible.reserve(source.size());
    for (size_t i = 0; i < source.size(); ++i) {
      if (snapshot && snapshot[i].has_ticks && tick_source) *tick_source = true;
      const int32_t tid = source[i];
      if (tid == self) {
        eligible.push_back({tid, ThreadKind::kWindow, VgpuRole::kOther, 0, true, false});
        continue;
      }
      ThreadKind kind = ThreadKind::kHost;
      VgpuRole role = VgpuRole::kOther;
      uint64_t ticks = 0;
      bool has_ticks = false;
      auto from_comm = [&](const char* comm) {
        kind = classify_comm(comm);
        if (kind == ThreadKind::kVgpu) role = classify_vgpu_role(comm);
      };
      if (snapshot) {
        from_comm(snapshot[i].comm.c_str());
        if (kind == ThreadKind::kVgpu && snapshot[i].has_ticks) {
          ticks = snapshot[i].ticks;
          has_ticks = true;
        }
      } else if (direct_proc_stat) {
        std::string comm;
        char raw_comm[64] = {};
        if (read_proc_stat(tid, &comm, &ticks)) {
          from_comm(comm.c_str());
          has_ticks = (kind == ThreadKind::kVgpu);
        } else if (thread_comm(tid, raw_comm)) {
          from_comm(raw_comm);
        } else if ((errno == ENOENT || errno == ESRCH) && seams_.thread_alive &&
                   !seams_.thread_alive(tid)) {
          continue;
        }
      } else {
        kind = seams_.thread_kind(tid);
        if (kind == ThreadKind::kVgpu) {
          if (seams_.vgpu_role) role = seams_.vgpu_role(tid);
          has_ticks = seams_.thread_ticks && seams_.thread_ticks(tid, &ticks);
        }
      }
      if (kind == ThreadKind::kLibrary) continue;
      uint64_t delta = 0;
      const bool in_prev_all =
          !prev_all.empty() && std::find(prev_all.begin(), prev_all.end(), tid) != prev_all.end();
      bool fresh_vgpu = kind == ThreadKind::kVgpu && !prev_all.empty() && !in_prev_all;
      if (kind == ThreadKind::kVgpu && has_ticks) {
        if (saw_ticks) *saw_ticks = true;
        if (next_ticks) (*next_ticks)[tid] = ticks;
        if (has_tick_baseline_) {
          const auto it = vgpu_ticks_.find(tid);
          if (it != vgpu_ticks_.end()) {
            fresh_vgpu = ticks < it->second;
            delta = !fresh_vgpu ? ticks - it->second : ticks;
          } else if (!in_prev_all) {
            fresh_vgpu = true;
            delta = ticks;
          }
        }
      } else if (kind == ThreadKind::kVgpu && next_ticks) {
        const auto it = vgpu_ticks_.find(tid);
        if (it != vgpu_ticks_.end()) (*next_ticks)[tid] = it->second;
      }
      eligible.push_back({tid, kind, role, delta, false, fresh_vgpu});
    }
    return eligible;
  }

  static std::vector<int32_t> extract_tids(const std::vector<ClassifiedThread>& classified) {
    std::vector<int32_t> tids;
    tids.reserve(classified.size());
    for (const ClassifiedThread& entry : classified) tids.push_back(entry.tid);
    return tids;
  }

  // True when a fresh placement snapshot holds a newly arrived core window/frame/vgpu thread
  // (such as rvg-lane-*, rvg-ring0-*, or m2v-blocks spawned during an app launch/transition) not yet in `all_`.
  bool pending_has_untracked_core(int32_t self) const {
    if (!session_ || pending_.empty()) return false;
    for (const Thread& t : pending_) {
      if (std::binary_search(tids_.begin(), tids_.end(), t.tid)) continue;
      if (t.tid == self && self != reporter_) return true;
      if (std::binary_search(all_.begin(), all_.end(), t.tid)) continue;
      const ThreadKind kind = classify_comm(t.comm.c_str());
      if (kind == ThreadKind::kWindow || kind == ThreadKind::kFrame) return true;
      if (kind == ThreadKind::kVgpu && classify_vgpu_role(t.comm.c_str()) != VgpuRole::kQueue)
        return true;
    }
    return false;
  }

  // Rank eligible threads (excluding kLibrary) using the already-captured classification: the
  // thread reporting the frame, the window thread that draws it, the core translation/display
  // threads, the frame-critical vGPU, display-reader, and driver-event threads, then the host's
  // other threads. Within kVgpu, rank recently active workers (with hysteresis), then held
  // foreground control/ring0 and lane threads, then freshly arrived 0-tick control/ring0 and
  // lane threads, then held idle support/display-reader/driver-event and queue workers, and
  // finally remaining unheld idle threads by role and TID.
  std::vector<int32_t> preferred(const std::vector<ClassifiedThread>& classified,
                                 const std::vector<int32_t>& held_tids) const {
    struct VgpuCandidate {
      int32_t tid;
      VgpuRole role;
      uint64_t tick_delta;
      bool held, active, fresh;
    };
    std::vector<int32_t> held_window, fresh_window, held_frame, fresh_frame, held_host, fresh_host;
    std::vector<VgpuCandidate> vgpu;
    std::vector<int32_t> chosen;
    for (const ClassifiedThread& entry : classified) {
      if (entry.is_self) {
        chosen.push_back(entry.tid);
        continue;
      }
      const bool held = std::binary_search(held_tids.begin(), held_tids.end(), entry.tid);
      std::vector<int32_t>* list = nullptr;
      switch (entry.kind) {
        case ThreadKind::kWindow:
          list = held ? &held_window : &fresh_window;
          break;
        case ThreadKind::kFrame:
          list = held ? &held_frame : &fresh_frame;
          break;
        case ThreadKind::kVgpu:
          vgpu.push_back({entry.tid, entry.role, entry.tick_delta, held,
                          entry.tick_delta >= (held ? kRetainTickDelta : kPromoteTickDelta),
                          entry.fresh_vgpu});
          continue;
        case ThreadKind::kLibrary:
          continue;
        case ThreadKind::kHost:
          list = held ? &held_host : &fresh_host;
          break;
      }
      list->push_back(entry.tid);
    }
    std::sort(vgpu.begin(), vgpu.end(), [](const VgpuCandidate& a, const VgpuCandidate& b) {
      const auto band = [](const VgpuCandidate& c) {
        const bool fg = (c.role == VgpuRole::kControl || c.role == VgpuRole::kLane);
        if (c.active) return 0;
        if (c.held && fg) return 1;
        if (c.fresh && fg) return 2;
        if (c.held) return 3;
        return 4;
      };
      const int ba = band(a), bb = band(b);
      if (ba != bb) return ba < bb;
      if (ba == 0 && a.tick_delta != b.tick_delta) return a.tick_delta > b.tick_delta;
      if (a.role != b.role) return a.role < b.role;
      if (a.held != b.held) return a.held > b.held;
      return a.tid < b.tid;
    });
    for (const auto* list : {&held_window, &fresh_window, &held_frame, &fresh_frame})
      chosen.insert(chosen.end(), list->begin(), list->end());
    for (const VgpuCandidate& c : vgpu) chosen.push_back(c.tid);
    for (const auto* list : {&held_host, &fresh_host})
      chosen.insert(chosen.end(), list->begin(), list->end());
    return chosen;
  }

  bool can_create_gpu_session() const {
    return manager_ && seams_.config_create && seams_.config_release && seams_.config_set_tids &&
           seams_.config_set_target && seams_.config_set_graphics_pipeline &&
           seams_.create_session_using_config;
  }

  // Dedicated API 36 GraphicsPipeline session over the top core pipeline threads (up to
  // getMaxGraphicsPipelineThreadsCount, typically 5) so PowerHAL scales GPU DVFS from
  // reportActualWorkDuration2 alongside the broader 31-thread CPU hint session.
  void update_gpu_session(const std::vector<ClassifiedThread>& classified) {
    if (gpu_session_failed_ || !can_create_gpu_session() || classified.empty()) return;
    size_t cap = platform_limit();
    if (cap == 0) cap = kDefaultGpuSessionThreads;
    cap = std::min(cap, kMaxSessionThreads);
    std::vector<int32_t> want = preferred(classified, gpu_tids_);
    if (want.empty()) return;
    if (want.size() > cap) want.resize(cap);
    std::vector<int32_t> sorted_want = want;
    std::sort(sorted_want.begin(), sorted_want.end());
    if (gpu_session_) {
      if (sorted_want == gpu_tids_) return;
      if (seams_.set_threads &&
          seams_.set_threads(gpu_session_, want.data(), want.size()) == 0) {
        gpu_tids_ = std::move(sorted_want);
      }
      return;
    }
    void* cfg = seams_.config_create();
    if (!cfg) {
      gpu_session_failed_ = true;
      return;
    }
    const int64_t target = gpu_target_ns_ ? gpu_target_ns_ : (target_ns_ ? target_ns_ : initial_target_ns_);
    const int tid_rc = seams_.config_set_tids(cfg, want.data(), want.size());
    seams_.config_set_target(cfg, target);
    seams_.config_set_graphics_pipeline(cfg, true);
    void* sess = nullptr;
    const int rc = tid_rc == 0 ? seams_.create_session_using_config(manager_, cfg, &sess) : tid_rc;
    seams_.config_release(cfg);
    if (rc != 0 || !sess) {
      // Android 16 libandroid may return EBUSY/EINVAL while still populating sessionOut;
      // close any returned handle before giving up on the optional graphics pipeline session.
      if (sess && seams_.close) seams_.close(sess);
      gpu_session_failed_ = true;
      say_("the frame hint: graphics pipeline session of %zu threads refused (rc %d)", want.size(), rc);
      return;
    }
    gpu_session_ = sess;
    gpu_target_ns_ = target;
    gpu_tids_ = std::move(sorted_want);
    say_("the frame hint: graphics pipeline session of %zu threads", gpu_tids_.size());
  }

  // A refused setThreads leaves the previous session in place.
  bool try_threads(const std::vector<int32_t>& want, size_t count) {
    count = std::min(count, want.size());
    if (count == 0) return false;
    if (session_) {
      if (seams_.set_threads(session_, want.data(), count) != 0) return false;
    } else {
      const int64_t create_target =
          target_ns_ ? target_ns_ : (initial_target_ns_ ? initial_target_ns_ : kSecondNs / 60);
      session_ = seams_.create(manager_, want.data(), count, create_target);
      if (!session_) return false;
    }
    tids_.assign(want.begin(), want.begin() + count);
    std::sort(tids_.begin(), tids_.end());
    refused_ = false;
    if (count < want.size()) say_("the frame hint: the session takes %zu of the %zu threads", count, want.size());
    return true;
  }

  bool matches_current_session(const std::vector<int32_t>& eligible) const {
    if (!session_) return false;
    std::vector<int32_t> sorted = eligible;
    std::sort(sorted.begin(), sorted.end());
    return sorted == tids_;
  }

  void update_threads(int64_t now, std::vector<int32_t> all, const Thread* snapshot, int32_t self) {
    threads_at_ = now;
    if (all.empty()) return;
    const bool new_reporter = self != reporter_;
    reporter_ = self;
    const bool same_tids = (all == all_);
    const bool missing_session_reporter =
        same_tids && session_ && new_reporter && seams_.set_threads &&
        !std::binary_search(tids_.begin(), tids_.end(), self) &&
        std::binary_search(all.begin(), all.end(), self);
    const bool missing_gpu_reporter =
        same_tids && gpu_session_ && new_reporter && seams_.set_threads &&
        !std::binary_search(gpu_tids_.begin(), gpu_tids_.end(), self) &&
        std::binary_search(all.begin(), all.end(), self);
    const bool reporter_handoff = missing_session_reporter;
    const bool track_ticks = same_tids && session_ && (snapshot || seams_.thread_ticks);
    if (same_tids && !reporter_handoff && !missing_gpu_reporter && !track_ticks) return;
    const std::vector<int32_t> prev_all = all_;
    if (!same_tids) all_ = std::move(all);

    std::unordered_map<int32_t, uint64_t> next_ticks;
    bool saw_ticks = false, has_tick_source = false;
    std::vector<ClassifiedThread> classified =
        classify_eligible(all_, prev_all, snapshot, self, &next_ticks, &saw_ticks, &has_tick_source);
    struct CommitTicks {
      FrameHint* self;
      std::unordered_map<int32_t, uint64_t>* next;
      bool *saw, *tick_source;
      ~CommitTicks() {
        if (*saw) self->has_tick_baseline_ = true;
        if (*saw || (self->has_tick_baseline_ && *tick_source)) self->vgpu_ticks_ = std::move(*next);
      }
    } commit_ticks{this, &next_ticks, &saw_ticks, &has_tick_source};

    if (classified.empty()) return;
    std::vector<int32_t> eligible = extract_tids(classified);
    if (matches_current_session(eligible)) {
      update_gpu_session(classified);
      return;
    }
    size_t n = 0;
    std::vector<int32_t> ranked;
    if (same_tids) {
      // Keep an accepted smaller cap while TIDs stand; rotate on a new reporter handoff
      // (including equal-sized handoffs after a worker rename) or when active kVgpu overtakes idle.
      std::vector<int32_t> promoted_vgpu;
      if (reporter_handoff) {
        if (eligible.size() < tids_.size()) {
          update_gpu_session(classified);
          return;
        }
      } else {
        if (eligible.size() <= tids_.size()) {
          update_gpu_session(classified);
          return;
        }
        for (const ClassifiedThread& e : classified) {
          if (e.kind != ThreadKind::kVgpu || std::binary_search(tids_.begin(), tids_.end(), e.tid))
            continue;
          if (e.tick_delta >= kPromoteTickDelta ||
              (e.fresh_vgpu && (e.role == VgpuRole::kControl || e.role == VgpuRole::kLane)))
            promoted_vgpu.push_back(e.tid);
        }
        if (promoted_vgpu.empty()) {
          if (missing_gpu_reporter) update_gpu_session(classified);
          return;
        }
      }
      ranked = preferred(classified, tids_);
      n = std::min(tids_.size(), ranked.size());
      if (reporter_handoff) {
        if (matches_current_session({ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(n)})) {
          update_gpu_session(classified);
          return;
        }
      } else {
        // Only rotate if an independently promoted kVgpu worker actually enters the final capped
        // selection; otherwise activity below the cutoff would keep retrying a refused handoff.
        std::sort(promoted_vgpu.begin(), promoted_vgpu.end());
        const bool enters_cap = std::any_of(
            ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(n), [&](int32_t tid) {
              return std::binary_search(promoted_vgpu.begin(), promoted_vgpu.end(), tid);
            });
        if (!enters_cap) {
          if (missing_gpu_reporter) update_gpu_session(classified);
          return;
        }
      }
    } else if (session_ && eligible.size() > kMaxSessionThreads && tids_.size() == kMaxSessionThreads) {
      // Skip a Binder update or API 33 rebuild when only workers outside the cap changed.
      auto selected = preferred(classified, tids_);
      selected.resize(kMaxSessionThreads);
      if (matches_current_session(selected)) {
        update_gpu_session(classified);
        return;
      }
    }
    if (session_ && !seams_.set_threads) {
      seams_.close(session_);
      session_ = nullptr;
    }

    auto try_initial = [&](const std::vector<ClassifiedThread>& src_classified,
                           const std::vector<int32_t>& src, std::vector<int32_t>& ranked,
                           size_t& n) -> bool {
      ranked.clear();
      if (src.size() > kMaxSessionThreads) {
        ranked = preferred(src_classified, tids_);
        n = std::min(ranked.size(), kMaxSessionThreads);
        return try_threads(ranked, n);
      }
      n = src.size();
      return try_threads(src, n);
    };

    if (same_tids ? try_threads(ranked, n) : try_initial(classified, eligible, ranked, n)) {
      update_gpu_session(classified);
      return;
    }

    // A transient thread exit between /proc/self/task scan and create/setThreads can cause
    // EINVAL. Re-read live TIDs once and retry the filtered set before shrinking the session.
    auto fresh = seams_.threads();
    if (!fresh.empty() && fresh != all_) {
      all_ = std::move(fresh);
      classified =
          classify_eligible(all_, prev_all, nullptr, self, &next_ticks, &saw_ticks, &has_tick_source);
      if (classified.empty()) return;
      eligible = extract_tids(classified);
      if (matches_current_session(eligible) || try_initial(classified, eligible, ranked, n)) {
        update_gpu_session(classified);
        return;
      }
    } else if (same_tids && session_) {
      // Live TIDs did not change and the previous session is still intact: keep its
      // accepted size instead of halving down on a refused same-TID rotation or handoff.
      refused(n);
      return;
    }

    const size_t first = n;  // the largest count actually handed over, for the refusal line
    if (n > 1) {
      if (ranked.empty()) ranked = preferred(classified, tids_);
      if (!ranked.empty()) {
        n = std::min(n, ranked.size());
        const size_t cap = platform_limit();
        while (n > 1) {
          n = cap && cap < n ? cap : (n + 1) / 2;
          if (try_threads(ranked, std::min(n, ranked.size()))) {
            update_gpu_session(classified);
            return;
          }
        }
      }
    }
    if (!session_) tids_.clear();
    if (!session_ && hal_unsupported()) return;
    refused(first);
  }

  // Whether the refusal is the service's for every session (its HAL has none): then say so
  // once, and the frame hint is over for this process.
  bool hal_unsupported() {
    if (!seams_.preferred_rate || !manager_) return false;
    const int64_t rate = seams_.preferred_rate(manager_);
    if (rate >= 0) return false;
    unsupported_ = true;
    tids_.clear();
    say_("the frame hint: the power HAL has no hint sessions (preferred rate %lld); none is asked for again",
         static_cast<long long>(rate));
    return true;
  }

  // Forgets the threads iOS named that are gone: one whose name changed is gone, its id perhaps
  // another thread's.
  void prune_guests() {
    for (auto it = guests_.begin(); it != guests_.end();) {
      char comm[64] = {};
      if (!seams_.guest_comm(it->tid, comm) || it->comm != comm)
        it = guests_.erase(it);
      else
        ++it;
    }
  }

  // Whether a guest thread name matches SpringBoard (with or without /proc's trailing newline).
  static bool is_shell_guest(const std::string& comm) {
    return comm == "SpringBoard" || comm == "SpringBoard\n";
  }

  // The order the guest's session takes iOS's threads in where it takes fewer than all: the
  // compositor's, which every frame crosses; then at most one SpringBoard main thread (the
  // newest), which drives Dynamic Island, Home Screen and the app switcher; then all remaining
  // app threads by activity tier, newest first. Capping shell priority at one slot keeps at least 29 of
  // the 31 ADPF slots available to other apps.
  std::vector<int32_t> ranked_guests() const {
    std::vector<int32_t> ranked;
    ranked.reserve(guests_.size());
    for (auto it = guests_.rbegin(); it != guests_.rend(); ++it)
      if (it->tier == kGuestCompositor) ranked.push_back(it->tid);
    int32_t shell_tid = -1;
    for (auto it = guests_.rbegin(); it != guests_.rend(); ++it) {
      if (it->tier != kGuestCompositor && is_shell_guest(it->comm)) {
        shell_tid = it->tid;
        ranked.push_back(it->tid);
        break;
      }
    }
    for (uint8_t tier : {kGuestActive, kGuestApp})
      for (auto it = guests_.rbegin(); it != guests_.rend(); ++it)
        if (it->tier == tier && it->tid != shell_tid) ranked.push_back(it->tid);
    return ranked;
  }

  // The guest's session over the first `count` of `ranked`: the one there is with those threads
  // (setThreads), or a new one in its place. False where the service refuses, which leaves the
  // session there was as it was.
  bool try_guests(const std::vector<int32_t>& ranked, size_t count) {
    std::vector<int32_t> take(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(count));
    std::sort(take.begin(), take.end());
    if (guest_session_ && take == guest_tids_) return true;
    if (guest_session_ && seams_.set_threads) {
      if (seams_.set_threads(guest_session_, take.data(), take.size()) != 0) return false;
    } else {
      const int64_t target = guest_target_ns_     ? guest_target_ns_
                             : target_ns_         ? target_ns_
                             : initial_target_ns_ ? initial_target_ns_
                                                  : kSecondNs / 60;
      void* session = seams_.create(manager_, take.data(), take.size(), target);
      if (!session) return false;
      if (guest_session_) seams_.close(guest_session_);
      guest_session_ = session;
      guest_target_ns_ = guest_target_ns_ ? guest_target_ns_ : target_ns_;
    }
    guest_tids_ = std::move(take);
    guest_refused_ = false;
    if (count < ranked.size())
      say_("the frame hint: a session of %zu of iOS's %zu threads", count, ranked.size());
    else
      say_("the frame hint: a session of iOS's %zu threads", count);
    return true;
  }

  // The guest's session over the threads iOS named that still stand (add_guest). Like the
  // host's it is asked for only when those threads change, whatever came of asking the last
  // time, and here when their rank does: a session of fewer than all takes other threads once
  // one of them turns out to be the compositor's. It is the first kMaxSessionThreads of them in
  // rank, and after a refusal the advertised count if smaller, then halves down to one, for a
  // session there is as for a first. Refused down to one, the session there was stays.
  void update_guests(int64_t now) {
    guests_changed_ = false;
    guests_at_ = now;
    prune_guests();
    std::vector<int32_t> ranked = ranked_guests();
    if (ranked == guest_asked_) return;
    guest_asked_ = ranked;
    if (ranked.empty()) {
      if (guest_session_) seams_.close(guest_session_);
      guest_session_ = nullptr;
      guest_tids_.clear();
      return;
    }
    size_t n = std::min(ranked.size(), kMaxSessionThreads);
    if (try_guests(ranked, n)) return;

    // A transient guest exit between prune_guests() and create/setThreads can cause EINVAL.
    // Re-prune once and retry the surviving set before shrinking the session.
    prune_guests();
    std::vector<int32_t> fresh = ranked_guests();
    if (fresh != ranked) {
      const size_t fresh_n = std::min(fresh.size(), kMaxSessionThreads);
      const bool prefix_changed =
          fresh_n != n ||
          !std::equal(fresh.begin(), fresh.begin() + static_cast<std::ptrdiff_t>(fresh_n),
                      ranked.begin());
      ranked = std::move(fresh);
      guest_asked_ = ranked;
      if (ranked.empty()) {
        if (guest_session_) seams_.close(guest_session_);
        guest_session_ = nullptr;
        guest_tids_.clear();
        return;
      }
      n = fresh_n;
      if (prefix_changed && try_guests(ranked, n)) return;
    }

    const size_t first = n;  // the largest count handed over, for the refusal line
    const size_t cap = platform_limit();
    while (n > 1) {
      n = cap && cap < n ? cap : (n + 1) / 2;
      if (try_guests(ranked, n)) return;
    }
    if (!guest_refused_) say_("the frame hint: iOS's %zu threads were refused", first);
    guest_refused_ = true;
  }

  // The log's one line for a refused session, for as long as none is taken.
  void refused(size_t asked) {
    if (refused_) return;
    refused_ = true;
    say_("the frame hint: the session of %zu threads was refused", asked);
  }

  // Once a second while presents are reported: the confirmed draws' median and longest time from
  // swap to picture, the target, and how many presents timed out without a draw.
  void note(int64_t now, int64_t actual_ns, bool drawn) {
    if (drawn) {
      if (times_.size() < kTimes) times_.push_back(actual_ns);
    } else {
      ++timed_out_;
    }
    if (!since_) since_ = now;
    if (now - since_ < kSecondNs) return;
    const double seconds = (now - since_) / 1e9;
    if (!times_.empty()) {
      std::sort(times_.begin(), times_.end());
      say_("the frame hint: %zu frames in %.2f s took %.1f ms from swap to picture at the median (longest %.1f) "
           "against %.2f ms; %zu threads",
           times_.size(), seconds, times_[times_.size() / 2] / 1e6, times_.back() / 1e6,
           target_ns_ / 1e6, tids_.size() + guest_tids_.size());
    } else {
      say_("the frame hint: 0 frames drawn in %.2f s against %.2f ms; %zu threads", seconds,
           target_ns_ / 1e6, tids_.size() + guest_tids_.size());
    }
    if (timed_out_)
      say_("the frame hint: %zu presents timed out waiting for the window's draw in %.2f s",
           timed_out_, seconds);
    if (guest_samples_ || guest_errors_) {
      say_("guest work: %u samples, %u above copy, %lld us mean CPU, %u errors",
           guest_samples_, guest_bounds_,
           static_cast<long long>(guest_samples_ ? guest_cpu_ns_ / guest_samples_ / 1000 : 0), guest_errors_);
      guest_cpu_ns_ = guest_samples_ = guest_bounds_ = guest_errors_ = 0;
    }
    times_.clear();
    timed_out_ = 0;
    since_ = now;
  }

  void (*say_)(const char* fmt, ...);
  std::mutex lock_;  // all below
  Seams seams_;
  bool loaded_ = false, refused_ = false;
  bool unsupported_ = false;  // the power HAL has no hint sessions: nothing more is tried
  void* manager_ = nullptr;
  void* session_ = nullptr;
  void* gpu_session_ = nullptr;
  std::vector<int32_t> gpu_tids_;
  int64_t gpu_target_ns_ = 0;
  bool gpu_session_failed_ = false;
  int64_t last_gpu_ns_ = 0;
  int64_t last_gpu_at_ = -1;
  void* work_duration_ = nullptr;
  int report2_failures_ = 0;
  bool report2_disabled_ = false;
  std::vector<int32_t> tids_;  // the session's, sorted
  struct Guest {
    int32_t tid;
    std::string comm;  // as named: another name is another thread
    uint8_t tier;      // kGuestApp (0), kGuestActive (1), kGuestCompositor (2)
  };
  std::vector<Guest> guests_;         // iOS's threads that carry the frame, oldest named first
  bool guests_changed_ = false;       // named since the guest's session was last brought up to date
  int64_t guests_at_ = -1;            // when it was last brought up to date
  void* guest_session_ = nullptr;     // the session over them
  std::vector<int32_t> guest_tids_;   // its threads, sorted
  std::vector<int32_t> guest_asked_;  // those standing when it was last asked for, in rank
  int64_t guest_target_ns_ = 0;
  bool guest_refused_ = false;
  GuestWork guest_work_;
  int64_t guest_cpu_ns_ = 0;
  unsigned guest_samples_ = 0, guest_bounds_ = 0, guest_errors_ = 0;
  std::vector<int32_t> all_;   // this process's, as last read
  int32_t reporter_ = 0;  // last reporter observed at the normal scan interval
  std::vector<Thread> pending_;
  int64_t pending_at_ = -1;
  int64_t threads_at_ = -1;     // when they were last read
  int64_t last_report_at_ = -1;
  int64_t sparse_since_ = -1;
  int steady_half_rate_ = 0;
  int64_t initial_target_ns_ = 0;
  int64_t target_ns_ = 0;
  int64_t since_ = 0;
  std::vector<int64_t> times_;
  size_t timed_out_ = 0;
  std::unordered_map<int32_t, uint64_t> vgpu_ticks_;  // live kVgpu TIDs' last cumulative stat ticks
  bool has_tick_baseline_ = false;
};
