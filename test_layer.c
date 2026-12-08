/*
 * End-to-end Vulkan layer integration test for libframelock.so (v3).
 *
 * Loads ./libframelock.so via dlopen and drives it with a mock Vulkan ICD
 * chain to verify:
 *  1. VKD3D-Proton VSync-OFF path: vkQueuePresentKHR + vkQueueSubmit2(timeline)
 *     + vkWaitSemaphores on a separate sync thread.
 *     - Proves vkQueuePresentKHR NEVER blocks (zero queue-lock starvation).
 *     - Proves vkWaitSemaphores paces accurately on the sync thread.
 *     - Proves one-shot drain waits on a 3rd thread are ignored.
 *  2. Dynamic VSync toggle: vkWaitForPresent2KHR <-> vkWaitSemaphores.
 *  3. Semaphore & swapchain teardown + recreation re-detection.
 *  4. Automatic fallback to before-present pacing for games without sync waits.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#define TARGET_FPS 60.0
#define TARGET_MS (1000.0 / TARGET_FPS)

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Mock dispatchable Vulkan handles (first pointer = dispatch key). */
typedef struct { void *loader_magic; } mock_handle;
static mock_handle g_mock_inst_obj = { (void *)0x1111 };
static mock_handle g_mock_phys_obj = { (void *)0x1111 }; /* shares instance key */
static mock_handle g_mock_dev_obj  = { (void *)0x2222 };
static mock_handle g_mock_q_obj    = { (void *)0x2222 }; /* shares device key */

/* Mock ICD functions */
static VKAPI_ATTR VkResult VKAPI_CALL icd_CreateInstance(
    const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out)
{
    (void)ci; (void)a;
    *out = (VkInstance)&g_mock_inst_obj;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL icd_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{ (void)i; (void)a; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_CreateDevice(
    VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out)
{
    (void)p; (void)ci; (void)a;
    *out = (VkDevice)&g_mock_dev_obj;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL icd_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{ (void)d; (void)a; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_CreateSwapchainKHR(
    VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *out)
{
    (void)d; (void)ci; (void)a;
    *out = (VkSwapchainKHR)(uintptr_t)0x5001;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL icd_DestroySwapchainKHR(
    VkDevice d, VkSwapchainKHR s, const VkAllocationCallbacks *a)
{ (void)d; (void)s; (void)a; }

static VKAPI_ATTR void VKAPI_CALL icd_DestroySemaphore(
    VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a)
{ (void)d; (void)s; (void)a; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_QueuePresentKHR(VkQueue q, const VkPresentInfoKHR *info)
{ (void)q; (void)info; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_QueueSubmit(
    VkQueue q, uint32_t c, const VkSubmitInfo *s, VkFence f)
{ (void)q; (void)c; (void)s; (void)f; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_QueueSubmit2(
    VkQueue q, uint32_t c, const VkSubmitInfo2 *s, VkFence f)
{ (void)q; (void)c; (void)s; (void)f; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_WaitSemaphores(
    VkDevice d, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{ (void)d; (void)info; (void)timeout; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_WaitForPresentKHR(
    VkDevice d, VkSwapchainKHR s, uint64_t id, uint64_t timeout)
{ (void)d; (void)s; (void)id; (void)timeout; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL icd_WaitForPresent2KHR(
    VkDevice d, VkSwapchainKHR s, const VkPresentWait2InfoKHR *info)
{ (void)d; (void)s; (void)info; return VK_SUCCESS; }

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL icd_gdpa(VkDevice d, const char *name)
{
    (void)d;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)icd_DestroyDevice;
    if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)icd_CreateSwapchainKHR;
    if (!strcmp(name, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)icd_DestroySwapchainKHR;
    if (!strcmp(name, "vkDestroySemaphore")) return (PFN_vkVoidFunction)icd_DestroySemaphore;
    if (!strcmp(name, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)icd_QueuePresentKHR;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)icd_QueueSubmit;
    if (!strcmp(name, "vkQueueSubmit2")) return (PFN_vkVoidFunction)icd_QueueSubmit2;
    if (!strcmp(name, "vkQueueSubmit2KHR")) return (PFN_vkVoidFunction)icd_QueueSubmit2;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)icd_WaitSemaphores;
    if (!strcmp(name, "vkWaitSemaphoresKHR")) return (PFN_vkVoidFunction)icd_WaitSemaphores;
    if (!strcmp(name, "vkWaitForPresentKHR")) return (PFN_vkVoidFunction)icd_WaitForPresentKHR;
    if (!strcmp(name, "vkWaitForPresent2KHR")) return (PFN_vkVoidFunction)icd_WaitForPresent2KHR;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL icd_gipa(VkInstance i, const char *name)
{
    (void)i;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)icd_CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)icd_DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)icd_CreateDevice;
    return icd_gdpa(VK_NULL_HANDLE, name);
}

/* Layer dispatch table resolved from libframelock.so */
static PFN_vkCreateSwapchainKHR fn_create_sc;
static PFN_vkDestroySwapchainKHR fn_destroy_sc;
static PFN_vkDestroySemaphore fn_destroy_sem;
static PFN_vkQueuePresentKHR fn_present;
static PFN_vkQueueSubmit2 fn_submit2;
static PFN_vkWaitSemaphores fn_wait_sem;
static PFN_vkWaitForPresent2KHR fn_wait_p2;

typedef struct {
    VkDevice dev;
    VkSemaphore sem;
    int start_val;
    int count;
    int use_wait_present2;
    int64_t timestamps[128];
} sync_args;

static void *sync_worker(void *arg)
{
    sync_args *a = (sync_args *)arg;
    for (int i = 0; i < a->count; i++) {
        uint64_t val = (uint64_t)(a->start_val + i);
        if (a->use_wait_present2) {
            VkPresentWait2InfoKHR wi = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR,
                .presentId = val,
                .timeout = UINT64_MAX,
            };
            assert(fn_wait_p2(a->dev, (VkSwapchainKHR)(uintptr_t)0x5001, &wi) == VK_SUCCESS);
        } else {
            VkSemaphoreWaitInfo wi = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                .semaphoreCount = 1,
                .pSemaphores = &a->sem,
                .pValues = &val,
            };
            assert(fn_wait_sem(a->dev, &wi, UINT64_MAX) == VK_SUCCESS);
        }
        a->timestamps[i] = now_ns();
    }
    return NULL;
}

static void *one_shot_drain_thread(void *arg)
{
    sync_args *a = (sync_args *)arg;
    uint64_t val = (uint64_t)a->start_val;
    VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &a->sem,
        .pValues = &val,
    };
    int64_t t0 = now_ns();
    assert(fn_wait_sem(a->dev, &wi, UINT64_MAX) == VK_SUCCESS);
    int64_t dt = now_ns() - t0;
    /* Must NOT sleep (main-thread drain should be ignored). */
    assert(dt < 3000000LL);
    return NULL;
}

static void submit_post_present_signal(VkQueue q, VkSemaphore sem, uint64_t val)
{
    VkSemaphoreSubmitInfo sig = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = sem,
        .value = val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSubmitInfo2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &sig,
    };
    assert(fn_submit2(q, 1, &sub, VK_NULL_HANDLE) == VK_SUCCESS);
}

static void check_cadence(const char *label, const int64_t *ts, int start, int end)
{
    double sum = 0, mn = 1e9, mx = 0;
    int n = 0;
    for (int i = start + 1; i < end; i++) {
        double iv = (double)(ts[i] - ts[i - 1]) / 1e6;
        sum += iv;
        if (iv < mn) mn = iv;
        if (iv > mx) mx = iv;
        n++;
    }
    double avg = sum / n;
    printf("%-34s avg=%.3f ms  min=%.3f  max=%.3f  (target=%.3f ms)\n",
           label, avg, mn, mx, TARGET_MS);
    assert(fabs(avg - TARGET_MS) < 0.25);
    assert(mn > TARGET_MS - 1.5);
    assert(mx < TARGET_MS + 2.0);
}

int main(void)
{
    setenv("FRAMELOCK", "1", 1);
    setenv("FRAMELOCK_FPS", "60", 1);
    setenv("FRAMELOCK_MODE", "auto", 1);
    setenv("FRAMELOCK_SPIN_US", "1500", 1);
    setenv("FRAMELOCK_LOG", "/tmp/framelock_test_layer.log", 1);
    remove("/tmp/framelock_test_layer.log");

    void *so = dlopen("./libframelock.so", RTLD_NOW);
    assert(so != NULL);

    PFN_vkNegotiateLoaderLayerInterfaceVersion neg =
        (PFN_vkNegotiateLoaderLayerInterfaceVersion)dlsym(
            so, "framelock_NegotiateLoaderLayerInterfaceVersion");
    assert(neg != NULL);

    VkNegotiateLayerInterface ni = {
        .sType = LAYER_NEGOTIATE_INTERFACE_STRUCT,
        .loaderLayerInterfaceVersion = 2,
    };
    assert(neg(&ni) == VK_SUCCESS);
    PFN_vkGetInstanceProcAddr gipa = ni.pfnGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = ni.pfnGetDeviceProcAddr;

    /* Create instance */
    VkLayerInstanceLink inst_link = { .pNext = NULL, .pfnNextGetInstanceProcAddr = icd_gipa };
    VkLayerInstanceCreateInfo inst_lci = {
        .sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,
        .function = VK_LAYER_LINK_INFO,
        .u = { .pLayerInfo = &inst_link },
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = &inst_lci,
    };
    PFN_vkCreateInstance create_inst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkInstance inst = VK_NULL_HANDLE;
    assert(create_inst(&ici, NULL, &inst) == VK_SUCCESS);

    /* Create device */
    VkLayerDeviceLink dev_link = {
        .pNext = NULL,
        .pfnNextGetInstanceProcAddr = icd_gipa,
        .pfnNextGetDeviceProcAddr = icd_gdpa,
    };
    VkLayerDeviceCreateInfo dev_lci = {
        .sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO,
        .function = VK_LAYER_LINK_INFO,
        .u = { .pLayerInfo = &dev_link },
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &dev_lci,
    };
    PFN_vkCreateDevice create_dev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    VkDevice dev = VK_NULL_HANDLE;
    assert(create_dev((VkPhysicalDevice)&g_mock_phys_obj, &dci, NULL, &dev) == VK_SUCCESS);
    VkQueue queue = (VkQueue)&g_mock_q_obj;

    fn_create_sc  = (PFN_vkCreateSwapchainKHR)gdpa(dev, "vkCreateSwapchainKHR");
    fn_destroy_sc = (PFN_vkDestroySwapchainKHR)gdpa(dev, "vkDestroySwapchainKHR");
    fn_destroy_sem= (PFN_vkDestroySemaphore)gdpa(dev, "vkDestroySemaphore");
    fn_present    = (PFN_vkQueuePresentKHR)gdpa(dev, "vkQueuePresentKHR");
    fn_submit2    = (PFN_vkQueueSubmit2)gdpa(dev, "vkQueueSubmit2");
    fn_wait_sem   = (PFN_vkWaitSemaphores)gdpa(dev, "vkWaitSemaphores");
    fn_wait_p2    = (PFN_vkWaitForPresent2KHR)gdpa(dev, "vkWaitForPresent2KHR");
    assert(fn_create_sc && fn_destroy_sc && fn_destroy_sem && fn_present && fn_submit2 &&
           fn_wait_sem && fn_wait_p2);

    /* Verify unsupported proc returns NULL */
    assert(gdpa(dev, "vkNonExistentExtensionFOO") == NULL);

    /* Create swapchain (IMMEDIATE = VSync OFF) */
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .minImageCount = 3,
        .imageExtent = { 2560, 1440 },
        .presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    assert(fn_create_sc(dev, &sci, NULL, &sc) == VK_SUCCESS);

    VkPresentInfoKHR pinfo = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkSemaphore sem1 = (VkSemaphore)(uintptr_t)0xA001;

    /* ---- TEST 1: VKD3D-Proton VSync OFF (vkWaitSemaphores on sync thread) ---- */
    /* Prime 2 presents + post-present signals so complete_sem is detected */
    for (uint64_t k = 1; k <= 2; k++) {
        assert(fn_present(queue, &pinfo) == VK_SUCCESS);
        submit_post_present_signal(queue, sem1, k);
    }

    sync_args sa1 = { .dev = dev, .sem = sem1, .start_val = 1, .count = 20, .use_wait_present2 = 0 };
    pthread_t th1;
    assert(pthread_create(&th1, NULL, sync_worker, &sa1) == 0);

    /* While sync_worker is sleeping, hammer vkQueuePresentKHR from queue thread!
     * It must NEVER block on the sleeping sync_worker! */
    struct timespec short_slp = { 0, 5000000 }; /* 5 ms */
    for (uint64_t k = 3; k <= 20; k++) {
        int64_t t0 = now_ns();
        assert(fn_present(queue, &pinfo) == VK_SUCCESS);
        int64_t dt_us = (now_ns() - t0) / 1000;
        assert(dt_us < 2000); /* MUST return in < 2 ms (zero lock contention!) */
        submit_post_present_signal(queue, sem1, k);
        nanosleep(&short_slp, NULL);
    }
    /* Fire a one-shot drain from a 3rd thread: must NOT block or hijack sync_tid */
    sync_args drain_a = { .dev = dev, .sem = sem1, .start_val = 999 };
    pthread_t th_drain;
    assert(pthread_create(&th_drain, NULL, one_shot_drain_thread, &drain_a) == 0);
    pthread_join(th_drain, NULL);

    pthread_join(th1, NULL);
    /* First wait adopts candidate (streak=1), 2nd adopts sync_tid & anchors, 3..19 paced */
    check_cadence("Test 1 (VSync OFF complete_sem)", sa1.timestamps, 3, 20);

    /* ---- TEST 2: Switch dynamically to VSync ON (vkWaitForPresent2KHR) ---- */
    sync_args sa2 = { .dev = dev, .sem = sem1, .start_val = 1, .count = 15, .use_wait_present2 = 1 };
    pthread_t th2;
    assert(pthread_create(&th2, NULL, sync_worker, &sa2) == 0);
    pthread_join(th2, NULL);
    check_cadence("Test 2 (VSync ON waitPresent2)", sa2.timestamps, 1, 15);

    /* ---- TEST 3: Destroy semaphore & swapchain, recreate with new semaphore ---- */
    fn_destroy_sem(dev, sem1, NULL);
    fn_destroy_sc(dev, sc, NULL);
    VkSemaphore sem2 = (VkSemaphore)(uintptr_t)0xB002;
    for (uint64_t k = 1; k <= 2; k++) {
        assert(fn_present(queue, &pinfo) == VK_SUCCESS);
        submit_post_present_signal(queue, sem2, k);
    }
    sync_args sa3 = { .dev = dev, .sem = sem2, .start_val = 1, .count = 15, .use_wait_present2 = 0 };
    pthread_t th3;
    assert(pthread_create(&th3, NULL, sync_worker, &sa3) == 0);
    pthread_join(th3, NULL);
    check_cadence("Test 3 (recreated complete_sem)", sa3.timestamps, 3, 15);

    /* ---- TEST 4: Automatic fallback when sync waits stop (native Vulkan) ---- */
    int64_t fb_ts[45];
    for (int i = 0; i < 45; i++) {
        assert(fn_present(queue, &pinfo) == VK_SUCCESS);
        fb_ts[i] = now_ns();
    }
    /* After FALLBACK_GAP_PRESENTS=15 presents without sync wait, before-present engages */
    check_cadence("Test 4 (native Vulkan fallback)", fb_ts, 22, 45);

    /* Clean teardown */
    PFN_vkDestroyDevice destroy_dev = (PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice");
    PFN_vkDestroyInstance destroy_inst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    destroy_dev(dev, NULL);
    destroy_inst(inst, NULL);

    printf("ALL VULKAN LAYER INTEGRATION TESTS PASSED\n");
    return 0;
}
