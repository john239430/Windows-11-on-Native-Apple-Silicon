# SPDX-License-Identifier: MIT
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers" / "AppleMtpHid" / "AppleMtpHidDriver.c"


class J813MtpInterruptDrainContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = DRIVER.read_text()
        isr_start = cls.source.index("\nAppleMtpEvtInterruptIsr(")
        drain_start = cls.source.index("\nAppleMtpDrainRx(", isr_start)
        dpc_start = cls.source.index("\nAppleMtpEvtInterruptDpc(", drain_start)
        next_function = cls.source.index(
            "\nstatic void\nAppleMtpCompletePrecisionFeature(", dpc_start
        )
        cls.isr = re.sub(
            r"/\*.*?\*/", "", cls.source[isr_start:drain_start], flags=re.S
        )
        cls.drain = re.sub(
            r"/\*.*?\*/", "", cls.source[drain_start:dpc_start], flags=re.S
        )
        cls.dpc = re.sub(
            r"/\*.*?\*/", "", cls.source[dpc_start:next_function], flags=re.S
        )

    def test_isr_masks_level_rx_before_ack_and_defer(self):
        mask_read = self.isr.index("APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET")
        mask_write = self.isr.index(
            "APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, flags & ~rxBit", mask_read
        )
        ack = self.isr.index("APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, rxBit")
        # The SCM-RTKit transport defers earlier in the ISR; the level-RX
        # mask/ack contract applies to the DockChannel path only, so look for
        # its DPC defer after the ack.
        defer = self.isr.index("WdfInterruptQueueDpcForIsr(Interrupt)", ack)

        self.assertLess(mask_read, mask_write)
        self.assertLess(mask_write, ack)
        self.assertLess(ack, defer)
        self.assertNotIn("AppleMtpPushRxByte", self.isr)

    def test_dpc_drains_before_reenabling_level_rx(self):
        # The FIFO drain lives in AppleMtpDrainRx; the DPC must call it before
        # re-enabling level RX.
        drain_call = self.dpc.index("AppleMtpDrainRx(context)")
        active = self.dpc.index(
            "InterlockedCompareExchange(&context->Active, 1, 1) != 0",
            drain_call,
        )
        unmask_dpc = self.dpc.index(
            "APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask | rxBit", active
        )

        count = self.drain.index("APPLE_DOCKCHANNEL_DATA_RX_COUNT")
        drain32 = self.drain.index("APPLE_DOCKCHANNEL_DATA_RX32", count)
        drain8 = self.drain.index("APPLE_DOCKCHANNEL_DATA_RX8", drain32)
        threshold = self.drain.index(
            "APPLE_DOCKCHANNEL_CONFIG_RX_THRESH, 1U", drain8
        )

        self.assertLess(count, drain32)
        self.assertLess(drain32, drain8)
        self.assertLess(drain8, threshold)
        self.assertLess(drain_call, active)
        self.assertLess(active, unmask_dpc)


if __name__ == "__main__":
    unittest.main()
