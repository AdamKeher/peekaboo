"""Shared pieces of the debugger target's build and checks: its ELF, and a headless Peekaboo.

Standard library only, so the checks run from any Python 3.8+ without a virtualenv.
"""
import json
import os
import secrets
import socket
import struct
import subprocess
import time
import urllib.error
import urllib.request

SHN_ABS = 0xFFF1
SHT_SYMTAB = 2
SHF_EXECINSTR = 0x4


class Elf:
    """The target's relocatable ELF object: one code section linked at K_ORIGIN.

    `labels` are the code/data labels as Amiga addresses (K_ORIGIN + section offset),
    `constants` the exported absolute symbols (the K_ ones), `text` the section's bytes as
    assembled - relocation sites hold their addend's placeholder, not the linked address, so
    read data from it, not pointers.
    """

    def __init__(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 2:
            raise ValueError("not a 32-bit big-endian ELF")
        (_, _, _, _, _, shoff, _, _, _, _, shentsize, shnum, shstrndx) = struct.unpack_from(
            ">HHIIIIIHHHHHH", data, 16)
        sections = [struct.unpack_from(">IIIIIIIIII", data, shoff + i * shentsize)
                    for i in range(shnum)]
        shstr = sections[shstrndx]

        def name_at(table, off):
            start = table[4] + off
            return data[start:data.index(b"\0", start)].decode("ascii")

        text_index = None
        for i, s in enumerate(sections):
            if s[2] & SHF_EXECINSTR:
                if text_index is not None:
                    raise ValueError("more than one code section")
                text_index = i
        if text_index is None:
            raise ValueError("no code section")
        text = sections[text_index]
        self.text_name = name_at(shstr, text[0])
        self.text = data[text[4]:text[4] + text[5]]
        self.text_size = text[5]

        symtab = next(s for s in sections if s[1] == SHT_SYMTAB)
        strtab = sections[symtab[6]]
        raw_labels = {}
        self.constants = {}
        for off in range(symtab[4], symtab[4] + symtab[5], 16):
            st_name, st_value, _, _, _, st_shndx = struct.unpack_from(">IIIBBH", data, off)
            if st_name == 0:
                continue
            name = name_at(strtab, st_name)
            if st_shndx == text_index:
                raw_labels[name] = st_value
            elif st_shndx == SHN_ABS:
                self.constants[name] = st_value
        self.origin = self.constants.get("K_ORIGIN", 0)
        self.labels = {k: self.origin + v for k, v in raw_labels.items()}

    @classmethod
    def load(cls, path):
        with open(path, "rb") as f:
            return cls(f.read())

    def __getitem__(self, name):
        if name in self.labels:
            return self.labels[name]
        return self.constants[name]

    def words(self, label, count):
        """`count` big-endian words of the assembled image from `label` on."""
        off = self.labels[label] - self.origin
        return list(struct.unpack_from(f">{count}H", self.text, off))


class ToolError(RuntimeError):
    pass


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Peekaboo:
    """A Peekaboo process this object started, and its MCP tool server.

    `app` mode runs peekaboo.exe hidden with a scratch profile and its own ports: the full
    debugger, every MCP tool and the UI windows. `headless` mode runs peekaboo-headless, whose
    MCP host lacks the blitter and register logs, the checkpoint profiler, frame history,
    reverse execution, the profiler and symbols (MakeMcpHost in src/headless/main.cpp).
    """

    def __init__(self, exe, disk, profile_dir, mode="app", extra_args=(), log_path=None):
        self.token = secrets.token_hex(12)
        self.mode = mode
        self._log = open(log_path, "w", encoding="utf-8") if log_path else subprocess.DEVNULL
        if mode == "headless":
            cmd = [exe, "--mcp-token", self.token, "--mcp-port", "0", "--profile", profile_dir,
                   "--model", "A500", "--run", *extra_args, disk]
            self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=self._log, text=True)
            line = self.proc.stdout.readline()
            if "MCP listening on" not in line:
                self.proc.kill()
                raise RuntimeError(f"peekaboo-headless did not start: {line!r}")
            self.port = int(line.strip().rsplit(":", 1)[1])
            return
        self.port = free_port()
        cmd = [exe, "--profile", profile_dir, "--mcp-port", str(self.port),
               "--http-port", str(free_port()), "--gdb-port", str(free_port()),
               "--dap-port", str(free_port()), "--mcp-token", self.token, "--silent", "--hidden",
               "--model", "A500", "--run", *extra_args, f"-ADF={disk}"]
        # -ADF=: a bare file name counts only as the very first argument (src/main.cpp)
        self.proc = subprocess.Popen(cmd, stdout=self._log, stderr=self._log,
                                     cwd=os.path.dirname(exe))
        deadline = time.time() + 90
        while True:
            if self.proc.poll() is not None:
                raise RuntimeError(f"peekaboo exited at start ({self.proc.returncode})")
            try:
                self.call("get_status", timeout=5)
                return
            except (OSError, ToolError):
                if time.time() > deadline:
                    self.close()
                    raise RuntimeError("peekaboo's MCP server did not come up in 90 s")
                time.sleep(0.5)

    def call(self, name, args=None, timeout=600):
        body = json.dumps({"name": name, "args": args or {}}).encode()
        req = urllib.request.Request(
            f"http://127.0.0.1:{self.port}/tool", data=body,
            headers={"X-Peekaboo-Token": self.token, "Content-Type": "application/json"})
        try:
            reply = json.loads(urllib.request.urlopen(req, timeout=timeout).read())
        except urllib.error.HTTPError as e:
            raise ToolError(f"{name}: HTTP {e.code}: {e.read()[:500]!r}") from e
        if isinstance(reply, dict) and (reply.get("error") or reply.get("ok") is False):
            raise ToolError(f"{name} {json.dumps(args or {})}: "
                            f"{reply.get('error') or reply.get('reason') or reply}")
        return reply

    def close(self):
        if self.proc.poll() is None:
            if self.mode == "headless":
                try:
                    self.call("shutdown", timeout=10)
                except Exception:
                    pass
            else:
                _post_close(self.proc.pid)
            try:
                self.proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.proc.kill()  # only ever the process this object started
                self.proc.wait(timeout=10)
        if self._log is not subprocess.DEVNULL:
            self._log.close()


class Attached(Peekaboo):
    """A Peekaboo someone else started, reached on its MCP port. close() leaves it running."""

    def __init__(self, port, token):
        self.port = int(port)
        self.token = token
        self.mode = "attached"
        self.proc = None
        self.call("get_status", timeout=5)

    def close(self):
        pass


def _post_close(pid):
    """WM_CLOSE to the process's own GLFW window: a --hidden app has no main window for a
    polite close and no MCP tool that quits, and this exits it the normal way."""
    if os.name != "nt":
        import signal
        os.kill(pid, signal.SIGTERM)
        return
    import ctypes
    from ctypes import wintypes
    user32 = ctypes.windll.user32
    found = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def visit(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid:
            name = ctypes.create_unicode_buffer(64)
            user32.GetClassNameW(hwnd, name, 64)
            if name.value.startswith("GLFW"):
                found.append(hwnd)
        return True

    user32.EnumWindows(visit, 0)
    for hwnd in found:
        user32.PostMessageW(hwnd, 0x0010, 0, 0)  # WM_CLOSE
