/* SPDX-License-Identifier: MIT */
/*
 * ave-test.c - End-to-end user-mode test & benchmark CLI for \\.\AppleAve.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleAveIoctl.h"
#include "../AveWddmUtil.h"

static void print_caps(const AVE_CAPS_OUT *c)
{
    printf("AVE_CAPS: ready=%u fw_state=%u caps=0x%x layout=%u stage=%u devid=%u/%u "
           "text=0x%x(crc=%08x) data=0x%x(crc=%08x) hello=[%u,0x%x,0x%x,0x%x] "
           "vcbar=0x%llx ctrl=0x%x st=0x%x barg=0x%x mbox=0x%x "
           "dart=v0x%x(%u/%u,pg=%u) rings=%u/%u ipc_fw=0x%llx "
           "encoded=%llu errs=%llu boots=%llu sess=%u last_err=0x%x dart_err=0x%x@0x%llx\n",
           c->Ready, c->FwState, c->Capabilities, c->LayoutId, c->BootStage,
           c->BootDeviceId, c->DeviceType,
           c->TextSize, c->TextCrc32, c->DataSize, c->DataCrc32,
           c->Hello[0], c->Hello[1], c->Hello[2], c->Hello[3],
           (unsigned long long)c->Vcbar, c->CoprocCtrl, c->CoprocStatus,
           c->BootArgAfter, c->MboxStatus,
           c->DartVersion, c->DartVaWidth, c->DartPaWidth, c->DartPageSize,
           c->IoSlots, c->T2hSlots, (unsigned long long)c->IpcFwBase,
           (unsigned long long)c->FramesEncoded, (unsigned long long)c->EncodeErrors,
           (unsigned long long)c->ColdBoots, c->ActiveSessions,
           c->LastError, c->LastDartError, (unsigned long long)c->LastDartFaultAddr);
    if (c->FwLogTail[0])
        printf("AVE_FW_LOG: %s\n", c->FwLogTail);
}

static void fill_test_nv12(uint8_t *buf, uint32_t w, uint32_t h, uint32_t stride, uint32_t f)
{
    uint8_t *y_plane = buf;
    uint8_t *uv_plane = buf + (size_t)stride * h;
    uint32_t box_x = (f * 16u) % (w - 160u);
    uint32_t box_y = (f * 12u) % (h - 160u);

    for (uint32_t y = 0; y < h; ++y) {
        uint8_t *row = y_plane + (size_t)y * stride;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t v = (uint8_t)(16u + (((x + f * 4u) ^ (y + f * 2u)) & 0x7fu));
            if (x >= box_x && x < box_x + 160u && y >= box_y && y < box_y + 160u)
                v = 235u;
            row[x] = v;
        }
    }
    for (uint32_t y = 0; y < h / 2u; ++y) {
        uint8_t *row = uv_plane + (size_t)y * stride;
        for (uint32_t x = 0; x < w; x += 2u) {
            row[x + 0u] = (uint8_t)(64u + ((x / 8u + f * 3u) & 0x7fu));
            row[x + 1u] = (uint8_t)(64u + ((y / 4u + f * 5u) & 0x7fu));
        }
    }
}

int main(int argc, char **argv)
{
    int caps_only = 0;
    int do_reset = 0;
    int use_wddm = 1;
    uint32_t reset_devid = 0, reset_devtype = 0;
    uint32_t codec = APPLE_AVE_CODEC_H264;
    uint32_t width = 1920, height = 1080, fps = 60, bitrate = 8000000, frames = 60, gop = 60;
    uint32_t rc_mode = APPLE_AVE_RC_VBR;
    const char *out_path = NULL;
    const char *dev_path = APPLE_AVE_USER_PATH;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--caps-only") == 0) caps_only = 1;
        else if (strcmp(argv[i], "--reset") == 0) do_reset = 1;
        else if (strcmp(argv[i], "--wddm") == 0) use_wddm = 1;
        else if (strcmp(argv[i], "--no-wddm") == 0) use_wddm = 0;
        else if (strcmp(argv[i], "--h264") == 0) codec = APPLE_AVE_CODEC_H264;
        else if (strcmp(argv[i], "--hevc") == 0) codec = APPLE_AVE_CODEC_HEVC;
        else if (strcmp(argv[i], "--cbr") == 0) rc_mode = APPLE_AVE_RC_CBR;
        else if (strcmp(argv[i], "--cq") == 0) rc_mode = APPLE_AVE_RC_CQ;
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) width = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) height = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) fps = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) bitrate = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frames = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--gop") == 0 && i + 1 < argc) gop = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) dev_path = argv[++i];
        else if (strcmp(argv[i], "--devid") == 0 && i + 1 < argc) {
            unsigned a = 0, b = 0;
            if (sscanf(argv[++i], "%u:%u", &a, &b) == 2) {
                reset_devid = a;
                reset_devtype = b;
                do_reset = 1;
            }
        }
    }

    HANDLE h = CreateFileA(dev_path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "FAIL: CreateFile(%s) gle=%lu\n", dev_path, GetLastError());
        return 1;
    }

    DWORD br = 0;
    if (do_reset) {
        AVE_RESET_IN rin = { reset_devid, reset_devtype, 1u, 0u };
        BOOL ok = DeviceIoControl(h, IOCTL_AVE_RESET, &rin, sizeof(rin), NULL, 0, &br, NULL);
        printf("AVE_RESET(%u:%u): ok=%d gle=%lu\n", reset_devid, reset_devtype, ok, ok ? 0UL : GetLastError());
    }

    AVE_CAPS_OUT caps;
    memset(&caps, 0, sizeof(caps));
    if (!DeviceIoControl(h, IOCTL_AVE_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br, NULL)) {
        fprintf(stderr, "FAIL: IOCTL_AVE_GET_CAPS gle=%lu\n", GetLastError());
        CloseHandle(h);
        return 1;
    }
    print_caps(&caps);
    if (caps_only) {
        CloseHandle(h);
        return caps.Ready ? 0 : 2;
    }

    AVE_OPEN_SESSION_IN oin;
    memset(&oin, 0, sizeof(oin));
    oin.Codec = codec;
    oin.Width = width;
    oin.Height = height;
    oin.FpsNum = fps;
    oin.FpsDen = 1u;
    oin.Bitrate = bitrate;
    oin.RcMode = rc_mode;
    oin.Quality = 70u;
    oin.GopSize = gop;

    AVE_OPEN_SESSION_OUT oout;
    memset(&oout, 0, sizeof(oout));
    if (!DeviceIoControl(h, IOCTL_AVE_OPEN_SESSION, &oin, sizeof(oin), &oout, sizeof(oout), &br, NULL)) {
        fprintf(stderr, "FAIL: IOCTL_AVE_OPEN_SESSION gle=%lu\n", GetLastError());
        DeviceIoControl(h, IOCTL_AVE_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br, NULL);
        print_caps(&caps);
        CloseHandle(h);
        return 1;
    }
    printf("AVE_SESSION: codec=%s %ux%u@%u stride=%u in_sz=%u max_coded=%u slots=%u level=%u\n",
           codec == APPLE_AVE_CODEC_HEVC ? "HEVC" : "H264",
           width, height, fps, oout.Stride, oout.InputSize, oout.MaxCodedSize,
           oout.ActiveSlots, oout.Level);

    FILE *fp = NULL;
    if (out_path) {
        fp = fopen(out_path, "wb");
        if (!fp) {
            fprintf(stderr, "FAIL: fopen(%s)\n", out_path);
            CloseHandle(h);
            return 1;
        }
    }

    AGXW_WDDM_VIDEO_CTX wddm;
    memset(&wddm, 0, sizeof(wddm));
    AGXW_WDDM_NODE_STATS wddm_before, wddm_after;
    memset(&wddm_before, 0, sizeof(wddm_before));
    memset(&wddm_after, 0, sizeof(wddm_after));
    int wddm_have_before = 0;

    if (use_wddm) {
        if (AgxwWddmVideoInit(&wddm, 2u)) {
            uint32_t node_count = 0, eng_type = 0;
            WCHAR node_name[32];
            memset(node_name, 0, sizeof(node_name));
            (void)AgxwWddmQueryAdapterNodeCount(&wddm, &node_count);
            (void)AgxwWddmQueryNodeMetadata(&wddm, 2u, &eng_type, node_name);
            wddm_have_before = AgxwWddmQueryNodeStats(&wddm, 2u, &wddm_before);
            printf("WDDM_NODE2_INIT: active=1 agxw=%u luid=%08lx:%08lx nodes=%u engine=%u(%s) name='%ls' dummy_va=0x%llx\n",
                   wddm.isAgxwAdapter,
                   (unsigned long)(uint32_t)wddm.adapterLuid.HighPart,
                   (unsigned long)(uint32_t)wddm.adapterLuid.LowPart,
                   node_count, eng_type, AgxwWddmEngineTypeName(eng_type), node_name,
                   (unsigned long long)wddm.dummyGpuVa);
        } else {
            printf("WDDM_NODE2_INIT: active=0 (non-fatal; stage=%s st=0x%08lx)\n",
                   wddm.initFailStage ? wddm.initFailStage : "none",
                   (unsigned long)(uint32_t)wddm.lastInitStatus);
        }
    }

    uint8_t *in_va = (uint8_t *)(uintptr_t)oout.InputUserVa;
    const uint8_t *out_va = (const uint8_t *)(uintptr_t)oout.OutputUserVa;
    uint64_t total_bytes = 0, total_hw_us = 0;
    uint32_t keys = 0;

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    for (uint32_t f = 0; f < frames; ++f) {
        fill_test_nv12(in_va, width, height, oout.Stride, f);
        AVE_ENCODE_FRAME_IN ein;
        memset(&ein, 0, sizeof(ein));
        ein.Pts = f;
        ein.Flags = (f == 0u) ? APPLE_AVE_ENC_FORCE_KEY : 0u;
        AVE_ENCODE_FRAME_OUT eout;
        memset(&eout, 0, sizeof(eout));
        uint64_t wtag = AgxwWddmVideoBegin(&wddm, 1500u);
        BOOL ioctl_ok = DeviceIoControl(h, IOCTL_AVE_ENCODE_FRAME, &ein, sizeof(ein), &eout, sizeof(eout), &br, NULL);
        if (wtag != 0ULL)
            AgxwWddmVideoEnd(&wddm, wtag);
        if (!ioctl_ok) {
            fprintf(stderr, "FAIL: frame %u IOCTL gle=%lu\n", f, GetLastError());
            AgxwWddmVideoClose(&wddm);
            if (fp) fclose(fp);
            CloseHandle(h);
            return 1;
        }
        if (eout.Status != 0u || eout.FwStatus != 0u || eout.DartError != 0u) {
            fprintf(stderr, "FAIL: frame %u st=0x%x fw=0x%x dart=0x%x@0x%llx\n",
                    f, eout.Status, eout.FwStatus, eout.DartError,
                    (unsigned long long)eout.DartFaultAddr);
            memset(&caps, 0, sizeof(caps));
            if (DeviceIoControl(h, IOCTL_AVE_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br, NULL))
                print_caps(&caps);
            AgxwWddmVideoClose(&wddm);
            if (fp) fclose(fp);
            CloseHandle(h);
            return 1;
        }
        total_bytes += eout.CodedBytes;
        total_hw_us += eout.ElapsedUs;
        if (eout.IsKeyframe) keys++;
        if (fp) fwrite(out_va, 1, eout.CodedBytes, fp);
        if (f < 3u || f == frames - 1u) {
            printf("  frame[%u]: bytes=%u ps=%u shdr=%u key=%u hw_us=%u head=%02x%02x%02x%02x%02x\n",
                   f, eout.CodedBytes, eout.ParamSetBytes, eout.SliceHdrBytes,
                   eout.IsKeyframe, eout.ElapsedUs,
                   out_va[0], out_va[1], out_va[2], out_va[3], out_va[4]);
        }
    }

    QueryPerformanceCounter(&t1);
    double wall_s = (double)(t1.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
    double hw_fps = total_hw_us > 0 ? ((double)frames * 1e6 / (double)total_hw_us) : 0.0;
    double wall_fps = wall_s > 0.0 ? ((double)frames / wall_s) : 0.0;
    printf("AVE_ENCODE_PASS: codec=%s frames=%u keys=%u bytes=%llu avg_hw_us=%.1f hw_fps=%.1f wall_fps=%.1f\n",
           codec == APPLE_AVE_CODEC_HEVC ? "HEVC" : "H264",
           frames, keys, (unsigned long long)total_bytes,
           (double)total_hw_us / (double)frames, hw_fps, wall_fps);

    if (use_wddm && wddm.hAdapter != 0) {
        int have_after = AgxwWddmQueryNodeStats(&wddm, 2u, &wddm_after);
        int64_t d_run = (wddm_have_before && have_after)
            ? (wddm_after.globalRunningTime - wddm_before.globalRunningTime) : 0;
        int64_t d_sys = (wddm_have_before && have_after)
            ? (wddm_after.systemRunningTime - wddm_before.systemRunningTime) : 0;
        uint32_t d_cs = (wddm_have_before && have_after)
            ? (wddm_after.globalContextSwitch - wddm_before.globalContextSwitch) : 0u;
        uint64_t d_sub = (wddm_have_before && have_after)
            ? (wddm_after.globalPacketsSubmitted - wddm_before.globalPacketsSubmitted) : 0ULL;
        uint64_t d_cmp = (wddm_have_before && have_after)
            ? (wddm_after.globalPacketsCompleted - wddm_before.globalPacketsCompleted) : 0ULL;
        printf("WDDM_NODE2_STATS: brackets=%llu/%llu errs=%llu/%llu delta_running_100ns=%lld (%.3fms) "
               "sys_delta_100ns=%lld ctx_sw_delta=%u pkts_delta=%llu/%llu\n",
               (unsigned long long)wddm.submittedCount, (unsigned long long)wddm.completedCount,
               (unsigned long long)wddm.submitErrors, (unsigned long long)wddm.escapeErrors,
               (long long)d_run, (double)d_run / 10000.0,
               (long long)d_sys, d_cs,
               (unsigned long long)d_sub, (unsigned long long)d_cmp);
    }
    AgxwWddmVideoClose(&wddm);

    if (fp) fclose(fp);
    DeviceIoControl(h, IOCTL_AVE_CLOSE_SESSION, NULL, 0, NULL, 0, &br, NULL);
    CloseHandle(h);
    return 0;
}
