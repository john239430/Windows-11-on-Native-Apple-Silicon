/* SPDX-License-Identifier: MIT */
/* KMDF shell for Apple SIO (NTAS0013). The portable firmware-data and SIO-DMA
 * wire codecs live in AppleSioCore and AppleSioDmaCore.
 *
 * Current SIO ASC ownership:
 *   This driver is presently a non-functional KMDF shell that returns
 *   STATUS_NOT_IMPLEMENTED from PrepareHardware and does not map or start the
 *   SIO coprocessor. Until AppleSio implements full hardware bring-up and a
 *   shared channel-broker interface, AppleDpAudio's SIO-DMA backend
 *   (drivers/AppleDpAudio/AppleDpSio.c) is the sole owner of the SIO ASC RTKit
 *   session and dart-sio SID 0 (leaving shared dart-sio SID 2 / MCA0 untouched).
 *   Do not add hardware bring-up here without migrating AppleDpAudio to request
 *   SIO DMA channels through AppleSio first so two drivers never own one ASC. */

#include "AppleSio.h"

#ifndef APPLE_SIO_ENABLE_DIAGNOSTICS
#define APPLE_SIO_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SIO_ENABLE_DIAGNOSTICS
#define SIO_LOG(_level, _format, ...)                                           \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleSio: " _format, __VA_ARGS__))
#else
#define SIO_LOG(_level, _format, ...) do { } while (0)
#endif

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSioEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSioEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSioEvtPrepareHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    return WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &device);
}

NTSTATUS
AppleSioEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG interruptResourceCount = 0;
    ULONG memoryResourceCount = 0;
    ULONG index;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResourceCount++;
            continue;
        }

        if (descriptor->Type == CmResourceTypeMemory)
            memoryResourceCount++;
    }

    SIO_LOG(DPFLTR_INFO_LEVEL,
             "resource memory-count=%lu interrupt-count=%lu\n",
             memoryResourceCount, interruptResourceCount);

    SIO_LOG(DPFLTR_WARNING_LEVEL, "%s",
             "ADT copy-rule sourcing and RTKit bring-up are not implemented\n");
    return STATUS_NOT_IMPLEMENTED;
}
