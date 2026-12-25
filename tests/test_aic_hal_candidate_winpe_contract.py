#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host guards for the offline native-AIC HAL candidate deployment lane."""

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ACTION = REPO / "integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-install.cmd"
SHELL = REPO / "integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-winpeshl.ini"
BUILDER = REPO / "tools/build-j414s-aic-hal-candidate-winpe.sh"
PACKAGE_BUILDER = REPO / "tools/internal/driver/build-aic-hal-candidate-package.sh"
PACKAGE_CDF = REPO / "drivers/AicHal/HalExtAppleInterruptController.cdf"
PACKAGE_ACTION = REPO / "integration/hardware/m2-pro/ans-nvme/make-aic-hal-catalog.cmd"

CANDIDATE_SHA = (
    "0881a475fa0ed3bd74166ba63f479dcbc0f7c702563bbea688ef8cbbd0bb5083"
)
EXPECTED_CURRENT_SHA = (
    "dde98eab33f81acdecaabe0be9a5a1ebdbf99b28e0ca5784fe43908f96b23655"
)
BASELINE_SHA = (
    "1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35"
)
READGATE_SHA = (
    "0d8d978010c6d66260c1b464975e902781082c15146468a30bf3736ba620f73f"
)
PACKAGE_INF_SHA = (
    "6a6f17c60aecde1788bb676b1984145149a694ffec450e83e892239d9d43cbdf"
)
PACKAGE_CAT_SHA = (
    "2aa4668fda5710ee1a530a568b4d3cef39b1d0af7c9d42c8c88a6d0fe0d618ea"
)


class AicHalCandidateWinpeContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.action = ACTION.read_text(encoding="utf-8")
        cls.shell = SHELL.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")
        cls.package_builder = PACKAGE_BUILDER.read_text(encoding="utf-8")
        cls.package_cdf = PACKAGE_CDF.read_text(encoding="utf-8")
        cls.package_action = PACKAGE_ACTION.read_text(encoding="utf-8")

    def test_image_pinned_payloads_and_target_state_are_guarded_before_copy(self):
        self.assertIn(CANDIDATE_SHA, self.action)
        self.assertIn(EXPECTED_CURRENT_SHA, self.action)
        self.assertIn(BASELINE_SHA, self.action)
        payload = self.action.index("AURORA_AIC_CANDIDATE_PAYLOADS")
        target = self.action.index("AURORA_AIC_CANDIDATE_TARGET_CONFIRMED")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        self.assertLess(payload, target)
        self.assertLess(target, copy)
        self.assertIn(
            'call :hash_file "!TARGET!" "!EXPECTED_CURRENT_SHA!"',
            self.action[:copy],
        )
        self.assertIn(
            'call :hash_file "!TARGET!" "!CANDIDATE_SHA!"',
            self.action[:copy],
        )
        self.assertIn(
            'call :hash_file "!TARGET!" "!BASELINE_SHA!"',
            self.action[:copy],
        )
        self.assertIn(
            'call :hash_file "!TARGET!" "!CANDIDATE_SHA!"',
            self.action[copy:],
        )
        self.assertNotIn(
            'call :hash_file "%STAGE%candidate', self.action[:copy]
        )
        self.assertIn("PAYLOADS image-pinned", self.action[:copy])

    def test_each_required_wim_file_has_an_exact_failure_marker(self):
        for role in (
            "candidate-hal",
            "package-hal",
            "package-inf",
            "package-cat",
            "package-tag",
            "rollback-hal",
            "read-gate",
            "candidate-tag",
            "nvme-tag",
            "nvme-inf",
            "nvme-sys",
            "nvme-cat",
            "root-cert",
            "intermediate-cert",
            "publisher-cert",
            "hal-publisher-cert",
        ):
            self.assertIn(f' {role}\n', self.action)
        self.assertIn("AURORA_AIC_CANDIDATE_ABORT missing=%~2", self.action)

    def test_all_selectable_control_sets_are_bound_before_success(self):
        binding = self.action.index("for %%S in (Current Default LastKnownGood)")
        success = self.action.index("AURORA_AIC_CANDIDATE_INSTALLED")
        self.assertLess(binding, success)
        self.assertIn(
            "Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008",
            self.action,
        )
        self.assertIn(
            "/d HalExtAppleInterruptController.dll /f", self.action
        )

    def test_failed_candidate_copy_restores_and_verifies_baseline(self):
        rollback = self.action[self.action.index(":rollback") :]
        rollback_copy = rollback.index('copy /y "!BASELINE!" "!TARGET!"')
        rollback_hash = rollback.index(
            'call :hash_file "!TARGET!" "!BASELINE_SHA!"'
        )
        self.assertLess(rollback_copy, rollback_hash)
        self.assertIn("use the separate v17 baseline recovery image", rollback)

    def test_action_never_reboots_or_changes_bcd(self):
        lowered = self.action.lower()
        self.assertNotIn("wpeutil", lowered)
        self.assertNotIn("shutdown.exe", lowered)
        self.assertNotIn("bcdedit", lowered)
        self.assertNotIn("cmd.exe /k", lowered)
        self.assertIn("AURORA_AIC_CANDIDATE_NO_BCD_CHANGES", self.action)

    def test_winpe_loads_nvme_and_only_optionally_serial_for_offline_access(self):
        self.assertIn('drvload.exe "%STAGE%package\\AppleNvme.inf"', self.action)
        # AppleSerial is a best-effort recovery aid for the read gate: it is
        # loaded only when staged, its result is emitted, and it is never a
        # gate for storage or target-identity work.
        self.assertIn('if exist "%STAGE%serial\\AppleSerial.inf"', self.action)
        self.assertIn('set "SERIAL_RESULT=!ERRORLEVEL!"', self.action)
        self.assertIn(
            "AURORA_AIC_CANDIDATE_SERIAL result=!SERIAL_RESULT!", self.action
        )
        self.assertNotIn("goto abort_serial", self.action)
        self.assertIn("aurora-readgate.exe\" --locate-windows", self.action)

    def test_external_commands_are_checked_before_any_later_command(self):
        checkpoints = (
            ('certutil.exe -addstore -f Root', 'if errorlevel 1 goto abort_cert_root'),
            ('certutil.exe -addstore -f CA', 'if errorlevel 1 goto abort_cert_intermediate'),
            (
                'certutil.exe -addstore -f TrustedPublisher',
                'if errorlevel 1 goto abort_cert_publisher',
            ),
            (
                'drvload.exe "%STAGE%package\\AppleNvme.inf"',
                'if errorlevel 1 goto abort_nvme',
            ),
            (
                'aurora-readgate.exe" --locate-windows',
                'if errorlevel 1 goto survey_fallback',
            ),
            (
                'aurora-readgate.exe" --survey',
                'if errorlevel 1 goto abort_survey',
            ),
        )
        for command, guard in checkpoints:
            start = self.action.index(command)
            end = self.action.index("\n", start) + 1
            self.assertEqual(guard, self.action[end:].splitlines()[0])

    def test_builder_pins_every_hardware_proven_input(self):
        for digest in (
            CANDIDATE_SHA,
            EXPECTED_CURRENT_SHA,
            BASELINE_SHA,
            READGATE_SHA,
            PACKAGE_INF_SHA,
            PACKAGE_CAT_SHA,
            "b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792",
            "9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e",
            "dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7",
        ):
            self.assertIn(digest, self.builder)
        self.assertIn("current_digest == $calculated_digest", self.builder)
        self.assertIn(
            "catalog_current_digest == $catalog_calculated_digest",
            self.builder,
        )
        self.assertIn('EXPECTED_CURRENT_SHA=$expected_current_sha256', self.builder)
        self.assertIn(
            "Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)",
            self.builder,
        )

    def test_builder_reads_every_critical_file_back_from_the_wim(self):
        for path in (
            "aic-hal-candidate-install.cmd",
            "NTASI-AIC-CANDIDATE.TAG",
            "candidate/HalExtAppleInterruptController.dll",
            "candidate-package/HalExtAppleInterruptController.dll",
            "candidate-package/HalExtAppleInterruptController.inf",
            "candidate-package/HalExtAppleInterruptController.cat",
            "candidate-package/NTASI-AIC-HAL-PACKAGE.TAG",
            "recovery/HalExtAppleInterruptController.dll",
            "recovery/HOLD",
            "readgate/aurora-readgate.exe",
        ):
            self.assertIn(path, self.builder)
        self.assertGreaterEqual(self.builder.count("cmp -s"), 10)
        self.assertIn("installer WIM readback is not canonical CRLF", self.builder)
        self.assertIn('b":require_file\\r\\n"', self.builder)

    def test_builder_reads_the_completed_gpt_fat_image_back(self):
        self.assertIn('hdiutil attach -readonly -nobrowse -plist "$ramdisk"', self.builder)
        self.assertIn('$ramdisk_mount/sources/boot.wim', self.builder)
        self.assertIn('$ramdisk_mount/efi/microsoft/boot/bcd', self.builder)
        self.assertIn('$ramdisk_mount/efi/microsoft/boot/bootmgfw.efi', self.builder)

    def test_shell_launches_the_guarded_action(self):
        self.assertIn("aic-hal-candidate-install.cmd", self.shell)
        self.assertIn("cmd.exe, /k ", self.shell)
        self.assertNotIn("cmd.exe, /c ", self.shell)
        self.assertNotIn("aic-hal-recovery.cmd", self.shell)

    def test_every_action_result_returns_to_the_outer_persistent_shell(self):
        self.assertIn("title AURORA_AIC_CANDIDATE_HOLD", self.action)
        self.assertIn("title AURORA_AIC_CANDIDATE_ABORT", self.action)

    def test_nvme_and_read_gate_failures_print_their_exact_evidence(self):
        self.assertIn("goto abort_nvme", self.action)
        self.assertIn('type "%OUT%\\drvload-nvme.txt"', self.action)
        # A locate-windows miss falls back to the read-only survey; gate.txt
        # is printed on both paths and a survey failure aborts with its own
        # evidence.
        self.assertIn("goto survey_fallback", self.action)
        self.assertIn("goto abort_survey", self.action)
        self.assertIn('type "%OUT%\\gate.txt"', self.action)
        self.assertIn('type "%OUT%\\survey.txt"', self.action)

    def test_candidate_state_still_services_the_authoritative_package(self):
        preimage = self.action.index('set "TARGET_STATE=preimage"')
        candidate = self.action.index('set "TARGET_STATE=candidate"')
        baseline = self.action.index('set "TARGET_STATE=baseline"')
        dism = self.action.index("/Add-Driver")
        staged = self.action.index("AURORA_AIC_CANDIDATE_DRIVERSTORE_READY")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        bind = self.action.index("AURORA_AIC_CANDIDATE_OSEDB_READY")
        for state in (preimage, candidate, baseline):
            self.assertLess(state, dism)
        self.assertLess(dism, staged)
        self.assertLess(staged, copy)
        self.assertLess(copy, bind)
        self.assertNotIn('if /I "!TARGET_STATE!"=="candidate"', self.action)

    def test_offline_dism_owns_driverstore_before_direct_copy(self):
        dism = self.action.index("/Add-Driver")
        staged = self.action.index("AURORA_AIC_CANDIDATE_DRIVERSTORE_READY")
        copy = self.action.index('copy /y "!CANDIDATE!" "!TARGET!"')
        self.assertLess(dism, staged)
        self.assertLess(staged, copy)
        self.assertNotIn("/ForceUnsigned", self.action)
        self.assertIn(
            'set "CANDIDATE_PACKAGE=%STAGE%candidate-package\\HalExtAppleInterruptController.inf"',
            self.action[:dism],
        )
        self.assertIn("STAGED_CANDIDATE_COUNT", self.action[dism:copy])

    def test_driverstore_restore_source_is_audited_and_persisted(self):
        self.assertIn("fsutil.exe hardlink list", self.action)
        self.assertIn("PendingFileRenameOperations", self.action)
        self.assertIn("Windows\\System32\\DriverStore\\FileRepository", self.action)
        self.assertIn('dir /s /b "!WINVOL!', self.action)
        self.assertNotIn('for /r "!WINVOL!', self.action)
        self.assertIn("AuroraAicDeployment", self.action)
        self.assertIn("dism-drivers-before.txt", self.action)
        self.assertIn("dism-drivers-after.txt", self.action)

    def test_unknown_target_prints_all_three_hash_attempts(self):
        abort = self.action[self.action.index(":abort_target_state") :]
        self.assertIn("hal-target-before.txt", abort)
        self.assertIn("hal-target-before-candidate.txt", abort)
        self.assertIn("hal-target-before-baseline.txt", abort)

    def test_hash_parser_ignores_certutil_null_resource_lines(self):
        helper = self.action[self.action.index(":hash_file") :]
        self.assertIn('find.exe /i "%~2" "%~3"', helper)
        self.assertNotIn("\nfindstr.exe ", helper)
        self.assertNotIn('set "HASH_ACTUAL=', helper)
        self.assertNotIn('for /f "tokens=1"', helper)

    def test_driverstore_catalog_covers_the_exact_inf_and_dll(self):
        self.assertIn("OSAttr:2:10.0_ARM64", self.package_cdf)
        self.assertIn(
            "<HASH>HalExtAppleInterruptController.inf=HalExtAppleInterruptController.inf",
            self.package_cdf,
        )
        self.assertIn(
            "<HASH>HalExtAppleInterruptController.dll=HalExtAppleInterruptController.dll",
            self.package_cdf,
        )
        self.assertIn("makecat.exe", self.package_action)

    def test_package_builder_uses_the_hal_extension_signer(self):
        self.assertIn(CANDIDATE_SHA, self.package_builder)
        self.assertIn("08/05/2026,1.0.0.6", self.package_builder)
        self.assertIn("OEM_HAL_Extension_Test_Cert_2017.pfx", self.package_builder)
        self.assertIn("-catalog", self.package_builder)
        self.assertIn("File is signed in catalog", self.package_builder)


if __name__ == "__main__":
    unittest.main()
