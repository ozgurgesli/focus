# focus

A tiny Windows background app that reports which application you are using to an MQTT broker,
for screen-time logging and home automation.

- **One 24 KB exe** plus `focus.ini`. No installer, no runtime, no DLLs beyond what Windows ships.
- **Event driven:** it sleeps until the foreground window changes. No polling loop, no threads,
  ~0% CPU and a working set of about 1–2 MB, so it stays out of the way of games.
- **No window, no tray icon.**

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

To stop it, end `focus.exe` in Task Manager.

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

## Troubleshooting

focus writes short diagnostics (`connected`, `broker refused connection`, each published state) with
`OutputDebugString`. To see them, run Microsoft's free
[DebugView](https://learn.microsoft.com/sysinternals/downloads/debugview). Without a viewer attached,
this costs nothing.

If the broker is unreachable, focus retries every 30 seconds. After sleep/resume it reconnects right away.

## Building

GitHub Actions builds `focus.exe` on every push (`.github/workflows/build.yaml`). Download it from the
run's **Artifacts** section. To build it yourself on Linux or macOS with MinGW-w64:

```sh
x86_64-w64-mingw32-gcc -std=gnu11 -Wall -Wextra -Os -s -static -municode -mwindows main.c -o focus.exe -lws2_32
```

The MQTT client is built into `main.c` (MQTT 3.1.1, QoS 0, publish only).
