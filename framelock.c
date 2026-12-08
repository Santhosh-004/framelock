/*
 * framelock v3: a rock-solid Vulkan frame-time lock layer.
 *
 * Enabled only when FRAMELOCK=1 is set in the game's environment.
 *   FRAMELOCK_FPS=29.9994   target frame rate (unset/0 = measure only)
 *   FRAMELOCK_MODE=auto     (default; "wait" is accepted as an alias)
 *                           Paces on the game's frame-release sync thread with
 *                           zero Vulkan queue locks held:
 *                             - vkWaitForPresent2KHR / vkWaitForPresentKHR
 *                               (VKD3D-Proton & DXVK with VSync ON)
 *                             - vkWaitSemaphores / vkWaitSemaphoresKHR on
 *                               VKD3D-Proton's post-present completion timeline
 *                               semaphore (VKD3D-Proton with VSync OFF!)
 *                           Seamlessly falls back to "before" vkQueuePresentKHR
 *                           for games/paths that use neither, and switches back
 *                           immediately if sync-thread waits resume (e.g. after
 *                           toggling VSync or a loading screen).
 *                 =before   always wait right before vkQueuePresentKHR
 *                 =after    present immediately, then wait
 *   FRAMELOCK_SPIN_US=1500  busy-wait window before each deadline (0-8000)
 *   FRAMELOCK_LOG=/path     log file (default: framelock.log next to this .so)
 *
 * Every 10 s it logs both the lock pacing schedule and the actual present cadence.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <libgen.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "limiter.h"

#define EXPORT __attribute__((visibility("default")))
#define MAX_OBJS 64
#define FALLBACK_MIN_PRESENTS 30
#define FALLBACK_GAP_PRESENTS 15

enum { MODE_AUTO = 0, MODE_BEFORE, MODE_AFTER };
static const char *const mode_names[] = { "auto", "before", "after" };

enum {
    SRC_NONE = 0,
    SRC_WAIT_PRESENT2,
    SRC_WAIT_PRESENT,
    SRC_COMPLETE_SEM,
    SRC_PRESENT_BEFORE,
    SRC_PRESENT_AFTER,
};

typedef struct {
    void *key;
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkDestroyInstance destroy;
} fl_inst;

typedef struct {
    int refcount;
    void *key;
    VkDevice handle;

    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyDevice destroy;
    PFN_vkCreateSwapchainKHR create_swapchain;
    PFN_vkDestroySwapchainKHR destroy_swapchain;
    PFN_vkQueuePresentKHR present;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkQueueSubmit2 queue_submit2;
    PFN_vkQueueSubmit2KHR queue_submit2_khr;
    PFN_vkWaitSemaphores wait_semaphores;
    PFN_vkWaitSemaphoresKHR wait_semaphores_khr;
    PFN_vkDestroySemaphore destroy_semaphore;
    PFN_vkWaitForPresentKHR wait_present;
    PFN_vkWaitForPresent2KHR wait_present2;

    pthread_mutex_t lock; /* short lock only; NEVER held across sleep/driver/IO */
    fl_limiter lim;
    fl_limiter present_meter;

    uint64_t presents;
    uint64_t last_sync_wait_present;
    uint64_t last_wait_present_id;
    uint64_t last_paced_sem_val;
    int active_source;

    /* VKD3D-Proton VSync-OFF completion timeline semaphore tracking */
    int post_present_pending; /* accessed atomically on fast path */
    VkQueue last_present_queue;
    pthread_t last_present_tid;
    int has_present_tid;

    VkSemaphore cand_sem;
    uint64_t cand_val;
    int cand_streak;

    VkSemaphore complete_sem; /* accessed atomically on fast path */
    pthread_t sync_tid;
    int sync_tid_set;
    pthread_t sync_cand_tid;
    int sync_cand_streak;
} fl_dev;

static pthread_mutex_t g_obj_lock = PTHREAD_MUTEX_INITIALIZER;
static fl_inst g_inst[MAX_OBJS];
static fl_dev *g_dev[MAX_OBJS];

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_proc_name[64];
static struct {
    double fps;
    long spin_us;
    int mode;
    FILE *log;
} g_cfg;

static inline void *key_of(const void *dispatchable) { return *(void *const *)dispatchable; }

/* ---------- logging ---------- */

static const char *present_mode_name(VkPresentModeKHR m)
{
    switch (m) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX";
    case VK_PRESENT_MODE_FIFO_KHR: return "FIFO";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
#ifdef VK_PRESENT_MODE_FIFO_LATEST_READY_KHR
    case VK_PRESENT_MODE_FIFO_LATEST_READY_KHR: return "FIFO_LATEST_READY";
#endif
    default: return "OTHER";
    }
}

static void init_proc_name(void)
{
    const char *p = program_invocation_short_name;
    if (p && *p) {
        snprintf(g_proc_name, sizeof g_proc_name, "%s", p);
        return;
    }
    FILE *f = fopen("/proc/self/comm", "r");
    if (f) {
        if (fgets(g_proc_name, sizeof g_proc_name, f)) {
            size_t len = strlen(g_proc_name);
            while (len > 0 && (g_proc_name[len - 1] == '\n' || g_proc_name[len - 1] == '\r'))
                g_proc_name[--len] = '\0';
        }
        fclose(f);
    }
    if (!g_proc_name[0]) snprintf(g_proc_name, sizeof g_proc_name, "pid");
}

static void fl_log(int also_stderr, const char *fmt, ...)
{
    char msg[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);

    pthread_mutex_lock(&g_log_lock);
    if (g_cfg.log) {
        fprintf(g_cfg.log, "%s [%d %s] %s\n", ts, (int)getpid(), g_proc_name, msg);
        fflush(g_cfg.log);
    }
    if (also_stderr || !g_cfg.log)
        fprintf(stderr, "framelock: %s\n", msg);
    pthread_mutex_unlock(&g_log_lock);
}

static void init_once(void)
{
    init_proc_name();

    const char *s = getenv("FRAMELOCK_FPS");
    g_cfg.fps = s ? strtod(s, NULL) : 0.0;
    if (!(g_cfg.fps > 0.0 && g_cfg.fps <= 1000.0)) g_cfg.fps = 0.0;

    s = getenv("FRAMELOCK_MODE");
    g_cfg.mode = MODE_AUTO;
    if (s && !strcmp(s, "before")) g_cfg.mode = MODE_BEFORE;
    if (s && !strcmp(s, "after")) g_cfg.mode = MODE_AFTER;
    /* "auto" and "wait" both select MODE_AUTO */

    s = getenv("FRAMELOCK_SPIN_US");
    g_cfg.spin_us = s ? strtol(s, NULL, 10) : 1500;
    if (g_cfg.spin_us < 0) g_cfg.spin_us = 0;
    if (g_cfg.spin_us > 8000) g_cfg.spin_us = 8000;

    char path[4096];
    s = getenv("FRAMELOCK_LOG");
    if (s && *s) {
        snprintf(path, sizeof path, "%s", s);
    } else {
        Dl_info info;
        path[0] = 0;
        if (dladdr((void *)init_once, &info) && info.dli_fname) {
            char tmp[4096];
            snprintf(tmp, sizeof tmp, "%s", info.dli_fname);
            snprintf(path, sizeof path, "%s/framelock.log", dirname(tmp));
        }
    }
    if (path[0]) g_cfg.log = fopen(path, "a");

    if (g_cfg.fps > 0.0)
        fl_log(1, "v3 active: lock=%.4f fps (%.4f ms) mode=%s spin=%ldus log=%s", g_cfg.fps,
               1000.0 / g_cfg.fps, mode_names[g_cfg.mode], g_cfg.spin_us,
               g_cfg.log ? path : "stderr");
    else
        fl_log(1, "v3 active: measure only (FRAMELOCK_FPS not set) log=%s",
               g_cfg.log ? path : "stderr");
}

/* ---------- object tracking (refcounted devices) ---------- */

static fl_inst *find_inst(void *key)
{
    for (int i = 0; i < MAX_OBJS; i++)
        if (g_inst[i].key == key) return &g_inst[i];
    return NULL;
}

static fl_dev *acquire_dev(const void *dispatchable)
{
    if (!dispatchable) return NULL;
    void *k = key_of(dispatchable);
    fl_dev *found = NULL;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_OBJS; i++) {
        if (g_dev[i] && g_dev[i]->key == k) {
            found = g_dev[i];
            __atomic_add_fetch(&found->refcount, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return found;
}

static void release_dev(fl_dev *d)
{
    if (!d) return;
    if (__atomic_sub_fetch(&d->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_mutex_destroy(&d->lock);
        free(d);
    }
}

/* ---------- pacing ---------- */

static void set_low_timer_slack(void)
{
    static __thread int done;
    if (!done) {
        prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
        done = 1;
    }
}

/*
 * Lock-free two-phase pacing: d->lock is held ONLY for nanosecond arithmetic,
 * NEVER while sleeping and NEVER during log I/O.
 */
static void pace_dev(fl_dev *d)
{
    char line[640];
    int have = 0;
    set_low_timer_slack();

    int64_t arrival = fl_now();
    int64_t margin = 0, overshoot = 0;

    pthread_mutex_lock(&d->lock);
    int64_t deadline = fl_tick_begin(&d->lim, arrival, &margin);
    pthread_mutex_unlock(&d->lock);

    int64_t release = arrival;
    if (deadline > 0) {
        fl_wait_until(deadline, margin, &overshoot);
        release = fl_now();
    }

    pthread_mutex_lock(&d->lock);
    fl_tick_end(&d->lim, arrival, deadline, release, overshoot);
    have = fl_stats_line(&d->lim, "lock   ", line, sizeof line);
    pthread_mutex_unlock(&d->lock);

    if (have) fl_log(0, "%s", line);
}

/* ---------- post-present timeline semaphore detection (VKD3D VSync OFF) ---------- */

static void note_post_present_submit(fl_dev *d, VkQueue queue, VkSemaphore sem, uint64_t val)
{
    int confirmed_now = 0;

    pthread_mutex_lock(&d->lock);
    if (__atomic_load_n(&d->post_present_pending, __ATOMIC_RELAXED) &&
        queue == d->last_present_queue &&
        d->has_present_tid && pthread_equal(pthread_self(), d->last_present_tid)) {
        __atomic_store_n(&d->post_present_pending, 0, __ATOMIC_RELEASE);

        if (sem != VK_NULL_HANDLE && val > 0) {
            if (sem == d->cand_sem && val == d->cand_val + 1) {
                d->cand_streak++;
                d->cand_val = val;
                if (d->cand_streak >= 2 &&
                    __atomic_load_n(&d->complete_sem, __ATOMIC_RELAXED) != sem) {
                    __atomic_store_n(&d->complete_sem, sem, __ATOMIC_RELEASE);
                    d->last_paced_sem_val = 0;
                    d->sync_tid_set = 0;
                    d->sync_cand_streak = 0;
                    confirmed_now = 1;
                }
            } else if (sem != d->cand_sem || val <= d->cand_val) {
                d->cand_sem = sem;
                d->cand_val = val;
                d->cand_streak = 1;
            } else {
                d->cand_val = val;
                d->cand_streak = 1;
            }
        }
    }
    pthread_mutex_unlock(&d->lock);

    if (confirmed_now)
        fl_log(1, "detected swapchain completion timeline semaphore (%p, val=%llu)",
               (void *)(uintptr_t)sem, (unsigned long long)val);
}

static void inspect_submit2(fl_dev *d, VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits)
{
    if (!__atomic_load_n(&d->post_present_pending, __ATOMIC_ACQUIRE)) return;

    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t val = 0;
    if (submitCount == 1 && pSubmits &&
        pSubmits[0].commandBufferInfoCount == 0 &&
        pSubmits[0].waitSemaphoreInfoCount == 0 &&
        pSubmits[0].signalSemaphoreInfoCount == 1 &&
        pSubmits[0].pSignalSemaphoreInfos &&
        pSubmits[0].pSignalSemaphoreInfos[0].value > 0) {
        sem = pSubmits[0].pSignalSemaphoreInfos[0].semaphore;
        val = pSubmits[0].pSignalSemaphoreInfos[0].value;
    }
    note_post_present_submit(d, queue, sem, val);
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_QueueSubmit2(VkQueue queue, uint32_t submitCount,
                                                      const VkSubmitInfo2 *pSubmits, VkFence fence)
{
    fl_dev *d = acquire_dev(queue);
    if (!d || !d->queue_submit2) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    inspect_submit2(d, queue, submitCount, pSubmits);
    VkResult r = d->queue_submit2(queue, submitCount, pSubmits, fence);
    release_dev(d);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_QueueSubmit2KHR(VkQueue queue, uint32_t submitCount,
                                                         const VkSubmitInfo2 *pSubmits, VkFence fence)
{
    fl_dev *d = acquire_dev(queue);
    if (!d || !d->queue_submit2_khr) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    inspect_submit2(d, queue, submitCount, pSubmits);
    VkResult r = d->queue_submit2_khr(queue, submitCount, pSubmits, fence);
    release_dev(d);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_QueueSubmit(VkQueue queue, uint32_t submitCount,
                                                     const VkSubmitInfo *pSubmits, VkFence fence)
{
    fl_dev *d = acquire_dev(queue);
    if (!d || !d->queue_submit) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    if (__atomic_load_n(&d->post_present_pending, __ATOMIC_ACQUIRE)) {
        VkSemaphore sem = VK_NULL_HANDLE;
        uint64_t val = 0;
        if (submitCount == 1 && pSubmits &&
            pSubmits[0].commandBufferCount == 0 &&
            pSubmits[0].waitSemaphoreCount == 0 &&
            pSubmits[0].signalSemaphoreCount == 1 &&
            pSubmits[0].pSignalSemaphores) {
            const VkBaseInStructure *ext = (const VkBaseInStructure *)pSubmits[0].pNext;
            while (ext) {
                if (ext->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                    const VkTimelineSemaphoreSubmitInfo *tl = (const VkTimelineSemaphoreSubmitInfo *)ext;
                    if (tl->signalSemaphoreValueCount >= 1 && tl->pSignalSemaphoreValues &&
                        tl->pSignalSemaphoreValues[0] > 0) {
                        sem = pSubmits[0].pSignalSemaphores[0];
                        val = tl->pSignalSemaphoreValues[0];
                    }
                    break;
                }
                ext = ext->pNext;
            }
        }
        note_post_present_submit(d, queue, sem, val);
    }
    VkResult r = d->queue_submit(queue, submitCount, pSubmits, fence);
    release_dev(d);
    return r;
}

/* ---------- wait hooks (sync thread: zero queue lock held!) ---------- */

static void after_wait_semaphores(fl_dev *d, VkResult r, const VkSemaphoreWaitInfo *info,
                                  uint64_t timeout, const char *fn)
{
    if (r != VK_SUCCESS || !info || timeout == 0 || info->semaphoreCount != 1 ||
        !info->pSemaphores || !info->pValues)
        return;

    VkSemaphore sem = info->pSemaphores[0];
    if (__atomic_load_n(&d->complete_sem, __ATOMIC_ACQUIRE) != sem) return;

    uint64_t val = info->pValues[0];
    int should_pace = 0;
    int switched = 0;

    pthread_mutex_lock(&d->lock);
    if (g_cfg.mode == MODE_AUTO &&
        __atomic_load_n(&d->complete_sem, __ATOMIC_RELAXED) == sem &&
        !(d->has_present_tid && pthread_equal(pthread_self(), d->last_present_tid))) {
        pthread_t self = pthread_self();
        int is_sync_thread = d->sync_tid_set && pthread_equal(self, d->sync_tid);
        if (!is_sync_thread) {
            if (d->sync_cand_streak > 0 && pthread_equal(self, d->sync_cand_tid)) {
                d->sync_cand_streak++;
            } else {
                d->sync_cand_tid = self;
                d->sync_cand_streak = 1;
            }
            /* Adopt once a thread waits consecutively (ignores one-shot main-thread drains). */
            if (d->sync_cand_streak >= 2) {
                d->sync_tid = self;
                d->sync_tid_set = 1;
                is_sync_thread = 1;
            }
        }
        if (is_sync_thread && val > d->last_paced_sem_val) {
            d->last_paced_sem_val = val;
            d->last_sync_wait_present = d->presents;
            if (d->active_source != SRC_COMPLETE_SEM) {
                d->active_source = SRC_COMPLETE_SEM;
                fl_reset_grid(&d->lim);
                switched = 1;
            }
            should_pace = 1;
        }
    }
    pthread_mutex_unlock(&d->lock);

    if (switched)
        fl_log(1, "pacing at %s (swapchain sync thread, zero queue-lock)", fn);
    if (should_pace)
        pace_dev(d);
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_WaitSemaphores(VkDevice dev, const VkSemaphoreWaitInfo *info,
                                                        uint64_t timeout)
{
    fl_dev *d = acquire_dev(dev);
    if (!d || !d->wait_semaphores) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult r = d->wait_semaphores(dev, info, timeout);
    after_wait_semaphores(d, r, info, timeout, "vkWaitSemaphores");
    release_dev(d);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_WaitSemaphoresKHR(VkDevice dev, const VkSemaphoreWaitInfo *info,
                                                           uint64_t timeout)
{
    fl_dev *d = acquire_dev(dev);
    if (!d || !d->wait_semaphores_khr) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult r = d->wait_semaphores_khr(dev, info, timeout);
    after_wait_semaphores(d, r, info, timeout, "vkWaitSemaphoresKHR");
    release_dev(d);
    return r;
}

static void after_present_wait(fl_dev *d, VkResult r, uint64_t present_id, uint64_t timeout,
                               int src, const char *fn)
{
    if (!((r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && timeout > 0)) return;

    int should_pace = 0;
    int switched = 0;

    pthread_mutex_lock(&d->lock);
    if (g_cfg.mode == MODE_AUTO && present_id != d->last_wait_present_id) {
        d->last_wait_present_id = present_id;
        d->last_sync_wait_present = d->presents;
        if (d->active_source != src) {
            d->active_source = src;
            fl_reset_grid(&d->lim);
            switched = 1;
        }
        should_pace = 1;
    }
    pthread_mutex_unlock(&d->lock);

    if (switched)
        fl_log(1, "pacing at %s (present-wait sync thread, zero queue-lock)", fn);
    if (should_pace)
        pace_dev(d);
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_WaitForPresentKHR(VkDevice dev, VkSwapchainKHR swapchain,
                                                           uint64_t present_id, uint64_t timeout)
{
    fl_dev *d = acquire_dev(dev);
    if (!d || !d->wait_present) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult r = d->wait_present(dev, swapchain, present_id, timeout);
    after_present_wait(d, r, present_id, timeout, SRC_WAIT_PRESENT, "vkWaitForPresentKHR");
    release_dev(d);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_WaitForPresent2KHR(VkDevice dev, VkSwapchainKHR swapchain,
                                                            const VkPresentWait2InfoKHR *info)
{
    fl_dev *d = acquire_dev(dev);
    if (!d || !d->wait_present2) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult r = d->wait_present2(dev, swapchain, info);
    if (info)
        after_present_wait(d, r, info->presentId, info->timeout, SRC_WAIT_PRESENT2,
                           "vkWaitForPresent2KHR");
    release_dev(d);
    return r;
}

/* ---------- swapchain & present ---------- */

static VKAPI_ATTR VkResult VKAPI_CALL fl_CreateSwapchainKHR(VkDevice dev,
                                                            const VkSwapchainCreateInfoKHR *ci,
                                                            const VkAllocationCallbacks *alloc,
                                                            VkSwapchainKHR *out)
{
    fl_dev *d = acquire_dev(dev);
    if (!d || !d->create_swapchain) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult r = d->create_swapchain(dev, ci, alloc, out);
    if (r == VK_SUCCESS && ci) {
        fl_log(0, "swapchain created: %ux%u images=%u mode=%s flags=0x%x",
               ci->imageExtent.width, ci->imageExtent.height, ci->minImageCount,
               present_mode_name(ci->presentMode), (unsigned)ci->flags);
    }
    release_dev(d);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL fl_DestroySwapchainKHR(VkDevice dev, VkSwapchainKHR swapchain,
                                                         const VkAllocationCallbacks *alloc)
{
    fl_dev *d = acquire_dev(dev);
    if (!d) return;
    if (swapchain != VK_NULL_HANDLE) {
        pthread_mutex_lock(&d->lock);
        d->last_wait_present_id = 0;
        pthread_mutex_unlock(&d->lock);
    }
    if (d->destroy_swapchain) d->destroy_swapchain(dev, swapchain, alloc);
    release_dev(d);
}

static VKAPI_ATTR void VKAPI_CALL fl_DestroySemaphore(VkDevice dev, VkSemaphore sem,
                                                      const VkAllocationCallbacks *alloc)
{
    fl_dev *d = acquire_dev(dev);
    if (!d) return;
    if (sem != VK_NULL_HANDLE) {
        if (__atomic_load_n(&d->complete_sem, __ATOMIC_RELAXED) == sem ||
            d->cand_sem == sem) {
            pthread_mutex_lock(&d->lock);
            if (__atomic_load_n(&d->complete_sem, __ATOMIC_RELAXED) == sem) {
                __atomic_store_n(&d->complete_sem, VK_NULL_HANDLE, __ATOMIC_RELEASE);
                d->last_paced_sem_val = 0;
                d->sync_tid_set = 0;
                d->sync_cand_streak = 0;
            }
            if (d->cand_sem == sem) {
                d->cand_sem = VK_NULL_HANDLE;
                d->cand_val = 0;
                d->cand_streak = 0;
            }
            pthread_mutex_unlock(&d->lock);
        }
    }
    if (d->destroy_semaphore) d->destroy_semaphore(dev, sem, alloc);
    release_dev(d);
}

static VKAPI_ATTR VkResult VKAPI_CALL fl_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info)
{
    fl_dev *d = acquire_dev(queue);
    if (!d || !d->present) {
        release_dev(d);
        return VK_ERROR_DEVICE_LOST;
    }

    int do_before = 0, do_after = 0;
    int log_fallback = 0, log_forced = 0;

    pthread_mutex_lock(&d->lock);
    d->presents++;
    d->last_present_queue = queue;
    d->last_present_tid = pthread_self();
    d->has_present_tid = 1;

    if (g_cfg.mode == MODE_BEFORE) {
        do_before = 1;
        if (d->active_source != SRC_PRESENT_BEFORE) {
            d->active_source = SRC_PRESENT_BEFORE;
            log_forced = 1;
        }
    } else if (g_cfg.mode == MODE_AFTER) {
        do_after = 1;
        if (d->active_source != SRC_PRESENT_AFTER) {
            d->active_source = SRC_PRESENT_AFTER;
            log_forced = 2;
        }
    } else {
        /* MODE_AUTO: only pace here if no sync-thread wait has fired recently. */
        if (d->presents >= FALLBACK_MIN_PRESENTS &&
            d->presents - d->last_sync_wait_present > FALLBACK_GAP_PRESENTS) {
            do_before = 1;
            if (d->active_source != SRC_PRESENT_BEFORE) {
                d->active_source = SRC_PRESENT_BEFORE;
                fl_reset_grid(&d->lim);
                log_fallback = 1;
            }
        }
    }
    pthread_mutex_unlock(&d->lock);

    if (log_fallback)
        fl_log(1, "no sync-thread wait detected; pacing before vkQueuePresentKHR");
    else if (log_forced == 1)
        fl_log(1, "pacing before vkQueuePresentKHR (mode=before)");
    else if (log_forced == 2)
        fl_log(1, "pacing after vkQueuePresentKHR (mode=after)");

    if (do_before) pace_dev(d);

    VkResult r = d->present(queue, info);

    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
        __atomic_store_n(&d->post_present_pending, 1, __ATOMIC_RELEASE);

    if (do_after) pace_dev(d);

    char line[640];
    int64_t now = fl_now();
    pthread_mutex_lock(&d->lock);
    fl_account(&d->present_meter, now, now);
    int have = fl_stats_line(&d->present_meter, "present", line, sizeof line);
    pthread_mutex_unlock(&d->lock);

    if (have) fl_log(0, "%s", line);
    release_dev(d);
    return r;
}

/* ---------- instance ---------- */

static VKAPI_ATTR VkResult VKAPI_CALL fl_CreateInstance(const VkInstanceCreateInfo *ci,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkInstance *out)
{
    pthread_once(&g_once, init_once);

    VkLayerInstanceCreateInfo *chain = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                      chain->function == VK_LAYER_LINK_INFO))
        chain = (VkLayerInstanceCreateInfo *)chain->pNext;
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(ci, alloc, out);
    if (r != VK_SUCCESS) return r;

    pthread_mutex_lock(&g_obj_lock);
    fl_inst *slot = find_inst(NULL);
    if (slot) {
        slot->key = key_of(*out);
        slot->handle = *out;
        slot->gipa = gipa;
        slot->destroy = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
    }
    pthread_mutex_unlock(&g_obj_lock);
    if (!slot) fl_log(1, "too many instances, not tracking one");
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL fl_DestroyInstance(VkInstance inst, const VkAllocationCallbacks *alloc)
{
    if (!inst) return;
    pthread_mutex_lock(&g_obj_lock);
    fl_inst *d = find_inst(key_of(inst));
    PFN_vkDestroyInstance destroy = d ? d->destroy : NULL;
    if (d) memset(d, 0, sizeof *d);
    pthread_mutex_unlock(&g_obj_lock);
    if (destroy) destroy(inst, alloc);
}

/* ---------- device ---------- */

static VKAPI_ATTR VkResult VKAPI_CALL fl_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
                                                      const VkAllocationCallbacks *alloc, VkDevice *out)
{
    VkLayerDeviceCreateInfo *chain = (VkLayerDeviceCreateInfo *)ci->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                      chain->function == VK_LAYER_LINK_INFO))
        chain = (VkLayerDeviceCreateInfo *)chain->pNext;
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    pthread_mutex_lock(&g_obj_lock);
    fl_inst *inst = find_inst(key_of(phys));
    VkInstance inst_handle = inst ? inst->handle : VK_NULL_HANDLE;
    pthread_mutex_unlock(&g_obj_lock);

    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(inst_handle, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(phys, ci, alloc, out);
    if (r != VK_SUCCESS) return r;

    fl_dev *d = (fl_dev *)calloc(1, sizeof *d);
    if (!d) {
        fl_log(1, "out of memory tracking device");
        return VK_SUCCESS;
    }
    d->refcount = 1;
    d->key = key_of(*out);
    d->handle = *out;
    d->gdpa = gdpa;
    d->destroy = (PFN_vkDestroyDevice)gdpa(*out, "vkDestroyDevice");
    d->create_swapchain = (PFN_vkCreateSwapchainKHR)gdpa(*out, "vkCreateSwapchainKHR");
    d->destroy_swapchain = (PFN_vkDestroySwapchainKHR)gdpa(*out, "vkDestroySwapchainKHR");
    d->present = (PFN_vkQueuePresentKHR)gdpa(*out, "vkQueuePresentKHR");
    d->queue_submit = (PFN_vkQueueSubmit)gdpa(*out, "vkQueueSubmit");
    d->queue_submit2 = (PFN_vkQueueSubmit2)gdpa(*out, "vkQueueSubmit2");
    d->queue_submit2_khr = (PFN_vkQueueSubmit2KHR)gdpa(*out, "vkQueueSubmit2KHR");
    d->wait_semaphores = (PFN_vkWaitSemaphores)gdpa(*out, "vkWaitSemaphores");
    d->wait_semaphores_khr = (PFN_vkWaitSemaphoresKHR)gdpa(*out, "vkWaitSemaphoresKHR");
    d->destroy_semaphore = (PFN_vkDestroySemaphore)gdpa(*out, "vkDestroySemaphore");
    d->wait_present = (PFN_vkWaitForPresentKHR)gdpa(*out, "vkWaitForPresentKHR");
    d->wait_present2 = (PFN_vkWaitForPresent2KHR)gdpa(*out, "vkWaitForPresent2KHR");

    pthread_mutex_init(&d->lock, NULL);
    fl_init(&d->lim, g_cfg.fps, (int64_t)g_cfg.spin_us * 1000LL);
    fl_init_meter(&d->present_meter, g_cfg.fps);

    int placed = 0;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_OBJS; i++) {
        if (!g_dev[i]) {
            g_dev[i] = d;
            placed = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);

    if (!placed) {
        fl_log(1, "too many devices, not tracking one");
        release_dev(d);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL fl_DestroyDevice(VkDevice dev, const VkAllocationCallbacks *alloc)
{
    if (!dev) return;
    void *k = key_of(dev);
    fl_dev *found = NULL;

    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_OBJS; i++) {
        if (g_dev[i] && g_dev[i]->key == k) {
            found = g_dev[i];
            g_dev[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);

    if (found) {
        if (found->destroy) found->destroy(dev, alloc);
        release_dev(found);
    }
}

/* ---------- dispatch ---------- */

static PFN_vkVoidFunction our_device_proc(const char *name)
{
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)fl_DestroyDevice;
    if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)fl_CreateSwapchainKHR;
    if (!strcmp(name, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)fl_DestroySwapchainKHR;
    if (!strcmp(name, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)fl_QueuePresentKHR;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)fl_QueueSubmit;
    if (!strcmp(name, "vkQueueSubmit2")) return (PFN_vkVoidFunction)fl_QueueSubmit2;
    if (!strcmp(name, "vkQueueSubmit2KHR")) return (PFN_vkVoidFunction)fl_QueueSubmit2KHR;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)fl_WaitSemaphores;
    if (!strcmp(name, "vkWaitSemaphoresKHR")) return (PFN_vkVoidFunction)fl_WaitSemaphoresKHR;
    if (!strcmp(name, "vkDestroySemaphore")) return (PFN_vkVoidFunction)fl_DestroySemaphore;
    if (!strcmp(name, "vkWaitForPresentKHR")) return (PFN_vkVoidFunction)fl_WaitForPresentKHR;
    if (!strcmp(name, "vkWaitForPresent2KHR")) return (PFN_vkVoidFunction)fl_WaitForPresent2KHR;
    return NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL framelock_GetDeviceProcAddr(VkDevice dev, const char *name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)framelock_GetDeviceProcAddr;
    if (!dev) return NULL;
    fl_dev *d = acquire_dev(dev);
    if (!d) return NULL;
    PFN_vkVoidFunction next = d->gdpa ? d->gdpa(dev, name) : NULL;
    release_dev(d);
    if (!next) return NULL; /* not enabled on this device: don't pretend it is */
    PFN_vkVoidFunction ours = our_device_proc(name);
    return ours ? ours : next;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL framelock_GetInstanceProcAddr(VkInstance inst, const char *name)
{
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)framelock_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)fl_CreateInstance;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)framelock_GetDeviceProcAddr;
    if (!inst) return NULL;

    pthread_mutex_lock(&g_obj_lock);
    fl_inst *d = find_inst(key_of(inst));
    PFN_vkGetInstanceProcAddr gipa = d ? d->gipa : NULL;
    pthread_mutex_unlock(&g_obj_lock);
    if (!gipa) return NULL;

    PFN_vkVoidFunction next = gipa(inst, name);
    if (!next) return NULL;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)fl_DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)fl_CreateDevice;
    PFN_vkVoidFunction ours = our_device_proc(name);
    return ours ? ours : next;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL framelock_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *p)
{
    if (!p || p->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (p->loaderLayerInterfaceVersion > 2) p->loaderLayerInterfaceVersion = 2;
    p->pfnGetInstanceProcAddr = framelock_GetInstanceProcAddr;
    p->pfnGetDeviceProcAddr = framelock_GetDeviceProcAddr;
    p->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
