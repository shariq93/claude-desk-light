"""Show off the desk light: plays every state with pretend Claude sessions (about 70 s).
Usage: python3 demo.py [desk light address] [seconds to wait first]"""
import json, sys, time, urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "desklight.local"
WAIT = float(sys.argv[2]) if len(sys.argv) > 2 else 0


def ev(session, state, detail=None, project="demo"):
    body = {"session": session, "project": project, "state": state}
    if detail:
        body["detail"] = detail
    req = urllib.request.Request(f"http://{HOST}/event", json.dumps(body).encode(),
                                 {"Content-Type": "application/json"})
    urllib.request.urlopen(req, timeout=3).read()


def step(text, secs):
    print(text, flush=True)
    time.sleep(secs)


time.sleep(WAIT)
try:
    ev("demo-1", "end"); ev("demo-2", "end")
    step("1. Waiting: Claude is idle", 2)
    ev("demo-1", "work", "Read main.cpp", "website")
    step("2. Working: reading and editing", 4)
    ev("demo-1", "work", "Edit page.h", "website")
    step("   ...still working", 4)
    ev("demo-1", "work", "Bash: npm test", "website")
    step("   ...running tests", 4)
    ev("demo-1", "need", "Allow Bash: git push origin main", "website")
    step("3. Needs you: asking permission (sound + amber eyes)", 12)
    ev("demo-1", "work", "Bash: git push", "website")
    step("4. Back to work after you allow it", 4)
    ev("demo-1", "done", "Pushed 3 commits", "website")
    step("5. Done: happy eyes and confetti", 10)
    ev("demo-2", "work", "Write README.md", "docs")
    step("6. A second session starts working (see the strip at the bottom)", 6)
    ev("demo-1", "need", "Allow Edit: index.html", "website")
    step("7. Two sessions: the one that needs you comes first", 10)
    ev("demo-1", "done", "Saved index.html", "website")
    ev("demo-2", "done", "README updated", "docs")
    step("8. Both done", 8)
finally:
    ev("demo-1", "end"); ev("demo-2", "end")
    print("Demo over. Try touching it: tap an eye = ouch, tap elsewhere = it looks there,")
    print("double tap = dizzy, rest a finger on it = giggles.")
