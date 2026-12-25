/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Pure, portable refcount state machine and AppCompatFlags\Layers token matcher
 * for AppleTso.sys. Free of WDK dependencies so host ASan/UBSan tests compile
 * and exercise the exact production logic.
 */

#include <stddef.h>
#include <stdint.h>

#ifndef APPLE_TSO_MAX_AUTO_PIDS
#define APPLE_TSO_MAX_AUTO_PIDS 512
#endif

typedef enum _APPLE_TSO_TRANSITION {
    APPLE_TSO_TRANSITION_NONE    = 0,
    APPLE_TSO_TRANSITION_ENABLE  = 1,
    APPLE_TSO_TRANSITION_DISABLE = 2
} APPLE_TSO_TRANSITION;

typedef struct _APPLE_TSO_STATE {
    uint32_t ManualPin;
    uint32_t HandleSessions;
    uint32_t AutoSessions;
    uint32_t EffectiveTso;
    uint32_t AutoWatchEnabled;
    uint32_t AutoWatcherRegistered;
    uint32_t TotalAcquires;
    uint32_t TotalReleases;
    uint32_t TotalTransitionsOn;
    uint32_t TotalTransitionsOff;
    uint32_t AutoTableOverflow;
    uint64_t AutoPids[APPLE_TSO_MAX_AUTO_PIDS];
} APPLE_TSO_STATE;

static inline void
apple_tso_state_init(APPLE_TSO_STATE *s, uint32_t auto_watch_enabled)
{
    size_t i;
    s->ManualPin = 0;
    s->HandleSessions = 0;
    s->AutoSessions = 0;
    s->EffectiveTso = 0;
    s->AutoWatchEnabled = auto_watch_enabled ? 1u : 0u;
    s->AutoWatcherRegistered = 0;
    s->TotalAcquires = 0;
    s->TotalReleases = 0;
    s->TotalTransitionsOn = 0;
    s->TotalTransitionsOff = 0;
    s->AutoTableOverflow = 0;
    for (i = 0; i < APPLE_TSO_MAX_AUTO_PIDS; i++) {
        s->AutoPids[i] = 0;
    }
}

static inline void
apple_tso_state_sync_hw(APPLE_TSO_STATE *s, uint32_t hw_tso_enabled)
{
    s->EffectiveTso = hw_tso_enabled ? 1u : 0u;
}

static inline APPLE_TSO_TRANSITION
apple_tso_state_recompute(APPLE_TSO_STATE *s)
{
    /* Fail-safe: if AutoTableOverflow > 0, an untracked emulated process may
     * still be running with barrier-free Prism JIT code, so keep TSO pinned ON
     * until a full rescan or explicit clear resets the overflow latch. */
    uint32_t want = (s->ManualPin || s->HandleSessions > 0 ||
                     s->AutoSessions > 0 || s->AutoTableOverflow > 0) ? 1u : 0u;
    if (want == s->EffectiveTso) {
        return APPLE_TSO_TRANSITION_NONE;
    }
    s->EffectiveTso = want;
    if (want) {
        s->TotalTransitionsOn++;
        return APPLE_TSO_TRANSITION_ENABLE;
    }
    s->TotalTransitionsOff++;
    return APPLE_TSO_TRANSITION_DISABLE;
}

/* Explicit handle-bound acquire. *handle_held tracks per-FILE_OBJECT ownership. */
static inline APPLE_TSO_TRANSITION
apple_tso_state_handle_acquire(APPLE_TSO_STATE *s, uint32_t *handle_held)
{
    if (*handle_held) {
        return APPLE_TSO_TRANSITION_NONE;
    }
    if (s->HandleSessions == UINT32_MAX) {
        return APPLE_TSO_TRANSITION_NONE;
    }
    *handle_held = 1u;
    s->HandleSessions++;
    s->TotalAcquires++;
    return apple_tso_state_recompute(s);
}

/* Explicit handle-bound release (also called from IRP_MJ_CLEANUP on crash/kill). */
static inline APPLE_TSO_TRANSITION
apple_tso_state_handle_release(APPLE_TSO_STATE *s, uint32_t *handle_held)
{
    if (!*handle_held) {
        return APPLE_TSO_TRANSITION_NONE;
    }
    *handle_held = 0u;
    if (s->HandleSessions > 0) {
        s->HandleSessions--;
    }
    s->TotalReleases++;
    return apple_tso_state_recompute(s);
}

/* Manual pin override (tso-ctl on / off for all CPUs). */
static inline APPLE_TSO_TRANSITION
apple_tso_state_set_manual(APPLE_TSO_STATE *s, uint32_t enable)
{
    s->ManualPin = enable ? 1u : 0u;
    return apple_tso_state_recompute(s);
}

/* Track an automatically detected AppCompatFlags process (PID != 0). */
static inline APPLE_TSO_TRANSITION
apple_tso_state_auto_add(APPLE_TSO_STATE *s, uint64_t pid)
{
    size_t i;
    size_t free_slot = APPLE_TSO_MAX_AUTO_PIDS;

    if (pid == 0) {
        return APPLE_TSO_TRANSITION_NONE;
    }
    for (i = 0; i < APPLE_TSO_MAX_AUTO_PIDS; i++) {
        if (s->AutoPids[i] == pid) {
            return APPLE_TSO_TRANSITION_NONE; /* already tracked */
        }
        if (s->AutoPids[i] == 0 && free_slot == APPLE_TSO_MAX_AUTO_PIDS) {
            free_slot = i;
        }
    }
    if (free_slot == APPLE_TSO_MAX_AUTO_PIDS) {
        s->AutoTableOverflow++;
        return apple_tso_state_recompute(s);
    }
    s->AutoPids[free_slot] = pid;
    s->AutoSessions++;
    s->TotalAcquires++;
    return apple_tso_state_recompute(s);
}

/* Untrack an automatically detected process on exit. */
static inline APPLE_TSO_TRANSITION
apple_tso_state_auto_remove(APPLE_TSO_STATE *s, uint64_t pid)
{
    size_t i;
    if (pid == 0 || s->AutoSessions == 0) {
        return APPLE_TSO_TRANSITION_NONE;
    }
    for (i = 0; i < APPLE_TSO_MAX_AUTO_PIDS; i++) {
        if (s->AutoPids[i] == pid) {
            s->AutoPids[i] = 0;
            s->AutoSessions--;
            s->TotalReleases++;
            return apple_tso_state_recompute(s);
        }
    }
    return APPLE_TSO_TRANSITION_NONE;
}

/* Clear all tracked auto PIDs (e.g. when auto-watch is disabled or on unload). */
static inline APPLE_TSO_TRANSITION
apple_tso_state_auto_clear_all(APPLE_TSO_STATE *s)
{
    size_t i;
    for (i = 0; i < APPLE_TSO_MAX_AUTO_PIDS; i++) {
        if (s->AutoPids[i] != 0) {
            s->AutoPids[i] = 0;
            if (s->AutoSessions > 0) {
                s->AutoSessions--;
            }
            s->TotalReleases++;
        }
    }
    s->AutoSessions = 0;
    s->AutoTableOverflow = 0;
    return apple_tso_state_recompute(s);
}

static inline int
apple_tso_is_emulated_machine(uint16_t machine)
{
    /* IMAGE_FILE_MACHINE_I386 (0x014c) or IMAGE_FILE_MACHINE_AMD64 (0x8664) */
    return (machine == 0x014cu || machine == 0x8664u) ? 1 : 0;
}

static inline uint16_t
apple_tso_ascii_upper16(uint16_t ch)
{
    if (ch >= (uint16_t)'a' && ch <= (uint16_t)'z') {
        return (uint16_t)(ch - (uint16_t)('a' - 'A'));
    }
    return ch;
}

static inline int
apple_tso_is_layer_delim(uint16_t ch)
{
    return ch == 0 || ch == (uint16_t)' ' || ch == (uint16_t)'\t' ||
           ch == (uint16_t)'\r' || ch == (uint16_t)'\n' ||
           ch == (uint16_t)'~' || ch == (uint16_t)'^' ||
           ch == (uint16_t)'!' || ch == (uint16_t)'$' ||
           ch == (uint16_t)'#';
}

/*
 * Check whether a Windows AppCompatFlags\Layers UTF-16LE REG_SZ string
 * (e.g. "~ ARM64SINGLECORESPECIFIC HIGHDPIAWARE") contains the exact standalone
 * ASCII token (case-insensitive). Bounded by char_count (no NUL required).
 */
static inline int
apple_tso_layers_has_token_u16(const uint16_t *layers, size_t char_count,
                               const char *token_ascii)
{
    size_t tok_len = 0;
    size_t i = 0;

    if (!layers || !token_ascii) {
        return 0;
    }
    while (token_ascii[tok_len] != '\0') {
        tok_len++;
    }
    if (tok_len == 0 || char_count < tok_len) {
        return 0;
    }

    while (i < char_count && layers[i] != 0) {
        while (i < char_count && layers[i] != 0 && apple_tso_is_layer_delim(layers[i])) {
            i++;
        }
        if (i >= char_count || layers[i] == 0) {
            break;
        }
        size_t start = i;
        while (i < char_count && layers[i] != 0 && !apple_tso_is_layer_delim(layers[i])) {
            i++;
        }
        size_t len = i - start;
        if (len == tok_len) {
            size_t k;
            int match = 1;
            for (k = 0; k < tok_len; k++) {
                uint16_t a = apple_tso_ascii_upper16(layers[start + k]);
                uint16_t b = apple_tso_ascii_upper16((uint16_t)(unsigned char)token_ascii[k]);
                if (a != b) {
                    match = 0;
                    break;
                }
            }
            if (match) {
                return 1;
            }
        }
    }
    return 0;
}

static inline int
apple_tso_u16_eq_ascii_ci(const uint16_t *s, size_t len, const char *ascii)
{
    size_t i;
    for (i = 0; i < len; i++) {
        if (ascii[i] == '\0') {
            return 0;
        }
        if (apple_tso_ascii_upper16(s[i]) !=
            apple_tso_ascii_upper16((uint16_t)(unsigned char)ascii[i])) {
            return 0;
        }
    }
    return ascii[len] == '\0' ? 1 : 0;
}

/*
 * Check whether an image path's basename is a Windows Prism x86/x64 JIT DLL
 * (xtajit64se.dll, xtajit64.dll, xtajit.dll, xtajitse.dll). Used by the kernel
 * image-load callback to catch ARM64EC/hybrid processes loading x64 modules
 * before translated code executes.
 */
static inline int
apple_tso_is_prism_image_u16(const uint16_t *path, size_t char_count)
{
    size_t len = 0;
    size_t base = 0;
    size_t i;

    if (!path || char_count == 0) {
        return 0;
    }
    while (len < char_count && path[len] != 0) {
        len++;
    }
    for (i = 0; i < len; i++) {
        if (path[i] == (uint16_t)'\\' || path[i] == (uint16_t)'/') {
            base = i + 1;
        }
    }
    size_t blen = len - base;
    if (blen < 10 || blen > 14) {
        return 0;
    }
    return apple_tso_u16_eq_ascii_ci(path + base, blen, "xtajit64se.dll") ||
           apple_tso_u16_eq_ascii_ci(path + base, blen, "xtajit64.dll") ||
           apple_tso_u16_eq_ascii_ci(path + base, blen, "xtajit.dll") ||
           apple_tso_u16_eq_ascii_ci(path + base, blen, "xtajitse.dll");
}
