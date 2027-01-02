#!/usr/bin/env python3
"""Peekaboo MCP bridge.

A thin stdio <-> HTTP shim that lets an MCP client (Claude Desktop, Claude Code) talk to a
Peekaboo instance. Peekaboo can't itself be a stdio MCP server (it's a long-lived process that
holds the live emulator session), so it exposes a tiny JSON-over-HTTP API on 127.0.0.1 and this
bridge translates MCP stdio JSON-RPC into calls against that API.

The tool list is fetched from Peekaboo (GET /tools), so this bridge is generic: there is no
per-tool code here and the C++ manifest stays the single source of truth. The bridge adds three
session tools of its own, listed whether or not anything is connected:

    launch   start a peekaboo-headless of the bridge's own (a fresh profile, a private token, a
             free port) and talk to it
    attach   talk to a Peekaboo that is already running: its url or port, and its token
    detach   stop talking to it, and shut it down if launch started it

The tool list changes when the connection does; the bridge tells the client so
(notifications/tools/list_changed).

Environment:
    PEEKABOO_MCP_URL    base URL of a running Peekaboo's MCP API (e.g. http://127.0.0.1:7475).
                        When set, the bridge starts attached to it.
    PEEKABOO_MCP_TOKEN  its token (Peekaboo > Preferences > Claude / MCP)
    PEEKABOO_HEADLESS   path to peekaboo-headless for launch (default: the download the bridge
                        is in, then the build folders of a source checkout, then PATH)
"""

import asyncio
import atexit
import json
import os
import queue
import secrets
import shutil
import subprocess
import sys
import tempfile
import threading
import urllib.error
import urllib.request
from pathlib import Path

from mcp.server import Server
from mcp.server.lowlevel import NotificationOptions
from mcp.server.stdio import stdio_server
import mcp.types as types


class Connection:
    """Where tool calls go, and the peekaboo-headless process launch started, if any."""

    def __init__(self):
        url = os.environ.get("PEEKABOO_MCP_URL", "").rstrip("/")
        self.url = url or None
        self.token = os.environ.get("PEEKABOO_MCP_TOKEN", "")
        self.proc = None
        self.profile = None
        self.log = None


CONN = Connection()
server = Server("peekaboo")


def _headers():
    h = {"Content-Type": "application/json"}
    if CONN.token:
        h["X-Peekaboo-Token"] = CONN.token
    return h


def _http_get(path: str, url: str | None = None, token: str | None = None, timeout=15):
    headers = _headers() if token is None else {"X-Peekaboo-Token": token}
    req = urllib.request.Request((url or CONN.url) + path, headers=headers, method="GET")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def _http_post(path: str, payload: dict, timeout=1860):
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(CONN.url + path, data=data, headers=_headers(), method="POST")
    try:
        # Long enough for the longest wait a tool can ask Peekaboo for (run_until_frame's
        # timeoutMs, up to 30 minutes); Peekaboo answers 504 itself for anything stuck.
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        try:
            return json.loads(e.read().decode("utf-8"))
        except Exception:
            return {"error": f"HTTP {e.code}: {e.reason}"}
    except urllib.error.URLError as e:
        return {"error": f"cannot reach Peekaboo at {CONN.url} ({e.reason}). Is it running with "
                         f"the MCP server enabled? (launch starts one; attach points at another)"}


# ---- session tools ---------------------------------------------------------------------------

SESSION_TOOLS = [
    types.Tool(
        name="launch",
        description=(
            "Start a peekaboo-headless of this bridge's own - no window, a fresh profile in a "
            "temporary folder unless `profile` is given, a private token and a free port - and "
            "send every other tool call to it. The tool list then grows to Peekaboo's. Boot it "
            "with `start` (or run:true here). Shut it down with detach; it also ends with the "
            "bridge. Refused while one is running unless replace:true."),
        inputSchema={
            "type": "object",
            "properties": {
                "document": {"type": "string",
                             "description": "disk image or program the 'start' tool boots"},
                "model": {"type": "string", "description": "machine preset, e.g. A500, A1200"},
                "profile": {"type": "string",
                            "description": "profile folder (annotations, saved states); "
                                           "default: a new temporary one"},
                "run": {"type": "boolean", "description": "start the machine at once"},
                "turbo": {"type": "boolean", "description": "run flat out"},
                "exe": {"type": "string", "description": "path to peekaboo-headless"},
                "replace": {"type": "boolean",
                            "description": "shut down the one launch started before"},
            },
        },
    ),
    types.Tool(
        name="attach",
        description=(
            "Send tool calls to a Peekaboo that is already running - the app with its MCP "
            "server on (Preferences > Claude / MCP), or a peekaboo-headless - by url or port, "
            "with its token. Checks the token before switching. A peekaboo-headless that launch "
            "started is shut down first."),
        inputSchema={
            "type": "object",
            "properties": {
                "url": {"type": "string", "description": "e.g. http://127.0.0.1:7475"},
                "port": {"type": "integer", "description": "a port on 127.0.0.1, instead of url"},
                "token": {"type": "string",
                          "description": "its MCP token (default: PEEKABOO_MCP_TOKEN)"},
            },
        },
    ),
    types.Tool(
        name="detach",
        description=("Stop sending tool calls to Peekaboo. A peekaboo-headless that launch "
                     "started is shut down."),
        inputSchema={"type": "object", "properties": {}},
    ),
]
SESSION_NAMES = {t.name for t in SESSION_TOOLS}


def _find_headless(explicit: str | None):
    exe = "peekaboo-headless.exe" if os.name == "nt" else "peekaboo-headless"
    root = Path(__file__).resolve().parent.parent
    # A download has the bridge in extras/mcp and the program at its top.
    package = root.parent if root.name == "extras" else root
    for c in (explicit, os.environ.get("PEEKABOO_HEADLESS"), package / exe):
        if c and Path(c).is_file():
            return str(Path(c))
    # A source checkout: the most recently built of its presets, so a stale one is not run.
    builds = [p for p in (root / "build" / sub / exe for sub in ("default", "release", "debug"))
              if p.is_file()]
    if builds:
        return str(max(builds, key=lambda p: p.stat().st_mtime))
    found = shutil.which("peekaboo-headless")
    return found or None


def _shutdown_own():
    """Ends the peekaboo-headless launch started, if there is one."""
    proc = CONN.proc
    if proc is None:
        return None
    pid = proc.pid
    if proc.poll() is None:
        try:
            _http_post("/tool", {"name": "shutdown", "args": {}}, timeout=10)
        except Exception:  # noqa: BLE001
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
    CONN.proc = None
    return pid


atexit.register(_shutdown_own)


def _read_announce(proc, timeout_s: float):
    """The one line peekaboo-headless prints on stdout once its server is up."""
    q: queue.Queue = queue.Queue()
    threading.Thread(target=lambda: q.put(proc.stdout.readline()), daemon=True).start()
    try:
        return q.get(timeout=timeout_s)
    except queue.Empty:
        return None


def _launch(args: dict):
    if CONN.proc is not None and CONN.proc.poll() is None:
        if not args.get("replace"):
            return {"error": f"a peekaboo-headless is already running (pid {CONN.proc.pid}); "
                             f"pass replace:true, or detach first"}
        _shutdown_own()
    exe = _find_headless(args.get("exe"))
    if exe is None:
        return {"error": "peekaboo-headless not found: pass exe, or set PEEKABOO_HEADLESS"}
    profile = args.get("profile") or tempfile.mkdtemp(prefix="peekaboo-headless-")
    os.makedirs(profile, exist_ok=True)
    token = secrets.token_hex(16)
    cmd = [exe, "--mcp-token", token, "--mcp-port", "0", "--profile", profile]
    if args.get("model"):
        cmd += ["--model", args["model"]]
    if args.get("turbo"):
        cmd.append("--turbo")
    if args.get("run"):
        cmd.append("--run")
    if args.get("document"):
        cmd.append(os.path.abspath(args["document"]))
    log_path = os.path.join(profile, "peekaboo-headless.log")
    log = open(log_path, "w", encoding="utf-8", errors="replace")
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=log, text=True,
                            stdin=subprocess.DEVNULL)
    line = _read_announce(proc, 60)
    marker = "MCP listening on 127.0.0.1:"
    if not line or marker not in line:
        if proc.poll() is None:
            proc.kill()
        log.close()
        tail = ""
        try:
            tail = Path(log_path).read_text(encoding="utf-8", errors="replace")[-600:]
        except OSError:
            pass
        return {"error": f"peekaboo-headless did not start (exit {proc.poll()}); "
                         f"log {log_path}: {tail}"}
    port = int(line.strip().rsplit(":", 1)[1])
    CONN.url = f"http://127.0.0.1:{port}"
    CONN.token = token
    CONN.proc = proc
    CONN.profile = profile
    CONN.log = log_path
    return {"ok": True, "url": CONN.url, "pid": proc.pid, "profile": profile, "log": log_path,
            "exe": exe, "note": "call start to boot the machine" if not args.get("run") else ""}


def _attach(args: dict):
    if "url" in args and "port" in args:
        return {"error": "give url or port, not both"}
    if "url" in args:
        url = str(args["url"]).rstrip("/")
    elif "port" in args:
        url = f"http://127.0.0.1:{int(args['port'])}"
    else:
        return {"error": "give url or port"}
    token = args.get("token", os.environ.get("PEEKABOO_MCP_TOKEN", ""))
    try:
        tools = _http_get("/tools", url=url, token=token)
    except urllib.error.HTTPError as e:
        return {"error": f"{url} refused the token (HTTP {e.code})"}
    except Exception as e:  # noqa: BLE001
        return {"error": f"cannot reach {url}: {e}"}
    stopped = _shutdown_own()
    CONN.url, CONN.token, CONN.profile, CONN.log = url, token, None, None
    r = {"ok": True, "url": url, "tools": len(tools)}
    if stopped:
        r["shutDown"] = stopped
    return r


def _detach():
    was = CONN.url
    stopped = _shutdown_own()
    CONN.url = None
    r = {"ok": True, "detachedFrom": was}
    if stopped:
        r["shutDown"] = stopped
    return r


# ---- MCP -------------------------------------------------------------------------------------

@server.list_tools()
async def list_tools():
    tools = list(SESSION_TOOLS)
    if not CONN.url:
        return tools
    try:
        manifest = await asyncio.to_thread(_http_get, "/tools")
    except Exception as e:  # noqa: BLE001
        print(f"peekaboo-mcp: failed to fetch tool manifest from {CONN.url}: {e}",
              file=sys.stderr)
        return tools
    for t in manifest:
        if t["name"] in SESSION_NAMES:
            continue
        tools.append(
            types.Tool(
                name=t["name"],
                description=t.get("description", ""),
                inputSchema=t.get("inputSchema", {"type": "object"}),
            )
        )
    return tools


def _text(result):
    if isinstance(result, dict) and "error" in result:
        return [types.TextContent(type="text", text="Error: " + str(result["error"]))]
    return [types.TextContent(type="text", text=json.dumps(result, indent=2))]


@server.call_tool()
async def call_tool(name: str, arguments: dict | None):
    args = arguments or {}
    if name in SESSION_NAMES:
        fn = {"launch": _launch, "attach": _attach, "detach": lambda a: _detach()}[name]
        result = await asyncio.to_thread(fn, args)
        if isinstance(result, dict) and result.get("ok"):
            try:
                await server.request_context.session.send_tool_list_changed()
            except Exception as e:  # noqa: BLE001
                print(f"peekaboo-mcp: could not announce the new tool list: {e}",
                      file=sys.stderr)
        return _text(result)

    if not CONN.url:
        return _text({"error": "not connected to Peekaboo: call launch to start a "
                               "peekaboo-headless, or attach to a running Peekaboo"})
    result = await asyncio.to_thread(_http_post, "/tool", {"name": name, "args": args})

    if isinstance(result, dict) and "image_png_base64" in result:
        # The image is only half of a screenshot result. partialFrame/beam say whether the
        # capture is a whole field, and displayMasks/note say whether layers were filtered out
        # of it -- exactly the things you cannot see by looking at the picture. Returning the
        # ImageContent alone dropped all of them, so a mid-frame capture arrived looking like a
        # program that draws nothing. Text first, so the caveat is read alongside the image.
        meta = {k: v for k, v in result.items() if k != "image_png_base64"}
        content = []
        if meta:
            content.append(types.TextContent(type="text", text=json.dumps(meta, indent=2)))
        content.append(
            types.ImageContent(
                type="image", data=result["image_png_base64"], mimeType="image/png"
            )
        )
        return content
    return _text(result)


async def main():
    async with stdio_server() as (read, write):
        await server.run(
            read, write,
            server.create_initialization_options(
                notification_options=NotificationOptions(tools_changed=True)))


if __name__ == "__main__":
    asyncio.run(main())
