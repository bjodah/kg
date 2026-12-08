#!/usr/bin/env python3
"""Windows smoke test for `kg.exe -G` (and, when given, kg-gui.exe).

The Windows build cannot run test/test_frontend.c (it is POSIX: fork,
poll, waitpid), so this drives the same protocol from Python over pipes:
a size report in, frames out, keys in, a saved file at the end.  It is
what `build-windows.ps1 -Test` runs.

    python utils/win_frontend_smoke.py path\\to\\kg.exe [path\\to\\kg-gui.exe]
"""

import base64
import ctypes
import os
import subprocess
import sys
import tempfile
import threading
import time

failures = 0


def check(name, cond):
    global failures
    print(("PASS " if cond else "FAIL ") + name)
    if not cond:
        failures += 1


class Session:
    """kg -G on pipes; `out` collects every byte kg writes."""

    def __init__(self, kg, *args):
        self.p = subprocess.Popen([kg, "-Q", "-G", *args], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  bufsize=0)
        self.out = bytearray()
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        while True:
            b = os.read(self.p.stdout.fileno(), 65536)
            if not b:
                break
            self.out.extend(b)

    def send(self, data, wait=0.3):
        self.p.stdin.write(data)
        self.p.stdin.flush()
        time.sleep(wait)

    def wait_for(self, needle, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in bytes(self.out):
                return True
            time.sleep(0.05)
        return False

    def finish(self, timeout=10.0):
        try:
            return self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            return None


def test_editing(kg):
    d = tempfile.mkdtemp(prefix="kgfe")
    path = os.path.join(d, "out.txt")
    s = Session(kg, path)
    s.send(b"\x1b[8;24;80t", 0.3)
    check("first frame arrives", s.wait_for(b"\x1b[?25l"))
    check("mouse reporting requested", b"\x1b[?1000;1002;1006h" in s.out)
    check("bracketed paste requested", b"\x1b[?2004h" in s.out)
    check("window title is the buffer (OSC 2)", b"\x1b]2;out.txt\x1b\\" in s.out)
    check("mode line shows the file", b"out.txt" in s.out)
    n0 = len(s.out)
    s.send(b"hello", 0.5)
    check("typing repaints", len(s.out) > n0 and b"hello" in s.out)
    s.send(b"\x1a", 0.3)  # C-z byte: neither EOF nor a suspend
    s.send(b"\r", 0.2)
    s.send(b"\x1b", 0.6)  # bare ESC: must time out, not wait for more
    s.send(b"\x07world", 0.3)  # ESC then C-g, then more text
    n1 = len(s.out)
    s.send(b"\x1b[8;30;100t", 0.8)  # resize
    check("resize repaints at the new size", len(s.out) > n1 and b"\x1b[30;1H" in s.out[n1:])
    s.send(b"\x1b[<0;5;3M\x1b[<0;5;3m", 0.3)  # a click
    s.send(b"\x01\x0b", 0.6)  # C-a C-k: kill the line
    check("kill is offered as OSC 52",
          b"\x1b]52;c;" + base64.b64encode(b"world") in s.out)
    s.send(b"\x1b[200~pasted\x1b[201~", 0.5)
    s.send(b"\x18\x13", 1.0)  # C-x C-s
    s.send(b"\x18\x03", 0.2)  # C-x C-c
    rc = s.finish()
    check("C-x C-c exits 0 (rc=%r)" % rc, rc == 0)
    data = open(path, "rb").read() if os.path.exists(path) else b""
    print("saved:", data, "stderr:", s.p.stderr.read()[:200])
    check("file saved with LF line ends and the paste", data == b"hello\npasted")


def test_shell(kg):
    # kg's own child process (process.c's CreateProcess site) from a
    # console-less kg: it must run, and its output must come back.
    s = Session(kg)
    s.send(b"\x1b[8;24;80t", 0.5)
    s.send(b"\x1b!", 0.5)
    s.send(b"echo kgshellmarker\r", 2.0)
    check("M-! runs a command and shows its output", s.wait_for(b"kgshellmarker", 5))
    s.send(b"\x18\x03", 0.2)
    check("kg survives the command and quits (rc=%r)" % s.finish(5), s.p.returncode == 0)


def test_eof(kg):
    s = Session(kg)
    s.send(b"\x1b[8;24;80t", 0.5)
    s.p.stdin.close()
    rc = s.finish()
    check("closing stdin ends kg (rc=%r)" % rc, rc is not None)


def test_prompt_eof(kg):
    s = Session(kg)
    s.send(b"\x1b[8;24;80t", 0.5)
    s.send(b"\x18\x06", 0.5)  # C-x C-f opens a prompt
    s.p.stdin.close()
    rc = s.finish()
    check("closing stdin inside a prompt ends kg (rc=%r)" % rc, rc is not None)


def test_gui(gui):
    out = subprocess.run([gui, "-V"], capture_output=True, timeout=30).stdout.decode()
    print(out.strip())
    check("kg-gui -V names itself and kg", out.startswith("kg-gui ") and "\nkg " in out)
    p = subprocess.Popen([gui, "-Q"])
    user32 = ctypes.windll.user32
    user32.FindWindowW.restype = ctypes.c_void_p
    hwnd = None
    end = time.time() + 15
    while time.time() < end and not hwnd:
        hwnd = user32.FindWindowW("KgGuiWindow", None)
        time.sleep(0.1)
    check("kg-gui creates its window", bool(hwnd))
    time.sleep(1.5)
    check("kg-gui is still running with kg behind it", p.poll() is None)
    if hwnd:
        user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0010, 0, 0)  # WM_CLOSE
    try:
        rc = p.wait(timeout=15)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = None
    check("WM_CLOSE asks kg to quit and the window exits 0 (rc=%r)" % rc, rc == 0)


def main():
    kg = sys.argv[1]
    test_editing(kg)
    test_shell(kg)
    test_eof(kg)
    test_prompt_eof(kg)
    if len(sys.argv) > 2:
        test_gui(sys.argv[2])
    print("ALL OK" if not failures else "FAILURES: %d" % failures)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
