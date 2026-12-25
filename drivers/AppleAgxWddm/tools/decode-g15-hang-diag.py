#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode the AgxwG15HangDiag registry blob ('G15H', core/agxw_g15_boot.h)
and, given one, the AgxwAdmissionTrace blob ('AGXA', km/AppleAgxWddm.h).

Usage: decode-g15-hang-diag.py <hex | decimal bytes | file> [<second dump>]
Accepts plain hex or space/comma separated decimal bytes (PowerShell's
default REG_BINARY rendering). With two G15H dumps taken a few seconds apart
it also says whether the completion thread's heartbeat advanced.
For AgxwDdiJournal ('G17D') use
integration/agx-wddm-g17-render-start/decode-ddi-journal.py.
"""
import struct
import sys

G15H = 0x48353147
AGXA = 0x41584741
FIELDS: "list[str]" = (
    "magic version size writes write_ms create_device_calls "
    "create_device_failures create_device_last_fail_detail "
    "create_device_last_fail_status create_device_last_fail_ms "
    "create_device_last_ok_ms destroy_device_entries destroy_device_ok "
    "destroy_device_failures destroy_device_last_detail "
    "destroy_device_last_status destroy_device_last_entry_ms "
    "destroy_device_last_exit_ms destroy_busy_at_entry destroy_predrain_max_ms "
    "destroy_predrain_expired destroy_pending_cancelled "
    "destroy_locked_wait_max_ms destroy_not_idle destroy_ctx_recoveries "
    "destroy_losses context_destroy_entries context_destroy_failures "
    "process_destroy_entries process_destroy_failures preempt_commands "
    "preempt_acks preempt_last_fence preempt_enqueue_refused preempt_pending "
    "preempt_blockers query_engine_status_calls query_engine_last_responsive "
    "tdr_resets tdr_restarts tdr_last_reset_ms last_completed_fence poison_bits "
    "outstanding inflight_slot active_slot shared_job_owner pending_count "
    "head_fence head_slot head_age_ms head_last_result head_age_max_ms "
    "head_age_max_fence head_age_max_slot hang_handoff_ms hang_handoffs "
    "hang_last_fence hang_last_slot hang_last_age_ms hang_last_result "
    "hang_last_fw_phase hang_last_ms").split()
SIGNED = {"create_device_last_fail_status", "destroy_device_last_status",
          "head_last_result", "hang_last_result"}
SIZE = 4 * len(FIELDS)  # 252
POISON = ["PagingPoisoned", "CompletionPoisoned", "MailboxPoisoned", "G17GpuOff",
          "Lost", "boot.faulted", "boot.!running", "Stopping", "TimeoutPending"]
BLOCKERS = ["g17-fences-outstanding", "admission-refs", "boundary-not-ready",
            "accepted-submissions", "publication-in-flight", "immediate-queue"]
CREATE_FAIL = {
    1: "null adapter/args", 2: "adapter not ready (Stopping/!Started/!FirmwareBooted/"
    "create_devices=0)", 3: "reserved flag bits", 4: "device pool allocation",
    5: "process admission", 6: "adapter not ready after VM describe",
    7: "process incompatible/reference", 8: "VM create (status = agxw_vm result)"}
DESTROY = {
    0: "ok", 1: "busy: open allocations/contexts", 2: "queue drain failed",
    3: "busy: UAT objects", 4: "UAT destroy failed", 5: "process dereference",
    6: "VM destroy failed (G17 VmDestroy)", 7: "VM destroy failed + process restore",
    8: "VM slot identity mismatch", 9: "busy: VM live references"}
ADMISSION_STAGES = {
    1: "CREATE_PROCESS", 2: "CREATE_DEVICE", 3: "CREATE_CONTEXT",
    4: "DISPLAY_RESOURCE", 5: "DISPLAY_START", 6: "STANDARD_ALLOCATION",
    7: "CREATE_ALLOCATION", 8: "OPEN_ALLOCATION", 9: "DESCRIBE_ALLOCATION"}


def parse(text: str) -> bytes:
    text = text.strip()
    if any(c in text for c in " ,\n") and all(
            t.isdigit() for t in text.replace(",", " ").split()):
        return bytes(int(t) for t in text.replace(",", " ").split())
    return bytes.fromhex("".join(text.split()))


def load(arg: str) -> bytes:
    try:
        with open(arg, encoding="utf-8") as f:
            arg = f.read()
    except OSError:
        pass
    return parse(arg)


def bits(val: int, names) -> str:
    return "[" + " ".join(n for i, n in enumerate(names) if val >> i & 1) + "]"


def ntstatus(v: int) -> str:
    return f"{v & 0xffffffff:#010x}" if v < 0 else f"{v}"


def decode_g15h(b: bytes) -> dict:
    v = list(struct.unpack_from(f"<{len(FIELDS)}I", b, 0))
    d = dict(zip(FIELDS, v))
    for k in SIGNED:
        d[k] = struct.unpack_from("<i", b, 4 * FIELDS.index(k))[0]
    return d


def print_g15h(d: dict) -> None:
    for k in FIELDS[3:]:
        val = d[k]
        extra = ""
        if k == "poison_bits":
            extra = "  " + bits(val, POISON)
        elif k == "preempt_blockers":
            extra = "  " + bits(val, BLOCKERS)
        elif k == "create_device_last_fail_detail" and d["create_device_failures"]:
            extra = f"  <- {CREATE_FAIL.get(val, 'unknown')}"
        elif k == "destroy_device_last_detail" and d["destroy_device_entries"]:
            extra = f"  <- {DESTROY.get(val, 'unknown')}"
        elif k in ("create_device_last_fail_status", "destroy_device_last_status"):
            extra = f"  ({ntstatus(val)})"
        if k in SIGNED:
            print(f"{k:32} {val}{extra}")
        else:
            print(f"{k:32} {val:#x} ({val}){extra}")


def verdict(d: dict) -> None:
    print("--- verdict")
    p = d["poison_bits"]
    if p & 0x18:
        print("GPU lost/off in the KMD (Lost or G17GpuOff): a loss path ran; "
              f"destroy_losses={d['destroy_losses']} tdr_resets={d['tdr_resets']}")
    elif p & 0x60:
        print("firmware boot faulted or not running, KMD not marked lost")
    elif p:
        print("adapter poisoned " + bits(p, POISON))
    else:
        print("KMD not lost, not poisoned")
    if d["create_device_failures"] and d["create_device_last_fail_ms"] >= d["create_device_last_ok_ms"]:
        print(f"CreateDevice is failing now: detail {d['create_device_last_fail_detail']} "
              f"({CREATE_FAIL.get(d['create_device_last_fail_detail'], '?')}) "
              f"status {ntstatus(d['create_device_last_fail_status'])}")
    entries, ok, fail = d["destroy_device_entries"], d["destroy_device_ok"], d["destroy_device_failures"]
    if entries > ok + fail:
        print(f"a DestroyDevice is IN PROGRESS or stuck: entries {entries} > ok {ok} + failures {fail}"
              f" (last entry at {d['destroy_device_last_entry_ms']} ms, last exit"
              f" {d['destroy_device_last_exit_ms']} ms)")
    if d["destroy_predrain_expired"] or d["destroy_not_idle"]:
        print(f"a departing device had GPU work that would not drain: predrain expired "
              f"{d['destroy_predrain_expired']}, locked not-idle {d['destroy_not_idle']}, "
              f"recovered {d['destroy_ctx_recoveries']}, lost {d['destroy_losses']}")
    if d["destroy_pending_cancelled"]:
        print(f"{d['destroy_pending_cancelled']} unpublished submit(s) of departing devices cancelled")
    if d["preempt_pending"]:
        print(f"dxgkrnl preemption NOT acknowledged ({d['preempt_pending']} pending), blocked by "
              + bits(d["preempt_blockers"], BLOCKERS))
    if d["hang_handoffs"]:
        print(f"{d['hang_handoffs']} hung fence(s) handed to dxgkrnl TDR: last fence "
              f"{d['hang_last_fence']:#x} slot {d['hang_last_slot']} age {d['hang_last_age_ms']} ms"
              f" fw phase {d['hang_last_fw_phase']}")
    if d["tdr_resets"] or d["tdr_restarts"]:
        print(f"dxgkrnl TDR reached the KMD: resets {d['tdr_resets']} restarts {d['tdr_restarts']}"
              f" (last at {d['tdr_last_reset_ms']} ms)")
    if d["head_fence"]:
        print(f"oldest outstanding fence {d['head_fence']:#x} slot {d['head_slot']} is "
              f"{d['head_age_ms']} ms old")
    print(f"worst head age this boot: {d['head_age_max_ms']} ms (fence "
          f"{d['head_age_max_fence']:#x} slot {d['head_age_max_slot']})")


def print_agxa(b: bytes) -> None:
    v = struct.unpack_from("<5Ii4I", b, 0)
    print(f"admission trace: stage {v[3]} ({ADMISSION_STAGES.get(v[3], '?')}) detail {v[4]:#x}"
          f" status {ntstatus(v[5])} arg0 {v[6]:#x} arg1 {v[7]:#x} arg2 {v[8]:#x}")


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    blobs = [load(a) for a in sys.argv[1:3]]
    g15h = []
    for b in blobs:
        if len(b) < 4:
            print(f"short blob: {len(b)} bytes")
            return 2
        magic = struct.unpack_from("<I", b, 0)[0]
        if magic == AGXA and len(b) >= 40:
            print_agxa(b)
        elif magic == G15H:
            if len(b) < SIZE:
                print(f"short G15H blob: {len(b)} bytes (want {SIZE})")
                return 2
            g15h.append(decode_g15h(b))
        else:
            print(f"unknown magic {magic:#x} ({len(b)} bytes)")
            return 2
    for i, d in enumerate(g15h):
        if len(g15h) > 1:
            print(f"=== G15H dump {i + 1}")
        print_g15h(d)
    if g15h:
        verdict(g15h[-1])
    if len(g15h) == 2:
        a, b = g15h
        if b["writes"] > a["writes"] and b["write_ms"] > a["write_ms"]:
            print(f"heartbeat ADVANCED: {b['writes'] - a['writes']} writes in "
                  f"{b['write_ms'] - a['write_ms']} ms (completion thread alive)")
        else:
            print("heartbeat STOPPED between the dumps: the completion/flush thread is "
                  "wedged (or idle with nothing dirty: check preempt_pending and head_age_ms)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
