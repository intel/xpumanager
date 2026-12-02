# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT

"""
CLITestRunner — main coordinator class.

Ties together executor, validators, resolver, and models to run
test suites defined in YAML configuration files.
"""

import contextlib
import itertools
import json
import logging
import ntpath
import os
import platform
import re
import subprocess
import sys
import textwrap
import threading
import time
import yaml
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path, PureWindowsPath
from typing import Any, Dict, List, Optional, Tuple, Union

from .models import (
    TestType, StepType, WorkflowStep,
    TestResult, StepResult,
)
from .color import green, red, yellow, bold
from .validators import (
    validate_return_code, validate_plaintext, validate_json_output,
    validate_combined_output, validate_stderr, validate_csv_output,
)
from .executor import (
    execute_command, execute_with_script, execute_with_hooks, _full_binary,
    _error_result, _run_captured, _timeout_result,
)
from .resolver import DependencyResolver

#: Characters of each stream an output file keeps: the head and the tail, with
#: what was left out counted between them.
OUTPUT_STREAM_LIMIT = 1_000_000
#: The output file of the commands the runner runs to decide on skips and device
#: variants.
PROBES_FILE = "probes.txt"
#: What an output file says in place of what was never recorded: the command, return
#: code and output of a test or step that raised before its command ran.
NOT_RECORDED = "(not recorded)"


def _utc_iso(seconds: Optional[float]) -> Optional[str]:
    """Return *seconds* since the epoch as ISO 8601 UTC with milliseconds, or None."""
    if seconds is None:
        return None
    moment = datetime.fromtimestamp(seconds, timezone.utc)
    return moment.strftime("%Y-%m-%dT%H:%M:%S.") + f"{moment.microsecond // 1000:03d}Z"


def _names_a_device(file_name: str) -> bool:
    """Return whether Windows takes *file_name* for a DOS device (NUL, CON, COM1, ...), not a file.

    It does whatever the case, and whatever follows the first '.'.  The check
    runs on any OS; Python 3.13 deprecates PureWindowsPath.is_reserved for
    ntpath.isreserved.
    """
    if sys.version_info >= (3, 13):
        return ntpath.isreserved(file_name)
    return PureWindowsPath(file_name).is_reserved()


def _safe_file_name(test_name: str, windows: bool = platform.system() == "Windows") -> str:
    """Return *test_name* as a file name stem, '_' for anything but word characters and -[]=,.

    On Windows (*windows*) a stem whose file would be a DOS device, as a test
    named "nul" or "com1" would, gets a leading '_'.
    """
    stem = re.sub(r'[^\w\-\[\]=,.]', '_', test_name)
    if windows and _names_a_device(f"{stem}.txt"):
        stem = f"_{stem}"
    return stem


def _create_fresh(path: Path, flags: int = 0) -> int:
    """Create a new file at *path*, never opening anything left in its place; return its descriptor.

    Unlink what has the name, never following a link, and create the file with
    O_EXCL, so that if anything takes the name in between -- a symlink, a FIFO,
    a hard link to another file -- the open fails instead of opening it.  The
    descriptor is open for writing, with *flags* besides.

    Only the name is checked: the directory holding it is trusted.
    """
    path.unlink(missing_ok=True)
    flags |= os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, 'O_BINARY', 0)
    return os.open(path, flags, 0o644)


def _write_text(descriptor: int, text: str) -> None:
    """Write *text* as UTF-8 through the open *descriptor*, and leave it open."""
    with os.fdopen(descriptor, 'w', encoding='utf-8', errors='backslashreplace',
                   closefd=False) as handle:
        handle.write(text)


def _write_fresh(path: Path, text: str) -> None:
    """Write *text* to a new file at *path* (see _create_fresh), and leave none should that fail.

    A file the write did not finish would pass for the whole of *text*, so it
    is removed, once closed, as Windows needs -- if *path* still names it.
    """
    descriptor = _create_fresh(path)
    made: Optional[os.stat_result] = None
    try:
        made = os.fstat(descriptor)
        _write_text(descriptor, text)
        made = None
    finally:
        os.close(descriptor)
        if made is not None:
            with contextlib.suppress(OSError):
                if os.path.samestat(os.lstat(path), made):
                    os.unlink(path)


def _keep_ends(text: str, limit: int = OUTPUT_STREAM_LIMIT) -> str:
    """Return *text*, or only its two ends when it is longer than *limit* characters."""
    if len(text) <= limit:
        return text
    half = limit // 2
    omitted = len(text) - 2 * half
    noun = "character" if omitted == 1 else "characters"
    return f"{text[:half]}\n[... {omitted} {noun} omitted ...]\n{text[-half:]}"


def _labelled(label: str, text: str) -> str:
    """Return *label* and *text* as an output file line, more lines of *text* indented under it."""
    return f"{label:<13}" + "\n             ".join(text.splitlines() or [""])


def same_directory(first: Union[str, Path], second: Union[str, Path]) -> bool:
    """Return True if two directory paths name the same directory, existing or not.

    Resolved, two spellings of one path are equal, and so are a link and what
    it names, whether or not anything is there yet.  Once both exist, samefile
    sees what resolving cannot join: a bind mount, or a name in another case
    on a case-blind file system.  No case is folded here: pathlib ignores it
    in Windows paths, and anywhere else only the file system can say whether
    case tells two names apart.
    """
    first, second = Path(first).resolve(), Path(second).resolve()
    if first == second:
        return True
    try:
        return first.samefile(second)
    except OSError:
        return False


class CLITestRunner:
    """Main test runner for CLI validation with workflow and dependency support."""

    def __init__(self, binary_path: str = "xpu-smi", verbose: bool = False,
                 platform_type: str = "BMG", max_workers: int = 1,
                 log_file: Optional[str] = None,
                 issues_dir: Optional[str] = None,
                 outputs_dir: Optional[str] = None):
        self.binary_path = binary_path
        self.verbose = verbose
        self.is_windows = platform.system() == "Windows"
        self.os_name = "Windows" if self.is_windows else "Linux"
        self.platform_type = platform_type
        self.max_workers = max_workers
        self.log_file = log_file
        self.issues_dir = Path(issues_dir) if issues_dir else None
        self.outputs_dir = Path(outputs_dir) if outputs_dir else None
        # An issue file is named after its test, as an output file is, so in
        # one directory it would replace the output file of the test that
        # failed.  Refused before anything is made: neither directory, nor the
        # log file and its handler.
        if self.issues_dir and self.outputs_dir and same_directory(self.outputs_dir, self.issues_dir):
            raise ValueError("outputs_dir and issues_dir must be different directories: "
                             "a failed test's issue file would replace its output file")
        # Output file names taken in this run, casefolded: on Windows and macOS
        # names that differ only in case are one file.  The probes file's name
        # is reserved, and so are those reserve_output_name is given.
        self._output_names = {PROBES_FILE.casefold()}
        self._output_lock = threading.Lock()
        # The probes file's descriptor, open from the run's first probe until
        # close() (see _keep_probe); why probes are no longer kept, once they
        # are not; and whether the probes file an earlier run left is gone.
        self._probes_descriptor: Optional[int] = None
        self._probes_stopped: Optional[str] = None
        self._leftover_probes_removed = False
        self.logger = self._setup_logger()
        self.results: List[TestResult] = []
        self.workflow_context: Dict[str, Any] = {}
        self._capability_cache: Dict[str, bool] = {}

        if self.issues_dir:
            self.issues_dir.mkdir(parents=True, exist_ok=True)
        if self.outputs_dir:
            self.outputs_dir.mkdir(parents=True, exist_ok=True)

    # ------------------------------------------------------------------
    # Setup
    # ------------------------------------------------------------------

    def _setup_logger(self) -> logging.Logger:
        logger = logging.getLogger("CLITestRunner")
        logger.setLevel(logging.DEBUG if self.verbose else logging.INFO)

        if not logger.handlers:
            console = logging.StreamHandler(sys.stdout)
            console.setFormatter(logging.Formatter('%(message)s'))
            logger.addHandler(console)

        if self.log_file and not any(isinstance(h, logging.FileHandler) for h in logger.handlers):
            fh = logging.FileHandler(self.log_file, encoding='utf-8')
            fh.setLevel(logging.DEBUG)
            fh.setFormatter(logging.Formatter('%(asctime)s - %(levelname)s - %(message)s'))
            logger.addHandler(fh)

        return logger

    def load_test_config(self, config_path: Union[str, Path]) -> Dict[str, Any]:
        config_path = Path(config_path)
        self.logger.info(f"Loading test configuration from {config_path}")
        try:
            with open(config_path, 'r', encoding='utf-8') as f:
                return yaml.safe_load(f)
        except Exception as e:
            self.logger.error(f"Failed to load config: {e}")
            raise

    # ------------------------------------------------------------------
    # Variable resolution
    # ------------------------------------------------------------------

    def resolve_variables(self, text: str, variables: Dict[str, Any]) -> str:
        """Substitute OS-specific {var} placeholders in text.

        Unknown keys (e.g. {command}, shell $$ expansions) are left intact so
        they can be resolved later by the shell or by the script execution path.
        """
        if not variables:
            return text
        resolved = {
            name: (val.get(self.os_name, val.get('default', '')) if isinstance(val, dict) else val)
            for name, val in variables.items()
        }

        class _PassThrough(dict):
            def __missing__(self, key):
                return '{' + key + '}'

        return text.format_map(_PassThrough(resolved))

    # ------------------------------------------------------------------
    # Delegation wrappers (keep call sites inside this class unchanged)
    # ------------------------------------------------------------------

    def execute_command(self, command: str, timeout: int = 30,
                        background: bool = False) -> Dict[str, Any]:
        return execute_command(self.binary_path, command, timeout, background)

    def _probe(self, purpose: str, command: str, timeout: int = 10) -> Dict[str, Any]:
        """Run one of the commands the runner runs to decide on skips and device variants.

        What it printed decides which variants a test gets and which tests are
        skipped, so it belongs with the evidence: it is kept in PROBES_FILE
        (see _keep_probe).  Keeping it never raises, so it changes nothing the
        probe decides: a record that cannot be kept is lost with a warning.
        """
        started = time.time()
        result = self.execute_command(command, timeout=timeout)
        if self.outputs_dir:
            try:
                self._keep_probe("\n".join([
                    f"=== {purpose} ===",
                    f"Started:     {_utc_iso(started)}",
                    f"Command:     {_full_binary(self.binary_path)} {command}",
                    f"Return code: {result.get('return_code')}",
                    "--- stdout ---", _keep_ends(result.get('stdout', '')).rstrip("\n"),
                    "--- stderr ---", _keep_ends(result.get('stderr', '')).rstrip("\n"),
                ]) + "\n\n")
            except Exception as e:
                self.logger.warning(f"Could not keep the output of {command}: {e}")
        return result

    def _keep_probe(self, record: str) -> None:
        """Append *record* to PROBES_FILE, which the run's first probe creates.

        The file is created as output files are (see _create_fresh), and its
        descriptor stays open until close(): every record is written through
        it, never by opening the name again, so none goes into anything a case
        leaves under the name.  The open descriptor also keeps the file's
        inode allocated, so no file made later can take its inode number (on
        Windows the open file cannot even be removed).  Before each later
        record the name must still be that file, os.lstat against os.fstat;
        once it is not, the file is closed (see _close_probes_file), no more
        probes are kept, and OSError says why.
        """
        assert self.outputs_dir is not None, "only _probe keeps probes, and only with an outputs directory"
        path = self.outputs_dir / PROBES_FILE
        with self._output_lock:
            if self._probes_stopped:
                raise OSError(self._probes_stopped)
            if self._probes_descriptor is None:
                self._probes_descriptor = _create_fresh(path, os.O_APPEND)
                # Creating it unlinked what an earlier run left.
                self._leftover_probes_removed = True
            else:
                try:
                    same = os.path.samestat(os.lstat(path), os.fstat(self._probes_descriptor))
                except FileNotFoundError:
                    same = False
                if not same:
                    descriptor, self._probes_descriptor = self._probes_descriptor, None
                    self._probes_stopped = (f"{path} is no longer the file this run created, "
                                            "so no more probes are kept")
                    self._close_probes_file(descriptor)
                    raise OSError(self._probes_stopped)
            _write_text(self._probes_descriptor, record)

    def _close_probes_file(self, descriptor: int) -> None:
        """Close *descriptor*, the probes file's, which the caller holds no more; never raise.

        close(2) can fail -- NFS reports a delayed write error there -- and
        release the descriptor all the same, so that a later open may get its
        number: the caller lets go of it first, and a failure is a warning.
        """
        try:
            os.close(descriptor)
        except OSError as e:
            self.logger.warning(f"Could not close {PROBES_FILE}: {e}")

    def close(self) -> None:
        """Close the probes file, open since the run's first probe; no probe is kept after this.

        Call it once the runner is done, as run_tests.py does: on Windows an
        open file cannot be removed, nor the directory holding it.  It never
        raises: a close that fails is a warning (see _close_probes_file).
        """
        with self._output_lock:
            descriptor, self._probes_descriptor = self._probes_descriptor, None
            self._probes_stopped = "the runner is closed"
            if descriptor is not None:
                self._close_probes_file(descriptor)

    def remove_leftover_probes(self) -> None:
        """Remove the probes file an earlier run left, unless this run already has.

        Otherwise a run that probes nothing leaves that file reading as its own.
        run_tests.py calls this before its first configuration, and
        run_test_suite before each suite: the first call removes the file,
        unless the run's first probe has already made it anew, and later calls
        do nothing.  The name is unlinked, never followed.  Listing the tests
        calls neither, and leaves the file alone.
        """
        with self._output_lock:
            if not self.outputs_dir or self._leftover_probes_removed:
                return
            self._leftover_probes_removed = True
            try:
                (self.outputs_dir / PROBES_FILE).unlink(missing_ok=True)
            except OSError as e:
                self.logger.warning(f"Could not remove the {PROBES_FILE} an earlier run left: {e}")

    def reserve_output_name(self, name: str) -> None:
        """Give no test's output file *name*, as PROBES_FILE is given none.

        For a report written straight into the outputs directory: a test whose
        file would take its name, in any case, gets the next number instead.
        """
        with self._output_lock:
            self._output_names.add(name.casefold())

    def validate_return_code(self, actual: int, expected) -> bool:
        return validate_return_code(actual, expected)

    def validate_plaintext(self, output: str, expectations: Dict[str, Any]):
        return validate_plaintext(output, expectations)

    def validate_json_output(self, output: str, expectations: Dict[str, Any]):
        return validate_json_output(output, expectations)

    def _merge_suite_defaults(self, expectations: Dict[str, Any],
                              global_settings: Dict[str, Any]) -> Dict[str, Any]:
        """
        Merge suite-level default bad-output patterns into a test's expect block.

        Keys merged (list-union, deduplicating):
          default_combined_not_contains      → combined_not_contains
          default_combined_not_matches_regex → combined_not_matches_regex
          default_stdout_not_contains        → stdout_not_contains
          default_stdout_not_matches_regex   → stdout_not_matches_regex

        Use the ``default_stdout_*`` variants for patterns that target user-facing
        output channel discipline (e.g. log lines or internal error constants
        that should never appear on stdout but legitimately appear on stderr).
        """
        defaults_not_contains = global_settings.get('default_combined_not_contains', [])
        defaults_not_regex = global_settings.get('default_combined_not_matches_regex', [])
        defaults_stdout_not_contains = global_settings.get('default_stdout_not_contains', [])
        defaults_stdout_not_regex = global_settings.get('default_stdout_not_matches_regex', [])

        if not any([defaults_not_contains, defaults_not_regex,
                    defaults_stdout_not_contains, defaults_stdout_not_regex]):
            return expectations

        merged = dict(expectations)

        if defaults_not_contains:
            existing = merged.get('combined_not_contains', [])
            extra = [p for p in defaults_not_contains if p not in existing]
            if extra:
                merged['combined_not_contains'] = existing + extra

        if defaults_not_regex:
            existing = merged.get('combined_not_matches_regex', [])
            extra = [p for p in defaults_not_regex if p not in existing]
            if extra:
                merged['combined_not_matches_regex'] = existing + extra

        if defaults_stdout_not_contains:
            existing = merged.get('stdout_not_contains', [])
            extra = [p for p in defaults_stdout_not_contains if p not in existing]
            if extra:
                merged['stdout_not_contains'] = existing + extra

        if defaults_stdout_not_regex:
            existing = merged.get('stdout_not_matches_regex', [])
            extra = [p for p in defaults_stdout_not_regex if p not in existing]
            if extra:
                merged['stdout_not_matches_regex'] = existing + extra

        return merged

    def _execute_with_script(self, command: str, script: str, timeout: int,
                             variables: Dict[str, Any]) -> Dict[str, Any]:
        resolved = self.resolve_variables(script, variables)
        return execute_with_script(self.binary_path, command, script, timeout, resolved)

    def _execute_with_hooks(self, command: str, hooks: Dict[str, str], timeout: int,
                            variables: Dict[str, Any]) -> Dict[str, Any]:
        resolved = {k: self.resolve_variables(v, variables) for k, v in hooks.items() if v}
        return execute_with_hooks(self.binary_path, command, hooks, timeout, resolved)

    # ------------------------------------------------------------------
    # Condition evaluation
    # ------------------------------------------------------------------

    def evaluate_condition(self, condition: str, context: Dict[str, Any]) -> bool:
        try:
            return bool(eval(condition, {"__builtins__": {}}, context))
        except Exception as e:
            self.logger.error(f"Failed to evaluate condition '{condition}': {e}")
            return False

    # ------------------------------------------------------------------
    # Workflow execution
    # ------------------------------------------------------------------

    def run_workflow_step(self, step: WorkflowStep, workflow_context: Dict[str, Any],
                          global_settings: Dict[str, Any], variables: Dict[str, Any]) -> StepResult:
        """Run one workflow step, or skip it when its condition is false, and return its result.

        The result's command is what ran, as _run_workflow_step records it.  An
        exception the step raises propagates unchanged, carrying the step's
        failed result as its workflow_step_result attribute: with what the step
        ran and printed if its command had run by then, and None for each of
        them if it had not.
        """
        ran: Dict[str, Any] = {}
        try:
            return self._run_workflow_step(step, workflow_context, global_settings, variables, ran)
        except Exception as error:
            # For run_test's output file.
            setattr(error, 'workflow_step_result', StepResult(
                step_name=step.name, passed=False, message=f"Exception: {error}",
                command=ran.get('command'), return_code=ran.get('return_code'),
                stdout=ran.get('stdout'), stderr=ran.get('stderr'),
                background=ran.get('background', False),
            ))
            raise

    def _run_workflow_step(self, step: WorkflowStep, workflow_context: Dict[str, Any],
                           global_settings: Dict[str, Any], variables: Dict[str, Any],
                           ran: Dict[str, Any]) -> StepResult:
        """Do run_workflow_step's work, and fill *ran* as soon as the step's command has run.

        *ran* gets the executor's result -- return_code, stdout and stderr --
        and in command what ran: the script as the executor reports the shell
        ran it, or the binary's command line; for a background step also
        whether it started (see StepResult.background).  The step's result
        records the same.
        """
        start_time = time.time()

        if step.condition and not self.evaluate_condition(step.condition, workflow_context):
            return StepResult(step_name=step.name, passed=True,
                              message="Skipped due to condition", skipped=True,
                              duration=time.time() - start_time)

        self.logger.info(f"  Running step: {step.name}")
        if step.description:
            self.logger.debug(f"    Description: {step.description}")

        command = self.resolve_variables(step.command, variables)
        timeout = step.timeout or global_settings.get('timeout', 30)

        # A step may carry a raw shell script (e.g. cleanup: `rm -f /tmp/x`)
        # instead of a binary invocation. Run it through the shell, with
        # {command} expanding to the full binary invocation.
        if step.script:
            _preview = (step.script.strip().splitlines() or [''])[0]
            self.logger.info(f"    Script: {_preview} ...")
            result = self._execute_with_script(command, step.script, timeout, variables)
            ran.update(result, command=result['script'])
            expected_rc = step.expect.get('return_code', 0)
            if not validate_return_code(result['return_code'], expected_rc):
                step_result = StepResult(
                    step_name=step.name, passed=False,
                    message=f"Return code mismatch: expected {expected_rc}, got {result['return_code']}",
                    duration=time.time() - start_time,
                    return_code=result['return_code'],
                    stdout=result['stdout'], stderr=result['stderr'],
                    command=ran['command'],
                )
            else:
                step_result = StepResult(
                    step_name=step.name, passed=True, message="Script step passed",
                    duration=time.time() - start_time,
                    return_code=result['return_code'],
                    stdout=result['stdout'], stderr=result['stderr'],
                    command=ran['command'],
                )
            if step.store_result:
                workflow_context[step.store_result] = step_result.return_code
            if step.store_output_as:
                workflow_context[step.store_output_as] = step_result.stdout
            return step_result

        # The command line execute_command runs.  Always display it (pass or
        # fail) for re-runs.
        full_command = f"{_full_binary(self.binary_path)} {command}"
        self.logger.info(f"    Command: {full_command}")

        if step.step_type == StepType.BACKGROUND:
            result = self.execute_command(command, timeout, background=True)
            # One that started has no return code yet; one that could not start
            # has the error, which the output file shows.
            ran.update(result, command=full_command, background=result.get('return_code') is None)
            if 'process' in result:
                workflow_context[f"_bg_process_{step.name}"] = result['process']
            expected_rc = step.expect.get('startup_return_code', 0)
            success = (
                validate_return_code(result['return_code'], expected_rc)
                if result.get('return_code') is not None
                else True
            )
            step_result = StepResult(
                step_name=step.name, passed=success,
                message="Background step started" if success else "Failed to start background step",
                duration=time.time() - start_time,
                return_code=result.get('return_code', 0),
                stdout=result.get('stdout', ''), stderr=result.get('stderr', ''),
                command=full_command, background=ran['background'],
            )
        else:
            result = self.execute_command(command, timeout)
            ran.update(result, command=full_command)
            expected_rc = step.expect.get('return_code', 0)
            if not validate_return_code(result['return_code'], expected_rc):
                step_result = StepResult(
                    step_name=step.name, passed=False,
                    message=f"Return code mismatch: expected {expected_rc}, got {result['return_code']}",
                    duration=time.time() - start_time,
                    return_code=result['return_code'],
                    stdout=result['stdout'], stderr=result['stderr'],
                    command=full_command,
                )
            else:
                if step.output_format == 'json':
                    rc = result['return_code']
                    allows_failure = isinstance(expected_rc, list) and rc in expected_rc and rc != 0
                    if allows_failure and not result['stdout'].strip():
                        success, message = True, "JSON validation skipped: allowed non-zero rc with empty stdout"
                    else:
                        success, message = validate_json_output(result['stdout'], step.expect)
                else:
                    success, message = validate_plaintext(result['stdout'], step.expect)
                step_result = StepResult(
                    step_name=step.name, passed=success, message=message,
                    duration=time.time() - start_time,
                    return_code=result['return_code'],
                    stdout=result['stdout'], stderr=result['stderr'],
                    command=full_command,
                )

        if step.store_result:
            workflow_context[step.store_result] = step_result.return_code
        if step.store_output_as:
            workflow_context[step.store_output_as] = step_result.stdout

        return step_result

    def _check_os_platform(self, test_config: Dict[str, Any]) -> Optional[TestResult]:
        """Return a Skipped TestResult if the test's os/platform filter excludes
        this host, else None. Shared by command and workflow tests so a
        suite-level (or per-test) os/platform gate is honored by both."""
        test_name = test_config.get('name', 'unnamed_test')
        os_filter = test_config.get('os')
        if os_filter:
            allowed = [os_filter] if isinstance(os_filter, str) else os_filter
            if self.os_name not in allowed:
                self.logger.info(f"Skipping {test_name} (OS filter: {allowed})")
                return TestResult(test_name, True, f"Skipped (OS: {self.os_name} not supported)")
        platform_filter = test_config.get('platform')
        if platform_filter:
            allowed = [platform_filter] if isinstance(platform_filter, str) else platform_filter
            if self.platform_type not in allowed:
                self.logger.info(f"Skipping {test_name} (platform filter: {allowed})")
                return TestResult(test_name, True, f"Skipped (Platform: {self.platform_type} not supported)")
        return None

    def run_workflow(self, test_config: Dict[str, Any],
                     global_settings: Dict[str, Any]) -> TestResult:
        """Run a workflow test's steps in order and return its result.

        An exception a step raises propagates unchanged, carrying as its
        workflow_step_results attribute the results of the steps before it and,
        last, that of the step that raised (see run_workflow_step).
        """
        test_name = test_config.get('name', 'unnamed_workflow')
        description = test_config.get('description', '')
        skip = self._check_os_platform(test_config)
        if skip is not None:
            return skip
        steps_config = test_config.get('steps', [])
        variables = test_config.get('variables', {})
        environment = test_config.get('environment', {})
        continue_on_step_failure = test_config.get('continue_on_step_failure', False)

        self.logger.info(f"Running workflow: {test_name}")
        if description:
            prefix = "  Description: "
            subsequent = " " * len(prefix)
            wrapped = textwrap.fill(
                description.strip().replace("\n", " "),
                width=100,
                initial_indent=prefix,
                subsequent_indent=subsequent,
            )
            self.logger.info(wrapped)

        workflow_context = {
            k: (self.resolve_variables(v, variables) if isinstance(v, str) else v)
            for k, v in environment.items()
        }

        steps = []
        for cfg in steps_config:
            step = WorkflowStep(
                name=cfg.get('name', 'unnamed_step'),
                command=cfg.get('command', ''),
                script=cfg.get('script'),
                description=cfg.get('description', ''),
                timeout=cfg.get('timeout'),
                output_format=cfg.get('output_format', 'plaintext'),
                expect=cfg.get('expect', {}),
                condition=cfg.get('condition'),
                store_result=cfg.get('store_result'),
                store_output_as=cfg.get('store_output_as'),
                background_timeout=cfg.get('background_timeout'),
                cleanup_step=cfg.get('cleanup_step', False),
                optional=cfg.get('optional', False),
                critical=cfg.get('critical', False),
                run_on_failure=cfg.get('run_on_failure', False),
            )
            if cfg.get('background', False):
                step.step_type = StepType.BACKGROUND
            elif step.cleanup_step:
                step.step_type = StepType.CLEANUP
            elif step.optional:
                step.step_type = StepType.OPTIONAL
            elif step.critical:
                step.step_type = StepType.CRITICAL
            elif step.run_on_failure:
                step.step_type = StepType.RECOVERY
            steps.append(step)

        step_results: List[StepResult] = []
        workflow_failed = False
        start_time = time.time()

        try:
            for step in steps:
                should_run = not (
                    (step.run_on_failure and not workflow_failed) or
                    (workflow_failed and not (step.cleanup_step or step.run_on_failure))
                )
                if not should_run:
                    step_results.append(StepResult(step_name=step.name, passed=True,
                                                    message="Skipped", skipped=True))
                    continue

                step_result = self.run_workflow_step(step, workflow_context, global_settings, variables)
                step_results.append(step_result)

                if step_result.passed:
                    self.logger.info(green("    [PASS]") + f" {step.name}: {step_result.message}")
                else:
                    self.logger.error(red("    [FAIL]") + f" {step.name}: {step_result.message}")
                    if self.verbose:
                        self.logger.debug(f"      Stdout: {(step_result.stdout or '')[:200]}")
                        self.logger.debug(f"      Stderr: {(step_result.stderr or '')[:200]}")

                if not step_result.passed:
                    if step.critical:
                        workflow_failed = True
                        break
                    elif not step.optional:
                        workflow_failed = True
                        if not continue_on_step_failure:
                            break
        except Exception as error:
            # For run_test's output file: the steps that ran, the one that raised last.
            raised_step = getattr(error, 'workflow_step_result', None)
            setattr(error, 'workflow_step_results',
                    step_results + ([raised_step] if raised_step is not None else []))
            raise
        finally:
            for key, process in workflow_context.items():
                if key.startswith('_bg_process_') and hasattr(process, 'terminate'):
                    try:
                        process.terminate()
                        process.wait(timeout=5)
                    except Exception as e:
                        self.logger.warning(f"Failed to cleanup background process: {e}")

        duration = time.time() - start_time
        total = len([r for r in step_results if not r.skipped])
        passed_count = len([r for r in step_results if r.passed and not r.skipped])
        failed_count = total - passed_count

        if workflow_failed:
            return TestResult(test_name=test_name, passed=False, duration=duration,
                              message=f"Workflow failed: {failed_count}/{total} steps failed",
                              step_results=step_results)
        return TestResult(test_name=test_name, passed=True, duration=duration,
                          message=f"Workflow completed: {passed_count}/{total} steps passed",
                          step_results=step_results)

    # ------------------------------------------------------------------
    # Single-command test execution
    # ------------------------------------------------------------------

    def run_single_command_test(self, test_config: Dict[str, Any],
                                global_settings: Dict[str, Any]) -> TestResult:
        """Run a command test: with its hooks if it has any, else its script, else its wrapper.

        Record in the result's ran what the shell ran besides the command, as
        the executor reports it.  An exception raised once the command has run
        -- by a check of its output, say -- propagates unchanged, carrying the
        failed result as its command_test_result attribute, with what ran and
        what it printed.
        """
        test_name = test_config.get('name', 'unnamed_test')
        description = test_config.get('description', '')
        command = test_config.get('command', '')
        output_format = test_config.get('output_format', 'plaintext')
        expectations = self._merge_suite_defaults(test_config.get('expect', {}), global_settings)
        timeout = test_config.get('timeout', global_settings.get('timeout', 30))
        variables = test_config.get('variables', {})

        # OS / platform filters
        skip = self._check_os_platform(test_config)
        if skip is not None:
            return skip

        if variables:
            command = self.resolve_variables(command, variables)

        self.logger.info(f"Running test: {test_name}")
        if description:
            prefix = "  Description: "
            subsequent = " " * len(prefix)
            wrapped = textwrap.fill(
                description.strip().replace("\n", " "),
                width=100,
                initial_indent=prefix,
                subsequent_indent=subsequent,
            )
            self.logger.info(wrapped)
        # Always display the exact command line, pass or fail, so any test can
        # be re-run by hand or reproduced via --test-name with verbose logs.
        if test_config.get('script'):
            _preview = (test_config['script'].strip().splitlines() or [''])[0]
            self.logger.info(f"  Script: {_preview} ...")
        else:
            self.logger.info(f"  Command: {_full_binary(self.binary_path)} {command}")

        start_time = time.time()

        wrapper = test_config.get('wrapper')
        script = test_config.get('script')
        hooks = test_config.get('hooks')

        # What the shell ran besides the command, as the executor reports it,
        # for the output file.
        if hooks:
            result = self._execute_with_hooks(command, hooks, timeout, variables)
            ran = [(f"Hook {name} (its output is not captured)", snippet)
                   for name, snippet in result.pop('hooks_run', {}).items()]
        elif script:
            result = self._execute_with_script(command, script, timeout, variables)
            ran = [("Script", result.pop('script', ''))]
        elif wrapper:
            # A wrapper runs as a script does, {command} being the full binary
            # invocation: a timeout keeps the output until then, and any other
            # failure of the subprocess fails the test instead of ending the
            # suite.  Its variables are filled in before that, so a wrapper
            # they cannot be filled into -- shell braces beside variables, say
            # -- raises, as a script does.
            result = self._execute_with_script(command, wrapper, timeout, variables)
            ran = [("Wrapper", result.pop('script', ''))]
        else:
            result = self.execute_command(command, timeout)
            ran = []

        tr = TestResult(test_name, False, "", time.time() - start_time, result,
                        command=f"{_full_binary(self.binary_path)} {command}",
                        expect_config=expectations, ran=ran)
        try:
            tr.passed, tr.message = self._check_command_result(result, output_format, expectations)
        except Exception as error:
            # For run_test's output file: the command ran, and printed this.
            setattr(error, 'command_test_result', tr)
            raise
        return tr

    def _check_command_result(self, result: Dict[str, Any], output_format: str,
                              expectations: Dict[str, Any]) -> Tuple[bool, str]:
        """Return whether a command test's *result* meets its *expectations*, and a message saying so."""
        expected_rc = expectations.get('return_code', 0)
        if not validate_return_code(result['return_code'], expected_rc):
            msg = f"Return code mismatch: expected {expected_rc}, got {result['return_code']}"
            if result['stderr']:
                msg += f"\nStderr: {result['stderr'][:200]}"
            return False, msg

        if output_format == 'json':
            rc = result['return_code']
            allows_failure = isinstance(expected_rc, list) and rc in expected_rc and rc != 0
            if allows_failure and not result['stdout'].strip():
                success, message = True, "JSON validation skipped: allowed non-zero rc with empty stdout"
            else:
                success, message = validate_json_output(result['stdout'], expectations)
        elif output_format == 'csv':
            success, message = validate_csv_output(result['stdout'], expectations)
        else:
            success, message = validate_plaintext(result['stdout'], expectations)

        if success and 'stdout_or_stderr_contains' in expectations:
            combined = result['stdout'] + result['stderr']
            for pattern in expectations['stdout_or_stderr_contains']:
                if pattern not in combined:
                    success = False
                    message = f"Expected pattern not in output: '{pattern}'"
                    break

        # Stderr validations (independent of output_format)
        if success and any(k in expectations for k in (
            'stderr_contains', 'stderr_not_contains', 'stderr_matches_regex',
            'stderr_not_matches_regex', 'stderr_equals', 'stderr_empty',
        )):
            ok, smsg = validate_stderr(result['stderr'], expectations)
            if not ok:
                success = False
                message = smsg

        # Combined (stdout+stderr) bad-output checks — always run even on success
        if success:
            ok, cmsg = validate_combined_output(result['stdout'], result['stderr'], expectations)
            if not ok:
                success = False
                message = cmsg

        return success, message

    def run_test(self, test_config: Dict[str, Any],
                 global_settings: Dict[str, Any]) -> TestResult:
        """Run a test, retried up to max_retries times while it fails, and keep its output file.

        An exception the test raises propagates unchanged after the test's file
        is written, and carries that failed result, marked raised, as its
        test_result attribute.  The result has the last attempt's duration and
        what that attempt ran and printed as far as it was recorded: a command
        test's command, return code and output once its command ran (see
        run_single_command_test), a workflow's steps up to the one that raised
        (see run_workflow).
        """
        max_retries = test_config.get('max_retries', global_settings.get('max_retries', 0))
        started = attempt_started = time.time()
        attempts = 1
        try:
            result = self._run_test_once(test_config, global_settings)
            for attempt in range(1, max_retries + 1):
                if result.passed:
                    break
                self.logger.warning(
                    f"Retrying {test_config.get('name', 'unnamed')} "
                    f"(attempt {attempt}/{max_retries})"
                )
                attempts += 1
                attempt_started = time.time()
                result = self._run_test_once(test_config, global_settings)
        except Exception as error:
            # It ran, so it keeps its file; whoever catches this reports it.
            failed = getattr(error, 'command_test_result', None) or TestResult(
                test_config.get('name', 'unnamed_test'), False,
                step_results=getattr(error, 'workflow_step_results', []))
            failed.passed, failed.message, failed.raised = False, f"Exception: {error}", True
            failed.started_at, failed.finished_at = started, time.time()
            failed.duration = failed.finished_at - attempt_started
            self._write_output_file(failed, attempts, attempt_started)
            # For _run_tests_parallel, which reports the test rather than the
            # exception, and run_tests.py, which says why its suite failed.
            setattr(error, 'test_result', failed)
            raise
        result.started_at = started
        result.finished_at = time.time()
        self._write_output_file(result, attempts, attempt_started)
        return result

    def _run_test_once(self, test_config: Dict[str, Any],
                      global_settings: Dict[str, Any]) -> TestResult:
        skip = self._check_required_capabilities(test_config)
        if skip is not None:
            return skip
        if TestType(test_config.get('type', 'command')) == TestType.WORKFLOW:
            return self.run_workflow(test_config, global_settings)
        return self.run_single_command_test(test_config, global_settings)

    # ------------------------------------------------------------------
    # Parameterization
    # ------------------------------------------------------------------

    def _auto_discover_device_ids(self) -> List[int]:
        try:
            result = self._probe("Device discovery", "discovery -j")
            if result['success'] and result['stdout']:
                data = json.loads(result['stdout'])
                return sorted(
                    d['device_id'] for d in data.get('device_list', []) if 'device_id' in d
                )
        except Exception as e:
            self.logger.debug(f"Auto-discovery failed: {e}")
        return []

    # ------------------------------------------------------------------
    # Capability detection (hardware/environment gating)
    # ------------------------------------------------------------------

    def _detect_capability(self, name: str) -> bool:
        """Probe the platform once to decide whether a capability is available."""
        if name == "multi_device":
            return len(self._auto_discover_device_ids()) >= 2

        if name == "amc":
            try:
                result = self._probe("Capability probe: amc", "discovery --listamcversions -j")
                if result['return_code'] == 0 and result['stdout'].strip():
                    data = json.loads(result['stdout'])
                    if isinstance(data, dict):
                        # discovery --listamcversions -j reports the versions as
                        # amc_firmware_version; the other keys are older spellings.
                        versions = next((data[k] for k in ('amc_firmware_version', 'amc_fw_version', 'amc_versions')
                                         if k in data), [])
                    else:
                        versions = data
                    if isinstance(versions, list):
                        return any(str(v).strip() for v in versions)
                    return bool(versions)
            except Exception as e:
                self.logger.debug(f"AMC capability probe failed: {e}")
            return False

        if name == "sriov":
            # vGPU operations require root and a SR-IOV-capable physical function.
            if self.is_windows or os.geteuid() != 0:
                return False
            import glob
            for path in glob.glob("/sys/class/drm/card*/device/sriov_totalvfs"):
                try:
                    with open(path) as fh:
                        if int(fh.read().strip()) > 0:
                            return True
                except (OSError, ValueError):
                    continue
            return False

        if name == "root_euid":
            # Generic gate for operations that only work as the superuser.
            # Combine it with a feature capability in a requires_capability
            # list, e.g. ["crashlog", "root_euid"].
            return not self.is_windows and os.geteuid() == 0

        if name == "crashlog":
            # The crashlog subcommand shells out to the Intel Crash Log CLI
            # (iclg) and needs a device to target. Read-only extract works as
            # any user, so root is not required here.
            import shutil
            if self.is_windows or shutil.which("iclg") is None:
                return False
            return len(self._auto_discover_device_ids()) >= 1

        self.logger.warning(f"Unknown capability '{name}'; treating as unavailable")
        return False

    def has_capability(self, name: str) -> bool:
        if name not in self._capability_cache:
            self._capability_cache[name] = self._detect_capability(name)
            state = "available" if self._capability_cache[name] else "unavailable"
            self.logger.info(f"Capability '{name}' is {state}")
        return self._capability_cache[name]

    def _check_required_capabilities(self, test_config: Dict[str, Any]) -> Optional[TestResult]:
        """Return a Skipped TestResult if any required capability is missing."""
        required = test_config.get('requires_capability')
        if not required:
            return None
        if isinstance(required, str):
            required = [required]
        test_name = test_config.get('name', 'unnamed_test')
        for cap in required:
            if not self.has_capability(cap):
                self.logger.info(f"Skipping {test_name} (requires capability: {cap})")
                return TestResult(test_name, True, f"Skipped (requires capability: {cap})")
        return None

    def expand_parameterized_test(self, test_config: Dict[str, Any]) -> List[Dict[str, Any]]:
        """Expand a parameterized test into one instance per parameter combination."""
        if 'parameters' not in test_config or 'command_template' not in test_config:
            return [test_config]

        parameters = test_config['parameters']
        command_template = test_config['command_template']
        base_name = test_config.get('name', 'unnamed_test')
        is_parallel = test_config.get('parallel', False)

        param_names = list(parameters.keys())
        param_value_lists = []

        for name, spec in parameters.items():
            if isinstance(spec, list):
                param_value_lists.append(spec)
            elif isinstance(spec, dict):
                ptype = spec.get('type')
                if ptype == 'range':
                    param_value_lists.append(
                        list(range(spec.get('start', 0), spec.get('end', 1), spec.get('step', 1)))
                    )
                elif ptype == 'auto_discover_devices':
                    ids = self._auto_discover_device_ids()
                    if not ids:
                        self.logger.warning(f"No devices found for auto-discovery in '{base_name}'")
                        ids = [0]
                    param_value_lists.append(ids)
                else:
                    self.logger.warning(f"Unknown parameter type in '{base_name}': {spec}")
                    param_value_lists.append([None])
            else:
                param_value_lists.append([spec])

        parallel_group_id = f"parallel_group_{base_name}" if is_parallel else None
        expanded = []

        for combo in itertools.product(*param_value_lists):
            mapping = dict(zip(param_names, combo))
            try:
                if test_config.get('type') == 'workflow':
                    formatted = test_config.copy()
                    formatted['steps'] = [
                        {**s, 'command': s['command'].format(**mapping)} if 'command' in s else s
                        for s in test_config.get('steps', [])
                    ]
                else:
                    formatted = test_config.copy()
                    formatted['command'] = command_template.format(**mapping)
            except KeyError as e:
                self.logger.error(f"Missing parameter in template for '{base_name}': {e}")
                continue

            suffix = '_'.join(f"{k}={v}" for k, v in mapping.items())
            formatted['name'] = f"{base_name}[{suffix}]"
            formatted.pop('command_template', None)
            formatted.pop('parameters', None)
            formatted.pop('parallel', None)
            formatted['_parameter_values'] = mapping
            if parallel_group_id:
                formatted['_parallel_group'] = parallel_group_id
            expanded.append(formatted)

        return expanded

    # ------------------------------------------------------------------
    # Output and issue file generation
    # ------------------------------------------------------------------

    def _write_output_file(self, result: TestResult, attempts: int = 1,
                           attempt_started: Optional[float] = None) -> None:
        """Keep what a test ran and everything it printed, passed or failed.

        Write one file per test that ran, so that a passing result can be
        checked by hand as well as a failing one, and set result.output_file to
        its name once it is written.  A skipped test runs nothing of its own
        and gets none; the commands the runner runs to decide on skips and
        device variants are in PROBES_FILE.  Never raise: asking for the
        evidence must change no outcome, so a file that cannot be made or
        written is left out with a warning.
        """
        if not self.outputs_dir or (
            result.message.startswith("Skipped") and not result.details and not result.step_results
        ):
            return
        try:
            text = self._output_file_text(result, attempts, attempt_started)
            # Named after the test, as issue files are.  Names that sanitise
            # alike, or differ only in case, get .2, .3 and so on in one run, in
            # the order the tests finish; the Test: line says which test a file
            # is.  A file an earlier run left under the same name is replaced.
            safe_name = _safe_file_name(result.test_name)
            with self._output_lock:
                for number in itertools.count(1):
                    name = f"{safe_name}.txt" if number == 1 else f"{safe_name}.{number}.txt"
                    if name.casefold() not in self._output_names:
                        self._output_names.add(name.casefold())
                        break
            _write_fresh(self.outputs_dir / name, text)
        except Exception as e:
            self.logger.warning(f"Could not write the output file of {result.test_name}: {e}")
            return
        result.output_file = name

    def _output_file_text(self, result: TestResult, attempts: int,
                          attempt_started: Optional[float]) -> str:
        """Return the text of *result*'s output file (see _write_output_file).

        What was never recorded -- what a test that raised had not run yet --
        reads NOT_RECORDED, never as an empty stream.
        """
        outcome = f"{'passed' if result.passed else 'failed'}: {result.message}"
        lines = [
            _labelled("Test:", result.test_name),
            _labelled("Result:", outcome),
            f"Started:     {_utc_iso(attempt_started or result.started_at)}",
            f"Duration:    {result.duration:.3f}s",
        ]
        if attempts > 1:
            lines.append(f"Attempts:    {attempts}; only the last is shown, the earlier ones failed; "
                         f"the first started {_utc_iso(result.started_at)}")

        def kept(stream: Optional[str]) -> str:
            return NOT_RECORDED if stream is None else _keep_ends(stream).rstrip("\n")

        def streams(stdout: Optional[str], stderr: Optional[str]) -> List[str]:
            return ["--- stdout ---", kept(stdout), "--- stderr ---", kept(stderr)]

        if result.step_results:
            for number, step in enumerate(result.step_results, 1):
                state = "skipped" if step.skipped else ("passed" if step.passed else "failed")
                # More lines of the message indented under the header, as _labelled does.
                header = f"=== Step {number}: {step.step_name}: {state}: {step.message} ==="
                lines += ["", "\n             ".join(header.splitlines())]
                if step.skipped:
                    continue
                lines.append(_labelled("Command:", step.command or NOT_RECORDED))
                if step.background:
                    lines += ["Return code: (none: a background step is still running when it ends)",
                              f"(no output kept: a background step's output goes to {os.devnull})"]
                else:
                    return_code = NOT_RECORDED if step.return_code is None else step.return_code
                    lines += [f"Return code: {return_code}", *streams(step.stdout, step.stderr)]
        else:
            details = result.details or {}
            lines += [_labelled("Command:", result.command or NOT_RECORDED),
                      f"Return code: {details.get('return_code', NOT_RECORDED)}"]
            # What the shell ran besides the command, as run_single_command_test
            # recorded it when it ran.
            for label, text in result.ran:
                lines.append(f"{label}:")
                lines += [f"  {line}" for line in text.splitlines()]
            lines += ["", *streams(details.get('stdout'), details.get('stderr'))]
        return "\n".join(lines) + "\n"

    def _write_issue_file(self, result: TestResult) -> None:
        """Write a per-issue report file for a failed test.

        Never raise: the file is evidence of the failure and must change no
        outcome, as _write_output_file's must not.  A file that cannot be
        rendered or written is left out with a warning; raising here would end
        the suite, when the check of a parallel variant had raised on the very
        expectation the file renders.
        """
        if not self.issues_dir:
            return
        try:
            # Sanitize test name to a safe filename
            issue_path = self.issues_dir / f"{_safe_file_name(result.test_name)}.txt"
            issue_path.write_text(self._issue_file_text(result), encoding='utf-8')
        except Exception as e:
            self.logger.warning(f"Could not write the issue file of {result.test_name}: {e}")
            return
        self.logger.debug(f"  Issue file written: {issue_path}")

    def _issue_file_text(self, result: TestResult) -> str:
        """Return the text of *result*'s issue file (see _write_issue_file).

        An expectation is shown as written, a value that is not the list its
        key takes as one entry: the check may have raised on that very value.
        """
        def each(value: Any) -> List[Any]:
            return value if isinstance(value, list) else [value]

        stdout = result.details.get('stdout', '')
        stderr = result.details.get('stderr', '')
        rc = result.details.get('return_code', 'N/A')

        # Build human-readable expected description
        ec = result.expect_config
        expected_parts = []
        if 'return_code' in ec:
            expected_parts.append(f"  return_code: {ec['return_code']}")
        if 'stdout_contains' in ec:
            for p in each(ec['stdout_contains']):
                expected_parts.append(f"  stdout contains: {p!r}")
        if 'stdout_not_contains' in ec:
            for p in each(ec['stdout_not_contains']):
                expected_parts.append(f"  stdout NOT contains: {p!r}")
        if 'stdout_or_stderr_contains' in ec:
            for p in each(ec['stdout_or_stderr_contains']):
                expected_parts.append(f"  stdout or stderr contains: {p!r}")
        if 'json_schema' in ec:
            expected_parts.append("  JSON schema validation (see YAML)")
        if 'json_path_checks' in ec:
            for chk in each(ec['json_path_checks']):
                if not isinstance(chk, dict):
                    expected_parts.append(f"  JSONPath {chk!r}")
                    continue
                expected_parts.append(f"  JSONPath {chk.get('path')} {chk.get('expected')}"
                                      + (f" {chk.get('value')!r}" if 'value' in chk else ""))
        # New validator keys (stderr, csv, combined, regex)
        # Note: "neither stdout nor stderr contains X" is expressed via
        # combined_not_contains, so there is no separate
        # stdout_or_stderr_not_contains key.
        for key in ('stderr_contains', 'stderr_not_contains', 'stderr_matches_regex',
                    'stderr_not_matches_regex', 'stderr_equals', 'stderr_empty',
                    'stdout_equals', 'stdout_matches_regex', 'stdout_not_matches_regex',
                    'combined_not_contains', 'combined_not_matches_regex',
                    'csv_required_columns', 'csv_min_rows', 'csv_row_count',
                    'csv_column_not_empty'):
            val = ec.get(key)
            if val is not None:
                expected_parts.append(f"  {key}: {val!r}")
        if not expected_parts:
            expected_parts.append("  (see test YAML for full expectations)")

        lines = [
            f"Test:        {result.test_name}",
            f"Command:     {result.command or '(not recorded — workflow test)'}",
            "",
            "Expected:",
            *expected_parts,
            "",
            "Actual:",
            f"  Exit code: {rc}",
            "  Stdout:",
        ]
        for line in stdout.splitlines():
            lines.append(f"    {line}")
        if not stdout.strip():
            lines.append("    (empty)")
        lines.append("  Stderr:")
        for line in stderr.splitlines():
            lines.append(f"    {line}")
        if not stderr.strip():
            lines.append("    (empty)")
        lines += [
            "",
            "Explanation:",
            f"  {result.message}",
        ]
        return '\n'.join(lines) + '\n'

    # ------------------------------------------------------------------
    # Suite execution
    # ------------------------------------------------------------------

    def run_test_suite(self, config: Dict[str, Any],
                       filter_tags: Optional[List[str]] = None,
                       exclude_tags: Optional[List[str]] = None,
                       filter_names: Optional[List[str]] = None) -> List[TestResult]:
        """Run all tests in a test suite with dependency resolution.

        A setup that fails is reported as the test '<suite>::setup', with what
        it ran and printed, its times and its output file, and the suite's
        tests do not run.
        """
        test_suite = config.get('test_suite', {})
        suite_name = test_suite.get('name', 'Unknown Suite')
        global_settings = test_suite.get('settings', {})
        tests = test_suite.get('tests', [])
        self.remove_leftover_probes()

        # Suite-level hooks (setup/teardown). If setup fails the suite is
        # skipped, but teardown still runs so any partial state (scratch dirs,
        # daemons, mounts) created by the failed setup is cleaned up.
        suite_setup = test_suite.get('setup')
        suite_teardown = test_suite.get('teardown')
        setup_started = time.time()
        setup_outcome: Dict[str, Any] = {}
        if suite_setup and not self._run_suite_hook(suite_setup, "suite-setup", outcome=setup_outcome):
            self.logger.error(f"Suite setup failed for {suite_name}; skipping suite")
            failed_setup = TestResult(f"{suite_name}::setup", False, "Suite setup failed",
                                      details=setup_outcome, command=str(suite_setup))
            failed_setup.started_at, failed_setup.finished_at = setup_started, time.time()
            failed_setup.duration = failed_setup.finished_at - setup_started
            self._write_output_file(failed_setup)
            if suite_teardown:
                self._run_suite_hook(suite_teardown, "suite-teardown")
            return [failed_setup]

        # Expand parameterized tests
        tests = [t for raw in tests for t in self.expand_parameterized_test(raw)]

        # Suite-level os/platform filters: apply as a default onto each test
        # that does not set its own, so a whole suite can be gated with one
        # settings.os / settings.platform entry.
        suite_os = global_settings.get('os')
        suite_platform = global_settings.get('platform')
        if suite_os or suite_platform:
            for t in tests:
                if suite_os and 'os' not in t:
                    t['os'] = suite_os
                if suite_platform and 'platform' not in t:
                    t['platform'] = suite_platform

        self.logger.info(f"=== Running Test Suite: {suite_name} ===")
        self.logger.info(f"Total tests defined: {len(tests)}")

        if filter_tags:
            tests = [t for t in tests if any(tag in t.get('tags', []) for tag in filter_tags)]
            self.logger.info(f"Filtered to {len(tests)} tests with tags: {filter_tags}")

        # CI reliability: skip tests carrying any excluded tag (e.g. `intrusive`
        # tests that modify system configuration).
        if exclude_tags:
            before = len(tests)
            tests = [t for t in tests if not any(tag in t.get('tags', []) for tag in exclude_tags)]
            if before != len(tests):
                self.logger.info(f"Excluded {before - len(tests)} tests with tags: {exclude_tags}")
            # Cascade-drop any kept test whose depends_on prerequisite was
            # excluded. Otherwise DependencyResolver would raise on the dangling
            # reference and collapse the ENTIRE suite to one failure. Repeat to
            # handle transitive chains (B->A excluded, then C->B must go too).
            present = {t.get('name', '') for t in tests}
            while True:
                kept = []
                dropped = []
                for t in tests:
                    deps = t.get('depends_on', [])
                    deps = [deps] if isinstance(deps, str) else deps
                    if any(dep not in present for dep in deps):
                        dropped.append(t.get('name', ''))
                    else:
                        kept.append(t)
                if not dropped:
                    break
                self.logger.info(
                    f"Skipping {len(dropped)} test(s) whose excluded dependency is gone: {dropped}")
                tests = kept
                present = {t.get('name', '') for t in tests}

        # Issue reproduction: run only tests whose (expanded) name matches a
        # given substring, e.g. `-k dump_modes[mode=0]` or `-k discovery`.
        # Pull in the transitive depends_on prerequisites of every matched
        # test so dependency resolution never sees a dangling reference (a
        # matched test whose dependency was filtered out would otherwise raise
        # "depends on unknown test").
        if filter_names:
            by_name = {t.get('name', ''): t for t in tests}
            selected: Dict[str, Dict[str, Any]] = {}

            def _select_with_deps(t: Dict[str, Any]) -> None:
                name = t.get('name', '')
                if name in selected:
                    return
                selected[name] = t
                deps = t.get('depends_on', [])
                for dep in ([deps] if isinstance(deps, str) else deps):
                    dep_test = by_name.get(dep)
                    if dep_test is not None:
                        _select_with_deps(dep_test)

            for t in tests:
                if any(pat in t.get('name', '') for pat in filter_names):
                    _select_with_deps(t)
            # Preserve original ordering
            tests = [t for t in tests if t.get('name', '') in selected]
            self.logger.info(f"Filtered to {len(tests)} tests matching name(s): {filter_names}")

        continue_on_failure = global_settings.get('continue_on_failure', True)

        try:
            execution_order = DependencyResolver(tests).resolve_execution_order()
        except ValueError as e:
            self.logger.error(f"Dependency resolution failed: {e}")
            return [TestResult("dependency_resolution", False, str(e))]

        # Group parallel variants together
        parallel_groups: Dict[str, List] = {}
        test_by_name = {t['name']: t for t in tests}

        for name in execution_order:
            t = test_by_name[name]
            gid = t.get('_parallel_group')
            if gid:
                parallel_groups.setdefault(gid, []).append(t)

        execution_plan = []
        processed_groups: set = set()
        for name in execution_order:
            t = test_by_name[name]
            gid = t.get('_parallel_group')
            if gid and gid not in processed_groups:
                execution_plan.append(('parallel_group', parallel_groups[gid]))
                processed_groups.add(gid)
            elif not gid:
                execution_plan.append(('single', t))

        results: List[TestResult] = []
        failed_tests: set = set()

        for item_type, item in execution_plan:
            if item_type == 'parallel_group':
                group_tests = item
                deps_failed = any(
                    dep in failed_tests
                    for t in group_tests
                    for dep in ([t.get('depends_on')] if isinstance(t.get('depends_on'), str)
                                else t.get('depends_on', []))
                )
                if deps_failed:
                    for t in group_tests:
                        results.append(TestResult(t['name'], True, "Skipped due to failed dependency"))
                        failed_tests.add(t['name'])
                else:
                    group_name = group_tests[0].get('name', '').split('[')[0]
                    self.logger.info(f"\n=== Parallel group: {group_name} ({len(group_tests)} variants) ===")
                    workers = self.max_workers if self.max_workers > 1 else min(len(group_tests), 4)
                    saved = self.max_workers
                    self.max_workers = workers
                    group_results = self._run_tests_parallel(group_tests, global_settings, continue_on_failure)
                    self.max_workers = saved
                    results.extend(group_results)
                    for r in group_results:
                        if not r.passed:
                            self._write_issue_file(r)
                    failed_tests.update(r.test_name for r in group_results if not r.passed)
            else:
                test_config = item
                test_name = test_config['name']
                deps = test_config.get('depends_on', [])
                if isinstance(deps, str):
                    deps = [deps]
                if any(dep in failed_tests for dep in deps):
                    results.append(TestResult(test_name, True, "Skipped due to failed dependency"))
                    failed_tests.add(test_name)
                else:
                    self.logger.info(f"\n--- Test {len(results)+1}/{len(tests)} ---")
                    result = self.run_test(test_config, global_settings)
                    results.append(result)
                    if result.passed:
                        self.logger.info(green("[PASS]") + f" {result.test_name}: {result.message}")
                    else:
                        self.logger.error(red("[FAIL]") + f" {result.test_name}: {result.message}")
                        self._write_issue_file(result)
                        failed_tests.add(test_name)
                        if self.verbose and result.details:
                            self.logger.debug(f"  Stdout: {result.details.get('stdout', '')[:500]}")
                            self.logger.debug(f"  Stderr: {result.details.get('stderr', '')[:500]}")
                        if not continue_on_failure:
                            self.logger.warning(yellow("Stopping test suite due to failure"))
                            break

        # Suite-level teardown hook (always run, even after failures)
        if suite_teardown:
            self._run_suite_hook(suite_teardown, "suite-teardown")

        return results

    def _run_tests_parallel(self, tests: List[Dict[str, Any]],
                            global_settings: Dict[str, Any],
                            continue_on_failure: bool) -> List[TestResult]:
        self.logger.info(f"Running tests in parallel (max workers: {self.max_workers})")
        results: List[Optional[TestResult]] = [None] * len(tests)
        futures_to_index = {}

        with ThreadPoolExecutor(max_workers=self.max_workers) as executor:
            for i, test_config in enumerate(tests):
                futures_to_index[executor.submit(self.run_test, test_config, global_settings)] = i

            completed = 0
            for future in as_completed(futures_to_index):
                completed += 1
                idx = futures_to_index[future]
                test_name = tests[idx].get('name', 'unnamed_test')
                try:
                    result = future.result()
                    results[idx] = result
                    if result.passed:
                        self.logger.info(green(f"[{completed}/{len(tests)}] [PASS]") + f" {test_name}")
                    else:
                        self.logger.error(red(f"[{completed}/{len(tests)}] [FAIL]") + f" {test_name}")
                    if not result.passed and not continue_on_failure:
                        self.logger.warning(yellow("Test failed - cancelling remaining tests"))
                        for f in futures_to_index:
                            if not f.done():
                                f.cancel()
                        break
                except Exception as e:
                    self.logger.error(f"Test {test_name} raised exception: {e}")
                    results[idx] = getattr(e, 'test_result', None) or TestResult(
                        test_name, False, f"Exception: {e}", raised=True)

        return [r for r in results if r is not None]

    # ------------------------------------------------------------------
    # Summary
    # ------------------------------------------------------------------

    def print_summary(self, results: List[TestResult]) -> None:
        total = len(results)
        passed = sum(1 for r in results if r.passed)
        failed = total - passed
        rate = (passed / total * 100) if total > 0 else 0

        self.logger.info("\n" + bold("=" * 60))
        self.logger.info(bold("TEST SUMMARY"))
        self.logger.info(bold("=" * 60))
        self.logger.info(f"Total:   {total}")
        self.logger.info(green(f"Passed:  {passed}") if passed else f"Passed:  {passed}")
        self.logger.info(red(f"Failed:  {failed}") if failed else f"Failed:  {failed}")
        self.logger.info(f"Rate:    {rate:.1f}%")

        if failed > 0:
            self.logger.info("\n" + bold("Failed tests:"))
            for result in results:
                if not result.passed:
                    self.logger.info(red(f"  ✗ {result.test_name}") + f": {result.message}")
                    for step in [s for s in result.step_results if not s.passed and not s.skipped]:
                        self.logger.info(f"    └─ {yellow(step.step_name)}: {step.message}")

        self.logger.info(bold("=" * 60))
        if self.log_file:
            self.logger.info(f"Log file: {self.log_file}")

    # ------------------------------------------------------------------
    # Reports (JUnit XML, summary JSON)
    # ------------------------------------------------------------------

    def write_junit_xml(self, results: List[TestResult], path: str,
                        suite_name: str = "xpu-smi e2e") -> None:
        """Write a JUnit-style XML report for CI consumption."""
        from xml.sax.saxutils import escape as _esc

        # XML 1.0 forbids most ASCII control bytes inside character data.
        # Strip them so CI parsers (Jenkins, GitLab, etc.) don't reject the
        # report when stdout/stderr from a crashed binary contains them.
        # Allowed control chars: \t (0x09), \n (0x0a), \r (0x0d). 0x7f (DEL) is
        # also disallowed by XML 1.0, so strip it too.
        _illegal_xml = re.compile(r'[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]')

        def _safe(text: str) -> str:
            """Escape for XML character data (element bodies): &, <, >."""
            return _esc(_illegal_xml.sub('', text))

        def _attr(text: str) -> str:
            """Escape for a double-quoted XML attribute value: also escape
            " and ' so a message/name containing a quote (e.g. stderr like
            unknown option \"--foo\") does not produce malformed XML that CI
            parsers reject."""
            return _esc(_illegal_xml.sub('', text), {'"': '&quot;', "'": '&apos;'})

        total = len(results)
        skipped = sum(1 for r in results if r.message.startswith("Skipped"))
        failed = sum(1 for r in results if not r.passed and not r.message.startswith("Skipped"))
        total_time = sum(r.duration for r in results)

        out = []
        out.append('<?xml version="1.0" encoding="UTF-8"?>')
        out.append(
            f'<testsuite name="{_attr(suite_name)}" tests="{total}" '
            f'failures="{failed}" skipped="{skipped}" time="{total_time:.3f}">'
        )
        for r in results:
            classname = r.test_name.split('[')[0] if '[' in r.test_name else r.test_name
            out.append(
                f'  <testcase classname="{_attr(classname)}" '
                f'name="{_attr(r.test_name)}" time="{r.duration:.3f}">'
            )
            # Skipped results carry passed=True, so they must be tested before
            # the failure branch — otherwise the <skipped> element is never
            # emitted even though the suite header counts them.
            if r.message.startswith("Skipped"):
                out.append(f'    <skipped message="{_attr(r.message)}"/>')
            elif not r.passed:
                stdout = (r.details or {}).get('stdout', '')
                stderr = (r.details or {}).get('stderr', '')
                body = ((r.command or "") + chr(10)
                        + "STDOUT:" + chr(10) + stdout[:2000] + chr(10)
                        + "STDERR:" + chr(10) + stderr[:2000])
                out.append(
                    f'    <failure message="{_attr(r.message[:500])}">'
                    f'{_safe(body)}'
                    f'</failure>'
                )
            out.append('  </testcase>')
        out.append('</testsuite>')

        Path(path).parent.mkdir(parents=True, exist_ok=True)
        Path(path).write_text('\n'.join(out) + '\n', encoding='utf-8')
        self.logger.info(f"JUnit XML written: {path}")

    def write_summary_json(
        self,
        results: List[TestResult],
        path: str,
        failed_configs: Optional[List[Union[str, Path]]] = None,
        failed_config_errors: Optional[Dict[str, str]] = None,
    ) -> None:
        """Write a machine-readable summary of all results.

        Besides the counts and one entry per result, list in failed_configs the
        configuration files that could not be loaded or whose run raised; their
        results are in no count.  failed_config_errors maps each of them, as
        failed_configs names it, to why it failed, as *failed_config_errors*
        gives it, or to None.  Each entry gives when the test started and
        finished in UTC, None for one never started, in output_file the name
        of its file in the outputs directory, relative to it, or None when none
        was written, and in raised whether the test raised an exception instead
        of returning its result (see run_test).
        """
        configs = [str(item) for item in (failed_configs or [])]
        errors = failed_config_errors or {}
        data = {
            "total":   len(results),
            "passed":  sum(1 for r in results if r.passed),
            "failed":  sum(1 for r in results if not r.passed),
            "failed_configs": configs,
            "failed_config_errors": {config: errors.get(config) for config in configs},
            "duration": round(sum(r.duration for r in results), 3),
            "tests":   [
                {
                    "name":       r.test_name,
                    "passed":     r.passed,
                    "message":    r.message,
                    "duration":   round(r.duration, 3),
                    "command":    r.command,
                    "return_code": (r.details or {}).get('return_code'),
                    "started":    _utc_iso(r.started_at),
                    "finished":   _utc_iso(r.finished_at),
                    "output_file": r.output_file,
                    "raised":     r.raised,
                }
                for r in results
            ],
        }
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        Path(path).write_text(json.dumps(data, indent=2), encoding='utf-8')
        self.logger.info(f"Summary JSON written: {path}")

    # ------------------------------------------------------------------
    # Suite-level setup / teardown hooks
    # ------------------------------------------------------------------

    def _run_suite_hook(self, hook_cmd: str, label: str, timeout: int = 60,
                        outcome: Optional[Dict[str, Any]] = None) -> bool:
        """Run a suite-level setup or teardown shell command. Returns True on success.

        Fill *outcome*, when given, with the result as the executors report one:
        return_code, stdout, stderr and success.  As there, what the locale's
        encoding cannot decode is kept with the odd bytes escaped, a timeout
        keeps what the command printed until then, and a command that cannot
        be run at all gives the error as its stderr.
        """
        if not hook_cmd:
            return True
        self.logger.info(f"[{label}] {hook_cmd}")
        result: Dict[str, Any]
        try:
            r = _run_captured(hook_cmd, timeout, os.environ.copy())
            result = {'return_code': r.returncode, 'stdout': r.stdout,
                      'stderr': r.stderr, 'success': r.returncode == 0}
            if r.returncode != 0:
                self.logger.error(f"[{label}] failed (rc={r.returncode}): {r.stderr[:400]}")
            elif r.stdout.strip():
                self.logger.debug(f"[{label}] stdout: {r.stdout[:400]}")
        except subprocess.TimeoutExpired as e:
            self.logger.error(f"[{label}] timed out after {timeout}s")
            result = _timeout_result(timeout, e)
        except Exception as e:
            self.logger.error(f"[{label}] error: {e}")
            result = _error_result(e)
        if outcome is not None:
            outcome.update(result)
        return result['success']
