# focus

A tiny Windows background app that reports which application you are using to an MQTT broker,
for screen-time logging and home automation.

- **One ~55 KB exe** plus `focus.ini`. No installer, no runtime, no DLLs beyond what Windows ships.
- **Event driven:** it sleeps until the foreground window changes. No polling loop, no threads,
  ~0% CPU and a working set of about 1–2 MB, so it stays out of the way of games.
- **Tray icon only:** click it for **Show log**, **Update**, **About** and **Close**. Hovering shows whether it is connected to the broker, and why not if it isn't.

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
4. Run it again. It now runs in the tray. Starting it while it is already running does nothing: the new copy exits.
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

Nothing is written to disk. focus keeps the **last 50 events in memory**. To see them, use the tray menu → **Show log**:

```
06-12 19:40:02  started: broker hab.gesli.net:1883 as 'ozgur', settle 60 s, idle 300 s
06-12 19:40:02  connected to hab.gesli.net:1883
06-12 19:41:10  switched to chrome.exe
06-12 19:41:15  switched to FlightSimulator.exe
06-12 19:42:15  sent {"app":"FlightSimulator.exe","title":"Microsoft Flight Simulator","idle":false,"fullscreen":true}
06-12 20:05:44  connection lost (no keepalive reply), reconnecting
06-12 20:06:14  cannot reach hab.gesli.net:1883 (...)  (retrying every 30 s, repeats not logged)
06-12 20:09:44  connected to hab.gesli.net:1883
```

The window updates live while it's open. The log is cleared when focus exits. If the broker is unreachable,
focus retries every 30 seconds, but a repeated identical error is logged only once. The tray tooltip also shows
the current error.

The same lines go to `OutputDebugString`, so Microsoft's free
[DebugView](https://learn.microsoft.com/sysinternals/downloads/debugview) can stream them as well.

## Updating

Tray menu → **Update**:

- **Already on the latest release:** shows "Up to date already".
- **A newer release exists:** downloads it as `focus.exe.new`, checks that it is a valid Windows program, and shows
  "New version downloaded. Restart focus to update."

The next time focus starts (tray → **Close** and start it again, or at your next login), it swaps the new exe
in and shows a "focus updated" notification.

Nothing happens unless you click **Update**: there are no background checks. The web library (`winhttp.dll`)
is loaded only while updating, and the update code adds about 6 KB to the exe.

## Versions

Versions are `major.minor.build`, e.g. `0.9.1`.

- **major.minor:** the `VERSION` file. Edit it (e.g. to `1.0`) to start a new version.
- **build:** counts up by one with every commit, and goes back to 1 when `VERSION` changes.

The version appears in **About**, in the log, and in the exe's Properties → Details.

Every push to `main` publishes a GitHub Release (`v0.9.1`, `v0.9.2`, …), which is what **Update** downloads.
Pushes to other branches produce test builds marked `-dev`, downloadable from the Actions run's **Artifacts**.

## Building

GitHub Actions builds `focus.exe` on every push (`.github/workflows/build.yaml`). To build it yourself on Linux
or macOS with MinGW-w64:

```sh
./build.sh
```

The tray icon is `res/focus.ico`, generated by `res/make_icon.py`. The version details are in `res/focus.rc`.
The MQTT client is built into `main.c` (MQTT 3.1.1, QoS 0, publish only).
