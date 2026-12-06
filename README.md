# focus

A tiny Windows background app that reports which application you are using to an MQTT broker,
for screen-time logging and home automation.

- **One ~45 KB exe** plus `focus.ini`. No installer, no runtime, no DLLs beyond what Windows ships.
- **Event driven:** it sleeps until the foreground window changes. No polling loop, no threads,
  ~0% CPU and a working set of about 1–2 MB, so it stays out of the way of games.
- **Tray icon only:** right-click (or click) it for **About** and **Close**. Hovering shows whether it is connected to the broker.

## What it reports

When an app has stayed in front for `settle_seconds` (default 60), focus publishes it, **retained**, to
`topic` (default `ggpc/activity/focus`):

```json
{"app":"chrome.exe","title":"YouTube - Google Chrome","idle":false,"fullscreen":false}
```

| Field        | Meaning |
|--------------|---------|
| `app`        | The exe of the foreground window. For Store apps, the real app rather than `ApplicationFrameHost.exe`. If the process can't be read (some anti-cheat), the window class. `none` when nothing has focus. |
| `title`      | The window title. For Chrome and Edge, that is the active tab's title. |
| `idle`       | `true` after `idle_seconds` (default 300) without keyboard or mouse input. Never `true` while a fullscreen app is in front, because gamepad and flight-stick input doesn't count as input to Windows. |
| `fullscreen` | The foreground window covers its whole monitor (game, video). |

It also publishes `online` (retained) to `<topic>/status` when it connects. When it disconnects, the
status becomes `offline`: either focus sends it on a clean exit or sleep, or the broker sends it itself
(MQTT Last Will) if the PC crashes or the network drops. A watcher can use this as PC-on time.

### How a switch gets reported (the settle rule)

- Every foreground change restarts a `settle_seconds` timer.
- When the timer fires, focus compares what's in front now with what it last sent. If it differs, it
  publishes it. Then the timer starts over.

So alt-tabbing to the calculator for a few seconds and back is never reported. If you keep switching
faster than `settle_seconds`, nothing is sent until you settle. Each report arrives `settle_seconds` late,
but that applies equally to every start and end, so durations computed from message times are still right.
The same timer also picks up title changes, such as switching Chrome tabs, at most once per period.

## Setup

1. Put `focus.exe` in a folder of its own, e.g. `C:\Tools\focus\`.
2. Run it once. It creates a default `focus.ini` next to itself and tells you to fill it in.
3. Edit `focus.ini` (all settings are explained inside; `focus_sample.ini` in this repo is the same file).
   Set at least `host` and `password`.
4. Run it again. It now runs in the background. Starting it a second time does nothing.
5. **Autostart:** press Win+R, type `shell:startup`, and put a shortcut to `focus.exe` there.

To stop it, right-click the tray icon → **Close**. It publishes `offline` before exiting.

> `focus.ini` holds your broker password. It is in `.gitignore`: never commit it.

## A broker user of its own (recommended)

The same broker controls your Tasmota devices. Give focus a user that can **only publish its own topics**,
so a leaked `focus.ini` can't switch anything off.

On the Mosquitto host:

```sh
mosquitto_passwd -b /etc/mosquitto/passwd focus 'a-new-password'
```

and in the ACL file:

```
user focus
topic write ggpc/#
```

**Careful:** if your Mosquitto doesn't use an ACL file yet, turning one on (`acl_file` in
`mosquitto.conf`) denies everything not listed. Add entries for your existing users (Tasmota, OctoPi,
Home Assistant / openHAB) at the same time, e.g. `user tasmota` + `topic readwrite #`. Then restart Mosquitto.

## Log

focus writes `focus.log` next to the exe. Open it from the tray menu → **Open log**. Example:

```
2026-12-06 19:40:02  started: broker hab.gesli.net:1883 as 'ozgur', settle 60 s, idle 300 s
2026-12-06 19:40:02  connected to hab.gesli.net:1883
2026-12-06 19:40:02  sent {"app":"explorer.exe","title":"focus","idle":false,"fullscreen":false}
2026-12-06 19:41:10  switched to chrome.exe
2026-12-06 19:41:15  switched to FlightSimulator.exe
2026-12-06 19:42:15  sent {"app":"FlightSimulator.exe","title":"Microsoft Flight Simulator","idle":false,"fullscreen":true}
2026-12-06 20:05:44  connection lost (no keepalive reply), reconnecting
2026-12-06 20:06:14  cannot reach hab.gesli.net:1883 (no answer within 5 s, or connection refused)  (retrying every 30 s, repeats not logged)
2026-12-06 20:09:44  connected to hab.gesli.net:1883
```

- **Events logged:** start, every foreground switch, every published state, connection problems, sleep/resume, close and shutdown.
- **Retries:** if the broker is unreachable, focus retries every 30 seconds, but a repeated identical error is logged only once.
- **Sleep/resume:** after waking from sleep it reconnects right away.
- **Size cap:** past 256 KB, the log moves to `focus.log.1` and a new one starts, so at most ~512 KB is ever kept.
- **DebugView:** the same lines also go to `OutputDebugString`, for Microsoft's free
  [DebugView](https://learn.microsoft.com/sysinternals/downloads/debugview).

## Building

GitHub Actions builds `focus.exe` on every push (`.github/workflows/build.yaml`). Download it from the
run's **Artifacts** section. To build it yourself on Linux or macOS with MinGW-w64:

```sh
x86_64-w64-mingw32-windres res/focus.rc -O coff -o focus_res.o
x86_64-w64-mingw32-gcc -std=gnu11 -Wall -Wextra -Os -s -static -municode -mwindows main.c focus_res.o -o focus.exe -lws2_32 -lshell32
```

The tray icon is `res/focus.ico`, generated by `res/make_icon.py`.

The MQTT client is built into `main.c` (MQTT 3.1.1, QoS 0, publish only).
