#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Static safety contract for the serial agent deployed by the supervisor."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
AGENT = ROOT / "tools" / "serial" / "aurora-agent.ps1"
SUPERVISOR = ROOT / "tools" / "serial" / "aurora-supervisor.ps1"


class AuroraAgentReplayContractTests(unittest.TestCase):
    def test_agent_update_is_syntax_checked_and_supervisor_restarted(self) -> None:
        agent = AGENT.read_text(encoding="utf-8")
        self.assertIn("'UPDATE'", agent)
        self.assertIn("Management.Automation.Language.Parser]::ParseFile", agent)
        self.assertIn("UPDATE=1", agent)
        self.assertIn("replacement agent SHA-256 mismatch", agent)
        self.assertIn("Copy-Item -LiteralPath $PSCommandPath", agent)
        self.assertIn("Move-Item -LiteralPath $candidate", agent)
        self.assertIn("exit 0", agent)

    def test_put_chunks_and_completion_are_idempotent(self) -> None:
        agent = AGENT.read_text(encoding="utf-8")
        for marker in (
            "PUT=2",
            "$putNext",
            "$putDone",
            "if ($idx -lt $next)",
            "PUT already completed",
            "$PUT_REPLAY_LIMIT = 64",
        ):
            self.assertIn(marker, agent)

    def test_supervisor_deploys_the_guarded_agent(self) -> None:
        supervisor = SUPERVISOR.read_text(encoding="utf-8")
        self.assertIn("'aurora-agent.ps1'", supervisor)

    def test_deployed_agent_caches_completed_logical_requests(self) -> None:
        agent = AGENT.read_text(encoding="utf-8")
        for marker in (
            "$REPLAY_LIMIT = 128",
            "$AGENT_VERSION = 'aurora-2026.08.03.2'",
            "CRC32 startup self-test failed",
            "'INFO' {",
            "BOUNDED=1",
            "$script:ReplyCache",
            "function Save-Reply",
            "$script:CurrentRequestKey = \"$verb|$total|$b64\"",
            "sequence ID reused with different request content",
            "foreach ($replyLine in $cached.Lines) { Send-Line $replyLine }",
        ):
            self.assertIn(marker, agent)

    def test_commands_run_in_killable_bounded_children(self) -> None:
        agent = AGENT.read_text(encoding="utf-8")
        for marker in (
            "$RUN_TIMEOUT_MS = 75000",
            "$PS_TIMEOUT_MS  = 45000",
            "$PSL_TIMEOUT_MS = 240000",
            "function Invoke-BoundedProcess",
            "$process.WaitForExit($TimeoutMs)",
            "$process.Kill()",
            "Invoke-BoundedPowerShell $arg $PS_TIMEOUT_MS",
        ):
            self.assertIn(marker, agent)

    def test_replay_check_follows_request_reassembly(self) -> None:
        agent = AGENT.read_text(encoding="utf-8")
        reassembly = agent.index("$b64 = $reqData[$seq].ToString()")
        identity = agent.index('$script:CurrentRequestKey = "$verb|$total|$b64"')
        dispatch = agent.index("switch ($verb)")
        self.assertLess(reassembly, identity)
        self.assertLess(identity, dispatch)

    def test_put_is_excluded_from_logical_request_replay(self) -> None:
        agent = AGENT.read_text(encoding="utf-8")
        self.assertGreaterEqual(agent.count("if ($verb -ne 'PUT')"), 1)
        self.assertIn("PUT has its own multi-frame mutation protocol", agent)


if __name__ == "__main__":
    unittest.main()
