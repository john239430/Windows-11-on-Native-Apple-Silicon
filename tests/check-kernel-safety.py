#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ARM64 kernel-safety guard for Aurora Silicon drivers.

WHY A GUARD AND NOT A REVIEW RULE

Every rule below describes something that compiles, links, loads, and then
fails on hardware -- or worse, works until HVCI is enabled. None of them is
caught by the compiler, and all of them are one careless call site away.

WHAT IT CANNOT DO, AND WHAT COVERS THAT

A source scan sees only the code we write. Allocations made inside WDK header
inlines are invisible to it. Those are covered by
`ExInitializeDriverRuntime(DrvRtPoolNxOptIn)` in DriverEntry, which is the
runtime half of the same property -- task #10's finding. The two are
complementary, not redundant: the guard secures the code we write, the runtime
call secures the code we compile against but do not write. A driver listed
here is required to have both.

A NOTE ON THE MmMapIoSpaceEx RULE

The rule is "an explicit non-executable protection", NOT "exactly
PAGE_READWRITE|PAGE_NOCACHE". Requiring that literal pair would reject two
correct mappings in AppleDisplay: the DART root is deliberately mapped
PAGE_READONLY (it is never written through that view), and the inherited
framebuffer is PAGE_WRITECOMBINE (it is a scanout buffer; NOCACHE would make
every present crawl). Both are non-executable, which is the property that
matters. A guard that forces a wrong constant to satisfy itself is worse than
no guard.

Run directly, or via `python3 -m unittest tests.check_kernel_safety`.
"""

from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]

# Drivers held to these rules. Additive by design: another workstream adding
# its own directory here should not have to touch anything else.
GUARDED_DRIVERS = (
    "drivers/AppleDisplay",
    "drivers/AppleDcp",
    "drivers/AppleMesaBio",
    "drivers/AppleSepAttest",
)

# Drivers additionally required to make the runtime NX opt-in call. Only
# drivers with their own DriverEntry belong here.
REQUIRE_POOL_NX_RUNTIME = {
    "drivers/AppleDisplay": "AppleDisplay.c",
    "drivers/AppleMesaBio": "AppleMesaBio.c",
    "drivers/AppleSepAttest": "AppleSepAttest.c",
}


def strip_comments_and_strings(text: str) -> str:
    """Remove C comments and string/char literals.

    Without this the guard trips on its own documentation: several of these
    files explain in prose exactly which APIs are forbidden, and a guard that
    punishes you for naming the thing you are banning trains people to stop
    documenting it.
    """
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
            out.append(" ")
        elif c == "/" and nxt == "/":
            end = text.find("\n", i)
            i = n if end < 0 else end
            out.append(" ")
        elif c in "\"'":
            quote = c
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            out.append(" ")
        else:
            out.append(c)
            i += 1
    return "".join(out)


# (name, compiled pattern, why it is banned)
BANNED = (
    (
        "legacy pool allocator",
        re.compile(r"\bExAllocatePool(WithTag|WithQuota|WithQuotaTag|WithTagPriority)?\s*\("),
        "predates NX-by-default; use ExAllocatePool2 with an explicit POOL_FLAG_*",
    ),
    (
        "executable MMIO mapping",
        re.compile(r"\bMmMapIoSpace\s*\("),
        "maps RWX on ARM64; use MmMapIoSpaceEx with an explicit protection",
    ),
    (
        "executable pool type",
        re.compile(r"\bNonPagedPool\b(?!Nx)"),
        "executable pool; use NonPagedPoolNx or POOL_FLAG_NON_PAGED",
    ),
    (
        "contiguous allocator without NX",
        re.compile(r"\bMmAllocateContiguousMemory\s*\("),
        "no cache/protection control; use MmAllocateContiguousMemorySpecifyCacheNode",
    ),
    (
        "mandatory out-pointer passed as NULL",
        re.compile(r"\bKeQueryInterruptTimePrecise\s*\(\s*(NULL|0|nullptr)\s*\)"),
        "QpcTimeStamp is _Out_, not optional: the kernel writes through it; "
        "pass the address of a ULONG64",
    ),
)

MAP_IO_CALL = re.compile(r"\bMmMapIoSpaceEx\s*\((.*?)\)", re.S)


def source_files(driver: str) -> list[Path]:
    root = REPO / driver
    return sorted(p for p in root.rglob("*") if p.suffix in (".c", ".h") and "tests" not in p.parts)


def scan_text(text: str) -> list[str]:
    """Return a list of violation descriptions for one already-stripped file."""
    problems = []
    for name, pattern, why in BANNED:
        if pattern.search(text):
            problems.append(f"{name}: {why}")
    for args in MAP_IO_CALL.findall(text):
        # Third argument is the protection.
        parts = [a.strip() for a in args.split(",")]
        protection = parts[2] if len(parts) >= 3 else ""
        if not protection:
            problems.append("MmMapIoSpaceEx without a protection argument")
            continue
        if "PAGE_EXECUTE" in protection:
            problems.append(f"MmMapIoSpaceEx maps executable: {protection}")
        elif not ("PAGE_READWRITE" in protection or "PAGE_READONLY" in protection):
            problems.append(
                f"MmMapIoSpaceEx protection is not an explicit non-executable "
                f"mapping: {protection}"
            )
    return problems


def scan_driver(driver: str) -> list[str]:
    failures = []
    for path in source_files(driver):
        stripped = strip_comments_and_strings(path.read_text(errors="replace"))
        for problem in scan_text(stripped):
            failures.append(f"{path.relative_to(REPO)}: {problem}")
    entry = REQUIRE_POOL_NX_RUNTIME.get(driver)
    if entry is not None:
        text = strip_comments_and_strings((REPO / driver / entry).read_text())
        if "ExInitializeDriverRuntime" not in text:
            failures.append(
                f"{driver}/{entry}: DriverEntry does not call "
                "ExInitializeDriverRuntime(DrvRtPoolNxOptIn); POOL_NX_OPTIN is "
                "inert without it, and it is the only thing covering "
                "allocations inside WDK header inlines"
            )
    return failures


GOOD_SOURCE = """
/* Documentation may name ExAllocatePoolWithTag and MmMapIoSpace freely. */
// So may a line comment mentioning NonPagedPool.
static const char *kNote = "MmMapIoSpace in a string literal is not a call";
void f(void) {
    void *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, 16, 'tset');
    void *a = MmMapIoSpaceEx(phys, len, PAGE_READWRITE | PAGE_NOCACHE);
    void *b = MmMapIoSpaceEx(phys, len, PAGE_READONLY | PAGE_NOCACHE);
    void *c = MmMapIoSpaceEx(phys, len, PAGE_READWRITE | PAGE_WRITECOMBINE);
}
"""

BAD_SOURCES = {
    "legacy pool": "void f(void){ ExAllocatePoolWithTag(NonPagedPoolNx,1,'t'); }",
    "plain mmio": "void f(void){ MmMapIoSpace(a,b,c); }",
    "executable pool type": "void f(void){ void*p=ExAllocatePool2(NonPagedPool,1,'t'); }",
    "contiguous": "void f(void){ MmAllocateContiguousMemory(1,m); }",
    "null precise time": "void f(void){ t = KeQueryInterruptTimePrecise(NULL); }",
    "exec mapping": "void f(void){ MmMapIoSpaceEx(a,b,PAGE_EXECUTE_READWRITE); }",
    "vague mapping": "void f(void){ MmMapIoSpaceEx(a,b,MmNonCached); }",
}


class KernelSafety(unittest.TestCase):
    def test_guard_fires_on_every_banned_pattern(self) -> None:
        # A guard nobody has seen fail is not a guard. Each bad input must be
        # rejected, and by the rule intended for it.
        for label, source in BAD_SOURCES.items():
            with self.subTest(label):
                problems = scan_text(strip_comments_and_strings(source))
                self.assertTrue(problems, f"{label} was not rejected")

    def test_guard_is_silent_on_compliant_source(self) -> None:
        # The other half: it must not fire on correct code, including code
        # whose comments and strings name the banned APIs.
        self.assertEqual(scan_text(strip_comments_and_strings(GOOD_SOURCE)), [])

    def test_comment_and_string_stripping(self) -> None:
        self.assertNotIn("secret", strip_comments_and_strings('/* secret */'))
        self.assertNotIn("secret", strip_comments_and_strings('// secret'))
        self.assertNotIn("secret", strip_comments_and_strings('"secret"'))
        # Escaped quotes must not end the literal early.
        self.assertNotIn("MmMapIoSpace", strip_comments_and_strings(r'"a\"MmMapIoSpace("'))
        # Real code either side of a comment survives.
        self.assertIn("keep", strip_comments_and_strings("keep /* drop */ keep"))

    def test_guarded_drivers_are_clean(self) -> None:
        failures = []
        for driver in GUARDED_DRIVERS:
            failures.extend(scan_driver(driver))
        self.assertEqual(failures, [], "\n".join(failures))


def main() -> int:
    failures = []
    for driver in GUARDED_DRIVERS:
        failures.extend(scan_driver(driver))
    for failure in failures:
        print(f"kernel-safety: {failure}", file=sys.stderr)
    if failures:
        return 1
    print(f"kernel-safety: {len(GUARDED_DRIVERS)} drivers clean")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
