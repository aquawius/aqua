#!/usr/bin/env python3
"""Summarize Aqua CLI logs (client and/or server, debug level).

Usage:
    python scripts/analyze_cli_log.py temp/run/client.log [temp/run/server.log]

Prints:
  - startup / lifecycle / stream events (negotiation, session, stream ready/released)
  - warnings and errors
  - 1 Hz diagnostics: playout lead/target/ratio/counters, rx rate, heartbeat misses
  - server encode/broadcast totals and session count
  - with --playback-trace: UDP inter-arrival gap statistics (burst detection)

Only reads text logs; no dependencies beyond the standard library.
"""
import re
import statistics
import sys
from collections import Counter

LINE = re.compile(r"^\[(?P<ts>[^\]]+)\] \[[^\]]+\] \[(?P<lvl>[a-z]+)\] (?P<msg>.*)$")
KV = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s{}]+)")
NUM = re.compile(r"^-?\d+(?:\.\d+)?")
LEAD = re.compile(r"^(-?\d+)\((-?\d+(?:\.\d+)?)ms\)$")
JBT_ARR = re.compile(r"JBT seq=\d+ ts=\d+ arr_ns=(\d+)")


def parse_block(text, name):
    m = re.search(re.escape(name) + r"\{([^}]*)\}", text)
    return dict(KV.findall(m.group(1))) if m else None


def num(v):
    if v is None:
        return None
    m = NUM.match(v)
    return float(m.group(0)) if m else None


def lead_pair(v):
    if v is None:
        return None
    m = LEAD.match(v)
    return (int(m.group(1)), float(m.group(2))) if m else None


def load(path):
    events = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = LINE.match(line.rstrip("\n"))
            if m:
                events.append((m.group("ts"), m.group("lvl"), m.group("msg")))
    return events


def summarize(path):
    ev = load(path)
    print(f"\n=== {path} ===")
    print(f"lines={len(ev)}")
    levels = Counter(lvl for _, lvl, _ in ev)
    print("levels:", " ".join(f"{k}={v}" for k, v in sorted(levels.items())))

    sections = [
        ("startup", r"(logging to|CLI config:|ServerRuntime started|ClientRuntime started|negotiated stream|playback format stage|playback served by PacketStore|control server: listening|UDP data plane ready)"),
        ("stream", r"(Session created:|Session removed:|session 0x[0-9A-F]+ created|stream ready id=|stream released id=|rejected connect|UDP session established|association established)"),
        ("fault", r"(degraded|failed|rejected|exhausted|overflow|mismatch|timeline jump|ignored audio|stall:|reanchor)"),
    ]
    for title, pattern in sections:
        rx = re.compile(pattern, re.IGNORECASE)
        print(f"\n[{title}]")
        rows = [(ts, lvl, msg) for ts, lvl, msg in ev if rx.search(msg)]
        for ts, lvl, msg in rows[:60]:
            print(f"  {ts} {lvl:<7} {msg[:220]}")
        if not rows:
            print("  none")
        elif len(rows) > 60:
            print(f"  ... {len(rows) - 60} more")

    po_n = 0
    leads, tgts, ratios, net_rx, hb_miss = [], [], [], [], []
    totals = Counter()
    max_sessions = 0
    dsp_enc = dsp_bc = None
    jbt_arrivals = []
    for ts, lvl, msg in ev:
        m = JBT_ARR.search(msg)
        if m:
            jbt_arrivals.append(int(m.group(1)))
        if msg.startswith("Client diag:"):
            po = parse_block(msg, "po")
            if po:
                po_n += 1
                lp = lead_pair(po.get("lead"))
                if lp:
                    leads.append(lp[1])
                t = lead_pair(po.get("tgt"))
                if t:
                    tgts.append(t[1])
                r = num(po.get("ratio"))
                if r is not None:
                    ratios.append(r)
                for k in ("miss", "late", "oow", "plc", "fill", "plc_fail", "dec_fail"):
                    v = po.get(k)
                    if v:
                        totals[k] = max(totals[k], num(v.split("/")[0]) or 0)
            net = parse_block(msg, "net")
            if net:
                rx = net.get("rx")
                if rx:
                    net_rx.append(num(rx.split("/")[-1]) or 0)
                m2 = net.get("miss")
                if m2 is not None:
                    hb_miss.append(num(m2) or 0)
        elif msg.startswith("Server diag:"):
            st = parse_block(msg, "state")
            if st and st.get("sess"):
                max_sessions = max(max_sessions, int(num(st["sess"]) or 0))
            dsp = parse_block(msg, "dsp")
            if dsp:
                if dsp.get("enc"):
                    dsp_enc = num(dsp["enc"].split("/")[0])
                if dsp.get("bc"):
                    dsp_bc = num(dsp["bc"].split("/")[0])

    if po_n:
        print("\n[playout]")
        print(f"  diag_samples={po_n}")
        if leads:
            print(f"  lead_ms: min={min(leads):.1f} avg={sum(leads)/len(leads):.1f} max={max(leads):.1f}")
        if tgts:
            print(f"  target_ms: min={min(tgts):.1f} avg={sum(tgts)/len(tgts):.1f} max={max(tgts):.1f}")
        if ratios:
            print(f"  rate_ratio: min={min(ratios):.5f} max={max(ratios):.5f}")
        print("  totals(max seen):", " ".join(f"{k}={v:g}" for k, v in sorted(totals.items())))
        if net_rx:
            print(f"  rx_pkt/s: avg={sum(net_rx)/len(net_rx):.1f} max={max(net_rx):.1f}")
        if hb_miss:
            print(f"  hb_miss(max): {max(hb_miss):g}")

    if max_sessions or dsp_enc is not None:
        print("\n[server]")
        print(f"  max_sessions={max_sessions} frames_encoded={dsp_enc} frames_broadcast={dsp_bc}")

    if len(jbt_arrivals) > 10:
        gaps = [(b - a) / 1e6 for a, b in zip(jbt_arrivals, jbt_arrivals[1:])]
        ordered = sorted(gaps)
        hist = Counter(round(g) for g in gaps)
        print("\n[trace] UDP arrival gaps")
        print(f"  packets={len(jbt_arrivals)} "
              f"min={ordered[0]:.2f} median={statistics.median(gaps):.2f} "
              f"mean={statistics.mean(gaps):.2f} p95={ordered[int(len(ordered) * 0.95)]:.2f} "
              f"max={ordered[-1]:.2f} ms")
        print("  histogram(ms:count):", dict(sorted(hist.items())))

    print("\n[warn/error]")
    bad = [(ts, lvl, msg) for ts, lvl, msg in ev if lvl in ("warn", "error", "critical", "fatal")]
    if not bad:
        print("  none")
    else:
        for ts, lvl, msg in bad[:40]:
            print(f"  {ts} {lvl:<7} {msg[:220]}")
        if len(bad) > 40:
            print(f"  ... {len(bad) - 40} more")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    for path in sys.argv[1:]:
        summarize(path)
