/* SPDX-License-Identifier: MIT */
/*
 * vkprobe -- minimal headless Vulkan enumeration probe.
 *
 * Purpose: bringup diagnostic for Windows-on-Apple-Silicon. `vulkaninfo` is a
 * large C++ program; when it fails we cannot tell whether the fault is in the
 * Vulkan stack or in vulkaninfo itself (observed on windows-build-host: `--help` prints
 * fine but `--summary` dies with 0xC0000005 against BOTH our cross-built
 * loader and the official System32 loader 1.4.309 -- i.e. a vulkaninfo bug).
 *
 * This probe is pure C99, creates NO window and NO surface, links only against
 * kernel32, and resolves every Vulkan entry point dynamically from
 * vulkan-1.dll. It therefore exercises exactly the path that matters for
 * bringup -- loader init, ICD discovery, instance creation, physical-device
 * enumeration, queue-family and memory-heap reporting -- and nothing else.
 *
 * Exit codes are distinct so a caller can tell failures apart:
 *   0 ok, 2 no vulkan-1.dll, 3 no vkGetInstanceProcAddr, 4 vkCreateInstance
 *   failed, 5 enumerate failed, 6 zero physical devices.
 *
 * Each device also gets one "identity" line: its adapter LUID
 * (VkPhysicalDeviceIDProperties) and its driver's ID, name and info string
 * (VkPhysicalDeviceDriverProperties). On a machine with two WDDM adapters for
 * one GPU, that is what tells which driver -- and which adapter -- answered;
 * the device ID alone is the same for both. icdprobe prints the same line for
 * a pinned ICD, so a caller can match a loader-listed device to that ICD.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

/* Vulkan handles/enums we need, declared locally so this file has no
 * dependency on the Vulkan SDK headers being installed. Values are from
 * vulkan_core.h and are ABI-stable by definition (they are baked into every
 * shipped ICD). */
typedef void *VkInstance_T;      typedef VkInstance_T *VkInstance;
typedef void *VkPhysicalDevice_T; typedef VkPhysicalDevice_T *VkPhysicalDevice;
typedef int VkResult;
#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256
#define VK_UUID_SIZE 16
#define VK_MAX_MEMORY_TYPES 32
#define VK_MAX_MEMORY_HEAPS 16

typedef struct { unsigned sType; const void *pNext; const char *pApplicationName;
    unsigned applicationVersion; const char *pEngineName; unsigned engineVersion;
    unsigned apiVersion; } VkApplicationInfo;
typedef struct { unsigned sType; const void *pNext; unsigned flags;
    const VkApplicationInfo *pApplicationInfo; unsigned enabledLayerCount;
    const char *const *ppEnabledLayerNames; unsigned enabledExtensionCount;
    const char *const *ppEnabledExtensionNames; } VkInstanceCreateInfo;

typedef struct { unsigned maxImageDimension1D, maxImageDimension2D, maxImageDimension3D,
    maxImageDimensionCube, maxImageArrayLayers; unsigned char _rest[1024]; } VkPhysicalDeviceLimits_pad;
typedef struct { unsigned char _pad[256]; } VkPhysicalDeviceSparseProperties_pad;

/* VkPhysicalDeviceProperties: only the leading fields are read, but the struct
 * must be large enough for the driver to fill safely -- limits/sparse are
 * padded generously rather than transcribed, since we never read them. */
typedef struct {
    unsigned apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    unsigned char pipelineCacheUUID[VK_UUID_SIZE];
    unsigned char limits_and_sparse[4096];
} VkPhysicalDeviceProperties_local;

typedef struct { unsigned propertyFlags; unsigned heapIndex; } VkMemoryType_local;
typedef struct { unsigned long long size; unsigned flags; unsigned _pad; } VkMemoryHeap_local;
typedef struct {
    unsigned memoryTypeCount; VkMemoryType_local memoryTypes[VK_MAX_MEMORY_TYPES];
    unsigned memoryHeapCount; VkMemoryHeap_local memoryHeaps[VK_MAX_MEMORY_HEAPS];
} VkPhysicalDeviceMemoryProperties_local;

typedef struct { unsigned queueFlags, queueCount, timestampValidBits;
    unsigned w, h, d; } VkQueueFamilyProperties_local;

typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (__stdcall *PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (__stdcall *PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (__stdcall *PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (__stdcall *PFN_vkEnumeratePhysicalDevices)(VkInstance, unsigned *, VkPhysicalDevice *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, unsigned *, VkQueueFamilyProperties_local *);
typedef VkResult (__stdcall *PFN_vkEnumerateInstanceExtensionProperties)(const char *, unsigned *, void *);

/* The identity line: Vulkan 1.1 (ID) and 1.2 (driver) properties. */
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 1000059001
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES 1000071004
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES 1000196000
#define VK_LUID_SIZE 8
#define VK_MAX_DRIVER_NAME_SIZE 256
#define VK_MAX_DRIVER_INFO_SIZE 256
#define VK_API_VERSION_1_0 (1u << 22)
#define VK_API_VERSION_1_1 ((1u << 22) | (1u << 12))
#define VK_API_VERSION_1_2 ((1u << 22) | (2u << 12))
typedef struct { unsigned sType; void *pNext; VkPhysicalDeviceProperties_local properties; } VkPhysicalDeviceProperties2_local;
typedef struct { unsigned sType; void *pNext; unsigned char deviceUUID[VK_UUID_SIZE];
    unsigned char driverUUID[VK_UUID_SIZE]; unsigned char deviceLUID[VK_LUID_SIZE];
    unsigned deviceNodeMask; unsigned deviceLUIDValid; } VkPhysicalDeviceIDProperties_local;
typedef struct { unsigned sType; void *pNext; unsigned driverID;
    char driverName[VK_MAX_DRIVER_NAME_SIZE]; char driverInfo[VK_MAX_DRIVER_INFO_SIZE];
    unsigned char conformanceVersion[4]; } VkPhysicalDeviceDriverProperties_local;
typedef VkResult (__stdcall *PFN_vkEnumerateInstanceVersion)(unsigned *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceProperties2)(VkPhysicalDevice, VkPhysicalDeviceProperties2_local *);

static unsigned api_minor(unsigned v) { return (v >> 22) == 1 ? (v >> 12) & 0x3ff : 0; }

/* A driver string for one line: no brackets or control characters. */
static void clean(char *s, size_t n)
{
    s[n - 1] = '\0';
    for (; *s; s++)
        if (*s == '[' || *s == ']' || (unsigned char)*s < 0x20) *s = '?';
}

/* "identity   : deviceID=0x8132 luid=HHHHHHHH:LLLLLLLL luidValid=1 nodeMask=1
 *  driverID=35 driverName=[...] driverInfo=[...]", or why it is missing.
 * The ID properties need Vulkan 1.1 from both the instance and the device, the
 * driver properties 1.2 from both. */
static void print_identity(PFN_vkGetPhysicalDeviceProperties2 getProps2, unsigned inst_minor,
                           VkPhysicalDevice dev, const VkPhysicalDeviceProperties_local *p)
{
    unsigned minor = api_minor(p->apiVersion) < inst_minor ? api_minor(p->apiVersion) : inst_minor;
    if (!getProps2 || minor < 1) {
        printf("  identity   : deviceID=0x%04x unavailable (instance 1.%u, device 1.%u)\n",
               p->deviceID, inst_minor, api_minor(p->apiVersion));
        return;
    }
    VkPhysicalDeviceDriverProperties_local drv;
    VkPhysicalDeviceIDProperties_local id;
    VkPhysicalDeviceProperties2_local p2;
    memset(&drv, 0, sizeof drv);
    memset(&id, 0, sizeof id);
    memset(&p2, 0, sizeof p2);
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    id.pNext = minor >= 2 ? &drv : NULL;
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &id;
    getProps2(dev, &p2);
    clean(drv.driverName, sizeof drv.driverName);
    clean(drv.driverInfo, sizeof drv.driverInfo);
    const unsigned char *l = id.deviceLUID;
    unsigned low = l[0] | l[1] << 8 | l[2] << 16 | (unsigned)l[3] << 24;
    unsigned high = l[4] | l[5] << 8 | l[6] << 16 | (unsigned)l[7] << 24;
    printf("  identity   : deviceID=0x%04x luid=%08x:%08x luidValid=%u nodeMask=%u driverID=%u "
           "driverName=[%s] driverInfo=[%s]\n", p->deviceID, high, low, id.deviceLUIDValid ? 1u : 0u,
           id.deviceNodeMask, drv.driverID, drv.driverName, drv.driverInfo);
}

static const char *devtype(unsigned t)
{
    switch (t) {
    case 0: return "Other";
    case 1: return "IntegratedGpu";
    case 2: return "DiscreteGpu";
    case 3: return "VirtualGpu";
    case 4: return "Cpu";
    default: return "Unknown";
    }
}

int main(void)
{
    /* Unbuffered: if a driver call never returns or kills the process, every
     * line before it is already in the log. */
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) {
        printf("FAIL: LoadLibraryA(vulkan-1.dll) err=%lu\n", GetLastError());
        return 2;
    }
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(vk, path, MAX_PATH);
    printf("loader: %s\n", path);

    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    if (!gipa) { printf("FAIL: no vkGetInstanceProcAddr\n"); return 3; }

    PFN_vkCreateInstance createInstance =
        (PFN_vkCreateInstance)(void *)gipa(NULL, "vkCreateInstance");
    if (!createInstance) { printf("FAIL: no vkCreateInstance\n"); return 3; }

    /* apiVersion 1.0 keeps this probe loadable against the oldest possible
     * loader; a 1.1+ ICD reports its true version via properties.apiVersion.
     * A loader that reports 1.2 or later is asked for 1.2, which the identity
     * line needs (the loader hands a 1.0-only driver 1.0 itself). */
    unsigned loader_version = VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion enumVersion =
        (PFN_vkEnumerateInstanceVersion)(void *)gipa(NULL, "vkEnumerateInstanceVersion");
    if (!enumVersion || enumVersion(&loader_version) != VK_SUCCESS)
        loader_version = VK_API_VERSION_1_0;
    printf("loader instance version: %u.%u.%u\n", (loader_version >> 22) & 0x7f,
           (loader_version >> 12) & 0x3ff, loader_version & 0xfff);
    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "vkprobe";
    app.apiVersion = api_minor(loader_version) >= 2 ? VK_API_VERSION_1_2
                   : api_minor(loader_version) == 1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;

    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    VkInstance inst = NULL;
    VkResult r = createInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateInstance -> %d\n", r); return 4; }
    printf("instance: created\n");

    PFN_vkEnumeratePhysicalDevices enumDevs =
        (PFN_vkEnumeratePhysicalDevices)(void *)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)(void *)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties getMem =
        (PFN_vkGetPhysicalDeviceMemoryProperties)(void *)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getQF =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)(void *)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!enumDevs || !getProps) { printf("FAIL: missing enumeration entry points\n"); return 3; }
    PFN_vkGetPhysicalDeviceProperties2 getProps2 = api_minor(app.apiVersion) >= 1
        ? (PFN_vkGetPhysicalDeviceProperties2)(void *)gipa(inst, "vkGetPhysicalDeviceProperties2") : NULL;

    unsigned n = 0;
    r = enumDevs(inst, &n, NULL);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices -> %d\n", r); return 5; }
    printf("physical devices: %u\n", n);
    if (n == 0) { printf("FAIL: zero physical devices\n"); return 6; }
    if (n > 16) n = 16;

    VkPhysicalDevice devs[16];
    r = enumDevs(inst, &n, devs);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices(fill) -> %d\n", r); return 5; }

    for (unsigned i = 0; i < n; i++) {
        VkPhysicalDeviceProperties_local p;
        memset(&p, 0, sizeof p);
        getProps(devs[i], &p);
        printf("\ndevice %u: %s\n", i, p.deviceName);
        printf("  type       : %s\n", devtype(p.deviceType));
        printf("  apiVersion : %u.%u.%u\n", (p.apiVersion >> 22) & 0x7f,
               (p.apiVersion >> 12) & 0x3ff, p.apiVersion & 0xfff);
        printf("  driverVer  : 0x%08x\n", p.driverVersion);
        printf("  vendorID   : 0x%04x  deviceID: 0x%04x\n", p.vendorID, p.deviceID);
        print_identity(getProps2, api_minor(app.apiVersion), devs[i], &p);

        if (getQF) {
            unsigned q = 0;
            getQF(devs[i], &q, NULL);
            if (q > 8) q = 8;
            VkQueueFamilyProperties_local qf[8];
            memset(qf, 0, sizeof qf);
            getQF(devs[i], &q, qf);
            printf("  queue families: %u\n", q);
            for (unsigned k = 0; k < q; k++)
                printf("    [%u] count=%u flags=0x%x%s%s%s\n", k, qf[k].queueCount,
                       qf[k].queueFlags,
                       (qf[k].queueFlags & 1) ? " GRAPHICS" : "",
                       (qf[k].queueFlags & 2) ? " COMPUTE" : "",
                       (qf[k].queueFlags & 4) ? " TRANSFER" : "");
        }
        if (getMem) {
            VkPhysicalDeviceMemoryProperties_local m;
            memset(&m, 0, sizeof m);
            getMem(devs[i], &m);
            printf("  memory heaps: %u\n", m.memoryHeapCount);
            for (unsigned k = 0; k < m.memoryHeapCount && k < VK_MAX_MEMORY_HEAPS; k++)
                printf("    [%u] %.2f MiB flags=0x%x%s\n", k,
                       (double)m.memoryHeaps[k].size / (1024.0 * 1024.0),
                       m.memoryHeaps[k].flags,
                       (m.memoryHeaps[k].flags & 1) ? " DEVICE_LOCAL" : "");
        }
    }

    PFN_vkDestroyInstance destroyInstance =
        (PFN_vkDestroyInstance)(void *)gipa(inst, "vkDestroyInstance");
    if (destroyInstance) destroyInstance(inst, NULL);
    printf("\nOK\n");
    return 0;
}
