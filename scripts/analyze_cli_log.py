#!/usr/bin/env python3
"""Summarize Aqua CLI logs (client and/or server, debug level).

Usage:
    python scripts/analyze_cli_log.py temp/run/client.log [temp/run/server.log]

Prints:
  - startup / lifecycle / stream events (negotiation, session, stream ready/released)
  - warnings and errors
  - 1 Hz diagnostics: playout lead_ms/target_ms/rate_ratio/counters, rx rate,
    heartbeat misses (new snapshot keys; legacy keys are still parsed as fallback)
  - server encode/broadcast totals and session count
  - with --playback-trace: UDP inter-arrival gap statistics (burst detection)

Sections are classified **by format**: a line whose message starts with `event=`
is matched only against the event-schema `event=<domain>.<action>` patterns;
every other line is matched only against the legacy prose patterns. Splitting
the two generations is what keeps a bare prose substring (`degraded`, `failed`,
...) inside a new event's *value* from being misread as a fault. Old logs
contain no `event=`-prefixed lines, so their output is byte-identical to before.

Snapshot keys: the new event-schema key is read first and the legacy key is the
fallback (`lead_ms`/`lead`, `rx_pkts`/`rx`, ...) — 新键优先、旧键兼容.

Only reads text logs; no dependencies beyond the standard library.
"""
import re
import statistics
import sys
from collections import Counter

LINE = re.compile(r"^\[(?P<ts>[^\]]+)\] \[[^\]]+\] \[(?P<lvl>[a-z]+)\] (?P<msg>.*)$")
# 值可以带双引号（schema 规定含空白的字符串值必须引用）；引号内允许空白与 `{}`。
KV = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(\"(?:\\.|[^\"\\])*\"|[^\s{}]+)")
NUM = re.compile(r"^-?\d+(?:\.\d+)?")
# 旧格式（快照键规范化之前）：`lead=6(12.0ms)` / `tgt=6(12.0ms)`。
OLD_LEAD = re.compile(r"^(-?\d+)\((-?\d+(?:\.\d+)?)ms\)$")
# 逐包到达语料：事件化日志格式起是 `event=playout.pot ... arrival_ns=...`；旧日志
# （`JBT seq=... ts=... arr_ns=...`）保留 fallback，后续清理时再删。
POT_ARR = re.compile(r"event=playout\.pot .*?\barrival_ns=(\d+)")
JBT_ARR = re.compile(r"JBT seq=\d+ ts=\d+ arr_ns=(\d+)")

# 1 Hz 快照块的键在事件化日志格式里改名。分片期间旧日志仍要能分析：优先读新键，
# 取不到再回退旧键（后续清理时删 fallback）。标签跟着实际读到的键走，这样旧日志
# 的输出与改名前逐字节一致，新日志则打印新短名。
PO_MS_KEYS = (("lead_ms", "lead"), ("target_ms", "tgt"))
PO_RATIO_KEYS = ("rate_ratio", "ratio")
PO_COUNTER_KEYS = (
    ("missing_slots", "miss"),
    ("late_slots", "late"),
    ("out_of_window_slots", "oow"),
    ("plc_slots", "plc"),
    ("fill_slots", "fill"),
    ("plc_fail_slots", "plc_fail"),
    ("decode_fail_slots", "dec_fail"),
)
NET_RX_KEYS = ("rx_pkts", "rx")
NET_RX_LABELS = {NET_RX_KEYS[0]: "rx_pkts", NET_RX_KEYS[1]: "rx_pkt"}
NET_HB_MISS_KEYS = ("heartbeat_ack_misses", "miss")
NET_HB_MISS_LABELS = {NET_HB_MISS_KEYS[0]: "heartbeat_ack_misses", NET_HB_MISS_KEYS[1]: "hb_miss"}

# 三段的旧散文串（事件化日志格式之前的日志；event schema 的 27 条"散文→event"映射的旧侧）。
STARTUP_OLD = (r"(logging to|CLI config:|ServerRuntime started|ClientRuntime started"
               r"|negotiated stream|playback format stage|playback served by PacketStore"
               r"|control server: listening|UDP data plane ready)")
STREAM_OLD = (r"(Session created:|Session removed:|session 0x[0-9A-F]+ created"
              r"|stream ready id=|stream released id=|rejected connect"
              r"|UDP session established|association established)")
FAULT_OLD = (r"(degraded|failed|rejected|exhausted|overflow|mismatch|timeline jump"
             r"|ignored audio|stall:|reanchor)")
# 新格式：同一条事实的 `event=<domain>.<action>` 形式（事件化日志格式起）。
STARTUP_EVENT = (r"(event=(?:cli|gui)\.logging\b|event=cli\.config\b"
                 r"|event=server\.started\b|event=client\.started\b"
                 r"|event=client\.stream_negotiated\b|event=client\.playback_format\b"
                 r"|event=client\.playout_store\b|event=control\.listening\b"
                 r"|event=server\.udp_ready\b)")
STREAM_EVENT = (r"(event=session\.created\b|event=session\.removed\b"
                r"|event=control\.session_created\b|event=server\.stream_ready\b"
                r"|event=control\.connect_rejected\b|event=udp\.session_established\b"
                r"|event=udp\.association_established\b)")
FAULT_EVENT = (r"(event=\S+\.degraded\b|event=\S+_failed\b|event=\S+_rejected\b"
               r"|event=\S+_exhausted\b|event=\S+_unavailable\b"
               r"|event=\S+_overflow(?:ed)?\b|event=\S+mismatch\b"
               r"|event=client\.timeline_jump\b|event=udp\.audio_ignored\b"
               r"|event=\S+\.(?:network_stall|stall)\b|event=\S+\.reanchor(?:ed)?\b)")

# 逐段（旧散文, 新 event）配对；每行按 msg 是否以 `event=` 开头二选一。
SECTIONS = [
    ("startup", STARTUP_OLD, STARTUP_EVENT),
    ("stream", STREAM_OLD, STREAM_EVENT),
    ("fault", FAULT_OLD, FAULT_EVENT),
]


def parse_block(text, name):
    """取 `name{...}` 的**顶层**键值对，花括号配平。

    块内允许嵌套组（po 的 source_clock{} / apply{} / hdrop{}）。旧实现用
    `name\\{([^}]*)\\}` 会在第一个 `}` 处截断，漏掉组后的顶层键；这里做一次
    深度扫描：嵌套组整段跳过（组内键与外层键同名，混读会串值），只保留
    depth==1 的片段。
    """
    marker = name + "{"
    start = text.find(marker)
    if start < 0:
        return None
    segments = []
    depth = 1
    seg_start = start + len(marker)
    i = seg_start
    while i < len(text):
        ch = text[i]
        if ch == "{":
            if depth == 1:
                segments.append(text[seg_start:i])
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                segments.append(text[seg_start:i])
                return dict(KV.findall(" ".join(segments)))
            if depth == 1:
                seg_start = i + 1
        i += 1
    return None


def num(v):
    if v is None:
        return None
    v = v.strip('"')
    m = NUM.match(v)
    return float(m.group(0)) if m else None


def lead_pair(v):
    if v is None:
        return None
    m = OLD_LEAD.match(v)
    return (int(m.group(1)), float(m.group(2))) if m else None


def pick(block, new_key, old_key):
    """新键优先、旧键回退；返回 (值, 实际命中的键名)。"""
    v = block.get(new_key)
    if v is not None:
        return v, new_key
    v = block.get(old_key)
    if v is not None:
        return v, old_key
    return None, new_key


def snapshot_ms(block, new_key, old_key):
    """lead/target 的毫秒值：新格式是裸毫秒，旧格式是 `N(X.Xms)`。"""
    v, label = pick(block, new_key, old_key)
    if v is None:
        return None
    if label == new_key:
        return num(v)
    pair = lead_pair(v)
    return pair[1] if pair else None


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

    # 按格式分流：`event=` 行只走新 event 正则，其余行只走旧散文正则。
    # 快照行由 [playout]/[server] 段单独汇总；它们的键名可能含
    # mismatch/overflow 等词，不能被散文分类误抓。
    for title, old_pattern, event_pattern in SECTIONS:
        rx_old = re.compile(old_pattern, re.IGNORECASE)
        rx_event = re.compile(event_pattern, re.IGNORECASE)
        print(f"\n[{title}]")
        rows = []
        for ts, lvl, msg in ev:
            if msg.startswith(("Client diag:", "Server diag:")):
                continue
            rx = rx_event if msg.startswith("event=") else rx_old
            if rx.search(msg):
                rows.append((ts, lvl, msg))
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
    net_rx_label = "rx_pkt"
    hb_miss_label = "hb_miss"
    for ts, lvl, msg in ev:
        m = POT_ARR.search(msg) or JBT_ARR.search(msg)
        if m:
            jbt_arrivals.append(int(m.group(1)))
        if msg.startswith("Client diag:"):
            po = parse_block(msg, "po")
            if po:
                po_n += 1
                lead_ms = snapshot_ms(po, *PO_MS_KEYS[0])
                if lead_ms is not None:
                    leads.append(lead_ms)
                target_ms = snapshot_ms(po, *PO_MS_KEYS[1])
                if target_ms is not None:
                    tgts.append(target_ms)
                ratio, _ = pick(po, *PO_RATIO_KEYS)
                r = num(ratio)
                if r is not None:
                    ratios.append(r)
                for new_key, old_key in PO_COUNTER_KEYS:
                    v, label = pick(po, new_key, old_key)
                    if v:
                        totals[label] = max(totals[label], num(v.split("/")[0]) or 0)
            net = parse_block(msg, "net")
            if net:
                rx, rx_key = pick(net, *NET_RX_KEYS)
                if rx:
                    net_rx.append(num(rx.split("/")[-1]) or 0)
                    net_rx_label = NET_RX_LABELS[rx_key]
                miss, miss_key = pick(net, *NET_HB_MISS_KEYS)
                if miss is not None:
                    hb_miss.append(num(miss) or 0)
                    hb_miss_label = NET_HB_MISS_LABELS[miss_key]
        elif msg.startswith("Server diag:"):
            st = parse_block(msg, "state")
            if st:
                sessions, _ = pick(st, "sessions", "sess")
                if sessions:
                    max_sessions = max(max_sessions, int(num(sessions) or 0))
            dsp = parse_block(msg, "dsp")
            if dsp:
                enc, _ = pick(dsp, "frames_encoded", "enc")
                if enc:
                    dsp_enc = num(enc.split("/")[0])
                bc, _ = pick(dsp, "frames_broadcast", "bc")
                if bc:
                    dsp_bc = num(bc.split("/")[0])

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
            print(f"  {net_rx_label}/s: avg={sum(net_rx)/len(net_rx):.1f} max={max(net_rx):.1f}")
        if hb_miss:
            print(f"  {hb_miss_label}(max): {max(hb_miss):g}")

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
