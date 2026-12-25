#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AgxwDdiJournal, the J813 G17 render adapter's DDI journal.

Input (one argument, or stdin):
  - the raw REG_BINARY bytes (1616 bytes);
  - a .reg export containing "AgxwDdiJournal"=hex:...;
  - `reg query ... /v AgxwDdiJournal` output, or a bare hex string.

--registry FILE (or the values of a .reg export / `reg query` given as the
input) adds the paging record set Probe.c persists beside the journal
(0.19.17.0, drivers/AppleAgxWddm/FAILURE-MODES-singlepage.md): the
first-failure record, the dropped-update counter, the single-page summary
that survives ring overflow, shadow telemetry and the 16 KiB group counters.
It also adds the boot's first refused G17 command, AgxwRefusalRecord
(REG_BINARY), and AgxwRefusalCount (0.19.18.0,
drivers/AppleAgxWddm/FAILURE-MODES-refusal-evidence.md), and the job's
per-generation records, AgxwJobGenerations (REG_BINARY): since 0.19.21.0 a
ring of the last 64 render generations, generation g in slot (g - 1) % 64,
read by generation (drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md O,
F118). FILE may be a .reg
export, `reg query` output, or the replays' registry.txt (Name=d:hex for a
little-endian DWORD, Name=b:hex for REG_BINARY).

Layout: struct agxw_g17_ddi_journal in drivers/AppleAgxWddm/core/agxw_agx3_boot.h.
Entry meanings: integration/agx-wddm-g17-render-start/FAILURE-MODEL.md.
Exit status: 0 decoded, 2 unreadable or not a journal.
"""
import argparse
import json
import re
import struct
import sys

MAGIC = 0x44373147  # 'G17D'
VERSION = 1
HEADER = "<6I2i12I"
ENTRY = "<IHHiIQ"
CAPACITY = 64
SIZE = struct.calcsize(HEADER) + CAPACITY * struct.calcsize(ENTRY)
STATUS_NONE = 0x7FFFFFFF

HEADER_FIELDS = ("magic", "version", "size", "capacity", "total", "lost", "sync_first",
                 "sync_last", "sync_ok", "sync_fail", "dpc_true", "dpc_false", "notified",
                 "faults", "inflight", "shadow_live", "shadow_leases", "flush_tlb", "root_bits",
                 "persisted")
DDI = {1: "START", 2: "QUERY_SEGMENT", 3: "CREATE_DEVICE", 4: "DESTROY_DEVICE",
       5: "CREATE_CONTEXT", 6: "DESTROY_CONTEXT", 7: "CREATE_ALLOCATION", 8: "BUILD_PAGING",
       9: "SET_ROOT", 10: "SUBMIT", 11: "JOB_OPEN", 12: "JOB_SUBMIT", 13: "SERVICE",
       14: "NOTIFY", 15: "RESET", 16: "RESTART", 17: "CREATE_PROCESS", 18: "QUERY_ADAPTER_INFO"}
REASON = {0: "OK", 1: "NOT_READY", 2: "ARGUMENT", 3: "CONTEXT_RANGE", 4: "ALLOCATION",
          5: "PUBLISH_FAILED", 6: "VM_NOT_PUBLISHED", 7: "DMA_FETCH", 8: "CMD_HEADER",
          9: "CMD_TYPE", 10: "SHADOW_PRESENT", 11: "JOB_OPEN_FAILED",
          12: "JOB_SUBMIT_REFUSED", 13: "JOB_FAULTED", 14: "NOTIFY_FAILED", 15: "LOST",
          16: "SECOND_CONTEXT", 17: "PRIVATE_MAPPING_LOST", 18: "ROOT_STALE",
          19: "PLAN_REFUSED", 20: "SHADOW_LEASE", 21: "RETAINED", 22: "QUEUE_FULL",
          23: "PRIVATE_DATA", 24: "CONTEXT", 25: "TIMEOUT", 26: "DRIVER_RANGE_SKIP",
          27: "REASSERTED", 28: "RESERVATION", 29: "REDIRECTED", 30: "DESTROY_BUSY",
          31: "PARTIAL_LEAF", 32: "JOB_POOL", 33: "FENCE_REFUSED", 34: "STALL",
          35: "HANDOFF", 36: "SCRUB", 37: "BINDING", 38: "SINGLE_PAGE", 39: "PAGING_DROPPED",
          40: "BINDS_DROPPED", 41: "REFUSAL",
          # 0.19.20.0 (FAILURE-MODES-g17-compute.md N)
          42: "COMPUTE_NO_RENDER", 43: "COMPUTE_REFUSED", 44: "TIB",
          53: "CONTAINED", 54: "COLD_RESTART"}
# Paging refusal details (PagingFailureDetail; Paging.c enum agxw_paging_update_detail
# and the leaf/table details of AppleAgxWddmMemory.c / Paging.c).
UPDATE_DETAIL = {0: "NONE", 1: "HEADER", 2: "PROCESS", 3: "FLAGS", 4: "64K_LEVEL",
                 5: "PROTECTION", 6: "PARTIAL_CLEAR", 7: "INITIAL_PTE", 8: "SPAN", 9: "VA",
                 10: "ALLOCATION", 11: "ALLOCATION_RANGE", 12: "SHADOW", 13: "STAGING",
                 14: "CHILD_SHADOW", 15: "INITIAL_ENCODE", 16: "LEAF_64K", 17: "LEAF_4K",
                 18: "TABLE", 19: "PARTIAL_LIVE", 20: "SP_USE64K", 21: "SP_MIXED",
                 22: "SP_NOT_REPEATING", 23: "SP_NOT_CONTIGUOUS", 24: "SP_WRITABLE",
                 161: "LEAF_ZERO", 162: "LEAF_ADAPTER_INDEX", 163: "LEAF_SEGMENT",
                 164: "LEAF_LARGE_PAGE", 165: "LEAF_PROTECTION_BITS", 166: "LEAF_WRITE_ONLY_RO",
                 167: "LEAF_USC_NX", 168: "LEAF_PROT_DERIVE", 171: "LEAF_OFFSET",
                 172: "LEAF_PAGE_INDEX", 173: "LEAF_MIXED_VALID", 177: "LEAF_COALESCE",
                 178: "LEAF_PROT_DERIVE_SUBPAGE", 179: "LEAF_ATTRIBUTES_DIFFER",
                 183: "LEAF_PFN_ALIGNMENT"}
SINGLE_PAGE_VERDICT = {0: "invalid", 1: "repeated_4pfn_cycle", 2: "one_group", 3: "3"}
# AgxwSinglePageVerdict bits (the persisted summary).
SUMMARY_VERDICT = {1: "repeated_4pfn_cycle", 2: "one_group", 4: "invalid_apply",
                   8: "dropped_not_one_repeated_page"}
# BINDING mode (enum agxw_g17_binding_mode).
BINDING_MODE = {1: "scrub_enforced", 2: "unsafe_no_scrub"}
# FENCE_REFUSED status (enum agxw_g17_fence_refusal) and what detail's high word is.
FENCE_REFUSAL = {1: ("STALE", "last_completed"), 2: ("REPEATED", "newest_accepted"),
                 3: ("HELD", "behind_g17_fence"), 4: ("SUBSUMED", "last_completed")}
# Job core results (agxw_agx3_job.h) and boot core results (agxw_agx3_boot.h).
JOB = {0: "OK", -1: "ERR_ARGUMENT", -2: "ERR_STATE", -3: "ERR_BUNDLE", -4: "ERR_ALLOCATION",
       -5: "ERR_MAPPING", -6: "ERR_TRANSLATE", -7: "ERR_ENCODE", -8: "ERR_BUSY",
       -9: "ERR_TIMEOUT", -10: "ERR_FIRMWARE", -11: "ERR_ORACLE", -12: "ERR_OUTPUT_HASH",
       -13: "ERR_UNSUPPORTED"}
BOOT = {0: "OK", -1: "ERR_ARGUMENT", -2: "ERR_STATE", -6: "ERR_UAT", -11: "ERR_CRASHED",
        -14: "ERR_REPORT", -15: "ERR_BUSY"}
STAGES = ["NONE", "ADMIT", "BUNDLE", "USER_VM", "USER_PAGES", "TRANSLATE", "CONTEXT", "USC",
          "PARAMETER_BUFFER", "TARGET", "COMPUTE_STORAGE", "VALIDATE", "JOB_GRAPH", "QUEUES",
          "ATTACH", "INSTALL", "INSTALL_POLL", "PUBLISH", "DRAW_POLL", "READBACK", "ORACLE",
          "DONE", "COMPUTE_INSTALL", "COMPUTE_INSTALL_POLL", "COMPUTE_DISPATCH", "COMPUTE_POLL",
          "COMPUTE_DONE"]
# A9 (agxw_g17_ddi_stall_status / _detail): SERVICE / STALL, and the first
# service pass after a job's JOB_SUBMIT (SERVICE / OK with a nonzero status;
# a retirement's SERVICE / OK status is 0).
SERVICE_RESULT = {0: "IDLE", 1: "PENDING", 2: "RETIRED", 15: "UNSERVICED"}
PHASES = {0: "NONE", 1: "TA", 2: "DRAW", 3: "COMPUTE"}  # 3: the 2-bit field saturates
# 0.19.18.0 refusal evidence (core/agxw_agx3_refusal.h, agxw_agx3_translate.h).
TRANSLATE = {0: "OK", 1: "HEADER_TRUNCATED", 2: "PAYLOAD_TRUNCATED", 3: "PAYLOAD_TAIL",
             4: "COMMAND_TYPE", 5: "ATTACHMENT_PAYLOAD_SIZE", 6: "ATTACHMENT_COUNT",
             7: "ATTACHMENT_FIELDS", 8: "ATTACHMENT_BARRIER", 9: "HARDWARE_COMMAND_COUNT",
             10: "BARRIER_FUTURE", 11: "QUEUE_USC_ALIGNMENT", 12: "QUEUE_USC_RANGE",
             13: "ADDRESS_RANGE", 14: "ADDRESS_ALIGNMENT", 15: "FLAGS_UNKNOWN_BITS",
             16: "FLAGS_UNSUPPORTED", 17: "DIMENSIONS", 18: "LAYERS", 19: "UTILE_DIMENSIONS",
             20: "SAMPLES", 21: "TILEBUFFER_SIZE", 22: "SAMPLER_COUNT", 23: "SAMPLER_PAIR",
             24: "HELPER_PROGRAM", 25: "ADD3_PROOF_ATTACHMENTS", 26: "PROGRAM_OFFSET",
             27: "ZLS_FIELDS", 0x100: "RENDER_BUILD", 0x200: "REFERENCE_REFUSED",
             0x800: "PRIOR_REFUSED",
             # 0.19.20.0: the compute port's admission and the KMD's own compute checks
             0x1000: "COMPUTE_PROFILE_REFUSED", 0x2000: "COMPUTE_STREAM_REFUSED",
             0x4000: "COMPUTE_WORDS_SHAPE", 0x4200: "COMPUTE_WORDS_UNREADABLE",
             0x6001: "COMPUTE_FRAMING_SIZE", 0x7000: "COMPUTE_NO_RENDER"}
COMPUTE_ERRNO = {1: "EINVAL", 2: "EBUSY", 3: "ENOTSUPP", 4: "EFAULT"}
TRANSLATE_STEP = {0: "none", 1: "parse", 2: "prior", 3: "admit", 4: "depth", 5: "command",
                  6: "accepted",
                  # 0.19.20.0: a compute's (job_check 6)
                  8: "compute_parse", 9: "compute_prior", 10: "compute_admit",
                  11: "compute_translate", 12: "compute_words", 13: "compute_session",
                  14: "compute_framing", 15: "compute_no_render"}
JOB_CHECK = {0: None, 5: "usc", 6: "compute"}
# A compute record's retained[] / command[] (agxw_agx3_job.h AGXW_G17_JOB_CHECK_COMPUTE).
COMPUTE_RETAINED = ("render_generation", "compute_generation", "outer_head", "queue12_owner",
                    "reserved")
COMPUTE_COMMAND = ("stream_base", "stream_end", "flags_sampler_count",
                   "refused_word_offset_or_header", "refused_word")
MISMATCH = {0: None, 1: "width", 2: "height", 3: "layers", 4: "utile_config", 5: "tib_blocks"}
ACCESS = {0: "read", 1: "write", 2: "read_write", 3: "3"}
REFUSAL_SITE = {1: "JOB_SUBMIT", 2: "JOB_OPEN"}
# drm_asahi_cmd_render payload offsets (asahi_drm.h, Mesa cd05d39; the
# translator's parser, core/agxw_agx3_translate.c).
RENDER_FIELDS = [
    (0x00, 4, "flags"), (0x04, 4, "isp_zls_pixels"), (0x08, 8, "vdm_ctrl_stream_base"),
    (0x10, 16, "vertex_helper"), (0x20, 16, "fragment_helper"), (0x30, 8, "isp_scissor_base"),
    (0x38, 8, "isp_dbias_base"), (0x40, 8, "isp_oclqry_base"), (0x48, 8, "depth.base"),
    (0x50, 8, "depth.comp_base"), (0x58, 4, "depth.stride"), (0x5c, 4, "depth.comp_stride"),
    (0x60, 8, "stencil.base"), (0x68, 8, "stencil.comp_base"), (0x70, 4, "stencil.stride"),
    (0x74, 4, "stencil.comp_stride"), (0x78, 8, "zls_ctrl"), (0x80, 8, "ppp_multisamplectl"),
    (0x88, 8, "sampler_heap"), (0x90, 4, "ppp_ctrl"), (0x94, 2, "width_px"),
    (0x96, 2, "height_px"), (0x98, 2, "layers"), (0x9a, 2, "sampler_count"),
    (0x9c, 2, "utile_width_px/utile_height_px"), (0x9e, 1, "samples"),
    (0x9f, 1, "sample_size_B"), (0xa0, 8, "isp_merge_upper"), (0xa8, 8, "bg"), (0xb0, 8, "eot"),
    (0xb8, 8, "partial_bg"), (0xc0, 8, "partial_eot"), (0xc8, 4, "isp_bgobjdepth"),
    (0xcc, 4, "isp_bgobjvals"), (0xd0, 16, "ts_vtx"), (0xe0, 16, "ts_frag"),
    (0xf0, 16, "rsrc_spec_hi"), (0x100, 64, "ts_frag_end_copies"), (0x140, 8, "prior_vdm"),
    (0x148, 8, "prior_cdm"), (0x150, 112, "ray_query"), (0x1c0, 80, "g18_resources")]
REFUSAL_MAGIC = 0x46373147  # 'G17F'
REFUSAL_HEAD = "<8I32s2i6I3Q2I5Q5Q8I3Q2I"
REFUSAL_HEAD_FIELDS = (
    "magic", "version", "size", "site", "command_bytes", "captured_bytes", "flags",
    "persist_attempts", "sha256", "job_status", "translate_status", "step", "job_check",
    "field", "covers_calls", "range_refused", "range_access", "value", "range_address",
    "range_size", "mismatch", "mismatch_mask") + tuple(f"retained{i}" for i in range(5)) + \
    tuple(f"command{i}" for i in range(5)) + (
    "generation", "fence", "vm_slot", "ttbat_context", "context_id", "ordinal",
    "first_generation", "handoff", "process_ordinal", "owner_pid", "interrupt_time", "compared",
    "reserved")
REFUSAL_BYTES = 4096
REFUSAL_SIZE = struct.calcsize(REFUSAL_HEAD) + REFUSAL_BYTES
COMPARED = ("width", "height", "layers", "utile_config", "tib_blocks")
# struct agxw_g17_job_generation (core/agxw_agx3_job.h), AGXW_G17_JOB_GENERATIONS slots.
GENERATION_RECORD = "<Ii6IQQ4IQQ"
GENERATION_FIELDS = ("generation", "status", "polls", "oracle_passed", "output_matches", "perf_updates",
                     "perf_state", "perf_events_21d", "draw_counter", "done_counter", "gpc_control",
                     "gpc_map", "split_polls", "tib_blocks", "split_ta_end", "fragment_counter")
GENERATION_SLOTS = 64


def is_stall(ddi, reason, status):
    return ddi == 13 and (reason == 34 or (reason == 0 and status != 0))


def stall_fields(reason, status, where, detail):
    s = status & 0xFFFFFFFF
    stage = (detail >> 11) & 0x1F
    return {
        "kind": "STALL" if reason == 34 else "FIRST_PASS",
        "fence_lo16": where >> 16,
        "elapsed_ms": s >> 16,
        "last_service": SERVICE_RESULT.get((s >> 12) & 0xF, str((s >> 12) & 0xF)),
        "passes": s & 0xFFF,
        "outer": [(detail >> (56 - 8 * i)) & 0xFF for i in range(3)],
        "inner": [(detail >> (36 - 4 * i)) & 0xF for i in range(6)],
        "stage": STAGES[stage] if stage < len(STAGES) else str(stage),
        "phase": PHASES.get((detail >> 9) & 3, str((detail >> 9) & 3)),
        "faulted": (detail >> 8) & 1,
        "ta_stamp": (detail >> 7) & 1,
        "fragment_stamp": (detail >> 6) & 1,
        "ta_end": (detail >> 5) & 1,
        "completed": (detail >> 3) & 3,
        "linked": (detail >> 2) & 1,
        "signalled": detail & 3,
    }


def stall_text(fields):
    f = fields
    return (("first_pass " if f["kind"] == "FIRST_PASS" else "") +
            f"fence_lo16={f['fence_lo16']} elapsed_ms={f['elapsed_ms']} "
            f"last_service={f['last_service']} passes={f['passes']} stage={f['stage']} "
            f"phase={f['phase']} outer={','.join(map(str, f['outer']))} "
            f"inner={','.join(map(str, f['inner'][:3]))}/{','.join(map(str, f['inner'][3:]))} "
            f"ta_stamp={f['ta_stamp']} fragment_stamp={f['fragment_stamp']} "
            f"ta_end={f['ta_end']} completed={f['completed']} linked={f['linked']} "
            f"signalled_q10_q11={f['signalled'] & 1}{f['signalled'] >> 1} faulted={f['faulted']}")


def detail_name(value):
    return UPDATE_DETAIL.get(value, str(value))


def single_page_fields(status, where, detail):
    use64k = (where >> 29) & 1
    start, count = where & 0x1FFF, (where >> 13) & 0x3FFF
    leaf = ((detail >> 36) & 0x1FFFF) << 25
    offset = (detail >> 53) << 12
    return {"start_index": start, "count": count,
            "verdict": SINGLE_PAGE_VERDICT[(where >> 27) & 3], "use64k": use64k,
            "repeat_flag": (where >> 30) & 1, "initial_update": (where >> 31) & 1,
            "allocation_size": status & 0xFFFFFFFF, "first_pfn": detail & 0xFFFFFFFFF,
            "first_pa": (detail & 0xFFFFFFFFF) << 12, "leaf_base": leaf,
            "va": leaf + start * (0x10000 if use64k else 0x1000),
            "allocation_offset": offset, "offset_saturated": offset == 0x7FF000}


def dropped_fields(status, where, detail):
    return {"operation": where & 0xFF, "level": (where >> 8) & 3, "flags": (where >> 10) & 0xF,
            "detail": (where >> 14) & 0xFF, "detail_name": detail_name((where >> 14) & 0xFF),
            "process_drops": where >> 22, "internal_status": f"0x{status & 0xFFFFFFFF:08x}",
            "va": detail & 0x3FFFFFFFFFF, "count": (detail >> 42) & 0x3FFF,
            "driver_protection": (detail >> 56) & 0xF, "has_allocation": (detail >> 60) & 1,
            "hardware_skipped": (detail >> 61) & 1, "single_page": (detail >> 62) & 1}


def binds_dropped_fields(status, detail):
    return {"dropped_updates": status, "first_va": detail & 0x3FFFFFFFFFF,
            "first_detail": (detail >> 42) & 0xFF,
            "first_detail_name": detail_name((detail >> 42) & 0xFF),
            "first_operation": (detail >> 50) & 0x3F, "first_flags": (detail >> 56) & 0xF,
            "first_level": (detail >> 60) & 3}


def render_field_name(offset):
    if offset is None or offset < 0:
        return None
    for start, size, name in RENDER_FIELDS:
        if start <= offset < start + size:
            return name if offset == start else f"{name}+0x{offset - start:x}"
    return "g18_tail" if offset >= 0x210 else f"0x{offset:x}"


def translate_name(status):
    if 0x4100 <= status <= 0x41FF:
        return f"COMPUTE_WORDS_BAD(word {status & 0xFF})"
    if 0x5000 <= status <= 0x50FF:
        return "COMPUTE_SESSION|" + COMPUTE_ERRNO.get(status & 0xFF, str(status & 0xFF))
    if 0x5100 <= status <= 0x51FF:
        return "COMPUTE_INSTALL|" + COMPUTE_ERRNO.get(status & 0xFF, str(status & 0xFF))
    if status & 0x400:
        return "DEPTH_REFUSED|" + TRANSLATE.get(status & ~0x400, str(status & ~0x400))
    return TRANSLATE.get(status, str(status))


def refusal_line_fields(status, where, detail):
    """AGXW_G17_REASON_REFUSAL (agxw_agx3_boot.h)."""
    mismatch = (where >> 4) & 7
    field = (where >> 16) & 0xFFF
    out = {"translate_status": status, "translate": translate_name(status),
           "step": TRANSLATE_STEP.get(where & 0xF, str(where & 0xF)),
           "mismatch": MISMATCH.get(mismatch, str(mismatch)),
           "mismatch_mask": [MISMATCH[i + 1] for i in range(5) if (where >> (7 + i)) & 1],
           "usc_check": (where >> 12) & 1, "range": (where >> 13) & 1,
           "persisted": (where >> 14) & 1, "truncated": (where >> 15) & 1,
           "field": None if field == 0xFFF else field,
           "field_saturated": field == 0xFFE,
           "field_name": None if field == 0xFFF else render_field_name(field),
           "boot_count": where >> 28}
    if mismatch:
        out["retained"] = detail & 0xFFFFFFFF
        out["command"] = detail >> 32
    elif out["range"]:
        out["range_address"] = detail & 0xFFFFFFFFFFFF
        out["range_size"] = (detail >> 48) & 0x3FFF
        out["range_access"] = ACCESS[detail >> 62]
    else:
        out["value"] = detail
    return out


def refusal_line_text(f):
    s = f"step={f['step']} translate={f['translate']}"
    if f["mismatch"]:
        s += (f" mismatch={f['mismatch']} retained={f['retained']} command={f['command']}"
              f" mask={','.join(f['mismatch_mask'])}")
    if f["usc_check"]:
        # where[12] is "a job check refused"; the steps 8..15 are a compute's (job_check 6).
        s += " compute" if f["step"].startswith("compute_") else " usc_check"
    if f["field"] is not None:
        s += f" field=0x{f['field']:x}({f['field_name']}{'+' if f['field_saturated'] else ''})"
    if f["range"]:
        s += (f" range=0x{f['range_address']:x}+0x{f['range_size']:x}"
              f"({f['range_access']})")
    elif not f["mismatch"]:
        s += f" value=0x{f['value']:x}"
    return s + (f" persisted={f['persisted']} truncated={f['truncated']} "
                f"boot_count={f['boot_count']}{'+' if f['boot_count'] == 15 else ''}")


def decode_refusal_record(blob):
    """struct agxw_g17_refusal_record (core/agxw_agx3_refusal.h)."""
    import hashlib
    if len(blob) != REFUSAL_SIZE:
        raise ValueError(f"AgxwRefusalRecord: {len(blob)} bytes, expected {REFUSAL_SIZE}")
    r = dict(zip(REFUSAL_HEAD_FIELDS, struct.unpack_from(REFUSAL_HEAD, blob)))
    if r["magic"] != REFUSAL_MAGIC or r["version"] != 2 or r["size"] != REFUSAL_SIZE or \
            r["captured_bytes"] > REFUSAL_BYTES:
        raise ValueError(f"AgxwRefusalRecord: magic=0x{r['magic']:08x} "
                         f"version={r['version']} size={r['size']}")
    data = blob[struct.calcsize(REFUSAL_HEAD):][:r["captured_bytes"]]
    truncated = bool(r["flags"] & 1)
    payload = bool(r["flags"] & 2)
    out = {k: r[k] for k in ("site", "command_bytes", "captured_bytes", "persist_attempts",
                             "job_status", "translate_status", "step", "job_check",
                             "covers_calls", "range_refused", "mismatch", "mismatch_mask",
                             "generation", "fence", "vm_slot", "ttbat_context", "context_id",
                             "ordinal", "first_generation", "handoff", "process_ordinal", "owner_pid",
                             "interrupt_time", "compared")}
    out.update({
        "site_name": REFUSAL_SITE.get(r["site"], str(r["site"])),
        "payload_persisted": payload, "truncated": truncated, "sha256": r["sha256"].hex(),
        "sha256_verified": None if truncated or not payload else
        hashlib.sha256(data).digest() == r["sha256"],
        "job_status_name": JOB.get(r["job_status"], str(r["job_status"])),
        "translate": translate_name(r["translate_status"]),
        "step_name": TRANSLATE_STEP.get(r["step"], str(r["step"])),
        "field": None if r["field"] == 0xFFFFFFFF else r["field"],
        "field_name": None if r["field"] == 0xFFFFFFFF else render_field_name(r["field"]),
        "value": r["value"], "range_address": r["range_address"],
        "range_size": r["range_size"], "range_access": ACCESS.get(r["range_access"] & 3),
        "mismatch_name": MISMATCH.get(r["mismatch"], str(r["mismatch"])),
        "job_check_name": JOB_CHECK.get(r["job_check"], str(r["job_check"])),
        "retained": {n: r[f"retained{i}"] for i, n in enumerate(
            COMPUTE_RETAINED if r["job_check"] == 6 else COMPARED)},
        "command": {n: r[f"command{i}"] for i, n in enumerate(
            COMPUTE_COMMAND if r["job_check"] == 6 else COMPARED)},
        "bytes_hex": data.hex()})
    if len(data) >= 8:
        cmd_type, size, vdm, cdm = struct.unpack_from("<4H", data)
        out["header"] = {"cmd_type": cmd_type, "size": size, "vdm_barrier": vdm,
                         "cdm_barrier": cdm}
    return out


def decode_generations(blob):
    """AgxwJobGenerations: generation_count records from slot 0. Before the
    first wrap slot i holds generation i + 1; after it slot (g - 1) % 64 holds
    generation g, so the window is ordered by generation, never by slot. A
    record with status 0 and no done counter was in flight when it was
    persisted (the platform counter is never 0 at a retirement)."""
    size = struct.calcsize(GENERATION_RECORD)
    if len(blob) == 0 or len(blob) % size or len(blob) // size > GENERATION_SLOTS:
        raise ValueError(f"AgxwJobGenerations: {len(blob)} bytes, not 1..{GENERATION_SLOTS} "
                         f"records of {size}")
    records = []
    for slot in range(len(blob) // size):
        r = dict(zip(GENERATION_FIELDS, struct.unpack_from(GENERATION_RECORD, blob, slot * size)))
        r["slot"] = slot
        r["status_name"] = JOB.get(r["status"], str(r["status"]))
        r["slot_ok"] = r["generation"] != 0 and (r["generation"] - 1) % GENERATION_SLOTS == slot
        r["unfinished"] = r["status"] == 0 and r["done_counter"] == 0
        records.append(r)
    ordered = sorted(records, key=lambda r: r["generation"])
    gens = [r["generation"] for r in ordered]
    return {"slots": len(records), "oldest": gens[0], "newest": gens[-1],
            "wrapped": gens[-1] > GENERATION_SLOTS,
            "consistent": all(r["slot_ok"] for r in records) and
            gens == list(range(gens[0], gens[0] + len(gens))),
            "unfinished": [r["generation"] for r in ordered if r["unfinished"]],
            "failed": [{"generation": r["generation"], "status": r["status_name"]}
                       for r in ordered if r["status"] != 0],
            "records": ordered}


def tib_cross_check(result):
    """F119: each TIB line whose generation is still in the window against that
    generation's record."""
    g = result.get("generations")
    if not g or "records" not in g:
        return
    by_generation = {r["generation"]: r for r in g["records"]}
    lines = []
    for e in result["entries"]:
        if e["reason"] == "TIB":
            r = by_generation.get(e["tib"]["generation"])
            lines.append({"seq": e["seq"], "generation": e["tib"]["generation"], "tib": e["tib"]["tib"],
                          "record_tib": r["tib_blocks"] if r else None,
                          "match": None if r is None else r["tib_blocks"] == e["tib"]["tib"]})
    g["tib_lines"] = lines


def registry_binary(text, name):
    """One REG_BINARY value from a .reg export, `reg query` output or registry.txt."""
    m = re.search(rf'"?{name}"?\s*=\s*hex:([0-9a-fA-F,\\\s]+)', text)
    if m:
        return bytes.fromhex(re.sub(r"[^0-9a-fA-F]", "", m.group(1)))
    m = re.search(rf"{name}\s+REG_BINARY\s+([0-9a-fA-F]+)", text)
    if m:
        return bytes.fromhex(m.group(1))
    m = re.search(rf"^{name}=b:([0-9a-fA-F]*)$", text, re.M)
    if m:
        return bytes.fromhex(m.group(1))
    return None


def read_registry(text):
    """DWORDs (and the refusal record) from a .reg export, `reg query` output or a
    replay's registry.txt."""
    values = {}
    for m in re.finditer(r'"?(Agxw\w+)"?\s*=\s*dword:([0-9a-fA-F]{8})', text):
        values[m.group(1)] = int(m.group(2), 16)
    for m in re.finditer(r"(Agxw\w+)\s+REG_DWORD\s+0x([0-9a-fA-F]+)", text):
        values[m.group(1)] = int(m.group(2), 16)
    for m in re.finditer(r"^(Agxw\w+)=d:([0-9a-fA-F]{8})$", text, re.M):
        values[m.group(1)] = int.from_bytes(bytes.fromhex(m.group(2)), "little")
    for name in ("AgxwRefusalRecord", "AgxwJobGenerations"):
        blob = registry_binary(text, name)
        if blob is not None:
            values[name] = blob
    return values


def qword(values, low, high):
    if low not in values and high not in values:
        return None
    return values.get(low, 0) | (values.get(high, 0) << 32)


def registry_sections(values):
    """The 0.19.17.0 paging record set, grouped; absent fields stay absent."""
    out = {}
    if not values:
        return out
    record = {k[len("AgxwPaging"):]: v for k, v in values.items()
              if k.startswith(("AgxwPagingFailure", "AgxwPagingUpdate"))}
    if record:
        if "FailureDetail" in record:
            record["FailureDetailName"] = detail_name(record["FailureDetail"])
        for name in ("UpdateAllocationOffset", "UpdateAllocationSize", "UpdatePteAddress",
                     "UpdateFirstPteFlags", "UpdateFirstVa"):
            q = qword(values, f"AgxwPaging{name}Low", f"AgxwPaging{name}High")
            if q is not None:
                record[name] = q
        out["paging_record"] = record
    if "AgxwPagingDroppedUpdates" in values:
        out["dropped_updates"] = values["AgxwPagingDroppedUpdates"]
    if "AgxwSinglePageApplies" in values:
        bits = values.get("AgxwSinglePageVerdict", 0)
        out["single_page_summary"] = {
            "applies": values["AgxwSinglePageApplies"],
            "invalid_applies": values.get("AgxwSinglePageInvalidApplies", 0),
            "entries_4k": values.get("AgxwSinglePageEntries", 0),
            "low_va": qword(values, "AgxwSinglePageLowVaLow", "AgxwSinglePageLowVaHigh"),
            "high_va_end": qword(values, "AgxwSinglePageHighVaLow", "AgxwSinglePageHighVaHigh"),
            "first_start_index": values.get("AgxwSinglePageFirstStart"),
            "first_count": values.get("AgxwSinglePageFirstCount"),
            "first_pfn": qword(values, "AgxwSinglePageFirstPfnLow", "AgxwSinglePageFirstPfnHigh"),
            "verdict_bits": bits,
            "verdict": [n for b, n in SUMMARY_VERDICT.items() if bits & b],
            "repeated_4pfn_cycle": bool(bits & 1)}
    if "AgxwShadowLeases" in values or "AgxwShadowGroups" in values:
        out["shadow"] = {
            "leases": values.get("AgxwShadowLeases"), "live": values.get("AgxwShadowLive"),
            "groups": values.get("AgxwShadowGroups"),
            "first_va": qword(values, "AgxwShadowFirstVaLow", "AgxwShadowFirstVaHigh"),
            # 0.19.18.0: identities, never the handles (FAILURE-MODES-refusal-evidence K1).
            "first_allocation_generation": qword(values, "AgxwShadowFirstAllocationGenerationLow",
                                                 "AgxwShadowFirstAllocationGenerationHigh"),
            "first_process_ordinal": qword(values, "AgxwShadowFirstProcessOrdinalLow",
                                           "AgxwShadowFirstProcessOrdinalHigh")}
    if "AgxwRefusalCount" in values or "AgxwRefusalRecord" in values:
        count = values.get("AgxwRefusalCount")
        refusals = {"count": count}
        if "AgxwRefusalRecord" in values:
            try:
                refusals["record"] = decode_refusal_record(values["AgxwRefusalRecord"])
                # P5: the count is reset to 0 at every G17 render start.
                refusals["stale"] = count == 0
            except ValueError as error:
                refusals["record_error"] = str(error)
        out["refusals"] = refusals
    if "AgxwJobGenerations" in values:
        try:
            out["generations"] = decode_generations(values["AgxwJobGenerations"])
        except ValueError as error:
            out["generations"] = {"error": str(error)}
    if any(k.startswith("AgxwGroups") for k in values):
        out["groups"] = {"direct_writeback": values.get("AgxwGroupsDirectWb", 0),
                         "direct_write_combined": values.get("AgxwGroupsDirectWc", 0),
                         "shadow_writeback": values.get("AgxwGroupsShadowWb", 0),
                         "shadow_write_combined": values.get("AgxwGroupsShadowWc", 0),
                         "unknown_class": values.get("AgxwGroupsUnknownClass", 0)}
    return out


def read_input(arg):
    raw = open(arg, "rb").read() if arg and arg != "-" else sys.stdin.buffer.read()
    return raw


def journal_bytes(raw):
    if len(raw) == SIZE and raw[:4] == struct.pack("<I", MAGIC):
        return raw
    text = raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else \
        raw.decode("latin-1")
    match = re.search(r'"?AgxwDdiJournal"?\s*=\s*hex:([0-9a-fA-F,\\\s]+)', text)
    if match:
        hexdigits = re.sub(r"[^0-9a-fA-F]", "", match.group(1))
    else:
        match = re.search(r"REG_BINARY\s+([0-9a-fA-F]+)", text)
        hexdigits = match.group(1) if match else re.sub(r"\s", "", text)
    try:
        return bytes.fromhex(hexdigits)
    except ValueError:
        return b""


def input_text(raw):
    if len(raw) == SIZE and raw[:4] == struct.pack("<I", MAGIC):
        return ""
    return raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else \
        raw.decode("latin-1")


def status_name(ddi, reason, status):
    if reason == 38:
        return f"alloc_size=0x{status & 0xFFFFFFFF:x}"
    if reason == 40:
        return f"dropped={status}"
    if is_stall(ddi, reason, status):  # A9: the last service result for the head
        return SERVICE_RESULT.get((status >> 12) & 0xF, str((status >> 12) & 0xF))
    if reason == 33:
        return FENCE_REFUSAL.get(status, (str(status),))[0]
    if reason == 32:  # an NTSTATUS (the prewarm's), 0x00000103 = still pending
        return f"0x{status & 0xFFFFFFFF:08x}"
    if reason == 41:
        return translate_name(status)
    if reason == 43 or (ddi in (11, 12, 13) and reason != 0 and reason != 44):
        return JOB.get(status, str(status))
    if ddi in (3, 4, 9) and -32 < status < 0:
        return "boot " + BOOT.get(status, str(status))
    if ddi == 10 and reason == 7:
        return f"dma_copy {status}"
    return f"0x{status & 0xFFFFFFFF:08x}"


def detail_text(ddi, reason, detail, status=0, where=0):
    va42 = detail & 0x3FFFFFFFFFF
    if reason == 41:  # 0.19.18.0: the command check's evidence
        return refusal_line_text(refusal_line_fields(status, where, detail))
    if reason == 42:  # 0.19.20.0: a compute before the VM has a render job
        return f"fence={detail & 0xFFFFFFFF}"
    if reason == 43:  # 0.19.20.0: a compute the job refused
        return f"render_generation={detail >> 32} fence={detail & 0xFFFFFFFF}"
    if reason == 44:  # 0.19.20.0 (F107): a render generation's tib_blocks changed
        previous = (detail >> 16) & 0xFFFF
        return (f"generation={detail >> 32} tib={previous if previous != 0xFFFF else 'none'}"
                f"->{detail & 0xFFFF}")
    if reason == 38:  # a SINGLE_PAGE fill applied (one RO PTE everywhere, or invalid)
        f = single_page_fields(status, where, detail)
        return (f"va=0x{f['va']:x} start={f['start_index']} count={f['count']} "
                f"verdict={f['verdict']} first_pfn=0x{f['first_pfn']:x} "
                f"alloc_offset=0x{f['allocation_offset']:x}"
                f"{'+' if f['offset_saturated'] else ''} use64k={f['use64k']} "
                f"repeat={f['repeat_flag']} initial={f['initial_update']}")
    if reason == 39:  # never-fail paging: an update dropped, process marked
        f = dropped_fields(status, where, detail)
        return (f"op={f['operation']} level={f['level']} flags=0x{f['flags']:x} "
                f"detail={f['detail']}({f['detail_name']}) va=0x{f['va']:x} count={f['count']} "
                f"driver_protection=0x{f['driver_protection']:x} "
                f"has_allocation={f['has_allocation']} hw_skipped={f['hardware_skipped']} "
                f"single_page={f['single_page']} process_drops={f['process_drops']}")
    if reason == 40:  # a submit refused for dropped binds; names the first drop
        f = binds_dropped_fields(status, detail)
        return (f"dropped_updates={f['dropped_updates']} first_va=0x{f['first_va']:x} "
                f"first_detail={f['first_detail']}({f['first_detail_name']}) "
                f"first_op={f['first_operation']} first_flags=0x{f['first_flags']:x} "
                f"first_level={f['first_level']}")
    if is_stall(ddi, reason, status):  # A9: how far the oldest unreported fence got
        return stall_text(stall_fields(reason, status, where, detail))
    if reason == 33:  # A8: nothing was sent to dxgkrnl
        label = FENCE_REFUSAL.get(status, (None, "reference"))[1]
        return f"fence={detail & 0xFFFFFFFF} {label}={detail >> 32}"
    if reason == 32 and ddi == 11:  # A7: this open's pool use
        return (f"pool_hits={detail >> 56} live_allocations={(detail >> 48) & 0xFF} "
                f"live_us={detail & 0xFFFFFFFFFFFF}")
    if reason == 32:  # A7: one prewarm pass ended
        pages = (detail >> 32) & 0xFFFF
        return (f"prewarm_pass={detail >> 56} blocks={(detail >> 48) & 0xFF} "
                f"bytes=0x{pages << 14:x} elapsed_us={detail & 0xFFFFFFFF}")
    if reason == 31:  # a 4 KiB leaf update not whole 16 KiB groups, invalidated (where = StartIndex)
        return (f"first_va=0x{va42:x} entries={(detail >> 42) & 0x7FF} "
                f"valid={(detail >> 53) & 0x7FF}")
    if reason == 26:  # F1b: VidMm leaf writes kept out of the driver range
        return (f"first_va=0x{va42:x} skipped={(detail >> 42) & 0x7FF} "
                f"valid_skipped={(detail >> 53) & 0x7FF}")
    if reason == 27:  # F1c/F1d
        return f"objects_reasserted={detail >> 32} pages_checked={detail & 0xFFFFFFFF}"
    if reason == 17:  # F1d: driver mapping still wrong after one re-assert
        return f"first_bad_va=0x{va42:x} mismatched_pages={detail >> 42}"
    if reason == 28 or ddi == 17:  # F1a
        return f"reserved_base=0x{detail:x}"
    if reason == 30:  # F3
        return f"pending={detail >> 32} inflight_fence={detail & 0xFFFFFFFF}"
    if reason == 35 and ddi == 3:  # A11: a retained job taken over with its slot
        return f"retained_record={detail >> 32} generation={detail & 0xFFFFFFFF}"
    if reason == 35 and status == 0:  # A11: the rebind at the first submit
        return (f"driver_objects={detail >> 48} handoffs={(detail >> 32) & 0xFFFF} "
                f"elapsed_us={detail & 0xFFFFFFFF}")
    if reason == 35:  # A11: refused; job->handoff_detail (VA, or check)
        return f"handoff_detail=0x{detail:x}"
    if reason == 36 and status == 0:  # A12: the retained job's objects scrubbed
        pages = detail >> 32
        return f"pages={pages} bytes={pages * 0x4000} elapsed_us={detail & 0xFFFFFFFF}"
    if reason == 36:  # A12: refused; job->scrub_detail
        return f"scrub_detail=0x{detail:x}"
    if reason == 37:  # A12: the device holding the boot's job
        mode = (detail >> 40) & 0xFF
        return (f"ordinal={detail >> 48} mode={BINDING_MODE.get(mode, mode)} "
                f"generations_used={(detail >> 20) & 0xFFFFF} job_generation={detail & 0xFFFFF}")
    if ddi == 4 and reason == 21:
        return f"destroy_action=0x{detail >> 32:x} retained_slot={detail & 0xFFFFFFFF}"
    if ddi == 5 and (detail >> 56) in (1, 2):  # F4: context private detail
        return (f"usc_exec_base=0x{detail & 0xFFFFFFFFFFFFFF:x}" if detail >> 56 == 1
                else f"short_blob_bytes={detail & 0xFFFFFFFF}")
    if ddi == 1:  # 0.19.18.0: bit 63 = AgxwPersistRefusedPayload was set
        return (f"root_bits={detail & 0xFFFF} idle_service_ms={(detail >> 16) & 0xFFFF} "
                f"split_us={(detail >> 32) & 0x7FFFFFFF}"
                f"{' refused_payload=on' if detail >> 63 else ''}")
    if ddi == 2:
        return f"segments={detail & 0xFF} aperture_bytes=0x{detail >> 8:x}"
    if ddi in (4, 9) and detail:
        return (f"ttb=0x{detail:x} root=0x{detail & 0xFFFFFFFFFFFC:x} "
                f"ctx={detail >> 48} valid={detail & 1}")
    if ddi == 11 and reason == 0:
        return (f"driver_objects={detail >> 48} allocations={(detail >> 32) & 0xFFFF} "
                f"elapsed_us={detail & 0xFFFFFFFF}")
    if ddi == 11:
        stage = detail >> 56
        return (f"failed_stage={STAGES[stage] if stage < len(STAGES) else stage} "
                f"job_detail=0x{(detail >> 32) & 0xFFFFFF:x} elapsed_us={detail & 0xFFFFFFFF}")
    if ddi in (12, 13) and reason == 13:
        stage = detail >> 32
        tag = "IDLE" if stage == 0x49444C45 else (STAGES[stage] if stage < len(STAGES)
                                                  else stage)
        return f"failed_stage={tag} fence/polls={detail & 0xFFFFFFFF}"
    if ddi in (12, 13):
        return f"generation={detail >> 32} fence={detail & 0xFFFFFFFF}"
    if ddi == 14:
        return f"dpc_queued={detail >> 32} fence={detail & 0xFFFFFFFF}"
    if ddi in (15, 16):
        return f"outstanding={detail & 0xFFFFFFFF} lost={detail >> 32}"
    if ddi == 7:
        return f"alloc_flags=0x{detail & 0xFFFFFFFF:x} bytes=0x{detail >> 32:x}"
    return f"0x{detail:x}"


def decode(blob):
    if len(blob) < struct.calcsize(HEADER):
        raise ValueError(f"{len(blob)} bytes: too short for a journal")
    header = dict(zip(HEADER_FIELDS, struct.unpack_from(HEADER, blob)))
    if header["magic"] != MAGIC or header["version"] != VERSION or header["size"] != SIZE or \
            header["capacity"] != CAPACITY or len(blob) != SIZE:
        raise ValueError(f"not a v{VERSION} AgxwDdiJournal: magic=0x{header['magic']:08x} "
                         f"version={header['version']} size={header['size']} "
                         f"bytes={len(blob)}")
    entries = []
    total = header["total"]
    for seq in range(max(0, total - CAPACITY), total):
        off = struct.calcsize(HEADER) + (seq % CAPACITY) * struct.calcsize(ENTRY)
        e_seq, ddi, reason, status, where, detail = struct.unpack_from(ENTRY, blob, off)
        if e_seq != seq:
            raise ValueError(f"ring slot {seq % CAPACITY} holds seq {e_seq}, expected {seq}")
        entry = {
            "seq": seq, "ddi": DDI.get(ddi, str(ddi)), "reason": REASON.get(reason, str(reason)),
            "status": status, "status_text": status_name(ddi, reason, status),
            "vm": where & 0xFF, "ctx": (where >> 8) & 0xFF, "context": where >> 16,
            "detail": detail, "detail_text": detail_text(ddi, reason, detail, status, where)}
        if is_stall(ddi, reason, status):
            entry["stall"] = stall_fields(reason, status, where, detail)
        if reason == 38:
            entry["single_page"] = single_page_fields(status, where, detail)
        elif reason == 39:
            entry["dropped"] = dropped_fields(status, where, detail)
        elif reason == 40:
            entry["binds_dropped"] = binds_dropped_fields(status, detail)
        elif reason == 41:
            entry["refusal"] = refusal_line_fields(status, where, detail)
        elif reason == 44:
            previous = (detail >> 16) & 0xFFFF
            entry["tib"] = {"generation": detail >> 32,
                            "previous": None if previous == 0xFFFF else previous,
                            "tib": detail & 0xFFFF}
        elif reason in (42, 43):
            entry["compute"] = {"fence": detail & 0xFFFFFFFF, "render_generation": detail >> 32,
                                "result": JOB.get(status, str(status)) if reason == 43 else None}
        entries.append(entry)
    for key in ("sync_first", "sync_last"):
        header[key + "_text"] = "none" if header[key] == STATUS_NONE else \
            f"0x{header[key] & 0xFFFFFFFF:08x}"
    return {"header": header, "entries": entries}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("input", nargs="?", default="-")
    parser.add_argument("--json", action="store_true", help="machine-readable output")
    parser.add_argument("--registry", help="the driver key's DWORDs (.reg, reg query, "
                                           "or the paging replay's registry.txt)")
    args = parser.parse_args()
    try:
        raw = read_input(args.input)
        result = decode(journal_bytes(raw))
        values = read_registry(input_text(raw))
        if args.registry:
            with open(args.registry, "rb") as f:
                values.update(read_registry(input_text(f.read())))
    except (OSError, ValueError) as error:
        print(f"decode-ddi-journal: {error}", file=sys.stderr)
        return 2
    result.update(registry_sections(values))
    tib_cross_check(result)
    if args.json:
        print(json.dumps(result, indent=2))
        return 0
    h = result["header"]
    print(f"journal: {h['total']} entries recorded ({len(result['entries'])} kept), "
          f"persisted {h['persisted']}x before this copy, lost={h['lost']}")
    print(f"scheduler callbacks (S5): SynchronizeExecution first={h['sync_first_text']} "
          f"last={h['sync_last_text']} ok={h['sync_ok']} fail={h['sync_fail']}; "
          f"QueueDpc true={h['dpc_true']} false={h['dpc_false']}")
    print(f"fences: notified={h['notified']} faults={h['faults']} inflight={h['inflight']}; "
          f"shadows live={h['shadow_live']} leased={h['shadow_leases']}; "
          f"flush_tlb={h['flush_tlb']} root_bits={h['root_bits']}")
    for e in result["entries"]:
        where = "" if e["reason"] in ("SINGLE_PAGE", "PAGING_DROPPED", "REFUSAL") else \
            f"vm={e['vm']} ctx={e['ctx']} context={e['context']} "
        print(f"{e['seq']:6d} {e['ddi']:<17} {e['reason']:<20} {e['status_text']:<18} "
              f"{where}{e['detail_text']}")
    rec = result.get("paging_record")
    if rec:
        print(f"paging record: status=0x{rec.get('FailureStatus', 0) & 0xFFFFFFFF:08x} "
              f"op={rec.get('FailureOperation')} detail={rec.get('FailureDetail')}"
              f"({rec.get('FailureDetailName')}) count={rec.get('FailureCount')} "
              f"level={rec.get('UpdateLevel')} start={rec.get('UpdateStartIndex')} "
              f"entries={rec.get('UpdateEntryCount')} flags=0x{rec.get('UpdateFlags', 0):x} "
              f"va=0x{rec.get('UpdateFirstVa', 0):x} "
              f"driver_protection=0x{rec.get('UpdateDriverProtection', 0):x} "
              f"alloc_offset=0x{rec.get('UpdateAllocationOffset', 0):x} "
              f"alloc_size=0x{rec.get('UpdateAllocationSize', 0):x} "
              f"pte_address=0x{rec.get('UpdatePteAddress', 0):x} "
              f"first_pte_flags=0x{rec.get('UpdateFirstPteFlags', 0):x}")
    if "dropped_updates" in result:
        print(f"dropped updates: {result['dropped_updates']}")
    sp = result.get("single_page_summary")
    if sp:
        print(f"single-page summary: applies={sp['applies']} invalid={sp['invalid_applies']} "
              f"entries_4k={sp['entries_4k']} va=[0x{sp['low_va'] or 0:x}, "
              f"0x{sp['high_va_end'] or 0:x}) first start={sp['first_start_index']} "
              f"count={sp['first_count']} first_pfn=0x{sp['first_pfn'] or 0:x} "
              f"verdict={','.join(sp['verdict']) or 'none'}")
    sh = result.get("shadow")
    if sh:
        print(f"shadows: leases={sh['leases']} live={sh['live']} groups={sh['groups']} "
              f"first_va=0x{sh['first_va'] or 0:x} "
              f"first_allocation_generation={sh['first_allocation_generation'] or 0} "
              f"first_process_ordinal={sh['first_process_ordinal'] or 0}")
    rf = result.get("refusals")
    if rf:
        print(f"G17 command-check refusals this boot: {rf['count']}")
        if "record_error" in rf:
            print(f"refusal record: unreadable: {rf['record_error']}")
        r = rf.get("record")
        if r:
            if rf.get("stale"):
                print("refusal record: STALE (count 0: written by an earlier boot)")
            mismatch = ""
            if r["mismatch"]:
                m = r["mismatch_name"]
                mismatch = (f" mismatch={m} retained={r['retained'][m]} "
                            f"command={r['command'][m]}")
            field = (f" field=0x{r['field']:x}({r['field_name']}) value=0x{r['value']:x}"
                     if r["field"] is not None else "")
            rng = (f" range=0x{r['range_address']:x}+0x{r['range_size']:x}({r['range_access']})"
                   if r["range_refused"] else "")
            print(f"refusal record: site={r['site_name']} {r['job_status_name']} "
                  f"translate={r['translate']} step={r['step_name']}"
                  f"{(' ' + r['job_check_name']) if r['job_check'] else ''}{field}{rng}{mismatch} "
                  f"covers_calls={r['covers_calls']}")
            print(f"  retained={r['retained']} command="
                  f"{r['command'] if r['compared'] or r['job_check'] == 6 else '-'}")
            print(f"  generation={r['generation']} fence={r['fence']} vm={r['vm_slot']} "
                  f"ttbat={r['ttbat_context']} context={r['context_id']} ordinal={r['ordinal']} "
                  f"handoff={r['handoff']} process_ordinal={r['process_ordinal']} pid={r['owner_pid']} "
                  f"interrupt_time={r['interrupt_time']} persist_attempts={r['persist_attempts']}")
            print(f"  command: {r['command_bytes']} bytes received, {r['captured_bytes']} kept"
                  f"{' (TRUNCATED)' if r['truncated'] else ''}"
                  f"{'' if r['payload_persisted'] else ' (payload not persisted: AgxwPersistRefusedPayload was not set)'}"
                  f", sha256={r['sha256']} verified={r['sha256_verified']}")
            if "header" in r:
                h = r["header"]
                print(f"  header: cmd_type={h['cmd_type']} size={h['size']} "
                      f"vdm_barrier=0x{h['vdm_barrier']:x} cdm_barrier=0x{h['cdm_barrier']:x}")
            data = bytes.fromhex(r["bytes_hex"])
            for off in range(0, len(data), 32):
                print(f"  {off:04x}: {data[off:off + 32].hex()}")
    gw = result.get("generations")
    if gw and "error" in gw:
        print(f"generation records: unreadable: {gw['error']}")
    elif gw:
        print(f"generation records: {gw['slots']} slots, generations {gw['oldest']}..{gw['newest']}"
              f"{' (wrapped)' if gw['wrapped'] else ''}, consistent={gw['consistent']}, "
              f"unfinished={gw['unfinished'] or 'none'}, failed={gw['failed'] or 'none'}")
        for r in gw["records"]:
            print(f"  generation {r['generation']:8d} slot {r['slot']:2d} {r['status_name']:<14} "
                  f"polls={r['polls']} tib={r['tib_blocks']} draw={r['draw_counter']} done={r['done_counter']}"
                  f"{'' if r['slot_ok'] else ' SLOT MISMATCH'}{' (unfinished)' if r['unfinished'] else ''}")
        bad = [x for x in gw.get("tib_lines", []) if x["match"] is False]
        if gw.get("tib_lines"):
            print(f"  TIB lines in the window: {sum(1 for x in gw['tib_lines'] if x['match'])} match, "
                  f"{len(bad)} differ{': ' + str(bad) if bad else ''}")
    g = result.get("groups")
    if g:
        print(f"16 KiB groups encoded: direct wb={g['direct_writeback']} "
              f"wc={g['direct_write_combined']}; shadow wb={g['shadow_writeback']} "
              f"wc={g['shadow_write_combined']}; no class={g['unknown_class']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
