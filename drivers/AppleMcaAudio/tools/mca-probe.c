/* SPDX-License-Identifier: MIT */
#define INITGUID
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdint.h>

#include "../AppleMcaIoctl.h"

DEFINE_GUID(GUID_DEVINTERFACE_APPLE_MCA_AUDIO, 0x6c1f37e0, 0x2c9a, 0x4b3e, 0x9d, 0x1a,
            0x51, 0xa4, 0xe0, 0xc6, 0xa5, 0x01);

int main(void)
{
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_APPLE_MCA_AUDIO, NULL, NULL,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) {
        printf("SetupDiGetClassDevs failed: %lu\n", GetLastError());
        return 1;
    }

    SP_DEVICE_INTERFACE_DATA ifdata;
    ifdata.cbSize = sizeof(ifdata);
    if (!SetupDiEnumDeviceInterfaces(set, NULL, &GUID_DEVINTERFACE_APPLE_MCA_AUDIO, 0,
                                     &ifdata)) {
        printf("No AppleMcaAudio interface found (err=%lu). Is NTAS0080 started?\n",
               GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return 1;
    }

    BYTE buf[1024];
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)buf;
    detail->cbSize = sizeof(*detail);
    DWORD req = 0;
    if (!SetupDiGetDeviceInterfaceDetailW(set, &ifdata, detail, sizeof(buf), &req, NULL)) {
        printf("SetupDiGetDeviceInterfaceDetailW failed: %lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return 1;
    }

    wprintf(L"Opened: %s\n", detail->DevicePath);
    HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                           NULL);
    SetupDiDestroyDeviceInfoList(set);
    if (h == INVALID_HANDLE_VALUE) {
        printf("CreateFileW failed: %lu\n", GetLastError());
        return 1;
    }

    NTASI_MCA_TELEMETRY_REPORT tel;
    NTASI_MCA_SAFETY_POSTURE pos;
    NTASI_MCA_CAPTURE_REPORT cap;
    DWORD got = 0;

    if (DeviceIoControl(h, IOCTL_NTASI_MCA_GET_TELEMETRY, NULL, 0, &tel, sizeof(tel),
                        &got, NULL)) {
        printf("\n=== TELEMETRY ===\n");
        printf("HardwareReady=%u AmpsInitialised=%u ClkMux=%u RenderPermitted=%u LastError=0x%08lX\n",
               tel.HardwareReady, tel.AmpsInitialised, tel.ClkMuxWindowPresent,
               tel.RenderPermitted, (unsigned long)tel.LastError);
        printf("ClusterCount=%lu AdmacImprint=0x%08lX TxSram=0x%lX RxSram=0x%lX PmgrFailed=0x%lX\n",
               tel.ClusterCount, tel.AdmacImprint, tel.AdmacTxSramSize,
               tel.AdmacRxSramSize, tel.PmgrFailedOffset);
        printf("PMGR before -> after:");
        for (int i = 0; i < 5; i++)
            printf(" [%d]=0x%02lX->0x%02lX", i, tel.PmgrBefore[i], tel.PmgrAfter[i]);
        printf("\n");
        printf("MCA1 Status=0x%08lX Syncgen=0x%08lX NcoCtrl=0x%08lX\n",
               tel.ClusterStatus[1], tel.SyncgenStatus[1], tel.NcoCtrl[1]);
        printf("AmpProbeMask=0x%lX\n", tel.AmpProbeMask);
        for (int i = 0; i < 2; i++) {
            printf("  Amp[%d]: DVC=0x%02X Gain=0x%02X TempRaw=%u (%d C) Fault=0x%02X\n",
                   i, tel.AmpDvcReadback[i], tel.AmpGainReadback[i], tel.AmpTemp[i],
                   tel.AmpTemp[i] ? (int)tel.AmpTemp[i] - 93 : 0, tel.AmpLatchedFault[i]);
        }
    } else {
        printf("GET_TELEMETRY failed: %lu\n", GetLastError());
    }

    if (DeviceIoControl(h, IOCTL_NTASI_MCA_GET_SAFETY_POSTURE, NULL, 0, &pos, sizeof(pos),
                        &got, NULL)) {
        printf("\n=== SAFETY POSTURE ===\n");
        printf("DvcFloor=%lu DvcResting=%lu AmpGainCeiling=%lu AcpiOptIn=%u RegOptIn=%u RenderPermitted=%u\n",
               pos.DvcFloor, pos.DvcResting, pos.AmpGainCeiling,
               pos.AcpiRenderOptIn, pos.RegistryRenderOptIn, pos.RenderPermitted);
    }

    if (DeviceIoControl(h, IOCTL_NTASI_MCA_GET_CAPTURE_STATE, NULL, 0, &cap, sizeof(cap),
                        &got, NULL)) {
        printf("\n=== DART / DMA ===\n");
        printf("CaptureRes=%u DartInstalled=%u DartStatus=0x%08lX DmaStatus=0x%08lX\n",
               cap.CaptureResourcesPresent, cap.DartInstalled,
               (unsigned long)cap.DartStatus, (unsigned long)cap.DmaStatus);
        printf("DartProtect=0x%08lX TCR: 0x%08lX->0x%08lX TTBR: 0x%08lX->0x%08lX\n",
               cap.DartProtect, cap.DartTcrBefore, cap.DartTcrAfter,
               cap.DartTtbrBefore, cap.DartTtbrAfter);
        printf("ArenaPA=0x%012llX Len=0x%lX\n", cap.DmaArenaPhysical, cap.DmaArenaLength);
    }

    CloseHandle(h);
    return 0;
}
