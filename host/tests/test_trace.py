import json
import struct

import pytest
from fake import part, record
from test_cli import clean, dev, run  # noqa: F401  (fixtures)

from espet import cli, trace
from espet.errors import NoAnswer, NoElf, NotFound, Rejected
from espet.trace import BEGIN, END, LINE, RENAME, SWITCH, VALUE, Decoder


class Firmware:
    def section(self, name):
        def point(line, kind, text):
            data = struct.pack("<Hc", line, kind) + b"main.c\0" + text + b"\0"
            return data.ljust(32, b"\0")

        return point(7, b"i", b"temp") + point(9, b"\0", b"work")


TEMP, WORK = b"\0\0", b"\x08\0"


def decoder():
    return Decoder(lambda build: Firmware())


def test_decodes_across_replies():
    d = decoder()
    data = record(VALUE, 0, 300, TEMP + struct.pack("<i", -4)) + record(SWITCH + 1, 1, 5) + record(LINE, 0, 1, bytes(4) + b"W (1) a: b\n")
    cut = len(data) - 4
    first, more = d.part(part(0, data[:cut], head=len(data), tail_time=1_000_000))
    assert more and d.cursor == f"00000001-{cut}"
    assert (first[0].time, first[0].name, first[0].value, first[0].where) == (1.0003, "temp", -4, "main.c:7")
    assert (first[1].task, first[1].core) == ("IDLE0", 1)
    second, more = d.part(part(cut, data[cut:]))
    assert not more and not d.lost
    assert [e.value for e in second] == ["W (1) a: b"] and second[0].time == 1.000306
    assert "temp = -4  (main.c:7)" in str(first[0])


def test_lost_records_and_restarts():
    d = decoder()
    d.part(part(0, record(BEGIN, 0, 10, WORK)[:3], head=5))  # the rest is overwritten
    events, _ = d.part(part(100, record(END, 0, 1, WORK), tail_time=5_000_000))
    assert d.lost == 97 and events[0].time == 5.000001
    events, _ = d.part(part(0, record(END, 0, 2, WORK), boot=2, tail_time=0))
    assert d.lost == 97 and events[0].time == 0.000002


def test_reused_task_numbers_keep_their_earlier_names():
    data = b"".join([
        record(VALUE, 0, 1, WORK), record(RENAME, 0, 0, b"one".ljust(16, b"\0")),
        record(VALUE, 0, 1, WORK), record(RENAME, 0, 0, b"two".ljust(16, b"\0")),
        record(VALUE, 0, 1, WORK), record(VALUE, 31, 1, WORK),
    ])  # fmt: skip
    events, _ = decoder().part(part(0, data, tasks=("three",)))
    assert [e.task for e in events] == ["one", "two", "three", "interrupt"]


def test_perfetto_file(tmp_path):
    data = b"".join([
        record(END, 0, 1, WORK),  # its start is gone
        record(SWITCH, 0, 9), record(BEGIN, 0, 10, WORK), record(VALUE, 0, 10, TEMP + struct.pack("<i", 3)),
        record(END, 0, 10, WORK), record(SWITCH, 1, 10), record(SWITCH, 0, 50),
    ])  # fmt: skip
    events, _ = decoder().part(part(0, data))
    trace.save(events, tmp_path / "t.json")
    out = json.loads((tmp_path / "t.json").read_text())["traceEvents"]
    ran = [(e["tid"], e["name"], round(e["ts"]), round(e["dur"])) for e in out if e["ph"] == "X"]
    assert ran == [(1, "app", 10, 40), (1, "IDLE0", 50, 50), (1, "app", 100, 0)]
    assert [e["tid"] for e in out if e["ph"] == "M" and e["args"]["name"] == "Core 0"] == [1]
    assert [e["ph"] for e in out if e["ph"] in "BE"] == ["B", "E"]
    assert next(e for e in out if e["ph"] == "C")["args"] == {"value": 3.0}


def test_an_update_needs_another_elf_file():
    asked = []
    d = Decoder(lambda build: asked.append(build) or Firmware())
    text = record(LINE, 0, 1, bytes(4) + b"x\n")
    work = record(BEGIN, 0, 1, WORK)
    d.part(part(0, text + record(SWITCH, 0, 1), build="11" * 8))
    assert not asked  # nothing needed it
    at = d.end
    d.part(part(at, work, build="11" * 8))
    d.part(part(at + len(work), work, build="11" * 8))
    d.part(part(0, work, boot=2, build="22" * 8))
    assert asked == ["11" * 8, "22" * 8]


def test_log_lines_are_part_of_a_trace():
    class Dev:
        def log(self, cursor):
            return part(0, record(LINE, 0, 20, bytes(4) + b"I (1) a: b\n"))

        def trace(self, cursor):
            return part(0, record(BEGIN, 0, 10, WORK) + record(END, 0, 20, WORK))

    class NoLog(Dev):
        def log(self, cursor):
            raise Rejected("nothing here", 404)

    ((events, lost),) = trace.follow(Dev(), lambda build: Firmware(), 0)
    assert [e.kind for e in events] == ["begin", "log", "end"] and not lost
    ((events, _),) = trace.follow(NoLog(), lambda build: Firmware(), 0)
    assert [e.kind for e in events] == ["begin", "end"]


def test_records_come_again_once_there_is_an_elf_file():
    found = [None, Firmware()]
    d = Decoder(lambda build: found.pop(0))
    d.part(part(0, record(LINE, 0, 5, bytes(4) + b"half a ")))
    at = d.end
    data = record(LINE, 0, 5, bytes(4) + b"line\n") + record(BEGIN, 0, 5, WORK)
    with pytest.raises(NoElf):
        d.part(part(at, data))
    assert d.end == at
    events, _ = d.part(part(at, data))
    assert [(e.kind, e.value, e.time) for e in events] == [("log", "half a line", 10 / 1e6), ("begin", None, 15 / 1e6)]


class Away:
    """Answers, is away twice, and has restarted."""

    def __init__(self, *replies):
        self.replies = list(replies)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        pass

    def trace(self, cursor):
        reply = self.replies.pop(0)
        if isinstance(reply, Exception):
            raise reply
        return reply

    def log(self, cursor):
        raise Rejected("nothing here", 404)


def test_a_trace_goes_on_after_the_device_was_away(monkeypatch):
    work, said = record(BEGIN, 0, 1, WORK), []
    dev = Away(part(0, work), NoAnswer("no answer"), NotFound("cannot reach it"), part(0, work, boot=2))  # noqa: F811
    monkeypatch.setattr(trace, "sleep", lambda s: None)
    events = [e for new, _ in trace.follow(dev, lambda b: Firmware(), 60, lambda: len(dev.replies) == 1, said.append) for e in new]
    assert len(events) == 2 and said == ["... no answer", "... connected again"]


def test_a_device_that_never_answered_is_an_error():
    with pytest.raises(NotFound):
        next(trace.follow(Away(NotFound("no")), lambda b: Firmware(), 0))


def test_firmware_without_traces(monkeypatch):
    class LogOnly(Away):
        def log(self, cursor):
            return part(0, record(LINE, 0, 20, bytes(4) + b"I (1) a: b\n"))

    said = []
    ((events, _),) = trace.follow(LogOnly(Rejected("no", 404)), lambda b: None, 0, status=said.append)
    assert [e.value for e in events] == ["I (1) a: b"] and "CONFIG_PET_TRACE" in said[0]
    with pytest.raises(trace.EspetError, match="CONFIG_PET_TRACE"):
        next(trace.follow(Away(Rejected("no", 404)), lambda b: None, 0))


def test_what_was_recorded_before_a_failure_is_saved(monkeypatch, capsys, dev, tmp_path):  # noqa: F811
    away = Away(part(0, record(SWITCH, 0, 1)), b"junk")
    monkeypatch.setattr(cli, "connect", lambda name: away)
    monkeypatch.setattr(trace, "sleep", lambda s: None)
    file = tmp_path / "t.json"
    code, out, err = run(monkeypatch, capsys, "trace", "-d", "x", "--seconds", "5", "-o", str(file))
    assert code == 1 and "another format" in err and "Wrote 1 events" in out and file.exists()


def test_trace_points_need_the_elf_file(monkeypatch, capsys, dev):  # noqa: F811
    monkeypatch.setattr(cli, "connect", lambda name: Away(part(0, record(BEGIN, 0, 1, WORK))))
    code, _, err = run(monkeypatch, capsys, "trace", "-d", dev.host)
    assert code == 1 and "--elf" in err
    assert run(monkeypatch, capsys, "trace", "-d", dev.host, "--crash", "--seconds", "1")[0] == 1


def test_fetches_everything_there_was():
    one = record(VALUE, 0, 1, TEMP + bytes(4))
    data = one * 3000

    class Dev:
        def __init__(self, grows):
            self.head, self.grows = 8192, grows

        def trace(self, cursor):
            at = int(cursor.split("-")[1]) if cursor else 0
            reply = part(at, data[at : min(at + 4096, self.head)], head=self.head)
            self.head += self.grows
            return reply

    for grows in (0, 100):  # it also ends while new records keep coming
        d = decoder()
        events = d.read(Dev(grows).trace)
        assert d.end == 8192 and len(events) == 8192 // len(one)


@pytest.mark.parametrize("data", [b"\0", b"\1", b"\3\x20\x80", record(VALUE, 0, 1, b"\xff\xff")])
def test_damaged_records(data):
    with pytest.raises(trace.EspetError, match="damaged"):
        decoder().part(part(0, data))


def test_other_formats_are_refused():
    with pytest.raises(trace.EspetError, match="another format"):
        decoder().part(b"PTR1" + part(0, b"")[4:])
