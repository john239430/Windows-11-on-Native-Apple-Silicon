#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Hardware-free invariants for the native-AIC routing boundary.

The models cover the HCR doorbell policy, the Windows-ready timer state
machine, and raw EVENT classification.  The production implementation remains
in m1n1; these tests make the safety invariants executable before a new image
is put on the internal-storage boot profile.
"""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
M1N1 = ROOT.parent / "m1n1"
HCR_IMO = 1 << 4
HCR_VI = 1 << 7
HCR_FMO = 1 << 3


class NativeAicHcrModel:
    """Reference policy for the retained synthetic bridge doorbell helper."""

    def __init__(self):
        self.hcr = 0
        self.phase = "mu"
        self.deferred = False
        self.pending = False
        self.carrier_active = False

    def enter_cpu(self):
        self.hcr |= HCR_FMO
        self.hcr &= ~(HCR_IMO | HCR_VI)
        if self.phase == "carrier":
            # Startup carrier is the one intentional exception to the
            # Windows-ready native policy.
            self.hcr |= HCR_IMO

    def sync(self):
        # hv_native_aic_doorbell_sync() is intentionally a Windows-ready
        # helper. The startup carrier has its own direct HCR.VI policy in
        # hv_update_fiq().
        if self.phase != "ready":
            return
        self.hcr |= HCR_FMO
        if self.deferred:
            self.hcr &= ~(HCR_IMO | HCR_VI)
        elif self.carrier_active:
            self.hcr &= ~(HCR_IMO | HCR_VI)
        elif self.pending:
            self.hcr |= HCR_IMO | HCR_VI
        else:
            self.hcr &= ~(HCR_IMO | HCR_VI)


class NativeAicTimerModel:
    """Reference state for one CPU-local physical timer source.

    Windows-ready delivery has two distinct edges: the first asserted timer
    condition creates one synthetic EVENT, and a guest timer write completes
    that reflected generation.  Reading EVENT only consumes the wakeup; it
    must not re-enable the physical source while the old deadline is still
    asserted.
    """

    def __init__(self, event_code):
        self.event_code = event_code
        self.fiq_count = 0
        self.reflection_pending = False
        self.event_unread = False
        self.fiq_enabled = True

    def observe(self, asserted):
        """Observe timer status and return whether a new EVENT was posted."""

        if asserted:
            self.fiq_enabled = False
            if self.reflection_pending:
                return False
            self.fiq_count += 1
            self.reflection_pending = True
            self.event_unread = True
            return True

        if self.reflection_pending:
            # A still-pending generation keeps the physical FIQ suppressed.
            self.fiq_enabled = False
            return False

        self.fiq_enabled = True
        self.event_unread = False
        return False

    def read_event(self):
        """Consume the synthetic wakeup without completing the timer edge."""

        if not self.event_unread:
            return None
        self.event_unread = False
        return self.event_code

    def guest_timer_write(self):
        """Model the trapped timer write/SMC completion edge."""

        self.reflection_pending = False
        self.event_unread = False
        self.fiq_enabled = True


class NativeAicFastIpiModel:
    """Reference ordering for the proven Fast-IPI latch and guest tag."""

    def __init__(self):
        self.latch_pending = False
        self.guest_tag = False
        self.deliverable = False

    def fiq(self, publish_tag_after_first_exchange=False):
        # The first exchange handles the normal guest-write-before-FIQ case.
        guest_taken = self.guest_tag
        self.guest_tag = False

        # The physical edge must be cleared before the short FIQ return path.
        self.latch_pending = False

        # A sender racing the physical acknowledge is consumed by the second
        # exchange; a later sender raises a fresh FIQ.
        if publish_tag_after_first_exchange:
            self.guest_tag = True
        guest_taken = self.guest_tag or guest_taken
        self.guest_tag = False
        self.deliverable |= guest_taken
        return guest_taken


class NativeAicIpiTransactionModel:
    """Reference model for m1n1's generation-tagged native transport."""

    DELIVERABLE = 1 << 0
    INFLIGHT = 1 << 1
    RETRY_ARMED = 1 << 2
    GENERATION_MASK = 0x7

    def __init__(self):
        self.state = 0
        self.generation = 0

    def publish(self):
        self.state |= self.DELIVERABLE

    def begin(self):
        if self.state & self.INFLIGHT and self.state & self.RETRY_ARMED:
            self.state &= ~self.RETRY_ARMED
            return self.generation
        if not (self.state & self.DELIVERABLE) or self.state & self.INFLIGHT:
            return None

        self.generation = (self.generation + 1) & self.GENERATION_MASK
        self.state &= ~(self.DELIVERABLE | self.RETRY_ARMED)
        self.state |= self.INFLIGHT
        return self.generation

    def arm_retry(self):
        if self.state & self.INFLIGHT:
            self.state |= self.RETRY_ARMED

    def commit(self):
        if not (self.state & self.INFLIGHT):
            return False
        self.state &= ~(self.INFLIGHT | self.RETRY_ARMED)
        return True


def classify_event(raw_event, reserved_start, reserved_end, pending_kind=None):
    """Classify one AIC EVENT read without inventing a new hardware type."""

    raw_irq = raw_event & 0xFFFF
    raw_type = (raw_event >> 16) & 0xFF
    is_reserved = (
        raw_type == 1 and reserved_start <= raw_irq < reserved_end
    )
    if raw_event and not is_reserved:
        return "real", raw_event
    if is_reserved:
        return "stale-reserved", 0
    if pending_kind is not None:
        return pending_kind, 1
    return "spurious", 0


class NativeAicContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.hv = (M1N1 / "src" / "hv_exc.c").read_text(encoding="utf-8")
        cls.aic = (M1N1 / "src" / "hv_aic.c").read_text(encoding="utf-8")
        cls.hv_core = (M1N1 / "src" / "hv.c").read_text(encoding="utf-8")
        cls.hv_header = (M1N1 / "src" / "hv.h").read_text(encoding="utf-8")
        cls.wdt = (M1N1 / "src" / "hv_wdt.c").read_text(encoding="utf-8")
        cls.target_codes = (
            ROOT / "drivers" / "AppleAic" / "J414S_AIC2_TARGET_CODES.md"
        ).read_text(encoding="utf-8")

    def test_doorbell_sync_deferred_real_irq_dominates_synthetic_pending(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        model.hcr = HCR_IMO | HCR_VI
        model.deferred = True
        model.pending = True
        model.sync()
        self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

        # Repeated FIQ/timer maintenance cannot bypass the guard. Once the
        # real EVENT read auto-masks the physical source, the same owner
        # immediately restores transport for the still-pending work.
        for _ in range(32):
            model.sync()
            self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)
        model.deferred = False
        model.sync()
        self.assertEqual(
            model.hcr & (HCR_IMO | HCR_VI), HCR_IMO | HCR_VI
        )

    def test_timer_rearm_preserves_an_unrelated_ipi_doorbell(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        timer_pending = True
        ipi_pending = True
        model.pending = timer_pending or ipi_pending
        model.sync()
        timer_pending = False
        model.pending = timer_pending or ipi_pending
        model.sync()
        self.assertEqual(
            model.hcr & (HCR_IMO | HCR_VI), HCR_IMO | HCR_VI
        )

    def test_doorbell_sync_deferred_guard_beats_carrier_state(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        model.hcr = HCR_IMO | HCR_VI
        model.deferred = True
        model.carrier_active = True
        model.pending = True
        model.sync()
        self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

    def test_active_carrier_never_requests_virtual_irq(self):
        model = NativeAicHcrModel()
        model.phase = "carrier"
        model.enter_cpu()
        model.carrier_active = True
        model.pending = True
        model.sync()
        self.assertEqual(model.hcr & HCR_VI, 0)
        self.assertEqual(model.hcr & HCR_IMO, HCR_IMO)

    def test_hcr_sync_is_idempotent_without_state_changes(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        model.pending = True
        model.sync()
        first = model.hcr
        model.sync()
        self.assertEqual(model.hcr, first)

    def test_startup_carrier_is_the_only_enter_cpu_imo_exception(self):
        model = NativeAicHcrModel()
        model.phase = "carrier"
        model.enter_cpu()
        self.assertEqual(model.hcr & HCR_IMO, HCR_IMO)
        model.phase = "ready"
        model.enter_cpu()
        self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

    def test_ready_pending_arms_both_bits_and_idle_clears_them(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        model.pending = True
        model.sync()
        self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), HCR_IMO | HCR_VI)
        model.pending = False
        model.sync()
        self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

    def test_active_carrier_suppresses_a_ready_doorbell(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        model.hcr = HCR_IMO | HCR_VI
        model.carrier_active = True
        model.pending = True
        model.sync()
        self.assertEqual(model.hcr & HCR_VI, 0)
        self.assertEqual(model.hcr & HCR_IMO, 0)

    def test_fast_ipi_short_fiq_path_clears_physical_latch(self):
        model = NativeAicFastIpiModel()
        model.latch_pending = True
        self.assertFalse(model.fiq())
        self.assertFalse(model.latch_pending)

        model.latch_pending = True
        self.assertTrue(model.fiq(publish_tag_after_first_exchange=True))
        self.assertFalse(model.latch_pending)
        self.assertTrue(model.deliverable)

    def test_fast_ipi_ack_precedes_the_second_tag_exchange(self):
        fiq_start = self.hv.index("void hv_exc_fiq(struct exc_info *ctx)")
        status_start = self.hv.index(
            "u64 ipi_status = mrs(SYS_IMP_APL_IPI_SR_EL1);", fiq_start
        )
        status_end = self.hv.index("    hv_maybe_switch_cpu(", status_start)
        status_path = self.hv[status_start:status_end]
        ack = status_path.index(
            "msr(SYS_IMP_APL_IPI_SR_EL1, IPI_SR_PENDING);"
        )
        second_tag_exchange = status_path.index(
            "hv_guest_ipi_take_tag();", ack
        )
        self.assertLess(ack, second_tag_exchange)
        self.assertIn("sysop(\"isb\");", status_path[ack:second_tag_exchange])

    def test_fast_ipi_retry_reuses_generation_but_new_publication_survives_eoi(self):
        model = NativeAicIpiTransactionModel()
        model.publish()
        first = model.begin()
        self.assertEqual(first, 1)

        model.arm_retry()
        self.assertEqual(model.begin(), first)

        model.publish()
        self.assertTrue(model.commit())
        self.assertTrue(model.state & model.DELIVERABLE)
        self.assertEqual(model.begin(), 2)

    def test_m1n1_fast_ipi_event_carries_generation_and_origin_bits(self):
        self.assertIn("HV_GUEST_IPI_GENERATION       GENMASK(9, 3)", self.hv)
        self.assertIn("HV_GUEST_IPI_EVENT_TOKEN      GENMASK(10, 3)", self.hv)
        begin_start = self.hv.index("static bool hv_guest_ipi_begin_delivery")
        begin_end = self.hv.index("static bool hv_guest_ipi_commit_delivery", begin_start)
        begin = self.hv[begin_start:begin_end]
        self.assertIn("FIELD_GET(HV_GUEST_IPI_EVENT_TOKEN, state)", begin)
        self.assertIn("Re-emit the same uncommitted generation", begin)
        self.assertIn("HV_GUEST_IPI_INFLIGHT_CARRIER", begin)
        self.assertIn(
            "FIELD_PREP(AIC_EVENT_DIE, ipi_event_token)",
            self.hv,
        )

    def test_timer_reflection_coalesces_until_guest_rearm(self):
        timer = NativeAicTimerModel(event_code=2)

        self.assertTrue(timer.observe(asserted=True))
        self.assertEqual(timer.fiq_count, 1)
        self.assertTrue(timer.event_unread)
        self.assertFalse(timer.fiq_enabled)

        # Repeated status observations do not create a second level event.
        self.assertFalse(timer.observe(asserted=True))
        self.assertEqual(timer.fiq_count, 1)

        # EVENT consumption clears only the HCR wake condition.  The physical
        # timer remains masked until Windows programs its next deadline.
        self.assertEqual(timer.read_event(), 2)
        self.assertFalse(timer.event_unread)
        self.assertTrue(timer.reflection_pending)
        self.assertFalse(timer.observe(asserted=False))
        self.assertFalse(timer.fiq_enabled)

        timer.guest_timer_write()
        self.assertFalse(timer.reflection_pending)
        self.assertTrue(timer.fiq_enabled)
        self.assertTrue(timer.observe(asserted=True))
        self.assertEqual(timer.fiq_count, 2)

    def test_physical_and_virtual_timer_generations_are_independent(self):
        physical = NativeAicTimerModel(event_code=2)
        virtual = NativeAicTimerModel(event_code=3)

        self.assertTrue(physical.observe(asserted=True))
        self.assertTrue(virtual.observe(asserted=True))
        self.assertEqual(physical.read_event(), 2)
        self.assertEqual(virtual.read_event(), 3)
        self.assertTrue(physical.reflection_pending)
        self.assertTrue(virtual.reflection_pending)

        physical.guest_timer_write()
        self.assertFalse(physical.reflection_pending)
        self.assertTrue(virtual.reflection_pending)

    def test_windows_ready_timer_bridge_uses_synthetic_events_not_aic2_targeting(self):
        ready_start = self.hv.index(
            "if (hv_native_aic_windows_active() && hv_native_aic_windows_ready())"
        )
        ready_end = self.hv.index(
            "    } else if (hv_native_aic_windows_active() && !hv_gic_cpuif_active())",
            ready_start,
        )
        ready = self.hv[ready_start:ready_end]
        self.assertNotIn("aic_set_sw(", ready)
        self.assertNotIn("aic_set_affinity(", ready)
        self.assertIn("PERCPU(timer_p_event_unread) = true;", ready)
        self.assertIn("PERCPU(timer_v_event_unread) = true;", ready)
        tail_start = self.hv.index("sysop(\"isb\");", ready_start)
        tail_end = self.hv.index(
            "#elif !defined(ENABLE_VGIC_MODULE)", tail_start
        )
        self.assertIn(
            "hv_native_aic_doorbell_sync();",
            self.hv[tail_start:tail_end],
        )
        self.assertIn("*event = 3;", self.hv)
        self.assertIn("*event = 2;", self.hv)

        init_start = self.hv.index("void hv_timer_reflect_init(void)")
        init_end = self.hv.index("void hv_timer_native_enable(void)", init_start)
        self.assertNotIn("aic_set_affinity(", self.hv[init_start:init_end])

        mu_start = self.hv.index("} else if (hv_native_aic_mu_timer_active())")
        mu_end = self.hv.index("\n    }\n#else", mu_start)
        mu = self.hv[mu_start:mu_end]
        self.assertIn("aic_set_sw(HV_TIMER_P_SWIRQ(smp_id()), true)", mu)
        self.assertIn("aic_set_sw(HV_TIMER_V_SWIRQ(smp_id()), true)", mu)

    def test_raw_fiq_safety_gate_keeps_fmo_and_the_event_bridge(self):
        native_start = self.hv_core.index(
            "#elif defined(ENABLE_NATIVE_AIC_PASSTHROUGH)"
        )
        native_end = self.hv_core.index("#else", native_start)
        native_hcr = self.hv_core[native_start:native_end]
        self.assertIn("HCR_FMO", native_hcr)
        self.assertNotIn("HCR_IMO", native_hcr)

        enter_start = self.aic.index("void hv_native_aic_enter_cpu(void)")
        enter_end = self.aic.index("void hv_native_aic_timer_ready(void)", enter_start)
        enter = self.aic[enter_start:enter_end]
        self.assertIn("msr(ICH_HCR_EL2, 0);", enter)
        owner_start = self.aic.index("void hv_native_aic_apply_hcr_route(")
        owner = self.aic[owner_start:enter_start]
        self.assertIn("u64 routed = hcr | HCR_FMO;", owner)

        # Windows still cannot receive Apple's raw FIQ vector. The EVENT page
        # hook and synthetic source tokens are therefore a required safety
        # boundary until a raw-FIQ EL1 path is independently proven.
        self.assertIn(
            "hv_map_hook((aic->base + aic->regs.event)",
            self.aic,
        )
        self.assertIn("*event = 2;", self.hv)
        self.assertIn("*event = 3;", self.hv)

    def test_startup_carrier_is_cleared_at_windows_handoff(self):
        pending_start = self.hv.index("static bool hv_carrier_irq_pending(void)")
        pending_end = self.hv.index("static void hv_update_fiq(", pending_start)
        pending = self.hv[pending_start:pending_end]
        self.assertIn("hv_native_aic_windows_ready()", pending)
        self.assertIn("return false;", pending)

        update_start = self.hv.index("static void hv_update_fiq(")
        update_end = self.hv.index(
            "    } else if (hv_native_aic_windows_active() && !hv_gic_cpuif_active())",
            update_start,
        )
        ready = self.hv[update_start:update_end]
        self.assertIn("if (!PERCPU(carrier_irq_active)", ready)
        self.assertIn("hv_native_aic_enter_cpu();", ready)
        self.assertNotIn("hv_native_aic_mark_cpu_retired();", ready)

        enter_start = self.aic.index("void hv_native_aic_enter_cpu(void)")
        enter_end = self.aic.index("void hv_native_aic_timer_ready(void)", enter_start)
        enter = self.aic[enter_start:enter_end]
        self.assertIn("for (u32 lr = 0; lr < hv_vgic3_num_lrs(); ++lr)", enter)
        self.assertIn("msr(ICH_HCR_EL2, 0);", enter)
        self.assertNotIn("hv_native_aic_mark_cpu_retired();", self.aic)

    def test_handoff_does_not_guess_fast_ipi_carrier_transport(self):
        # The J414s target sweep did not prove a private AIC2 per-CPU SW_SET
        # map, and raw-FIQ delivery to Windows is not proven either. Carrier
        # retirement therefore remains the existing local enter_cpu path; no
        # synthetic Fast-IPI poke or per-CPU retirement protocol may be added.
        self.assertNotIn("hv_native_aic_poke_carrier_cpus", self.aic)
        self.assertNotIn("HV_NATIVE_AIC_TRACE_CARRIER_POKE", self.hv)
        self.assertNotIn("hv_native_aic_mark_cpu_retired", self.hv_core)

    def test_j414s_target_probe_blocks_unproven_private_doorbells(self):
        self.assertIn(
            "does not provide a usable per-CPU target-code map",
            self.target_codes,
        )
        self.assertIn("Do not set `has_explicit_target`", self.target_codes)
        self.assertIn(
            "do not migrate Windows Fast IPI/timer paths",
            self.target_codes,
        )

    def test_timer_rearm_clears_state_before_reenabling_each_source(self):
        start = self.hv.index("static void hv_timer_reflect_guest_rearm(")
        end = self.hv.index("\n}\n#endif", start)
        rearm = self.hv[start:end]
        for source in ("p", "v"):
            self.assertIn(
                f"PERCPU(timer_{source}_reflection_pending) = false;", rearm
            )
            self.assertIn(f"PERCPU(timer_{source}_event_unread) = false;", rearm)
        self.assertIn("VM_TMR_FIQ_ENA_ENA_P", rearm)
        self.assertIn("VM_TMR_FIQ_ENA_ENA_V", rearm)

    def test_real_event_is_passed_through_and_reserved_event_is_consumed(self):
        reserved_start = 1000
        reserved_end = 1008
        real = (1 << 16) | 37
        stale = (1 << 16) | 1002
        self.assertEqual(
            classify_event(real, reserved_start, reserved_end),
            ("real", real),
        )
        self.assertEqual(
            classify_event(stale, reserved_start, reserved_end),
            ("stale-reserved", 0),
        )

    def test_binary_trace_has_context_without_hot_path_uart(self):
        self.assertIn("HV_NATIVE_AIC_TRACE_DEPTH 64", self.aic)
        self.assertIn("struct hv_native_aic_trace_entry", self.aic)
        self.assertIn("ctx->regs[18]", self.aic)
        self.assertIn("ctx->spsr", self.aic)
        self.assertIn("ctx->far", self.aic)
        start = self.aic.index("void hv_native_aic_trace_record(")
        end = self.aic.index("void hv_native_aic_trace_context(", start)
        body = self.aic[start:end]
        self.assertNotIn("printf", body)
        self.assertIn("__atomic_fetch_add", self.aic)
        self.assertIn("hv_native_aic_trace_dump();", self.wdt)

    def test_hcr_writes_stay_untraced_and_unhandled_brk_is_recorded(self):
        hcr_start = self.hv_core.index("void hv_write_hcr(u64 val)")
        hcr_end = self.hv_core.index("\nu64 hv_get_spsr(void)", hcr_start)
        self.assertNotIn(
            "hv_native_aic_trace_record", self.hv_core[hcr_start:hcr_end]
        )
        brk = self.hv.index("HV_NATIVE_AIC_TRACE_BRK")
        proxy = self.hv.index("hv_exc_proxy(ctx, START_EXCEPTION_LOWER, EXC_SYNC", brk)
        self.assertLess(brk, proxy)
        self.assertIn("HV_NATIVE_AIC_TRACE_EVENT_REAL", self.hv)
        self.assertIn("HV_NATIVE_AIC_TRACE_EVENT_RESERVED", self.hv)
        self.assertIn("HV_NATIVE_AIC_TRACE_IPI_BEGIN", self.hv)
        self.assertIn("HV_NATIVE_AIC_TRACE_IPI_COMMIT", self.hv)
        self.assertIn("#ifdef ENABLE_NATIVE_AIC_HOT_TRACE", self.hv_header)
        self.assertIn(
            "HV_NATIVE_AIC_HOT_TRACE(HV_NATIVE_AIC_TRACE_EVENT_REAL",
            self.hv,
        )
        self.assertIn(
            "HV_NATIVE_AIC_HOT_TRACE(HV_NATIVE_AIC_TRACE_IRQ_REARM",
            self.hv,
        )

    def test_hcr_policy_has_one_windows_ready_decision_owner(self):
        sync_start = self.hv.index("static void hv_native_aic_doorbell_sync(void)\n{")
        sync_end = self.hv.index("\n}\n", sync_start) + 2
        sync = self.hv[sync_start:sync_end]
        self.assertIn("native_irq_rearm_deferred[smp_id()]", sync)
        self.assertIn("HV_NATIVE_AIC_HCR_SYNTHETIC_DOORBELL", sync)
        self.assertNotIn("mrs(HCR_EL2)", sync)
        self.assertIn("carrier_active", sync)
        self.assertIn("pending", sync)
        self.assertLess(sync.index("if (native_irq_rearm_deferred"),
                        sync.index("if (carrier_active)"))
        self.assertLess(sync.index("if (carrier_active)"),
                        sync.index("if (pending)"))
        self.assertNotIn("hv_native_aic_route_hcr", self.hv)
        self.assertNotIn("carrier_retired", self.hv)

        owner_start = self.aic.index("void hv_native_aic_apply_hcr_route(")
        owner_end = self.aic.index("void hv_native_aic_enter_cpu(void)", owner_start)
        owner = self.aic[owner_start:owner_end]
        self.assertIn("hv_write_hcr(routed);", owner)
        self.assertIn("u64 hcr = mrs(HCR_EL2);", owner)
        self.assertIn("u64 routed = hcr | HCR_FMO;", owner)
        self.assertNotIn("hv_native_aic_windows", owner)
        self.assertNotIn("PERCPU", owner)
        self.assertNotIn("hv_carrier_irq_pending", owner)

        update_start = self.hv.index("static void hv_update_fiq(")
        update_end = self.hv.index(
            "\n}\n\n#ifdef ENABLE_NATIVE_AIC_PASSTHROUGH\nbool hv_native_aic_event_replay",
            update_start,
        )
        update = self.hv[update_start:update_end]
        # Windows-ready maintenance delegates all IRQ-route decisions to the
        # helper that also owns the deferred physical-EVENT guard. Startup
        # carrier routing remains phase-specific and separate.
        tail_start = self.hv.index("sysop(\"isb\");", update_start)
        tail = self.hv[tail_start:update_end]
        native_tail = tail[: tail.index("#elif !defined(ENABLE_VGIC_MODULE)")]
        self.assertIn("carrier_pending", native_tail)
        self.assertIn("hv_native_aic_doorbell_sync();", native_tail)
        self.assertNotIn("native_pending", native_tail)
        self.assertNotIn("HV_NATIVE_AIC_HCR_SYNTHETIC_DOORBELL", native_tail)
        self.assertIn("HV_NATIVE_AIC_HCR_STARTUP_PENDING", native_tail)
        self.assertIn("HV_NATIVE_AIC_HCR_CLEAR_VI", native_tail)
        self.assertNotIn("hv_write_hcr", native_tail)
        self.assertNotIn("hv_native_aic_route_hcr", native_tail)

    def test_deferred_is_cleared_only_by_a_real_or_reserved_event_accept(self):
        event_start = self.hv.index("bool hv_native_aic_event_read(")
        event_end = self.hv.index("static void hv_timer_reflect_guest_rearm(", event_start)
        event = self.hv[event_start:event_end]
        self.assertIn("if (raw_event != 0 && !reserved)", event)
        self.assertIn("native_irq_rearm_deferred[smp_id()] = false;", event)
        reserved_start = event.index("if (reserved) {")
        reserved_end = event.index("PERCPU(native_doorbell_posted) = false;", reserved_start)
        self.assertIn(
            "native_irq_rearm_deferred[smp_id()] = false;",
            event[reserved_start:reserved_end],
        )
        self.assertEqual(
            self.hv.count("native_irq_rearm_deferred[smp_id()] = false;"),
            2,
        )

    def test_timer_reflection_state_is_not_lost_by_status_polling(self):
        update_start = self.hv.index("static void hv_update_fiq(")
        update_end = self.hv.index(
            "    } else if (hv_native_aic_windows_active() && !hv_gic_cpuif_active())",
            update_start,
        )
        native_timer = self.hv[update_start:update_end]
        self.assertIn(
            "} else if (!PERCPU(timer_p_reflection_pending)) {",
            native_timer,
        )
        self.assertIn(
            "} else if (!PERCPU(timer_v_reflection_pending)) {",
            native_timer,
        )
        self.assertIn("Keep the reflected source masked until EVENT or rearm", native_timer)
        self.assertIn("PERCPU_N(cpu, carrier_stack_ready) = false;", self.hv)

    def test_x18_repair_is_not_double_invoked_from_fiq_maintenance(self):
        self.assertNotIn("hv_carrier_drain_pending", self.hv)
        update_start = self.hv.index("static void hv_update_fiq(")
        update_end = self.hv.index(
            "\n}\n\n#ifdef ENABLE_NATIVE_AIC_PASSTHROUGH\nbool hv_native_aic_event_replay",
            update_start,
        )
        update = self.hv[update_start:update_end]
        self.assertEqual(
            update.count("hv_windows_update_carrier_readiness(ctx);"), 1
        )
        readiness_start = self.hv.index(
            "static void hv_windows_update_carrier_readiness("
        )
        readiness_end = self.hv.index("enum hv_carrier_queue", readiness_start)
        readiness = self.hv[readiness_start:readiness_end]
        self.assertIn("ctx->regs[18] == 0 || PERCPU(carrier_stack_ready)", readiness)
        self.assertNotIn("ctx->regs[18] = guest_pcr;", readiness)

    def test_carrier_stack_and_x18_diagnostics_do_not_use_uart_in_hot_paths(self):
        readiness_start = self.hv.index(
            "static void hv_windows_update_carrier_readiness("
        )
        readiness_end = self.hv.index("enum hv_carrier_queue", readiness_start)
        readiness = self.hv[readiness_start:readiness_end]
        self.assertNotIn("printf(", readiness)
        self.assertIn("HV_NATIVE_AIC_TRACE_STACK", readiness)
        self.assertNotIn("HV_NATIVE_AIC_TRACE_X18", readiness)

    def test_native_irq_fallback_releases_the_source_without_ack_or_vgic_injection(self):
        irq_start = self.hv.index("void hv_exc_irq(struct exc_info *ctx)")
        native_start = self.hv.index(
            "if (hv_native_aic_active() && !hv_gic_cpuif_active())", irq_start
        )
        fallback_start = self.hv.index("u32 reason = aic_ack();", native_start)
        native = self.hv[native_start:fallback_start]
        self.assertIn("hv_native_aic_enter_cpu();", native)
        self.assertIn("native_irq_rearm_deferred[smp_id()] = true;", native)
        self.assertIn("return;", native)
        self.assertNotIn("aic_ack();", native)
        self.assertNotIn("hv_vgic3_inject_irq(", native)

    def test_wfi_and_x18_containment_is_preserved_for_native_aic(self):
        wfi_start = self.hv_core.index("static void hv_configure_guest_wfi_mode(void)")
        wfi_end = self.hv_core.index("int hv_init(void)", wfi_start)
        wfi = self.hv_core[wfi_start:wfi_end]
        self.assertIn("const u64 mode = 2;", wfi)
        self.assertIn("CYC_OVRD_WFI_MODE(mode)", wfi)
        self.assertIn(
            "CYC_OVRD_WFI_MODE_MASK | CYC_OVRD_DISABLE_WFI_RET", wfi
        )

        cyc_start = self.hv.index("case SYSREG_ISS(SYS_IMP_APL_CYC_OVRD):")
        cyc_end = self.hv.index(
            "SYSREG_PASS(SYS_IMP_APL_IPI_CR_EL1)", cyc_start
        )
        cyc = self.hv[cyc_start:cyc_end]
        native_cyc = cyc[
            cyc.index("#ifdef ENABLE_NATIVE_AIC_PASSTHROUGH"):
            cyc.index("#else")
        ]
        self.assertIn("CYC_OVRD_DISABLE_WFI_RET", native_cyc)
        self.assertIn("CYC_OVRD_FIQ_MODE_MASK", native_cyc)
        self.assertIn("CYC_OVRD_WFI_MODE_MASK", native_cyc)
        self.assertNotIn("return false;", native_cyc)
        self.assertIn("value |= CYC_OVRD_WFI_MODE(2);", cyc)

        readiness_start = self.hv.index(
            "static void hv_windows_update_carrier_readiness("
        )
        readiness_end = self.hv.index("enum hv_carrier_queue", readiness_start)
        readiness = self.hv[readiness_start:readiness_end]
        self.assertIn("mrs(TPIDR_EL1) & ~0xfffULL", readiness)
        self.assertIn("hv_translate(panic_stack - 8, false, true, NULL)", readiness)
        self.assertIn("ctx->regs[18] == 0", readiness)
        self.assertNotIn("ctx->regs[18] = guest_pcr;", readiness)

    def test_trace_context_keeps_the_x18_and_exception_registers_together(self):
        context_start = self.aic.index("void hv_native_aic_trace_context(")
        context_end = self.aic.index("void hv_native_aic_trace_dump(", context_start)
        context = self.aic[context_start:context_end]
        for field in ("ctx->esr", "ctx->far", "ctx->elr", "ctx->regs[18]", "ctx->spsr"):
            self.assertIn(field, context)


if __name__ == "__main__":
    unittest.main()
