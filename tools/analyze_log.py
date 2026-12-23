#!/usr/bin/env python3
"""Summarize a RemoteTHZ decoded CAN log (CSV) without reading it by hand.

Two formats are read, detected from the CSV header:
  frames    thz-0150.csv: one decoded CAN frame or probe event per row
              time,dir,can_id,sender,type,target,prop,name,raw,value
            dir is RX/TX/EV (EV = probe event: session, clock, stats, bus,
            fault, warning, day).
  candump   thz-0150.log.txt: raw frames "(uptime) can0 180#D222FA000C0022",
            "; TX" marks frames the probe sent. Gives the request/answer
            view: registers that never answer, writes from other nodes.
  snapshot  thz-0150.values-1.csv: one row every 10 s with a column per
            entity (time,VERDICHTER_STARTS,...); on/off columns are the
            status bits (VERDICHTER, WARMWASSERBEREITUNG, EVU_SPERRE, ...).
time is the uptime in seconds. The file is streamed once; only the values
per name are kept in memory. A snapshot file has no clock event: pass the
frame log of the same session with --clock-from to get wall-clock times.

Report sections:
  overview     format, model/firmware, time span (local time once an NTP clock event
               is seen), frame counts, reception gaps
  events       session/fault/warning/day events (stats/bus are summarized)
  faults       FEHLERMELDUNG changes, decoded with the firmware fault table
  raw          candump only: unanswered requests, writes by other nodes,
               unusual CAN ids
  flags        on/off status bits: on-intervals and total on-time (snapshot)
  bus          bus-error incidents (bus_errors rising, TEC), last stats line
  compressor   runs from VERDICHTERDREHZAHL with duration and key values
  restarts     controller restarts: ~1 min with every status bit off (SCHALTPROGRAMM_AKTIV
               too), sensors at 0, daily (_TAG_) counters dropping away from midnight,
               Kessel re-broadcasting date/time right after a bus-error burst; with the
               state just before (DHW request age, SERVICE, temperatures)
  dhw          one line per DHW episode (WARMWASSERBEREITUNG on): how it ended (setpoint,
               EVU, restart, SERVICE = E15, switched off), tank, compressor runs, NHZ,
               "stuck" time (DHW on, compressor off, no EVU), collector max; episodes
               >= 11 h flagged as E15 risk; merged across a restart only when flagged
  starts       every compressor start with state (DHW/heating) and collector/VL/RL/tank,
               collector histogram (5 K bins) of DHW-stuck time vs DHW starts
  plausibility collector > 100, VL > 75, sensors exactly 0 outside restarts, median
               VL-RL and collector-VL per state
               (these four use the BETRIEBS_STATUS bits of a frame log or the on/off
               columns of a snapshot)
  counters     energy/runtime/start counters first -> last, drops flagged
  values       min/median/max/first/last of every numeric value
  extremes     where the key temperatures and pressures peaked
  changes      settings that changed during the log
  hourly       hourly means of key values (--hourly)
  preset       compare logged settings with a preset JSON (--preset)

Usage:
  tools/analyze_log.py thz-0150.csv
  tools/analyze_log.py thz-0150.csv --preset presets/pirogoff-efficiency-preset.json --hourly
  tools/analyze_log.py thz-0150.csv --only faults,bus --tz Europe/Berlin
  tools/analyze_log.py thz-0150.values-1.csv --clock-from thz-0150.csv
  tools/analyze_log.py thz-0001.values.csv --clock-from thz-0001.csv --only restarts,dhw,starts
Only the Python standard library is needed.
"""
import argparse
import bisect
import csv
import json
import re
import statistics
import sys
from collections import Counter, defaultdict
from datetime import datetime, timezone
from pathlib import Path

try:
    from zoneinfo import ZoneInfo
except ImportError:  # Python < 3.9
    ZoneInfo = None

REPO = Path(__file__).resolve().parent.parent
FAULTS_CPP = REPO / "firmware/RemoteTHZ/src/thz/faults.cpp"
MODELS_H = REPO / "firmware/RemoteTHZ/src/thz/models_gen.h"
POLL_IDS = {"180", "6A1", "6A2", "301"}

KEY_VALUES = ["AUSSENTEMP", "SPEICHERISTTEMP", "VORLAUFISTTEMP", "RUECKLAUFISTTEMP",
              "VERDICHTERDREHZAHL", "HEIZ_KUEHL_LEISTUNG", "DRUCK_HOCHDRUCK",
              "DRUCK_NIEDERDRUCK", "HEISSGAS_TEMP", "DRUCK_HEIZKREIS"]
EXTREMES = ["AUSSENTEMP", "SPEICHERISTTEMP", "VORLAUFISTTEMP", "RUECKLAUFISTTEMP",
            "DRUCK_HOCHDRUCK", "DRUCK_NIEDERDRUCK", "HEISSGAS_TEMP", "OLSUMPFTEMPERATUR",
            "SAMMLERISTTEMP", "INVERTERTEMPERATUR", "DRUCK_HEIZKREIS", "VOLUMENSTROM"]
COUNTER_RE = re.compile(r"(_SUM_|_SUMME_|STARTS|^LAUFZEIT_)")
# Fast-changing measurements: not reported as "setting changes".
LIVE_RE = re.compile(r"(TEMP$|ISTTEMP|_IST$|DRUCK|DREHZAHL|LEISTUNG_RELATIV|HEIZ_KUEHL_LEISTUNG|"
                     r"MOTOR|STATUS|FEUCHTE|TAUPUNKT|_TAG_|UEBERHITZUNG|EXV|VOLUMENSTROM|"
                     r"^(MINUTE|STUNDE|TAG|MONAT|JAHR|WOCHENTAG)$|TEMPERATUR$|_SOLL$|UNKNOWN)")
SECTIONS = ["overview", "events", "faults", "raw", "flags", "bus", "compressor", "restarts", "dhw", "starts",
            "plausibility", "counters", "values", "extremes", "changes", "hourly", "preset"]
# BETRIEBS_STATUS bit -> name of the matching on/off column in snapshot logs.
STATUS_BITS = [(0, "SCHALTPROGRAMM_AKTIV"), (1, "VERDICHTER"), (2, "HEIZEN"), (4, "WARMWASSERBEREITUNG"),
               (5, "ELEKTRISCHE_NACHERWAERMUNG"), (6, "SERVICE"), (7, "EVU_SPERRE"), (10, "HEIZKREISPUMPE")]
B_PROG, B_COMP, B_HEAT, B_WW, B_NHZ, B_SERV, B_EVU, B_HKP = (1 << b for b, _ in STATUS_BITS)
B_KNOWN = sum(1 << b for b, _ in STATUS_BITS)
TANK, COLL, VL, RL, WW_SET = ("SPEICHERISTTEMP", "SAMMLERISTTEMP", "VORLAUFISTTEMP", "RUECKLAUFISTTEMP",
                              "SPEICHERSOLLTEMP")
TL_VALUES = [TANK, COLL, VL, RL, WW_SET]
# Sensors that never read exactly 0 in a working, heated house; several at 0 at once = controller restart.
RESTART_SENSORS = [TANK, COLL, VL, RL, "DRUCK_HEIZKREIS"]
ZERO_SENSORS = [TANK, COLL, VL, RL, "DRUCK_HEIZKREIS", "DRUCK_HOCHDRUCK", "DRUCK_NIEDERDRUCK", "RAUMISTTEMP",
                "ABLUFTTEMP", "HEISSGAS_TEMP", "VERFLUESSIGER_TEMP", "INVERTERTEMPERATUR", "OLSUMPFTEMPERATUR",
                "AUSSENTEMP", "VERDAMPFERTEMP"]
ZERO_CAN_BE_REAL = {"AUSSENTEMP", "VERDAMPFERTEMP"}
COLL_STUCK = 75     # collector temp counted as "hot" in DHW-stuck time (MAX_VORLAUFTEMP_WW is 75 here)
E15_HOURS = 11      # DHW episodes this long run into MAX_DAUER_WW_ERZEUGUNG (12 h) -> E15


def load_fault_table():
    table = {}
    if FAULTS_CPP.exists():
        for m in re.finditer(r'\{\s*(\d+)\s*,\s*"([^"]*)"', FAULTS_CPP.read_text(errors="replace")):
            table.setdefault(int(m.group(1)), m.group(2))
    return table


def load_prop_names():
    names = {}
    if MODELS_H.exists():
        for m in re.finditer(r'\{0x([0-9a-fA-F]{4}), Type::\w+, "(\w+)"\}', MODELS_H.read_text(errors="replace")):
            names.setdefault(int(m.group(1), 16), m.group(2))
    return names


def num(s):
    try:
        return float(s)
    except (TypeError, ValueError):
        return None


def fmt_dur(s):
    if s < 120:
        return f"{s:.2f}s"
    return f"{s/3600:.1f}h" if s >= 7200 else f"{s/60:.0f}min"


def kv(text):
    return dict(re.findall(r"(\w+)=(\S+)", text or ""))


def _chain(first, rest):
    yield first
    yield from rest


class Hold:
    """Sample-and-hold lookup in a time-sorted [(t, v)] list for non-decreasing query times."""

    def __init__(self, xs, max_age=None):
        self.xs, self.i, self.max_age = xs, 0, max_age

    def at(self, t):
        xs = self.xs
        while self.i < len(xs) and xs[self.i][0] <= t:
            self.i += 1
        if not self.i:
            return None
        t0, v = xs[self.i - 1]
        return v if self.max_age is None or t - t0 <= self.max_age else None


def median(xs):
    return statistics.median(xs) if xs else None


def f1(v, w=5):
    return f"{v:{w}.1f}" if v is not None else f"{'-':>{w}}"


CANDUMP_RE = re.compile(r"\((\d+(?:\.\d+)?)\)\s+\S+\s+([0-9A-Fa-f]+)#([0-9A-Fa-f]*)(.*)")


class Log:
    def __init__(self, path):
        self.path = path
        self.format = "frames"
        self.flags = {}                    # snapshot: name -> [(t, bool)]
        self.frames = []                   # candump: (t, can_id, data hex, tx)
        self.header = []
        self.rows = 0
        self.bad = 0
        self.dirs = Counter()
        self.types = Counter()
        self.senders = Counter()
        self.can_ids = Counter()
        self.t_min = self.t_max = None
        self.epoch_offset = None          # epoch = uptime + offset
        self.series = defaultdict(list)    # name -> [(t, value)] numeric RESP/WRITE
        self.text = defaultdict(list)      # name -> [(t, value)] non-numeric
        self.events = []                   # (t, name, value)
        self.stats = []                    # (t, name, dict) for stats/bus
        self.rx_times = []
        self.unknown = Counter()
        self._read()
        if self.epoch_offset is None and self.t_min is not None and self.t_min > 1e9:
            self.epoch_offset = 0.0  # Interface mode writes wall-clock (NTP) times

    def _read(self):
        with open(self.path, newline="", encoding="utf-8", errors="replace") as f:
            lines = (l for l in f if not (l.startswith("#") and self.header.append(l[1:].strip()) is None))
            first = next(lines, "")
            if first.startswith("("):
                self.format = "candump"
                self._read_candump([first], lines)
                return
            reader = csv.DictReader(_chain(first, lines))
            if reader.fieldnames and "dir" not in reader.fieldnames:
                self.format = "snapshot"
                self._read_snapshot(reader)
                return
            for row in reader:
                self.rows += 1
                t = num(row.get("time"))
                if t is None:
                    self.bad += 1
                    continue
                self.t_min = t if self.t_min is None else min(self.t_min, t)
                self.t_max = t if self.t_max is None else max(self.t_max, t)
                d, typ, name = row.get("dir"), row.get("type"), row.get("name") or ""
                self.dirs[d] += 1
                self.types[typ] += 1
                if d == "EV":
                    val = row.get("value") or ""
                    if name in ("stats", "bus"):
                        self.stats.append((t, name, kv(val)))
                    else:
                        self.events.append((t, name, val))
                        if name == "clock":
                            c = kv(val)
                            if "epoch" in c and "uptime" in c:
                                self.epoch_offset = float(c["epoch"]) - float(c["uptime"])
                    continue
                self.senders[row.get("sender")] += 1
                self.can_ids[row.get("can_id")] += 1
                if d == "RX":
                    self.rx_times.append(t)
                if typ not in ("RESP", "WRITE"):
                    continue
                if name == "UNKNOWN":
                    self.unknown[(row.get("can_id"), row.get("prop"))] += 1
                v = num(row.get("value"))
                if v is not None:
                    self.series[name].append((t, v))
                elif row.get("value"):
                    self.text[name].append((t, row["value"]))
                if name == "FEHLERMELDUNG":
                    self.series["_FEHLER_RAW"].append((t, num(row.get("raw")) or 0))
        self._finish()

    def _read_candump(self, head, rest):
        for line in _chain(head[0], rest):
            m = CANDUMP_RE.match(line)
            if not m:
                if line.strip():
                    self.bad += 1
                continue
            self.rows += 1
            t = float(m.group(1))
            cid, data, tx = m.group(2).upper(), m.group(3).upper(), "TX" in m.group(4)
            self.t_min = t if self.t_min is None else min(self.t_min, t)
            self.t_max = t if self.t_max is None else max(self.t_max, t)
            self.frames.append((t, cid, data, tx))
            self.dirs["TX" if tx else "RX"] += 1
            self.can_ids["0x" + cid] += 1
            if not tx:
                self.rx_times.append(t)
        self._finish()

    def _finish(self):
        for s in (self.series, self.text):
            for k in s:
                s[k].sort()
        self.rx_times.sort()

    def _read_snapshot(self, reader):
        cols = [c for c in reader.fieldnames if c != "time"]
        flag_cols = None
        for row in reader:
            self.rows += 1
            t = num(row.get("time"))
            if t is None:
                self.bad += 1
                continue
            self.t_min = t if self.t_min is None else min(self.t_min, t)
            self.t_max = t if self.t_max is None else max(self.t_max, t)
            for c in cols:
                val = row.get(c)
                if not val:
                    continue
                if val in ("on", "off"):
                    self.flags.setdefault(c, []).append((t, val == "on"))
                    continue
                v = num(val)
                if v is not None:
                    self.series[c].append((t, v))
                else:
                    self.text[c].append((t, val))
        # A column that only ever held on/off is a flag; text columns that
        # mixed on/off with other words stay text.
        for c in list(self.flags):
            if c in self.text:
                self.text[c] += [(t, "on" if b else "off") for t, b in self.flags.pop(c)]
        self.dirs["snapshot rows"] = self.rows
        self._finish()

    def set_clock_from(self, path):
        """Take the uptime->epoch offset from the clock event of a frame log."""
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if ",clock," in line and "epoch=" in line:
                    c = kv(line)
                    if "epoch" in c and "uptime" in c:
                        self.epoch_offset = float(c["epoch"]) - float(c["uptime"])
                        return True
        return False


class Report:
    def __init__(self, log, tz, out=sys.stdout):
        self.log, self.out = log, out
        self.tz = ZoneInfo(tz) if (tz and ZoneInfo) else None
        self._tl = self._rs = None   # status timeline and restarts, built on first use

    def p(self, *a):
        print(*a, file=self.out)

    def ts(self, t, fmt="%d.%m. %H:%M:%S"):
        if self.log.epoch_offset is None:
            return f"up {t:,.0f}s"
        dt = datetime.fromtimestamp(t + self.log.epoch_offset, timezone.utc)
        return (dt.astimezone(self.tz) if self.tz else dt).strftime(fmt)

    def head(self, title):
        self.p(f"\n== {title} ==")

    # --- sections ---------------------------------------------------------
    def overview(self, gap):
        L = self.log
        self.head("overview")
        for h in L.header:
            self.p("  #", h)
        span = (L.t_max - L.t_min) if L.t_min is not None else 0
        self.p(f"  file: {L.path}  format: {L.format}  rows: {L.rows:,}  unparsable: {L.bad}")
        self.p(f"  span: {self.ts(L.t_min)} -> {self.ts(L.t_max)}  ({span/3600:.2f} h)"
               + ("" if L.epoch_offset is not None else "  (no clock event: uptime only)"))
        if L.format == "snapshot":
            self.p(f"  columns: {len(L.series)} numeric, {len(L.text)} text, {len(L.flags)} on/off flags")
        else:
            self.p("  dir:", dict(L.dirs), " type:", dict(L.types))
            self.p("  sender:", dict(L.senders.most_common()), " can_id:", dict(L.can_ids.most_common()))
        if L.unknown:
            self.p("  UNKNOWN frames (can_id, prop):", dict(L.unknown.most_common(10)))
        times = L.rx_times
        if L.format == "snapshot":
            times = sorted({t for xs in L.series.values() for t, _ in xs})
        gaps = [(a, b) for a, b in zip(times, times[1:]) if b - a > gap]
        self.p(f"  {'row' if L.format == 'snapshot' else 'RX'} gaps > {gap:g}s: {len(gaps)}")
        for a, b in gaps[:20]:
            self.p(f"    {self.ts(a)} -> {self.ts(b)}  ({b-a:.1f}s)")

    def events(self):
        self.head("events")
        for t, name, val in self.log.events:
            self.p(f"  {self.ts(t)}  {name:16} {val}")

    def faults(self, table):
        self.head("faults (FEHLERMELDUNG, code = raw >> 8)")
        raw = self.log.series.get("_FEHLER_RAW", [])
        if not raw:
            txt = self.log.text.get("FEHLERMELDUNG", [])
            if not txt:
                self.p("  no FEHLERMELDUNG values")
                return
            c = Counter(v for _, v in txt)
            self.p("  values seen:", dict(c), "(snapshot: faults shorter than the row interval are not seen)")
            prev = None
            for t, v in txt:
                if v != prev:
                    self.p(f"  {self.ts(t)}  {v}")
                    prev = v
            return
        codes = Counter(int(v) >> 8 for _, v in raw)
        self.p("  codes seen:", ", ".join(f"E{c} {table.get(c, '?')} x{n}" for c, n in sorted(codes.items())))
        prev = None
        for i, (t, v) in enumerate(raw):
            c = int(v) >> 8
            if c != prev:
                nxt = next((t2 for t2, v2 in raw[i:] if int(v2) >> 8 != c), None)
                dur = f"for {fmt_dur(nxt - t)}" if nxt is not None else "until end"
                self.p(f"  {self.ts(t)}  E{c} {table.get(c, '?')}  ({dur})")
                prev = c

    def raw(self, names):
        self.head("raw frames (candump)")
        F = self.log.frames
        if not F:
            self.p("  none (only candump logs carry raw frames)")
            return

        def reg(d):
            return int(d[6:10], 16) if len(d) >= 10 and d[4:6] == "FA" else None

        def nm(r):
            return f"0x{r:04X} {names.get(r, '?')}"
        answers = defaultdict(list)
        for t, cid, d, tx in F:
            r = reg(d)
            # answer = not our TX, low nibble of byte 0 == 2 (response)
            if r is not None and not tx and len(d) >= 2 and int(d[0:2], 16) & 0x0F == 2:
                answers[r].append(t)
        for v in answers.values():
            v.sort()
        import bisect
        asked, missed, last_miss = Counter(), Counter(), {}
        for t, cid, d, tx in F:
            r = reg(d)
            if not tx or r is None:
                continue
            asked[r] += 1
            a = answers.get(r, [])
            j = bisect.bisect_left(a, t)
            if not (j < len(a) and a[j] - t < 1.5):
                missed[r] += 1
                last_miss[r] = t
        self.p(f"  probe requests: {sum(asked.values()):,}, unanswered: {sum(missed.values()):,}")
        never = [r for r in missed if missed[r] == asked[r]]
        if never:
            self.p("  never answered (register probably not on this model, polling it is wasted bus time):")
            for r in sorted(never, key=lambda r: -asked[r]):
                self.p(f"    {nm(r):40} asked {asked[r]}x")
        some = [r for r in missed if missed[r] < asked[r]]
        if some:
            self.p("  sometimes unanswered (look for bus outages at these times):")
            for r in sorted(some, key=lambda r: -missed[r])[:15]:
                self.p(f"    {nm(r):40} {missed[r]}/{asked[r]}, last {self.ts(last_miss[r])}")
        others = [(t, cid, d) for t, cid, d, tx in F
                  if not tx and cid != "180" and len(d) >= 2 and int(d[0:2], 16) & 0x0F == 0]
        self.p(f"  writes by other nodes than the boiler (e.g. control panel): {len(others)}")
        for t, cid, d in others[:30]:
            r = reg(d)
            val = int(d[10:14], 16) if len(d) >= 14 else None
            self.p(f"    {self.ts(t)}  0x{cid} {d}  {nm(r) if r is not None else '?'}  value={val}")
        odd = [(t, cid, d) for t, cid, d, tx in F if cid not in POLL_IDS]
        if odd:
            self.p(f"  frames from unusual CAN ids: {len(odd)}")
            for t, cid, d in odd[:10]:
                self.p(f"    {self.ts(t)}  0x{cid} {d}")

    def flags(self):
        self.head("status flags (on-intervals)")
        if not self.log.flags:
            self.p("  none (only snapshot logs carry status flags)")
            return
        end = self.log.t_max
        for name in sorted(self.log.flags):
            xs = self.log.flags[name]
            ivs, start = [], None
            for t, on in xs:
                if on and start is None:
                    start = t
                elif not on and start is not None:
                    ivs.append((start, t))
                    start = None
            if start is not None:
                ivs.append((start, end))
            total = sum(b - a for a, b in ivs)
            share = total / (end - self.log.t_min) * 100 if end > self.log.t_min else 0
            self.p(f"  {name:28} {len(ivs):>3} x on, {fmt_dur(total):>7} ({share:4.1f} %)")
            if 0 < len(ivs) <= 12:
                for a, b in ivs:
                    self.p(f"      {self.ts(a)} -> {self.ts(b, '%d.%m. %H:%M:%S')}  ({fmt_dur(b - a)})")

    def bus_incidents(self):
        """Bursts of rising bus_errors in the stats/bus events (gaps <= 30 s merged)."""
        inc, cur, prev_be = [], None, None
        for t, name, s in self.log.stats:
            be = num(s.get("bus_errors"))
            if be is None:
                continue
            if prev_be is not None and be > prev_be:
                if cur and t - cur["end"] <= 30:
                    cur.update(end=t, errors=cur["errors"] + be - prev_be,
                               tec=max(cur["tec"], num(s.get("tec")) or 0))
                else:
                    cur = dict(start=t, end=t, errors=be - prev_be, tec=num(s.get("tec")) or 0)
                    inc.append(cur)
            prev_be = be
        return inc

    def bus(self, gap):
        L = self.log
        self.head("bus")
        if not L.stats:
            self.p("  no stats/bus events in this log")
            return
        inc = self.bus_incidents()
        self.p(f"  bus-error incidents: {len(inc)}")
        for c in inc:
            rx = [x for x in L.rx_times if c["start"] - 60 <= x <= c["end"] + 5]
            silent = max((b - a for a, b in zip(rx, rx[1:])), default=0)
            self.p(f"    {self.ts(c['start'])} -> {self.ts(c['end'])}  +{c['errors']:.0f} errors, "
                   f"TEC max {c['tec']:.0f}{' (error passive)' if c['tec'] >= 128 else ''}, "
                   f"longest RX silence nearby {silent:.1f}s")
        last = [s for _, n, s in L.stats if n == "stats"]
        if last:
            self.p("  last stats:", " ".join(f"{k}={v}" for k, v in last[-1].items()))
            heap = [num(s.get("heap")) for s in last if s.get("heap")]
            if heap:
                self.p(f"  heap min/max: {min(heap):.0f}/{max(heap):.0f}")

    def compressor(self):
        S = self.log.series
        self.head("compressor runs (VERDICHTERDREHZAHL > 0)")
        rpm = S.get("VERDICHTERDREHZAHL")
        if not rpm and "VERDICHTER" in self.log.flags:
            rpm = [(t, 1.0 if on else 0.0) for t, on in self.log.flags["VERDICHTER"]]
        if not rpm:
            self.p("  no VERDICHTERDREHZAHL")
            return
        runs, start = [], None
        for t, v in rpm:
            if v > 0 and start is None:
                start = t
            elif v <= 0 and start is not None:
                runs.append((start, t))
                start = None
        if start is not None:
            runs.append((start, rpm[-1][0]))

        def rng(name, a, b, f):
            xs = [v for t, v in S.get(name, []) if a <= t <= b]
            return f"{f(xs):.1f}" if xs else "-"
        self.p(f"  runs: {len(runs)}, total {sum(b-a for a, b in runs)/3600:.1f} h "
               "(at the poll interval; short runs may be missed)")
        self.p("  start           stop      min  rpm_max  VL_max  SP_min->max  HD_max  heissgas_max")
        for a, b in runs:
            sp = [v for t, v in S.get("SPEICHERISTTEMP", []) if a <= t <= b]
            spr = f"{min(sp):.1f}->{max(sp):.1f}" if sp else "-"
            self.p(f"  {self.ts(a):15} {self.ts(b, '%H:%M:%S')}  {(b-a)/60:5.0f}  "
                   f"{rng('VERDICHTERDREHZAHL', a, b, max):>7}  {rng('VORLAUFISTTEMP', a, b, max):>6}  "
                   f"{spr:>11}  {rng('DRUCK_HOCHDRUCK', a, b, max):>6}  {rng('HEISSGAS_TEMP', a, b, max):>6}")

    # --- status timeline: restarts, dhw, starts, plausibility --------------
    def timeline(self):
        """Status bits and key values at every BETRIEBS_STATUS sample (frames) or row (snapshot).

        dict T (times), B (BETRIEBS_STATUS bit mask), D (seconds a sample stands for, capped),
        V (name -> value held at each T), source; None without status information."""
        if self._tl is not None:
            return self._tl or None
        L = self.log
        T, B = [], []
        names = [n for _, n in STATUS_BITS if n in L.flags]
        if names:
            holds = [(1 << b, Hold(L.flags[n])) for b, n in STATUS_BITS if n in L.flags]
            for t, _ in L.flags.get("SCHALTPROGRAMM_AKTIV") or L.flags[names[0]]:
                T.append(t)
                B.append(sum(m for m, h in holds if h.at(t)))
            age, source = 60, "snapshot on/off columns"
        else:
            for t, v in L.series.get("BETRIEBS_STATUS", []):
                T.append(t)
                B.append(int(v))
            age, source = 300, "BETRIEBS_STATUS bits"
        if not T:
            self._tl = {}
            return None
        V = {}
        for n in TL_VALUES:
            h = Hold(L.series.get(n, []), None if n == WW_SET else age)
            V[n] = [h.at(t) for t in T]
        dts = [b - a for a, b in zip(T, T[1:])]
        cap = max(60.0, 3 * statistics.median(dts)) if dts else 0.0
        self._tl = dict(T=T, B=B, D=[min(d, cap) for d in dts] + [0.0], V=V, source=source,
                        step=median(dts) or 0)
        return self._tl

    def local(self, t):
        if self.log.epoch_offset is None:
            return None
        dt = datetime.fromtimestamp(t + self.log.epoch_offset, timezone.utc)
        return dt.astimezone(self.tz) if self.tz else dt

    def near_midnight(self, t):
        d = self.local(t)
        return d is not None and (d.hour * 60 + d.minute >= 23 * 60 + 30 or d.hour * 60 + d.minute < 45)

    def restart_list(self):
        """Controller restarts: clusters of signals (within 180 s) with at least one strong signal."""
        if self._rs is not None:
            return self._rs
        L, tl = self.log, self.timeline()
        sig = []  # (t0, t1, strong, text)
        if tl:
            T, B = tl["T"], tl["B"]
            i, n = 0, len(T)
            while i < n:
                if B[i] & B_KNOWN:
                    i += 1
                    continue
                j = i
                while j + 1 < n and not B[j + 1] & B_KNOWN:
                    j += 1
                t1 = T[j + 1] if j + 1 < n else T[j]
                sig.append((T[i], t1, t1 - T[i] <= 900,
                            f"all status bits off (SCHALTPROGRAMM_AKTIV too) for {fmt_dur(t1 - T[i])}"))
                i = j + 1
        zeros = []
        for name in RESTART_SENSORS:
            xs = L.series.get(name, [])
            k = 0
            while k < len(xs):
                if xs[k][1] != 0:
                    k += 1
                    continue
                m = k
                while m + 1 < len(xs) and xs[m + 1][1] == 0:
                    m += 1
                t1 = xs[m + 1][0] if m + 1 < len(xs) else xs[m][0]
                if t1 - xs[k][0] <= 900:  # a sensor stuck at 0 for long is a plausibility issue
                    zeros.append((xs[k][0], t1, name))
                k = m + 1
        grp = []
        for t0, t1, name in sorted(zeros):
            if grp and t0 <= grp[-1][1] + 60:
                grp[-1][1] = max(grp[-1][1], t1)
                grp[-1][2].add(name)
            else:
                grp.append([t0, t1, {name}])
        for t0, t1, ns in grp:
            sig.append((t0, t1, len(ns) >= 2, "sensors read 0: " + ", ".join(sorted(ns))))
        for name in sorted(n for n in L.series if "_TAG_" in n and not n.endswith("_WH")):
            xs = L.series[name]
            later = Hold(xs)
            for (_, a), (t, b) in zip(xs, xs[1:]):
                if not (a >= 0.1 and b <= a * 0.5):
                    continue
                v = later.at(t + 400)  # a kWh/Wh read-out race recovers at the next read, a reset does not
                if (v is not None and v > a * 0.5) or self.near_midnight(t):
                    continue
                sig.append((t, t, L.epoch_offset is not None,
                            f"daily counter {name} dropped {a:g} -> {b:g} away from midnight"
                            + ("" if L.epoch_offset is not None else " (no clock: may be the midnight reset)")))
        inc = self.bus_incidents()
        tag = [t for t, _ in L.series.get("TAG", [])]
        for a, b in zip(tag, tag[1:]):
            if not 2 <= b - a <= 20:  # < 2 s: the same block seen as WRITE and RESP
                continue
            near = [c for c in inc if c["start"] - 10 <= a <= c["end"] + 120]
            sig.append((a, b, bool(near), "Kessel re-broadcast date/time (TAG/STUNDE/MINUTE WRITE, again "
                        f"{b - a:.0f}s later)" + (f", {a - near[0]['end']:+.0f}s after the bus-error burst"
                                                   if near else "")))
        for c in inc:
            sig.append((c["start"], c["end"], False,
                        f"bus-error burst +{c['errors']:.0f} errors, TEC max {c['tec']:.0f}"))
        cl = []
        for t0, t1, strong, text in sorted(sig):
            # daily counters are polled only every few minutes: their drop shows up late
            if cl and t0 <= cl[-1]["end"] + (600 if text.startswith("daily counter") else 180):
                c = cl[-1]
                c["end"] = max(c["end"], t1)
                c["strong"] |= strong
                if text not in c["seen"]:
                    c["seen"].append(text)
            else:
                cl.append(dict(start=t0, end=t1, strong=strong, seen=[text]))
        self._rs = [c for c in cl if c["strong"]]
        return self._rs

    def in_restart(self, t, pre=60, post=300):
        return next((c for c in self.restart_list() if c["start"] - pre <= t <= c["end"] + post), None)

    def state_at(self, k):
        """Readable state at timeline sample k: active bits, DHW request age, temperatures."""
        tl = self.timeline()
        T, B, V = tl["T"], tl["B"], tl["V"]
        bits = B[k]
        on = [n for b, n in STATUS_BITS if bits & (1 << b) and n not in ("SCHALTPROGRAMM_AKTIV",)]
        txt = "bits on: " + (" ".join(on) or "none")
        if bits & B_WW:
            j = k
            while j > 0 and B[j - 1] & B_WW:
                j -= 1
            txt += f"; DHW request active {'>= ' if j == 0 else ''}{(T[k] - T[j]) / 60:.0f} min"
        return txt + (f"; tank {f1(V[TANK][k], 0)}, collector {f1(V[COLL][k], 0)}, VL {f1(V[VL][k], 0)}, "
                      f"RL {f1(V[RL][k], 0)}, WW setpoint {f1(V[WW_SET][k], 0)}")

    def clock_offset(self):
        """Median minutes the Kessel clock (STUNDE/MINUTE writes) is ahead of the probe's NTP time."""
        S = self.log.series
        if self.log.epoch_offset is None or not S.get("STUNDE") or not S.get("MINUTE"):
            return None
        mins = Hold(S["MINUTE"])
        diffs = []
        for t, h in S["STUNDE"]:
            m = mins.at(t + 1)
            d = self.local(t)
            if m is None:
                continue
            diffs.append(((h * 60 + m) - (d.hour * 60 + d.minute) + 720) % 1440 - 720)
        return median(diffs)

    def candump_only(self):
        if self.log.format == "candump":
            self.p("  candump log carries no decoded values: run this on the decoded frame log (.csv)")
            return True
        return False

    def restarts(self):
        self.head("controller restarts")
        if self.candump_only():
            return
        tl, rs = self.timeline(), self.restart_list()
        self.p("  strong signals: all status bits off <= 15 min, >= 2 sensors at 0, a daily (_TAG_) counter "
               "dropping away from midnight, Kessel date/time re-broadcast right after a bus-error burst")
        off = self.clock_offset()
        if off is not None:
            self.p(f"  Kessel clock vs probe NTP: {off:+.0f} min (its midnight counter reset is at "
                   f"{(24 * 60 - off) % 1440 // 60:02.0f}:{(24 * 60 - off) % 60:02.0f} probe time)")
        if self.log.epoch_offset is None:
            self.p("  (no clock: midnight resets of the daily counters cannot be told apart)")
        self.p(f"  restarts found: {len(rs)}")
        for c in rs:
            self.p(f"  {self.ts(c['start'])} -> {self.ts(c['end'], '%H:%M:%S')}")
            for s in c["seen"]:
                self.p(f"      seen:   {s}")
            if tl:
                k = bisect.bisect_left(tl["T"], c["start"] - 5) - 1
                while k >= 0 and not tl["B"][k] & B_KNOWN:
                    k -= 1
                if k >= 0:
                    self.p(f"      before: {self.ts(tl['T'][k], '%H:%M:%S')} {self.state_at(k)}")
                else:
                    self.p("      before: log starts here")
                k = bisect.bisect_left(tl["T"], c["end"])
                while k < len(tl["T"]) and not tl["B"][k] & B_KNOWN:
                    k += 1
                if k < len(tl["T"]):
                    self.p(f"      after:  {self.ts(tl['T'][k], '%H:%M:%S')} {self.state_at(k)}")

    def dhw_episodes(self):
        tl = self.timeline()
        if not tl:
            return []
        T, B, D, V = tl["T"], tl["B"], tl["D"], tl["V"]
        n, raw = len(T), []
        i = 0
        while i < n:
            if not B[i] & B_WW:
                i += 1
                continue
            j = i
            while j < n and B[j] & B_WW:
                j += 1
            raw.append((i, j))  # samples i..j-1 on, j = first sample with DHW off (n: log end)
            i = j
        eps = []
        for i, j in raw:
            if eps and eps[-1]["j"] < n:
                r = self.in_restart(T[eps[-1]["j"]], 60, 60)
                if r and T[i] <= r["end"] + 600:
                    eps[-1]["j"] = j
                    eps[-1]["via"].append(r)
                    eps[-1]["parts"].append((i, j))
                    continue
            eps.append(dict(i=i, j=j, via=[], parts=[(i, j)]))
        for e in eps:
            i, j = e["i"], e["j"]
            on = [k for k in range(i, j) if B[k] & B_WW]
            tank = [V[TANK][k] for k in on if V[TANK][k]]
            coll = [V[COLL][k] for k in on if V[COLL][k]]
            stuck = [k for k in on if not B[k] & (B_COMP | B_EVU)]
            sets = [V[WW_SET][k] for k in on if V[WW_SET][k] is not None]
            e.update(t0=T[i], t1=T[j] if j < n else T[-1], from_start=i == 0, open=j >= n,
                     tank=tank, setpoint=median(sets), coll_max=max(coll) if coll else None,
                     runs=sum(1 for k in on if B[k] & B_COMP and (k == i or not B[k - 1] & B_COMP)),
                     comp=sum(D[k] for k in on if B[k] & B_COMP), nhz=sum(D[k] for k in on if B[k] & B_NHZ),
                     stuck=sum(D[k] for k in stuck),
                     hot=sum(D[k] for k in stuck if (V[COLL][k] or 0) > COLL_STUCK))
            e["dur"] = e["t1"] - e["t0"]
            tank_end = tank[-1] if tank else None
            if e["open"]:
                why = "log end (still on)"
            elif self.in_restart(e["t1"], 60, 60):
                why = "restart"
            else:
                after = [B[k] for k in range(j, n) if T[k] <= e["t1"] + 120]
                if any(b & B_SERV for b in [B[j - 1]] + after) and not B[i] & B_SERV:
                    why = "SERVICE (E15)"
                elif (B[j - 1] | B[j]) & B_EVU:
                    why = "EVU lock"
                elif e["setpoint"] is not None and tank_end is not None and tank_end >= e["setpoint"] - 1:
                    why = "setpoint reached"
                else:
                    why = "switched off"
            e["why"] = why
        return eps

    def dhw(self):
        self.head("DHW episodes (WARMWASSERBEREITUNG on)")
        if self.candump_only():
            return
        tl = self.timeline()
        if not tl:
            self.p("  no status information (BETRIEBS_STATUS / on-off columns)")
            return
        S = self.log.series
        sett = [f"{n}={S[n][-1][1]:g}" for n in ("MAX_DAUER_WW_ERZEUGUNG", "HYSTERESE_WW", "MAX_VORLAUFTEMP_WW",
                                                 "SPEICHERSOLLTEMP_TAG", "SPEICHERSOLLTEMP_NACHT") if S.get(n)]
        self.p(f"  status from {tl['source']}, sample step {tl['step']:.0f}s"
               + (f"; settings: {' '.join(sett)}" if sett else ""))
        self.p(f"  stuck = DHW on, compressor off, no EVU lock; hot = stuck with collector > {COLL_STUCK}")
        eps = self.dhw_episodes()
        self.p("  start           end             dur  ended by            tank start->max->end   set"
               "  runs comp_min nhz_min stuck_min coll_max hot%  flags")
        for e in eps:
            tk = e["tank"]
            tank = f"{tk[0]:.1f}->{max(tk):.1f}->{tk[-1]:.1f}" if tk else "-"
            flags = []
            if e["why"] == "SERVICE (E15)":
                flags.append("E15")
            elif e["dur"] >= E15_HOURS * 3600:
                flags.append("E15 RISK")
            if e["from_start"]:
                flags.append("began before log")
            for r in e["via"]:
                flags.append(f"merged across restart {self.ts(r['start'], '%d.%m. %H:%M')}")
            if e["via"]:
                T = tl["T"]
                flags.append("parts " + "+".join(fmt_dur((T[j] if j < len(T) else T[-1]) - T[i])
                                                 for i, j in e["parts"]))
            hot = f"{e['hot'] / e['stuck'] * 100:4.0f}" if e["stuck"] else f"{'-':>4}"
            self.p(f"  {self.ts(e['t0']):15} {self.ts(e['t1']):15} {('>=' if e['from_start'] else '') + fmt_dur(e['dur']):>6}"
                   f"  {e['why']:18} {tank:>21} {f1(e['setpoint'])} {e['runs']:>5} {e['comp'] / 60:8.0f}"
                   f" {e['nhz'] / 60:7.0f} {e['stuck'] / 60:9.0f} {f1(e['coll_max'], 8)} {hot}  {', '.join(flags)}")
        tot = sum(e["dur"] for e in eps)
        self.p(f"  episodes: {len(eps)}, DHW on {tot / 3600:.1f} h, stuck {sum(e['stuck'] for e in eps) / 3600:.1f} h "
               f"(hot {sum(e['hot'] for e in eps) / 3600:.1f} h), compressor in DHW {sum(e['comp'] for e in eps) / 3600:.1f} h, "
               f"NHZ {sum(e['nhz'] for e in eps) / 60:.0f} min; E15: {sum(e['why'] == 'SERVICE (E15)' for e in eps)}, "
               f"E15 risk (>= {E15_HOURS} h): {sum(e['why'] != 'SERVICE (E15)' and e['dur'] >= E15_HOURS * 3600 for e in eps)}")
        c = Counter(e["why"] for e in eps)
        self.p("  ended by: " + ", ".join(f"{k} {v}" for k, v in c.most_common()))

    def starts(self):
        self.head("compressor starts (VERDICHTER bit off -> on)")
        if self.candump_only():
            return
        tl = self.timeline()
        if not tl:
            self.p("  no status information (BETRIEBS_STATUS / on-off columns)")
            return
        T, B, D, V = tl["T"], tl["B"], tl["D"], tl["V"]
        rows = []
        self.p("  time            state     collector    VL    RL  tank")
        for k in range(1, len(T)):
            if B[k] & B_COMP and not B[k - 1] & B_COMP:
                st = "DHW" if B[k] & B_WW else "heating" if B[k] & B_HEAT else "other"
                rows.append((st, V[COLL][k]))
                self.p(f"  {self.ts(T[k]):15} {st:8} {f1(V[COLL][k], 10)} {f1(V[VL][k])} {f1(V[RL][k])} {f1(V[TANK][k])}")
        c = Counter(st for st, _ in rows)
        self.p(f"  starts: {len(rows)} (" + ", ".join(f"{k} {v}" for k, v in c.most_common()) + ")")
        for st in ("DHW", "heating"):
            cs = [v for s, v in rows if s == st and v]
            if cs:
                self.p(f"  collector at {st} starts: max {max(cs):.1f}, median {statistics.median(cs):.1f}, "
                       f"> {COLL_STUCK}: {sum(v > COLL_STUCK for v in cs)}")
        hist_stuck, hist_start = Counter(), Counter()
        for k in range(len(T)):
            if B[k] & B_WW and not B[k] & (B_COMP | B_EVU) and V[COLL][k]:
                hist_stuck[int(V[COLL][k] // 5) * 5] += D[k] / 60
        for st, v in rows:
            if st == "DHW" and v:
                hist_start[int(v // 5) * 5] += 1
        if hist_stuck or hist_start:
            self.p("  collector   DHW-stuck min   DHW starts")
            for b in sorted(set(hist_stuck) | set(hist_start)):
                self.p(f"  {b:3d}-{b + 5:<3d} C   {hist_stuck[b]:13.0f}   {hist_start[b]:10d}")

    def plausibility(self):
        self.head("sensor plausibility")
        if self.candump_only():
            return
        L = self.log
        for name, lim in ((COLL, 100), (VL, 75)):
            xs = L.series.get(name, [])
            hi = [(t, v) for t, v in xs if v > lim]
            secs = sum(min(b[0] - a[0], 600) for a, b in zip(xs, xs[1:]) if a[1] > lim)
            line = f"  {name} > {lim}: {len(hi)} samples, ~{fmt_dur(secs)}"
            if hi:
                line += (f", max {max(v for _, v in hi):g}, first {self.ts(hi[0][0])}, last {self.ts(hi[-1][0])}")
            self.p(line)
        self.p("  sensors reading exactly 0 outside restarts:")
        any_zero = False
        for name in ZERO_SENSORS:
            z = [t for t, v in L.series.get(name, []) if v == 0]
            zr = [t for t in z if self.in_restart(t)]
            zo = [t for t in z if not self.in_restart(t)]
            if zo or zr:
                any_zero = True
                self.p(f"    {name:22} {len(zo)} samples outside restarts"
                       + (f" ({self.ts(zo[0])} .. {self.ts(zo[-1])})" if zo else "")
                       + f", {len(zr)} during restarts" + ("  (0 can be a real value)" if name in ZERO_CAN_BE_REAL else ""))
        if not any_zero:
            self.p("    none")
        tl = self.timeline()
        if not tl:
            return
        T, B, D, V = tl["T"], tl["B"], tl["D"], tl["V"]
        groups = defaultdict(lambda: ([], [], [], [0.0]))
        for k in range(len(T)):
            b = B[k]
            vl, rl, co = V[VL][k], V[RL][k], V[COLL][k]
            if not b & B_KNOWN or not (vl and rl and co) or self.in_restart(T[k]):
                continue
            st = ("DHW + compressor" if b & B_WW and b & B_COMP else
                  "DHW stuck" if b & B_WW and not b & B_EVU and not b & B_COMP else
                  "heating + compressor" if b & B_HEAT and b & B_COMP else
                  "idle" if not b & (B_COMP | B_WW) else None)
            if st:
                g = groups[st]
                g[0].append(vl - rl)
                g[1].append(co - vl)
                g[2].append(co)
                g[3][0] += D[k]
        self.p("  state                    hours  median VL-RL  median coll-VL  median coll")
        for st in ("heating + compressor", "DHW + compressor", "DHW stuck", "idle"):
            g = groups.get(st)
            if g:
                self.p(f"  {st:22} {g[3][0] / 3600:7.1f} {statistics.median(g[0]):13.1f} "
                       f"{statistics.median(g[1]):15.1f} {statistics.median(g[2]):12.1f}")
        self.collector_checks()

    def collector_checks(self):
        """VL of HK1 is mixed from collector and return (ANTEIL_VORLAUF_HK1), so the collector is the
        measured flow sensor. With the compressor running, water after the condenser cannot be hotter
        than the condensing temperature: a collector reading far above it is a sensor/wiring fault."""
        L = self.log
        co, rl, vl = L.series.get(COLL, []), L.series.get(RL, []), L.series.get(VL, [])
        share = (L.series.get("ANTEIL_VORLAUF_HK1") or [(0, 30)])[-1][1] / 100.0
        if co and rl and vl:
            hc, hr = Hold(co, 600), Hold(rl, 600)
            res = [v - (share * c + (1 - share) * r) for t, v in vl if v
                   for c, r in [(hc.at(t), hr.at(t))] if c and r]
            if res:
                a = sorted(abs(x) for x in res)
                self.p(f"  VL vs {share:.0%} collector + {1 - share:.0%} RL: median {statistics.median(res):+.2f} K, "
                       f"p95 |dev| {a[int(0.95 * (len(a) - 1))]:.2f} K over {len(res)} samples"
                       + ("  -> VL is computed, the collector is the real flow sensor" if a[int(0.95 * (len(a) - 1))] < 1.5 else ""))
        cond, rpm = L.series.get("VERFLUESSIGER_TEMP", []), L.series.get("VERDICHTERDREHZAHL", [])
        if not (co and cond and rpm):
            return
        hc, hr = Hold(cond, 600), Hold(rpm, 600)
        days = defaultdict(list)
        for t, c in co:
            k, n = hc.at(t), hr.at(t)
            if c and k and n and n > 30:
                d = self.local(t)
                days[d.strftime("%d.%m.") if d else "all"].append(c - k)
        if days:
            self.p("  collector minus condensing temp while the compressor runs (should be <= ~0 K):")
            for d, xs in days.items():
                self.p(f"    {d:8} median {statistics.median(xs):+6.1f} K  max {max(xs):+6.1f} K  n={len(xs)}")

    def counters(self):
        self.head("counters (first -> last)")
        for name in sorted(n for n in self.log.series if COUNTER_RE.search(n)):
            xs = self.log.series[name]
            drops = [(t, a, b) for (_, a), (t, b) in zip(xs, xs[1:]) if b < a]
            d = xs[-1][1] - xs[0][1]
            line = f"  {name:34} {xs[0][1]:>10g} -> {xs[-1][1]:<10g} ({d:+g})"
            if drops:
                line += "  DROPS: " + ", ".join(f"{self.ts(t)} {a:g}->{b:g}" for t, a, b in drops[:3])
            self.p(line)
        self.p("  (TAG counters reset daily; a drop at another time means the counter was lost, e.g. at a restart)")
        for t, name, val in self.log.events:
            if name == "day":
                self.p(f"  day summary {val}")

    def values(self):
        self.head("values (n, min, median, max, first, last)")
        for name in sorted(self.log.series):
            if name.startswith("_"):
                continue
            v = [x for _, x in self.log.series[name]]
            self.p(f"  {name:34} n={len(v):<6} {min(v):>9g} {statistics.median(v):>9g} {max(v):>9g}"
                   f"   {v[0]:g} -> {v[-1]:g}")
        for name in sorted(self.log.text):
            c = Counter(x for _, x in self.log.text[name])
            self.p(f"  {name:34} {dict(c.most_common(6))}")

    def extremes(self):
        self.head("extremes")
        for name in EXTREMES:
            xs = self.log.series.get(name)
            if not xs:
                continue
            lo, hi = min(xs, key=lambda x: x[1]), max(xs, key=lambda x: x[1])
            self.p(f"  {name:22} min {lo[1]:>7g} at {self.ts(lo[0])}   max {hi[1]:>7g} at {self.ts(hi[0])}")

    def changes(self):
        self.head("setting changes")
        n = 0
        for name in sorted(self.log.series):
            if name.startswith("_") or LIVE_RE.search(name) or COUNTER_RE.search(name):
                continue
            xs = self.log.series[name]
            ch = [(t, a, b) for (_, a), (t, b) in zip(xs, xs[1:]) if a != b]
            if ch:
                n += 1
                self.p(f"  {name:30} " + ", ".join(f"{self.ts(t, '%d.%m. %H:%M')} {a:g}->{b:g}"
                                                   for t, a, b in ch[:8]) + (" ..." if len(ch) > 8 else ""))
        if not n:
            self.p("  none")

    def hourly(self):
        self.head("hourly means")
        names = [n for n in KEY_VALUES if n in self.log.series]
        off = self.log.epoch_offset or 0
        buckets = defaultdict(lambda: defaultdict(list))
        for n in names:
            for t, v in self.log.series[n]:
                buckets[int((t + off) // 3600)][n].append(v)
        short = [n[:10] for n in names]
        self.p("  hour         " + " ".join(f"{s:>10}" for s in short))
        for h in sorted(buckets):
            label = self.ts(h * 3600 - off, "%d.%m. %H:00")
            self.p(f"  {label:12} " + " ".join(
                f"{statistics.mean(buckets[h][n]):>10.1f}" if buckets[h][n] else f"{'-':>10}" for n in names))

    def preset(self, path):
        self.head(f"preset comparison ({path})")
        p = json.loads(Path(path).read_text())
        diff = same = missing = 0
        for sec in ("settings", "values"):
            for k, want in p.get(sec, {}).items():
                logged = ({v for _, v in self.log.series.get(k, [])} or {v for _, v in self.log.text.get(k, [])}
                          or {"on" if v else "off" for _, v in self.log.flags.get(k, [])})
                if not logged:
                    missing += 1
                    self.p(f"  ?  {k:30} preset={want}  (not in log)")
                    continue
                w = num(want)
                ok = len(logged) == 1 and (next(iter(logged)) == (w if w is not None else want))
                if ok:
                    same += 1
                else:
                    diff += 1
                    shown = ", ".join(f"{x:g}" if isinstance(x, float) else str(x) for x in sorted(logged, key=str))
                    self.p(f"  != {k:30} preset={want:<8} log={shown}")
        self.p(f"  {same} equal, {diff} different, {missing} not in log")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv")
    ap.add_argument("--preset", help="preset JSON to compare settings with")
    ap.add_argument("--hourly", action="store_true", help="include hourly means")
    ap.add_argument("--tz", default="Europe/Berlin", help="time zone for timestamps (default Europe/Berlin)")
    ap.add_argument("--clock-from", help="frame log of the same session to take the NTP clock from")
    ap.add_argument("--gap", type=float, default=60, help="report RX gaps longer than this (s)")
    ap.add_argument("--only", help="comma-separated sections: " + ",".join(SECTIONS))
    a = ap.parse_args()

    only = set(a.only.split(",")) if a.only else set(SECTIONS) - {"hourly", "preset"}
    if a.hourly and not a.only:
        only.add("hourly")
    if a.preset and not a.only:
        only.add("preset")
    unknown = only - set(SECTIONS)
    if unknown:
        ap.error(f"unknown section(s): {', '.join(sorted(unknown))}")

    log = Log(a.csv)
    if log.format == "candump" and not a.only:
        only &= {"overview", "raw"}  # the other sections need decoded values
    if a.clock_from and log.epoch_offset is None and not log.set_clock_from(a.clock_from):
        print(f"warning: no clock event in {a.clock_from}", file=sys.stderr)
    r = Report(log, a.tz)
    table = load_fault_table()
    for s in SECTIONS:
        if s not in only:
            continue
        if s == "overview":
            r.overview(a.gap)
        elif s == "faults":
            r.faults(table)
        elif s == "raw":
            r.raw(load_prop_names())
        elif s == "bus":
            r.bus(a.gap)
        elif s == "preset":
            if not a.preset:
                ap.error("section preset needs --preset")
            r.preset(a.preset)
        else:
            getattr(r, s)()


if __name__ == "__main__":
    main()
