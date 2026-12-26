/* SPDX-License-Identifier: MIT */
/*
 * vkg6 -- the render-coverage, timestamp and out-of-bounds tests of step G6 of the M4 (J715) plan, for session
 * 191: Glass's AppleAgxWddm on the Air with layered targets, pass slot 0 growth, firmware timestamps and soft
 * faults. Every picture is checked against a reference computed on the CPU, and its SHA-256 is printed so that a
 * run on another driver (agx16kmd's vulkan_asahi.dll in session 191's boot A) can be compared byte for byte.
 *
 *   vkg6 --test cube    [--per-layer]   a 6-layer cube map (CUBE_COMPATIBLE, 2D_ARRAY view) with a depth buffer:
 *                                       one layered pass (gl_Layer, shaderOutputLayer), or six one-layer passes
 *   vkg6 --test array   [--per-layer B] an N-layer 2D array (default 2048 x 32x32, colour only): one layered pass,
 *                                       or one pass per layer, B passes per submit
 *   vkg6 --test pb      [--split T]     an S x S scene (default 4096) of R rectangles with depth: one pass, or T x T
 *                                       passes of S/T x S/T stitched (viewport offsets; each pass stays small)
 *   vkg6 --test ts                      firmware timestamps: a long compute and a render per submit for --seconds,
 *                                       the query values against the CPU's span of each submit
 *   vkg6 --test oob                     reads of unmapped addresses (buffer_reference) and past a buffer's range
 *                                       (robustBufferAccess2): zeros, and the device still works after them
 *
 * The scenes: axis-aligned rectangles with integer pixel edges, flat RGBA8 colours and distinct constant depths
 * (LESS, cleared to 1.0). With power-of-two sizes every vertex is exact after the viewport transform and no
 * pixel centre lies on an edge, so the expected picture is exact: each pixel is the colour of the nearest
 * rectangle covering its centre, or the clear colour. Depth is stored and read back too: a partial render that
 * lost depth would let a farther rectangle win.
 *
 * Common options:
 *   --icd PATH --icd-sha256 HEX   load that Vulkan driver by full path (no loader; vkcube's rules, exit 17/18)
 *   --luid HHHHHHHH:LLLLLLLL      use the device with that adapter LUID (default: device 0)
 *   --size S --layers L --rects R --seed N --seconds N --split T --per-layer [B]
 *   --heavy                       pb: every rectangle covers at least 3/4 of the target on each side, so the
 *                                 tiler's lists outgrow the parameter buffer (the firmware's partial renders)
 *   --dump-color PATH --dump-depth PATH   the read-back pictures (layer by layer, rows top first, R,G,B,A /
 *                                 float32), --preview PATH (at most 8 layers, each at most 128 x 128, nearest)
 *   --timeout-ms N                the whole run (default 240000): a hang exits 20
 *   --log PATH                    a write-through copy of stdout
 *
 * Output (one fact per line): "  identity   : ..." (vkprobe's format) for the device used, then per test
 * "IMAGE color|depth bytes=N sha256=HEX", "EXPECT color|depth wrong=N of M ...", and the last line
 * "G6_RESULT=PASS|FAIL test=... reason=...".
 *
 * Exit codes: 0 pass; 1 arguments; 2 the loader or ICD would not load; 3 an entry point is missing; 4 instance;
 * 5 no device (or none with --luid); 8 a feature or extension the test needs is missing, or device creation
 * failed; 9 memory or an object could not be created; 10 a pipeline; 11 recording or a submit failed; 12 a
 * fence did not signal (or the device was lost); 14 a result is wrong; 16 a dump could not be written;
 * 17, 18 the ICD pin (vkcube); 20 the watchdog.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include "vkmini_g6.h"
#include "vksha256.h"
#include "vkg6_scene.h"
#include "vkg6_rect_vert.h"       /* static const uint32_t vkg6_rect_vert_spv[] */
#include "vkg6_rect_layer_vert.h" /* vkg6_rect_layer_vert_spv[] */
#include "vkg6_rect_frag.h"       /* vkg6_rect_frag_spv[] */
#include "vkg6_spin_comp.h"       /* vkg6_spin_comp_spv[] */
#include "vkg6_oob_comp.h"        /* vkg6_oob_comp_spv[] */

/* ---- logging: stdout unbuffered, an optional write-through copy ---------------------------------------- */
static HANDLE g_log = INVALID_HANDLE_VALUE;
static void lg(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fputs(buf, stdout);
    fflush(stdout);
    if (g_log != INVALID_HANDLE_VALUE) {
        char crlf[4200];
        size_t n = 0;
        DWORD put;
        for (const char *s = buf; *s && n + 2 < sizeof crlf; s++) {
            if (*s == '\n') crlf[n++] = '\r';
            crlf[n++] = *s;
        }
        WriteFile(g_log, crlf, (DWORD)n, &put, NULL);
        FlushFileBuffers(g_log);
    }
}

static LARGE_INTEGER g_qpf;
static double now_ms(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)g_qpf.QuadPart;
}

static DWORD g_watchdog_ms = 240000;
static volatile LONG g_stage;
static const char *const g_stage_names[] = {"startup", "setup", "record", "submit", "wait", "readback", "check"};
static DWORD WINAPI watchdog(LPVOID p)
{
    (void)p;
    Sleep(g_watchdog_ms);
    LONG st = InterlockedCompareExchange(&g_stage, 0, 0);
    if (st < 0 || st >= (LONG)(sizeof g_stage_names / sizeof g_stage_names[0])) st = 0;
    lg("FAIL: watchdog fired after %lu ms (stage %s)\nG6_RESULT=FAIL test=? reason=watchdog\n",
       (unsigned long)g_watchdog_ms, g_stage_names[st]);
    ExitProcess(20);
    return 0;
}
static void stage(LONG s) { InterlockedExchange(&g_stage, s); }

/* The one verdict line, "G6_RESULT=PASS|FAIL test=... ...": main prints one only if the test printed none. */
static int g_verdict;
static void verdict(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    lg("%s\n", buf);
    g_verdict = 1;
}

/* ---- the ICD by full path (vkcube's --icd, with its rules) ------------------------------------------------ */
#define ICD_PATH_MAX 4096
typedef VkResult (__stdcall *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t *);
static PFN_vkGetInstanceProcAddr gipa;

static int sha256_file(const wchar_t *path, char hex[65])
{
    static unsigned char buf[1 << 16];
    struct vksha256 s;
    DWORD got;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    vksha256_init(&s);
    for (;;) {
        if (!ReadFile(f, buf, sizeof buf, &got, NULL)) { CloseHandle(f); return -1; }
        if (got == 0) break;
        vksha256_update(&s, buf, got);
    }
    CloseHandle(f);
    vksha256_final_hex(&s, hex);
    return 0;
}

static int icd_load(const char *arg, const char *want)
{
    char shown[ICD_PATH_MAX * 3], hex[65];
    wchar_t warg[ICD_PATH_MAX], full[ICD_PATH_MAX], mod[ICD_PATH_MAX];
    DWORD n;
    if (!MultiByteToWideChar(CP_ACP, 0, arg, -1, warg, ICD_PATH_MAX) ||
        (n = GetFullPathNameW(warg, ICD_PATH_MAX, full, NULL)) == 0 || n >= ICD_PATH_MAX) {
        lg("FAIL: --icd %s: cannot form a full path (err=%lu)\n", arg, GetLastError());
        return 2;
    }
    WideCharToMultiByte(CP_UTF8, 0, full, -1, shown, sizeof shown, NULL, NULL);
    lg("icd: file %s\n", shown);
    if (sha256_file(full, hex)) { lg("FAIL: --icd %s could not be read\n", shown); return 2; }
    lg("icd: file sha256 %s (expected %s)\n", hex, want);
    if (strcmp(hex, want)) {
        lg("FAIL: ICD_SHA256_MISMATCH file=%s sha256=%s expected=%s -- not loaded\n", shown, hex, want);
        return 17;
    }
    HMODULE h = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) { lg("FAIL: LoadLibraryExW(%s) err=%lu\n", shown, GetLastError()); return 2; }
    n = GetModuleFileNameW(h, mod, ICD_PATH_MAX);
    if (n == 0 || n >= ICD_PATH_MAX) { lg("FAIL: GetModuleFileNameW(icd) err=%lu\n", GetLastError()); return 2; }
    WideCharToMultiByte(CP_UTF8, 0, mod, -1, shown, sizeof shown, NULL, NULL);
    if (sha256_file(mod, hex)) { lg("FAIL: loaded ICD module %s could not be read\n", shown); return 2; }
    lg("icd: module %s sha256 %s\n", shown, hex);
    if (strcmp(hex, want)) {
        lg("FAIL: ICD_SHA256_MISMATCH module=%s sha256=%s expected=%s\n", shown, hex, want);
        return 17;
    }
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion neg =
        (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(void *)GetProcAddress(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
    PFN_vkGetInstanceProcAddr icd_gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(h, "vk_icdGetInstanceProcAddr");
    if (!neg || !icd_gipa) { lg("FAIL: ICD export missing\n"); return 3; }
    uint32_t ver = 7;
    VkResult r = neg(&ver);
    lg("icd: vk_icdNegotiateLoaderICDInterfaceVersion(offered 7) -> %s, interface version %u; vulkan-1.dll loaded: %s\n",
       vkres(r), ver, GetModuleHandleA("vulkan-1.dll") ? "YES" : "no");
    if (r != VK_SUCCESS || ver < 3 || ver > 7) { lg("FAIL: ICD interface negotiation (need 3..7)\n"); return 18; }
    gipa = icd_gipa;
    return 0;
}

/* ---- entry points -------------------------------------------------------------------------------------- */
static VkInstance g_inst;
static VkDevice g_dev;
#define DECL(name) static PFN_##name pfn_##name
DECL(vkCreateInstance); DECL(vkDestroyInstance); DECL(vkEnumeratePhysicalDevices);
DECL(vkGetPhysicalDeviceProperties); DECL(vkGetPhysicalDeviceProperties2); DECL(vkGetPhysicalDeviceFeatures2);
DECL(vkGetPhysicalDeviceQueueFamilyProperties); DECL(vkGetPhysicalDeviceMemoryProperties);
DECL(vkEnumerateDeviceExtensionProperties);
DECL(vkCreateDevice); DECL(vkDestroyDevice); DECL(vkGetDeviceQueue); DECL(vkDeviceWaitIdle);
DECL(vkCreateBuffer); DECL(vkDestroyBuffer); DECL(vkGetBufferMemoryRequirements); DECL(vkBindBufferMemory);
DECL(vkCreateImage); DECL(vkDestroyImage); DECL(vkGetImageMemoryRequirements); DECL(vkBindImageMemory);
DECL(vkAllocateMemory); DECL(vkFreeMemory); DECL(vkMapMemory); DECL(vkUnmapMemory);
DECL(vkCreateImageView); DECL(vkDestroyImageView); DECL(vkCreateRenderPass); DECL(vkDestroyRenderPass);
DECL(vkCreateFramebuffer); DECL(vkDestroyFramebuffer); DECL(vkCreateShaderModule); DECL(vkDestroyShaderModule);
DECL(vkCreateDescriptorSetLayout); DECL(vkCreatePipelineLayout); DECL(vkCreateGraphicsPipelines);
DECL(vkCreateComputePipelines); DECL(vkDestroyPipeline); DECL(vkCreateDescriptorPool);
DECL(vkAllocateDescriptorSets); DECL(vkUpdateDescriptorSets); DECL(vkCreateCommandPool);
DECL(vkAllocateCommandBuffers); DECL(vkBeginCommandBuffer); DECL(vkEndCommandBuffer);
DECL(vkResetCommandBuffer); DECL(vkCmdBeginRenderPass); DECL(vkCmdEndRenderPass); DECL(vkCmdBindPipeline);
DECL(vkCmdPushConstants); DECL(vkCmdSetViewport); DECL(vkCmdSetScissor); DECL(vkCmdDraw); DECL(vkCmdDispatch);
DECL(vkCmdCopyImageToBuffer); DECL(vkCmdPipelineBarrier); DECL(vkCreateFence); DECL(vkWaitForFences);
DECL(vkResetFences); DECL(vkQueueSubmit); DECL(vkGetBufferDeviceAddress); DECL(vkCreateQueryPool);
DECL(vkCmdResetQueryPool); DECL(vkCmdWriteTimestamp); DECL(vkGetQueryPoolResults);
DECL(vkGetCalibratedTimestampsKHR);
static PFN_vkCmdBindDescriptorSets_g6 pfn_vkCmdBindDescriptorSets;
#undef DECL
#define GETI(name)                                                                                          \
    do {                                                                                                    \
        pfn_##name = (PFN_##name)(void *)gipa(g_inst, #name);                                               \
        if (!pfn_##name) { lg("FAIL: entry point missing: %s\n", #name); return 3; }                        \
    } while (0)

/* ---- options ------------------------------------------------------------------------------------------- */
enum test { T_NONE, T_CUBE, T_ARRAY, T_PB, T_TS, T_OOB };
static struct {
    enum test test;
    const char *icd, *icd_sha, *luid, *dump_color, *dump_depth, *preview, *log;
    uint32_t size, layers, rects, seed, seconds, split, per_layer;
    int per_layer_set, heavy;
} o;

/* ---- the device ------------------------------------------------------------------------------------- */
static VkPhysicalDevice g_pd;
static VkQueue g_queue;
static uint32_t g_qfi;
static VkPhysicalDeviceMemoryProperties g_mem;
static VkCommandPool g_pool;
static VkCommandBuffer g_cb;
static VkFence g_fence;
static int g_have_calibrated;
static float g_ts_period;
static uint32_t g_ts_bits;

static unsigned api_minor(uint32_t v) { return (v >> 22) == 1 ? (v >> 12) & 0x3ff : 0; }
static void clean(char *s, size_t n)
{
    s[n - 1] = '\0';
    for (; *s; s++)
        if (*s == '[' || *s == ']' || (unsigned char)*s < 0x20) *s = '?';
}

/* vkprobe's identity line for one device; *luid_out gets HHHHHHHH:LLLLLLLL. */
static void identity(VkPhysicalDevice pd, const VkPhysicalDeviceProperties_local *p, char luid_out[18])
{
    VkPhysicalDeviceDriverProperties drv;
    VkPhysicalDeviceIDProperties id;
    VkPhysicalDeviceProperties2_local p2;
    memset(&drv, 0, sizeof drv);
    memset(&id, 0, sizeof id);
    memset(&p2, 0, sizeof p2);
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    id.pNext = &drv;
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &id;
    pfn_vkGetPhysicalDeviceProperties2(pd, &p2);
    clean(drv.driverName, sizeof drv.driverName);
    clean(drv.driverInfo, sizeof drv.driverInfo);
    const uint8_t *l = id.deviceLUID;
    unsigned low = l[0] | l[1] << 8 | l[2] << 16 | (unsigned)l[3] << 24;
    unsigned high = l[4] | l[5] << 8 | l[6] << 16 | (unsigned)l[7] << 24;
    snprintf(luid_out, 18, "%08x:%08x", high, low);
    lg("  identity   : deviceID=0x%04x luid=%08x:%08x luidValid=%u nodeMask=%u driverID=%u driverName=[%s] "
       "driverInfo=[%s]\n", p->deviceID, high, low, id.deviceLUIDValid ? 1u : 0u, id.deviceNodeMask, drv.driverID,
       drv.driverName, drv.driverInfo);
}

static int has_ext(VkPhysicalDevice pd, const char *name)
{
    uint32_t n = 0;
    if (pfn_vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || !n) return 0;
    VkExtensionProperties *e = calloc(n, sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pfn_vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (uint32_t i = 0; i < n && !found; i++)
            found = !strcmp(e[i].extensionName, name);
    free(e);
    return found;
}

/* What a test needs from the device. */
struct needs { int layer_output, bda, robust2, int64; };

static int open_device(const struct needs *nd)
{
    VkResult r;
    stage(1);
    if (!o.icd) {
        HMODULE vk = LoadLibraryA("vulkan-1.dll");
        if (!vk) { lg("FAIL: LoadLibraryA(vulkan-1.dll) err=%lu\n", GetLastError()); return 2; }
        char path[MAX_PATH] = {0};
        GetModuleFileNameA(vk, path, MAX_PATH);
        lg("loader: %s\n", path);
        gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
        if (!gipa) { lg("FAIL: no vkGetInstanceProcAddr\n"); return 3; }
    }
    pfn_vkCreateInstance = (PFN_vkCreateInstance)(void *)gipa(NULL, "vkCreateInstance");
    if (!pfn_vkCreateInstance) { lg("FAIL: entry point missing: vkCreateInstance\n"); return 3; }
    VkApplicationInfo app;
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "vkg6";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    r = pfn_vkCreateInstance(&ici, NULL, &g_inst);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateInstance(1.2) -> %s\n", vkres(r)); return 4; }
    GETI(vkDestroyInstance); GETI(vkEnumeratePhysicalDevices); GETI(vkGetPhysicalDeviceProperties);
    GETI(vkGetPhysicalDeviceProperties2); GETI(vkGetPhysicalDeviceFeatures2);
    GETI(vkGetPhysicalDeviceQueueFamilyProperties); GETI(vkGetPhysicalDeviceMemoryProperties);
    GETI(vkEnumerateDeviceExtensionProperties); GETI(vkCreateDevice);

    uint32_t n = 0;
    r = pfn_vkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (r != VK_SUCCESS || n == 0) { lg("FAIL: vkEnumeratePhysicalDevices -> %s (count %u)\n", vkres(r), n); return 5; }
    if (n > 8) n = 8;
    VkPhysicalDevice pds[8];
    pfn_vkEnumeratePhysicalDevices(g_inst, &n, pds);
    lg("physical devices: %u\n", n);
    int pick = -1;
    static VkPhysicalDeviceProperties_local props;
    for (uint32_t i = 0; i < n; i++) {
        char luid[18];
        memset(&props, 0, sizeof props);
        pfn_vkGetPhysicalDeviceProperties(pds[i], &props);
        if (api_minor(props.apiVersion) < 2) { lg("device %u: %s is Vulkan 1.%u: skipped\n", i, props.deviceName, api_minor(props.apiVersion)); continue; }
        VkPhysicalDeviceIDProperties id;
        VkPhysicalDeviceProperties2_local p2;
        memset(&id, 0, sizeof id);
        memset(&p2, 0, sizeof p2);
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &id;
        pfn_vkGetPhysicalDeviceProperties2(pds[i], &p2);
        const uint8_t *l = id.deviceLUID;
        snprintf(luid, sizeof luid, "%08x:%08x", l[4] | l[5] << 8 | l[6] << 16 | (unsigned)l[7] << 24,
                 l[0] | l[1] << 8 | l[2] << 16 | (unsigned)l[3] << 24);
        lg("device %u: %s, LUID %s%s\n", i, props.deviceName, luid, id.deviceLUIDValid ? "" : " (not valid)");
        if (pick < 0 && (!o.luid || (id.deviceLUIDValid && !strcmp(luid, o.luid)))) pick = (int)i;
    }
    if (pick < 0) { lg("FAIL: no Vulkan 1.2 device%s%s\n", o.luid ? " with LUID " : "", o.luid ? o.luid : ""); return 5; }
    g_pd = pds[pick];
    memset(&props, 0, sizeof props);
    pfn_vkGetPhysicalDeviceProperties(g_pd, &props);
    char luid[18];
    lg("using device %d: %s (Vulkan %u.%u.%u, driverVersion 0x%08x)\n", pick, props.deviceName,
       (props.apiVersion >> 22) & 0x7f, (props.apiVersion >> 12) & 0x3ff, props.apiVersion & 0xfff, props.driverVersion);
    identity(g_pd, &props, luid);
    const uint8_t *pb = (const uint8_t *)&props;
    uint32_t max_layers, fb_layers, ts_cg;
    memcpy(&max_layers, pb + VKMINI_LIMITS_MAX_IMAGE_ARRAY_LAYERS_OFFSET, 4);
    memcpy(&fb_layers, pb + VKMINI_LIMITS_MAX_FRAMEBUFFER_LAYERS_OFFSET, 4);
    memcpy(&ts_cg, pb + VKMINI_LIMITS_TIMESTAMP_COMPUTE_AND_GRAPHICS_OFFSET, 4);
    memcpy(&g_ts_period, pb + VKMINI_LIMITS_TIMESTAMP_PERIOD_OFFSET, 4);

    pfn_vkGetPhysicalDeviceMemoryProperties(g_pd, &g_mem);
    uint32_t qn = 0;
    VkQueueFamilyProperties qf[16];
    pfn_vkGetPhysicalDeviceQueueFamilyProperties(g_pd, &qn, NULL);
    if (qn > 16) qn = 16;
    pfn_vkGetPhysicalDeviceQueueFamilyProperties(g_pd, &qn, qf);
    g_qfi = UINT32_MAX;
    for (uint32_t i = 0; i < qn && g_qfi == UINT32_MAX; i++)
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            g_qfi = i;
    if (g_qfi == UINT32_MAX) { lg("FAIL: no graphics+compute queue family\n"); return 8; }
    g_ts_bits = qf[g_qfi].timestampValidBits;

    /* the features: query, then ask for only what the test needs */
    VkPhysicalDeviceRobustness2FeaturesEXT rb2;
    VkPhysicalDeviceVulkan12Features v12;
    VkPhysicalDeviceFeatures2 f2;
    memset(&rb2, 0, sizeof rb2);
    memset(&v12, 0, sizeof v12);
    memset(&f2, 0, sizeof f2);
    rb2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    const char *rb2_ext = has_ext(g_pd, "VK_EXT_robustness2") ? "VK_EXT_robustness2"
                        : has_ext(g_pd, "VK_KHR_robustness2") ? "VK_KHR_robustness2" : NULL;
    v12.pNext = rb2_ext ? &rb2 : NULL;
    f2.pNext = &v12;
    pfn_vkGetPhysicalDeviceFeatures2(g_pd, &f2);
    const char *cal_ext = has_ext(g_pd, "VK_KHR_calibrated_timestamps") ? "VK_KHR_calibrated_timestamps"
                        : has_ext(g_pd, "VK_EXT_calibrated_timestamps") ? "VK_EXT_calibrated_timestamps" : NULL;
    lg("features: shaderOutputLayer=%u bufferDeviceAddress=%u robustBufferAccess=%u robustBufferAccess2=%u (%s) "
       "shaderInt64=%u maxImageArrayLayers=%u maxFramebufferLayers=%u timestampValidBits=%u timestampPeriod=%.6f "
       "timestampComputeAndGraphics=%u calibrated=%s\n", v12.f[VKMINI_F12_SHADER_OUTPUT_LAYER],
       v12.f[VKMINI_F12_BUFFER_DEVICE_ADDRESS], f2.features.f[VKMINI_F_ROBUST_BUFFER_ACCESS], rb2.robustBufferAccess2,
       rb2_ext ? rb2_ext : "no extension", f2.features.f[VKMINI_F_SHADER_INT64], max_layers, fb_layers, g_ts_bits,
       (double)g_ts_period, ts_cg, cal_ext ? cal_ext : "no");
    const char *missing = NULL;
    if (nd->layer_output && !v12.f[VKMINI_F12_SHADER_OUTPUT_LAYER]) missing = "shaderOutputLayer";
    if (nd->bda && !v12.f[VKMINI_F12_BUFFER_DEVICE_ADDRESS]) missing = "bufferDeviceAddress";
    if (nd->int64 && !f2.features.f[VKMINI_F_SHADER_INT64]) missing = "shaderInt64";
    if (nd->robust2 && (!rb2_ext || !rb2.robustBufferAccess2 || !f2.features.f[VKMINI_F_ROBUST_BUFFER_ACCESS]))
        missing = "robustBufferAccess2";
    if (missing) { lg("FAIL: the device lacks %s, which this test needs\n", missing); return 8; }

    VkPhysicalDeviceRobustness2FeaturesEXT rb2_on;
    VkPhysicalDeviceVulkan12Features v12_on;
    VkPhysicalDeviceFeatures2 f2_on;
    memset(&rb2_on, 0, sizeof rb2_on);
    memset(&v12_on, 0, sizeof v12_on);
    memset(&f2_on, 0, sizeof f2_on);
    rb2_on.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    v12_on.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f2_on.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    v12_on.f[VKMINI_F12_SHADER_OUTPUT_LAYER] = nd->layer_output ? 1u : 0u;
    v12_on.f[VKMINI_F12_BUFFER_DEVICE_ADDRESS] = nd->bda ? 1u : 0u;
    f2_on.features.f[VKMINI_F_SHADER_INT64] = nd->int64 ? 1u : 0u;
    f2_on.features.f[VKMINI_F_ROBUST_BUFFER_ACCESS] = nd->robust2 ? 1u : 0u;
    rb2_on.robustBufferAccess2 = nd->robust2 ? 1u : 0u;
    v12_on.pNext = nd->robust2 ? &rb2_on : NULL;
    f2_on.pNext = (nd->layer_output || nd->bda) ? (void *)&v12_on : v12_on.pNext;
    const char *exts[2];
    uint32_t next = 0;
    if (nd->robust2) exts[next++] = rb2_ext;
    if (cal_ext && o.test == T_TS) exts[next++] = cal_ext;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo dq;
    memset(&dq, 0, sizeof dq);
    dq.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    dq.queueFamilyIndex = g_qfi;
    dq.queueCount = 1;
    dq.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = (nd->layer_output || nd->bda || nd->robust2 || nd->int64) ? &f2_on : NULL;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dq;
    dci.enabledExtensionCount = next;
    dci.ppEnabledExtensionNames = exts;
    r = pfn_vkCreateDevice(g_pd, &dci, NULL, &g_dev);
    lg("device: vkCreateDevice -> %s (shaderOutputLayer %d, bufferDeviceAddress %d, robustBufferAccess2 %d, "
       "shaderInt64 %d, %u extension(s))\n", vkres(r), nd->layer_output, nd->bda, nd->robust2, nd->int64, next);
    if (r != VK_SUCCESS) { g_dev = NULL; return 8; }
    g_have_calibrated = cal_ext && o.test == T_TS;

#define GETD(name)                                                                                          \
    do {                                                                                                    \
        pfn_##name = (PFN_##name)(void *)gipa(g_inst, #name);                                               \
        if (!pfn_##name) { lg("FAIL: entry point missing: %s\n", #name); return 3; }                        \
    } while (0)
    GETD(vkDestroyDevice); GETD(vkGetDeviceQueue); GETD(vkDeviceWaitIdle); GETD(vkCreateBuffer);
    GETD(vkDestroyBuffer); GETD(vkGetBufferMemoryRequirements); GETD(vkBindBufferMemory); GETD(vkCreateImage);
    GETD(vkDestroyImage); GETD(vkGetImageMemoryRequirements); GETD(vkBindImageMemory); GETD(vkAllocateMemory);
    GETD(vkFreeMemory); GETD(vkMapMemory); GETD(vkUnmapMemory); GETD(vkCreateImageView); GETD(vkDestroyImageView);
    GETD(vkCreateRenderPass); GETD(vkDestroyRenderPass); GETD(vkCreateFramebuffer); GETD(vkDestroyFramebuffer);
    GETD(vkCreateShaderModule); GETD(vkDestroyShaderModule); GETD(vkCreateDescriptorSetLayout);
    GETD(vkCreatePipelineLayout); GETD(vkCreateGraphicsPipelines); GETD(vkCreateComputePipelines);
    GETD(vkDestroyPipeline); GETD(vkCreateDescriptorPool); GETD(vkAllocateDescriptorSets);
    GETD(vkUpdateDescriptorSets); GETD(vkCreateCommandPool); GETD(vkAllocateCommandBuffers);
    GETD(vkBeginCommandBuffer); GETD(vkEndCommandBuffer); GETD(vkResetCommandBuffer); GETD(vkCmdBeginRenderPass);
    GETD(vkCmdEndRenderPass); GETD(vkCmdBindPipeline); GETD(vkCmdPushConstants); GETD(vkCmdSetViewport);
    GETD(vkCmdSetScissor); GETD(vkCmdDraw); GETD(vkCmdDispatch); GETD(vkCmdCopyImageToBuffer);
    GETD(vkCmdPipelineBarrier); GETD(vkCreateFence); GETD(vkWaitForFences); GETD(vkResetFences);
    GETD(vkQueueSubmit); GETD(vkCreateQueryPool); GETD(vkCmdResetQueryPool); GETD(vkCmdWriteTimestamp);
    GETD(vkGetQueryPoolResults);
#undef GETD
    pfn_vkCmdBindDescriptorSets = (PFN_vkCmdBindDescriptorSets_g6)(void *)gipa(g_inst, "vkCmdBindDescriptorSets");
    if (!pfn_vkCmdBindDescriptorSets) { lg("FAIL: entry point missing: vkCmdBindDescriptorSets\n"); return 3; }
    if (nd->bda) {
        pfn_vkGetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)(void *)gipa(g_inst, "vkGetBufferDeviceAddress");
        if (!pfn_vkGetBufferDeviceAddress) { lg("FAIL: entry point missing: vkGetBufferDeviceAddress\n"); return 3; }
    }
    if (g_have_calibrated) {
        pfn_vkGetCalibratedTimestampsKHR = (PFN_vkGetCalibratedTimestampsKHR)(void *)gipa(
            g_inst, strstr(cal_ext, "KHR") ? "vkGetCalibratedTimestampsKHR" : "vkGetCalibratedTimestampsEXT");
        g_have_calibrated = pfn_vkGetCalibratedTimestampsKHR != NULL;
    }
    pfn_vkGetDeviceQueue(g_dev, g_qfi, 0, &g_queue);
    VkCommandPoolCreateInfo cpi;
    memset(&cpi, 0, sizeof cpi);
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = g_qfi;
    if (pfn_vkCreateCommandPool(g_dev, &cpi, NULL, &g_pool) != VK_SUCCESS) { lg("FAIL: vkCreateCommandPool\n"); return 9; }
    VkCommandBufferAllocateInfo cai;
    memset(&cai, 0, sizeof cai);
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = g_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if (pfn_vkAllocateCommandBuffers(g_dev, &cai, &g_cb) != VK_SUCCESS) { lg("FAIL: vkAllocateCommandBuffers\n"); return 9; }
    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (pfn_vkCreateFence(g_dev, &fci, NULL, &g_fence) != VK_SUCCESS) { lg("FAIL: vkCreateFence\n"); return 9; }
    return 0;
}

/* ---- memory, buffers, images --------------------------------------------------------------------------- */
static uint32_t memtype(uint32_t bits, uint32_t want)
{
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

struct buf { VkBuffer b; VkDeviceMemory m; void *map; VkDeviceSize size; VkDeviceAddress addr; };

static int buf_make(struct buf *bf, VkDeviceSize size, VkFlags usage, int bda)
{
    memset(bf, 0, sizeof *bf);
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage | (bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u);
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = pfn_vkCreateBuffer(g_dev, &bi, NULL, &bf->b);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateBuffer(%llu) -> %s\n", (unsigned long long)size, vkres(r)); return 9; }
    VkMemoryRequirements mr;
    pfn_vkGetBufferMemoryRequirements(g_dev, bf->b, &mr);
    uint32_t t = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t == UINT32_MAX) { lg("FAIL: no host-visible coherent memory for a buffer\n"); return 9; }
    VkMemoryAllocateFlagsInfo fl;
    memset(&fl, 0, sizeof fl);
    fl.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = bda ? &fl : NULL;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = t;
    r = pfn_vkAllocateMemory(g_dev, &ai, NULL, &bf->m);
    if (r != VK_SUCCESS) { lg("FAIL: vkAllocateMemory(%llu) -> %s\n", (unsigned long long)mr.size, vkres(r)); return 9; }
    if ((r = pfn_vkBindBufferMemory(g_dev, bf->b, bf->m, 0)) != VK_SUCCESS) { lg("FAIL: vkBindBufferMemory -> %s\n", vkres(r)); return 9; }
    if ((r = pfn_vkMapMemory(g_dev, bf->m, 0, VK_WHOLE_SIZE, 0, &bf->map)) != VK_SUCCESS) { lg("FAIL: vkMapMemory -> %s\n", vkres(r)); return 9; }
    bf->size = size;
    if (bda) {
        VkBufferDeviceAddressInfo dai;
        memset(&dai, 0, sizeof dai);
        dai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        dai.buffer = bf->b;
        bf->addr = pfn_vkGetBufferDeviceAddress(g_dev, &dai);
    }
    return 0;
}

struct img { VkImage i; VkDeviceMemory m; };

static int img_make(struct img *im, uint32_t format, uint32_t w, uint32_t h, uint32_t layers, VkFlags usage, VkFlags flags)
{
    memset(im, 0, sizeof *im);
    VkImageCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.flags = flags;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = 1;
    ci.arrayLayers = layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = pfn_vkCreateImage(g_dev, &ci, NULL, &im->i);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateImage(%ux%u x%u, format %u) -> %s\n", w, h, layers, format, vkres(r)); return 9; }
    VkMemoryRequirements mr;
    pfn_vkGetImageMemoryRequirements(g_dev, im->i, &mr);
    uint32_t t = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = memtype(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = t;
    r = pfn_vkAllocateMemory(g_dev, &ai, NULL, &im->m);
    if (r != VK_SUCCESS) { lg("FAIL: vkAllocateMemory(image, %llu) -> %s\n", (unsigned long long)mr.size, vkres(r)); return 9; }
    if ((r = pfn_vkBindImageMemory(g_dev, im->i, im->m, 0)) != VK_SUCCESS) { lg("FAIL: vkBindImageMemory -> %s\n", vkres(r)); return 9; }
    return 0;
}

static VkImageView view_make(VkImage i, uint32_t format, VkFlags aspect, uint32_t base, uint32_t count, uint32_t type)
{
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = i;
    vi.viewType = type;
    vi.format = format;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.baseArrayLayer = base;
    vi.subresourceRange.layerCount = count;
    VkImageView v = 0;
    VkResult r = pfn_vkCreateImageView(g_dev, &vi, NULL, &v);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateImageView(layers %u+%u) -> %s\n", base, count, vkres(r)); return 0; }
    return v;
}

static VkShaderModule shader(const uint32_t *code, size_t bytes)
{
    VkShaderModuleCreateInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    si.codeSize = bytes;
    si.pCode = code;
    VkShaderModule m = 0;
    if (pfn_vkCreateShaderModule(g_dev, &si, NULL, &m) != VK_SUCCESS) return 0;
    return m;
}

/* ---- submit and wait ---------------------------------------------------------------------------------- */
static int begin_cb(void)
{
    stage(2);
    VkResult r = pfn_vkResetCommandBuffer(g_cb, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (r == VK_SUCCESS) r = pfn_vkBeginCommandBuffer(g_cb, &bi);
    if (r != VK_SUCCESS) { lg("FAIL: vkBeginCommandBuffer -> %s\n", vkres(r)); return 11; }
    return 0;
}

/* End, submit, wait at most ms. *span_ms (may be NULL): from the submit to the fence seen signalled. */
static int submit_wait(uint32_t ms, double *span_ms, const char *what)
{
    VkResult r = pfn_vkEndCommandBuffer(g_cb);
    if (r != VK_SUCCESS) { lg("FAIL: vkEndCommandBuffer (%s) -> %s\n", what, vkres(r)); return 11; }
    pfn_vkResetFences(g_dev, 1, &g_fence);
    VkSubmitInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    stage(3);
    const double t0 = now_ms();
    r = pfn_vkQueueSubmit(g_queue, 1, &si, g_fence);
    if (r != VK_SUCCESS) { lg("FAIL: vkQueueSubmit (%s) -> %s\n", what, vkres(r)); return r == -4 ? 12 : 11; }
    stage(4);
    r = pfn_vkWaitForFences(g_dev, 1, &g_fence, VK_TRUE, (uint64_t)ms * 1000000ull);
    const double t1 = now_ms();
    if (span_ms) *span_ms = t1 - t0;
    if (r != VK_SUCCESS) {
        lg("FAIL: vkWaitForFences (%s) -> %s after %.1f ms\n", what, vkres(r), t1 - t0);
        return 12;
    }
    stage(5);
    return 0;
}

static void barrier_to_host(VkBuffer b)
{
    VkBufferMemoryBarrier bb;
    memset(&bb, 0, sizeof bb);
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = b;
    bb.size = VK_WHOLE_SIZE;
    pfn_vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
}

/* ---- comparing and reporting ------------------------------------------------------------------------------- */
static void sha_hex(const void *p, size_t n, char hex[65]) { vksha256_hex(p, n, hex); }

static int write_file(const char *path, const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) { lg("FAIL: cannot write %s\n", path); return 16; }
    size_t put = fwrite(p, 1, n, f);
    int bad = fclose(f) != 0 || put != n;
    if (bad) { lg("FAIL: writing %s (%zu of %zu bytes)\n", path, put, n); return 16; }
    return 0;
}

/* Count the words that differ; name the first few (layer, x, y); a 4 x 4 grid of counts per layer area. */
static uint64_t compare(const char *what, const uint32_t *got, const uint32_t *want, uint32_t w, uint32_t h,
                        uint32_t layers, int is_float)
{
    uint64_t wrong = 0, grid[16] = {0};
    unsigned shown = 0;
    char line[1024];
    size_t used = 0;
    for (uint32_t l = 0; l < layers; l++)
        for (uint32_t y = 0; y < h; y++) {
            const size_t row = ((size_t)l * h + y) * w;
            for (uint32_t x = 0; x < w; x++) {
                if (got[row + x] == want[row + x]) continue;
                wrong++;
                grid[(y * 4u / h) * 4u + x * 4u / w]++;
                if (shown < 4) {
                    if (is_float)
                        used += (size_t)snprintf(line + used, sizeof line - used, " (%u,%u,%u) got %.9g want %.9g;",
                                                 l, x, y, (double)vkg6_f(got[row + x]), (double)vkg6_f(want[row + x]));
                    else
                        used += (size_t)snprintf(line + used, sizeof line - used, " (%u,%u,%u) got %08x want %08x;",
                                                 l, x, y, got[row + x], want[row + x]);
                    shown++;
                }
            }
        }
    const uint64_t total = (uint64_t)w * h * layers;
    lg("EXPECT %s wrong=%llu of %llu%s%s\n", what, (unsigned long long)wrong, (unsigned long long)total,
       wrong ? " first (layer,x,y):" : "", wrong ? line : "");
    if (wrong) {
        lg("EXPECT %s wrong by quarter rows/columns (4x4 grid over x,y, all layers):", what);
        for (int i = 0; i < 16; i++) lg(" %llu", (unsigned long long)grid[i]);
        lg("\n");
    }
    return wrong;
}

/* At most 8 layers, each at most 128 x 128 (nearest), stacked: RGBA bytes; prints its size. */
static int write_preview(const char *path, const uint32_t *col, uint32_t w, uint32_t h, uint32_t layers)
{
    const uint32_t step = w > 128 ? w / 128 : 1, pw = w / step, ph = h / step, pl = layers > 8 ? 8 : layers;
    uint32_t *p = malloc(sizeof(uint32_t) * (size_t)pw * ph * pl);
    if (!p) return 16;
    for (uint32_t l = 0; l < pl; l++)
        for (uint32_t y = 0; y < ph; y++)
            for (uint32_t x = 0; x < pw; x++)
                p[((size_t)l * ph + y) * pw + x] = col[((size_t)l * h + y * step) * w + x * step];
    int rc = write_file(path, p, sizeof(uint32_t) * (size_t)pw * ph * pl);
    if (!rc) lg("PREVIEW path=%s width=%u height=%u (%u layer(s) stacked, every %u pixel(s))\n", path, pw, ph * pl, pl, step);
    free(p);
    return rc;
}

/* ---- the render tests (cube, array, pb) -------------------------------------------------------------------- */
struct rp { VkRenderPass rp; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkDescriptorSet ds; };

static int make_render_pass(VkRenderPass *out, int depth)
{
    VkAttachmentDescription at[2];
    memset(at, 0, sizeof at);
    at[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    at[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    at[1] = at[0];
    at[1].format = VK_FORMAT_D32_SFLOAT;
    VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof sp);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &cref;
    sp.pDepthStencilAttachment = depth ? &dref : NULL;
    VkSubpassDependency dep[2];
    memset(dep, 0, sizeof dep);
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                          VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    dep[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo ri;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ri.attachmentCount = depth ? 2 : 1;
    ri.pAttachments = at;
    ri.subpassCount = 1;
    ri.pSubpasses = &sp;
    ri.dependencyCount = 2;
    ri.pDependencies = dep;
    VkResult r = pfn_vkCreateRenderPass(g_dev, &ri, NULL, out);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateRenderPass -> %s\n", vkres(r)); return 10; }
    return 0;
}

static int make_rect_pipeline(struct rp *p, int layered, int depth, VkBuffer rects, VkDeviceSize rects_bytes)
{
    int rc = make_render_pass(&p->rp, depth);
    if (rc) return rc;
    VkDescriptorSetLayoutBinding b;
    memset(&b, 0, sizeof b);
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    VkDescriptorSetLayoutCreateInfo dli;
    memset(&dli, 0, sizeof dli);
    dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dli.bindingCount = 1;
    dli.pBindings = &b;
    if (pfn_vkCreateDescriptorSetLayout(g_dev, &dli, NULL, &p->dsl) != VK_SUCCESS) { lg("FAIL: descriptor set layout\n"); return 10; }
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &p->dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (pfn_vkCreatePipelineLayout(g_dev, &pli, NULL, &p->pl) != VK_SUCCESS) { lg("FAIL: pipeline layout\n"); return 10; }
    VkShaderModule vs = layered ? shader(vkg6_rect_layer_vert_spv, sizeof vkg6_rect_layer_vert_spv)
                                : shader(vkg6_rect_vert_spv, sizeof vkg6_rect_vert_spv);
    VkShaderModule fs = shader(vkg6_rect_frag_spv, sizeof vkg6_rect_frag_spv);
    if (!vs || !fs) { lg("FAIL: shader modules\n"); return 10; }
    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = depth ? 1u : 0u;
    ds.depthWriteEnable = depth ? 1u : 0u;
    ds.depthCompareOp = VK_COMPARE_OP_LESS;
    ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState cba;
    memset(&cba, 0, sizeof cba);
    cba.colorWriteMask = VK_COLOR_COMPONENT_RGBA_BITS;
    VkPipelineColorBlendStateCreateInfo cb;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    uint32_t dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy;
    memset(&dy, 0, sizeof dy);
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi;
    memset(&gi, 0, sizeof gi);
    gi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = p->pl;
    gi.renderPass = p->rp;
    VkResult r = pfn_vkCreateGraphicsPipelines(g_dev, 0, 1, &gi, NULL, &p->pipe);
    pfn_vkDestroyShaderModule(g_dev, vs, NULL);
    pfn_vkDestroyShaderModule(g_dev, fs, NULL);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateGraphicsPipelines -> %s\n", vkres(r)); return 10; }
    VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpi;
    memset(&dpi, 0, sizeof dpi);
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &psz;
    VkDescriptorPool dp;
    if (pfn_vkCreateDescriptorPool(g_dev, &dpi, NULL, &dp) != VK_SUCCESS) { lg("FAIL: descriptor pool\n"); return 10; }
    VkDescriptorSetAllocateInfo dai;
    memset(&dai, 0, sizeof dai);
    dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dai.descriptorPool = dp;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &p->dsl;
    if (pfn_vkAllocateDescriptorSets(g_dev, &dai, &p->ds) != VK_SUCCESS) { lg("FAIL: descriptor set\n"); return 10; }
    VkDescriptorBufferInfo dbi = {rects, 0, rects_bytes};
    VkWriteDescriptorSet wd;
    memset(&wd, 0, sizeof wd);
    wd.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wd.dstSet = p->ds;
    wd.descriptorCount = 1;
    wd.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wd.pBufferInfo = &dbi;
    pfn_vkUpdateDescriptorSets(g_dev, 1, &wd, 0, NULL);
    return 0;
}

/* One render pass instance: clear, every instance in [first, first + count), the viewport (vx, vy, full side),
 * the scissor w x h from the origin. */
static void record_pass(const struct rp *p, VkFramebuffer fb, uint32_t w, uint32_t h, int depth, float vx, float vy,
                        uint32_t full_w, uint32_t full_h, uint32_t layer_base, uint32_t first, uint32_t count)
{
    VkClearValue cv[2];
    memset(cv, 0, sizeof cv);
    cv[0].color.float32[0] = 6.0f / 255.0f;
    cv[0].color.float32[1] = 12.0f / 255.0f;
    cv[0].color.float32[2] = 24.0f / 255.0f;
    cv[0].color.float32[3] = 1.0f;
    cv[1].ds.d = 1.0f;
    VkRenderPassBeginInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = p->rp;
    bi.framebuffer = fb;
    bi.renderArea.extent.width = w;
    bi.renderArea.extent.height = h;
    bi.clearValueCount = depth ? 2 : 1;
    bi.pClearValues = cv;
    pfn_vkCmdBeginRenderPass(g_cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    pfn_vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
    pfn_vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pl, 0, 1, &p->ds, 0, NULL);
    VkViewport v = {vx, vy, (float)full_w, (float)full_h, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {w, h}};
    pfn_vkCmdSetViewport(g_cb, 0, 1, &v);
    pfn_vkCmdSetScissor(g_cb, 0, 1, &sc);
    struct { float sx, sy; uint32_t base, pad; } pc = {2.0f / (float)full_w, 2.0f / (float)full_h, layer_base, 0};
    pfn_vkCmdPushConstants(g_cb, p->pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
    if (count) pfn_vkCmdDraw(g_cb, 6, count, 0, first);
    pfn_vkCmdEndRenderPass(g_cb);
}

/* Copy layers [base, base + count) of an image (aspect) into a buffer at offset. */
static void record_copy(VkImage i, VkFlags aspect, uint32_t w, uint32_t h, uint32_t base, uint32_t count, VkBuffer b,
                        VkDeviceSize off)
{
    VkBufferImageCopy c;
    memset(&c, 0, sizeof c);
    c.bufferOffset = off;
    c.imageSubresource.aspectMask = aspect;
    c.imageSubresource.baseArrayLayer = base;
    c.imageSubresource.layerCount = count;
    c.imageExtent.width = w;
    c.imageExtent.height = h;
    c.imageExtent.depth = 1;
    pfn_vkCmdCopyImageToBuffer(g_cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &c);
}

static VkFramebuffer fb_make(VkRenderPass rp, VkImageView c, VkImageView d, uint32_t w, uint32_t h, uint32_t layers)
{
    VkImageView v[2] = {c, d};
    VkFramebufferCreateInfo fi;
    memset(&fi, 0, sizeof fi);
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = rp;
    fi.attachmentCount = d ? 2 : 1;
    fi.pAttachments = v;
    fi.width = w;
    fi.height = h;
    fi.layers = layers;
    VkFramebuffer fb = 0;
    VkResult r = pfn_vkCreateFramebuffer(g_dev, &fi, NULL, &fb);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateFramebuffer(%ux%u x%u) -> %s\n", w, h, layers, vkres(r)); return 0; }
    return fb;
}

static int render_test(void)
{
    const int cube = o.test == T_CUBE, array = o.test == T_ARRAY, pb = o.test == T_PB;
    const uint32_t w = o.size, h = o.size, L = cube ? 6u : array ? o.layers : 1u;
    const int depth = !array;
    const int per_layer = (cube || array) && o.per_layer_set;
    const uint32_t split = pb ? (o.split ? o.split : 1u) : 1u;
    const char *name = cube ? "cube" : array ? "array" : "pb";
    const char *mode = per_layer ? "per-layer" : split > 1 ? "split" : (L > 1 ? "layered" : "one-pass");
    struct needs nd = {(cube || array) && !per_layer, 0, 0, 0};
    lg("vkg6: test=%s mode=%s size=%ux%u layers=%u rects=%u%s seed=%u depth=%d split=%u per_layer_batch=%u\n", name,
       mode, w, h, L, o.rects, o.heavy ? " (heavy)" : "", o.seed, depth, split, per_layer ? o.per_layer : 0u);
    if ((w & (w - 1)) || w < 16 || w > 16384 || (split > 1 && (w % split || ((w / split) & (w / split - 1)))) || L < 1 ||
        L > 2048) {
        lg("FAIL: --size must be a power of two in 16..16384 (and --split a power of two dividing it), 1..2048 layers\n");
        return 1;
    }
    int rc = open_device(&nd);
    if (rc) return rc;

    /* the scene */
    const uint32_t per = o.rects;
    const uint32_t n = per * L;
    struct vkg6_rect *rs = vkg6_scene(o.heavy ? VKG6_HEAVY : cube || array ? VKG6_LAYERS : VKG6_SCENE, o.seed,
                                      (uint32_t)o.test, w, h, L, per);
    if (!rs) return 9;
    struct buf rb;
    if ((rc = buf_make(&rb, sizeof(struct vkg6_rect) * (VkDeviceSize)n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0))) return rc;
    memcpy(rb.map, rs, sizeof(struct vkg6_rect) * (size_t)n);

    struct rp p;
    memset(&p, 0, sizeof p);
    if ((rc = make_rect_pipeline(&p, nd.layer_output, depth, rb.b, rb.size))) return rc;

    /* the targets: the whole picture (cube, array, pb one-pass), or one tile (pb split) */
    const uint32_t tw = w / split, th = h / split;
    struct img ci, di;
    memset(&di, 0, sizeof di);
    const VkFlags cflags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
    if ((rc = img_make(&ci, VK_FORMAT_R8G8B8A8_UNORM, tw, th, L, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, cflags))) return rc;
    if (depth && (rc = img_make(&di, VK_FORMAT_D32_SFLOAT, tw, th, L, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, cflags))) return rc;
    const size_t px_all = (size_t)w * h * L, px_tile = (size_t)tw * th * L;
    struct buf cb, db;
    memset(&db, 0, sizeof db);
    if ((rc = buf_make(&cb, 4 * (VkDeviceSize)px_tile, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0))) return rc;
    if (depth && (rc = buf_make(&db, 4 * (VkDeviceSize)px_tile, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0))) return rc;
    uint32_t *col = malloc(4 * px_all), *dep = depth ? malloc(4 * px_all) : NULL;
    if (!col || (depth && !dep)) { lg("FAIL: no host memory for the pictures\n"); return 9; }

    double gpu_ms = 0, longest = 0;
    unsigned submits = 0;
    if (!per_layer) {
        VkImageView cv = view_make(ci.i, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 0, L, L > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
        VkImageView dv = depth ? view_make(di.i, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, 0, L, L > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D) : 0;
        VkFramebuffer fb = (cv && (dv || !depth)) ? fb_make(p.rp, cv, dv, tw, th, L) : 0;
        if (!fb) return 9;
        for (uint32_t ty = 0; ty < split; ty++)
            for (uint32_t tx = 0; tx < split; tx++) {
                if ((rc = begin_cb())) return rc;
                record_pass(&p, fb, tw, th, depth, -(float)(tx * tw), -(float)(ty * th), w, h, 0, 0, n);
                record_copy(ci.i, VK_IMAGE_ASPECT_COLOR_BIT, tw, th, 0, L, cb.b, 0);
                if (depth) record_copy(di.i, VK_IMAGE_ASPECT_DEPTH_BIT, tw, th, 0, L, db.b, 0);
                barrier_to_host(cb.b);
                if (depth) barrier_to_host(db.b);
                double span = 0;
                char what[64];
                snprintf(what, sizeof what, "%s tile %u,%u", name, tx, ty);
                if ((rc = submit_wait(20000, &span, what))) return rc;
                submits++;
                gpu_ms += span;
                if (span > longest) longest = span;
                for (uint32_t l = 0; l < L; l++)
                    for (uint32_t y = 0; y < th; y++) {
                        const size_t dst = ((size_t)l * h + ty * th + y) * w + tx * tw, src = ((size_t)l * th + y) * tw;
                        memcpy(col + dst, (const uint32_t *)cb.map + src, 4 * (size_t)tw);
                        if (depth) memcpy(dep + dst, (const uint32_t *)db.map + src, 4 * (size_t)tw);
                    }
            }
        lg("RENDER %s: %u submit(s), %.1f ms in all, the longest %.1f ms (one pass of %u layer(s) per submit)\n", mode,
           submits, gpu_ms, longest, L);
    } else {
        /* one pass per layer (its own one-layer views), B passes per submit */
        const uint32_t batch = o.per_layer ? o.per_layer : 1u;
        VkImageView *cvs = calloc(L, sizeof *cvs), *dvs = calloc(L, sizeof *dvs);
        VkFramebuffer *fbs = calloc(L, sizeof *fbs);
        if (!cvs || !dvs || !fbs) return 9;
        for (uint32_t l = 0; l < L; l++) {
            cvs[l] = view_make(ci.i, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, l, 1, VK_IMAGE_VIEW_TYPE_2D);
            dvs[l] = depth ? view_make(di.i, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, l, 1, VK_IMAGE_VIEW_TYPE_2D) : 0;
            fbs[l] = (cvs[l] && (dvs[l] || !depth)) ? fb_make(p.rp, cvs[l], dvs[l], w, h, 1) : 0;
            if (!fbs[l]) return 9;
        }
        for (uint32_t l0 = 0; l0 < L; l0 += batch) {
            if ((rc = begin_cb())) return rc;
            const uint32_t l1 = l0 + batch < L ? l0 + batch : L;
            for (uint32_t l = l0; l < l1; l++)
                record_pass(&p, fbs[l], w, h, depth, 0.0f, 0.0f, w, h, l, l * per, per);
            if (l1 == L) {
                record_copy(ci.i, VK_IMAGE_ASPECT_COLOR_BIT, w, h, 0, L, cb.b, 0);
                if (depth) record_copy(di.i, VK_IMAGE_ASPECT_DEPTH_BIT, w, h, 0, L, db.b, 0);
                barrier_to_host(cb.b);
                if (depth) barrier_to_host(db.b);
            }
            double span = 0;
            char what[64];
            snprintf(what, sizeof what, "%s layers %u..%u", name, l0, l1 - 1);
            if ((rc = submit_wait(20000, &span, what))) return rc;
            submits++;
            gpu_ms += span;
            if (span > longest) longest = span;
        }
        memcpy(col, cb.map, 4 * px_all);
        if (depth) memcpy(dep, db.map, 4 * px_all);
        lg("RENDER %s: %u submit(s), %.1f ms in all, the longest %.1f ms (%u one-layer pass(es) per submit)\n", mode,
           submits, gpu_ms, longest, batch);
    }

    /* the verdict: the CPU's picture, and the hashes for the other driver's */
    stage(6);
    char hex[65];
    sha_hex(col, 4 * px_all, hex);
    lg("IMAGE color bytes=%llu sha256=%s\n", (unsigned long long)(4 * px_all), hex);
    if (depth) {
        sha_hex(dep, 4 * px_all, hex);
        lg("IMAGE depth bytes=%llu sha256=%s\n", (unsigned long long)(4 * px_all), hex);
    }
    uint32_t *ecol = malloc(4 * px_all);
    float *edep = malloc(4 * px_all);
    if (!ecol || !edep) { lg("FAIL: no host memory for the expected picture\n"); return 9; }
    if (vkg6_expect(rs, n, w, h, L, ecol, edep)) { lg("FAIL: no host memory for the expected picture\n"); return 9; }
    sha_hex(ecol, 4 * px_all, hex);
    lg("EXPECTED color sha256=%s\n", hex);
    if (depth) {
        sha_hex(edep, 4 * px_all, hex);
        lg("EXPECTED depth sha256=%s\n", hex);
    }
    uint64_t wrong = compare("color", col, ecol, w, h, L, 0);
    if (depth) wrong += compare("depth", dep, (const uint32_t *)edep, w, h, L, 1);
    {
        /* what the scene covers: pixels showing a rectangle, distinct colours seen */
        uint64_t covered = 0;
        for (size_t i = 0; i < px_all; i++) covered += ecol[i] != VKG6_CLEAR_RGBA;
        lg("SCENE %u rectangle(s), %llu of %llu pixel(s) covered\n", n, (unsigned long long)covered, (unsigned long long)px_all);
    }
    if (o.dump_color && (rc = write_file(o.dump_color, col, 4 * px_all))) return rc;
    if (o.dump_depth && depth && (rc = write_file(o.dump_depth, dep, 4 * px_all))) return rc;
    if (o.preview && (rc = write_preview(o.preview, col, w, h, L))) return rc;
    if (wrong) {
        verdict("G6_RESULT=FAIL test=%s mode=%s reason=%llu word(s) differ from the expected picture", name, mode,
                (unsigned long long)wrong);
        return 14;
    }
    verdict("G6_RESULT=PASS test=%s mode=%s size=%ux%u layers=%u rects=%u: colour%s exactly as computed", name, mode,
            w, h, L, n, depth ? " and depth" : "");
    return 0;
}

/* ---- timestamps --------------------------------------------------------------------------------------- */
static uint32_t xorshift_iters(uint32_t seed, uint32_t gid, uint32_t iters)
{
    uint32_t x = seed ^ (gid * 0x9E3779B9u + 1u);
    for (uint32_t i = 0; i < iters; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; }
    return x;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int ts_test(void)
{
    struct needs nd = {0, 0, 0, 0};
    lg("vkg6: test=ts seconds=%u seed=%u\n", o.seconds, o.seed);
    int rc = open_device(&nd);
    if (rc) return rc;
    if (!g_ts_bits) { verdict("G6_RESULT=FAIL test=ts reason=the queue family has timestampValidBits 0"); return 8; }

    /* the compute (spin) pipeline */
    struct buf ob;
    if ((rc = buf_make(&ob, 64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0))) return rc;
    VkDescriptorSetLayoutBinding b;
    memset(&b, 0, sizeof b);
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dli;
    memset(&dli, 0, sizeof dli);
    dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dli.bindingCount = 1;
    dli.pBindings = &b;
    VkDescriptorSetLayout dsl;
    if (pfn_vkCreateDescriptorSetLayout(g_dev, &dli, NULL, &dsl) != VK_SUCCESS) return 10;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    VkPipelineLayout pl;
    if (pfn_vkCreatePipelineLayout(g_dev, &pli, NULL, &pl) != VK_SUCCESS) return 10;
    VkComputePipelineCreateInfo cpi;
    memset(&cpi, 0, sizeof cpi);
    cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = shader(vkg6_spin_comp_spv, sizeof vkg6_spin_comp_spv);
    cpi.stage.pName = "main";
    cpi.layout = pl;
    VkPipeline cp;
    if (!cpi.stage.module || pfn_vkCreateComputePipelines(g_dev, 0, 1, &cpi, NULL, &cp) != VK_SUCCESS) { lg("FAIL: compute pipeline\n"); return 10; }
    VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpi;
    memset(&dpi, 0, sizeof dpi);
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &psz;
    VkDescriptorPool dp;
    VkDescriptorSet cds;
    if (pfn_vkCreateDescriptorPool(g_dev, &dpi, NULL, &dp) != VK_SUCCESS) return 10;
    VkDescriptorSetAllocateInfo dai;
    memset(&dai, 0, sizeof dai);
    dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dai.descriptorPool = dp;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dsl;
    if (pfn_vkAllocateDescriptorSets(g_dev, &dai, &cds) != VK_SUCCESS) return 10;
    VkDescriptorBufferInfo dbi = {ob.b, 0, 256};
    VkWriteDescriptorSet wd;
    memset(&wd, 0, sizeof wd);
    wd.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wd.dstSet = cds;
    wd.descriptorCount = 1;
    wd.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wd.pBufferInfo = &dbi;
    pfn_vkUpdateDescriptorSets(g_dev, 1, &wd, 0, NULL);

    /* the render: two rectangles on a 256 x 256 target */
    struct vkg6_rect *rs = vkg6_scene(VKG6_SCENE, o.seed, 0x75u, 256, 256, 1, 2);
    if (!rs) return 9;
    struct buf rb;
    if ((rc = buf_make(&rb, 2 * sizeof *rs, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0))) return rc;
    memcpy(rb.map, rs, 2 * sizeof *rs);
    struct rp p;
    memset(&p, 0, sizeof p);
    if ((rc = make_rect_pipeline(&p, 0, 0, rb.b, rb.size))) return rc;
    struct img ci;
    if ((rc = img_make(&ci, VK_FORMAT_R8G8B8A8_UNORM, 256, 256, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0))) return rc;
    VkImageView cv = view_make(ci.i, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_VIEW_TYPE_2D);
    VkFramebuffer fb = cv ? fb_make(p.rp, cv, 0, 256, 256, 1) : 0;
    if (!fb) return 9;

    VkQueryPoolCreateInfo qpi;
    memset(&qpi, 0, sizeof qpi);
    qpi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpi.queryCount = 4;
    VkQueryPool qp;
    VkResult r = pfn_vkCreateQueryPool(g_dev, &qpi, NULL, &qp);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateQueryPool -> %s\n", vkres(r)); return 9; }

    /* one submit: timestamps around the compute and around the render pass */
    uint32_t iters = 1u << 16;
    uint64_t q[4], prev_end = 0;
    double span = 0;
#define TS_RECORD(it, seed_)                                                                                    \
    do {                                                                                                        \
        if ((rc = begin_cb())) return rc;                                                                       \
        pfn_vkCmdResetQueryPool(g_cb, qp, 0, 4);                                                                \
        pfn_vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);                                \
        pfn_vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp);                                        \
        pfn_vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &cds, 0, NULL);             \
        uint32_t pcv[2] = {(it), (seed_)};                                                                      \
        pfn_vkCmdPushConstants(g_cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pcv);                               \
        pfn_vkCmdDispatch(g_cb, 1, 1, 1);                                                                       \
        pfn_vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);                             \
        barrier_to_host(ob.b);                                                                                  \
        pfn_vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 2);                                \
        record_pass(&p, fb, 256, 256, 0, 0.0f, 0.0f, 256, 256, 0, 0, 2);                                       \
        pfn_vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 3);                             \
    } while (0)

    /* the kernel's length: grow iters until a submit takes 40 ms, then aim at about 150 ms (at most 400) */
    for (int k = 0; k < 12; k++) {
        TS_RECORD(iters, 1u);
        if ((rc = submit_wait(10000, &span, "ts calibration"))) return rc;
        lg("TS_CAL iters=%u cpu_ms=%.3f\n", iters, span);
        if (span >= 40.0) break;
        if (iters >= (1u << 30)) break;
        iters <<= (span < 5.0 ? 3 : 1);
    }
    if (span > 1.0) {
        double want = (double)iters * 150.0 / span;
        if (want > (double)iters * 400.0 / span) want = (double)iters * 400.0 / span;
        if (want > 2.0e9) want = 2.0e9;
        iters = (uint32_t)want;
    }
    lg("TS kernel: %u iterations (about 150 ms per submit)\n", iters);

    const uint32_t max_n = 2000;
    double *ratio = calloc(max_n, sizeof *ratio);
    if (!ratio) return 9;
    uint32_t n = 0, missing = 0, order_bad = 0, backwards = 0, results_bad = 0, over = 0, domain_ok = 0, domain_n = 0;
    double sum_gpu = 0, sum_cpu = 0, worst = 0, off_sum = 0;
    const double t_end = now_ms() + 1000.0 * o.seconds;
    while (now_ms() < t_end && n < max_n) {
        const uint32_t seed = 0x1000u + n;
        TS_RECORD(iters, seed);
        uint64_t cal0[2] = {0, 0}, cal1[2] = {0, 0}, dev0 = 0;
        VkCalibratedTimestampInfoKHR ci2[2];
        memset(ci2, 0, sizeof ci2);
        ci2[0].sType = ci2[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
        ci2[0].timeDomain = VK_TIME_DOMAIN_DEVICE_KHR;
        ci2[1].timeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
        if (g_have_calibrated && pfn_vkGetCalibratedTimestampsKHR(g_dev, 2, ci2, cal0, &dev0) != VK_SUCCESS) cal0[0] = 0;
        if ((rc = submit_wait(5000, &span, "ts"))) return rc;
        if (g_have_calibrated && pfn_vkGetCalibratedTimestampsKHR(g_dev, 2, ci2, cal1, &dev0) != VK_SUCCESS) cal1[0] = 0;
        r = pfn_vkGetQueryPoolResults(g_dev, qp, 0, 4, sizeof q, q, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        if (r != VK_SUCCESS) { lg("FAIL: vkGetQueryPoolResults -> %s\n", vkres(r)); return 11; }
        const uint32_t *ov = ob.map;
        if (ov[0] != xorshift_iters(seed, 0, iters) || ov[63] != xorshift_iters(seed, 63, iters)) results_bad++;
        const int miss = q[0] <= 1 || q[1] <= 1 || q[2] <= 1 || q[3] <= 1;
        const int order = !(q[0] <= q[1] && q[1] <= q[2] && q[2] <= q[3]);
        const int back = n > 0 && prev_end && q[0] < prev_end;
        missing += (uint32_t)miss;
        order_bad += (uint32_t)order;
        backwards += (uint32_t)back;
        const double gpu_ms = miss ? 0.0 : (double)(q[1] - q[0]) * (double)g_ts_period / 1.0e6;
        const double rt = span > 0 ? gpu_ms / span : 0;
        if (!miss && gpu_ms > span * 1.002 + 0.25) over++;
        if (rt > worst) worst = rt;
        if (!miss) { ratio[n] = rt; sum_gpu += gpu_ms; sum_cpu += span; }
        if (g_have_calibrated && cal0[0] && cal1[0] && !miss) {
            domain_n++;
            domain_ok += (uint32_t)(cal0[0] <= q[0] && q[3] <= cal1[0]);
            off_sum += ((double)q[0] - (double)cal0[0]) / 1.0e6;
        }
        if (n < 3 || n % 50 == 0 || miss || order || back)
            lg("TS i=%u q=%llu %llu %llu %llu compute_ms=%.3f render_ms=%.3f cpu_ms=%.3f ratio=%.5f%s%s%s\n", n,
               (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3],
               gpu_ms, miss ? 0.0 : (double)(q[3] - q[2]) * (double)g_ts_period / 1.0e6, span, rt,
               miss ? " MISSING" : "", order ? " ORDER" : "", back ? " BACKWARDS" : "");
        prev_end = q[3];
        n++;
    }
#undef TS_RECORD
    uint32_t good = 0;
    for (uint32_t i = 0; i < n; i++) if (ratio[i] > 0) ratio[good++] = ratio[i];
    qsort(ratio, good, sizeof *ratio, cmp_double);
    const double med = good ? ratio[good / 2] : 0, lo = good ? ratio[0] : 0;
    lg("TS_SUMMARY submits=%u missing=%u order_bad=%u backwards=%u results_bad=%u over_cpu=%u ratio_median=%.5f "
       "ratio_min=%.5f ratio_max=%.5f gpu_ms=%.1f cpu_ms=%.1f timestampPeriod=%.6f\n", n, missing, order_bad,
       backwards, results_bad, over, med, lo, worst, sum_gpu, sum_cpu, (double)g_ts_period);
    if (g_have_calibrated)
        lg("TS_DOMAIN calibrated=%u of %u submits inside [device time before, after]; mean offset of the first query "
           "from the device time before the submit %.3f ms (information)\n", domain_ok, domain_n,
           domain_n ? off_sum / domain_n : 0.0);
    else
        lg("TS_DOMAIN no calibrated timestamps (information)\n");
    const char *why = n < 10 ? "fewer than 10 submits" : missing ? "queries without a GPU time" : order_bad ? "a submit's queries out of order"
                    : backwards ? "a submit's first query before the previous one's last" : results_bad ? "the kernel's results are wrong"
                    : over ? "a GPU span longer than its CPU span" : (med < 0.95 || med > 1.002) ? "the median GPU/CPU span ratio is outside 0.95..1.002" : NULL;
    if (why) { verdict("G6_RESULT=FAIL test=ts reason=%s", why); return 14; }
    verdict("G6_RESULT=PASS test=ts submits=%u ratio_median=%.5f: monotonic, every GPU span within its CPU span", n, med);
    return 0;
}

/* ---- out-of-bounds reads -------------------------------------------------------------------------------------- */
static int oob_test(void)
{
    struct needs nd = {0, 1, 1, 1};
    lg("vkg6: test=oob\n");
    int rc = open_device(&nd);
    if (rc) return rc;
    struct buf in, small, out;
    if ((rc = buf_make(&in, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1))) return rc;
    if ((rc = buf_make(&small, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0))) return rc;
    if ((rc = buf_make(&out, 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0))) return rc;
    for (uint32_t i = 0; i < 64; i++) {
        ((uint32_t *)in.map)[i] = 0xa0000000u + i;
        ((uint32_t *)small.map)[i] = 0xb0000000u + i;
    }
    lg("OOB the mapped buffer's address 0x%016llx\n", (unsigned long long)in.addr);
    if (!in.addr) { verdict("G6_RESULT=FAIL test=oob reason=vkGetBufferDeviceAddress gave 0"); return 9; }

    VkDescriptorSetLayoutBinding b[2];
    memset(b, 0, sizeof b);
    for (uint32_t i = 0; i < 2; i++) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dli;
    memset(&dli, 0, sizeof dli);
    dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dli.bindingCount = 2;
    dli.pBindings = b;
    VkDescriptorSetLayout dsl;
    if (pfn_vkCreateDescriptorSetLayout(g_dev, &dli, NULL, &dsl) != VK_SUCCESS) return 10;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 56};
    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    VkPipelineLayout pl;
    if (pfn_vkCreatePipelineLayout(g_dev, &pli, NULL, &pl) != VK_SUCCESS) return 10;
    VkComputePipelineCreateInfo cpi;
    memset(&cpi, 0, sizeof cpi);
    cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = shader(vkg6_oob_comp_spv, sizeof vkg6_oob_comp_spv);
    cpi.stage.pName = "main";
    cpi.layout = pl;
    VkPipeline cp;
    VkResult r;
    if (!cpi.stage.module || (r = pfn_vkCreateComputePipelines(g_dev, 0, 1, &cpi, NULL, &cp)) != VK_SUCCESS) { lg("FAIL: compute pipeline\n"); return 10; }
    VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpi;
    memset(&dpi, 0, sizeof dpi);
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &psz;
    VkDescriptorPool dp;
    VkDescriptorSet ds;
    if (pfn_vkCreateDescriptorPool(g_dev, &dpi, NULL, &dp) != VK_SUCCESS) return 10;
    VkDescriptorSetAllocateInfo dai;
    memset(&dai, 0, sizeof dai);
    dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dai.descriptorPool = dp;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dsl;
    if (pfn_vkAllocateDescriptorSets(g_dev, &dai, &ds) != VK_SUCCESS) return 10;
    VkDescriptorBufferInfo dbi[2] = {{small.b, 0, 256}, {out.b, 0, 1024}};
    VkWriteDescriptorSet wd[2];
    memset(wd, 0, sizeof wd);
    for (uint32_t i = 0; i < 2; i++) {
        wd[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wd[i].dstSet = ds;
        wd[i].dstBinding = i;
        wd[i].descriptorCount = 1;
        wd[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wd[i].pBufferInfo = &dbi[i];
    }
    pfn_vkUpdateDescriptorSets(g_dev, 2, wd, 0, NULL);

    /* unmapped: inside the low 2^36 Mesa keeps for robustness, away from its zero and scratch pages at 2^32 and
     * below every heap, the J715 driver ranges (0x10_0200_0000.., 0x70_0000_0000..) and the USC window (2^40) */
    struct { uint64_t in_addr, oob[4]; uint32_t idx[4]; } pc = {
        in.addr, {0x0000000300001000ull, 0x0000000812345000ull, 0x0000000c00000040ull, 0x0000000f0000ff00ull},
        {16u, 4096u, 1u << 20, 0x0fffffffu}};
    int wrong = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) { /* the device after the reads: the same dispatch with every address mapped */
            for (int i = 0; i < 4; i++) { pc.oob[i] = in.addr; pc.idx[i] = 0; }
        }
        memset(out.map, 0xee, 1024);
        if ((rc = begin_cb())) return rc;
        pfn_vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp);
        pfn_vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
        pfn_vkCmdPushConstants(g_cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        pfn_vkCmdDispatch(g_cb, 1, 1, 1);
        barrier_to_host(out.b);
        double span = 0;
        if ((rc = submit_wait(10000, &span, pass ? "oob control" : "oob"))) {
            verdict("G6_RESULT=FAIL test=oob reason=the %s dispatch did not complete (the device lost?)", pass ? "control" : "out-of-bounds");
            return rc;
        }
        const uint32_t *o4 = out.map;
        for (uint32_t t = 0; t < 16; t++)
            for (uint32_t c = 0; c < 4; c++) {
                const uint32_t want[4] = {
                    0xa0000000u + 4 * t + c,
                    pass ? 0xa0000000u + 4 * (t >> 2) + c : 0u,
                    0xb0000000u + 4 * t + c,
                    pass ? 0xb0000000u + 4 * (t >> 2) + c : 0u};
                for (uint32_t s = 0; s < 4; s++) {
                    const uint32_t got = o4[4 * (16 * s + t) + c];
                    if (got != want[s]) {
                        if (wrong < 8)
                            lg("OOB pass %d slot %u thread %u word %u got %08x want %08x\n", pass, s, t, c, got, want[s]);
                        wrong++;
                    }
                }
            }
        if (pass == 0)
            for (uint32_t a = 0; a < 4; a++)
                lg("OOB_READ address=0x%016llx words at +0: %08x %08x %08x %08x\n",
                   (unsigned long long)pc.oob[a], o4[4 * (16 + a)], o4[4 * (16 + a) + 1], o4[4 * (16 + a) + 2], o4[4 * (16 + a) + 3]);
        lg("OOB pass %d (%s): %.1f ms, %d word(s) wrong so far\n", pass, pass ? "control after the reads" : "the reads", span, wrong);
    }
    if (wrong) { verdict("G6_RESULT=FAIL test=oob reason=%d word(s) differ (unmapped reads must give zeros)", wrong); return 14; }
    verdict("G6_RESULT=PASS test=oob: unmapped reads and reads past the range gave zeros, the device still works");
    return 0;
}

/* ---- main ------------------------------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    QueryPerformanceFrequency(&g_qpf);
    o.seed = 1;
    o.seconds = 40;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
#define TAKE(field) do { if (!v) { printf("%s needs a value\n", a); return 1; } field; i++; } while (0)
        if (!strcmp(a, "--test")) TAKE(o.test = !strcmp(v, "cube") ? T_CUBE : !strcmp(v, "array") ? T_ARRAY : !strcmp(v, "pb") ? T_PB
                                              : !strcmp(v, "ts") ? T_TS : !strcmp(v, "oob") ? T_OOB : T_NONE);
        else if (!strcmp(a, "--icd")) TAKE(o.icd = v);
        else if (!strcmp(a, "--icd-sha256")) TAKE(o.icd_sha = v);
        else if (!strcmp(a, "--luid")) TAKE(o.luid = v);
        else if (!strcmp(a, "--size")) TAKE(o.size = (uint32_t)strtoul(v, NULL, 0));
        else if (!strcmp(a, "--layers")) TAKE(o.layers = (uint32_t)strtoul(v, NULL, 0));
        else if (!strcmp(a, "--rects")) TAKE(o.rects = (uint32_t)strtoul(v, NULL, 0));
        else if (!strcmp(a, "--seed")) TAKE(o.seed = (uint32_t)strtoul(v, NULL, 0));
        else if (!strcmp(a, "--seconds")) TAKE(o.seconds = (uint32_t)strtoul(v, NULL, 0));
        else if (!strcmp(a, "--split")) TAKE(o.split = (uint32_t)strtoul(v, NULL, 0));
        else if (!strcmp(a, "--per-layer")) {
            o.per_layer_set = 1;
            if (v && v[0] >= '0' && v[0] <= '9') { o.per_layer = (uint32_t)strtoul(v, NULL, 0); i++; }
        }
        else if (!strcmp(a, "--heavy")) o.heavy = 1;
        else if (!strcmp(a, "--dump-color")) TAKE(o.dump_color = v);
        else if (!strcmp(a, "--dump-depth")) TAKE(o.dump_depth = v);
        else if (!strcmp(a, "--preview")) TAKE(o.preview = v);
        else if (!strcmp(a, "--log")) TAKE(o.log = v);
        else if (!strcmp(a, "--timeout-ms")) TAKE(g_watchdog_ms = (DWORD)strtoul(v, NULL, 0));
        else { printf("unknown option %s (see the comment at the top of vkg6.c)\n", a); return 1; }
#undef TAKE
    }
    if (o.test == T_NONE) { printf("usage: vkg6 --test cube|array|pb|ts|oob [options]\n"); return 1; }
    if (!o.size) o.size = o.test == T_CUBE ? 256u : o.test == T_ARRAY ? 32u : 4096u;
    if (!o.layers) o.layers = 2048u;
    if (!o.rects) o.rects = o.test == T_CUBE ? 8u : o.test == T_ARRAY ? 2u : 96u;
    if (o.split > 64 || o.rects > (1u << 20)) { printf("--split at most 64, --rects at most 2^20\n"); return 1; }
    if (o.log)
        g_log = CreateFileA(o.log, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (!!o.icd != !!o.icd_sha || (o.icd_sha && strlen(o.icd_sha) != 64)) {
        printf("--icd and --icd-sha256 (64 hex digits) go together\n");
        return 1;
    }
    char sha[65] = {0};
    if (o.icd_sha)
        for (int k = 0; k < 64; k++) sha[k] = (char)(o.icd_sha[k] >= 'A' && o.icd_sha[k] <= 'F' ? o.icd_sha[k] - 'A' + 'a' : o.icd_sha[k]);
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    lg("vkg6: watchdog %lu ms; ASAHI_MESA_DEBUG=[%s] AURORA_MESA_DEBUG=[%s]\n", (unsigned long)g_watchdog_ms,
       getenv("ASAHI_MESA_DEBUG") ? getenv("ASAHI_MESA_DEBUG") : "", getenv("AURORA_MESA_DEBUG") ? getenv("AURORA_MESA_DEBUG") : "");
    if (o.icd) {
        int rc = icd_load(o.icd, sha);
        if (rc) { verdict("G6_RESULT=FAIL test=? reason=the ICD pin (exit %d)", rc); return rc; }
    }
    int rc = o.test == T_TS ? ts_test() : o.test == T_OOB ? oob_test() : render_test();
    if (rc && !g_verdict) lg("G6_RESULT=FAIL test=%s reason=exit %d before a verdict\n",
                           o.test == T_TS ? "ts" : o.test == T_OOB ? "oob" : o.test == T_CUBE ? "cube" : o.test == T_ARRAY ? "array" : "pb", rc);
    if (g_dev) pfn_vkDeviceWaitIdle(g_dev);
    /* the process exits without tearing every object down: the driver reclaims them with the device */
    return rc;
}
