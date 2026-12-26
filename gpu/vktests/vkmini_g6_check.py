#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check vkmini_g6.h against a real vulkan_core.h, member by member.

    python3 vkmini_g6_check.py VULKAN_INCLUDE_DIR [CC]

Builds two host programs: one with vulkan_core.h, one with vkmini.h + vkmini_g6.h, each printing the size and
the offset of every member vkg6.c uses, the indices vkmini_g6.h gives the VkBool32 arrays, the limits offsets and
the constants; the outputs must be equal. Host sizes equal the Windows ARM64 ones here: no member is a C long.
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

# (mini struct, real struct, members)
STRUCTS = [
    ('VkPhysicalDeviceIDProperties', 'VkPhysicalDeviceIDProperties',
     'sType pNext deviceUUID driverUUID deviceLUID deviceNodeMask deviceLUIDValid'),
    ('VkPhysicalDeviceDriverProperties', 'VkPhysicalDeviceDriverProperties',
     'sType pNext driverID driverName driverInfo conformanceVersion'),
    ('VkPhysicalDeviceRobustness2FeaturesEXT', 'VkPhysicalDeviceRobustness2FeaturesEXT',
     'sType pNext robustBufferAccess2 robustImageAccess2 nullDescriptor'),
    ('VkBufferDeviceAddressInfo', 'VkBufferDeviceAddressInfo', 'sType pNext buffer'),
    ('VkMemoryAllocateFlagsInfo', 'VkMemoryAllocateFlagsInfo', 'sType pNext flags deviceMask'),
    ('VkQueryPoolCreateInfo', 'VkQueryPoolCreateInfo', 'sType pNext flags queryType queryCount pipelineStatistics'),
    ('VkStencilOpState', 'VkStencilOpState', 'failOp passOp depthFailOp compareOp compareMask writeMask reference'),
    ('VkPipelineDepthStencilStateCreateInfo', 'VkPipelineDepthStencilStateCreateInfo',
     'sType pNext flags depthTestEnable depthWriteEnable depthCompareOp depthBoundsTestEnable stencilTestEnable '
     'front back minDepthBounds maxDepthBounds'),
    ('VkCalibratedTimestampInfoKHR', 'VkCalibratedTimestampInfoKHR', 'sType pNext timeDomain'),
    ('VkPhysicalDeviceFeatures2', 'VkPhysicalDeviceFeatures2', 'sType pNext features'),
    ('VkPhysicalDeviceVulkan12Features', 'VkPhysicalDeviceVulkan12Features', 'sType pNext'),
    ('VkPhysicalDeviceFeatures', 'VkPhysicalDeviceFeatures', ''),
]
# leading members only: the mini struct pads the rest
LEADING = [
    ('VkPhysicalDeviceProperties2_local', 'VkPhysicalDeviceProperties2', 'sType pNext properties'),
    ('VkPhysicalDeviceProperties_local', 'VkPhysicalDeviceProperties',
     'apiVersion driverVersion vendorID deviceID deviceType deviceName pipelineCacheUUID'),
]
# index macros of the VkBool32 arrays: (mini macro, real struct, real member, header bytes before the array)
INDICES = [
    ('VKMINI_F_ROBUST_BUFFER_ACCESS', 'VkPhysicalDeviceFeatures', 'robustBufferAccess', 0),
    ('VKMINI_F_SHADER_INT64', 'VkPhysicalDeviceFeatures', 'shaderInt64', 0),
    ('VKMINI_F12_SCALAR_BLOCK_LAYOUT', 'VkPhysicalDeviceVulkan12Features', 'scalarBlockLayout', 16),
    ('VKMINI_F12_HOST_QUERY_RESET', 'VkPhysicalDeviceVulkan12Features', 'hostQueryReset', 16),
    ('VKMINI_F12_BUFFER_DEVICE_ADDRESS', 'VkPhysicalDeviceVulkan12Features', 'bufferDeviceAddress', 16),
    ('VKMINI_F12_SHADER_OUTPUT_LAYER', 'VkPhysicalDeviceVulkan12Features', 'shaderOutputLayer', 16),
]
OFFSETS = [
    ('VKMINI_LIMITS_MAX_IMAGE_ARRAY_LAYERS_OFFSET', 'limits.maxImageArrayLayers'),
    ('VKMINI_LIMITS_TIMESTAMP_COMPUTE_AND_GRAPHICS_OFFSET', 'limits.timestampComputeAndGraphics'),
    ('VKMINI_LIMITS_TIMESTAMP_PERIOD_OFFSET', 'limits.timestampPeriod'),
    ('VKMINI_LIMITS_MAX_FRAMEBUFFER_LAYERS_OFFSET', 'limits.maxFramebufferLayers'),
]
CONSTANTS = '''VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO
VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO
VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR
VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO
VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT VK_FORMAT_D32_SFLOAT
VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT VK_IMAGE_VIEW_TYPE_2D_ARRAY
VK_IMAGE_ASPECT_DEPTH_BIT VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL VK_PIPELINE_STAGE_VERTEX_SHADER_BIT
VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
VK_PIPELINE_STAGE_ALL_COMMANDS_BIT VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT VK_ACCESS_MEMORY_READ_BIT VK_ACCESS_MEMORY_WRITE_BIT
VK_COMPARE_OP_LESS VK_STENCIL_OP_KEEP VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT VK_QUERY_TYPE_TIMESTAMP VK_QUERY_RESULT_64_BIT VK_QUERY_RESULT_WAIT_BIT
VK_TIME_DOMAIN_DEVICE_KHR VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR VK_LUID_SIZE VK_MAX_DRIVER_NAME_SIZE
VK_MAX_DRIVER_INFO_SIZE VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO VK_FORMAT_R8G8B8A8_UNORM
VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
VK_PIPELINE_STAGE_TRANSFER_BIT VK_PIPELINE_STAGE_HOST_BIT VK_ACCESS_HOST_READ_BIT
VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT VK_ACCESS_SHADER_WRITE_BIT VK_ACCESS_SHADER_READ_BIT
VK_ACCESS_TRANSFER_READ_BIT VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
VK_BUFFER_USAGE_TRANSFER_DST_BIT VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT VK_IMAGE_USAGE_TRANSFER_SRC_BIT
VK_TRUE VK_API_VERSION_1_2'''.split()


def program(real):
    out = ['#include <stdio.h>', '#include <stddef.h>']
    if real:
        out += ['#define VK_NO_PROTOTYPES', '#define __stdcall', '#include <vulkan/vulkan_core.h>']
    else:
        out += ['#define __stdcall', '#include "vkmini_g6.h"']
    out.append('int main(void) {')
    for mini, realn, members in STRUCTS:
        s = realn if real else mini
        out.append(f'printf("sizeof {mini} %zu\\n", sizeof({s}));')
        for m in members.split():
            out.append(f'printf("offsetof {mini}.{m} %zu\\n", offsetof({s}, {m}));')
    for mini, realn, members in LEADING:
        s = realn if real else mini
        for m in members.split():
            out.append(f'printf("offsetof {mini}.{m} %zu\\n", offsetof({s}, {m}));')
    for macro, realn, member, head in INDICES:
        if real:
            out.append(f'printf("index {macro} %zu\\n", (offsetof({realn}, {member}) - {head}) / 4);')
        else:
            out.append(f'printf("index {macro} %zu\\n", (size_t){macro});')
    for macro, member in OFFSETS:
        if real:
            out.append(f'printf("offset {macro} %zu\\n", offsetof(VkPhysicalDeviceProperties, {member}));')
        else:
            out.append(f'printf("offset {macro} %zu\\n", (size_t){macro});')
    for c in CONSTANTS:
        out.append(f'printf("constant {c} %lld\\n", (long long){c});')
    out.append('return 0; }')
    return '\n'.join(out) + '\n'


def run(src, incs, cc, tmp, name):
    c = os.path.join(tmp, name + '.c')
    exe = os.path.join(tmp, name)
    with open(c, 'w') as f:
        f.write(src)
    subprocess.run([cc, '-std=c11', '-Wall', '-Werror', '-Wno-unused-function', '-o', exe, c] + [f'-I{i}' for i in incs], check=True)
    return subprocess.run([exe], check=True, capture_output=True, text=True).stdout.splitlines()


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    vkinc = sys.argv[1]
    cc = sys.argv[2] if len(sys.argv) > 2 else 'cc'
    with tempfile.TemporaryDirectory() as tmp:
        real = run(program(True), [vkinc], cc, tmp, 'real')
        mini = run(program(False), [HERE], cc, tmp, 'mini')
    bad = [(r, m) for r, m in zip(real, mini) if r != m]
    for r, m in bad:
        print(f'DIFFERS: vulkan_core.h says "{r}", vkmini_g6.h says "{m}"')
    if len(real) != len(mini):
        print(f'DIFFERS: {len(real)} lines against {len(mini)}')
        bad.append(None)
    print(f'vkmini_g6.h: {len(real)} sizes, offsets, indices and constants compared, {len(bad)} differ')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
