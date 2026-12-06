#!/usr/bin/env python3
"""Headless end-to-end TUI smoke test with a hostile process name.

Runs btop inside a pseudo-terminal, captures a rendered screen through pyte,
and writes an SVG snapshot for CI artifacts.
"""

from __future__ import annotations

import argparse
import errno
import fcntl
import html
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

import pyte


ROWS = 40
COLS = 120
OSC52 = b"\x1b]52;"


def set_winsize(fd: int, rows: int, cols: int) -> None:
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


def color(value: str, default: str) -> str:
    palette = {
        "black": "#000000", "red": "#cd0000", "green": "#00cd00",
        "brown": "#cdcd00", "yellow": "#cdcd00", "blue": "#0000ee",
        "magenta": "#cd00cd", "cyan": "#00cdcd", "white": "#e5e5e5",
        "brightblack": "#7f7f7f", "brightred": "#ff0000",
        "brightgreen": "#00ff00", "brightyellow": "#ffff00",
        "brightblue": "#5c5cff", "brightmagenta": "#ff00ff",
        "brightcyan": "#00ffff", "brightwhite": "#ffffff",
    }
    if value == "default":
        return default
    if value in palette:
        return palette[value]
    if value.startswith("#") and len(value) == 7:
        return value
    if value.isdigit():
        index = int(value)
        if index < 16:
            names = [
                "black", "red", "green", "brown", "blue", "magenta", "cyan", "white",
                "brightblack", "brightred", "brightgreen", "brightyellow", "brightblue",
                "brightmagenta", "brightcyan", "brightwhite",
            ]
            return palette[names[index]]
        if index < 232:
            index -= 16
            levels = (0, 95, 135, 175, 215, 255)
            red = levels[index // 36]
            green = levels[(index // 6) % 6]
            blue = levels[index % 6]
            return f"#{red:02x}{green:02x}{blue:02x}"
        gray = 8 + (index - 232) * 10
        return f"#{gray:02x}{gray:02x}{gray:02x}"
    return default


def write_svg(screen: pyte.Screen, path: Path) -> None:
    cell_width = 9
    cell_height = 18
    width = screen.columns * cell_width
    height = screen.lines * cell_height
    elements = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">',
        '<rect width="100%" height="100%" fill="#101216"/>',
        '<g font-family="DejaVu Sans Mono,monospace" font-size="13">',
    ]
    for row in range(screen.lines):
        for col in range(screen.columns):
            cell = screen.buffer[row][col]
            char = cell.data
            if not char or char == " ":
                continue
            fg = color(cell.fg, "#d8dee9")
            bg = color(cell.bg, "#101216")
            if cell.reverse:
                fg, bg = bg, fg
            x = col * cell_width
            y = row * cell_height
            if bg != "#101216":
                elements.append(
                    f'<rect x="{x}" y="{row * cell_height}" width="{cell_width}" height="{cell_height}" fill="{bg}"/>'
                )
            style = []
            if cell.bold:
                style.append("font-weight:bold")
            if cell.italics:
                style.append("font-style:italic")
            if cell.underscore:
                style.append("text-decoration:underline")
            style_attr = f' style="{";".join(style)}"' if style else ""
            elements.append(
                f'<text x="{x}" y="{y + 14}" fill="{fg}"{style_attr}>{html.escape(char)}</text>'
            )
    elements.extend(["</g>", "</svg>"])
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(elements), encoding="utf-8")


def run_cli_checks(binary: Path) -> None:
    for args, marker in ((["--version"], "btop version"), (["--help"], "btop")):
        result = subprocess.run(
            [str(binary), *args],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=5,
        )
        if result.returncode != 0 or marker not in result.stdout:
            raise RuntimeError(
                f"CLI smoke failed for {args}: exit={result.returncode}, output={result.stdout[:500]!r}"
            )


def run_tui(binary: Path, env: dict[str, str], artifact: Path) -> bytes:
    master, slave = pty.openpty()
    set_winsize(slave, ROWS, COLS)
    process: subprocess.Popen[bytes] | None = None
    raw = bytearray()
    screen = pyte.Screen(COLS, ROWS)
    stream = pyte.Stream(screen)
    sent_quit = False
    snapshot_written = False
    interaction_stage = 0
    interaction_at = 0.0
    saw_detail_view = False
    saw_signal_menu = False
    saw_signal_hostile_label = False
    saw_renice_menu = False
    saw_renice_hostile_label = False
    started = time.monotonic()
    deadline = started + 10

    try:
        process = subprocess.Popen(
            [str(binary), "--filter", "evil"],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            env=env,
            close_fds=True,
        )
        os.close(slave)
        slave = -1

        while time.monotonic() < deadline:
            if process.poll() is not None:
                break
            readable, _, _ = select.select([master], [], [], 0.1)
            if readable:
                try:
                    chunk = os.read(master, 65536)
                except OSError as exc:
                    if exc.errno == errno.EIO:
                        break
                    raise
                if not chunk:
                    break
                raw.extend(chunk)
                stream.feed(chunk.decode("utf-8", errors="replace"))

            display = "\n".join(screen.display)
            display_lower = display.lower()
            saw_detail_view = saw_detail_view or "command:" in display_lower
            saw_signal_menu = saw_signal_menu or "signals" in display_lower or "send signal:" in display_lower
            saw_signal_hostile_label = saw_signal_hostile_label or any(
                "send signal to pid" in line.lower() and "evil" in line.lower()
                for line in screen.display
            )
            saw_renice_menu = saw_renice_menu or "renice pid" in display_lower
            saw_renice_hostile_label = saw_renice_hostile_label or any(
                "renice pid" in line.lower() and "evil" in line.lower()
                for line in screen.display
            )
            elapsed = time.monotonic() - started
            has_cpu_panel = "cpu" in display_lower
            has_sanitized_process = "evil" in display_lower
            if not snapshot_written and elapsed >= 1.0 and has_cpu_panel and has_sanitized_process:
                write_svg(screen, artifact)
                snapshot_written = True
            if not snapshot_written and elapsed >= 7.0:
                raise RuntimeError(
                    "TUI did not render both the CPU panel and the sanitized hostile process name"
                )

            # Exercise the same terminal render sinks that previously bypassed
            # sanitization: detailed view, signal chooser and renice dialog.
            if snapshot_written and not sent_quit:
                now = time.monotonic()
                if interaction_stage == 0:
                    os.write(master, b"\x1b[B")  # Select the hostile process.
                    interaction_stage = 1
                    interaction_at = now
                elif now - interaction_at >= 0.35 and interaction_stage == 1:
                    os.write(master, b"\r")  # Open detailed process view.
                    interaction_stage = 2
                    interaction_at = now
                elif now - interaction_at >= 0.45 and interaction_stage == 2:
                    os.write(master, b"s")  # Open signal chooser with process name.
                    interaction_stage = 3
                    interaction_at = now
                elif now - interaction_at >= 0.45 and interaction_stage == 3:
                    os.write(master, b"\x1b")  # Close signal chooser.
                    interaction_stage = 4
                    interaction_at = now
                elif now - interaction_at >= 0.3 and interaction_stage == 4:
                    os.write(master, b"N")  # Open renice dialog with process name.
                    interaction_stage = 5
                    interaction_at = now
                elif now - interaction_at >= 0.45 and interaction_stage == 5:
                    os.write(master, b"\x1b")  # Close renice dialog.
                    interaction_stage = 6
                    interaction_at = now
                elif now - interaction_at >= 0.3 and interaction_stage == 6:
                    os.write(master, b"q")
                    sent_quit = True

        if process.poll() is None:
            if not sent_quit:
                os.write(master, b"q")
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=2)

        if process.returncode != 0:
            raise RuntimeError(f"TUI exited with status {process.returncode}")
        if not snapshot_written:
            raise RuntimeError("TUI produced no renderable screen; screenshot was not created")
        if interaction_stage < 6:
            raise RuntimeError(f"TUI interaction sequence stopped at stage {interaction_stage}")
        if not saw_detail_view:
            raise RuntimeError("TUI did not render the detailed process view")
        if not saw_signal_menu:
            raise RuntimeError("TUI did not render the signal chooser for the hostile process")
        if not saw_renice_menu:
            raise RuntimeError("TUI did not render the renice dialog for the hostile process")
        if not saw_signal_hostile_label:
            raise RuntimeError("Signal chooser did not show the sanitized hostile process label")
        if not saw_renice_hostile_label:
            raise RuntimeError("Renice dialog did not show the sanitized hostile process label")
        if OSC52 in raw:
            raise RuntimeError("OSC 52 clipboard sequence leaked into terminal output")
        if len(raw) < 256:
            raise RuntimeError(f"TUI output unexpectedly short: {len(raw)} bytes")
        return bytes(raw)
    finally:
        if process is not None and process.poll() is None:
            process.kill()
            process.wait(timeout=2)
        if slave >= 0:
            os.close(slave)
        os.close(master)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--artifact-dir", required=True, type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve()
    if not binary.is_file():
        raise FileNotFoundError(f"btop binary not found: {binary}")

    run_cli_checks(binary)
    with tempfile.TemporaryDirectory(prefix="btop-e2e-") as home:
        env = os.environ.copy()
        env.update({
            "HOME": home,
            "XDG_CONFIG_HOME": home,
            "XDG_DATA_HOME": home,
            "TERM": "xterm-256color",
            "LANG": "C.UTF-8",
            "LC_ALL": "C.UTF-8",
            "COLORTERM": "truecolor",
        })
        hostile_name = bytes.fromhex("6576696c1b5d35323b633b")
        child_code = (
            "import ctypes,time; "
            f"name=bytes.fromhex('{hostile_name.hex()}'); "
            "ctypes.CDLL(None).prctl(15, ctypes.c_char_p(name), 0, 0, 0); "
            "time.sleep(12)"
        )
        sleeper = subprocess.Popen(
            [sys.executable, "-c", child_code],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            time.sleep(0.15)
            run_tui(binary, env, args.artifact_dir / "btop-tui-smoke.svg")
        finally:
            sleeper.terminate()
            try:
                sleeper.wait(timeout=2)
            except subprocess.TimeoutExpired:
                sleeper.kill()
                sleeper.wait(timeout=2)

    print(f"TUI E2E passed; snapshot: {args.artifact_dir / 'btop-tui-smoke.svg'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
