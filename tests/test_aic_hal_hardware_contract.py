#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source and artifact guards for hardware-only AIC HAL fixes."""

import os
import struct
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "drivers/AicHal/HalExtAppleInterruptController.c"
TARGET_SOURCE = REPO / "drivers/AppleAic/aic_target.c"
NATIVE_SOURCE = REPO / "drivers/AppleAic/aic_native.c"
BUILDER = REPO / "tools/internal/driver/build-aic2-halext-macos.sh"
HARDWARE_DLL = Path(
    os.environ.get(
        "NTASI_AIC_HAL_ARTIFACT",
        REPO / "build/qemu-aic2/package/HalExtAppleInterruptController.dll",
    )
)


class FastIpiPublicationModel:
    """Host model of the HAL's class bitmap plus edge-wake contract."""

    def __init__(self):
        self.pending = 0
        self.rings = 0
        self.active = None

    def publish(self, ipi_class: int, prepare_ok: bool = True):
        if not prepare_ok:
            return False
        self.pending |= 1 << ipi_class
        self.rings += 1
        return True

    def accept(self):
        if not self.pending:
            return None
        bit = self.pending & -self.pending
        self.pending &= ~bit
        self.active = bit.bit_length() - 1
        return self.active

    def eoi(self):
        self.active = None
        if self.pending:
            self.rings += 1

    def spend_transport_on_forwarded_line(self, rearm: bool):
        """Consume one wake without consuming the published IPI class."""
        if rearm and self.pending:
            self.rings += 1


class FastIpiArbitrationModel:
    """Model the IPI/device-lock inversion observed in the 0x1DB capture."""

    def __init__(self):
        self.ipi_pending = True
        self.forward_pending = True
        self.device_lock_held_by_rendezvous_cpu = True
        self.joined_rendezvous = False
        self.blocked_on_device_lock = False

    def accept_transport(self, ipi_first: bool):
        if ipi_first and self.ipi_pending:
            self.ipi_pending = False
            self.joined_rendezvous = True
            return "ipi"
        if self.forward_pending:
            self.forward_pending = False
            self.blocked_on_device_lock = (
                self.device_lock_held_by_rendezvous_cpu
            )
            return "forward"
        if self.ipi_pending:
            self.ipi_pending = False
            self.joined_rendezvous = True
            return "ipi"
        return None


class FastIpiAcceptCommitModel:
    """Model Fast-IPI wake ownership separately from Windows active tokens."""

    def __init__(self):
        self.generation = 0
        self.deliverable = False
        self.retry_armed = False
        self.hv_inflight = None
        self.hal_transport = None
        self.hal_active = []
        self.physical_commits = 0

    def publish(self):
        self.deliverable = True

    def arm_retry(self):
        if self.hv_inflight is not None:
            self.retry_armed = True

    def begin_event(self):
        if self.hv_inflight is not None and self.retry_armed:
            self.retry_armed = False
            return self.hv_inflight
        if self.hv_inflight is not None or not self.deliverable:
            return None
        self.deliverable = False
        self.generation = (self.generation + 1) & 0x7F
        self.hv_inflight = self.generation
        return self.hv_inflight

    def _commit_transport(self, raw):
        if self.hv_inflight != raw or self.hal_transport != raw:
            return False
        self.hv_inflight = None
        self.hal_transport = None
        self.retry_armed = False
        self.physical_commits += 1
        return True

    def accept(self, raw, commit_on_accept):
        if self.hal_transport is None:
            self.hal_transport = raw
        elif self.hal_transport != raw:
            return "fatal"
        if raw in self.hal_active:
            if commit_on_accept and not self._commit_transport(raw):
                return "fatal"
            return "spurious"
        self.hal_active.append(raw)
        if commit_on_accept and not self._commit_transport(raw):
            self.hal_active.remove(raw)
            return "fatal"
        return "line"

    def eoi(self, raw, commit_on_eoi=False):
        if raw not in self.hal_active:
            return False
        if commit_on_eoi and not self._commit_transport(raw):
            return False
        self.hal_active.remove(raw)
        return True


class ActiveTokenSetModel:
    """Model exact-token EOI when Windows completes events out of order."""

    def __init__(self):
        self.active = []
        self.out_of_order = 0
        self.mismatches = 0

    def accept(self, kind, raw):
        self.active.append((kind, raw))

    def eoi(self, raw):
        match = next(
            (
                index
                for index in range(len(self.active) - 1, -1, -1)
                if self.active[index][1] == raw
            ),
            None,
        )
        if match is None:
            self.mismatches += 1
            return None
        if match != len(self.active) - 1:
            self.out_of_order += 1
        return self.active.pop(match)


class Aic2AdmissionModel:
    """Model global AIC2 masking versus per-CPU Windows IRQL."""

    def __init__(self, priorities, allowed, line_priority):
        self.priorities = list(priorities)
        self.allowed = allowed
        self.line_priority = line_priority
        self.enabled = True
        self.active = False
        self.priority_masked = False
        self.masked = False
        self.writes = 0

    def service_mask(self):
        return sum(
            1 << cpu
            for cpu, priority in enumerate(self.priorities)
            if self.allowed & (1 << cpu)
            and self.line_priority > priority
        )

    def program(self, force, hardware_masked=False):
        blocked = self.enabled and self.service_mask() == 0
        changed = blocked != self.priority_masked
        self.priority_masked = blocked
        should_signal = self.enabled and not self.active and not blocked
        if self.active and not force:
            return
        if hardware_masked and not should_signal:
            return
        if force or changed:
            self.masked = not should_signal
            self.writes += 1

    def set_priority(self, cpu, priority):
        old = self.priorities[cpu]
        self.priorities[cpu] = priority
        crossed = ((self.line_priority > old) !=
                   (self.line_priority > priority))
        if crossed and self.allowed & (1 << cpu):
            self.program(force=False)

    def accept(self, cpu):
        self.masked = True  # EVENT acknowledgement auto-masks the source.
        self.active = True
        service = self.service_mask()
        if service & (1 << cpu):
            return ("local", cpu)
        remote = service & ~(1 << cpu)
        if remote:
            target = (remote & -remote).bit_length() - 1
            return ("forward", target)
        self.active = False
        self.program(force=True, hardware_masked=True)
        return ("defer", None)

    def eoi(self):
        self.active = False
        self.program(force=True, hardware_masked=True)


def has_active_ipi_token(stack, raw):
    return any(kind == "ipi" and token == raw for kind, token in stack)


def function_body(source: str, name: str, next_name: str) -> str:
    try:
        start = source.index(f"\n{name}(")
        end = source.index(f"\n{next_name}(", start)
    except ValueError:
        raise AssertionError(f"cannot isolate {name}")
    return source[start:end]


class AicHalHardwareContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.target_source = TARGET_SOURCE.read_text(encoding="utf-8")
        cls.native_source = NATIVE_SOURCE.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")
        cls.local_unit = function_body(
            cls.source,
            "AppleAicInitializeLocalUnit",
            "AppleAicDelayedGicInitializeLocalUnit",
        )
        io_start = cls.source.index(
            "\nstatic NTSTATUS AppleAicInitializeIoUnit("
        )
        io_end = cls.source.index(
            "\nstatic INTERRUPT_RESULT\nAppleAicAcceptAndGetSource(",
            io_start,
        )
        cls.io_unit = cls.source[io_start:io_end]
        cls.prepare_ipi = function_body(
            cls.source, "NtasiPrepareFastIpi", "NtasiIssuePreparedFastIpi"
        )
        cls.issue_ipi = function_body(
            cls.source, "NtasiIssuePreparedFastIpi", "NtasiQueueFastIpi"
        ).split("\nstatic NTSTATUS", 1)[0]
        rearm_start = cls.source.index("\nNtasiRearmPendingWork(")
        rearm_end = cls.source.index(
            "\nstatic VOID NtasiResetForwardingState", rearm_start
        )
        cls.rearm_pending = cls.source[rearm_start:rearm_end]
        priority_drop_start = cls.source.index("\nNtasiOnRunningPriorityDrop(")
        priority_drop_end = cls.source.index("\n}\n", priority_drop_start)
        cls.running_priority_drop = cls.source[priority_drop_start:priority_drop_end]
        cls.queue_ipi = function_body(
            cls.source, "NtasiQueueFastIpi", "NtasiPopPendingIpiClassAbovePriority"
        )
        cls.queue_local = function_body(
            cls.source, "NtasiQueueLocalRequest", "NtasiPopPendingLocalRequest"
        )
        cls.forward_owned = function_body(
            cls.source,
            "NtasiTryForwardOwnedHardwareLine",
            "static ULONG NtasiCurrentProcessor",
        )
        cls.capture_carrier = function_body(
            cls.source,
            "NtasiCaptureCarrierLineState",
            "NtasiRefreshCachedCarrierAliasStates",
        )
        cls.refresh_carrier_aliases = function_body(
            cls.source,
            "NtasiRefreshCachedCarrierAliasStates",
            "AppleAicCarrierSetLineState",
        )
        cls.replay_carrier = function_body(
            cls.source,
            "NtasiReplayCarrierLineStates",
            "static NTSTATUS AppleAicInitializeIoUnit",
        )
        cls.set_line = function_body(
            cls.source,
            "AppleAicSetLineState",
            "static VOID AppleAicSetPriority",
        )
        priority_start = cls.source.index(
            "\nstatic VOID AppleAicSetPriority(",
            cls.source.index("\nAppleAicSetLineState("),
        )
        priority_end = cls.source.index(
            "\nstatic NTSTATUS\nNtasiPrepareFastIpi", priority_start
        )
        cls.set_priority = cls.source[priority_start:priority_end]
        accept_start = cls.source.index("\nAppleAicAcceptAndGetSource(")
        eoi_start = cls.source.index(
            "\nstatic VOID AppleAicEndOfInterrupt(", accept_start
        )
        set_line_start = cls.source.index("\nAppleAicSetLineState(", eoi_start)
        cls.accept = cls.source[accept_start:eoi_start]
        cls.eoi = cls.source[eoi_start:set_line_start]
        cls.request_interrupt = function_body(
            cls.source,
            "AppleAicRequestInterrupt",
            "AppleAicStartProcessor",
        )
        finish_handoff_start = cls.source.index(
            "\nstatic NTSTATUS NtasiFinishDeferredGicHandoff("
        )
        finish_handoff_end = cls.source.index(
            "\nstatic VOID\nNtasiRestoreAllCodeHooks(",
            finish_handoff_start,
        )
        cls.finish_handoff = cls.source[
            finish_handoff_start:finish_handoff_end
        ]

    def test_local_unit_id_is_compact_mpidr_not_logical_index(self):
        self.assertIn("Mpidr = _ReadStatusReg", self.local_unit)
        self.assertIn(
            "*LocalUnitId = ntasi_aic_compact_mpidr(Mpidr)",
            self.local_unit,
        )
        self.assertIn("mpidr & UINT64_C(0x00ffffff)", self.target_source)
        self.assertIn("(mpidr >> 8) & UINT64_C(0xff000000)", self.target_source)
        self.assertNotIn("*LocalUnitId = ProcessorNumber", self.local_unit)

    def test_hypervisor_vector_hook_preserves_the_pinned_identity_gate(self):
        self.assertIn("NtasiVectorAnchorMatches", self.source)
        self.assertIn(
            "(First & UINT32_C(0xff000000)) != UINT32_C(0xd4000000)",
            self.source,
        )
        self.assertIn(
            "sizeof(gVectorSignature) - sizeof(ULONG)", self.source
        )
        self.assertIn(
            "NtasiVectorAnchorMatches((volatile UCHAR *)(ULONG_PTR)Vbar)",
            self.source,
        )

    def test_controller_readiness_is_announced_at_local_and_io_units(self):
        ready = "NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY"
        self.assertIn("UINT64_C(0x102)", self.source)
        self.assertIn(ready, self.local_unit)
        self.assertIn("NtasiTimerReflectCall", self.local_unit)
        self.assertIn(ready, self.io_unit)
        self.assertIn("NtasiTimerReflectCall", self.io_unit)

    def test_local_unit_restores_global_enable_before_readiness(self):
        enable = self.local_unit.index("ntasi_aic_native_enable_value")
        ready = self.local_unit.index(
            "NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY"
        )
        self.assertIn("Context->Layout.has_global_config", self.local_unit)
        self.assertIn("WRITE_REGISTER_ULONG", self.local_unit)
        self.assertLess(enable, ready)

    def test_hardware_build_is_the_default(self):
        self.assertIn(
            "enable_aic_diagnostics=${NTASI_AIC_DIAGNOSTICS:-0}",
            self.builder,
        )
        self.assertIn(
            "-DNTASI_AIC_DIAGNOSTICS=$enable_aic_diagnostics",
            self.builder,
        )
        self.assertIn(
            "enable_qemu_mmio_tracing=${NTASI_ENABLE_QEMU_MMIO_TRACING:-0}",
            self.builder,
        )
        self.assertIn(
            "enable_qemu_ipi_doorbell=${NTASI_ENABLE_QEMU_IPI_DOORBELL:-$enable_qemu_mmio_tracing}",
            self.builder,
        )
        self.assertIn(
            "-DNTASI_ENABLE_QEMU_IPI_DOORBELL=$enable_qemu_ipi_doorbell",
            self.builder,
        )
        self.assertIn(
            "enable_flat_interrupt_targeting=${NTASI_AIC_FLAT_INTERRUPT_TARGETING:-1}",
            self.builder,
        )

    def test_real_fast_ipi_is_not_controlled_by_trace_output(self):
        self.assertIn("if (NTASI_ENABLE_QEMU_IPI_DOORBELL)", self.issue_ipi)
        self.assertNotIn("NTASI_ENABLE_QEMU_MMIO_TRACING", self.issue_ipi)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 0, 0)", self.issue_ipi)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 0, 1)", self.issue_ipi)

    def test_every_ipi_publication_uses_prepared_infallible_wake(self):
        prepare = self.queue_ipi.index("NtasiPrepareFastIpi")
        publish = self.queue_ipi.index("InterlockedOr")
        issue = self.queue_ipi.index("NtasiIssuePreparedFastIpi", publish)
        self.assertLess(prepare, publish)
        self.assertLess(publish, issue)
        self.assertNotIn("if ((Previous & Bit) != 0)", self.queue_ipi)
        self.assertNotIn("NtasiTryAcquireIpiPublishLock", self.source)
        self.assertNotIn("STATUS_DEVICE_BUSY", self.queue_ipi)
        self.assertNotIn("InterlockedAnd", self.queue_ipi)
        self.assertNotIn("NTSTATUS", self.issue_ipi)
        self.assertNotIn("return STATUS_", self.issue_ipi)

        local_prepare = self.queue_local.index("NtasiPrepareFastIpi")
        local_publish = self.queue_local.index("InterlockedOr")
        local_issue = self.queue_local.index(
            "NtasiIssuePreparedFastIpi", local_publish
        )
        self.assertLess(local_prepare, local_publish)
        self.assertLess(local_publish, local_issue)
        self.assertNotIn("InterlockedAnd", self.queue_local)

    def test_failed_prepare_cannot_publish_or_erase_concurrent_work(self):
        model = FastIpiPublicationModel()
        self.assertTrue(model.publish(3))
        self.assertFalse(model.publish(3, prepare_ok=False))
        self.assertEqual(model.pending, 1 << 3)
        self.assertEqual(model.rings, 1)

    def test_duplicate_pending_class_keeps_a_new_wake_edge(self):
        model = FastIpiPublicationModel()
        model.publish(2)
        model.publish(2)
        self.assertEqual(model.pending, 1 << 2)
        self.assertEqual(model.rings, 2)

    def test_same_class_published_during_active_transaction_survives_eoi(self):
        model = FastIpiPublicationModel()
        model.publish(1)
        self.assertEqual(model.accept(), 1)
        model.publish(1)
        self.assertEqual(model.pending, 1 << 1)
        rings_before_eoi = model.rings
        model.eoi()
        self.assertEqual(model.pending, 1 << 1)
        self.assertEqual(model.rings, rings_before_eoi + 1)

    def test_aliased_carrier_lines_use_full_mask_admission_on_aic2(self):
        self.assertIn("NtasiRecordLineTarget", self.capture_carrier)
        self.assertIn(
            "NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE)",
            self.capture_carrier,
        )
        self.assertIn("NtasiLineServiceMask", self.source)

    def test_aic2_does_not_invent_a_cpu0_target(self):
        self.assertIn("NTASI_AIC_NO_TARGET_CPU", self.source)
        self.assertIn(
            "if (Enabled && Context->Layout.has_explicit_target)",
            self.capture_carrier,
        )
        self.assertNotIn("TargetCpu = 0;", self.capture_carrier)
        self.assertIn("TargetCpu = NTASI_AIC_NO_TARGET_CPU;", self.set_line)
        self.assertNotIn(
            "else if (Enabled && !Context->Layout.has_explicit_target)",
            self.set_line,
        )

        explicit = self.replay_carrier.index(
            "if (Context->Layout.has_explicit_target)"
        )
        admission = self.replay_carrier.index(
            "NtasiProgramLineAdmission", explicit
        )
        self.assertGreater(admission, explicit)

    def test_aic2_global_admission_forwards_to_a_serviceable_cpu(self):
        model = Aic2AdmissionModel(
            priorities=[13, 0], allowed=0b11, line_priority=11
        )
        self.assertEqual(model.accept(0), ("forward", 1))
        self.assertTrue(model.active)
        self.assertTrue(model.masked)

    def test_priority_drop_releases_a_deferred_source(self):
        model = Aic2AdmissionModel(
            priorities=[13, 13], allowed=0b11, line_priority=11
        )
        self.assertEqual(model.accept(0), ("defer", None))
        self.assertTrue(model.priority_masked)
        self.assertTrue(model.masked)
        self.assertEqual(model.writes, 0)
        model.set_priority(1, 0)
        self.assertFalse(model.priority_masked)
        self.assertFalse(model.masked)
        self.assertEqual(model.writes, 1)

    def test_irql_transition_cannot_unmask_an_active_source(self):
        model = Aic2AdmissionModel(
            priorities=[13, 0], allowed=0b11, line_priority=11
        )
        self.assertEqual(model.accept(0), ("forward", 1))
        writes_at_accept = model.writes
        model.set_priority(1, 13)
        model.set_priority(1, 0)
        self.assertTrue(model.masked)
        self.assertEqual(model.writes, writes_at_accept)
        model.eoi()
        self.assertFalse(model.masked)

    def test_set_priority_scans_only_connected_lines_without_mmio_reads(self):
        self.assertIn("gNtasiConnectedLineCount", self.set_priority)
        self.assertIn("gNtasiConnectedLines[Index]", self.set_priority)
        self.assertNotIn("Context->Layout.nr_irq", self.set_priority)
        self.assertNotIn("NtasiReconcileMaskWindow", self.source)
        self.assertNotIn("READ_REGISTER_ULONG", self.set_priority)

    def test_accept_commit_keeps_windows_token_active(self):
        model = FastIpiAcceptCommitModel()
        model.publish()
        first = model.begin_event()
        self.assertEqual(model.accept(first, commit_on_accept=True), "line")
        self.assertIsNone(model.hv_inflight)
        self.assertEqual(model.hal_active, [first])
        self.assertTrue(model.eoi(first))
        self.assertEqual(model.hal_active, [])

    def test_retry_finds_an_ipi_below_a_nested_hardware_token(self):
        raw_ipi = 0x01020004
        stack = [("ipi", raw_ipi), ("hardware", 0x00010728)]
        self.assertTrue(has_active_ipi_token(stack, raw_ipi))
        self.assertFalse(has_active_ipi_token(stack, raw_ipi + 1))

    def test_eoi_serialization_blocks_a_new_ipi_past_watchdog_budget(self):
        regressed = FastIpiAcceptCommitModel()
        regressed.publish()
        first = regressed.begin_event()
        self.assertEqual(
            regressed.accept(first, commit_on_accept=False), "line"
        )
        regressed.publish()
        self.assertIsNone(regressed.begin_event())
        regressed.arm_retry()
        self.assertEqual(
            regressed.accept(regressed.begin_event(), commit_on_accept=False),
            "spurious",
        )
        self.assertIsNone(regressed.begin_event())
        self.assertEqual(regressed.physical_commits, 0)

    def test_accept_commit_allows_priority_nested_generations(self):
        fixed = FastIpiAcceptCommitModel()
        fixed.publish()
        first = fixed.begin_event()
        self.assertEqual(fixed.accept(first, commit_on_accept=True), "line")
        fixed.publish()
        second = fixed.begin_event()
        self.assertNotEqual(second, first)
        self.assertEqual(fixed.accept(second, commit_on_accept=True), "line")
        self.assertEqual(fixed.hal_active, [first, second])
        self.assertEqual(fixed.physical_commits, 2)
        self.assertTrue(fixed.eoi(first))
        self.assertEqual(fixed.hal_active, [second])
        self.assertTrue(fixed.eoi(second))

    def test_retry_repairs_an_old_uncommitted_transport(self):
        model = FastIpiAcceptCommitModel()
        model.publish()
        first = model.begin_event()
        self.assertEqual(model.accept(first, commit_on_accept=False), "line")
        model.publish()
        model.arm_retry()
        self.assertEqual(
            model.accept(model.begin_event(), commit_on_accept=True),
            "spurious",
        )
        second = model.begin_event()
        self.assertNotEqual(second, first)
        self.assertEqual(model.accept(second, commit_on_accept=True), "line")
        self.assertEqual(model.hal_active, [first, second])

    def test_nested_interrupts_use_a_bounded_exact_token_set(self):
        header = (
            REPO
            / "drivers/AicHal/HalExtAppleInterruptController.h"
        ).read_text(encoding="utf-8")
        self.assertIn("NTASI_AIC_MAX_ACTIVE_DEPTH 16u", header)
        self.assertIn(
            "Active[NTASI_AIC_MAX_CPUS][NTASI_AIC_MAX_ACTIVE_DEPTH]",
            header,
        )
        self.assertIn("ActiveDepth[NTASI_AIC_MAX_CPUS]", header)
        self.assertIn("Active = &Context->Active[Cpu][Depth]", self.accept)
        self.assertIn("Context->ActiveDepth[Cpu] = Depth + 1", self.accept)
        self.assertIn("NtasiFindActiveEvent", self.eoi)
        self.assertIn("NtasiRemoveActiveEvent", self.eoi)
        self.assertIn("MatchIndex != Depth - 1", self.eoi)
        self.assertNotIn(
            "Active = &Context->Active[Cpu][Depth - 1]", self.eoi
        )

    def test_outer_ipi_eoi_preserves_a_nested_hardware_owner(self):
        model = ActiveTokenSetModel()
        ipi = 0x61040001
        hardware = 0x00010728
        model.accept("ipi", ipi)
        model.accept("hardware", hardware)

        self.assertEqual(model.eoi(ipi), ("ipi", ipi))
        self.assertEqual(model.active, [("hardware", hardware)])
        self.assertEqual(model.out_of_order, 1)
        self.assertEqual(model.mismatches, 0)

        self.assertEqual(model.eoi(hardware), ("hardware", hardware))
        self.assertEqual(model.active, [])

    def test_unknown_eoi_token_preserves_every_active_owner(self):
        model = ActiveTokenSetModel()
        model.accept("ipi", 0x61040001)
        model.accept("hardware", 0x00010728)
        before = list(model.active)

        self.assertIsNone(model.eoi(0xDEADBEEF))
        self.assertEqual(model.active, before)
        self.assertEqual(model.mismatches, 1)

    def test_compatibility_timer_bridge_does_not_publish_aic_token(self):
        bridge_start = self.accept.index(
            "if (Result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT"
        )
        bridge_end = self.accept.index(
            "A timer/PMU event can already be pending", bridge_start
        )
        bridge = self.accept[bridge_start:bridge_end]
        self.assertIn(
            "*Active = (struct ntasi_aic_native_active_event){0};", bridge
        )
        self.assertNotIn("goto AcceptLine", bridge)
        self.assertIn("return InterruptBeginLine", bridge)

    def test_priority_blocked_timer_reposts_only_after_irql_drop(self):
        bridge_start = self.accept.index(
            "if (Result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT"
        )
        bridge_end = self.accept.index(
            "A timer/PMU event can already be pending", bridge_start
        )
        bridge = self.accept[bridge_start:bridge_end]
        blocked = bridge.index("!NtasiTimerBridgeIsDeliverable")
        clear = bridge.index(
            "*Active = (struct ntasi_aic_native_active_event){0};", blocked
        )
        publish = bridge.index(
            "InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 1)",
            clear,
        )
        retry = bridge.index("NtasiTryRepostTimerBridge", publish)
        spurious = bridge.index("return InterruptBeginSpurious", retry)
        self.assertLess(blocked, clear)
        self.assertLess(clear, publish)
        self.assertLess(publish, retry)
        self.assertLess(retry, spurious)

        self.assertIn(
            "Context->LinePriority[FlatIrq] = (UCHAR)Priority;",
            self.set_line,
        )
        self.assertIn("Cpu = NtasiCurrentProcessor(Context);", self.set_line)
        self.assertIn("if (Cpu < NTASI_AIC_MAX_CPUS)", self.set_line)
        self.assertIn("NewPriority < OldPriority", self.set_priority)
        self.assertIn(
            "gNtasiTimerBridgeDeferred[Cpu]", self.set_priority
        )
        self.assertIn(
            "NtasiTryRepostTimerBridge(Context, Cpu);", self.set_priority
        )

        helper_start = self.source.index("\nNtasiTryRepostTimerBridge(")
        helper_end = self.source.index(
            "\n/*\n * Fast-IPI transport ownership", helper_start
        )
        helper = self.source[helper_start:helper_end]
        self.assertIn("NtasiTimerBridgeIsDeliverable", helper)
        self.assertIn("NtasiTimerReflectCall", helper)
        self.assertIn("NTASI_TIMER_REFLECT_CALL_REPOST_V", helper)
        self.assertIn("NTASI_TIMER_REFLECT_REPOST_STALE", helper)

        smc_start = self.source.index("\nstatic ULONGLONG NtasiTimerReflectCall")
        smc_end = self.source.index(
            "\nstatic VOID\nNtasiTryRepostTimerBridge", smc_start
        )
        smc = self.source[smc_start:smc_end]
        self.assertIn('__asm__ __volatile__("smc #0"', smc)
        self.assertNotIn('register ULONGLONG X18', smc)

    def test_classless_redundant_ipi_transport_is_retired(self):
        carrier = self.accept.index("Result.ipi_carrier")
        carrier_class = self.accept.index("IpiClass = 0", carrier)
        no_class = self.accept.index(
            "Fast-IPI writes are deliberately redundant wake edges",
            carrier_class,
        )
        commit = self.accept.index("NtasiCommitFastIpiTransport", no_class)
        spurious = self.accept.index("return InterruptBeginSpurious", commit)
        self.assertLess(carrier, carrier_class)
        self.assertLess(carrier_class, no_class)
        self.assertLess(no_class, commit)
        self.assertLess(commit, spurious)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 1, 1)", self.source)
        self.assertIn("NTASI_AIC_IPI_PENDING", self.source)

    def test_forwarded_line_cannot_spend_the_last_ipi_wake(self):
        model = FastIpiPublicationModel()
        self.assertTrue(model.publish(0))
        rings_before_accept = model.rings
        model.spend_transport_on_forwarded_line(rearm=True)
        self.assertEqual(model.pending, 1)
        self.assertEqual(model.rings, rings_before_accept + 1)
        self.assertEqual(model.accept(), 0)

        forward_pop = self.accept.index("NtasiPopForwardedLine")
        forward_return = self.accept.index(
            "return InterruptBeginLine", forward_pop
        )
        forward_path = self.accept[forward_pop:forward_return]
        commit = forward_path.index("NtasiCommitFastIpiTransport")
        rearm = forward_path.index("NtasiRearmPendingWork")
        self.assertLess(commit, rearm)
        forwarded_token = forward_path.index("Context->ActiveDepth[Cpu] = Depth + 1")
        commit = forward_path.index("NtasiCommitFastIpiTransport", forwarded_token)
        rearm = forward_path.index("NtasiRearmPendingWork", forwarded_token)
        self.assertLess(commit, rearm)

        hardware_eoi = self.eoi[self.eoi.index("FlatIrq = Active->flat_irq;"):]
        retire = hardware_eoi.index("NtasiRemoveActiveEvent")
        recheck = hardware_eoi.index("NtasiOnRunningPriorityDrop")
        self.assertLess(retire, recheck)
        self.assertIn("NtasiRearmPendingWork(Context, Cpu)", self.running_priority_drop)

    def test_ipi_rendezvous_preempts_forwarded_device_work(self):
        regressed = FastIpiArbitrationModel()
        self.assertEqual(regressed.accept_transport(ipi_first=False),
                         "forward")
        self.assertTrue(regressed.blocked_on_device_lock)
        self.assertTrue(regressed.ipi_pending)
        self.assertFalse(regressed.joined_rendezvous)

        fixed = FastIpiArbitrationModel()
        self.assertEqual(fixed.accept_transport(ipi_first=True), "ipi")
        self.assertTrue(fixed.joined_rendezvous)
        self.assertFalse(fixed.blocked_on_device_lock)
        self.assertTrue(fixed.forward_pending)

        ipi_begin = self.accept.index(
            "if (Result.kind == NTASI_AIC_NATIVE_BEGIN_IPI)"
        )
        ipi_end = self.accept.index(
            "if (Result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT", ipi_begin
        )
        ipi_path = self.accept[ipi_begin:ipi_end]
        pop_ipi = ipi_path.index("NtasiPopPendingIpiClassAbovePriority")
        pop_forward = ipi_path.index("NtasiPopForwardedLine")
        self.assertLess(pop_ipi, pop_forward)

    def test_processor_local_events_never_claim_hardware_eoi_stack(self):
        begin_start = self.native_source.index("ntasi_aic_native_begin_event(")
        begin_end = self.native_source.index(
            "int ntasi_aic_native_complete_event(", begin_start
        )
        begin = self.native_source[begin_start:begin_end]
        local_end = begin.index("if (type == NTASI_AIC_EVENT_TYPE_IPI)")
        local = begin[:local_end]
        self.assertIn("result->kind = NTASI_AIC_NATIVE_BEGIN_LINE", local)
        self.assertNotIn("active->valid = true", local)
        self.assertNotIn("raw_event = raw_event", local)

    def test_controller_eoi_matches_stack_before_classifying_local_tokens(self):
        current_cpu = self.eoi.index("Cpu = NtasiCurrentProcessor")
        stack_match = self.eoi.index("NtasiFindActiveEvent", current_cpu)
        unmatched = self.eoi.index("if (Active == NULL)", stack_match)
        timer_check = self.eoi.index(
            "Token == NTASI_AIC_FIQ_GUEST_PHYS", unmatched
        )
        self.assertLess(current_cpu, stack_match)
        self.assertLess(stack_match, unmatched)
        self.assertLess(unmatched, timer_check)
        self.assertNotIn(
            "((Token >> 16) & UINT32_C(0xff)) == 0",
            self.eoi[:stack_match],
        )

    def test_native_handoff_reuses_windows_initialized_ipi_lines(self):
        self.assertIn(
            "*SelectedIpiLines = CachedIpiLines", self.finish_handoff
        )
        self.assertNotIn(
            "*SelectedIpiLines = AicIpiLines", self.finish_handoff
        )
        self.assertIn(
            "if (Type != InterruptLineProcessorLocal)", self.finish_handoff
        )
        self.assertIn("MovedLineCount != 1", self.finish_handoff)
        self.assertIn(
            "NTASI_NT_26200_CARRIER_IPI_MIN + IpiClass", self.accept
        )
        self.assertIn(
            "IpiClass = FlatIrq - NTASI_NT_26200_CARRIER_IPI_MIN",
            self.request_interrupt,
        )

    def test_late_pnp_alias_state_is_reconciled_from_carrier_cache(self):
        self.assertIn(
            "NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET", self.finish_handoff
        )
        self.assertIn("sizeof(INTERRUPT_LINE_STATE)", self.finish_handoff)
        self.assertIn("gNtasiCarrierStandardStates", self.finish_handoff)
        self.assertIn(
            "Context->Layout.aliases.entries[Index]",
            self.refresh_carrier_aliases,
        )
        self.assertIn(
            "NtasiCaptureCarrierLineState(Context, &Line, &State)",
            self.refresh_carrier_aliases,
        )
        refresh = self.set_priority.index(
            "NtasiRefreshCachedCarrierAliasStates(Context)"
        )
        early_return = self.set_priority.index(
            "if (OldPriority == NewPriority)"
        )
        self.assertLess(refresh, early_return)
        self.assertLess(
            self.accept.index("NtasiRefreshCachedCarrierAliasStates(Context)"),
            self.accept.index("READ_REGISTER_ULONG(Event)"),
        )

    def test_forward_queue_has_exact_generation_ownership(self):
        self.assertIn("NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK", self.source)
        push_start = self.source.index("\nNtasiPushForwardedLine(")
        push_end = self.source.index(
            "\nstatic BOOLEAN NtasiReclaimForwardedLine", push_start
        )
        push = self.source[push_start:push_end]
        self.assertIn("InterlockedCompareExchange64", push)
        self.assertIn("NTASI_AIC_FORWARD_SLOT_CLAIM", push)
        self.assertIn("continue;", push)
        self.assertNotIn("NtasiTryAcquireForwardProducerLock", self.source)
        self.assertNotIn("gNtasiForwardProducerLock", self.source)
        self.assertNotIn("Entry->RawEvent == RawEvent", push)
        claim = self.accept.index("NtasiClaimHardwareLine(Result.flat_irq)")
        initial_forward = self.accept.rindex(
            "NtasiTryForwardOwnedHardwareLine"
        )
        self.assertLess(claim, initial_forward)
        self.assertIn("NtasiReclaimForwardedLine(", self.forward_owned)
        self.assertIn(
            "ForwardCpu, ForwardSlot, RawEvent,", self.forward_owned
        )
        self.assertIn("ForwardGeneration", self.forward_owned)
        self.assertNotIn("ForwardDuplicate", self.forward_owned)

    def test_forward_target_revalidates_irql_before_dispatch(self):
        pop = self.accept.index("NtasiPopForwardedLine")
        adopt = self.accept.index(
            ".raw_event = ForwardedRaw", pop
        )
        path = self.accept[pop:adopt]
        self.assertIn("NtasiLineServiceMask(Context, ForwardedIrq)", path)
        self.assertIn("NtasiTryForwardOwnedHardwareLine", path)
        self.assertIn("NtasiReleaseHardwareLine(ForwardedIrq)", path)
        self.assertIn("NtasiProgramLineAdmission", path)

    def test_fast_ipi_commit_rejects_the_wrong_generation(self):
        model = FastIpiAcceptCommitModel()
        model.publish()
        raw = model.begin_event()
        model.hal_transport = raw
        self.assertFalse(model._commit_transport(raw + 1))
        self.assertEqual(model.hv_inflight, raw)
        self.assertEqual(model.hal_transport, raw)
        self.assertEqual(model.physical_commits, 0)

    def test_native_aic_transaction_diagnostics_are_silent_and_token_aware(self):
        self.assertIn("gNtasiAicEoiMismatchCount", self.source)
        self.assertIn("gNtasiAicEoiOutOfOrderCount", self.source)
        self.assertIn("gNtasiAicEoiLastMatchIndex", self.source)
        self.assertIn("gNtasiAicEoiLastExpectedRaw", self.source)
        self.assertIn("gNtasiAicIpiReplayCount", self.source)
        self.assertIn("NTASI_AIC_DIAG_INC(gNtasiAicEoiCount)", self.eoi)
        self.assertIn(
            "NTASI_AIC_DIAG_INC(gNtasiAicEoiMismatchCount)", self.eoi
        )
        self.assertNotIn("printf(", self.accept)
        self.assertNotIn("DbgPrint", self.accept)
        self.assertNotIn("__debugbreak", self.accept)

    def test_built_default_artifact_contains_fast_ipi_msrs(self):
        if not HARDWARE_DLL.exists():
            self.skipTest("default HAL artifact is absent")
        data = HARDWARE_DLL.read_bytes()
        words = struct.unpack(
            f"<{len(data) // 4}I", data[: len(data) // 4 * 4]
        )
        for opcode in (0xD51DF000, 0xD51DF020, 0xD51DF120):
            with self.subTest(opcode=hex(opcode)):
                self.assertGreater(
                    sum((word & ~0x1F) == opcode for word in words), 0
                )


if __name__ == "__main__":
    unittest.main()
