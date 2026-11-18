# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT

"""
Data models for the CLI test runner.
Defines all dataclasses and enums shared across modules.
"""

from dataclasses import dataclass, field
from enum import Enum
from typing import Any, Dict, List, Optional, Tuple


class TestType(Enum):
    """Test execution types."""
    COMMAND = "command"
    WORKFLOW = "workflow"


class StepType(Enum):
    """Workflow step types."""
    NORMAL = "normal"
    BACKGROUND = "background"
    CLEANUP = "cleanup"
    OPTIONAL = "optional"
    CRITICAL = "critical"
    RECOVERY = "recovery"


@dataclass
class WorkflowStep:
    """Represents a single step in a workflow."""
    name: str
    command: str
    description: str = ""
    # Optional raw shell script for a step (e.g. cleanup: `rm -f /tmp/x`). When
    # set, the step runs the script through the shell instead of invoking the
    # binary with `command`; {command} inside the script expands to the full
    # binary invocation, matching top-level test script: semantics.
    script: Optional[str] = None
    step_type: StepType = StepType.NORMAL
    timeout: Optional[int] = None
    output_format: str = "plaintext"
    expect: Dict[str, Any] = field(default_factory=dict)
    condition: Optional[str] = None
    store_result: Optional[str] = None
    store_output_as: Optional[str] = None
    background_timeout: Optional[int] = None
    cleanup_step: bool = False
    optional: bool = False
    critical: bool = False
    run_on_failure: bool = False


@dataclass
class StepResult:
    """Represents the result of a single workflow step."""
    step_name: str
    passed: bool
    message: str = ""
    duration: float = 0.0
    # return_code, stdout, stderr and command are None where nothing was
    # recorded: all four for a step that raised before its command ran, the
    # return code of a background step that is still running (see background)
    return_code: Optional[int] = 0
    stdout: Optional[str] = ""
    stderr: Optional[str] = ""
    skipped: bool = False
    # The command line or script the step ran, as CLITestRunner._run_workflow_step
    # records it
    command: Optional[str] = ""
    # A background step's output goes to the null device and it is still running when it ends
    background: bool = False


@dataclass
class TestResult:
    """Represents the result of a single test execution."""
    test_name: str
    passed: bool
    message: str = ""
    duration: float = 0.0
    details: Dict[str, Any] = field(default_factory=dict)
    step_results: List[StepResult] = field(default_factory=list)
    # Full command line executed (binary + args); populated by run_single_command_test,
    # and for a failed `<suite>::setup` result the suite setup's shell command
    command: str = ""
    # Snapshot of the expect: block from the test config; used by issue reporter
    expect_config: Dict[str, Any] = field(default_factory=dict)
    # When the test started and finished, retries included, in seconds since the
    # epoch; None for a test the runner never started (a failed dependency)
    started_at: Optional[float] = None
    finished_at: Optional[float] = None
    # What the shell ran besides `command`, as it ran it: a (label, text) pair
    # for a script: or wrapper: with {command} and variables filled in, or one
    # for each hook that ran; set by run_single_command_test for the output file
    ran: List[Tuple[str, str]] = field(default_factory=list)
    # The name of the test's file in the outputs directory, relative to it; set
    # once the file is written, so None without one (no outputs directory, a
    # skipped test, a write that failed)
    output_file: Optional[str] = None
    # Whether the test raised an exception instead of returning its result (see
    # CLITestRunner.run_test), so that a caller can tell it from a failed check
    raised: bool = False

    def __str__(self) -> str:
        status = "PASS" if self.passed else "FAIL"
        return f"[{status}] {self.test_name}: {self.message}"


@dataclass
class RetryConfig:
    """Configuration for test/step retry behavior."""
    max_attempts: int = 1
    backoff: str = "linear"  # linear, exponential, fixed
    base_delay: float = 1.0
    retry_on_step_failure: bool = False
