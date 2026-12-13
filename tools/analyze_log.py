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
Only the Python standard library is needed.
"""
import argparse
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
SECTIONS = ["overview", "events", "faults", "raw", "flags", "bus", "compressor", "counters", "values",
            "extremes", "changes", "hourly", "preset"]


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

    def bus(self, gap):
        L = self.log
        self.head("bus")
        if not L.stats:
            self.p("  no stats/bus events in this log")
            return
        inc, cur, prev_be = [], None, None
        for t, name, s in L.stats:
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
