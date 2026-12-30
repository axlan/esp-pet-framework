"""Decodes what pet_record.c records: log lines, trace points and task switches."""

from __future__ import annotations

import json
import struct
from collections.abc import Callable, Iterator
from dataclasses import dataclass
from pathlib import Path
from time import monotonic, sleep

from .device import Device
from .elf import Elf, variable
from .errors import EspetError, NoElf, NotFound, Rejected
from .log import finish

VALUE, BEGIN, END, LINE, RENAME, SWITCH = range(6)
KINDS = {VALUE: "value", BEGIN: "begin", END: "end", LINE: "log", SWITCH: "switch"}
TASKS, NAME = 31, 16
INTERRUPT = TASKS
DAMAGED = "the trace is damaged"
PART = struct.Struct(f"<4sIIIQ8s{TASKS * NAME}s")  # pet_record_part_t
RING = struct.Struct("<IIQQ")  # trace_ring_t


@dataclass
class Event:
    time: float  # seconds since the device started
    kind: str  # value, event, begin, end, log or switch
    task: str
    name: str = ""
    value: int | float | bool | str | None = None
    where: str = ""  # file:line
    core: int | None = None

    def __str__(self) -> str:
        text = {"value": f"{self.name} = {self.value}", "begin": f"> {self.name}", "end": f"< {self.name}", "log": self.value}
        out = f"{self.time:12.6f}  {self.task:<15}  {text.get(self.kind, self.name)}"
        return f"{out}  ({self.where})" if self.where else out


def _names(table: bytes) -> list[str]:
    return [table[i : i + NAME].split(b"\0")[0].decode(errors="replace") for i in range(0, len(table), NAME)]


class Decoder:
    """Reads one of a device's rings.

    `find` gives the ELF file of a build, by its ID. It is asked when a record needs
    that, and again after a restart, as that may be for an update. If it returns None,
    log lines are shown as raw data, and trace points are an error."""

    def __init__(self, find: Callable[[str], Elf | None]):
        self.find = find
        self.build = ""
        self.firmware: Elf | None = None
        self.asked = False  # for the ELF file
        self.boot: int | None = None
        self.end = 0  # position up to which records were received
        self.head = 0  # and up to which the device had some at that time
        self.time = 0  # of the last record, in microseconds
        self.rest = b""  # part of a record
        self.lost = 0
        self.lines: dict[int, str] = {}  # log lines that arrive in pieces

    @property
    def cursor(self) -> str:
        return "" if self.boot is None else f"{self.boot:08x}-{self.end}"

    def _elf(self) -> Elf | None:
        if not self.asked:
            self.firmware = self.find(self.build)
            self.asked = True
        return self.firmware

    def part(self, data: bytes) -> tuple[list[Event], bool]:
        """Events in a reply of the device, and whether there is more to get right away."""
        if data[:4] != b"PTR2":
            raise EspetError("the device sends traces in another format. Use the espet of its framework version")
        _, boot, start, head, tail_time, build, tasks = PART.unpack_from(data)
        records = data[PART.size :]
        before = dict(vars(self), lines=dict(self.lines))
        try:
            return self._part(records, boot, start, head, tail_time, build.hex(), _names(tasks))
        except Exception:
            vars(self).update(before)  # so that the same records come again, for example once there is an ELF file
            raise

    def _part(
        self, records: bytes, boot: int, start: int, head: int, tail_time: int, build: str, names: list[str]
    ) -> tuple[list[Event], bool]:
        if boot != self.boot or start != self.end:
            if boot == self.boot:
                self.lost += (start - self.end) % 2**32
            else:
                self.build, self.firmware, self.asked = build, None, False
            self.boot, self.time, self.rest = boot, tail_time, b""
            self.lines.clear()
        self.end = (start + len(records)) % 2**32
        self.head = head
        return list(self._records(records, names)), self.end != head

    def read(self, get: Callable[[str], bytes]) -> list[Event]:
        """All that is new. `get` is the device's log() or trace(). After a failure in
        between, returns what there was before that. The next call fails, if it still does."""
        events: list[Event] = []
        last: int | None = None  # what comes in meanwhile is for the next time
        while last is None or 0 < (last - self.end) % 2**32 < 2**31:
            try:
                new, more = self.part(get(self.cursor))
            except EspetError:
                if not events:
                    raise
                break
            events += new
            if last is None:
                last = self.head
            if not more:
                break
        return events

    def _split(self, data: bytes) -> Iterator[tuple[int, int, bytes]]:
        """Kind, task and payload of each record. Moves the time along."""
        data = self.rest + data
        at = 0
        while at < len(data):
            size = data[at]
            if size < 3:
                raise EspetError(DAMAGED)
            if at + size > len(data):
                break
            tag = data[at + 1]
            i, shift = at + 2, 0
            while True:
                if i == at + size:
                    raise EspetError(DAMAGED)
                self.time += (data[i] & 0x7F) << shift
                shift += 7
                i += 1
                if not data[i - 1] & 0x80:
                    break
            yield tag >> 5, tag & 31, data[i : at + size]
            at += size
        self.rest = data[at:]

    def _point(self, payload: bytes) -> tuple[str, str, str]:
        """Name, type and place of a trace point."""
        if not (elf := self._elf()):
            raise NoElf(self.build)
        points = elf.section(".pet_trace_meta") or b""
        at = int.from_bytes(payload[:2], "little") * 4
        if len(payload) < 2 or at + 4 > len(points):
            raise EspetError(DAMAGED)
        line, kind = struct.unpack_from("<Hc", points, at)
        file, name = points[at + 3 :].split(b"\0", 2)[:2]
        return name.decode(errors="replace"), kind.decode().strip("\0"), f"{file.decode(errors='replace')}:{line}"

    def _records(self, data: bytes, names: list[str]) -> Iterator[Event]:
        found = [(self.time, *r) for r in self._split(data)]
        # `names` are the present ones. A task number that was given to another
        # task meanwhile has a record of the earlier name at that point.
        owner = dict(enumerate(names)) | {INTERRUPT: "interrupt"}
        earlier = []
        for time, kind, number, payload in reversed(found):
            if kind == RENAME:
                owner[number] = _names(payload)[0]
            else:
                earlier.append((time, kind, number, owner[number], payload))
        for time, kind, number, task, payload in reversed(earlier):
            t = time / 1e6
            if kind >= SWITCH:
                yield Event(t, "switch", task, core=kind - SWITCH)
            elif kind == LINE:
                text = self.lines.pop(number, "") + finish(payload, self._elf() if any(payload[:4]) else None)
                if text.endswith("\n"):
                    yield Event(t, "log", task, value=text.rstrip("\n"))
                else:
                    self.lines[number] = text
            else:
                name, form, where = self._point(payload)
                if kind == VALUE and form:
                    yield Event(t, "value", task, name, struct.unpack("<" + form, payload[2:])[0], where)
                else:
                    yield Event(t, "event" if kind == VALUE else KINDS[kind], task, name, None, where)


def follow(
    dev: Device,
    find: Callable[[str], Elf | None],
    seconds: float,
    stopped: Callable[[], bool] = lambda: False,
    status: Callable[[str], None] = lambda _: None,
) -> Iterator[tuple[list[Event], int]]:
    """What the device has now, and then what it records in the next `seconds`,
    together with its log. Also how many bytes were missed so far.

    Once it has answered, the device may be away for a while."""
    end = monotonic() + seconds
    trace, log = Decoder(find), Decoder(find)
    sources = {"trace": (trace, dev.trace), "log": (log, dev.log)}
    met, away = False, False
    while True:
        last = stopped() or monotonic() >= end
        new: list[Event] = []
        try:
            for name, (decoder, get) in list(sources.items()):
                try:
                    new += decoder.read(get)
                except Rejected as e:
                    if e.status != 404:
                        raise
                    del sources[name]  # compiled out
                    if name == "trace":
                        status(f"note: {NO_TRACE}")
            if not sources:
                raise EspetError(NO_TRACE)
            met = True
            if away:
                status("... connected again")
            away = False
        except NotFound as e:
            if not met and not new:
                raise
            if not away:
                status(f"... {e}")
            met = away = True
        yield sorted(new, key=lambda e: e.time), trace.lost + log.lost
        if last:
            return
        sleep(0.5 if away else 0.1)


NO_TRACE = "this firmware records no traces. It needs CONFIG_PET_TRACE=y"


def read_log(decoder: Decoder, dev: Device) -> list[Event]:
    try:
        return decoder.read(dev.log)
    except Rejected as e:
        if e.status != 404:
            raise
        raise EspetError("this firmware keeps no log. It needs CONFIG_PET_LOG=y") from e


def text(events: list[Event]) -> str:
    return "".join(f"{e.value}\n" for e in events)


def _from_dump(firmware: Elf, dump: Elf, name: str) -> list[Event] | None:
    records = variable(firmware, dump, name)  # pet_records_t
    if not records:
        return None
    names, data = records[: TASKS * NAME], records[TASKS * NAME :]
    decoder = Decoder(lambda _: firmware)
    head, tail, decoder.time, _ = RING.unpack_from(data)
    ring = data[RING.size :]
    size = 1 << (len(ring).bit_length() - 1)  # without padding
    if (head - tail) % 2**32 > size:
        raise EspetError(DAMAGED)
    return list(decoder._records(bytes(ring[(tail + i) % size] for i in range((head - tail) % 2**32)), _names(names)))


def log_from_dump(firmware: bytes, dump: bytes) -> list[Event]:
    """What was logged before a crash."""
    events = _from_dump(Elf(firmware), Elf(dump), "pet_log_records")
    if events is None:
        raise EspetError("this firmware keeps no log. It needs CONFIG_PET_LOG=y")
    return events


def from_dump(firmware: bytes, dump: bytes) -> list[Event]:
    """What was recorded before a crash, with the log."""
    elf, core = Elf(firmware), Elf(dump)
    found = [_from_dump(elf, core, name) for name in ("pet_trace_records", "pet_log_records")]
    if found == [None, None]:
        raise EspetError("the core dump has neither a trace nor a log")
    return sorted((e for events in found for e in events or []), key=lambda e: e.time)


def save(events: list[Event], path: Path) -> None:
    """Writes the trace-event JSON format, which ui.perfetto.dev and chrome://tracing open."""
    CORES, APP = 1, 2  # cores count from 1 too, as thread 0 is reserved in Perfetto
    out: list[dict] = [{"ph": "M", "pid": p, "name": "process_name", "args": {"name": n}} for p, n in ((CORES, "Cores"), (APP, "Tasks"))]
    tracks: dict[str, int] = {}
    depth: dict[str, int] = {}
    running: dict[int, Event] = {}
    last = events[-1].time if events else 0

    def slice_(core: int, until: float) -> None:
        e = running.pop(core, None)
        if e:
            out.append({"ph": "X", "pid": CORES, "tid": core + 1, "name": e.task, "ts": e.time * 1e6, "dur": (until - e.time) * 1e6})

    for e in events:
        if e.kind == "switch":
            if e.core not in running:
                out.append({"ph": "M", "pid": CORES, "tid": e.core + 1, "name": "thread_name", "args": {"name": f"Core {e.core}"}})
            slice_(e.core, e.time)
            running[e.core] = e
            continue
        if e.task not in tracks:
            tracks[e.task] = len(tracks) + 1
            out.append({"ph": "M", "pid": APP, "tid": tracks[e.task], "name": "thread_name", "args": {"name": e.task}})
        base = {"pid": APP, "tid": tracks[e.task], "ts": e.time * 1e6, "name": e.name}
        if e.where:
            base["args"] = {"at": e.where}
        if e.kind == "value":
            out.append(base | {"ph": "C", "args": {"value": float(e.value)}})
        elif e.kind == "begin":
            depth[e.task] = depth.get(e.task, 0) + 1
            out.append(base | {"ph": "B"})
        elif e.kind == "end":
            if depth.get(e.task):  # else its start is gone
                depth[e.task] -= 1
                out.append(base | {"ph": "E"})
        else:
            out.append(base | {"ph": "i", "s": "t", "name": e.name or e.value})
    for core in list(running):
        slice_(core, last)
    path.write_text(json.dumps({"traceEvents": out}))
