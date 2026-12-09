/* SPDX-License-Identifier: MIT */
/*
 * m6input.sys: WDM HID minidriver for the M6 input device ACPI\NTAS2040
 * (docs/DEVICE.md). The inbox hidclass.sys owns the HID stack;
 * kbdhid/mouhid bind the collections our fixed report descriptor defines.
 *
 * Data path (hardware mode, the M6 under the carrier):
 *   the carrier queues full-state reports behind a trapped MMIO page and
 *   raises a level vSPI (GSIV 991) while ENABLE && IRQ_EN && PENDING.
 *   ISR: mask IRQ_EN (drops the line), queue the DPC.
 *   DPC / READ_REPORT dispatch: m6_pump() pairs latched reports with pended
 *   IOCTL_HID_READ_REPORT IRPs; IRQ_EN is re-armed only when reads are
 *   waiting and nothing is held, so undelivered reports wait in the carrier.
 *
 * Self-test mode (QEMU only, docs/IMAGE.md): when the device has no
 * memory resource AND Control\M6Input\SelfTest = 1 in the SYSTEM hive, a 50 ms
 * timer feeds the scripted reports of m6in_core instead of MMIO. Counters go
 * to the device's hardware key so an offline hive read can check them.
 *
 * Written from public Microsoft documentation and the HID specification.
 * No code from other Apple Silicon Windows projects.
 */
#include "m6_platform.h"
#include "m6in_core.h"
#include "m6in_regs.h"

#define M6_TAG "m6input: "
#define LOG(lvl, fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, (lvl), M6_TAG fmt "\n", ##__VA_ARGS__)

enum m6_mode { M6_MODE_NONE = 0, M6_MODE_HW = 1, M6_MODE_SELFTEST = 2 };

typedef struct _M6_REPORT {
	ULONG len;
	UCHAR data[M6IN_MAX_REPORT];
} M6_REPORT;

typedef struct _M6_EXT {
	PDEVICE_OBJECT fdo, pdo, lower;
	enum m6_mode mode;
	volatile BOOLEAN started; /* written under pumpLock */
	BOOLEAN accepting; /* read IRPs may be queued; written and read under csqLock */

	/* hardware mode */
	volatile UCHAR *regs;
	SIZE_T regsLen;
	PKINTERRUPT intr;
	ULONG ctrl; /* shadow of CTRL; written under the interrupt lock */
	ULONG features;
	KDPC dpc;

	/* dynamic HID report descriptor + PTP/haptics state */
	UCHAR desc[M6IN_MAX_DESCRIPTOR];
	USHORT descLen;
	BOOLEAN ptpEnabled;
	BOOLEAN hapticsEnabled;
	UCHAR ptpMode;

	/* pended IOCTL_HID_READ_REPORT IRPs */
	IO_CSQ csq;
	KSPIN_LOCK csqLock;
	LIST_ENTRY readList;

	/* report pairing */
	KSPIN_LOCK pumpLock;
	M6_REPORT held; /* fetched from the source, waiting for a read IRP */

	/* self-test mode */
	KTIMER stTimer;
	KDPC stDpc;
	struct m6in_selftest st;
	struct m6in_swq swq;
	PIO_WORKITEM stWork;
	volatile LONG stWorkBusy;
	volatile LONG stStopping;

	/* counters (best effort, for logs and the self-test hive check) */
	volatile LONG readsCompleted;
	volatile LONG badReports;
	volatile LONG ledWrites;
	volatile LONG capsToggles;
	volatile LONG lastLed;
} M6_EXT, *PM6_EXT;

static ULONG g_selftest_flag;

/* ------------------------------------------------------------------ */
/* MMIO: single-register, no-writeback accesses so every trap has ISV = 1. */

static inline ULONG rd32(PM6_EXT x, ULONG off)
{
	ULONG v;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(x->regs + off) : "memory");
	return v;
}

static inline ULONGLONG rd64(PM6_EXT x, ULONG off)
{
	ULONGLONG v;
	__asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(x->regs + off) : "memory");
	return v;
}

static inline VOID wr32(PM6_EXT x, ULONG off, ULONG v)
{
	__asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(x->regs + off) : "memory");
}

static PM6_EXT ext_of(PDEVICE_OBJECT fdo)
{
	return (PM6_EXT)((PHID_DEVICE_EXTENSION)fdo->DeviceExtension)->MiniDeviceExtension;
}

static NTSTATUS complete(PIRP irp, NTSTATUS st, ULONG_PTR info)
{
	irp->IoStatus.Status = st;
	irp->IoStatus.Information = info;
	IoCompleteRequest(irp, IO_NO_INCREMENT);
	return st;
}

/* ------------------------------------------------------------------ */
/* Cancel-safe queue callbacks */

#define CSQ_EXT(c) ((PM6_EXT)((PUCHAR)(c) - offsetof(M6_EXT, csq)))

static VOID csq_insert(PIO_CSQ c, PIRP irp)
{
	InsertTailList(&CSQ_EXT(c)->readList, &irp->Tail.Overlay.ListEntry);
}

static VOID csq_remove(PIO_CSQ c, PIRP irp)
{
	(void)c;
	RemoveEntryList(&irp->Tail.Overlay.ListEntry);
}

static PIRP csq_peek(PIO_CSQ c, PIRP irp, PVOID ctx)
{
	PM6_EXT x = CSQ_EXT(c);
	PLIST_ENTRY e = irp ? irp->Tail.Overlay.ListEntry.Flink : x->readList.Flink;
	(void)ctx;
	if (e == &x->readList)
		return NULL;
	return (PIRP)((PUCHAR)e - offsetof(IRP, Tail.Overlay.ListEntry));
}

static VOID csq_acquire(PIO_CSQ c, PKIRQL irql)
{
	*irql = KeAcquireSpinLockRaiseToDpc(&CSQ_EXT(c)->csqLock);
}

static VOID csq_release(PIO_CSQ c, KIRQL irql)
{
	KeReleaseSpinLock(&CSQ_EXT(c)->csqLock, irql);
}

static VOID csq_complete_canceled(PIO_CSQ c, PIRP irp)
{
	(void)c;
	complete(irp, STATUS_CANCELLED, 0);
}

/*
 * READ_REPORT queues only while `accepting`. m6_stop clears it (under csqLock) before its final
 * drain, and a read that was inserted after that sees it clear (under csqLock) and drains the
 * queue itself, so no IRP is left in the CSQ once stop has begun.
 */
static VOID set_accepting(PM6_EXT x, BOOLEAN on)
{
	KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->csqLock);
	x->accepting = on;
	KeReleaseSpinLock(&x->csqLock, old);
}

static BOOLEAN is_accepting(PM6_EXT x)
{
	BOOLEAN a;
	KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->csqLock);
	a = x->accepting;
	KeReleaseSpinLock(&x->csqLock, old);
	return a;
}

static VOID cancel_reads(PM6_EXT x)
{
	PIRP irp;
	while ((irp = IoCsqRemoveNextIrp(&x->csq, NULL)) != NULL)
		complete(irp, STATUS_DEVICE_NOT_CONNECTED, 0);
}

static BOOLEAN reads_waiting(PM6_EXT x) /* at DISPATCH_LEVEL */
{
	BOOLEAN w;
	KeAcquireSpinLockAtDpcLevel(&x->csqLock);
	w = !IsListEmpty(&x->readList);
	KeReleaseSpinLockFromDpcLevel(&x->csqLock);
	return w;
}

/* ------------------------------------------------------------------ */
/* CTRL updates, serialised with the ISR */

typedef struct {
	PM6_EXT x;
	ULONG set, clear;
} CTRL_ARGS;

static BOOLEAN ctrl_sync(PVOID p)
{
	CTRL_ARGS *a = (CTRL_ARGS *)p;
	a->x->ctrl = (a->x->ctrl & ~a->clear) | a->set;
	wr32(a->x, M6IN_REG_CTRL, a->x->ctrl);
	return TRUE;
}

static VOID ctrl_update(PM6_EXT x, ULONG set, ULONG clear)
{
	CTRL_ARGS a = { x, set, clear };
	if (x->intr)
		KeSynchronizeExecution(x->intr, ctrl_sync, &a);
	else
		ctrl_sync(&a);
}

typedef struct {
	PM6_EXT x;
	BOOLEAN arm;
} ARM_ARGS;

/* Set IRQ_EN to `arm`, comparing against the shadow under the interrupt
 * lock so a concurrent ISR (which clears IRQ_EN and queues the DPC that
 * re-runs the pump) is never overwritten with a stale value. */
static BOOLEAN arm_sync(PVOID p)
{
	ARM_ARGS *a = (ARM_ARGS *)p;
	ULONG want = a->arm ? (a->x->ctrl | M6IN_CTRL_IRQ_EN) : (a->x->ctrl & ~M6IN_CTRL_IRQ_EN);
	if (want != a->x->ctrl) {
		a->x->ctrl = want;
		wr32(a->x, M6IN_REG_CTRL, want);
	}
	return TRUE;
}

static BOOLEAN m6_isr(PKINTERRUPT intr, PVOID ctx)
{
	PM6_EXT x = (PM6_EXT)ctx;
	(void)intr;
	if (!x->regs || !(rd32(x, M6IN_REG_IRQ_STATUS) & 1))
		return FALSE;
	x->ctrl &= ~M6IN_CTRL_IRQ_EN; /* drops the level */
	wr32(x, M6IN_REG_CTRL, x->ctrl);
	KeInsertQueueDpc(&x->dpc, NULL, NULL);
	return TRUE;
}

/* ------------------------------------------------------------------ */
/* Report pairing */

/* Fetch one valid report into x->held. Called under pumpLock. */
static BOOLEAN fetch_report(PM6_EXT x)
{
	if (x->mode == M6_MODE_SELFTEST) {
		x->held.len = (ULONG)m6in_swq_pop(&x->swq, x->held.data, sizeof(x->held.data));
		return x->held.len != 0;
	}
	for (int guard = 0; guard < 256; guard++) {
		UCHAR len, id;
		if (!(rd32(x, M6IN_REG_STATUS) & M6IN_STATUS_PENDING))
			return FALSE;
		ULONG reg = rd32(x, M6IN_REG_REPORT_LEN);
		BOOLEAN ok = (BOOLEAN)m6in_report_len_ok(reg, &len, &id);
		if (ok) {
			for (ULONG off = 0; off < len; off += 8) {
				ULONGLONG w = rd64(x, M6IN_REG_REPORT + off);
				for (ULONG b = 0; b < 8 && off + b < len; b++)
					x->held.data[off + b] = (UCHAR)(w >> (8 * b));
			}
			ok = x->held.data[0] == id;
		}
		wr32(x, M6IN_REG_POP, 1);
		if (ok) {
			x->held.len = len;
			return TRUE;
		}
		InterlockedIncrementM6(&x->badReports);
	}
	return FALSE;
}

static VOID m6_pump(PM6_EXT x)
{
	for (;;) {
		PIRP done[8];
		ULONG nd = 0;
		BOOLEAN more = FALSE;
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);

		if (!x->started) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return;
		}
		while (nd < 8) {
			if (!x->held.len && !fetch_report(x))
				break;
			PIRP irp = IoCsqRemoveNextIrp(&x->csq, NULL);
			if (!irp)
				break;
			PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
			if (sl->Parameters.DeviceIoControl.OutputBufferLength < x->held.len || !irp->UserBuffer) {
				irp->IoStatus.Status = STATUS_INVALID_BUFFER_SIZE;
				irp->IoStatus.Information = 0;
			} else {
				memcpy(irp->UserBuffer, x->held.data, x->held.len);
				irp->IoStatus.Status = STATUS_SUCCESS;
				irp->IoStatus.Information = x->held.len;
				x->held.len = 0;
				InterlockedIncrementM6(&x->readsCompleted);
			}
			done[nd++] = irp;
		}
		more = nd == 8;
		if (!more && x->mode == M6_MODE_HW && x->intr) {
			/* Arm only when reads wait and nothing is held: undelivered
			 * reports stay queued in the carrier (back-pressure). */
			ARM_ARGS aa = { x, (BOOLEAN)(!x->held.len && reads_waiting(x)) };
			KeSynchronizeExecution(x->intr, arm_sync, &aa);
		}
		KeReleaseSpinLock(&x->pumpLock, old);
		for (ULONG i = 0; i < nd; i++)
			IoCompleteRequest(done[i], IO_NO_INCREMENT);
		if (!more)
			return;
	}
}

static VOID m6_dpc(PKDPC dpc, PVOID ctx, PVOID a1, PVOID a2)
{
	(void)dpc;
	(void)a1;
	(void)a2;
	m6_pump((PM6_EXT)ctx);
}

/* ------------------------------------------------------------------ */
/* Registry helpers (PASSIVE_LEVEL) */

/*
 * The self-test switch lives in a key of our own,
 * HKLM\SYSTEM\CurrentControlSet\Control\M6Input, value SelfTest (REG_DWORD 1).
 * Only the throwaway self-test overlay ever has it (image/m6img.py
 * selftest-prep job); the staged image and the M6 never do. It is not in the
 * service key, which does not exist until PnP installs the device.
 */
static ULONG read_selftest_flag(VOID)
{
	static const WCHAR path[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\M6Input";
	static const WCHAR name[] = L"SelfTest";
	UNICODE_STRING kp = M6_CONST_USTR(path), vn = M6_CONST_USTR(name);
	OBJECT_ATTRIBUTES oa;
	HANDLE h = NULL;
	ULONG value = 0, got = 0;
	union {
		KEY_VALUE_PARTIAL_INFORMATION kv;
		UCHAR raw[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 8];
	} buf;

	InitializeObjectAttributes(&oa, &kp, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL);
	if (!NT_SUCCESS(ZwOpenKey(&h, KEY_READ, &oa)))
		return 0;
	if (NT_SUCCESS(ZwQueryValueKey(h, &vn, KeyValuePartialInformation, &buf, sizeof(buf), &got)) &&
	    buf.kv.Type == REG_DWORD && buf.kv.DataLength == 4)
		memcpy(&value, buf.kv.Data, 4);
	ZwClose(h);
	return value;
}

static VOID set_dword(HANDLE h, const WCHAR *name, USHORT bytes, ULONG v)
{
	UNICODE_STRING us = { (USHORT)(bytes - sizeof(WCHAR)), bytes, (WCHAR *)name };
	ZwSetValueKey(h, &us, 0, REG_DWORD, &v, sizeof(v));
}

#define SET_DWORD(h, lit, v) set_dword((h), (lit), (USHORT)sizeof(lit), (v))

static VOID write_status(PM6_EXT x, BOOLEAN final)
{
	HANDLE h = NULL;
	if (!NT_SUCCESS(IoOpenDeviceRegistryKey(x->pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &h)))
		return;
	SET_DWORD(h, L"M6InputMode", (ULONG)x->mode);
	SET_DWORD(h, L"M6InputFeatures", x->features);
	SET_DWORD(h, L"M6InputReads", (ULONG)x->readsCompleted);
	SET_DWORD(h, L"M6InputBadReports", (ULONG)x->badReports);
	SET_DWORD(h, L"M6InputLedWrites", (ULONG)x->ledWrites);
	SET_DWORD(h, L"M6InputCapsToggles", (ULONG)x->capsToggles);
	SET_DWORD(h, L"M6InputLastLed", (ULONG)x->lastLed);
	if (x->mode == M6_MODE_SELFTEST) {
		SET_DWORD(h, L"M6SelfTestCycles", x->st.cycles);
		SET_DWORD(h, L"M6SelfTestReports", x->st.reports);
		SET_DWORD(h, L"M6SelfTestDone", final || x->st.cycles >= x->st.max_cycles);
	}
	ZwFlushKey(h);
	ZwClose(h);
}

/* ------------------------------------------------------------------ */
/* Self-test source */

#define M6_SELFTEST_CYCLES 30 /* 2 minutes */

static VOID st_work(PDEVICE_OBJECT dev, PVOID ctx)
{
	PM6_EXT x = (PM6_EXT)ctx;
	(void)dev;
	if (!x->stStopping)
		write_status(x, FALSE);
	InterlockedExchangeM6(&x->stWorkBusy, 0);
}

static VOID st_dpc(PKDPC dpc, PVOID ctx, PVOID a1, PVOID a2)
{
	PM6_EXT x = (PM6_EXT)ctx;
	UCHAR r[M6IN_MAX_REPORT];
	size_t len;
	(void)dpc;
	(void)a1;
	(void)a2;

	KeAcquireSpinLockAtDpcLevel(&x->pumpLock);
	ULONG before = x->st.cycles;
	if (m6in_selftest_step(&x->st, r, &len))
		m6in_swq_push(&x->swq, r, len);
	BOOLEAN cycle_done = x->st.cycles != before;
	KeReleaseSpinLockFromDpcLevel(&x->pumpLock);

	m6_pump(x);
	if (cycle_done && x->stWork && !x->stStopping && !InterlockedExchangeM6(&x->stWorkBusy, 1))
		IoQueueWorkItem(x->stWork, st_work, DelayedWorkQueue, x);
}

/* ------------------------------------------------------------------ */
/* Start / stop */

static NTSTATUS find_resources(PCM_RESOURCE_LIST list, PHYSICAL_ADDRESS *pa, SIZE_T *len, BOOLEAN *irq)
{
	*irq = FALSE;
	*len = 0;
	pa->QuadPart = 0;
	if (!list)
		return STATUS_SUCCESS;
	PCM_FULL_RESOURCE_DESCRIPTOR full = list->List;
	for (ULONG f = 0; f < list->Count; f++) {
		PCM_PARTIAL_RESOURCE_DESCRIPTOR d = full->PartialResourceList.PartialDescriptors;
		ULONG n = full->PartialResourceList.Count;
		for (ULONG i = 0; i < n; i++, d++) {
			if (d->Type == CmResourceTypeMemory && !*len) {
				*pa = d->u.Memory.Start;
				*len = d->u.Memory.Length;
			} else if (d->Type == CmResourceTypeMemoryLarge && !*len) {
				*pa = d->u.Memory.Start;
				if (d->Flags & CM_RESOURCE_MEMORY_LARGE_40)
					*len = (SIZE_T)d->u.Memory40.Length40 << 8;
				else if (d->Flags & CM_RESOURCE_MEMORY_LARGE_48)
					*len = (SIZE_T)d->u.Memory48.Length48 << 16;
				else if (d->Flags & CM_RESOURCE_MEMORY_LARGE_64)
					*len = (SIZE_T)d->u.Memory64.Length64 << 32;
			} else if (d->Type == CmResourceTypeInterrupt) {
				*irq = TRUE;
			}
		}
		full = (PCM_FULL_RESOURCE_DESCRIPTOR)d;
	}
	return STATUS_SUCCESS;
}

static NTSTATUS start_hw(PM6_EXT x, PHYSICAL_ADDRESS pa, SIZE_T len)
{
	IO_CONNECT_INTERRUPT_PARAMETERS cp;
	NTSTATUS st;

	if (len < M6IN_PAGE_SIZE) {
		LOG(DPFLTR_ERROR_LEVEL, "memory resource %llx+%llx too small", pa.QuadPart, (ULONGLONG)len);
		return STATUS_DEVICE_CONFIGURATION_ERROR;
	}
	x->regs = (volatile UCHAR *)MmMapIoSpaceEx(pa, M6IN_PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
	if (!x->regs)
		return STATUS_INSUFFICIENT_RESOURCES;
	x->regsLen = M6IN_PAGE_SIZE;

	ULONG id = rd32(x, M6IN_REG_ID), ver = rd32(x, M6IN_REG_VERSION);
	if (!m6in_page_ok(id, ver)) {
		LOG(DPFLTR_ERROR_LEVEL, "page at %llx: id %08lx version %08lx refused", pa.QuadPart, id, ver);
		st = STATUS_REVISION_MISMATCH;
		goto unmap;
	}
	x->features = rd32(x, M6IN_REG_FEATURES);
	x->ptpEnabled = (BOOLEAN)((x->features & M6IN_FEAT_PTP) != 0);
	x->hapticsEnabled = (BOOLEAN)(x->ptpEnabled && ((x->features & M6IN_FEAT_HAPTICS) != 0));
	x->ptpMode = 0;
	ULONG tpWidth = 0, tpHeight = 0;
	if (x->ptpEnabled) {
		tpWidth = rd32(x, M6IN_REG_TP_WIDTH_001MM);
		tpHeight = rd32(x, M6IN_REG_TP_HEIGHT_001MM);
	}
	size_t dlen = m6in_build_descriptor(x->desc, sizeof(x->desc),
					    x->ptpEnabled, x->hapticsEnabled,
					    tpWidth, tpHeight);
	if (!dlen || dlen > 0xFFFFu) {
		LOG(DPFLTR_ERROR_LEVEL, "failed to build HID report descriptor");
		st = STATUS_INSUFFICIENT_RESOURCES;
		goto unmap;
	}
	x->descLen = (USHORT)dlen;
	x->ctrl = 0;
	wr32(x, M6IN_REG_CTRL, 0);

	memset(&cp, 0, sizeof(cp));
	cp.Version = CONNECT_LINE_BASED;
	cp.LineBased.PhysicalDeviceObject = x->pdo;
	cp.LineBased.InterruptObject = &x->intr;
	cp.LineBased.ServiceRoutine = m6_isr;
	cp.LineBased.ServiceContext = x;
	cp.LineBased.SpinLock = NULL;
	cp.LineBased.SynchronizeIrql = 0;
	cp.LineBased.FloatingSave = FALSE;
	st = IoConnectInterruptEx(&cp);
	if (!NT_SUCCESS(st)) {
		LOG(DPFLTR_ERROR_LEVEL, "IoConnectInterruptEx: %08lx", (ULONG)st);
		x->intr = NULL;
		goto unmap;
	}
	x->mode = M6_MODE_HW;
	LOG(DPFLTR_INFO_LEVEL, "hardware page %llx, features %08lx (ptp=%u haptics=%u geom=%lux%lu desc=%u)",
	    pa.QuadPart, x->features, (ULONG)x->ptpEnabled, (ULONG)x->hapticsEnabled,
	    tpWidth, tpHeight, (ULONG)x->descLen);
	return STATUS_SUCCESS;
unmap:
	MmUnmapIoSpace((PVOID)x->regs, x->regsLen);
	x->regs = NULL;
	return st;
}

static NTSTATUS start_selftest(PM6_EXT x)
{
	LARGE_INTEGER due;
	x->stWork = IoAllocateWorkItem(x->fdo);
	if (!x->stWork)
		return STATUS_INSUFFICIENT_RESOURCES;
	m6in_swq_init(&x->swq);
	m6in_selftest_init(&x->st, M6_SELFTEST_CYCLES);
	x->stStopping = 0;
	x->features = M6IN_FEAT_KBD | M6IN_FEAT_ABS | M6IN_FEAT_REL | M6IN_FEAT_CONSUMER;
	x->ptpEnabled = FALSE;
	x->hapticsEnabled = FALSE;
	x->ptpMode = 0;
	x->descLen = (USHORT)m6in_build_descriptor(x->desc, sizeof(x->desc), 0, 0, 0, 0);
	x->mode = M6_MODE_SELFTEST;
	KeInitializeTimer(&x->stTimer);
	KeInitializeDpc(&x->stDpc, st_dpc, x);
	due.QuadPart = -10LL * 1000 * 1000 * 5; /* first step after 5 s */
	KeSetTimerEx(&x->stTimer, due, M6IN_SELFTEST_TICK_MS, &x->stDpc);
	LOG(DPFLTR_INFO_LEVEL, "self-test mode (no MMIO), %d cycles", M6_SELFTEST_CYCLES);
	return STATUS_SUCCESS;
}

static NTSTATUS m6_start(PM6_EXT x, PIO_STACK_LOCATION sl)
{
	PHYSICAL_ADDRESS pa;
	SIZE_T len;
	BOOLEAN irq;
	NTSTATUS st;
	KIRQL old;

	if (x->mode != M6_MODE_NONE)
		return STATUS_SUCCESS;
	find_resources(sl->Parameters.StartDevice.AllocatedResourcesTranslated, &pa, &len, &irq);
	if (len) {
		if (!irq) {
			LOG(DPFLTR_ERROR_LEVEL, "memory resource without an interrupt");
			return STATUS_DEVICE_CONFIGURATION_ERROR;
		}
		st = start_hw(x, pa, len);
	} else if (g_selftest_flag == 1) {
		st = start_selftest(x);
	} else {
		LOG(DPFLTR_ERROR_LEVEL, "no memory resource and no self-test flag");
		st = STATUS_DEVICE_CONFIGURATION_ERROR;
	}
	if (!NT_SUCCESS(st))
		return st;

	old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
	x->started = TRUE;
	KeReleaseSpinLock(&x->pumpLock, old);
	set_accepting(x, TRUE);
	if (x->mode == M6_MODE_HW)
		ctrl_update(x, M6IN_CTRL_ENABLE, 0); /* the carrier emits current state at 0->1 */
	m6_pump(x);
	write_status(x, FALSE);
	return STATUS_SUCCESS;
}

static VOID m6_stop(PM6_EXT x)
{
	KIRQL old;
	LARGE_INTEGER ms10;

	set_accepting(x, FALSE); /* before the final drain below */
	old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
	x->started = FALSE;
	KeReleaseSpinLock(&x->pumpLock, old);

	if (x->mode == M6_MODE_HW) {
		ctrl_update(x, 0, ~0UL); /* ENABLE 1->0: the carrier flushes its queue */
		if (x->intr) {
			IO_DISCONNECT_INTERRUPT_PARAMETERS dp;
			memset(&dp, 0, sizeof(dp));
			dp.Version = CONNECT_LINE_BASED;
			dp.ConnectionContext.InterruptObject = x->intr;
			IoDisconnectInterruptEx(&dp);
			x->intr = NULL;
		}
		KeFlushQueuedDpcs();
		if (x->regs) {
			MmUnmapIoSpace((PVOID)x->regs, x->regsLen);
			x->regs = NULL;
		}
	} else if (x->mode == M6_MODE_SELFTEST) {
		x->stStopping = 1;
		KeCancelTimer(&x->stTimer);
		KeFlushQueuedDpcs();
		ms10.QuadPart = -10LL * 1000 * 10;
		for (int i = 0; i < 500 && x->stWorkBusy; i++)
			KeDelayExecutionThread(KernelMode, FALSE, &ms10);
		write_status(x, TRUE);
		if (!x->stWorkBusy) {
			IoFreeWorkItem(x->stWork);
			x->stWork = NULL;
		} /* else leak it rather than free it under a running routine */
	}
	x->mode = M6_MODE_NONE;
	x->held.len = 0;
	cancel_reads(x);
}

/* ------------------------------------------------------------------ */
/* Dispatch */

static NTSTATUS m6_pnp(PDEVICE_OBJECT fdo, PIRP irp)
{
	PM6_EXT x = ext_of(fdo);
	PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
	NTSTATUS st;

	switch (sl->MinorFunction) {
	case IRP_MN_START_DEVICE:
		if (!IoForwardIrpSynchronously(x->lower, irp))
			return complete(irp, STATUS_UNSUCCESSFUL, 0);
		st = irp->IoStatus.Status;
		if (NT_SUCCESS(st))
			st = m6_start(x, sl);
		return complete(irp, st, 0);
	case IRP_MN_STOP_DEVICE:
	case IRP_MN_SURPRISE_REMOVAL:
	case IRP_MN_REMOVE_DEVICE:
		m6_stop(x);
		irp->IoStatus.Status = STATUS_SUCCESS;
		break;
	case IRP_MN_QUERY_STOP_DEVICE:
	case IRP_MN_QUERY_REMOVE_DEVICE:
	case IRP_MN_CANCEL_STOP_DEVICE:
	case IRP_MN_CANCEL_REMOVE_DEVICE:
		irp->IoStatus.Status = STATUS_SUCCESS;
		break;
	default:
		break;
	}
	/* hidclass owns the FDO: pass down, never detach or delete it here. */
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(x->lower, irp);
}

static NTSTATUS m6_power(PDEVICE_OBJECT fdo, PIRP irp)
{
	PM6_EXT x = ext_of(fdo);
	PoStartNextPowerIrp(irp);
	IoSkipCurrentIrpStackLocation(irp);
	return PoCallDriver(x->lower, irp);
}

static NTSTATUS m6_passdown(PDEVICE_OBJECT fdo, PIRP irp)
{
	PM6_EXT x = ext_of(fdo);
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(x->lower, irp);
}

static NTSTATUS m6_create_close(PDEVICE_OBJECT fdo, PIRP irp)
{
	(void)fdo;
	return complete(irp, STATUS_SUCCESS, 0);
}

static VOID send_out_locked(PM6_EXT x, UCHAR reportId, const UCHAR *buf, ULONG len, BOOLEAN isFeature)
{
	uint32_t words[M6IN_MAX_REPORT / 4];
	unsigned n = m6in_pack_words(buf, len, words);
	for (unsigned i = 0; i < n; i++)
		wr32(x, M6IN_REG_OUT_DATA + 4 * i, words[i]);
	wr32(x, M6IN_REG_OUT_LEN,
	     (len & 0xFFu) | ((ULONG)reportId << 8) | (isFeature ? M6IN_OUT_FEATURE : 0u));
}

static NTSTATUS write_output(PM6_EXT x, PIRP irp)
{
	PHID_XFER_PACKET p = (PHID_XFER_PACKET)irp->UserBuffer;
	if (!p || !p->reportBuffer || !p->reportBufferLen || p->reportBufferLen > M6IN_MAX_REPORT)
		return complete(irp, STATUS_INVALID_PARAMETER, 0);

	if (p->reportId == M6IN_RID_HAPTIC_TRIGGER) {
		UCHAR frame[M6IN_HAPTIC_TRIGGER_LEN];
		if (!x->hapticsEnabled)
			return complete(irp, STATUS_NOT_SUPPORTED, 0);
		if (p->reportBufferLen >= M6IN_HAPTIC_TRIGGER_LEN &&
		    p->reportBuffer[0] == M6IN_RID_HAPTIC_TRIGGER) {
			memcpy(frame, p->reportBuffer, M6IN_HAPTIC_TRIGGER_LEN);
		} else if (p->reportBufferLen == M6IN_HAPTIC_TRIGGER_LEN - 1) {
			frame[0] = M6IN_RID_HAPTIC_TRIGGER;
			memcpy(frame + 1, p->reportBuffer, M6IN_HAPTIC_TRIGGER_LEN - 1);
		} else {
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		}
		if (x->mode == M6_MODE_HW) {
			KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
			if (x->started && x->regs)
				send_out_locked(x, M6IN_RID_HAPTIC_TRIGGER, frame,
						M6IN_HAPTIC_TRIGGER_LEN, FALSE);
			KeReleaseSpinLock(&x->pumpLock, old);
		}
		return complete(irp, STATUS_SUCCESS, p->reportBufferLen);
	}

	int led = m6in_led_from_output(p->reportId, p->reportBuffer, p->reportBufferLen);
	if (led >= 0) {
		LONG prev = InterlockedExchangeM6(&x->lastLed, led);
		InterlockedIncrementM6(&x->ledWrites);
		if ((prev ^ led) & M6IN_LED_CAPS)
			InterlockedIncrementM6(&x->capsToggles);
	}
	if (x->mode == M6_MODE_HW) {
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (x->started && x->regs)
			send_out_locked(x, p->reportId, p->reportBuffer, p->reportBufferLen, FALSE);
		KeReleaseSpinLock(&x->pumpLock, old);
	}
	return complete(irp, STATUS_SUCCESS, p->reportBufferLen);
}

static NTSTATUS get_feature(PM6_EXT x, PIRP irp)
{
	PHID_XFER_PACKET p = (PHID_XFER_PACKET)irp->UserBuffer;
	if (!p || !p->reportBuffer)
		return complete(irp, STATUS_INVALID_PARAMETER, 0);
	if (!x->ptpEnabled)
		return complete(irp, STATUS_NOT_SUPPORTED, 0);

	switch (p->reportId) {
	case M6IN_RID_PTP_CAPS:
		if (p->reportBufferLen < M6IN_PTP_CAPS_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		p->reportBuffer[0] = M6IN_RID_PTP_CAPS;
		p->reportBuffer[1] = M6IN_PTP_MAX_CONTACTS;
		p->reportBuffer[2] = x->hapticsEnabled ? 1u : 0u;
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_CAPS_LEN);
	case M6IN_RID_PTP_CERT:
		if (p->reportBufferLen < M6IN_PTP_CERT_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		p->reportBuffer[0] = M6IN_RID_PTP_CERT;
		memcpy(p->reportBuffer + 1, m6in_ptp_cert_blob(), M6IN_PTP_CERT_BLOB_LEN);
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_CERT_LEN);
	case M6IN_RID_PTP_MODE:
		if (p->reportBufferLen < M6IN_PTP_MODE_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		p->reportBuffer[0] = M6IN_RID_PTP_MODE;
		p->reportBuffer[1] = x->ptpMode;
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_MODE_LEN);
	case M6IN_RID_PTP_SELECT: {
		ULONG cfgFlags = 0;
		if (p->reportBufferLen < M6IN_PTP_SELECT_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		cfgFlags = rd32(x, M6IN_REG_CFG_FLAGS);
		KeReleaseSpinLock(&x->pumpLock, old);
		p->reportBuffer[0] = M6IN_RID_PTP_SELECT;
		p->reportBuffer[1] = (UCHAR)((cfgFlags >> 5) & 0x03u);
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_SELECT_LEN);
	}
	case M6IN_RID_PTP_THRESHOLD: {
		ULONG cfgHaptic = 0;
		if (!x->hapticsEnabled)
			return complete(irp, STATUS_NOT_SUPPORTED, 0);
		if (p->reportBufferLen < M6IN_PTP_THRESHOLD_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		cfgHaptic = rd32(x, M6IN_REG_CFG_HAPTIC);
		KeReleaseSpinLock(&x->pumpLock, old);
		UCHAR lvl = (UCHAR)((cfgHaptic >> 8) & 0xFFu);
		if (lvl < 1u || lvl > 3u)
			lvl = 2u;
		p->reportBuffer[0] = M6IN_RID_PTP_THRESHOLD;
		p->reportBuffer[1] = lvl;
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_THRESHOLD_LEN);
	}
	case M6IN_RID_HAPTIC_INTENSITY: {
		ULONG cfgHaptic = 0;
		if (!x->hapticsEnabled)
			return complete(irp, STATUS_NOT_SUPPORTED, 0);
		if (p->reportBufferLen < M6IN_HAPTIC_INTENSITY_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		cfgHaptic = rd32(x, M6IN_REG_CFG_HAPTIC);
		KeReleaseSpinLock(&x->pumpLock, old);
		UCHAR inten = (UCHAR)(cfgHaptic & 0xFFu);
		if (inten > 100u)
			inten = 100u;
		p->reportBuffer[0] = M6IN_RID_HAPTIC_INTENSITY;
		p->reportBuffer[1] = inten;
		return complete(irp, STATUS_SUCCESS, M6IN_HAPTIC_INTENSITY_LEN);
	}
	case M6IN_RID_HAPTIC_WAVEFORMS:
		if (!x->hapticsEnabled)
			return complete(irp, STATUS_NOT_SUPPORTED, 0);
		if (p->reportBufferLen < M6IN_HAPTIC_WAVEFORMS_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		m6in_build_haptic_waveforms(p->reportBuffer);
		return complete(irp, STATUS_SUCCESS, M6IN_HAPTIC_WAVEFORMS_LEN);
	case M6IN_RID_MTP_SETTINGS: {
		struct m6in_mtp_settings s;
		ULONG tpWidth, tpHeight, tpCaps, cfgFlags, cfgHaptic, cfgDwt;
		ULONG statPalm, statClicks, statDeep;
		if (p->reportBufferLen < M6IN_MTP_SETTINGS_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		tpWidth = rd32(x, M6IN_REG_TP_WIDTH_001MM);
		tpHeight = rd32(x, M6IN_REG_TP_HEIGHT_001MM);
		tpCaps = rd32(x, M6IN_REG_TP_CAPS_FLAGS);
		cfgFlags = rd32(x, M6IN_REG_CFG_FLAGS);
		cfgHaptic = rd32(x, M6IN_REG_CFG_HAPTIC);
		cfgDwt = rd32(x, M6IN_REG_CFG_DWT_MS);
		statPalm = rd32(x, M6IN_REG_STAT_PALM_REJECTS);
		statClicks = rd32(x, M6IN_REG_STAT_HAPTIC_CLICKS);
		statDeep = rd32(x, M6IN_REG_STAT_DEEP_CLICKS);
		KeReleaseSpinLock(&x->pumpLock, old);

		memset(&s, 0, sizeof(s));
		s.Version = M6IN_MTP_SETTINGS_VERSION;
		s.Flags = 0u;
		s.HapticEnabled = (cfgFlags & M6IN_CFG_HAPTIC_ENABLED) ? 1u : 0u;
		s.HapticIntensity = cfgHaptic & 0xFFu;
		s.ClickLevel = (cfgHaptic >> 8) & 0xFFu;
		s.SilentClick = (cfgFlags & M6IN_CFG_SILENT_CLICK) ? 1u : 0u;
		s.ForceClickEnabled = (cfgFlags & M6IN_CFG_FORCE_CLICK_ENABLED) ? 1u : 0u;
		s.TapToClick = (cfgFlags & M6IN_CFG_TAP_TO_CLICK) ? 1u : 0u;
		s.PalmRejectionEnabled = (cfgFlags & M6IN_CFG_PALM_REJECTION) ? 1u : 0u;
		s.PalmTypingDelayMs = cfgDwt;
		s.PalmEdgeZonePercent = (cfgHaptic >> 24) & 0xFFu;
		s.FnMode = (cfgHaptic >> 16) & 0xFFu;
		s.ActuatorReady = (tpCaps & M6IN_TPCAPS_ACT_READY) ? 1u : 0u;
		s.HostHapticActive = (tpCaps & M6IN_TPCAPS_HOST_HAPTIC) ? 1u : 0u;
		s.FactoryPressStrength = (tpCaps >> 8) & 0xFFu;
		s.FactoryReleaseStrength = (tpCaps >> 16) & 0xFFu;
		s.SensorWidthHundredthsMm = tpWidth;
		s.SensorHeightHundredthsMm = tpHeight;
		s.PalmRejectionsTotal = statPalm;
		s.HapticClicksPlayed = statClicks;
		s.DeepClicksPlayed = statDeep;

		p->reportBuffer[0] = M6IN_RID_MTP_SETTINGS;
		memcpy(p->reportBuffer + 1, &s, sizeof(s));
		return complete(irp, STATUS_SUCCESS, M6IN_MTP_SETTINGS_LEN);
	}
	default:
		return complete(irp, STATUS_NOT_SUPPORTED, 0);
	}
}

static NTSTATUS set_feature(PM6_EXT x, PIRP irp)
{
	PHID_XFER_PACKET p = (PHID_XFER_PACKET)irp->UserBuffer;
	if (!p || !p->reportBuffer || p->reportBufferLen < 1)
		return complete(irp, STATUS_INVALID_PARAMETER, 0);
	if (!x->ptpEnabled)
		return complete(irp, STATUS_NOT_SUPPORTED, 0);
	if (p->reportBuffer[0] != p->reportId)
		return complete(irp, STATUS_INVALID_PARAMETER, 0);

	switch (p->reportId) {
	case M6IN_RID_PTP_MODE: {
		if (p->reportBufferLen < M6IN_PTP_MODE_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		UCHAR mode = (p->reportBuffer[1] == 3u) ? 3u : 0u;
		UCHAR out[M6IN_PTP_MODE_LEN] = { M6IN_RID_PTP_MODE, mode };
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		x->ptpMode = mode;
		if (mode == 3u)
			ctrl_update(x, M6IN_CTRL_PTP_MODE, 0);
		else
			ctrl_update(x, 0, M6IN_CTRL_PTP_MODE);
		send_out_locked(x, M6IN_RID_PTP_MODE, out, sizeof(out), TRUE);
		KeReleaseSpinLock(&x->pumpLock, old);
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_MODE_LEN);
	}
	case M6IN_RID_PTP_SELECT: {
		if (p->reportBufferLen < M6IN_PTP_SELECT_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		UCHAR mask = p->reportBuffer[1] & 0x03u;
		UCHAR out[M6IN_PTP_SELECT_LEN] = { M6IN_RID_PTP_SELECT, mask };
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		send_out_locked(x, M6IN_RID_PTP_SELECT, out, sizeof(out), TRUE);
		KeReleaseSpinLock(&x->pumpLock, old);
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_SELECT_LEN);
	}
	case M6IN_RID_PTP_THRESHOLD: {
		if (!x->hapticsEnabled)
			return complete(irp, STATUS_NOT_SUPPORTED, 0);
		if (p->reportBufferLen < M6IN_PTP_THRESHOLD_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		UCHAR lvl = p->reportBuffer[1];
		if (lvl < 1u || lvl > 3u)
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		UCHAR out[M6IN_PTP_THRESHOLD_LEN] = { M6IN_RID_PTP_THRESHOLD, lvl };
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		send_out_locked(x, M6IN_RID_PTP_THRESHOLD, out, sizeof(out), TRUE);
		KeReleaseSpinLock(&x->pumpLock, old);
		return complete(irp, STATUS_SUCCESS, M6IN_PTP_THRESHOLD_LEN);
	}
	case M6IN_RID_HAPTIC_INTENSITY: {
		if (!x->hapticsEnabled)
			return complete(irp, STATUS_NOT_SUPPORTED, 0);
		if (p->reportBufferLen < M6IN_HAPTIC_INTENSITY_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		UCHAR inten = p->reportBuffer[1];
		if (inten > 100u)
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		UCHAR out[M6IN_HAPTIC_INTENSITY_LEN] = { M6IN_RID_HAPTIC_INTENSITY, inten };
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		send_out_locked(x, M6IN_RID_HAPTIC_INTENSITY, out, sizeof(out), TRUE);
		KeReleaseSpinLock(&x->pumpLock, old);
		return complete(irp, STATUS_SUCCESS, M6IN_HAPTIC_INTENSITY_LEN);
	}
	case M6IN_RID_MTP_SETTINGS: {
		struct m6in_mtp_settings s;
		if (p->reportBufferLen < M6IN_MTP_SETTINGS_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		memcpy(&s, p->reportBuffer + 1, sizeof(s));
		ULONG inten = s.HapticIntensity > 100u ? 100u : s.HapticIntensity;
		ULONG lvl = (s.ClickLevel >= 1u && s.ClickLevel <= 3u) ? s.ClickLevel : 2u;
		ULONG fnMode = s.FnMode <= 2u ? s.FnMode : 1u;
		ULONG edgePct = s.PalmEdgeZonePercent > 35u ? 35u : s.PalmEdgeZonePercent;
		ULONG dwtMs = s.PalmTypingDelayMs > 2000u ? 2000u : s.PalmTypingDelayMs;
		ULONG newHaptic = (inten & 0xFFu) | ((lvl & 0xFFu) << 8) |
				  ((fnMode & 0xFFu) << 16) | ((edgePct & 0xFFu) << 24);
		ULONG commit = M6IN_CFG_COMMIT_APPLY |
			       ((s.Flags & M6IN_MTP_SET_FLAG_PREVIEW_CLICK) ? M6IN_CFG_COMMIT_PREVIEW : 0u);
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		ULONG curFlags = rd32(x, M6IN_REG_CFG_FLAGS);
		ULONG newFlags = (curFlags & ~0x1Fu) |
				 (s.HapticEnabled ? M6IN_CFG_HAPTIC_ENABLED : 0u) |
				 (s.SilentClick ? M6IN_CFG_SILENT_CLICK : 0u) |
				 (s.ForceClickEnabled ? M6IN_CFG_FORCE_CLICK_ENABLED : 0u) |
				 (s.TapToClick ? M6IN_CFG_TAP_TO_CLICK : 0u) |
				 (s.PalmRejectionEnabled ? M6IN_CFG_PALM_REJECTION : 0u);
		wr32(x, M6IN_REG_CFG_FLAGS, newFlags);
		wr32(x, M6IN_REG_CFG_HAPTIC, newHaptic);
		wr32(x, M6IN_REG_CFG_DWT_MS, dwtMs);
		wr32(x, M6IN_REG_CFG_COMMIT, commit);
		KeReleaseSpinLock(&x->pumpLock, old);
		return complete(irp, STATUS_SUCCESS, M6IN_MTP_SETTINGS_LEN);
	}
	case M6IN_RID_MTP_TEST_HAPTIC: {
		struct m6in_mtp_test_haptic_req req;
		if (p->reportBufferLen < M6IN_MTP_TEST_HAPTIC_LEN)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		memcpy(&req, p->reportBuffer + 1, sizeof(req));
		if (req.Kind < 1u || req.Kind > 3u)
			return complete(irp, STATUS_INVALID_PARAMETER, 0);
		ULONG inten = (req.Intensity > 100u) ? 0xFFu : req.Intensity;
		ULONG val = (req.Kind & 0xFFu) | (inten << 8);
		KIRQL old = KeAcquireSpinLockRaiseToDpc(&x->pumpLock);
		if (!x->started || x->mode != M6_MODE_HW || !x->regs) {
			KeReleaseSpinLock(&x->pumpLock, old);
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		}
		wr32(x, M6IN_REG_HAPTIC_TEST, val);
		KeReleaseSpinLock(&x->pumpLock, old);
		return complete(irp, STATUS_SUCCESS, M6IN_MTP_TEST_HAPTIC_LEN);
	}
	default:
		return complete(irp, STATUS_NOT_SUPPORTED, 0);
	}
}

static NTSTATUS get_string(PIRP irp, PIO_STACK_LOCATION sl)
{
	static const WCHAR mfr[] = L"M6 project";
	static const WCHAR prod[] = L"M6 keyboard and pointer";
	static const WCHAR serial[] = L"0";
	ULONG id = (ULONG)((ULONG_PTR)sl->Parameters.DeviceIoControl.Type3InputBuffer & 0xFFFF);
	const WCHAR *s;
	ULONG bytes;

	switch (id) {
	case HID_STRING_ID_IMANUFACTURER:
		s = mfr, bytes = sizeof(mfr);
		break;
	case HID_STRING_ID_IPRODUCT:
		s = prod, bytes = sizeof(prod);
		break;
	case HID_STRING_ID_ISERIALNUMBER:
		s = serial, bytes = sizeof(serial);
		break;
	default:
		return complete(irp, STATUS_INVALID_PARAMETER, 0);
	}
	if (!irp->UserBuffer || sl->Parameters.DeviceIoControl.OutputBufferLength < bytes)
		return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
	memcpy(irp->UserBuffer, s, bytes);
	return complete(irp, STATUS_SUCCESS, bytes);
}

static NTSTATUS m6_internal_ioctl(PDEVICE_OBJECT fdo, PIRP irp)
{
	PM6_EXT x = ext_of(fdo);
	PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
	ULONG outLen = sl->Parameters.DeviceIoControl.OutputBufferLength;

	switch (sl->Parameters.DeviceIoControl.IoControlCode) {
	case IOCTL_HID_GET_DEVICE_DESCRIPTOR: {
		PHID_DESCRIPTOR d = (PHID_DESCRIPTOR)irp->UserBuffer;
		if (!d || outLen < sizeof(HID_DESCRIPTOR))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		memset(d, 0, sizeof(*d));
		d->bLength = sizeof(HID_DESCRIPTOR);
		d->bDescriptorType = HID_HID_DESCRIPTOR_TYPE;
		d->bcdHID = 0x0111;
		d->bCountry = 0;
		d->bNumDescriptors = 1;
		d->DescriptorList[0].bReportType = HID_REPORT_DESCRIPTOR_TYPE;
		d->DescriptorList[0].wReportLength = x->descLen;
		return complete(irp, STATUS_SUCCESS, sizeof(HID_DESCRIPTOR));
	}
	case IOCTL_HID_GET_REPORT_DESCRIPTOR:
		if (!irp->UserBuffer || outLen < x->descLen)
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		memcpy(irp->UserBuffer, x->desc, x->descLen);
		return complete(irp, STATUS_SUCCESS, x->descLen);
	case IOCTL_HID_GET_DEVICE_ATTRIBUTES: {
		PHID_DEVICE_ATTRIBUTES a = (PHID_DEVICE_ATTRIBUTES)irp->UserBuffer;
		if (!a || outLen < sizeof(HID_DEVICE_ATTRIBUTES))
			return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
		memset(a, 0, sizeof(*a));
		a->Size = sizeof(HID_DEVICE_ATTRIBUTES);
		a->VendorID = M6IN_VID;
		a->ProductID = M6IN_PID;
		a->VersionNumber = M6IN_VERSION_BCD;
		return complete(irp, STATUS_SUCCESS, sizeof(HID_DEVICE_ATTRIBUTES));
	}
	case IOCTL_HID_READ_REPORT:
		if (!is_accepting(x))
			return complete(irp, STATUS_DEVICE_NOT_READY, 0);
		IoCsqInsertIrp(&x->csq, irp, NULL); /* marks it pending */
		/* The IRP may already be completed (pump, stop, cancel): never touch it again. If stop
		 * began between the check and the insert, its drain may have run already: drain here. */
		if (!is_accepting(x))
			cancel_reads(x);
		else
			m6_pump(x);
		return STATUS_PENDING;
	case IOCTL_HID_WRITE_REPORT:
	case IOCTL_HID_SET_OUTPUT_REPORT:
		return write_output(x, irp);
	case IOCTL_HID_GET_STRING:
		return get_string(irp, sl);
	case IOCTL_HID_ACTIVATE_DEVICE:
	case IOCTL_HID_DEACTIVATE_DEVICE:
		return complete(irp, STATUS_SUCCESS, 0);
	case IOCTL_HID_GET_FEATURE:
		return get_feature(x, irp);
	case IOCTL_HID_SET_FEATURE:
		return set_feature(x, irp);
	case IOCTL_HID_GET_INPUT_REPORT:
	case IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST:
	default:
		return complete(irp, STATUS_NOT_SUPPORTED, 0);
	}
}

/* ------------------------------------------------------------------ */
/* Driver entry */

static NTSTATUS m6_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT fdo)
{
	PHID_DEVICE_EXTENSION hx = (PHID_DEVICE_EXTENSION)fdo->DeviceExtension;
	PM6_EXT x = (PM6_EXT)hx->MiniDeviceExtension;
	(void)drv;

	memset(x, 0, sizeof(*x));
	x->fdo = fdo;
	x->pdo = hx->PhysicalDeviceObject;
	x->lower = hx->NextDeviceObject;
	x->descLen = (USHORT)m6in_build_descriptor(x->desc, sizeof(x->desc), 0, 0, 0, 0);
	x->csqLock = 0;
	x->pumpLock = 0;
	InitializeListHead(&x->readList);
	IoCsqInitialize(&x->csq, csq_insert, csq_remove, csq_peek, csq_acquire, csq_release, csq_complete_canceled);
	KeInitializeDpc(&x->dpc, m6_dpc, x);
	fdo->Flags &= ~DO_DEVICE_INITIALIZING;
	return STATUS_SUCCESS;
}

static VOID m6_unload(PDRIVER_OBJECT drv)
{
	(void)drv;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regPath)
{
	HID_MINIDRIVER_REGISTRATION reg;
	NTSTATUS st;

	drv->MajorFunction[IRP_MJ_CREATE] = m6_create_close;
	drv->MajorFunction[IRP_MJ_CLOSE] = m6_create_close;
	drv->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = m6_internal_ioctl;
	drv->MajorFunction[IRP_MJ_PNP] = m6_pnp;
	drv->MajorFunction[IRP_MJ_POWER] = m6_power;
	drv->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = m6_passdown;
	drv->DriverExtension->AddDevice = m6_add_device;
	drv->DriverUnload = m6_unload;

	g_selftest_flag = read_selftest_flag();

	memset(&reg, 0, sizeof(reg));
	reg.Revision = HID_REVISION;
	reg.DriverObject = drv;
	reg.RegistryPath = regPath;
	reg.DeviceExtensionSize = sizeof(M6_EXT);
	reg.DevicesArePolled = FALSE;
	st = HidRegisterMinidriver(&reg);
	LOG(DPFLTR_INFO_LEVEL, "HidRegisterMinidriver %08lx (self-test flag %lu)", (ULONG)st, g_selftest_flag);
	return st;
}
