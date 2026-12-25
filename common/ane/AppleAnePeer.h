/* SPDX-License-Identifier: MIT */
/*
 * AppleAnePeer.h - the Neural Engine peer interface between AppleAne.sys and
 * a coprocessor driver whose firmware runs networks on the ANE itself (the
 * ISP's MLVNR, its ML noise reduction).
 *
 * Both firmwares exchange messages on two rings the peer owns: the engine
 * writes tx and the peer reads it, the peer writes rx. Each side rings the
 * other's doorbell. The engine's firmware names the peer's surfaces by the
 * IDs the peer's firmware got for them at SHAREDMALLOC; GetSurface returns
 * their pages, which stay valid until PutSurface or detach. Same contract as
 * Linux <linux/soc/apple/ane.h>.
 *
 * Discovery: AppleAne registers on the callback object
 * APPLE_ANE_PEER_CALLBACK_NAME once its firmware serves requests. A peer
 * driver opens the object (ExCreateCallback, Create = TRUE so the order of
 * driver starts does not matter) and calls ExNotifyCallback with
 * Argument1 = APPLE_ANE_PEER_QUERY_CODE and Argument2 = a zeroed
 * APPLE_ANE_PEER_QUERY whose Version and Size it set. A registered engine
 * fills Interface and takes one reference on it; the peer gives it back
 * with Interface.Dereference once it has detached (or never attached), and
 * calls nothing on the interface afterwards. With no engine registered the
 * query comes back with Interface.Size == 0.
 *
 * The engine keeps its driver loaded and powered while a reference is held.
 * Before it stops, it calls the Revoke callback the peer passed to Attach:
 * the peer then unsets its own endpoint, calls Detach and drops its
 * reference. Revoke runs at PASSIVE_LEVEL with no engine lock held.
 *
 * IRQL: Attach, Detach and Dereference at PASSIVE_LEVEL. GetSurface and
 * PutSurface are called by the engine at <= APC_LEVEL with its device lock
 * held: they must not wait on anything the peer holds while it calls into
 * the engine (use a spin lock).
 */
#ifndef APPLE_ANE_PEER_H_
#define APPLE_ANE_PEER_H_

#define APPLE_ANE_PEER_CALLBACK_NAME  L"\\Callback\\AuroraAnePeerV1"
#define APPLE_ANE_PEER_QUERY_CODE     ((PVOID)(ULONG_PTR)0x414e4531u) /* 'ANE1' */
#define APPLE_ANE_PEER_VERSION        1u
#define APPLE_ANE_PEER_POOL_TAG       'PenA'

/* The DART page both sides map in; every page list below is in these units. */
#define APPLE_ANE_PEER_PAGE_SIZE      16384u

/*
 * A surface as 16 KiB physical pages. The list is the caller's: the engine
 * maps from it during the call and keeps nothing but the pages themselves.
 */
typedef struct _APPLE_ANE_PEER_PAGES {
    const ULONGLONG *Phys;   /* PageCount 16 KiB-aligned physical addresses */
    ULONG PageCount;
} APPLE_ANE_PEER_PAGES;

/*
 * The peer's side, given at Attach.
 *
 * GetSurface: the pages of the surface the peer's firmware named Id, in a
 * list the peer allocates from non-paged pool with APPLE_ANE_PEER_POOL_TAG
 * (the engine frees it with ExFreePoolWithTag), and its size in bytes (a
 * multiple of 16 KiB). Takes a reference that keeps the surface from being
 * freed until PutSurface. STATUS_NOT_FOUND for an unknown ID.
 */
typedef NTSTATUS (*PAPPLE_ANE_PEER_GET_SURFACE)(_In_ PVOID Context, _In_ ULONG Id,
                                                _Outptr_ ULONGLONG **Phys,
                                                _Out_ ULONG *PageCount,
                                                _Out_ ULONGLONG *Size);
typedef VOID (*PAPPLE_ANE_PEER_PUT_SURFACE)(_In_ PVOID Context, _In_ ULONG Id);
typedef VOID (*PAPPLE_ANE_PEER_REVOKE)(_In_ PVOID Context);

typedef struct _APPLE_ANE_PEER {
    ULONG Size;                              /* sizeof(APPLE_ANE_PEER) */
    PVOID Context;
    PAPPLE_ANE_PEER_GET_SURFACE GetSurface;
    PAPPLE_ANE_PEER_PUT_SURFACE PutSurface;
    PAPPLE_ANE_PEER_REVOKE Revoke;
    APPLE_ANE_PEER_PAGES Tx;                 /* the engine writes it, the peer reads it */
    APPLE_ANE_PEER_PAGES Rx;                 /* the peer writes it */
    ULONG RingSize;                          /* bytes of each ring, 16 KiB multiple */
    ULONGLONG Doorbell;                      /* the peer's doorbell (physical) */
    ULONG DoorbellValue;                     /* the value that rings it */
    /*
     * The peer's networks file (the ISP's AFPP), loaded into the engine's
     * firmware before the endpoint: NetworksSize bytes at the start of
     * Networks, which covers whole 16 KiB pages. PageCount 0 for none.
     */
    APPLE_ANE_PEER_PAGES Networks;
    ULONGLONG NetworksSize;
} APPLE_ANE_PEER;

/* What Attach reports back besides the doorbell, for the peer's telemetry. */
typedef struct _APPLE_ANE_PEER_ATTACH_INFO {
    ULONGLONG TxDva;
    ULONGLONG RxDva;
    ULONGLONG NetworksDva;
    ULONG McacheSize;
    ULONG FwStatus;          /* the engine's last firmware error word, 0 when none */
} APPLE_ANE_PEER_ATTACH_INFO;

/*
 * Attach: keep the engine up, map the rings and networks, load the networks
 * and give the engine's firmware the peer's endpoint. Returns the engine's
 * doorbell and the value that rings it, for the peer's firmware.
 * STATUS_DEVICE_BUSY when another peer is attached, STATUS_DEVICE_NOT_READY
 * while the engine's firmware is not up.
 *
 * Detach: unset the endpoint, serve the unmaps the firmware asks for, unload
 * the networks, unmap every peer surface (PutSurface for each) and let the
 * engine idle. Safe to call when not attached.
 */
typedef NTSTATUS (*PAPPLE_ANE_PEER_ATTACH)(_In_ PVOID EngineContext,
                                           _In_ const APPLE_ANE_PEER *Peer,
                                           _Out_ ULONGLONG *Doorbell,
                                           _Out_ ULONG *DoorbellValue,
                                           _Out_opt_ APPLE_ANE_PEER_ATTACH_INFO *Info);
typedef VOID (*PAPPLE_ANE_PEER_DETACH)(_In_ PVOID EngineContext);
typedef VOID (*PAPPLE_ANE_PEER_DEREFERENCE)(_In_ PVOID EngineContext);

typedef struct _APPLE_ANE_PEER_INTERFACE {
    ULONG Size;                              /* 0: no engine answered */
    ULONG Version;
    PVOID EngineContext;
    PAPPLE_ANE_PEER_ATTACH Attach;
    PAPPLE_ANE_PEER_DETACH Detach;
    PAPPLE_ANE_PEER_DEREFERENCE Dereference;
} APPLE_ANE_PEER_INTERFACE;

typedef struct _APPLE_ANE_PEER_QUERY {
    ULONG Size;                              /* sizeof(APPLE_ANE_PEER_QUERY) */
    ULONG Version;                           /* APPLE_ANE_PEER_VERSION */
    APPLE_ANE_PEER_INTERFACE Interface;      /* filled by the engine */
} APPLE_ANE_PEER_QUERY;

#endif /* APPLE_ANE_PEER_H_ */
