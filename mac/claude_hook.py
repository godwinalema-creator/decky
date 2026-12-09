#!/usr/bin/env python3
"""
Claude Code hook -> Decky Pocket bridge.  Usage (from ~/.claude/settings.json hooks):

    python3 ~/decky/mac/claude_hook.py <EventName>

Reads the hook JSON on stdin and sends a short summary to deck.py (UDP 127.0.0.1:4212).
For PermissionRequest it waits for the Pocket's answer (allow / deny / ask) and prints the
hook decision. If deck.py isn't running, no deck is connected, or nobody answers in time,
it prints nothing and exits 0, so Claude Code falls back to its normal prompt.
Standard library only; never blocks for long when Decky is off.
"""
import json, os, socket, sys, time, uuid

PORT = 4212
WAIT = 90            # seconds to wait for a button press on a permission request


def summary(event, d):
    tool = d.get("tool_name", "")
    ti = d.get("tool_input") or {}
    if tool == "Bash": what = ti.get("command", "")
    elif tool in ("Edit", "Write", "MultiEdit", "NotebookEdit", "Read"): what = os.path.basename(ti.get("file_path", "") or ti.get("notebook_path", ""))
    elif tool == "WebFetch": what = ti.get("url", "")
    elif tool: what = json.dumps(ti)[:120]
    else: what = d.get("message", "") or d.get("prompt", "")[:120]
    return tool, " ".join(str(what).split())[:200]


def main():
    event = sys.argv[1] if len(sys.argv) > 1 else "Unknown"
    try: d = json.load(sys.stdin)
    except Exception: d = {}
    tool, what = summary(event, d)
    msg = {"id": uuid.uuid4().hex[:8], "event": event, "session": d.get("session_id", "")[:8],
           "project": os.path.basename(d.get("cwd", "") or os.getcwd()), "tool": tool, "what": what,
           "ntype": d.get("notification_type", "")}
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    try: s.sendto(json.dumps(msg).encode(), ("127.0.0.1", PORT))
    except OSError: return
    if event != "PermissionRequest": return

    # first an ack (is a deck connected and are approvals on?), then the answer
    s.settimeout(0.6)
    try:
        ack = json.loads(s.recv(2048).decode())
    except (socket.timeout, ValueError, OSError):
        return                                   # Decky off: normal prompt
    if ack.get("answer") == "pass": return
    end = time.time() + WAIT
    while time.time() < end:
        s.settimeout(max(0.1, end - time.time()))
        try: reply = json.loads(s.recv(2048).decode())
        except socket.timeout: return
        except (ValueError, OSError): continue
        if reply.get("id") != msg["id"]: continue
        ans = reply.get("answer")
        if ans in ("allow", "deny"):
            dec = {"behavior": ans}
            if ans == "deny": dec["message"] = "Denied from the Decky Pocket."
            print(json.dumps({"hookSpecificOutput": {"hookEventName": "PermissionRequest", "decision": dec}}))
        return                                   # "ask": fall through to the terminal prompt


if __name__ == "__main__":
    try: main()
    except Exception: pass
    sys.exit(0)
