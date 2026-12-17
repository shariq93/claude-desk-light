# Claude desk light

A small desk screen that shows what [Claude Code](https://claude.com/claude-code) is doing, with a pair of glowing eyes.

![The desk light going through Working, Needs you, Done and Idle](docs/eyes.gif)

| State | Colour | What the eyes do |
|---|---|---|
| **Working** | green | focused, code scrolling inside the eyes, now and then thinking or an "aha" |
| **Needs you** | amber | pop wide open, a pulsing ring, glance down at the question shown below; impatient after 30 s, sad after 2 min |
| **Done** | blue | a happy bounce with confetti, then calm happy eyes, now and then hearts, stars or a wink |
| **Idle** | grey | sleepy, drifting "z", looking around, playing peekaboo |

A long job (over 15 minutes) gets heavy eyelids and a sweat drop. The strip at the bottom shows the
project, the full permission question (for example `Allow Bash: npm test`), the elapsed time, and a dot
per session when several run at once.

Not affiliated with Anthropic. A hobby project built on Claude Code's documented [hooks](https://code.claude.com/docs/en/hooks).

## Safe by design
Claude Code hooks run `mac/desk_light_hook.py`, which sends a tiny JSON message to the board over your
home WiFi. It never reads your Claude login or token, never calls any API, and nothing leaves your
home network. The board only listens on the LAN.

## Hardware
- **ESP32-2432S028** ("Cheap Yellow Display", 2.8" ILI9341 320x240, XPT2046 resistive touch). About 5 V / 0.25 A over micro-USB.
- Optional: a small speaker on the board's speaker socket for soft tones.

## Firmware
`firmware/` is a PlatformIO project (espressif32 6.9.0, Arduino_GFX 1.4.9, ArduinoJson 7, WiFiManager).

1. Make a WiFi update key: `cp firmware/ota.ini.example firmware/ota.ini` and put a random key in it
   (`python3 -c "import secrets; print(secrets.token_hex(16))"`). `ota.ini` is git-ignored; keep it private.
2. First flash over USB: `pio run -d firmware -t upload`
3. On first start, join the WiFi **DeskLight-Setup** with your phone and pick your home WiFi.
4. Later updates over WiFi: `firmware/tools/ota.sh` (or `firmware/tools/ota.sh <board-ip>`), about 20 s.

The board answers at `desklight.local`; its IP is also shown on the Idle screen.

### Touch
- Tap: the eyes look there. Tap an eye: "ouch". Double-tap: dizzy. Rest a finger on it: it giggles.
- Hold 2 s: menu (Sound on/off, Clear finished sessions, Back).
- Tap the bottom strip: show the next session for 60 s.
- Hold 10 s: forget WiFi and restart setup.

## Hooks
Add these to `~/.claude/settings.json` (change the path to where you cloned this repo):

```json
{
  "hooks": {
    "UserPromptSubmit": [{ "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }],
    "PreToolUse": [{ "matcher": "*", "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }],
    "PostToolUse": [{ "matcher": "*", "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }],
    "PermissionRequest": [{ "matcher": "*", "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }],
    "Notification": [{ "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }],
    "Stop": [{ "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }],
    "SessionEnd": [{ "hooks": [{ "type": "command", "command": "python3 \"/path/to/claude-desk-light/mac/desk_light_hook.py\"" }] }]
  }
}
```

Mapping: UserPromptSubmit / PreToolUse / PostToolUse → working, PermissionRequest and permission
Notifications → needs you, Stop → done, SessionEnd → session removed. The script returns at once and
sends in the background, so it never slows Claude down.

If `desklight.local` is slow to resolve, put the board's IP in `~/.config/claude-desk-light/host`
(or set `DESK_LIGHT_HOST`).

**Removing the hooks:** `mac/remove_hooks.sh` removes only the desk light entries (needs `jq`) and keeps a backup.

## API (LAN only)
- `POST /event` with `{"session","project","state":"work|need|done|end","detail"}`
- `GET /state`: version, uptime, memory and the current sessions
- `POST /update`: WiFi firmware update, used by `tools/ota.sh` (needs the key)

Try it by hand:
```bash
curl -H 'Content-Type: application/json' -d '{"session":"t1","project":"demo","state":"need","detail":"Allow Bash: npm test"}' http://desklight.local/event
```

Or play the whole show (every state, two sessions, about 70 s), handy for showing it to someone:
```bash
python3 mac/demo.py            # or: python3 mac/demo.py 192.168.1.50
```

## Sound
A soft blip when Claude starts, a rising two-note call when it needs you, a falling chime when done.
Levels are in `playSound()` in `firmware/src/main.cpp`. Turn sound off from the hold menu.

## Licence
MIT (see `LICENSE`). Fonts: Manrope, SIL Open Font License 1.1 (`firmware/src/fonts/OFL.txt`).
`firmware/attic/` keeps an earlier low-poly owl version of the firmware for reference (not built).
