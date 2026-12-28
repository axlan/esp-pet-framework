"""Decodes what pet_record.c records, and writes it for ui.perfetto.dev."""

from __future__ import annotations

import json
import struct
from collections.abc import Callable, Iterator
from dataclasses import dataclass
from pathlib import Path
from time import monotonic, sleep

from .device import Device
from .elf import Elf, variable
from .errors import EspetError

VALUE, BEGIN, END, TEXT, RENAME, SWITCH = range(6)
KINDS = {VALUE: "value", BEGIN: "begin", END: "end", TEXT: "log", SWITCH: "switch"}
TASKS, NAME = 31, 16
INTERRUPT = TASKS
DAMAGED = "the trace is damaged"
PART = struct.Struct(f"<4sIIIQ{TASKS * NAME}s")  # pet_record_part_t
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
    def __init__(self, firmware: Elf):
        self.points = firmware.section(".pet_trace_meta")
        if self.points is None:
            raise EspetError("this firmware records no traces. It needs CONFIG_PET_TRACE=y")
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

    def part(self, data: bytes) -> tuple[list[Event], bool]:
        """Events in a reply of the device, and whether there is more to get right away."""
        magic, boot, start, head, tail_time, tasks = PART.unpack_from(data)
        if magic != b"PTR1":
            raise EspetError("the device sends traces in another format. Use the espet of its framework version")
        records = data[PART.size :]
        if boot != self.boot or start != self.end:
            if boot == self.boot:
                self.lost += (start - self.end) % 2**32
            self.boot, self.time, self.rest = boot, tail_time, b""
            self.lines.clear()
        self.end = (start + len(records)) % 2**32
        self.head = head
        return list(self._records(records, _names(tasks))), self.end != head

    def follow(self, dev: Device, seconds: float, stopped: Callable[[], bool] = lambda: False) -> Iterator[list[Event]]:
        """What the device has now, and then what it records in the next `seconds`."""
        end = monotonic() + seconds
        last: int | None = None  # what there was when the time was up is still fetched
        while True:
            new, more = self.part(dev.trace(self.cursor))
            yield new
            if last is None and monotonic() >= end:
                last = self.head
            if stopped() or last is not None and (not more or (self.end - last) % 2**32 < 2**31):
                return
            if not more:
                sleep(0.1)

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
        at = int.from_bytes(payload[:2], "little") * 4
        if len(payload) < 2 or at + 4 > len(self.points):
            raise EspetError(DAMAGED)
        line, kind = struct.unpack_from("<Hc", self.points, at)
        file, name = self.points[at + 3 :].split(b"\0", 2)[:2]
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
            elif kind == TEXT:
                text = self.lines.pop(number, "") + payload.decode(errors="replace")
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


def from_dump(firmware: bytes, dump: bytes) -> list[Event]:
    """What was recorded before a crash."""
    elf, core = Elf(firmware), Elf(dump)
    decoder = Decoder(elf)
    records = variable(elf, core, "pet_trace_records")  # pet_records_t
    if not records:
        raise EspetError("the core dump has no trace")
    names, data = records[: TASKS * NAME], records[TASKS * NAME :]
    head, tail, decoder.time, _ = RING.unpack_from(data)
    ring = data[RING.size :]
    size = 1 << (len(ring).bit_length() - 1)  # without padding
    if (head - tail) % 2**32 > size:
        raise EspetError(DAMAGED)
    return list(decoder._records(bytes(ring[(tail + i) % size] for i in range((head - tail) % 2**32)), _names(names)))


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
