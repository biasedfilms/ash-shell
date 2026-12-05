import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import shlex
import signal
import struct
import sys
import tempfile
import termios
import time
import unittest

ASH = str(Path(sys.argv.pop(1)).resolve())


class Terminal:
    def __init__(self, root, no_rc=True, term="xterm-256color"):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(root)
            os.environ.update(HOME=root, XDG_CONFIG_HOME=root, XDG_STATE_HOME=root,
                              TERM=term, NO_COLOR="1", LC_ALL="en_US.UTF-8")
            args = [ASH, "--no-rc"] if no_rc else [ASH]
            os.execv(ASH, args)
        self.initial = termios.tcgetattr(self.fd)
        self.pending = b""

    def read_to(self, expected, timeout=5):
        deadline = time.monotonic() + timeout
        while expected not in self.pending:
            delay = max(0, deadline - time.monotonic())
            if not select.select([self.fd], [], [], delay)[0]:
                raise AssertionError(f"missing {expected!r} in {self.pending[-3000:]!r}")
            try:
                chunk = os.read(self.fd, 65536)
            except OSError as exc:
                if exc.errno != errno.EIO:
                    raise
                chunk = b""
            if not chunk:
                raise AssertionError(f"terminal closed before {expected!r}: {self.pending!r}")
            self.pending += chunk
        end = self.pending.index(expected) + len(expected)
        observed, self.pending = self.pending[:end], self.pending[end:]
        return observed

    def send(self, data):
        remaining = memoryview(data)
        while remaining:
            remaining = remaining[os.write(self.fd, remaining):]

    def command(self, line, result):
        self.send(line + b"\r")
        self.read_to(result)
        self.read_to(b"~ > ")

    def exit(self, status=0):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            pid, value = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.pid = 0
                if value != (status << 8):
                    raise AssertionError(f"shell exit status {value!r}")
                return
            if select.select([self.fd], [], [], 0.02)[0]:
                try:
                    os.read(self.fd, 65536)
                except OSError as exc:
                    if exc.errno != errno.EIO:
                        raise
        raise AssertionError("shell did not exit")

    def close(self):
        if self.pid:
            try:
                group = os.tcgetpgrp(self.fd)
                if group > 0 and group != self.pid:
                    os.killpg(group, signal.SIGKILL)
            except OSError:
                pass
            os.kill(self.pid, signal.SIGKILL)
        os.close(self.fd)
        if self.pid:
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                if os.waitpid(self.pid, os.WNOHANG)[0]:
                    return
                time.sleep(0.02)


class PTYTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = str(Path(directory.name).resolve())

    def terminal(self, no_rc=True):
        terminal = Terminal(self.root, no_rc)
        self.addCleanup(terminal.close)
        terminal.read_to(b"~ > ")
        return terminal

    def test_editing_history_completion_and_resize(self):
        terminal = self.terminal()
        Path(self.root, "hello space").write_text("file-contents\n")
        terminal.command(b"echo Wo\x1b[DX", b"\r\nWXo\r\n")
        terminal.command(b"\x1b[A\x01\x0b" + b"echo edited", b"\r\nedited\r\n")
        terminal.command(b"\x12WX", b"\r\nWXo\r\n")
        terminal.command(b"cat hell\t", b"\r\nfile-contents")
        fcntl.ioctl(terminal.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 18, 12, 0, 0))
        terminal.command("echo '日本 café'".encode(), "\r\n日本 café\r\n".encode())
        terminal.command(b"echo 'line\rcontinued'", b"\r\nline\r\ncontinued\r\n")
        terminal.send(b"\x04")
        terminal.exit()
        current = termios.tcgetattr(terminal.fd)
        for flag in ("ICANON", "ECHO", "ISIG"):
            mask = getattr(termios, flag)
            self.assertEqual(current[3] & mask, terminal.initial[3] & mask)

    def test_paste_and_syntax_recovery(self):
        terminal = self.terminal()
        terminal.send(b"\x1b[200~echo first > marker\necho second\x1b[201~")
        terminal.read_to(b"echo second")
        self.assertFalse(Path(self.root, "marker").exists())
        terminal.send(b"\r")
        terminal.read_to(b"\r\nsecond\r\n")
        terminal.read_to(b"~ > ")
        self.assertEqual(Path(self.root, "marker").read_text(), "first\n")
        terminal.command(b"echo | | cat", b"syntax error")
        terminal.command(b"echo $?", b"\r\n2\r\n")
        terminal.send(b"\x04")
        terminal.exit()

    def test_oversized_paste_is_not_executed(self):
        terminal = self.terminal()
        terminal.send(b"\x1b[200~echo unwanted > marker; #" + b"x" * (1024 * 1024) +
                      b"\x1b[201~\r")
        terminal.read_to(b"input exceeds the limit")
        terminal.read_to(b"~ > ")
        self.assertFalse(Path(self.root, "marker").exists())
        terminal.command(b"echo $?", b"\r\n2\r\n")
        terminal.send(b"\x04")
        terminal.exit()

    def test_process_groups_and_signals(self):
        terminal = self.terminal()
        worker = "import time; print('foreground-ready', flush=True); time.sleep(30)"
        pipeline = f"{shlex.quote(sys.executable)} -c {shlex.quote(worker)} | cat"
        terminal.send(pipeline.encode() + b"\r")
        terminal.read_to(b"\r\nforeground-ready\r\n")
        foreground = os.tcgetpgrp(terminal.fd)
        self.assertGreater(foreground, 0)
        self.assertNotEqual(foreground, terminal.pid)
        terminal.send(b"\x1a")
        terminal.read_to(b"Stopped")
        terminal.read_to(b"~ > ")
        terminal.command(b"jobs", b"Stopped")
        terminal.command(b"bg %1", b" &\r\n")
        terminal.send(b"fg %1\r")
        deadline = time.monotonic() + 3
        while os.tcgetpgrp(terminal.fd) != foreground and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertEqual(os.tcgetpgrp(terminal.fd), foreground)
        terminal.send(b"\x03")
        terminal.read_to(b"~ > ")
        terminal.command(b"echo $?", b"\r\n130\r\n")
        terminal.send(b"echo canceled\x03")
        terminal.read_to(b"~ > ")
        terminal.command(b"echo $?", b"\r\n130\r\n")
        terminal.send(b"\x04")
        terminal.exit()

    def test_background_notification_and_job_modes(self):
        terminal = self.terminal()
        terminal.send(b"sleep 0.15 &\r")
        terminal.read_to(b"] ")
        terminal.read_to(b"~ > ")
        terminal.read_to(b"Done")
        terminal.read_to(b"~ > ")
        terminal.send(b"sh -c 'stty -echo; kill -STOP $$; stty -a'\r")
        terminal.read_to(b"Stopped")
        terminal.read_to(b"~ > ")
        terminal.send(b"fg\r")
        terminal.read_to(b"-echo")
        terminal.read_to(b"~ > ")
        terminal.send(b"\x04")
        terminal.exit()
        self.assertEqual(termios.tcgetattr(terminal.fd)[3] & termios.ECHO,
                         terminal.initial[3] & termios.ECHO)

    def test_history_across_concurrent_sessions(self):
        first, second = self.terminal(), self.terminal()
        first.command(b"echo first-session", b"\r\nfirst-session\r\n")
        second.command(b"echo second-session", b"\r\nsecond-session\r\n")
        third = self.terminal()
        third.command(b"\x1b[A", b"\r\nsecond-session\r\n")
        third.command(b"history -c", b"\r\n")
        fourth = self.terminal()
        fourth.send(b"history\r")
        output = fourth.read_to(b"\r\n") + fourth.read_to(b"~ > ")
        self.assertIsNone(re.search(rb"^\s*\d+\s+echo ", output, re.MULTILINE))
        for terminal in (first, second, third, fourth):
            terminal.send(b"\x04")
            terminal.exit()

    def test_dumb_terminal(self):
        terminal = Terminal(self.root, term="dumb")
        self.addCleanup(terminal.close)
        self.assertNotIn(b"\x1b", terminal.read_to(b"~ > "))
        terminal.command(b"echo dumb-terminal", b"\r\ndumb-terminal\r\n")
        terminal.send(b"\x04")
        terminal.exit()

    def test_rc(self):
        rc = Path(self.root, "ash-shell")
        rc.mkdir()
        (rc / "ashrc").write_text("alias rc='echo from-rc'\n")
        terminal = self.terminal(no_rc=False)
        terminal.command(b"rc", b"\r\nfrom-rc\r\n")
        terminal.send(b"\x04")
        terminal.exit()


if __name__ == "__main__":
    unittest.main()
