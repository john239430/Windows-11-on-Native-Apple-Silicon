#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source-level guards for AppleNvme's boot-critical Storport contract."""

import re
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "drivers" / "AppleNvme" / "AppleNvme.c"
CONTROLLER_SOURCE = REPO / "drivers" / "AppleNvme" / "AppleNvmeControllerCore.c"
CORE_SOURCE = REPO / "drivers" / "AppleNvme" / "AppleNvmeCore.c"
CORE_HEADER = REPO / "drivers" / "AppleNvme" / "AppleNvmeCore.h"
INF = REPO / "drivers" / "AppleNvme" / "AppleNvme.inx"
BUILD_SCRIPT = REPO / "tools" / "internal" / "driver" / "build-apple-nvme-macos.sh"
STAGE_SCRIPT = REPO / "tools" / "internal" / "driver" / "stage-apple-nvme-windows.sh"
VERIFY_SCRIPT = REPO / "tools" / "internal" / "driver" / "verify-apple-nvme-package.sh"
OFFLINE_INSTALLER = (
    REPO / "integration" / "qemu" / "nvme" / "install-apple-nvme-offline.cmd"
)
INTERNAL_PREPARE = (
    REPO
    / "integration"
    / "qemu"
    / "nvme"
    / "prepare-apple-nvme-internal-boot.cmd"
)
QUALIFIED_BCD = (
    REPO
    / "integration"
    / "qemu"
    / "nvme"
    / "set-qualified-ans-bcd.ps1"
)
INTERNAL_CATALOG_SCRIPT = (
    REPO
    / "tools"
    / "internal"
    / "driver"
    / "make-apple-nvme-internal-catalog-qemu.sh"
)


def _strip_comments(source: str) -> str:
    """Blank out C comments, PRESERVING every byte offset.

    The ordering guards below locate call sites with str.index(), so prose that
    names a function -- "ntasi_rtkit_runtime_boot() returns ... from three
    places" -- would be found before the actual call and invert the comparison.
    That is not hypothetical: it is what broke this test when the RTKit boot
    trace was documented in AppleNvme.c. Replacing comment bytes with spaces
    rather than deleting them keeps every surviving offset exactly where it was,
    so the comparisons stay meaningful.
    """
    def blank(match: "re.Match[str]") -> str:
        return re.sub(r"\S", " ", match.group(0))

    source = re.sub(r"/\*.*?\*/", blank, source, flags=re.S)
    return re.sub(r"//[^\n]*", blank, source)


# ---------------------------------------------------------------------------
# Shared checks for the two bring-up contracts below.
#
# These are module-level functions rather than assertions inlined in a test on
# purpose: each contract is verified both POSITIVELY (the real source obeys it)
# and NEGATIVELY (a mutated source that breaks it is rejected). If the negative
# proof ran different code from the positive one it would prove nothing about
# the check that actually guards the tree.
# ---------------------------------------------------------------------------


def _enclosing_condition(code, index):
    """Text of the `if (...)`/`while (...)` condition containing `index`.

    Returns None when `index` is not inside a control-flow condition at all --
    which is how a BOOT_STATUS mention inside a log message or a ternary is
    distinguished from one that actually gates something. Walking the
    parentheses is what makes that distinction exact; a fixed-width window of
    preceding characters only correlates with it.
    """
    depth = 0
    i = index
    while i > 0:
        i -= 1
        c = code[i]
        if c == ")":
            depth += 1
        elif c == "(":
            if depth:
                depth -= 1
                continue
            if not re.search(r"\b(if|while)\s*$", code[max(0, i - 12):i]):
                return None
            d = 0
            for j in range(i, len(code)):
                if code[j] == "(":
                    d += 1
                elif code[j] == ")":
                    d -= 1
                    if d == 0:
                        return code[i:j + 1]
            return None
    return None


def boot_status_gate_violations(code):
    """BOOT_STATUS must never gate bring-up ON ITS OWN.

    We measured `ans_reset_effect_mask == 0xf`: the ps_ans2 reset moves all
    four ASC registers and none of the six NVMe ones. So `nvme_boot_status`
    reading APPLE_ANS_BOOT_STATUS_OK survives the reset untouched and is stale
    BY CONSTRUCTION -- it can never by itself testify that anything booted.

    The ADOPT path is allowed to consult it, because it does so conjoined with
    `AscWarmPath`, a read of the ASC run bit taken at entry, which is a live
    fact. Together they say "a coprocessor is executing now, and the NVMe front
    end it presents was brought up by a previous owner". Separately, the first
    says nothing at all.

    This is a STRICTER contract than the one it replaces, which forbade any
    `if` mentioning BOOT_STATUS before the RTKit boot: that phrasing also
    forbade the conjoined use, which is safe and is the shape that works.
    """
    body = code[code.index("StartHardware(\n"):]
    region = body[:body.index("ntasi_rtkit_runtime_boot(&Adapter->Rtkit)")]
    violations = []
    for match in re.finditer(r"NTASI_ANS_BOOT_STATUS_OK", region):
        condition = _enclosing_condition(region, match.start())
        if condition is None:
            continue  # mentioned, but gating nothing
        if "AscWarmPath" not in condition:
            violations.append(" ".join(condition.split()))
    return violations


def read_capacity_violations(code):
    """The two READ_CAPACITY responses must report the namespace's OWN block
    size and capacity, never a constant.

    Every partition offset Windows computes is `LBA * whatever this returns`.
    The target's namespace reports 4096-byte blocks -- confirmed independently
    by the GPT, whose first usable LBA of 6 is only possible when a 16 KiB
    entry array fits in LBAs 2..5 -- so a hard-coded 512 here would place every
    partition at one eighth of its true offset. That is exactly the failure
    that was hypothesised for the unmountable Windows partitions, and it is
    cheap to make impossible.

    AppleNvme.c cannot be compiled on the host (it is Storport-dependent), so
    this is a source-level contract. It is checked by execution all the same:
    see test_read_capacity_guard_rejects_a_hard_coded_block_size.
    """
    violations = []

    def clause(op):
        """Text of one switch arm, up to the NEXT case label.

        Slicing to the first `break;` instead looks right and is wrong:
        SERVICE_ACTION_IN16 breaks early when the service action is not
        READ_CAPACITY(16), so a break-terminated slice stops before the
        response is ever built and the checks below all fire on a correct
        driver. Found by running this against the real source.
        """
        try:
            start = code.index("case %s:" % op)
        except ValueError:
            return None
        nxt = re.search(r"\n    (?:case\s|default:)", code[start + 1:])
        end = start + 1 + nxt.start() if nxt else len(code)
        return code[start:end]

    ten = clause("SCSIOP_READ_CAPACITY")
    sixteen = clause("SCSIOP_SERVICE_ACTION_IN16")
    if ten is None:
        return ["READ_CAPACITY(10) is not handled at all"]
    if sixteen is None:
        return ["READ_CAPACITY(16) / SERVICE_ACTION_IN16 is not handled at all"]

    for name, body, size_offset, length in (
        ("READ_CAPACITY(10)", ten, "response + 4", "8"),
        ("READ_CAPACITY(16)", sixteen, "response + 8", "32"),
    ):
        if "Adapter->BlockDevice.media.block_size" not in body:
            violations.append(
                "%s does not report media.block_size -- a constant block size "
                "would misplace every partition" % name)
        if not re.search(r"PutBe32\(%s,\s*Adapter->BlockDevice\.media\.block_size\)"
                         % re.escape(size_offset), body):
            violations.append(
                "%s does not put media.block_size at %s" % (name, size_offset))
        if not re.search(r"CompleteData\(Srb, response, %s\)" % length, body):
            violations.append(
                "%s does not complete %s bytes" % (name, length))
        if re.search(r"PutBe(32|64)\([^;]*,\s*(512|4096|0x[0-9a-fA-F]+)\s*\)", body):
            violations.append("%s writes a literal where a measured value belongs"
                              % name)

    # The 10-byte form has a 32-bit capacity field; a namespace larger than
    # that must saturate, not wrap.
    if "MAXULONG" not in ten:
        violations.append(
            "READ_CAPACITY(10) does not saturate at MAXULONG, so a namespace "
            "larger than 2 TiB at 512-byte blocks would wrap")
    # The 16-byte form must carry the full 64-bit last LBA.
    if "PutBe64(response, lastLba)" not in sixteen:
        violations.append("READ_CAPACITY(16) does not report a 64-bit last LBA")
    # SERVICE ACTION IN(16) multiplexes several commands; responding without
    # checking which one was asked for would answer READ_CAPACITY to all of them.
    if "SCSI_READ_CAPACITY_16_SA" not in sixteen:
        violations.append(
            "SERVICE_ACTION_IN16 does not validate the service action field")
    return violations


def cold_path_body(code):
    """StartHardware's body with the ADOPT branch excised.

    ADOPT is a third bring-up shape that performs no reset at all: it takes an
    already-running coprocessor and goes straight to NVMe init. The reset
    ordering below is a property of the COLD path, so the branch that has no
    reset is removed before the ordering is examined rather than the ordering
    being weakened to accommodate it.
    """
    body = code[code.index("StartHardware(\n"):]
    start = body.index("if (Adapter->AscWarmPath &&")
    end = body.index("goto AdoptedLiveSession;", start)
    return body[:start] + body[end:]


COLD_PATH_ORDER = [
    ("ANS2 power-on sequence", "ntasi_ans_pmgr_power_on_sequence("),
    ("SART init", "ntasi_sart_runtime_init("),
    ("ANS2 reset assert", "Ans2ResetAssert(Adapter"),
    ("RTKit init", "ntasi_rtkit_runtime_init("),
    ("ANS2 reset deassert", "Ans2ResetDeassert(Adapter"),
    ("RTKit boot", "ntasi_rtkit_runtime_boot("),
    ("NVMe controller start", "ntasi_ans_controller_start_variant("),
]


def cold_path_order_violations(code):
    """The cold path must power on, then bracket apple_rtkit_reinit()'s
    equivalent between the ANS2 reset assert and deassert, before any doorbell.
    """
    cold = cold_path_body(code)
    positions = []
    for label, needle in COLD_PATH_ORDER:
        if needle not in cold:
            return ["%s (%r) is absent from the cold path" % (label, needle)]
        positions.append((label, cold.index(needle)))
    return [
        "%s must precede %s (found at %d and %d)" % (a, b, ia, ib)
        for (a, ia), (b, ib) in zip(positions, positions[1:])
        if ia >= ib
    ]


class AppleNvmeBootContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.code = _strip_comments(cls.source)
        cls.controller_source = CONTROLLER_SOURCE.read_text(encoding="utf-8")
        cls.core_source = CORE_SOURCE.read_text(encoding="utf-8")
        cls.core_header = CORE_HEADER.read_text(encoding="utf-8")
        cls.inf = INF.read_text(encoding="utf-8")
        cls.build_script = BUILD_SCRIPT.read_text(encoding="utf-8")
        cls.stage_script = STAGE_SCRIPT.read_text(encoding="utf-8")
        cls.verify_script = VERIFY_SCRIPT.read_text(encoding="utf-8")
        cls.offline_installer = OFFLINE_INSTALLER.read_text(encoding="utf-8")
        cls.internal_prepare = INTERNAL_PREPARE.read_text(encoding="utf-8")
        cls.qualified_bcd = QUALIFIED_BCD.read_text(encoding="utf-8")
        cls.internal_catalog_script = INTERNAL_CATALOG_SCRIPT.read_text(
            encoding="utf-8"
        )

    def test_ans_declares_the_same_proven_full64_contract_as_xhci(self):
        self.assertRegex(
            self.source,
            re.compile(
                r"ConfigInfo->Dma32BitAddresses\s*=\s*FALSE;\s*"
                r"ConfigInfo->Dma64BitAddresses\s*=\s*"
                r"SCSI_DMA64_MINIPORT_FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED;",
                re.MULTILINE,
            ),
        )
        self.assertNotIn("SCSI_DMA64_SYSTEM_SUPPORTED", self.source)

    def test_ans_uses_one_contiguous_high_dma_pool(self):
        self.assertRegex(
            self.source,
            r"StorPortGetUncachedExtension\(\s*"
            r"adapter, ConfigInfo, APPLE_NVME_DMA_POOL_SIZE\)",
        )
        self.assertIn(
            "contiguousLength < APPLE_NVME_DMA_POOL_SIZE", self.source
        )
        self.assertIn(
            "adapter->Pool.PhysicalBase = (ULONGLONG)physical.QuadPart",
            self.source,
        )

    def test_sart3_start_type_is_sealed_from_the_explicit_boot_source(self):
        # CORRECTED 2026-07-31: this gate used to pin StartType=0 (BOOT_START)
        # for both modern profiles. It now pins 3 (DEMAND) for all three.
        #
        # The original rationale was "a demand-start Sart3 service on J414s
        # means INACCESSIBLE_BOOT_DEVICE even with working firmware". That
        # holds only if Windows BOOTS FROM the ANS disk. It does not: this
        # machine boots from the EXTERNAL USB SSD, and the internal drive
        # still carries the user's macOS install and is read-only. AppleNvme
        # is therefore not in the boot path at all.
        #
        # Boot-start inverted the outcome it was meant to prevent. MEASURED
        # 2026-07-31: with ANS published, Windows bugchecked 0x7B
        # INACCESSIBLE_BOOT_DEVICE -- a failing BOOT_START SCSI miniport takes
        # the boot storage path down with it -- and the same image with ANS
        # publication disabled booted cleanly. DEMAND turns that same failure
        # into a survivable code 10 on one devnode.
        #
        # It also fixes a silent regression loop: the offline deploy lane
        # patched these values in the registry and verified them, but
        # `dism /Add-Driver` and later PnP installs re-run AddService and put
        # StartType back, so the patch only survived one boot.
        #
        # Windows is now also being installed on the internal ANS disk. That
        # is a distinct package mode: only SART3 becomes BOOT_START, and only
        # when the builder is explicitly told the OS boot source is internal.
        sections = dict(
            re.findall(
                r"\[(AppleNvme_(?:T8015|Sart2|Sart3)_Service)\]\n"
                r"(.*?)(?=\n\[|\Z)",
                self.inf,
                re.DOTALL,
            )
        )
        self.assertEqual(len(sections), 3)
        self.assertRegex(sections["AppleNvme_Sart2_Service"], r"StartType\s*=\s*3")
        self.assertRegex(
            sections["AppleNvme_Sart3_Service"],
            r"StartType\s*=\s*\$SART3_START_TYPE\$",
        )
        self.assertRegex(sections["AppleNvme_T8015_Service"], r"StartType\s*=\s*3")
        self.assertIn(
            "%AppleNvme.Sart2.DeviceDesc% = AppleNvme_Sart2, ACPI\\NTAS2002",
            self.inf,
        )
        self.assertIn(
            "%AppleNvme.Sart3.DeviceDesc% = AppleNvme_Sart3, ACPI\\NTAS2003",
            self.inf,
        )

        for mode, start_type in (("standard", "3"), ("internal-boot", "0")):
            rendered = self.inf.replace("$SART3_START_TYPE$", start_type)
            rendered_sections = dict(
                re.findall(
                    r"\[(AppleNvme_(?:T8015|Sart2|Sart3)_Service)\]\n"
                    r"(.*?)(?=\n\[|\Z)",
                    rendered,
                    re.DOTALL,
                )
            )
            with self.subTest(mode=mode):
                self.assertRegex(
                    rendered_sections["AppleNvme_Sart3_Service"],
                    rf"StartType\s*=\s*{start_type}",
                )
                self.assertRegex(
                    rendered_sections["AppleNvme_Sart2_Service"],
                    r"StartType\s*=\s*3",
                )

        self.assertIn(
            "internal_boot=${NTASI_APPLE_NVME_INTERNAL_BOOT:-0}",
            self.build_script,
        )
        self.assertIn("build_mode=internal-boot", self.build_script)
        self.assertIn("sart3_start_type=0", self.build_script)
        self.assertIn(
            "read-only validation and internal-boot are mutually exclusive",
            self.build_script,
        )
        self.assertIn("$SART3_START_TYPE", self.build_script)
        self.assertIn("$build_mode == internal-boot", self.stage_script)
        self.assertIn("$build_mode == internal-boot", self.verify_script)

    def test_internal_boot_catalog_is_host_only_and_mode_locked(self):
        self.assertIn(
            "AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE",
            self.internal_catalog_script,
        )
        self.assertIn(
            "stage=${1:?usage: $0 STAGE_DIR [STAGE_IMAGE]}",
            self.internal_catalog_script,
        )
        self.assertIn(
            "grep -Fxq 'mode=internal-boot'",
            self.internal_catalog_script,
        )
        self.assertIn(
            "grep -Fxq 'sart3_start_type=0'",
            self.internal_catalog_script,
        )
        self.assertIn(
            "\\\\Windows\\\\System32\\\\ntasi-catalog.cmd",
            self.internal_catalog_script,
        )
        self.assertIn(
            '"$script_dir/verify-apple-nvme-package.sh" "$stage"',
            self.internal_catalog_script,
        )
        self.assertNotIn("vdmctl", self.internal_catalog_script)
        self.assertNotRegex(self.internal_catalog_script, r"\babg\b")

    def test_offline_install_verifies_the_control_set_windows_will_boot(self):
        self.assertIn(
            "HKLM\\NTASI_NVME_SYSTEM\\Select /v Default",
            self.offline_installer,
        )
        self.assertIn(
            "set \"DEFAULT_CONTROL_SET=ControlSet!DEFAULT_CONTROL_SET_PAD:~-3!\"",
            self.offline_installer,
        )
        self.assertIn(
            "HKLM\\NTASI_NVME_SYSTEM\\!DEFAULT_CONTROL_SET!\\Services\\AppleNvmeSart3",
            self.offline_installer,
        )
        self.assertIn(
            'if /I "!BUILD_MODE!"=="internal-boot"',
            self.offline_installer,
        )
        self.assertIn('REG_DWORD.*0x0', self.offline_installer)
        self.assertNotIn(
            "HKLM\\NTASI_NVME_SYSTEM\\ControlSet001\\Services",
            self.offline_installer,
        )

    def test_internal_prepare_is_auditable_and_explicitly_write_gated(self):
        audit = self.internal_prepare.index(
            'bcdedit.exe /store "%BCD_STORE%" /enum all /v'
        )
        gate = self.internal_prepare.index(
            'if /I not "%APPLY%"=="APPLY-CONFIRMED"'
        )
        backup = self.internal_prepare.index('if exist "%BCD_BACKUP%"')
        install = self.internal_prepare.index(
            'install-apple-nvme-offline.cmd'
        )
        qualified_apply = self.internal_prepare.index('-Mode Apply')
        first_set = self.internal_prepare.index(
            'bcdedit.exe /store "%BCD_STORE%" /set'
        )
        self.assertLess(audit, gate)
        self.assertLess(gate, backup)
        self.assertLess(backup, install)
        self.assertLess(install, qualified_apply)
        self.assertLess(qualified_apply, first_set)
        self.assertLess(install, first_set)
        self.assertIn("AUDIT-ONLY PASS", self.internal_prepare)
        self.assertIn("call :restore_bcd", self.internal_prepare)
        self.assertIn("-Mode Audit", self.internal_prepare)
        self.assertIn('set "DISK_GUID=%~4"', self.internal_prepare)
        self.assertIn('set "ESP_GUID=%~5"', self.internal_prepare)
        self.assertIn('set "WINDOWS_GUID=%~6"', self.internal_prepare)
        self.assertIn("{default} testsigning on", self.internal_prepare)
        self.assertNotIn("diskpart", self.internal_prepare.lower())

        self.assertIn("Get-Partition -DriveLetter", self.qualified_bcd)
        self.assertIn("Get-Disk -Number", self.qualified_bcd)
        self.assertIn("GPT disk GUID mismatch", self.qualified_bcd)
        self.assertEqual(
            self.qualified_bcd.count("SetQualifiedPartitionDeviceElement"),
            1,
        )
        self.assertIn("[UInt32]0x11000001", self.qualified_bcd)
        self.assertIn("[UInt32]0x21000001", self.qualified_bcd)
        self.assertNotIn("Set-Partition", self.qualified_bcd)
        self.assertNotIn("Clear-Disk", self.qualified_bcd)

    def test_storport_requests_the_profile_specific_runtime_ssdt_resources(self):
        self.assertIn("initialization.NumberOfAccessRanges = 7;", self.source)
        self.assertIn("ConfigInfo->NumberOfAccessRanges < 3", self.source)
        self.assertIn("ranges[resource].RangeLength !=", self.source)
        self.assertIn("APPLE_NVME_PMGR_RESET_REQUIRED", self.source)
        # The domain -> _CRS resource mapping is a single table in the core
        # (ntasi_ans_pmgr_power_sequence), driven by both MapResources and the
        # bring-up sequence so the two can never disagree.  Mu's documented
        # emission order is 3=ANS2 4=APCIE_ST 5=APCIE_ST_SYS 6=APCIE_ST1_SYS,
        # which is deliberately NOT the bring-up order.
        self.assertRegex(
            self.core_source,
            re.compile(
                r"ntasi_ans_pmgr_power_sequence\[NTASI_ANS_PMGR_DOMAIN_COUNT\]"
                r"\s*=\s*\{\s*"
                r"\{NTASI_ANS_PMGR_DOMAIN_APCIE_ST,\s*4,.*?"
                r"\{NTASI_ANS_PMGR_DOMAIN_ANS2,\s*3,.*?"
                r"\{NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS,\s*5,.*?"
                r"\{NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,\s*6,",
                re.DOTALL,
            ),
        )
        # MapResources must index by domain id, not by sequence position.
        self.assertIn("Adapter->PmgrPowerBase[step->domain]", self.source)
        self.assertIn(
            "ntasi_ans_pmgr_power_sequence[index].resource_index", self.source
        )
        for index in range(3):
            self.assertIn(f"ranges[{index}].RangeInMemory", self.source)

    def test_pmgr_crs_resources_are_optional_and_never_gate_the_start(self):
        """REGRESSION, root-caused 2026-07-31: ANS sat at problem 10 /
        STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182) on J414s because
        MapResources hard-rejected any SARTv3 _CRS with fewer than 7 ranges.

        Mu stopped emitting the four PMGR words as _CRS resources on
        2026-07-30 (`AcpiPlatform.c`, "NTAS2003 must not claim PMGR words
        inside KBL0's page"): ps_apcie_st 0x2902801a0, ps_ans2 0x2902801a8,
        ps_apcie_st_sys 0x290280408 and ps_apcie_st1_sys 0x290280410 all sit
        inside [0x290280000, 0x290280fff], which NTAS0051/KBL0 already claims
        exclusively. NTAS2003 now publishes 3 memory ranges and carries the
        four addresses as _DSD data, which a Storport miniport cannot map.

        The 7-range path must stay for firmware that still offers it, but
        a 3-range _CRS must start the adapter. Re-adding the rejection would
        put the device back at code 10; re-adding the resources to _CRS would
        trade it for a code 12 on KBL0 or ANS0."""
        # No unconditional "fewer than 7 ranges is fatal" gate any more, and
        # no rejection anywhere in the PMGR-resource probe.
        self.assertNotIn("ConfigInfo->NumberOfAccessRanges < 7", self.source)
        probe = self.source.index("Adapter->PmgrResourcesPresent =")
        aperture = self.source.index("FATAL _CRS rejected: aperture too small")
        self.assertNotIn("return FALSE;", self.source[probe:aperture])
        # Detection probes the descriptors, never the count: Storport may
        # report the declared NumberOfAccessRanges (7) with indices 3..6
        # zeroed, and a zeroed descriptor is as unmappable as an absent one.
        self.assertIn(
            "ranges[resource].RangeLength != APPLE_NVME_PMGR_RESET_REQUIRED)\n"
            "            Adapter->PmgrResourcesPresent = FALSE;",
            self.source,
        )
        # The mapping loop and its NULL check hang off the same predicate, so
        # neither can run against ranges the firmware never published.  The
        # third occurrence is the `else if` arm of the ps_ans2 derivation
        # gate chain, which REPORTS that _CRS supplied the word rather than
        # mapping anything.
        self.assertEqual(
            self.source.count("} else if (Adapter->PmgrResourcesPresent) {"), 1
        )
        self.assertEqual(
            self.source.count("if (Adapter->PmgrResourcesPresent) {")
            - self.source.count("} else if (Adapter->PmgrResourcesPresent) {"),
            2,
        )
        # The "we cannot check the domains at all" branch is now reached ONLY
        # when nothing is mapped -- neither _CRS nor the derived page. A
        # derived page must take the real bring-up, because it is the only
        # thing that powers ANS on a profile where Mu's ANS DXE never runs.
        # Indexed in the comment-stripped view: prose that names
        # validate_layout() would otherwise be found before the call site and
        # invert the comparison, which is the documented hazard _strip_comments
        # exists for.
        skipped = self.code.index("PMGR bring-up IMPOSSIBLE")
        validate = self.code.index(
            "status = ntasi_ans_pmgr_validate_layout(")
        self.assertLess(skipped, validate)
        self.assertIn(
            "!Adapter->PmgrResourcesPresent && !Adapter->PmgrAns2Derived",
            self.code)
        # It now FAILS CLOSED, and the reversal is the point.  With no PMGR
        # word mapped there is nothing to read, so no domain can be PROVEN
        # powered -- and on this platform the alternative to refusing is a
        # synchronous external abort that kills the boot and writes no record.
        # A recoverable "this device did not start, here is why" beats an
        # unrecoverable "the machine died silently".  It must still refuse to
        # claim the layout was proven, and must name itself in the record.
        branch = self.code[skipped - 2000:validate]
        self.assertNotIn("Adapter->PmgrDomainsActive = TRUE;", branch)
        self.assertNotIn("Adapter->PmgrLayoutValidated = TRUE;", branch)
        self.assertIn("AppleNvmePmgrPreflightNoWords", branch)
        self.assertIn("APPLE_NVME_PMGR_STATUS_NO_WORDS", branch)
        self.assertIn("goto Fail;", branch)
        # The reason it is safe to skip must stay recorded next to the code.
        self.assertIn("KBL0", self.source)

    def test_the_domains_are_powered_before_the_first_aperture_touch(self):
        """MEASURED 2026-08-01 on Mu profile `ans-live` (ANS DXE disabled,
        NTAS2003 still published): synchronous external abort, ESR 0x92000010,
        FAR 0x34bc50010 = SART base + 0x10, on the first SART entry read.

        What had been powering the ANS domains was Mu's AppleNANDStorageDxe,
        as a side effect of quiescing the coprocessor -- not iBoot. genpd gives
        Linux the guarantee for free (dev_pm_domain_attach_by_id +
        DL_FLAG_RPM_ACTIVE, apple.c:1461-1470): every domain reads ACTIVE
        before apple-nvme's probe issues a single load. This driver must do
        the same, and the ordering is the whole fix."""
        body = self.code[self.code.index("StartHardware(\n"):]
        power_on = body.index("ntasi_ans_pmgr_power_on_sequence(")
        preflight = body.index("PmgrPreflight(Adapter,")
        gate = body.index("Adapter->PmgrDomainsActive = TRUE;\n        ANS_LOG"
                          '("PMGR sequence complete')
        sart = body.index("ntasi_sart_runtime_init(")
        asc = body.index("ntasi_asc_init_variant(")
        probe = body.index("SampleAnsProbe(Adapter, &Adapter->EntryProbe)")
        for name, offset in (("power-on", power_on), ("pre-flight", preflight),
                             ("MMIO gate", gate)):
            self.assertLess(offset, sart,
                            f"{name} must precede SART-init")
            self.assertLess(offset, asc, f"{name} must precede ASC-init")
            self.assertLess(offset, probe,
                            f"{name} must precede the entry probe")
        # The gate opens on the MEASUREMENT, not on the sequence's return.
        self.assertIn("Adapter->PmgrPreflightAfterMask & (1u << index)",
                      self.code)
        self.assertIn("AppleNvmePmgrPreflightNotActive", self.code)
        # And a PMGR read is what makes asking safe at all.
        self.assertIn("PmgrPreflight(", self.code)
        self.assertIn("NTASI_ANS_PMGR_PARENT_OFF", self.code)

    def test_pmgr_word_is_never_read_or_written_unless_mapped(self):
        """REGRESSION, measured 2026-07-31: bugcheck 0x7E
        SYSTEM_THREAD_EXCEPTION_NOT_HANDLED, arg1 0xC0000005
        STATUS_ACCESS_VIOLATION, faulting PC AppleNvme+0x4244.

        RVA 0x4244 sits in the .pdata function [0x41d4, 0x428c) -- packed
        unwind 0x030000b9, length 46*4 -- which disassembles to exactly
        PmgrResetRead32: `ldr x8,[ctx]` (Adapter), `ldrsw x9,[ctx,#8]`
        (Domain), `add x8,x8,#0x20` (PmgrPowerBase, the fifth pointer field of
        APPLE_NVME_ADAPTER), `ldr x8,[x8,x9,lsl #3]`, `dsb sy`,
        `ldr w8,[x8]` <- FAULT, `str w8,[x9,#0x14f0]`
        (PmgrTelemetryLastRead), `ldr/add/str [x9,#0x14f8]`
        (PmgrTelemetryReads++).  The two telemetry offsets are 8 apart, which
        is what fixes the decode: LastRead and Reads are separated by exactly
        one ULONG (LastWrite) in APPLE_NVME_ADAPTER.

        The base was NULL because firmware published the four ANS PMGR words
        as _DSD, so MapResources never called StorPortGetDeviceBase for them.
        A PMGR word must therefore be proven mapped at the LEAF, not only at
        the call site -- a miniport may not turn an absent aperture into a
        page fault in Storport's passive-init worker."""
        # One predicate, and it is the same shape the telemetry path uses.
        self.assertIn("PmgrResetWordUsable(", self.source)
        self.assertRegex(
            self.source,
            re.compile(
                r"PmgrResetWordUsable\(\s*"
                r"_In_opt_ const APPLE_NVME_ADAPTER \*Adapter,\s*"
                r"_In_ ULONG Domain\s*\)\s*\{\s*return .*?"
                r"Adapter != NULL &&\s*"
                r"Domain < APPLE_NVME_PMGR_DOMAIN_COUNT &&\s*"
                r"Adapter->PmgrLayoutValidated &&\s*"
                r"Adapter->PmgrPowerBase\[Domain\] != NULL",
                re.DOTALL,
            ),
        )
        # Both leaf accessors refuse before they touch the register, and the
        # read returns a value the core already treats as fail-closed
        # (ACTUAL != ACTIVE -> NTASI_ANS_PMGR_RESET_ERR_NOT_ACTIVE; pinned by
        # test_pmgr_fail_closed_and_timeout in AppleNvmeCoreTests.c).
        read = self.source.index("PmgrResetRead32(void *Opaque)")
        write = self.source.index("PmgrResetWrite32(void *Opaque, uint32_t Value)")
        begin = self.source.index("BeginPmgrTelemetry(\n")
        read_body = self.source[read:write]
        write_body = self.source[write:begin]
        for body, refusal in (
            (read_body, "if (!PmgrContextUsable(context))\n        return 0;"),
            (write_body, "if (!PmgrContextUsable(context))\n        return;"),
        ):
            self.assertIn(refusal, body)
            # Anchor on the access itself, not on the prose that explains it.
            self.assertLess(
                body.index(refusal),
                body.index("REGISTER_ULONG((volatile ULONG *)"),
            )
        # The sequence resolver hangs off the same predicate rather than
        # re-implementing a weaker one.
        resolver = self.source.index("PmgrSequenceDomain(void *Context")
        self.assertIn(
            "if (!PmgrContextUsable(&contexts[Domain]))\n        return NULL;",
            self.source[resolver:resolver + 600],
        )
        # The measured evidence stays next to the code it explains.
        self.assertIn("AppleNvme+0x4244", self.source)

    def test_ans2_reset_is_gated_on_the_mapped_word_not_the_profile(self):
        """The ANS2 reset writes a PMGR power-state word, so it must be gated
        on that word being mapped and validated -- NOT on the profile.  Gating
        on the profile check alone is what reached PmgrResetRead32 with a
        NULL base once the 7-range _CRS rejection was lifted and
        StartHardware became reachable for the first time.  The profile half
        is ProfileUsesPmgrGates() (SART3 and SART4 both carry PMGR domains);
        the mapped-word half is unchanged."""
        self.assertRegex(
            self.source,
            re.compile(
                r"ans2ResetAvailable\s*=\s*"
                r"\(BOOLEAN\)\(ProfileUsesPmgrGates\(Adapter->Profile\) &&\s*"
                r"PmgrResetWordUsable\(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2\)\);",
                re.DOTALL,
            ),
        )
        # The reset primitives are reached through exactly one wrapper each, so
        # there is one place that can be unguarded rather than N.
        for call in ("ntasi_ans_pmgr_reset_assert(",
                     "ntasi_ans_pmgr_reset_deassert("):
            self.assertEqual(self.code.count(call), 1, call)
        # Every wrapper call site sits inside a block gated on it.  There are
        # exactly two: the cold path, and the warm-boot fallback.
        body = self.code[self.code.index("StartHardware(\n"):]
        cold_guard = "if (!Adapter->AscWarmPath && ans2ResetAvailable) {"
        self.assertEqual(body.count(cold_guard), 2)
        fallback_guard = body.index("Adapter->AscWarmPath &&\n"
                                    "        ans2ResetAvailable) {")
        for wrapper in ("Ans2ResetAssert(Adapter", "Ans2ResetDeassert(Adapter"):
            sites = [index for index in range(len(body))
                     if body.startswith(wrapper, index)]
            self.assertEqual(len(sites), 2, wrapper)
            # The first is inside the cold-path guard. Scoped from the guard
            # itself rather than by proximity: the genpd-equivalent power-on
            # barrier now sits between the guard and the assert.
            # The NEAREST preceding guard, not the first in the file: the
            # assert and the deassert live in two different guarded blocks.
            first_guard = body.rindex(cold_guard, 0, sites[0])
            self.assertNotIn("\n    }\n", body[first_guard:sites[0]],
                             f"{wrapper} escaped the cold-path guard block")
            # ...and the second is inside the warm-boot fallback block.
            self.assertLess(fallback_guard, sites[1], wrapper)
        # And the leaf still fails closed, which is what stopped the bugcheck.
        self.assertIn("if (!PmgrContextUsable(context))", self.source)

    def test_the_ans2_reset_is_performed_not_skipped_when_it_is_available(self):
        """ROOT CAUSE of the 2026-08-01 stage-12 / -22, decoded from the live
        machine: BOOT_STATUS read 0xde71ce55, CSTS never went ready, the RTKit
        exchange produced nothing, and the ASC A2I control word read
        0x00100101 -- FIFOCNT 1, WPTR 1, RPTR 0 (m1n1
        proxyclient/m1n1/hw/asc.py:5-12), i.e. the one INIT message this driver
        queued was never read.  The IOP had not executed an instruction.

        Both references treat the ps_ans2 reset as MANDATORY on that path:
        Linux drivers/nvme/host/apple.c:1100-1118 has no branch that writes
        CPU_CONTROL.RUN without reset_control_assert/deassert around
        apple_rtkit_reinit(), and m1n1 src/nvme.c:414-416 and 499-501 always
        pmgr_reset(die,"ANS"/"ANS2") right after rtkit_sleep(), so the block its
        next nvme_init() releases has always been reset since it stopped.

        The word is not in _CRS on this firmware (Mu publishes it as _DSD), so
        the driver derives it from the selected, hardware-confirmed SoC layout
        rather than going without."""
        self.assertIn("ntasi_ans_pmgr_soc_for_asc_base(", self.source)
        # The derived word address comes from the selected SoC layout through
        # the shared helper (block_base + offset[]), never a hardcoded copy.
        self.assertRegex(
            self.source,
            re.compile(
                r"ntasi_ans_pmgr_domain_address\(Adapter->PmgrSoc,\s*"
                r"NTASI_ANS_PMGR_DOMAIN_ANS2\)"),
        )
        # Only ever the ANS2 word, and only when _CRS gave nothing. The gate
        # chain is a single if/else-if ladder, so scoping to it is exact.
        chain = self.source[
            self.source.index("Adapter->Ans2DerivedPhysical = "
                              "Adapter->PmgrSoc"):
            self.source.index("Adapter->PmgrAns2Derived = TRUE;")]
        self.assertIn("Adapter->PmgrResourcesPresent) {", chain)
        # A DERIVED address has no firmware value to validate against, so the
        # ANS aperture firmware did publish selects an exact SoC layout. An
        # unknown fingerprint must resolve nothing rather than reusing T602x.
        self.assertIn("Adapter->PmgrSoc == NULL", chain)
        core = (SOURCE.parent / "AppleNvmeCore.h").read_text(encoding="utf-8")
        self.assertIn("#define NTASI_ANS_T602X_ASC_BASE            "
                      "UINT64_C(0x347400000)", core)
        self.assertIn("#define NTASI_ANS_T604X_ASC_BASE", core)
        self.assertIn("UINT64_C(0x409600000)", core)
        # Deriving it opens the PMGR-word gate, which is what makes the reset
        # reachable at all.
        derive = self.source.index("Adapter->PmgrAns2Derived = TRUE;")
        self.assertIn("Adapter->PmgrLayoutValidated = TRUE;",
                      self.source[derive:derive + 1500])
        self.assertIn("PmgrLayoutValidated =\n"
                      "        (BOOLEAN)(!ProfileUsesPmgrGates("
                      "Adapter->Profile) ||\n"
                      "                  Adapter->PmgrAns2Derived)",
                      self.source)
        # The reference citations stay next to the code that depends on them.
        for citation in ("apple.c:1100-1118", "nvme.c:414-416"):
            self.assertIn(citation, self.source)

    def test_the_derived_mapping_is_page_based_with_driver_applied_offsets(self):
        """REGRESSION GUARD, from the 2026-08-01 v4 hardware run: the reset
        reported CONVERGED while the sampled power-state word had PS_ACTUAL
        0x3 -- a value our own reset gates would have refused, so the word read
        was not the word judged. ps_ans2 is 0x1a8 into its page, and the v4
        build asked a mapper for 4 bytes at that unaligned physical address.

        If the returned VA does not carry the offset, every access lands on
        0x290280000 and this driver DEV_DISABLE/RESETs an unrelated domain --
        the same class of hazard as the pmgr_east base trap. The assumption is
        therefore removed, not tested: map the page, apply the offsets here,
        and publish the resulting VA offset."""
        self.assertIn("#define APPLE_NVME_PMGR_PAGE_SIZE       0x1000u",
                      (SOURCE.parent / "AppleNvme.h").read_text(
                          encoding="utf-8"))
        # The mapped length is a whole page, for both mappers.
        for mapper in ("StorPortGetDeviceBase(Adapter, "
                       "ConfigInfo->AdapterInterfaceType",
                       "MmMapIoSpace(fallbackPhysical"):
            index = self.code.index(mapper, self.code.index(
                "Adapter->PmgrPagePhysical = Adapter->PmgrSoc->block_base;"))
            self.assertIn("APPLE_NVME_PMGR_PAGE_SIZE",
                          self.code[index:index + 320], mapper)
        # The offsets come from the selected SoC layout, not from a second
        # hardcoded copy in the adapter: each domain pointer is the mapped
        # page (or its aux-page sibling) plus soc->offset[domain].
        self.assertIn("Adapter->PmgrSoc->offset[step->domain]", self.code)
        self.assertIn("Adapter->PmgrPageBase : Adapter->PmgrAuxPageBase) +",
                      self.code)
        # And the resulting offset is verified rather than assumed.
        self.assertIn("Adapter->PmgrAns2VaOffset ==\n"
                      "                Adapter->PmgrSoc->offset["
                      "NTASI_ANS_PMGR_DOMAIN_ANS2]",
                      self.code)
        self.assertIn("APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK", self.code)
        # One mapping backs all four pointers, so it is released exactly once.
        unmap = self.code[self.code.index("UnmapResources("):]
        self.assertIn("MmUnmapIoSpace(Adapter->PmgrPageBase, "
                      "APPLE_NVME_PMGR_PAGE_SIZE)", unmap)

    def test_no_pmgr_word_is_written_until_its_address_is_validated(self):
        """A wrong PMGR block base does not fail safely: pmgr+0x1a0/0x1a8 in
        the neighbouring block are ps_dcs_09/ps_dcs_10, the always-on DRAM
        controllers, so writing an unproven word power-manages memory.

        The rule used to be 'only ANS2 may be written when the addresses were
        derived'. That was safe and also self-defeating: it meant the derived
        path could never POWER the other three domains, which is what the
        `ans-live` abort proved we have to do. The rule is now the stronger and
        more honest one -- no word is written until all four have been through
        ntasi_ans_pmgr_validate_layout(), which is the check that actually
        catches a wrong base."""
        writer = self.code[self.code.index("PmgrResetWrite32(void *Opaque"):]
        writer = writer[:writer.index("\n}\n")]
        self.assertIn("!context->Adapter->PmgrAllDomainsValidated &&", writer)
        self.assertIn("context->Domain != NTASI_ANS_PMGR_DOMAIN_ANS2", writer)
        # The refusal returns before the write, not after it.
        guard = writer.index("PmgrAllDomainsValidated &&")
        write = writer.index("WRITE_REGISTER_ULONG")
        self.assertLess(guard, write)
        self.assertIn("return;", writer[guard:write])
        # And the gate is opened in exactly one place: immediately after the
        # layout validation succeeds, never anywhere else.
        self.assertEqual(
            self.code.count("Adapter->PmgrAllDomainsValidated = TRUE;"), 1)
        opened = self.code.index("Adapter->PmgrAllDomainsValidated = TRUE;")
        validated = self.code.index(
            "status = ntasi_ans_pmgr_validate_layout(")
        self.assertLess(validated, opened)
        # It is re-proved on every start attempt rather than latched.
        self.assertIn("Adapter->PmgrAllDomainsValidated = FALSE;", self.code)

    def test_the_cold_path_releases_the_core_exactly_as_linux_does(self):
        """m1n1's asc_cpu_start() is set32 (src/asc.c:70); Linux's is a plain
        writel(BIT(4)) (drivers/nvme/host/apple.c:1115-1116). They differ only
        on a core whose CPU_CONTROL carries an inherited bit that holds it
        back -- an RMW preserves it forever. On J414s the core accepts the run
        bit and never runs, so the cold path takes Linux's shape and the warm
        path keeps the RMW, which must not disturb a running coprocessor."""
        asc = (SOURCE.parents[1] / "AppleRtkit/AppleAscCore.c").read_text(
            encoding="utf-8")
        # The plain write is a distinct, named primitive.
        exclusive = asc[asc.index("ntasi_asc_cpu_start_exclusive("):]
        exclusive = exclusive[:exclusive.index("\n}\n")]
        self.assertIn("NTASI_ASC_CPU_CONTROL_START", exclusive)
        self.assertNotIn("cpu_read32", exclusive,
                         "a plain write must not read first")
        # The driver selects it on the cold path only.
        self.assertIn(
            "Adapter->Rtkit.cpu_start_exclusive = (bool)!Adapter->AscWarmPath;",
            self.code)
        # And the choice is recorded rather than inferred from the source.
        self.assertIn("APPLE_NVME_RELEASE_FLAG_START_EXCLUSIVE", self.source)

    def test_the_bring_up_shape_matches_upstreams_two_and_only_two(self):
        """apple_nvme_reset_work() branches on the run bit into exactly two
        shapes (drivers/nvme/host/apple.c:1100-1121), and they differ in what
        they TRANSMIT as well as in what they write: apple_rtkit_boot() sends
        nothing before HELLO, apple_rtkit_wake() sends SET_IOP_PWR_STATE(INIT)
        and never touches CPU_CONTROL.  Until 0.19.0.0 this driver did both
        halves on both paths."""
        runtime = (SOURCE.parents[1] /
                   "AppleRtkit/AppleRtkitRuntimeCore.c").read_text(
                       encoding="utf-8")
        # The public ntasi_rtkit_runtime_boot() is a thin wrapper; the boot
        # shapes live in rtkit_runtime_boot_internal(), which ends right
        # before the wrapper definition.
        boot = runtime[runtime.index("rtkit_runtime_boot_internal(\n"):]
        boot = boot[:boot.index("\nint ntasi_rtkit_runtime_boot(")]
        # The wake path and the GPU's already-released path never write the
        # run bit. The latter is explicit because Asahi starts ASC before it
        # constructs the GPU RTKit manager.
        self.assertIn(
            "runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_WAKE", boot)
        self.assertIn(
            "runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED",
            boot)
        # The cold and already-released paths transmit nothing before HELLO;
        # only the historical m1n1 shape and Linux wake shape send INIT.
        init_guard = boot.index(
            "if (runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_M1N1 ||")
        send = boot.index("MGMT_IOP_POWER_STATE")
        self.assertLess(init_guard, send,
                        "the INIT send must sit inside the explicit mode guard")
        # And the driver selects the shape from the same question Linux does.
        self.assertIn(
            "Adapter->RtkitBootMode = Adapter->AscWarmPath ?", self.code)
        self.assertIn("NTASI_RTKIT_BOOT_MODE_WAKE", self.code)
        self.assertIn("NTASI_RTKIT_BOOT_MODE_COLD", self.code)
        # The shape is recorded, not left to be inferred from the source.
        self.assertIn("StartTelemetry.rtkit_boot_mode", self.code)

    def test_boot_status_is_a_post_condition_never_a_path_selector(self):
        """BOOT_STATUS reads APPLE_ANS_BOOT_STATUS_OK on this machine BEFORE
        the driver touches anything, with the ASC CPU demonstrably halted --
        so it is stale evidence of an earlier stage's ANS boot.  Upstream only
        polls it AFTER a successful apple_rtkit_boot() (apple.c:1124-1130).
        Using it to choose a path, or to conclude firmware is running, would
        be reading a register that cannot support the claim."""
        # The path decision comes from the run bit and nothing else.
        self.assertIn(
            "Adapter->AscWarmPath = (BOOLEAN)ntasi_asc_cpu_running(",
            self.code)
        body = self.code[self.code.index("StartHardware(\n"):]
        decision = body.index("Adapter->AscWarmPath = (BOOLEAN)")
        boot_call = body.index("ntasi_rtkit_runtime_boot(&Adapter->Rtkit)")
        # BOOT_STATUS may never gate bring-up ON ITS OWN. Any use must be
        # conjoined with a liveness signal read at entry. See
        # boot_status_gate_violations() for why this is stricter than the
        # blanket ban it replaces, and
        # test_boot_status_guard_rejects_a_boot_status_only_trigger for the
        # proof that it still rejects the unsafe shape.
        self.assertEqual(
            [], boot_status_gate_violations(self.code),
            "BOOT_STATUS is stale by construction and must not gate bring-up "
            "unless conjoined with a live liveness signal")
        self.assertLess(decision, boot_call)
        # The only poll for it lives in the controller start, downstream.
        self.assertIn("NTASI_ANS_REG_BOOT_STATUS", self.controller_source)

    def test_the_reset_is_probed_on_both_sides_not_assumed(self):
        """'BOOT_STATUS says OK before AND after the reset' fits two opposite
        diagnoses -- an inert reset, or a register the reset does not clear --
        and one register sampled once separates neither."""
        self.assertIn("SampleAnsProbe(Adapter, &Adapter->EntryProbe);",
                      self.code)
        self.assertIn("SampleAnsProbe(Adapter, &Adapter->AfterResetProbe);",
                      self.code)
        body = self.code[self.code.index("StartHardware(\n"):]
        after = body.index("SampleAnsProbe(Adapter, &Adapter->AfterResetProbe)")
        deassert = body.index("Ans2ResetDeassert(Adapter, &pmgrResetOps")
        release = body.index("Adapter->RtkitBootAttempts = 1;")
        self.assertLess(deassert, after,
                        "the second sample must follow the deassert")
        self.assertLess(after, release,
                        "and precede the run-bit write, or the delta would "
                        "include this driver starting the core")
        self.assertIn("Adapter->AnsResetEffectMask =", self.code)
        self.assertIn("APPLE_NVME_ANS_PROBE_FLAG_RESET_RAN", self.code)

    def test_the_unwind_records_that_it_cleared_the_run_bit(self):
        """An EL2 probe read CPU_CONTROL == 0 after a start whose own record
        said it wrote and read back 0x10.  The unwind is what cleared it (as
        apple.c:1093 does) and the record must say so, or the two readings
        cost another investigation cycle."""
        body = self.code[self.code.index("StartHardware(\n"):]
        stop = body.index("ntasi_asc_cpu_stop(&Adapter->Asc);")
        tail = body[stop:stop + 1200]
        self.assertIn("APPLE_NVME_RELEASE_FLAG_UNWIND_STOPPED_CPU", tail)
        self.assertIn("asc_cpu_control_after_unwind", tail)
        self.assertIn("asc_cpu_status_after_unwind", tail)

    def test_the_release_is_measured_not_inferred(self):
        """A core that accepts the run bit and never executes has three
        explanations -- lost write, inert core, ran-and-stopped -- and one
        post-mortem sample separates none of them."""
        core = (SOURCE.parents[1] /
                "AppleRtkit/AppleRtkitRuntimeCore.c").read_text(encoding="utf-8")
        boot = core[core.index("rtkit_runtime_boot_internal(\n"):]
        boot = boot[:boot.index("\nint ntasi_rtkit_runtime_boot(")]
        # Readback proves the write took.
        self.assertIn("runtime->cpu_control_readback", boot)
        self.assertIn("runtime->cpu_status_before_start", boot)
        self.assertIn("runtime->cpu_status_after_start", boot)
        # A bounded watch separates 'never moved' from 'moved then stopped'.
        self.assertIn("NTASI_RTKIT_CPU_STATUS_WATCH_POLLS", boot)
        self.assertIn("runtime->cpu_status_change_polls = watch + 1u;", boot)
        # The watch is bounded, never a spin. Matched whitespace-tolerantly:
        # the loop moved one level deeper when the release became conditional
        # on the boot mode (the wake path must not touch CPU_CONTROL at all),
        # and a contract guard must pin the BOUND, not the line breaks.
        self.assertRegex(
            boot,
            r"for \(watch = 0; watch <\s+"
            r"NTASI_RTKIT_CPU_STATUS_WATCH_POLLS;\s+\+\+watch\)")
        for flag in ("APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK",
                     "APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED",
                     "APPLE_NVME_RELEASE_FLAG_SETTLE_RAN"):
            self.assertIn(flag, self.source)

    def test_the_domain_settle_is_bounded_and_published(self):
        """PS_ACTUAL reaching PS_TARGET is the property both references poll
        for (m1n1 pmgr_set_mode, Linux apple_pmgr_ps_set). 'Already settled',
        'settled after N us' and 'never settled' must be three readings."""
        deassert = self.code[self.code.index("Ans2ResetDeassert(\n"):]
        deassert = deassert[:deassert.index("\n}\n")]
        self.assertIn("APPLE_NVME_PMGR_SETTLE_POLLS", deassert)
        self.assertIn("NTASI_ANS_PMGR_ACTUAL_MASK", deassert)
        self.assertIn("NTASI_ANS_PMGR_TARGET_MASK", deassert)
        self.assertIn("Adapter->Ans2SettlePolls", deassert)
        self.assertIn("Adapter->Ans2WordSettled", deassert)
        # And the decisive sample is taken at the run-bit release.
        body = self.code[self.code.index("StartHardware(\n"):]
        release = body.index("Adapter->RtkitBootAttempts = 1;")
        self.assertIn("Adapter->Ans2WordAtBoot", body[:release])
        self.assertIn("PmgrResetWordUsable(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2)",
                      body[:release])

    def test_driver_version_moves_with_the_binary(self):
        """dism silently ignores a redeploy whose DriverVer did not increase,
        so the INF version and the DriverEntry banner must be bumped together
        -- the banner is the only on-hardware proof of which image booted."""
        match = re.search(r"^DriverVer\s*=\s*[\d/]+,([\d.]+)\s*$",
                          self.inf, re.MULTILINE)
        self.assertIsNotNone(match)
        version = match.group(1)
        self.assertIn(f'DriverVer={version}\\n"', self.source)
        self.assertGreaterEqual(
            tuple(int(part) for part in version.split(".")), (0, 7, 0, 0)
        )

    def test_pmgr_addresses_are_validated_before_any_write(self):
        """A wrong PMGR block base aliases always-on DRAM controller
        power-state words (pmgr+0x1a0/0x1a8 are ps_dcs_09/ps_dcs_10), so the
        driver must positively identify every PMGR word before writing it."""
        # Indexed in the comment-stripped view: the MMIO-gate commentary near
        # the accessors names ntasi_ans_pmgr_power_on_sequence() long before
        # either CALL SITE, and matching prose would invert the comparison.
        # This is the documented hazard _strip_comments exists for.
        validate = self.code.index("ntasi_ans_pmgr_validate_layout(")
        sequence = self.code.index("ntasi_ans_pmgr_power_on_sequence(")
        self.assertLess(validate, sequence)
        # The expected block base is the pmgr_east base, not the pmgr base.
        self.assertIn(
            "#define NTASI_ANS_PMGR_T602X_EAST_BASE      UINT64_C(0x290280000)",
            self.core_header,
        )
        self.assertIn("NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK", self.core_source)
        # Physical addresses must be retained for that validation.
        self.assertIn("Adapter->PmgrPowerPhysical[step->domain]", self.source)

    def test_pmgr_power_on_is_a_noop_when_domain_already_active(self):
        """All four ANS domains are already ACTIVE from iBoot on J414s, so the
        common path must issue no writes and must report that distinctly."""
        self.assertIn(
            "NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE", self.core_header
        )
        self.assertIn(
            "ntasi_ans_pmgr_is_steady_active", self.core_source
        )
        self.assertRegex(
            self.core_source,
            re.compile(
                r"current\s*=\s*ops->read32\(opaque\);\s*"
                r"if\s*\(ntasi_ans_pmgr_is_steady_active\(current\)\)\s*"
                r"return\s+NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE;",
                re.DOTALL,
            ),
        )

    def test_bringup_diagnostics_use_error_level_dbgprintex(self):
        """Component masks read 0 on this hardware and Kd_WIN2000_Mask
        defaults to 1, so only DPFLTR_ERROR_LEVEL reaches the circular
        buffer; KdPrintEx would compile away without DBG."""
        self.assertIn(
            "DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL", self.source
        )
        # No actual KdPrintEx *call* (the identifier appears in a comment
        # explaining why it is avoided, which is fine).
        self.assertNotRegex(self.source, re.compile(r"KdPrintEx\s*\(\("))
        # The fatal start-failure line must not rely on StorPortDebugPrint.
        fail_index = self.source.index("FATAL hardware start failed")
        self.assertIn(
            "ANS_LOG",
            self.source[self.source.rindex("\n", 0, fail_index) - 200:
                        fail_index],
        )

    def test_linux_power_and_reset_reinit_order_precedes_doorbells(self):
        # Per-domain ordering now lives in ntasi_ans_pmgr_power_sequence[] and
        # is executed by ntasi_ans_pmgr_power_on_sequence(); the exact domain
        # order is pinned by drivers/AppleNvme/tests/AppleNvmeCoreTests.c
        # (test_pmgr_sequence_order_is_pinned / _executes_in_table_order).
        # What this test still guards is the *driver-level* ordering: the whole
        # power-on sequence precedes SART/ASC/RTKit/NVMe MMIO, and the ANS2
        # reset brackets apple_rtkit_reinit().
        # Comments are stripped first: this file DISCUSSES several of these
        # functions by name, and a prose mention would be located before the
        # call it describes.
        # Scoped to StartHardware's body: the reset primitives now live in
        # Ans2ResetAssert/Ans2ResetDeassert, which are DEFINED near the top of
        # the file, so a whole-file index would find the definition rather than
        # the call and read the order backwards.
        # SCOPED TO THE COLD PATH. ADOPT is a third bring-up shape that
        # legitimately performs no reset -- it inherits a coprocessor that is
        # already executing -- so it is excised before the ordering is read.
        # Asserting this globally would demand a reset from a path whose whole
        # purpose is not to perform one. See
        # test_cold_path_order_rejects_a_broken_reset_bracket for the proof
        # that the scoped check still catches a genuinely broken cold path.
        cold = cold_path_body(self.code)
        # The excision must actually have happened; if the ADOPT branch is ever
        # renamed this test would otherwise silently go back to reading it.
        self.assertNotIn("AppleNvmeRtkitPathAdoptLive", cold)
        self.assertEqual([], cold_path_order_violations(self.code))
        self.assertIn("StorPortLogSystemEvent(Adapter", self.source)

    def test_read_capacity_reports_the_namespaces_own_geometry(self):
        """Both READ_CAPACITY forms must report the measured block size and
        capacity. See read_capacity_violations() for why a constant here would
        misplace every partition by a factor of eight."""
        self.assertEqual([], read_capacity_violations(self.code))

    def test_read_capacity_guard_rejects_a_hard_coded_block_size(self):
        """The negative half of the above.

        AppleNvme.c is Storport-dependent and cannot be host-compiled, so this
        contract is enforced on the source text. That makes it MORE important,
        not less, to demonstrate that the enforcement actually rejects the
        defect it names -- a source-level check that has only ever passed is
        indistinguishable from a comment.
        """
        cases = [
            ("READ_CAPACITY(10) block size replaced by a literal 512",
             "PutBe32(response + 4, Adapter->BlockDevice.media.block_size);",
             "PutBe32(response + 4, 512);",
             "READ_CAPACITY(10) does not report media.block_size"),
            ("READ_CAPACITY(16) block size replaced by a literal 4096",
             "PutBe32(response + 8, Adapter->BlockDevice.media.block_size);",
             "PutBe32(response + 8, 4096);",
             "READ_CAPACITY(16) does not report media.block_size"),
            ("READ_CAPACITY(10) capacity no longer saturates",
             "PutBe32(response, lastLba > MAXULONG ? MAXULONG : (ULONG)lastLba);",
             "PutBe32(response, (ULONG)lastLba);",
             "does not saturate at MAXULONG"),
            ("READ_CAPACITY(16) truncates the last LBA to 32 bits",
             "PutBe64(response, lastLba);",
             "PutBe32(response, (ULONG)lastLba);",
             "does not report a 64-bit last LBA"),
            ("SERVICE_ACTION_IN16 answers without checking the service action",
             "if ((Srb->Cdb[1] & 0x1fu) != SCSI_READ_CAPACITY_16_SA) {",
             "if (0) {",
             "does not validate the service action field"),
        ]
        for name, find, repl, expected in cases:
            with self.subTest(name):
                self.assertEqual(
                    1, self.code.count(find),
                    "anchor for %r matched %d times; update the mutation "
                    "rather than letting it pass vacuously"
                    % (name, self.code.count(find)))
                violations = read_capacity_violations(
                    self.code.replace(find, repl, 1))
                self.assertTrue(violations, "%s was ACCEPTED" % name)
                self.assertTrue(
                    any(expected in v for v in violations),
                    "%s was rejected, but for the wrong reason: %r"
                    % (name, violations))

    def test_boot_status_guard_rejects_a_boot_status_only_trigger(self):
        """The negative half of
        test_boot_status_is_a_post_condition_never_a_path_selector.

        A contract that has only ever been seen to pass is not a guard. This
        builds the exact unsafe variant -- ADOPT triggered on the stale
        BOOT_STATUS register ALONE, with no live liveness signal -- and
        requires the same function that guards the tree to reject it.
        """
        mutant, count = re.subn(
            r"if \(Adapter->AscWarmPath &&\s*\n\s*"
            r"Adapter->EntryNvmeBootStatus == NTASI_ANS_BOOT_STATUS_OK\)",
            "if (Adapter->EntryNvmeBootStatus == NTASI_ANS_BOOT_STATUS_OK)",
            self.code, count=1)
        self.assertEqual(
            1, count,
            "the ADOPT trigger changed shape; this mutation no longer builds "
            "the variant it is meant to reject, so update it rather than "
            "letting it pass vacuously")
        self.assertNotEqual(self.code, mutant)
        violations = boot_status_gate_violations(mutant)
        self.assertTrue(
            violations,
            "a BOOT_STATUS-only ADOPT trigger was ACCEPTED -- the guard does "
            "not protect the property it claims to")
        self.assertIn("EntryNvmeBootStatus", violations[0])
        self.assertNotIn("AscWarmPath", violations[0])

    def test_boot_status_guard_still_permits_a_non_gating_mention(self):
        """BOOT_STATUS is logged and stored in telemetry, which must stay
        legal: the contract is about gating, not about mentioning. Without
        this, the obvious way to satisfy the guard would be to stop recording
        the value, which would cost us the diagnostic and buy no safety."""
        self.assertIn("NTASI_ANS_BOOT_STATUS_OK", self.code)
        body = self.code[self.code.index("StartHardware(\n"):]
        region = body[:body.index("ntasi_rtkit_runtime_boot(&Adapter->Rtkit)")]
        mentions = len(re.findall(r"NTASI_ANS_BOOT_STATUS_OK", region))
        gating = sum(
            1 for m in re.finditer(r"NTASI_ANS_BOOT_STATUS_OK", region)
            if _enclosing_condition(region, m.start()) is not None)
        self.assertGreater(mentions, gating,
                           "expected at least one non-gating mention")

    def test_cold_path_order_rejects_a_broken_reset_bracket(self):
        """The negative half of
        test_linux_power_and_reset_reinit_order_precedes_doorbells.

        Scoping a check to a narrower region is exactly how a check quietly
        stops checking, so each mutation below breaks one link of the cold-path
        chain and must be caught -- and caught on the RIGHT link, not merely
        rejected for some other reason.
        """
        # 1. the cold path loses its reset assert, so the first assert found is
        #    the retry path's, which runs after RTKit init.
        no_assert = self.code.replace(
            "Ans2ResetAssert(Adapter", "Ans2ResetAssertGone(Adapter", 1)
        self.assertNotEqual(self.code, no_assert)
        violations = cold_path_order_violations(no_assert)
        self.assertTrue(violations, "a cold path with no reset assert was accepted")
        self.assertIn("ANS2 reset assert must precede RTKit init", violations[0])

        # 2. a doorbell-issuing controller start is hoisted ahead of the RTKit
        #    boot that must precede it.
        start_hardware = self.code.index("StartHardware(\n")
        early_start = (
            self.code[:start_hardware]
            + self.code[start_hardware:].replace(
                "status = ntasi_sart_runtime_init(",
                "status = ntasi_ans_controller_start_variant(NULL);\n"
                "    status = ntasi_sart_runtime_init(",
                1,
            )
        )
        self.assertNotEqual(self.code, early_start)
        violations = cold_path_order_violations(early_start)
        self.assertTrue(violations, "a hoisted controller start was accepted")
        self.assertIn("RTKit boot must precede NVMe controller start",
                      violations[0])

        # 3. removing a step entirely must be reported, not silently skipped.
        gone = self.code.replace(
            "ntasi_ans_pmgr_power_on_sequence(",
            "ntasi_ans_pmgr_power_on_sequence_gone(", 1)
        violations = cold_path_order_violations(gone)
        self.assertTrue(violations)
        self.assertIn("absent from the cold path", violations[0])

        # The core table itself must stay in dependency order: APCIE_ST_SYS has
        # both APCIE_ST and ANS2 as parents, APCIE_ST1_SYS has APCIE_ST_SYS.
        order = [
            self.core_source.index(f"{{NTASI_ANS_PMGR_DOMAIN_{name},")
            for name in ("APCIE_ST", "ANS2", "APCIE_ST_SYS", "APCIE_ST1_SYS")
        ]
        self.assertEqual(order, sorted(order))

    def test_controller_uses_linux_two_step_cap_cc_enable(self):
        source = self.controller_source
        initial_cap = source.index("NTASI_ANS_SUBSTAGE_CAP_INITIAL_READ")
        config_write = source.index("NTASI_ANS_SUBSTAGE_CC_CONFIG_WRITE")
        cap_reread = source.index("NTASI_ANS_SUBSTAGE_CAP_REREAD")
        enable_write = source.index("NTASI_ANS_SUBSTAGE_CC_ENABLE_WRITE")
        ready_wait = source.index("NTASI_ANS_SUBSTAGE_CC_READY_WAIT")
        self.assertLess(initial_cap, config_write)
        self.assertLess(config_write, cap_reread)
        self.assertLess(cap_reread, enable_write)
        self.assertLess(enable_write, ready_wait)
        self.assertIn(
            "write32(controller, NTASI_ANS_REG_CC, ntasi_ans_cc_config());",
            source,
        )
        self.assertIn("ntasi_ans_cc_config() | NTASI_ANS_CC_EN", source)

    def test_failure_telemetry_is_logged_before_teardown(self):
        log = self.source.index("LogStartFailureTelemetry(Adapter, stageCode, status);")
        # Anchor on the teardown call itself rather than its exact indentation:
        # the unwind is wrapped in an MMIO-safety gate (PmgrDomainsActive), so
        # the surrounding braces and leading whitespace are not invariants.
        # What must hold is that telemetry is captured before anything is torn
        # down, and that the teardown is still guarded by Controller.enabled.
        stop = self.source.index(
            "ntasi_ans_controller_stop(&Adapter->Controller)",
            log,
        )
        self.assertLess(log, stop)
        self.assertIn("if (Adapter->Controller.enabled)", self.source)
        # The unwind must not run when the power domains were never proved
        # good: reading ASC/SART/NVMe MMIO on a gated domain stalls the fabric
        # and costs the whole boot with no evidence.
        gate = self.source.index("if (Adapter->PmgrDomainsActive) {", log)
        self.assertLess(gate, stop)
        for token in (
            "common.substage",
            "common.opcode",
            "common.cq_head",
            "common.cq_phase",
            "common.asc_a2i_control",
            "common.pmgr_apcie_st1_sys",
            "registers.boot_status",
            "Controller.last_sqe",
            "Controller.last_tcb",
            "Controller.last_cqe",
        ):
            self.assertIn(token, self.source)

    def test_a_running_coprocessor_is_never_hard_stopped_without_a_reset(self):
        """SUPERSEDES test_stale_ans_coprocessor_is_stopped_before_rtkit_boot,
        which pinned the defect.

        An unconditional ASC cold stop before RTKit boot is a shape that
        appears in NEITHER reference.  Linux branches on the run bit
        (drivers/nvme/host/apple.c:1100): running -> apple_rtkit_wake(), which
        never writes CPU_CONTROL (rtkit.c:920-941); halted -> reset, then
        writel(RUN).  m1n1's rtkit_boot_internal() (src/rtkit.c:677-683) calls
        asc_cpu_start() -- a set32 that is a no-op on a live IOP -- and sends
        SET_IOP_PWR_STATE(INIT) to wake it; it never clears the bit first.

        Clearing the run bit is a ONE-WAY DOOR without the ps_ans2 reset, so
        doing it unconditionally converted a recoverable warm coprocessor into
        an unrecoverable halted one."""
        self.assertIn(
            "#define APPLE_NVME_ASC_STOP_SETTLE_POLLS 1000u",
            (SOURCE.parent / "AppleNvme.h").read_text(encoding="utf-8"),
        )
        self.assertIn("StorPortStallExecution(1);", self.source)
        body = self.code[self.code.index("StartHardware(\n"):]
        # The warm/cold decision is made from the live run bit, and recorded.
        self.assertIn(
            "Adapter->AscWarmPath = (BOOLEAN)ntasi_asc_cpu_running(&Adapter->Asc);",
            body)
        # Every stop inside bring-up is paired with an available reset: either
        # the cold path (nothing was running) or the warm-boot fallback, which
        # is itself gated on ans2ResetAvailable.
        index = 0
        stops = 0
        while True:
            index = body.find("ntasi_asc_cpu_stop_bounded(", index)
            if index < 0:
                break
            stops += 1
            self.assertIn("ans2ResetAvailable", body[max(0, index - 1200):index])
            index += 1
        self.assertEqual(stops, 1,
                         "the only bring-up stop is the warm-boot fallback")
        # The first attempt never touches the run bit on a live coprocessor.
        first_boot = body.index("Adapter->RtkitBootAttempts = 1;")
        self.assertNotIn("ntasi_asc_cpu_stop", body[:first_boot])
        # And the unwind must not slam the door either.
        self.assertIn("!Adapter->AscWarmPath || ans2ResetAvailable", body)

    def test_the_bringup_shape_is_recorded_for_the_next_capture(self):
        """A -22 that cannot say which shape produced it is what cost the
        previous diagnosis cycle.  The record must name the path, the attempt
        count, the reset outcome, and -- decisively -- CPU_STATUS, which is the
        only register that says whether the core EXECUTED, as opposed to
        whether this driver asked it to."""
        header = (SOURCE.parent / "AppleNvmeTelemetry.h").read_text(
            encoding="utf-8")
        for field in ("asc_cpu_status", "asc_cpu_status_entry",
                      "asc_a2i_control_entry", "pmgr_ans2_reset_status",
                      "pmgr_ans2_word_before", "pmgr_ans2_word_after",
                      "rtkit_boot_attempts", "rtkit_boot_path",
                      "rtkit_first_status", "rtkit_first_boot_step",
                      "rtkit_ap_power_acked"):
            self.assertIn(field, header)
            self.assertIn(field, self.source)
        for flag in ("APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED",
                     "APPLE_NVME_START_FLAG_ANS2_RESET_PERFORMED",
                     "APPLE_NVME_START_FLAG_ASC_WARM_PATH"):
            self.assertIn(flag, header)
            self.assertIn(flag, self.source)
        # CPU_STATUS is published, never branched on: its bit encoding is not
        # verified on this silicon, and a boot that gated on it would fail
        # closed on hardware whose bits differ.
        asc = (SOURCE.parents[1] / "AppleRtkit/AppleAscCore.h").read_text(
            encoding="utf-8")
        self.assertIn("#define NTASI_ASC_CPU_STATUS 0x0048u", asc)
        core = (SOURCE.parents[1] /
                "AppleRtkit/AppleRtkitRuntimeCore.c").read_text(encoding="utf-8")
        self.assertNotIn("NTASI_ASC_CPU_STATUS", core)

    def test_crash_dump_uses_the_reserved_dump_region_not_a_live_allocation(self):
        """The dump copy runs above PASSIVE_LEVEL and has no normal common
        buffer.  The live copy must reserve the region and the dump copy must
        consume exactly that region without asking StorPort to allocate."""
        header = (SOURCE.parent / "AppleNvme.h").read_text(encoding="utf-8")
        self.assertIn(
            "#define APPLE_NVME_DUMP_POOL_SIZE       (256u * 1024u)",
            header,
        )
        find = self.code[self.code.index("AppleNvmeHwFindAdapter("):]
        find = find[:find.index("AppleNvmeHwInitialize(")]
        self.assertIn(
            "ConfigInfo->RequestedDumpBufferSize = APPLE_NVME_DUMP_POOL_SIZE;",
            find,
        )
        # HwFindAdapter now has several `if (crashDumpMode)` blocks (dump
        # policy, fence, hiber context); the pool split is the one whose
        # branch assigns adapter->Pool.Base from DumpRegion.
        crash = find[find.rindex(
            "if (crashDumpMode) {", 0,
            find.index("adapter->Pool.Base = ConfigInfo->DumpRegion."
                       "VirtualBase;")):]
        normal = crash[crash.index("} else {"):]
        crash = crash[:crash.index("} else {")]
        self.assertIn("ConfigInfo->DumpRegion.VirtualBase", crash)
        self.assertIn("ConfigInfo->DumpRegion.PhysicalBase", crash)
        self.assertIn("ConfigInfo->DumpRegion.Length", crash)
        self.assertNotIn("StorPortGetUncachedExtension", crash)
        self.assertNotIn("StorPortGetPhysicalAddress", crash)
        self.assertIn("StorPortGetUncachedExtension", normal)
        self.assertIn("StorPortGetPhysicalAddress", normal)
        self.assertIn(
            "physical = ConfigInfo->DumpRegion.PhysicalBase;", crash
        )
        self.assertIn("dumpMode == DUMP_MODE_MARK_MEMORY", find)
        self.assertIn("StorPortMarkDumpMemory(", find)

    def test_crash_dump_is_ready_synchronously_before_hwinitialize_returns(self):
        initialize = self.code[self.code.index("AppleNvmeHwInitialize("):]
        initialize = initialize[:initialize.index(
            "AppleNvmeHwPassiveInitialize(", 1)]
        crash = initialize.index("if (adapter->CrashDumpMode)")
        start = initialize.index("return StartCrashDumpHardware(adapter)")
        passive = initialize.index("StorPortEnablePassiveInitialization(")
        self.assertLess(crash, start)
        self.assertLess(start, passive)

    def test_crash_dump_bringup_contains_only_dump_safe_dependencies(self):
        dump = self.code[self.code.index("StartCrashDumpHardware("):]
        dump = dump[:dump.index("\nstatic BOOLEAN\nStartHardware(")]
        for required in (
            "AllocateControllerMemory(Adapter)",
            "ntasi_sart_runtime_init(",
            "DumpRegionAlreadyPermitted(Adapter)",
            "ntasi_sart_runtime_add(",
            "ntasi_asc_cpu_running(&Adapter->Asc)",
            "ntasi_ans_controller_start_variant(",
            "ntasi_ans_block_identify(",
            "Adapter->HardwareReady = TRUE",
        ):
            self.assertIn(required, dump)
        for forbidden in (
            "MmMapIoSpace",
            "StorPortGetUncachedExtension",
            "StorPortEnablePassiveInitialization",
            "PublishStartTelemetry",
            "ntasi_rtkit_runtime_boot",
            "AllocateRtkitShared",
        ):
            self.assertNotIn(forbidden, dump)
        # .service is DumpNvmeService, not NULL: dump I/O has no interrupts,
        # so the controller needs a bounded real-time poller that also
        # services inbound RTKit syslog/IOReport (NAND SLC flush budget).
        # It performs MMIO polling and StorPortStallExecution only -- no
        # allocation, no boot, no IRQL sleep -- which is what "dump-safe"
        # means here.  .synchronize stays NULL because no interrupt
        # synchronization exists in polled dump I/O.
        self.assertRegex(dump, r"\.service\s*=\s*DumpNvmeService")
        self.assertRegex(dump, r"\.synchronize\s*=\s*NULL")

    def test_crash_dump_skips_normal_irql_and_reset_paths(self):
        mapping = self.code[self.code.index("MapResources("):]
        mapping = mapping[:mapping.index("UnmapResources(")]
        skip = mapping.index("if (Adapter->CrashDumpMode)")
        derive = mapping.index("MmMapIoSpace")
        validate = mapping.index("ValidateApertures:")
        self.assertLess(skip, derive)
        self.assertLess(derive, validate)
        self.assertIn("goto ValidateApertures;", mapping[skip:derive])

        reset = self.code[self.code.index("AppleNvmeHwResetBus("):]
        reset = reset[:reset.index("AppleNvmeHwAdapterControl(")]
        self.assertRegex(
            reset,
            r"if \(adapter->DumpMode != 0\)\s*return TRUE;",
        )
        interrupt = self.code[self.code.index("AppleNvmeHwInterrupt("):]
        interrupt = interrupt[:interrupt.index("AppleNvmeHwResetBus(")]
        self.assertRegex(
            interrupt,
            r"if \(adapter != NULL && adapter->DumpMode != 0\)\s*"
            r"return FALSE;",
        )


if __name__ == "__main__":
    unittest.main()
