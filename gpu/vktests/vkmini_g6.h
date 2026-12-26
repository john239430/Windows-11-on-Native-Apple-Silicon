/* SPDX-License-Identifier: MIT */
/*
 * vkmini_g6.h -- the extra Vulkan ABI that vkg6.c needs, on top of vkmini.h.
 *
 * Same rule as vkmini.h: no Vulkan SDK headers; every structure transcribed
 * from vulkan_core.h, every one passed to a driver checked by size at compile
 * time. The offsets are checked too, member by member, against vulkan_core.h
 * on the build host (tools: vkmini_g6_check.py in this folder; it compiles
 * offsetof() of every member below in both worlds and compares them). Kept
 * apart from vkmini.h so that the probes that share vkmini.h do not change.
 *
 * Large structures whose members vkg6 never names are declared as arrays of
 * VkBool32 with the indices it uses (VkPhysicalDeviceFeatures,
 * VkPhysicalDeviceVulkan12Features): the checker compares those indices with
 * the real members' offsets.
 */
#ifndef VKMINI_G6_H
#define VKMINI_G6_H

#include "vkmini.h"

typedef uint64_t VkQueryPool;
typedef uint64_t VkDeviceAddress;

/* ---- sType -------------------------------------------------------------- */
#define VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO                    11
#define VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO  25
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES       51
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2                1000059000
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2              1000059001
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO                1000060000
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES             1000071004
#define VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR             1000184000
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES         1000196000
#define VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO                1000244001
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT 1000286000

/* ---- enums and flags ------------------------------------------------------ */
#define VK_TRUE                                   1u
#define VK_API_VERSION_1_2                        ((1u << 22) | (2u << 12))
#define VK_FORMAT_D32_SFLOAT                      126
#define VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT 0x20
#define VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT       0x10
#define VK_IMAGE_VIEW_TYPE_2D_ARRAY               5
#define VK_IMAGE_ASPECT_DEPTH_BIT                 2
#define VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL 3
#define VK_PIPELINE_STAGE_VERTEX_SHADER_BIT       0x00008
#define VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT 0x00100
#define VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT 0x00200
#define VK_PIPELINE_STAGE_ALL_COMMANDS_BIT        0x10000
#define VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT  0x0200
#define VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT 0x0400
#define VK_ACCESS_MEMORY_READ_BIT                 0x8000
#define VK_ACCESS_MEMORY_WRITE_BIT                0x10000
#define VK_COMPARE_OP_LESS                        1
#define VK_STENCIL_OP_KEEP                        0
#define VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT 0x20000
#define VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT     0x2
#define VK_QUERY_TYPE_TIMESTAMP                   2
#define VK_QUERY_RESULT_64_BIT                    0x1
#define VK_QUERY_RESULT_WAIT_BIT                  0x2
#define VK_TIME_DOMAIN_DEVICE_KHR                 0
#define VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR 3

/* Offsets inside VkPhysicalDeviceProperties (limits.*), checked against
 * vulkan_core.h by vkmini_g6_check.py. */
#define VKMINI_LIMITS_MAX_IMAGE_ARRAY_LAYERS_OFFSET     312
#define VKMINI_LIMITS_TIMESTAMP_COMPUTE_AND_GRAPHICS_OFFSET 716
#define VKMINI_LIMITS_TIMESTAMP_PERIOD_OFFSET           720
#define VKMINI_LIMITS_MAX_FRAMEBUFFER_LAYERS_OFFSET     668

/* ---- structures -------------------------------------------------------- */
typedef struct { uint32_t sType; void *pNext; VkPhysicalDeviceProperties_local properties;
} VkPhysicalDeviceProperties2_local;

#define VK_LUID_SIZE 8
#define VK_MAX_DRIVER_NAME_SIZE 256
#define VK_MAX_DRIVER_INFO_SIZE 256
typedef struct { uint32_t sType; void *pNext; uint8_t deviceUUID[VK_UUID_SIZE];
    uint8_t driverUUID[VK_UUID_SIZE]; uint8_t deviceLUID[VK_LUID_SIZE];
    uint32_t deviceNodeMask; VkBool32 deviceLUIDValid; } VkPhysicalDeviceIDProperties;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceIDProperties, 64);

typedef struct { uint8_t major, minor, subminor, patch; } VkConformanceVersion;
typedef struct { uint32_t sType; void *pNext; uint32_t driverID;
    char driverName[VK_MAX_DRIVER_NAME_SIZE]; char driverInfo[VK_MAX_DRIVER_INFO_SIZE];
    VkConformanceVersion conformanceVersion; } VkPhysicalDeviceDriverProperties;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceDriverProperties, 536);

/* VkPhysicalDeviceFeatures: 55 VkBool32 in declaration order. */
#define VKMINI_F_ROBUST_BUFFER_ACCESS 0
#define VKMINI_F_SHADER_INT64         40
typedef struct { VkBool32 f[55]; } VkPhysicalDeviceFeatures;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceFeatures, 220);

typedef struct { uint32_t sType; void *pNext; VkPhysicalDeviceFeatures features; } VkPhysicalDeviceFeatures2;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceFeatures2, 240);

/* VkPhysicalDeviceVulkan12Features: 47 VkBool32 after sType/pNext. */
#define VKMINI_F12_SCALAR_BLOCK_LAYOUT 31
#define VKMINI_F12_HOST_QUERY_RESET    36
#define VKMINI_F12_BUFFER_DEVICE_ADDRESS 38
#define VKMINI_F12_SHADER_OUTPUT_LAYER 45
typedef struct { uint32_t sType; void *pNext; VkBool32 f[47]; } VkPhysicalDeviceVulkan12Features;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceVulkan12Features, 208);

typedef struct { uint32_t sType; void *pNext; VkBool32 robustBufferAccess2, robustImageAccess2,
    nullDescriptor; } VkPhysicalDeviceRobustness2FeaturesEXT;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceRobustness2FeaturesEXT, 32);

typedef struct { uint32_t sType; const void *pNext; VkBuffer buffer; } VkBufferDeviceAddressInfo;
VKMINI_ASSERT_SIZE(VkBufferDeviceAddressInfo, 24);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t deviceMask; } VkMemoryAllocateFlagsInfo;
VKMINI_ASSERT_SIZE(VkMemoryAllocateFlagsInfo, 24);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queryType;
    uint32_t queryCount; VkFlags pipelineStatistics; } VkQueryPoolCreateInfo;
VKMINI_ASSERT_SIZE(VkQueryPoolCreateInfo, 32);

typedef struct { uint32_t failOp, passOp, depthFailOp, compareOp, compareMask, writeMask,
    reference; } VkStencilOpState;
VKMINI_ASSERT_SIZE(VkStencilOpState, 28);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkBool32 depthTestEnable,
    depthWriteEnable; uint32_t depthCompareOp; VkBool32 depthBoundsTestEnable, stencilTestEnable;
    VkStencilOpState front, back; float minDepthBounds, maxDepthBounds;
} VkPipelineDepthStencilStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineDepthStencilStateCreateInfo, 104);

typedef struct { uint32_t sType; const void *pNext; uint32_t timeDomain; } VkCalibratedTimestampInfoKHR;
VKMINI_ASSERT_SIZE(VkCalibratedTimestampInfoKHR, 24);

/* ---- entry points ------------------------------------------------------ */
typedef void (__stdcall *PFN_vkGetPhysicalDeviceProperties2)(VkPhysicalDevice, VkPhysicalDeviceProperties2_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceFeatures2)(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *);
typedef VkDeviceAddress (__stdcall *PFN_vkGetBufferDeviceAddress)(VkDevice, const VkBufferDeviceAddressInfo *);
typedef VkResult (__stdcall *PFN_vkCreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const void *, VkQueryPool *);
typedef void (__stdcall *PFN_vkDestroyQueryPool)(VkDevice, VkQueryPool, const void *);
typedef void (__stdcall *PFN_vkCmdResetQueryPool)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t);
typedef void (__stdcall *PFN_vkCmdWriteTimestamp)(VkCommandBuffer, VkFlags, VkQueryPool, uint32_t);
typedef VkResult (__stdcall *PFN_vkGetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void *,
                                                        VkDeviceSize, VkFlags);
typedef VkResult (__stdcall *PFN_vkGetCalibratedTimestampsKHR)(VkDevice, uint32_t, const VkCalibratedTimestampInfoKHR *,
                                                               uint64_t *, uint64_t *);
typedef void (__stdcall *PFN_vkCmdBindDescriptorSets_g6)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t,
                                                         const VkDescriptorSet *, uint32_t, const uint32_t *);

#endif /* VKMINI_G6_H */
