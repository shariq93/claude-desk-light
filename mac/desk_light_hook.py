#!/usr/bin/env python3
"""Claude Code hook -> Claude desk light (ESP32 on the home LAN).

Reads the hook JSON that Claude Code passes on stdin and sends a tiny state message
to the board. It reads nothing else: no login, no token, no API calls, LAN only.
Returns at once (sends in a forked child) so it never slows Claude down.

Board address: env DESK_LIGHT_HOST, else ~/.config/claude-desk-light/host, else desklight.local
"""
import json, os, socket, sys, urllib.request

def board_host():
    h = os.environ.get("DESK_LIGHT_HOST")
    if h:
        return h.strip()
    try:
        with open(os.path.expanduser("~/.config/claude-desk-light/host")) as f:
            return f.read().strip() or "desklight.local"
    except OSError:
        return "desklight.local"

def short_target(inp):
    for key in ("file_path", "notebook_path", "path", "pattern", "url"):
        v = inp.get(key) if isinstance(inp, dict) else None
        if isinstance(v, str) and v:
            return os.path.basename(v.rstrip("/")) or v
    return ""

def ask_text(tool, inp):
    """What Claude wants to do, short enough for the desk screen (3 lines)."""
    if not tool:
        return "Permission needed"
    what = ""
    if isinstance(inp, dict):
        what = inp.get("command") or inp.get("description") or short_target(inp) or inp.get("prompt", "")
    what = " ".join(str(what).split())  # one line, no extra spaces
    return f"Allow {tool}: {what}" if what else f"Allow {tool}?"

def to_state(ev):
    name = ev.get("hook_event_name", "")
    tool = ev.get("tool_name", "")
    if name in ("UserPromptSubmit", "SessionStart"):
        return ("work", "Thinking") if name == "UserPromptSubmit" else None
    if name in ("PreToolUse", "PostToolUse"):
        tgt = short_target(ev.get("tool_input") or {})
        return "work", f"{tool} · {tgt}" if tgt else tool
    if name == "PermissionRequest":
        return "need", ask_text(tool, ev.get("tool_input") or {})
    if name == "Notification":
        ntype = ev.get("notification_type", "")
        msg = ev.get("message", "") or "Claude needs you"
        # "waiting for your input" after a finished turn is not a question: keep showing Done
        if ntype == "idle_prompt" or "waiting for your input" in msg.lower():
            return None
        return "need", msg
    if name == "Stop":
        return "done", "Your turn"
    if name == "SessionEnd":
        return "end", ""
    return None

def main():
    try:
        ev = json.load(sys.stdin)
    except Exception:
        return
    st = to_state(ev)
    if not st:
        return
    cwd = ev.get("cwd") or os.getcwd()
    body = json.dumps({
        "session": str(ev.get("session_id", "default"))[:47],
        "project": os.path.basename(cwd.rstrip("/"))[:31],
        "state": st[0],
        "detail": st[1][:120],
    }).encode()
    if os.fork():          # parent returns to Claude Code immediately
        return
    try:
        host = board_host()
        try:  # IPv4 only: macOS waits ~5 s for an IPv6 answer the board never gives
            host = socket.getaddrinfo(host, 80, socket.AF_INET)[0][4][0]
        except OSError:
            pass
        req = urllib.request.Request(f"http://{host}/event", data=body,
                                     headers={"Content-Type": "application/json"})
        urllib.request.urlopen(req, timeout=2).read()
    except Exception:
        pass               # board off or away: ignore quietly

if __name__ == "__main__":
    main()
    sys.exit(0)
