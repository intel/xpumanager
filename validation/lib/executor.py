# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT

"""
Command execution helpers.
Handles direct execution, script wrapping, and before/after hooks.

Output is decoded with the locale's encoding, as text=True does (UTF-8 on most
Linux systems, the ANSI code page on Windows), and what that encoding cannot
decode is kept with the odd bytes escaped (errors='backslashreplace').
"""

import locale
import logging
import os
import shlex
import subprocess
import platform
from typing import Any, Dict, Optional

logger = logging.getLogger("CLITestRunner")

_IS_WINDOWS = platform.system() == "Windows"


def _full_binary(binary_path: str) -> str:
    """Return the binary path with .exe suffix (Windows) and shell-safe quoting."""
    if _IS_WINDOWS:
        if not binary_path.endswith('.exe'):
            binary_path = f"{binary_path}.exe"
        # cmd.exe uses double-quote style; shlex.quote produces POSIX quoting which
        # is not understood by cmd.exe, so wrap manually.
        return f'"{binary_path}"'
    return shlex.quote(binary_path)


def _decoded(stream: Any) -> str:
    """Return a stream a timeout left behind as text, as text=True gives a finished command's.

    On POSIX it is still bytes while a pipe was open at the timeout: decode
    them with the encoding text=True uses, the locale's (UTF-8 in UTF-8 mode),
    escaping what it cannot decode as the executors do, and make '\\r\\n' and a
    lone '\\r' a newline, as text=True does.  Once both pipes had closed, and
    on Windows, text=True has done both already (see _run_captured).
    """
    if isinstance(stream, bytes):
        text = stream.decode(locale.getpreferredencoding(False), errors='backslashreplace')
        return text.replace('\r\n', '\n').replace('\r', '\n')
    return stream or ''


def _timeout_result(timeout: int,
                    error: Optional[subprocess.TimeoutExpired] = None) -> Dict[str, Any]:
    """Return a timed-out command's result: a note saying so, then what it printed until then.

    The note comes first, because the failure message and the JUnit report keep
    only the start of stderr.
    """
    stdout = _decoded(getattr(error, 'stdout', None))
    stderr = _decoded(getattr(error, 'stderr', None))
    note = f'Timeout after {timeout}s'
    if stderr:
        note += f'; until then it wrote to stderr:\n{stderr}'
    return {'return_code': -1, 'stdout': stdout, 'stderr': note, 'success': False}


def _error_result(err: Exception) -> Dict[str, Any]:
    return {'return_code': -1, 'stdout': '', 'stderr': str(err), 'success': False}


def _run_captured(command: str, timeout: int, env: Dict[str, str]) -> "subprocess.CompletedProcess[str]":
    """Run *command* in a shell, both streams captured as text, and return the finished process.

    As subprocess.run does, but keeping what a timed-out command printed once
    it had closed both of its streams.  With both pipes at EOF the
    TimeoutExpired comes from wait() and carries no output, and subprocess.run
    drops what it had read; here it is all in hand, so after the kill a
    retried communicate() returns it, as text=True gives a finished command's,
    and blocks only on the killed shell, no pipe being open for a child it
    left behind to hold.  While a pipe is open the exception carries what was
    read, as bytes, and only the shell is waited for, as subprocess.run does.
    Windows reads the pipes on threads and calls communicate() after the kill,
    as subprocess.run does there.
    """
    with subprocess.Popen(command, shell=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, errors='backslashreplace', env=env) as process:
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired as error:
            process.kill()
            stdout_pipe, stderr_pipe = process.stdout, process.stderr
            assert stdout_pipe is not None and stderr_pipe is not None  # both are PIPE
            if _IS_WINDOWS or (stdout_pipe.closed and stderr_pipe.closed):
                # Text, as subprocess.run gives a finished command's.
                output, errors = process.communicate()
                raise subprocess.TimeoutExpired(error.cmd, error.timeout, output, errors) from None
            process.wait()
            raise
        except BaseException:
            process.kill()
            raise
    return subprocess.CompletedProcess(process.args, process.returncode, stdout, stderr)


def execute_command(binary_path: str, command: str, timeout: int = 30,
                    background: bool = False) -> Dict[str, Any]:
    """
    Run a binary command and capture output.

    Args:
        binary_path: Path to the binary (binary is prepended to command).
        command:     Arguments passed to the binary.
        timeout:     Seconds before the process is killed.
        background:  If True, start detached and return immediately.

    Returns:
        Dict with keys: return_code, stdout, stderr, success, process (background only).
    """
    full_command = f"{_full_binary(binary_path)} {command}"
    logger.debug(f"Executing: {full_command}")

    env = os.environ.copy()
    try:
        if background:
            process = subprocess.Popen(
                full_command, shell=True,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                text=True, env=env,
            )
            return {'return_code': None, 'stdout': '', 'stderr': '', 'success': True, 'process': process}

        result = _run_captured(full_command, timeout, env)
        return {
            'return_code': result.returncode,
            'stdout': result.stdout,
            'stderr': result.stderr,
            'success': result.returncode == 0,
        }
    except subprocess.TimeoutExpired as e:
        logger.error(f"Command timeout after {timeout}s: {full_command}")
        return _timeout_result(timeout, e)
    except Exception as e:
        logger.error(f"Command execution failed: {e}")
        return _error_result(e)


def execute_with_script(binary_path: str, command: str, script: str,
                        timeout: int, resolved_script: str) -> Dict[str, Any]:
    """
    Run a shell script with {command} replaced by the full binary invocation.

    Args:
        binary_path:     Path to the binary.
        command:         Arguments passed to the binary.
        script:          Raw script text (variables already resolved by caller).
        timeout:         Seconds before kill.
        resolved_script: Script text after variable substitution (passed pre-resolved).

    Returns:
        Dict with keys: return_code, stdout, stderr, success, and script: the
        text the shell ran.
    """
    full_command = f"{_full_binary(binary_path)} {command}"
    script_with_command = resolved_script.replace('{command}', full_command)
    logger.debug(f"Executing with script:\n{script_with_command}")

    try:
        result = _run_captured(script_with_command, timeout, os.environ.copy())
        outcome = {
            'return_code': result.returncode,
            'stdout': result.stdout,
            'stderr': result.stderr,
            'success': result.returncode == 0,
        }
    except subprocess.TimeoutExpired as e:
        outcome = _timeout_result(timeout, e)
    except Exception as e:
        outcome = _error_result(e)
    outcome['script'] = script_with_command
    return outcome


def execute_with_hooks(binary_path: str, command: str, hooks: Dict[str, str],
                       timeout: int, resolved_hooks: Dict[str, str]) -> Dict[str, Any]:
    """
    Run a command surrounded by before_test / on_failure / after_test shell hooks.

    Args:
        binary_path:    Path to the binary.
        command:        Arguments passed to the binary.
        hooks:          Raw hooks dict (keys: before_test, after_test, on_failure).
        timeout:        Seconds before kill.
        resolved_hooks: Hooks dict after variable substitution (passed pre-resolved).

    Returns:
        Dict with keys: return_code, stdout, stderr, success, and hooks_run:
        each hook run, in order, as {name: snippet}, a snippet that is not text
        (a YAML list or number) as str() of it.  on_failure runs only when the
        command fails.
    """
    env = os.environ.copy()
    hooks_run: Dict[str, str] = {}

    def _run_hook(name: str) -> None:
        snippet = resolved_hooks.get(name, '')
        if snippet:
            hooks_run[name] = str(snippet)
            logger.debug(f"Executing {name} hook")
            try:
                subprocess.run(snippet, shell=True, env=env, timeout=timeout)
            except Exception as e:
                logger.error(f"{name} hook failed: {e}")

    _run_hook('before_test')

    full_command = f"{_full_binary(binary_path)} {command}"
    try:
        result = _run_captured(full_command, timeout, env)
        test_result = {
            'return_code': result.returncode,
            'stdout': result.stdout,
            'stderr': result.stderr,
            'success': result.returncode == 0,
        }
        if not test_result['success']:
            _run_hook('on_failure')
    except subprocess.TimeoutExpired as e:
        test_result = _timeout_result(timeout, e)
        _run_hook('on_failure')
    except Exception as e:
        test_result = _error_result(e)
        _run_hook('on_failure')

    _run_hook('after_test')
    test_result['hooks_run'] = hooks_run
    return test_result
