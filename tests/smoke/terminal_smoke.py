#!/usr/bin/env python3
"""CLI and pseudo-terminal lifecycle smoke tests for btop."""

from __future__ import annotations

import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import termios
import tempfile
import time


def fail(message: str, output: bytes = b"") -> None:
    if output:
        message += f"\nCaptured terminal output ({len(output)} bytes): {output[-2000:]!r}"
    raise SystemExit(message)


def cli_smoke(binary: str, home: str) -> None:
    env = os.environ.copy()
    env.update({"HOME": home, "TERM": "xterm-256color", "LC_ALL": "C"})

    version = subprocess.run(
        [binary, "--version"], env=env, text=True, capture_output=True, timeout=5
    )
    if version.returncode != 0 or "btop version:" not in version.stdout:
        fail(f"--version failed: rc={version.returncode}, stdout={version.stdout!r}, stderr={version.stderr!r}")

    help_result = subprocess.run(
        [binary, "--help"], env=env, text=True, capture_output=True, timeout=5
    )
    if help_result.returncode != 0 or "Usage:" not in help_result.stdout:
        fail(f"--help failed: rc={help_result.returncode}, stdout={help_result.stdout!r}, stderr={help_result.stderr!r}")


def terminal_lifecycle(binary: str, home: str) -> None:
    pid, master = pty.fork()
    if pid == 0:
        os.environ.update(
            {
                "HOME": home,
                "TERM": "xterm-256color",
                "LC_ALL": "C",
                "BTOP_THEME_DIR": os.path.join(home, "themes"),
            }
        )
        os.execv(binary, [binary])

    output = bytearray()
    sent_quit = False
    entered_screen_at = None
    child_status = None
    peak_rss_kib = 0
    next_rss_sample = time.monotonic()
    deadline = time.monotonic() + 15
    try:
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 48, 160, 0, 0))
        while time.monotonic() < deadline:
            ready, _, _ = select.select([master], [], [], 0.1)
            if ready:
                try:
                    chunk = os.read(master, 65536)
                except OSError:
                    chunk = b""
                if not chunk:
                    # EOF/EIO means all bytes queued on the PTY master were drained.
                    if pid > 0:
                        waited, child_status = os.waitpid(pid, 0)
                        pid = -1
                        if waited == -1:
                            fail("could not reap interactive btop", bytes(output))
                    break
                output.extend(chunk)
                if not sent_quit and b"\033[?1049h" in output:
                    if entered_screen_at is None:
                        entered_screen_at = time.monotonic()
                    # Wait for a complete CPU panel frame before requesting clean exit.
                    if b"CPU" in output:
                        os.write(master, b"q")
                        sent_quit = True
                    elif time.monotonic() - entered_screen_at > 5:
                        fail("btop did not render the CPU panel within 5 seconds", bytes(output))

            if time.monotonic() >= next_rss_sample:
                rss = subprocess.run(
                    ["ps", "-o", "rss=", "-p", str(pid)],
                    text=True,
                    capture_output=True,
                    timeout=2,
                )
                if rss.returncode == 0 and rss.stdout.strip().isdigit():
                    peak_rss_kib = max(peak_rss_kib, int(rss.stdout.strip()))
                next_rss_sample = time.monotonic() + 0.25

            if pid > 0:
                waited, status = os.waitpid(pid, os.WNOHANG)
                if waited == pid:
                    pid = -1
                    child_status = status
                    if not os.WIFEXITED(status) or os.WEXITSTATUS(status) != 0:
                        fail(f"interactive btop exited abnormally (wait status {status})", bytes(output))
                    # Keep reading: terminal restore bytes may still be queued on the PTY master.
        else:
            fail("interactive btop did not exit within 15 seconds", bytes(output))

        if not sent_quit:
            fail("btop never entered the alternate screen; PTY startup failed", bytes(output))
        if child_status is None or not os.WIFEXITED(child_status) or os.WEXITSTATUS(child_status) != 0:
            fail(f"interactive btop did not exit cleanly (wait status {child_status})", bytes(output))
        if b"CPU" not in output:
            fail("btop exited without rendering the CPU panel", bytes(output))
        if peak_rss_kib == 0:
            fail("could not sample btop resident memory with ps", bytes(output))
        if peak_rss_kib > 512 * 1024:
            fail(f"btop exceeded the 512 MiB smoke-test RSS ceiling ({peak_rss_kib} KiB)", bytes(output))
        for sequence, description in (
            (b"\x1b[?1049h", "alternate-screen enter"),
            (b"\x1b[?25l", "cursor hide"),
            (b"\x1b[?1049l", "alternate-screen restore"),
            (b"\x1b[?25h", "cursor show"),
        ):
            if sequence not in output:
                fail(f"missing terminal lifecycle sequence: {description}", bytes(output))
        print(f"PTY peak RSS: {peak_rss_kib} KiB")
    finally:
        if pid > 0:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            try:
                os.waitpid(pid, 0)
            except ChildProcessError:
                pass
        os.close(master)


def main() -> None:
    if len(sys.argv) != 2:
        fail("usage: terminal_smoke.py /path/to/btop")
    binary = os.path.abspath(sys.argv[1])
    if not os.path.isfile(binary) or not os.access(binary, os.X_OK):
        fail(f"btop executable not found: {binary}")
    with tempfile.TemporaryDirectory(prefix="btop-ci-") as home:
        os.makedirs(os.path.join(home, "themes"), exist_ok=True)
        cli_smoke(binary, home)
        terminal_lifecycle(binary, home)
    print("CLI and PTY terminal lifecycle smoke tests passed")


if __name__ == "__main__":
    main()
