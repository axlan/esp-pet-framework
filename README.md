# esp-pet-framework

The parts every personal ESP32 project needs, so that a project only contains
what makes it different:

- WiFi setup from a PC or a phone, and recovery without a visit to the device
- MQTT with Home Assistant discovery
- Updates over the network that undo themselves if the new firmware is bad
- Safe mode when the app keeps crashing, and reports of where it crashed
- Typed settings and commands, available over HTTP, MQTT and serial, and from the
  `espet` command line tool or its web page

`components/esp_pet` is the ESP-IDF component. `host` is `espet`, a command
line tool and Python library.

> **Status:** the recovery logic, HTTP API, MQTT and updates are tested on real
> firmware in an emulator. On an ESP32 board, setup, updates, crash recovery and
> WiFi recovery have been run against a real access point. WiFi setup from an
> Android phone, then MQTT setup from a PC over the network, has been tested too,
> and so has `espet setup` over WiFi with a real NetworkManager. Serial commands
> have been tested over the built-in USB port of an ESP32-S3. iPhones, the button,
> and WiFi on chips other than the ESP32 have not been tested. See [Testing](#testing).

## Quick start

Needs Docker and [uv](https://docs.astral.sh/uv/). ESP-IDF 5.5 to 6.1 also
works directly, with `idf.py` in place of `scripts/idf.sh`.

```sh
uv tool install './host[gui]'                  # or ./host, for only the command line
espet init                                     # save your WiFi and broker once

scripts/idf.sh examples/idf_basic build
PORT=/dev/ttyUSB0 scripts/idf.sh examples/idf_basic flash
espet setup --port /dev/ttyUSB0
espet find
```

`--port` needs firmware with `CONFIG_PET_SERIAL=y`, as in this example. Without
`--port`, `espet setup` joins the device's own setup network, for which the PC
needs WiFi and NetworkManager (`nmcli`). A phone works too, as described below.

With pip, the web page is a second package: `pip install ./host ./host/gui`.

`scripts/idf.sh` also takes a project outside this repository, such as `../my-project`.

For work on a project of your own, source `export.sh` from bash or zsh instead:

```sh
. path/to/esp-pet-framework/export.sh
idf.py build                                   # in Docker, for the current folder
espet find                                     # from this checkout, with tab completion
```

`IDF_VERSION` picks the ESP-IDF version, `PORT` the serial port, and `DEVICE_ID` the
device that `espet` uses when there is no `-d`. If ESP-IDF
is installed too, the `export.sh` that was sourced last provides `idf.py`.

Completion also covers the IDs of devices that `espet` has seen in the last 90
days, so run `espet find` once. They are kept in `~/.cache/espet/devices`. To
drop one, delete its file. Without `export.sh`, `espet --install-completion`
sets up completion.

After that, no cable:

```sh
espet ota examples/idf_basic/build/pet-basic.bin -d pet-basic
```

This waits, and tells you whether the device **confirmed** the firmware or
**rolled back**. Confirming takes about a minute. To wait only until the new
firmware runs, add `--no-confirm`. The device still tests it and can roll back,
and it takes no other update until it has confirmed this one.

**From a phone:** join the WiFi network named after the device, such as
`pet-basic-a1b2c3`, and use the page that opens. If none opens, go to
`http://192.168.4.1/pet`. The same page is at `http://<device>/pet` later.

## Your app

```c
#include "esp_pet.h"

static const pet_setting_t LEVEL = {
    .key = "level", .type = PET_INT, .help = "Brightness", .def = "50", .min = 0, .max = 100,
};

static void app_start(void) { /* create your tasks here */ }

void app_main(void)
{
    pet_register_setting(&LEVEL);
    ESP_ERROR_CHECK(pet_start(app_start));   // does not wait for the network
}
```

`espet config set -d my-lamp level=80` now works, and so does the settings page.
[`esp_pet.h`](components/esp_pet/include/esp_pet.h) documents commands, MQTT,
Home Assistant entities and health checks.

Copy the setup from an example: `sdkconfig.pet.defaults` and one of the
partition tables are required.
To save flash, `sdkconfig.pet.defaults` turns off WiFi networks with a user name, TLS
servers, MQTT over WebSocket and the less common public CAs. Your own
`sdkconfig.defaults` can turn them on again.

| Example | For |
|---|---|
| `examples/idf_basic` | ESP-IDF |
| `examples/arduino_component` | Arduino code, with the Arduino core as an ESP-IDF component |
| `examples/platformio_idf` | PlatformIO with `framework = espidf` |

The device is named after `project()` in your `CMakeLists.txt`, here `my-lamp`, and
updates are matched by that name. Use at most 24 characters from `a-z`, `0-9` and `-`.

To tell devices apart, register a command named `identify` that blinks an LED or
similar. `espet gui` then shows a button for it:

```c
static esp_err_t identify(const cJSON *args, cJSON *result, void *ctx)
{
    xTaskNotifyGive(s_led_task);  // return quickly, and blink in a task
    return ESP_OK;
}

static const pet_command_t IDENTIFY = {
    .name = "identify", .help = "Blink the LED", .handler = identify,
};
// before pet_start(): pet_register_command(&IDENTIFY);
```

Three rules keep a device recoverable:

1. **Call `pet_start()` early.** Safe mode cannot protect code that runs before it.
2. **Return from `app_start`.** New firmware is not confirmed before it does.
3. **Register a health check** in `app_start` for each important task, and call
   `pet_health_feed()` in the task. New firmware is not confirmed before every
   check has been fed once. To also notice a task that gets stuck later, call
   `pet_health_set_timeout()` in it once its setup is done. It must then keep
   feeding. When it misses that deadline, the device restarts, and
   `espet crash --full` shows where every task was.

Add your own HTTP routes to `pet_http_server()` in `app_start`. `/` leads to the settings page unless you take it.
The server handles one request at a time. A route that never returns would cut off updates too, so the device
restarts after 2 minutes of that (`CONFIG_PET_HTTP_STUCK_S`).

### Leaving parts out

These Kconfig options, under *ESP Pet framework*, are all on unless noted. An app that
uses a part still compiles without it: the functions then return `ESP_ERR_NOT_SUPPORTED`.

| Option | Without it |
|---|---|
| `CONFIG_PET_MQTT` | No MQTT, and so no Home Assistant |
| `CONFIG_PET_HA` | MQTT without Home Assistant discovery |
| `CONFIG_PET_OTA_SECTORS` | `espet ota` always sends whole images |
| `CONFIG_PET_OTA_PULL` | No `espet release`, and no `update` command |
| `CONFIG_PET_LOG` | No `espet log` |
| `CONFIG_PET_LOG_DEFERRED` | The log is kept as text. It needs no ELF file, but takes more of the buffer, the network and the time of the task that logs |
| `CONFIG_PET_TRACE` (off) | Trace points compile to nothing |
| `CONFIG_PET_SERIAL` (off) | No commands over a cable |

### Faster updates

`espet ota` sends only the 4 KB sectors that changed. But one longer string moves most
of what the linker puts behind it, and all code that refers to that changes too. While
developing, you can have your app linked last, with room to grow. Add this to the
project's `CMakeLists.txt`, after `project()`:

```cmake
include(<path to>/components/esp_pet/app_last.cmake)
```

It is off by default, because it takes up to 70 KB of flash. What changed in
`examples/idf_basic`, an image of about 1 MB:

| Change | Normal | App strings kept apart | App linked last | Both, as in the file |
|---|---|---|---|---|
| A number | 12 KB | 12 KB | 12 KB | 12 KB |
| A longer text | 496 KB | 420 KB | 448 KB | 16 KB |
| One more log line | 976 KB | 908 KB | 452 KB | 20 KB |
| 60 more functions | 988 KB | 916 KB | 516 KB | 132 KB |
| A log line in the framework | 980 KB | 980 KB | 948 KB | 948 KB |

Keeping the strings apart is the compiler option `-fno-merge-constants`. It does little
alone, because the app's code and constants still move everything behind them.

On an ESP32 with a good signal, sending 16 KB takes 1.4 s, 496 KB 6.3 s, and the whole
image 8.7 s. The restart and the check of the new firmware come on top.

### Tracing

With `CONFIG_PET_TRACE=y`, an app can record values and durations with exact times:

```c
#include "esp_pet_trace.h"

PET_TRACE_VALUE("temperature", celsius);   // any number or bool
PET_TRACE_EVENT("button");
PET_TRACE_SCOPE("i2c read");               // until the end of the block
```

`espet trace -d <device>` shows them. With `--seconds 10 -o trace.json` it writes a file
for [ui.perfetto.dev](https://ui.perfetto.dev), which draws them together with the task
that ran on each core. `--crash` shows what led to the last crash.

This works in C, C++ and interrupts. Names stay in the ELF file and take no room on
the device, so `espet` needs that file: see `crash` below. A device that is away for a moment, for
example because it restarts, does not end a trace. Without the option, trace
points compile to nothing.

Task switches fill the buffer (`CONFIG_PET_TRACE_SIZE`) fastest. The setting
`trace_tasks` turns them off. Log lines have a buffer of their own, and are shown
together with the trace.

### Log levels

A log line passes up to three checks. Each can only remove lines, not bring back what
an earlier one removed.

| | Decides | Set with | Default |
|---|---|---|---|
| 1 | Is it in the firmware? | `CONFIG_LOG_MAXIMUM_LEVEL` | info |
| 2 | Is this tag logged at this level? | `log_tags`, or `esp_log_level_set()` in the app | info |
| 3 | Where does it go? | `log_esp` for `espet log`, `log_console` for the serial console | no further limit |

For example, to look into a problem in `my_app` without slowing it down with serial
output, build with `CONFIG_LOG_MAXIMUM_LEVEL_DEBUG=y`, then:

```
espet config set -d <device> log_tags="my_app=debug" log_console=2
```

| Line | `espet log` | Console |
|---|---|---|
| `ESP_LOGW("my_app", ...)` | yes | yes |
| `ESP_LOGI("my_app", ...)` | yes | no: `log_console` |
| `ESP_LOGD("my_app", ...)` | yes | no: `log_console` |
| `ESP_LOGI("other", ...)` | yes | no: `log_console` |
| `ESP_LOGD("other", ...)` | no: `log_tags` | no: `log_tags` |
| `ESP_LOGV("my_app", ...)` | no: not in the firmware | no: not in the firmware |

`log_tags="*=warn,my_app=debug"` also silences everything else but warnings. To go back:

```
espet config set -d <device> log_tags="" log_console=5
```

## What happens when things go wrong

| Situation | Behaviour |
|---|---|
| New device | Opens its setup network at once |
| Power returns before the router does | The app starts, and WiFi connects when it can |
| WiFi gone for 3 minutes | Opens the setup network **and** keeps retrying every minute |
| Router replaced | Add the new network from a phone or `espet setup`. Old ones are kept |
| Internet down, or broker down | Keeps running and retrying. Never restarts for this |
| Connected, but gateway and broker silent for 5 to 6 minutes | Reconnects WiFi |
| New firmware crashes, hangs, or is not healthy within 5 minutes | Returns to the old firmware |
| A task misses its health check timeout, or the HTTP server is stuck for 2 minutes | Restarts, with a core dump. Counts as a crash |
| 3 crashes in a row | Safe mode: network, updates and commands work, your app does not run. Retries after 10 minutes, then after 40, and so on up to a day |
| 3 more crashes in safe mode | Returns to the previous firmware, if there is one |

A device never erases your WiFi settings by itself, unless their part of the flash
has become unreadable. The times are Kconfig options under *ESP Pet framework*.

Ways back, mildest first: `espet rollback`, `espet clear-app` (keeps WiFi and
MQTT), `espet factory-reset`. `CONFIG_PET_BUTTON_GPIO` adds a button: hold 3 s
to open setup, 10 s to erase everything.

## Web page

This is optional: the `gui` in `uv tool install './host[gui]'` installs it with `espet`. Its code is in `host/gui`.

```sh
espet gui
```

opens a page at `http://127.0.0.1:8071` that does what the commands below do: find and
set up devices, settings, commands, WiFi, live log, updates, releases, traces and crashes.
The requests to devices come from `espet`, not from the browser, so it reaches the same
devices, also over MQTT or a cable. A release that it serves ends when it is closed.

Only this PC can open the page. `espet gui --host 0.0.0.0` lets everyone on the network
open it, for example on a phone, at the address that it prints. There is no login, so do
this only on a network you trust. From another PC, forwarding the port is safer:
`ssh -L 8071:127.0.0.1:8071 <pc>`, with `espet gui --no-browser` there.

## `espet`

| Command | Purpose |
|---|---|
| `gui [--host 0.0.0.0] [--port N] [--no-browser]` | The web page |
| `find` | Devices seen by mDNS, MQTT and WiFi scan |
| `setup [--all]` | Connect new devices, through their setup network, or a cable with `--port` |
| `info [--tasks]` | Status, or CPU and stack use per task |
| `config get / set / reset / schema` | Settings |
| `cmd [name] [key=value]` | Run a command, or list them |
| `ota fw.bin`, or with `--all` | Update one device, or all of the project |
| `release fw.bin --serve` | Offer an update through Home Assistant |
| `wifi list / add / forget` | Saved networks. Add the new one *before* replacing a router |
| `log [-f]`, `log --crash` | Last log lines, or those before the last crash |
| `trace [--seconds N] [-o file]`, `trace --crash` | Recorded values, events and task switches |
| `crash [--full]`, `crash --clear` | Where the last crash was, or every task at that moment |
| `rollback`, `clear-app`, `factory-reset`, `reboot`, `coredump` | Recovery |

- Commands for one device take it from `--device` (`-d`), or else from the environment
  variable `DEVICE_ID`: `export DEVICE_ID=my-lamp-a1b2c3`, then `espet info`. This also
  goes for `factory-reset` and the like, which name the device and ask first.
  `ota --all` ignores the variable.
- A device can be named by any unique part of its ID, by address, or by serial
  port, as in `espet info -d /dev/ttyUSB0`. Everything but `ota`, `coredump`, `log`,
  `trace` and `crash --full` works over a cable.
- `--json` goes before the command: `espet --json find`.
- Exit codes: 0 success, 1 error, 2 wrong usage, 3 device not reachable, 4 rolled back.
- `crash` needs the ELF file of the firmware that crashed. `ota` and `release` keep a
  copy of it, and of the image, in `~/.local/share/espet/builds`: the last 30 per project, and those that a
  device ran when `espet` last asked it. For firmware flashed over USB, run `espet info`
  in the project's folder before you build again, or use `--elf build/my-lamp.elf`. It
  runs the tools of an activated ESP-IDF, or else those in the Docker image, which it
  does not download by itself.
- To share these files between PCs, or back them up, set `ESPET_BUILDS` to a folder on
  a network drive. Keep it private: ELF files contain any password compiled in.
  `devices` in there lists what is in use. Delete the file of a device that is gone.
- `log` reads a buffer of the last 4 KB (`CONFIG_PET_LOG_SIZE`), about 150 lines. To
  make it reach further back, keep only warnings with `espet config set
  log_esp=2`. The device keeps numbers and addresses instead of text, so `log` needs
  the ELF file of the firmware, like `crash`. Without that file it shows the raw data.
  With `CONFIG_PET_LOG_DEFERRED=n` the device keeps text.
- A task that logs waits while the line goes out on the serial console, about 5 ms.
  Keeping it for `log` takes a small part of that. `log_console=2` shows only
  warnings on the console, and `log_console=0` nothing.
- `cmd` uses HTTP, and falls back to MQTT if it cannot connect. `--via` picks one.
- `ota` sends only the 4 KB sectors that are different from what is in the slot that it
  updates, and the device keeps the rest. That slot has the firmware from before the
  running one. `espet` has the image of it if it installed it, or found it in the
  current folder. In any other case, and if the result fails the device's check, it
  sends the whole image. [Faster updates](#faster-updates) has a way to make it send less.
  `release` always offers the whole image.
- `release --serve` gives devices this PC's address. If it picks the wrong one,
  set it with `--host`.
- `setup` without `--port` takes this PC off its own WiFi for a moment, and puts
  it back. NetworkManager may allow that only from the desktop, not over SSH:
  see [Permissions](#permissions).
- `MQTT_HOSTNAME`, `MQTT_PORT`, `MQTT_USE_TLS`, `MQTT_USERNAME`,
  `MQTT_PASSWORD`, `ESPET_WIFI_SSID` and `ESPET_WIFI_PASSWORD` override the
  saved configuration.

### Permissions

`espet` and `espet gui` do not need `sudo`. If they are refused something, allow it to
your user once.

**WiFi**, to find and join setup networks. NetworkManager asks polkit, which by default
wants an administrator's password outside a desktop session, as over SSH. This rule
allows your user to scan, to connect, and to add and remove saved networks:

```sh
sudo tee /etc/polkit-1/rules.d/50-espet.rules >/dev/null <<EOF
polkit.addRule(function(action, subject) {
    var allowed = [
        "org.freedesktop.NetworkManager.wifi.scan",
        "org.freedesktop.NetworkManager.network-control",
        "org.freedesktop.NetworkManager.settings.modify.system"
    ];
    if (subject.user == "$USER" && allowed.indexOf(action.id) >= 0) {
        return polkit.Result.YES;
    }
});
EOF
```

It applies at once, to every program your user runs, and not only to `espet`. Check it
from the session that was refused. These three should say `yes`:

```sh
nmcli general permissions | grep -E 'wifi.scan|network-control|modify.system'
```

If they do not, `journalctl -u polkit` shows mistakes in the rule. To undo it, delete the
file. The rule needs polkit 0.106 or later (`pkaction --version`), which Debian has since
version 12 and Ubuntu since 23.10.

**Serial ports**, for `--port`: join the group that owns the port, then log in again.
That is `dialout` on Debian and Ubuntu, and `uucp` on Arch (`ls -l /dev/ttyUSB0`).

```sh
sudo usermod -aG dialout $USER
```

## Interfaces

HTTP, under `/api/pet/`. Every request except GET needs the header `X-Pet: 1`.

| Request | |
|---|---|
| `GET info`, `schema`, `config`, `coredump` | |
| `GET log`, `trace` | Log lines and recorded events, in a format for `espet`. 404 if compiled out |
| `PATCH config` | `{"key": value}`. `null` resets. All or nothing |
| `POST cmd/<name>` | JSON arguments. Numbers and booleans may also be sent as text |
| `POST ota` | Raw image. Optional `X-Pet-Sha256`, and `X-Pet-Force: 1` for another project's image |
| `POST ota` with `X-Pet-Base` and `X-Pet-Size: <image size>` | Only what is different from the image in the other slot. `X-Pet-Base` is its `other_elf_sha256` in `info`. One bit per 4 KB sector of the new image, lowest first, then the sectors with a 1, the last one filled up with `0xff`. The first sector has to be there |

MQTT:

| Topic | |
|---|---|
| `pet/<id>/status` | `online` or `offline`, retained |
| `pet/<id>/info`, `state`, `update` | Retained JSON |
| `pet/<id>/crash` | Task, reason and backtrace of the last crash. Retained until `clear-coredump` |
| `pet/<id>/cmd/<name>` → `pet/<id>/resp` | JSON arguments. An optional `_id` is returned in the reply |
| `pet/<project>/release` | `{"version", "url", "sha256"}`, retained |

Serial console, with `CONFIG_PET_SERIAL=y`: a line with a command and its JSON
arguments, such as `wifi-add {"ssid": "home", "password": "secret"}`. The reply is
the line that starts with `@pet `. An optional `_id` is returned in it. This works
from any serial monitor. It costs about 16 KB of flash and 13 KB of RAM, and the
app must not read the console port itself.

`info`, `schema`, `config-get` and `config-set` are commands too, so that MQTT and serial can
do what HTTP does.

mDNS: `_esp-pet._tcp`.

## Security

There is **no login**. Use it only on a network you trust:

- Anyone on your network can read settings other than secrets, run commands and
  replace the firmware.
- With `CONFIG_PET_SERIAL=y`, anyone who can plug in a cable can change settings and
  run commands.
- The setup network is open by default, and firmware can be replaced through it
  too. `CONFIG_PET_SETUP_AP_PASSWORD` sets a password.
- A web page you visit while on the same network cannot use `/api/pet/`: writes
  need a header that browsers do not send across sites, and requests must name the
  device by its IP address or its ID, alone or with a domain such as `<id>.local`.
  So keep the ID off public pages. This does not cover your own routes.
- `espet gui` has no login either. It answers only this PC unless started with
  `--host`, and refuses requests from other web pages, but other users of the same PC
  can use it. It never shows saved passwords.
- MQTT passwords and WiFi keys are not encrypted in flash.
- The log can be read by anyone on your network. Do not log secrets, or set
  `CONFIG_PET_LOG=n`.

## Limits

- ESP-IDF 5.5 to 6.1. Arduino code needs 5.5, until version 4 of the Arduino core.
- Up to 5 saved networks.
- 4 MB of flash or more.
- Arduino IDE and PlatformIO's `framework = arduino` are not supported. Their
  prebuilt libraries fix the settings that rollback depends on.
- A confirmed firmware that crashes *before* `pet_start()` needs a USB cable.
- An existing project needs one USB flash, for the partition table.
- Flash writes during an update briefly stall both cores.
- JSON nests at most 20 levels deep, also where the app uses cJSON itself. More could
  overflow a task's stack.
- MQTT subscriptions last until restart. If a topic is a setting, call
  `pet_restart(3000)` in its `on_change`. A shorter delay can lose the reply on a
  slow link.

## Testing

```sh
# Recovery rules, with a fake clock
cmake -S tests/policy -B tests/policy/build && cmake --build tests/policy/build && ctest --test-dir tests/policy/build

# Host tool, against a fake device
uv run --project host pytest host/tests host/gui/tests

# Real firmware in QEMU, driven by the real host tool. Takes several minutes
scripts/idf.sh tests/qemu/app build
scripts/idf.sh tests/qemu/app -B build/text -DSDKCONFIG=build/text/sdkconfig -DPET_VARIANT=text build
uv run --project host pytest tests/qemu -n 3

# Everything optional off, and the app linked last. This is only built
scripts/idf.sh tests/variants build
```

[`tests/hardware/README.md`](tests/hardware/README.md) lists what still needs a
board and a router.
