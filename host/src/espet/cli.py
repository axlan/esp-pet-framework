"""The `espet` command."""

from __future__ import annotations

import json
import signal
import sys
import tempfile
import time
import webbrowser
from collections.abc import Callable
from dataclasses import asdict
from pathlib import Path
from typing import Annotated, Any, Optional

import typer

from . import builds, crash as crashes, discover, known, ops, release as rel, settings, setup as prov, softap, trace as traces
from .broker import Broker
from .cable import is_port
from .elf import Elf
from .errors import EspetError, NotFound, Rejected
from .image import Image
from .ops import connect

app = typer.Typer(no_args_is_help=True, help="Set up, configure and update esp_pet devices.", pretty_exceptions_enable=False)
config_app = typer.Typer(no_args_is_help=True, help="Read and change device settings.")
wifi_app = typer.Typer(no_args_is_help=True, help="Manage a device's saved networks.")
app.add_typer(config_app, name="config")
app.add_typer(wifi_app, name="wifi")

DEVICE_ID = "DEVICE_ID"  # the environment variable that takes the place of --device


def device_option(help: str) -> Any:
    return typer.Option("--device", "-d", help=help, envvar=DEVICE_ID, autocompletion=known.complete)


DeviceOpt = Annotated[str, device_option("Device ID, a unique part of it, an address, or a serial port")]
YesOpt = Annotated[bool, typer.Option("--yes", "-y", help="Do not ask for confirmation")]


class Out:
    json = False


def emit(data: Any, text: str = "") -> None:
    """The result: JSON or text, on stdout."""
    print(json.dumps(data) if Out.json else text)


def note(text: str) -> None:
    """Progress, on stderr so that it never mixes with the result."""
    print(text, file=sys.stderr)


@app.callback()
def main_options(json_: Annotated[bool, typer.Option("--json", help="Print results as JSON")] = False) -> None:
    Out.json = json_


def table(rows: list[list[str]]) -> str:
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    return "\n".join("  ".join(c.ljust(w) for c, w in zip(r, widths)).rstrip() for r in rows)


def parse_pairs(pairs: list[str]) -> dict[str, str]:
    out = {}
    for p in pairs:
        key, sep, value = p.partition("=")
        if not sep or not key:
            raise EspetError(f"'{p}' is not key=value")
        out[key] = value
    return out


def run_command(name: str, command: str, args: dict[str, str], via: str = "auto") -> dict:
    return ops.run_command(name, command, args, via, note)


def read_schema(name: str, via: str = "auto") -> dict:
    return ops.run_command(name, "schema", {}, via, note, direct=lambda d: d.schema())


def simple(name: str, command: str, done: str, args: dict[str, str] | None = None) -> None:
    result = run_command(name, command, args or {})
    emit({"ok": True, "result": result}, done)


def confirm(question: str, yes: bool) -> None:
    if not yes:
        typer.confirm(question, abort=True, err=True)


# ------------------------------------------------------------------ commands


@app.command()
def init() -> None:
    """Save this network's WiFi and broker, for setting up devices."""
    s = settings.load()
    s.wifi.ssid = typer.prompt("WiFi network", default=s.wifi.ssid or None)
    s.wifi.password = typer.prompt("WiFi password", hide_input=True, default=s.wifi.password, show_default=False)
    s.mqtt.host = typer.prompt("MQTT broker (empty for none)", default=s.mqtt.host)
    if s.mqtt.host:
        s.mqtt.tls = typer.confirm("Use TLS?", default=s.mqtt.tls)
        s.mqtt.port = typer.prompt("MQTT port (0: standard)", default=s.mqtt.port, type=int)
        s.mqtt.user = typer.prompt("MQTT user (empty for none)", default=s.mqtt.user)
        if s.mqtt.user:
            s.mqtt.password = typer.prompt("MQTT password", hide_input=True, default=s.mqtt.password, show_default=False)
    p = settings.save(s)
    emit({"path": str(p)}, f"Saved to {p}")


@app.command()
def find(
    timeout: Annotated[float, typer.Option(help="Seconds to listen for mDNS")] = 3,
) -> None:
    """List devices on the network, the broker, and in setup mode."""
    devices, problems = discover.find(settings.load(), timeout)
    for p in problems:
        note(f"warning: {p}")
    if not softap.available():
        note("note: nmcli is not installed, so setup access points are not listed")
    rows = [["ID", "VERSION", "STATE", "ADDRESS", "MQTT", "SETUP"]]
    for d in devices:
        mqtt = {None: "-", True: "online", False: "offline"}[d.mqtt]
        rows.append([d.id, d.version or "-", d.state or "-", d.host or "-", mqtt, "access point" if d.setup_ap else "-"])
    emit([d.as_dict() for d in devices], table(rows) if devices else "No devices found.")


@app.command()
def setup(
    port: Annotated[Optional[str], typer.Option(help="Serial port of the device")] = None,
    ap: Annotated[Optional[str], typer.Option(help="Setup access point of the device")] = None,
    all_: Annotated[bool, typer.Option("--all", help="Set up every device that needs it")] = False,
    ssid: Annotated[Optional[str], typer.Option(help="WiFi network to join")] = None,
    password: Annotated[Optional[str], typer.Option(help="WiFi password", envvar="ESPET_WIFI_PASSWORD")] = None,
    ap_password: Annotated[str, typer.Option(help="Password of the setup access point")] = "",
    name: Annotated[Optional[str], typer.Option(help="Friendly name")] = None,
    set_: Annotated[Optional[list[str]], typer.Option("--set", help="Setting, as key=value. Repeatable")] = None,
) -> None:
    """Connect new devices to WiFi and MQTT.

    With --port, over a cable. Otherwise through their setup access points, for
    which this PC needs WiFi and NetworkManager. Without --ap, looks for them.
    """
    cfg = settings.load()
    if ssid is not None:
        if ssid != cfg.wifi.ssid:
            cfg.wifi.password = ""  # belongs to the other network
        cfg.wifi.ssid = ssid
    if password is not None:
        cfg.wifi.password = password
    extra: dict[str, Any] = dict(parse_pairs(set_ or []))
    if name:
        extra["name"] = name
    if sum(map(bool, (port, ap, all_))) > 1:
        raise EspetError("use only one of --port, --ap and --all")
    if all_ and name:
        raise EspetError("--name would give every device the same name")

    if port or ap:
        targets = [port or ap]
    else:
        note("Looking for devices that need setup")
        targets = [d.id for d in discover.access_points()]
        if not targets:
            hint = "" if softap.available() else (
                " This PC cannot scan for setup access points (nmcli is not installed)."
                " Use --port for a cable. To use a phone, join the WiFi network named <project>-<6 digits> and follow the page that opens."
            )
            raise NotFound("no device in setup mode found." + hint)
        if len(targets) > 1 and not all_:
            raise EspetError(f"found several devices, choose one or use --all: {', '.join(targets)}")

    results, failed = [], None
    for target in targets:
        try:
            r = prov.over_cable(target, cfg, extra, note) if port else prov.over_ap(target, cfg, extra, ap_password, note)
            results.append({"ok": r.mqtt is not False, "id": r.id, "host": r.host, "mqtt": r.mqtt})
        except EspetError as e:
            failed = e
            results.append({"ok": False, "target": target, "error": str(e)})
    if failed and len(targets) == 1:
        raise failed
    lines = []
    for r in results:
        if "error" in r:
            lines.append(f"{r['target']}: failed: {r['error']}")
        else:
            state = {True: ", MQTT connected", False: ", but MQTT did NOT connect", None: ""}[r["mqtt"]]
            lines.append(f"{r['id']} is online at {r['host']}{state}")
    emit(results, "\n".join(lines))
    if not all(r["ok"] for r in results):
        raise typer.Exit(1)


@app.command()
def info(
    device: DeviceOpt,
    tasks: Annotated[bool, typer.Option("--tasks", help="Measure CPU use per task")] = False,
    seconds: Annotated[float, typer.Option(help="How long to measure")] = 5,
) -> None:
    """Show a device's status."""
    with connect(device) as dev:
        if not tasks:
            i = ops.info(dev)
            flat = [[k, str(v)] for k, v in i.items() if not isinstance(v, dict)]
            flat += [[f"{k}.{k2}", str(v2)] for k, v in i.items() if isinstance(v, dict) for k2, v2 in v.items()]
            emit(i, table(flat))
            return
        out = ops.measure_tasks(dev, seconds)
    rows = [["TASK", "PRIORITY", "STACK FREE", "CPU %"]]
    rows += [[t["name"], str(t["priority"]), str(t["stack_free"]), f"{t['cpu_percent']:.2f}"] for t in out]
    emit(out, table(rows) + "\nCPU is a percentage of one core.")


@config_app.command("get")
def config_get(device: DeviceOpt, key: Annotated[Optional[str], typer.Argument()] = None) -> None:
    """Show settings. Secrets show only whether they are set."""
    with connect(device) as dev:
        c = dev.config()
    values = {**c["framework"], **c["app"]}
    if key:
        if key in c["secrets"]:
            raise EspetError(f"{key} is secret and cannot be read")
        if key not in values:
            raise EspetError(f"no setting named {key}")
        emit(values[key], str(values[key]))
        return
    rows = [[k, json.dumps(v)] for k, v in values.items()]
    rows += [[k, "(secret, set)" if v else "(secret, not set)"] for k, v in c["secrets"].items()]
    emit(c, table(rows))


@config_app.command("set")
def config_set(device: DeviceOpt, values: Annotated[list[str], typer.Argument(help="key=value ...")]) -> None:
    """Change settings. All of them are applied, or none."""
    with connect(device) as dev:
        c = dev.set_config(parse_pairs(values))
    emit(c, "Saved.")


@config_app.command("reset")
def config_reset(device: DeviceOpt, keys: Annotated[list[str], typer.Argument()]) -> None:
    """Return settings to their defaults."""
    with connect(device) as dev:
        emit(dev.set_config(dict.fromkeys(keys)), "Reset.")


@config_app.command("schema")
def config_schema(device: DeviceOpt) -> None:
    """Describe every setting."""
    s = read_schema(device)["settings"]
    emit(s, table([["KEY", "TYPE", "DEFAULT", "HELP"]] + [[d["key"], d["type"], json.dumps(d.get("default", "-")), d["help"]] for d in s]))


@app.command()
def cmd(
    device: DeviceOpt,
    command: Annotated[Optional[str], typer.Argument(help="Leave out to list commands")] = None,
    args: Annotated[Optional[list[str]], typer.Argument(help="name=value ...")] = None,
    via: Annotated[str, typer.Option(help="auto, http or mqtt")] = "auto",
) -> None:
    """Run a command on a device."""
    if via not in ("auto", "http", "mqtt"):
        raise EspetError("--via must be auto, http or mqtt")
    if not command:
        commands = read_schema(device, via)["commands"]
        rows = [["COMMAND", "ARGUMENTS", "HELP"]]
        for c in commands:
            names = [f"{a['name']}={a['type']}" for a in c["args"]]
            rows.append([c["name"], " ".join(n if a["required"] else f"[{n}]" for n, a in zip(names, c["args"])), c["help"]])
        emit(commands, table(rows))
        return
    result = run_command(device, command, parse_pairs(args or []), via)
    emit(result, json.dumps(result, indent=2) if result else "OK")


def load_image(path: Path) -> Image:
    """An image that is about to be installed. Keeps it for the next update, and its ELF file for `espet crash`."""
    image = Image.load(path)
    if not builds.archive(path, image):
        note(f"note: no matching {path.with_suffix('.elf').name} next to the image, so `espet crash` will need --elf")
    return image


@app.command()
def ota(
    ctx: typer.Context,
    image: Annotated[Path, typer.Argument(help="Application .bin file", exists=True, dir_okay=False)],
    device: Annotated[Optional[str], device_option("Device ID, part of it, or address")] = None,
    all_: Annotated[bool, typer.Option("--all", help="Every device of the image's project")] = False,
    force: Annotated[bool, typer.Option("--force", help="Allow an image from another project")] = False,
    no_confirm: Annotated[
        bool, typer.Option("--no-confirm", help="Wait only until the new firmware runs. The device can still roll it back")
    ] = False,
) -> None:
    """Install firmware, and wait until the device confirms or rejects it."""

    def outcome(r: dict) -> str:
        return f"confirmed {r['version']}" if r["confirmed"] else f"runs {r['version']}, not confirmed yet"

    source = ctx.get_parameter_source("device")
    if all_ and source and source.name == "ENVIRONMENT":
        device = None  # only a default, which --all overrides
    if bool(device) == all_:
        raise EspetError("use either --device or --all")
    img = load_image(image)
    if device:
        shown = -1

        def progress(done: int, total: int) -> None:
            nonlocal shown
            step = done * 100 // total
            if step // 10 > shown // 10:
                shown = step
                note(f"  {step}%")

        note(f"Installing {img.project} {img.version} on {device}")
        with connect(device) as dev:
            i = dev.ota(img, force, progress, note, confirm=not no_confirm)
        r = {"ok": True, "id": i["id"], "version": i["version"], "confirmed": i["ota"]["confirmed"]}
        emit(r, f"{r['id']} {outcome(r)}")
        return

    results = ops.update_all(img, force, note, confirm=not no_confirm)
    emit(results, "\n".join(f"{r['id']}: " + (outcome(r) if r["ok"] else f"FAILED: {r['error']}") for r in results))
    if codes := [r["code"] for r in results if not r["ok"]]:
        raise typer.Exit(max(codes))


@app.command()
def release(
    image: Annotated[Path, typer.Argument(help="Application .bin file", exists=True, dir_okay=False)],
    url: Annotated[Optional[str], typer.Option(help="Where devices can download the image")] = None,
    serve: Annotated[bool, typer.Option("--serve", help="Host the image from this PC until interrupted")] = False,
    port: Annotated[int, typer.Option(help="Port for --serve")] = 8070,
    host: Annotated[Optional[str], typer.Option(help="This PC's address for --serve, if the guess is wrong")] = None,
    withdraw: Annotated[bool, typer.Option("--withdraw", help="Remove the project's announcement")] = False,
) -> None:
    """Announce firmware over MQTT, for Home Assistant or `espet cmd ... update`."""
    img = Image.load(image) if withdraw else load_image(image)
    cfg = settings.load()
    with Broker(cfg.mqtt) as b:
        if withdraw:
            rel.withdraw(b, img.project)
            emit({"ok": True}, f"Withdrew the {img.project} release")
            return
        if bool(url) == serve:
            raise EspetError("use either --url or --serve")
        if url:
            emit(rel.announce(b, img.project, img, url), f"Announced {img.project} {img.version}")
            return
        with rel.Server(img, image.name, port, note) as server:
            address = f"http://{host or rel.local_address(cfg.mqtt.host)}:{server.port}{server.path}"
            # Being told to stop, by a service manager for example, also withdraws.
            signal.signal(signal.SIGTERM, signal.default_int_handler)
            try:
                emit(rel.announce(b, img.project, img, address), f"Announced {img.project} {img.version} at {address}")
                sys.stdout.flush()
                note("Serving. Press Ctrl-C to stop and withdraw the release.")
                while True:
                    time.sleep(1)
            except KeyboardInterrupt:
                pass
            finally:
                rel.withdraw(b, img.project)


def firmware_elf(build: str, given: Path | None, required: bool) -> Path | None:
    if given and not builds.matches(given, build):
        raise EspetError(f"{given} is not the firmware in question, which is build {build}")
    elf = given or builds.find(build)
    if not elf and required:
        raise EspetError(f"no ELF file of build {build} is archived here. Use --elf, or run this in the folder of the project if it was built last")
    return elf


@app.command()
def log(
    device: DeviceOpt,
    follow: Annotated[bool, typer.Option("--follow", "-f", help="Keep printing new lines until interrupted")] = False,
    crash: Annotated[bool, typer.Option("--crash", help="What was logged before the last crash")] = False,
    elf: Annotated[Optional[Path], typer.Option(help="ELF file of the firmware", exists=True, dir_okay=False)] = None,
) -> None:
    """Show the last lines a device logged.

    Unless built with CONFIG_PET_LOG_DEFERRED=n, this needs the ELF file of the
    firmware, which has the text. The setting `log_esp` selects how much is kept.
    """
    if is_port(device):
        raise EspetError("over a cable, use a serial monitor")
    if follow and crash:
        raise EspetError("--follow cannot be combined with --crash")
    with connect(device) as dev:
        if crash:
            file = firmware_elf(dev.cmd("crash-info")["build_id"], elf, required=True)
            lines = traces.log_from_dump(file.read_bytes(), dev.coredump())
            emit(log_json(lines), traces.text(lines).rstrip("\n"))
            return
        decoder = traces.Decoder(elf_finder(elf, required=False))
        lines = traces.read_log(decoder, dev)
        if not follow:
            emit(log_json(lines), traces.text(lines).rstrip("\n"))
            return
        reachable, lost = True, 0
        try:
            while True:
                if Out.json:
                    for line in log_json(lines):
                        print(json.dumps(line), flush=True)
                else:
                    print(traces.text(lines), end="", flush=True)
                time.sleep(0.5)
                lines = []
                try:
                    lines = traces.read_log(decoder, dev)
                    if decoder.lost > lost:
                        note(f"... {decoder.lost - lost} bytes were overwritten before they could be read")
                        lost = decoder.lost
                    if not reachable:
                        note("... connected again")
                    reachable = True
                except NotFound as e:
                    if reachable:
                        note(f"... {e}")
                    reachable = False
        except KeyboardInterrupt:
            pass


def log_json(lines: list[traces.Event]) -> list[dict]:
    return [{"time": e.time, "task": e.task, "text": e.value} for e in lines]


def elf_finder(given: Path | None, required: bool = True) -> Callable[[str], Elf | None]:
    def find(build: str) -> Elf | None:
        if path := firmware_elf(build, given, required):
            return Elf(path.read_bytes())
        note(f"note: no ELF file of build {build} is archived here, so this is only raw data. Use --elf, or run this in the folder of the project")
        return None

    return find


@app.command()
def trace(
    device: DeviceOpt,
    seconds: Annotated[float, typer.Option(help="Keep recording this long. 0: only what the device has now")] = 0,
    output: Annotated[Optional[Path], typer.Option("--output", "-o", help="Write a file for https://ui.perfetto.dev", dir_okay=False)] = None,
    crash: Annotated[bool, typer.Option("--crash", help="What was recorded before the last crash")] = False,
    elf: Annotated[Optional[Path], typer.Option(help="ELF file of the firmware", exists=True, dir_okay=False)] = None,
) -> None:
    """Show values, events, log lines and task switches that a device recorded.

    The setting `trace_tasks` turns task switches off.
    """
    if is_port(device):
        raise EspetError("this needs the network")
    if crash and seconds:
        raise EspetError("--seconds cannot be combined with --crash")
    events: list[traces.Event] = []
    failed: EspetError | None = None

    def show(new: list[traces.Event]) -> None:
        events.extend(new)
        if not output:
            for e in new:
                if Out.json:
                    print(json.dumps(asdict(e)))
                elif e.kind != "switch":
                    print(e, flush=True)

    with connect(device) as dev:
        if crash:
            file = firmware_elf(dev.cmd("crash-info")["build_id"], elf, required=True)
            show(traces.from_dump(file.read_bytes(), dev.coredump()))
        else:
            lost = 0
            try:
                for new, lost in traces.follow(dev, elf_finder(elf), seconds, status=note):
                    show(new)
            except KeyboardInterrupt:
                pass
            except EspetError as e:
                if not events:
                    raise
                failed = e  # what there is so far is still worth having
            if lost:
                note(f"note: {lost} bytes were overwritten before they could be read. CONFIG_PET_TRACE_SIZE and CONFIG_PET_LOG_SIZE set the buffer sizes")
    switches = sum(e.kind == "switch" for e in events)
    span = events[-1].time - events[0].time if events else 0
    if output:
        traces.save(events, output)
        emit({"path": str(output), "events": len(events), "seconds": span}, f"Wrote {len(events)} events over {span:.2f} s to {output}. Open it at https://ui.perfetto.dev")
    elif switches:
        note(f"{switches} task switches are not shown. Use --output to see them")
    if failed:
        raise failed


@app.command()
def crash(
    device: DeviceOpt,
    full: Annotated[bool, typer.Option("--full", help="Download the core dump, and show every task")] = False,
    elf: Annotated[Optional[Path], typer.Option(help="ELF file of the firmware that crashed", exists=True, dir_okay=False)] = None,
    clear: Annotated[bool, typer.Option("--clear", help="Forget the crash")] = False,
) -> None:
    """Show where the last crash was.

    The ELF file is found by itself for firmware installed with `espet ota` or
    `espet release` from this PC, and for the last build of the project in the
    current folder.
    """
    if clear:
        if full or elf:
            raise EspetError("--clear cannot be combined with other options")
        simple(device, "clear-coredump", "Forgotten.")
        return
    if full and is_port(device):
        raise EspetError("--full needs the network")
    try:
        c = run_command(device, "crash-info", {})
    except Rejected as e:
        if "no crash saved" not in str(e):
            raise
        emit(None, "No crash saved.")
        return
    build = c["build_id"]
    elf = firmware_elf(build, elf, required=full)
    if full:
        with connect(device) as dev, tempfile.TemporaryDirectory() as tmp:
            dump = Path(tmp) / "core.bin"
            dump.write_bytes(dev.coredump())
            text = crashes.report(elf, dump, dev.info()["chip"])
        emit({**c, "report": text}, text)
        return
    lines = c["backtrace"]
    if elf:
        try:
            lines = crashes.locate(elf, c["backtrace"])
        except EspetError as e:
            note(f"warning: {e}")
    else:
        note(f"note: no ELF file of build {build} is archived here, so these are only addresses. Use --elf, or run this in the folder of the project")
    rows = [["build", build], ["task", c["task"]], ["reason", c.get("reason") or f"exception {c['cause']}, address {c['address']}"]]
    emit({**c, "lines": lines}, "\n".join([table(rows), "", *lines]))


@app.command()
def coredump(device: DeviceOpt, output: Annotated[Path, typer.Argument()] = Path("coredump.elf.bin")) -> None:
    """Download the core dump of the last crash."""
    with connect(device) as dev:
        data = dev.coredump()
    output.write_bytes(data)
    emit({"path": str(output), "bytes": len(data)}, f"Wrote {len(data)} bytes to {output}")


@app.command()
def reboot(device: DeviceOpt) -> None:
    """Restart a device."""
    simple(device, "reboot", "Restarting.")


@app.command()
def rollback(device: DeviceOpt, yes: YesOpt = False) -> None:
    """Return to the previous firmware."""
    confirm(f"Return {device} to its previous firmware?", yes)
    simple(device, "rollback", "Restarting into the previous firmware.")


@app.command("clear-app")
def clear_app(device: DeviceOpt, yes: YesOpt = False) -> None:
    """Erase app settings. Keeps WiFi and MQTT."""
    confirm(f"Erase the app settings of {device}?", yes)
    simple(device, "clear-app", "App settings erased. Restarting.")


@app.command("factory-reset")
def factory_reset(device: DeviceOpt, yes: YesOpt = False) -> None:
    """Erase everything, including WiFi."""
    confirm(f"Erase everything on {device}? It will need to be set up again.", yes)
    simple(device, "factory-reset", "Erased. The device restarts in setup mode.")


@wifi_app.command("list")
def wifi_list(device: DeviceOpt) -> None:
    """List saved networks."""
    nets = run_command(device, "wifi-list", {})["networks"]
    emit(nets, table([["SSID", "PRIORITY"]] + [[n["ssid"], str(n["priority"])] for n in nets]))


@wifi_app.command("add")
def wifi_add(
    device: DeviceOpt,
    ssid: str,
    password: Annotated[str, typer.Option(prompt=True, hide_input=True, help="Empty for an open network")],
    priority: Annotated[int, typer.Option(min=0, max=255, help="Higher is tried first")] = 10,
) -> None:
    """Save another network, for example before replacing a router."""
    simple(device, "wifi-add", f"Saved {ssid}.", {"ssid": ssid, "password": password, "priority": str(priority)})


@wifi_app.command("forget")
def wifi_forget(
    device: DeviceOpt, ssid: Annotated[Optional[str], typer.Argument(help="Leave out for all")] = None, yes: YesOpt = False
) -> None:
    """Remove saved networks."""
    if not ssid:
        confirm(f"Remove every network from {device}? It will need to be set up again.", yes)
    simple(device, "wifi-forget", "Removed.", {"ssid": ssid} if ssid else {})


@app.command()
def gui(
    port: Annotated[int, typer.Option(help="Port on this PC. 0: any free one")] = 8071,
    host: Annotated[str, typer.Option(help="Address to serve on. 0.0.0.0 lets the whole network use the page")] = "127.0.0.1",
    browser: Annotated[bool, typer.Option(help="Open the page in the default browser")] = True,
) -> None:
    """Do all of this from a web page. Only this PC can open it, unless --host says otherwise."""
    try:
        import espet_gui as web
    except ModuleNotFoundError as e:
        if e.name != "espet_gui":
            raise
        raise EspetError("the web page is not installed. Install espet with its 'gui' extra, as in: uv tool install './host[gui]'") from None

    with web.Server(port, host) as server:
        # Being told to stop also ends a release that is being served.
        signal.signal(signal.SIGTERM, signal.default_int_handler)
        emit({"url": server.url}, f"Serving {server.url}")
        sys.stdout.flush()
        if host not in ("127.0.0.1", "localhost"):
            note("warning: there is no login. Anyone on this network can use the page, and with it your devices.")
        note("Press Ctrl-C to stop.")
        if browser:
            webbrowser.open(server.url)
        try:
            while True:
                time.sleep(1)
        except KeyboardInterrupt:
            pass


def main() -> None:
    try:
        app()
    except EspetError as e:
        if Out.json:
            print(json.dumps({"ok": False, "error": str(e)}))
        else:
            print(f"error: {e}", file=sys.stderr)
        sys.exit(e.exit_code)


if __name__ == "__main__":
    main()
