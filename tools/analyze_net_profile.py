#!/usr/bin/env python3
"""Analyze a live MHI2Q CarPlay network profile captured by scripts/net_profile_hu.sh
and report independent network, main-screen and cluster timing observations.
Optional altscreen_render.txt contains a matching slice of altscreen_render.log.
The 80 ms gap flag is a triage hint, not a diagnosis or a frame-loss count.

Usage:
  python3 tools/analyze_net_profile.py <profile_dir>
  python3 tools/analyze_net_profile.py --self-test
"""
from __future__ import annotations

import re
import statistics
import sys
import tempfile
from pathlib import Path


def parse_pf_queues(text: str) -> dict[str, tuple[int, int, int, int]]:
    """Return {queue_name: (pkts, bytes, drop_pkts, drop_bytes)}."""
    out: dict[str, tuple[int, int, int, int]] = {}
    cur: str | None = None
    for line in text.splitlines():
        m = re.match(r"queue\s+(\S+)\b", line.strip())
        if m:
            cur = m.group(1)
            continue
        if cur:
            m2 = re.search(r"pkts:\s*(\d+)\s+bytes:\s*(\d+)\s+dropped pkts:\s*(\d+)\s+bytes:\s*(\d+)", line)
            if m2:
                out[cur] = tuple(int(x) for x in m2.groups())  # type: ignore[assignment]
                cur = None
    return out


def parse_netstat_s(text: str) -> dict[str, int]:
    """Extract key TCP/UDP counters from QNX/BSD netstat -s output."""
    keys = {
        "tcp_retrans_pkts": r"(\d+)\s+data packets?.*?retransmitted",
        "tcp_retrans_timeouts": r"(\d+)\s+retransmit timeouts?",
        "tcp_ooo_pkts": r"(\d+)\s+out-of-order packets?",
        "tcp_dup_acks": r"(\d+)\s+duplicate ACKs?",
        "tcp_rcv_pkts": r"(\d+)\s+packets? received",
        "tcp_snd_pkts": r"(\d+)\s+packets? sent",
        "udp_full_sock": r"(\d+)\s+dropped due to full socket buffers?",
        "udp_bad_cksum": r"(\d+)\s+with bad checksum",
    }
    res: dict[str, int] = {}
    for k, pat in keys.items():
        m = re.search(pat, text, re.IGNORECASE)
        if m:
            res[k] = int(m.group(1))
    return res


def parse_uap0_samples(text: str) -> list[dict[str, int]]:
    """Use a single link row per sample, ignoring IP aliases."""
    rows = []
    stamp = None
    for line in text.splitlines():
        if line.startswith("=== SAMPLE"):
            match = re.match(r"=== SAMPLE \d+ (\d{1,20}) ===", line)
            stamp = int(match.group(1)) if match else None
            continue
        parts = line.split()
        if len(parts) < 6 or not parts[0].startswith("uap0") or not parts[2].startswith("<Link"):
            continue
        try:
            if len(parts) >= 10:
                counts = [int(x) for x in parts[4:10]]
            elif len(parts) == 9:
                counts = [int(x) for x in parts[3:9]]
            elif len(parts) == 6:
                counts = [0, 0, int(parts[4]), 0, 0, int(parts[5])]
            else:
                continue
        except ValueError:
            continue
        row = dict(zip(("ipkts", "ierrs", "ibytes", "opkts", "oerrs", "obytes"), counts))
        if stamp is not None:
            row["time"] = stamp
            stamp = None
        rows.append(row)
    return rows


def parse_ping(text: str) -> dict[str, float]:
    rtts = [float(m.group(1)) for m in re.finditer(r"\btime[=<]\s*(\d{1,12}(?:\.\d{1,12})?)\s*ms\b", text)]
    loss_m = re.search(r"(?<![.\d-])(\d{1,3}(?:\.\d{1,8})?)%\s*packet loss", text)
    loss = float(loss_m.group(1)) if loss_m else -1.0
    if loss > 100:
        loss = -1.0
    if not rtts:
        return {"count": 0.0, "loss_pct": loss}
    rtts_sorted = sorted(rtts)
    p95 = rtts_sorted[min(len(rtts_sorted) - 1, int(len(rtts_sorted) * 0.95))]
    return {
        "count": float(len(rtts)),
        "loss_pct": loss,
        "min_ms": rtts_sorted[0],
        "p50_ms": statistics.median(rtts_sorted),
        "p95_ms": p95,
        "max_ms": rtts_sorted[-1],
    }


def parse_110_stats(text: str) -> list[dict[str, float]]:
    rows = []
    pat = re.compile(
        r"110 stats:\s*fps=(\d+(?:\.\d+)?)\s+kbps=(\d+)\s+frames=(\d+)\s+bytes=(\d+)\s+"
        r"read_avg_us=(\d+)\s+read_max_us=(\d+)\s+aead_avg_us=(\d+)\s+aead_max_us=(\d+)\s+gap_max_ms=(\d+)"
    )
    for m in pat.finditer(text):
        rows.append({
            "fps": float(m.group(1)),
            "frames": float(m.group(3)),
            "kbps": float(m.group(2)),
            "read_avg_us": float(m.group(5)),
            "read_max_us": float(m.group(6)),
            "aead_avg_us": float(m.group(7)),
            "aead_max_us": float(m.group(8)),
            "gap_max_ms": float(m.group(9)),
        })
    return rows


def parse_wifi_info(text: str) -> dict[str, str]:
    info: dict[str, str] = {}
    m = re.search(r"rxwinsize\s*=\s*(\d+)", text)
    if m:
        info["rxwinsize"] = m.group(1)
    m = re.search(r"txwinsize\s*=\s*(\d+)", text)
    if m:
        info["txwinsize"] = m.group(1)
    m = re.search(r"RSSI\s*[:=]\s*(-?\d+)", text, re.IGNORECASE)
    if m:
        info["rssi"] = m.group(1)
    m = re.search(r"SNR\s*[:=]\s*(-?\d+)", text, re.IGNORECASE)
    if m:
        info["snr"] = m.group(1)
    # Check TID 4 / TID 5 AMPDU status in aggrpriotbl output:
    # QNX uaputl prints: "AMPDU/AMSDU priority table: a0 m0 a1 m1 a2 m2 a3 m3 a4 m4 a5 m5 a6 m6 a7 m7"
    tbl_m = re.search(r"AMPDU/AMSDU priority table:\s*([0-9\s]+)", text, re.IGNORECASE)
    tid4 = re.search(r"TID\s*4[^0-9\n]*(?:0xff|255)", text, re.IGNORECASE)
    tid5 = re.search(r"TID\s*5[^0-9\n]*(?:0xff|255)", text, re.IGNORECASE)
    if tbl_m:
        nums = [int(x) for x in tbl_m.group(1).split()]
        if len(nums) >= 12 and (nums[8] == 255 or nums[10] == 255):
            info["wmm_vi_ampdu"] = f"DISABLED (TID4={nums[8]}, TID5={nums[10]})"
        elif len(nums) >= 12:
            info["wmm_vi_ampdu"] = f"enabled (TID4={nums[8]}, TID5={nums[10]})"
    elif tid4 or tid5:
        info["wmm_vi_ampdu"] = "DISABLED (255)"
    elif "aggrpriotbl" in text:
        info["wmm_vi_ampdu"] = "enabled"
    return info


def report_displays(media: str, renderer: str, lines: list[str], findings: list[str]) -> None:
    """Keep raw windows separate. Hook and renderer intervals need not coincide."""
    main = cluster = 0
    session = 0
    active_gen = None
    lines.append("Display windows (line numbers per log; no cross-clock correlation):")
    lines.append("  session is the local 111 begin marker number, not a phone identifier.")
    for number, line in enumerate(media.splitlines(), 1):
        where = f"media:{number}"
        if "110 stats:" in line:
            rows = parse_110_stats(line)
            if not rows or rows[0]["frames"] == 0:
                findings.append(f"INSUFFICIENT: {where} incomplete 110 stats")
                continue
            main += 1
            r = rows[0]
            lines.append(f"  {where} Screen 110 fps={r['fps']:.1f} kbps={r['kbps']:.0f} "
                         f"read_max_us={r['read_max_us']:.0f} aead_avg_us={r['aead_avg_us']:.0f} "
                         f"aead_max_us={r['aead_max_us']:.0f} gap_max_ms={r['gap_max_ms']:.0f}")
            if r["aead_avg_us"] > 3000:
                findings.append(f"CPU_AEAD: {where} screen 110 average processing over 3 ms")
            if r["gap_max_ms"] > 80:
                findings.append(f"GAP_110: {where} long arrival interval; sender, transport or local wait")
            continue

        if "111 pace begin" in line:
            session += 1
            begin = re.search(r"111 pace begin gen=(\d+)\b", line)
            active_gen = begin.group(1) if begin else None
            continue
        match = re.search(r"\b(111 pace|111 sender|forward pace) gen=(\d+)\b(.*)", line)
        if not match:
            continue
        kind, gen, data = match.groups()
        label = f"{where} 111 session={session if active_gen == gen else 'unknown'} gen={gen}"
        # Only pass known numeric fields to the report. Never echo log payloads.
        values = dict(re.findall(r"\b(\w+)=(\d{1,20}(?:[./]\d{1,20})?)(?=\s|$)", data))
        counts = {k: int(v) for k, v in values.items() if v.isdigit()}
        if kind == "111 sender":
            names = ("after_au", "submitSurfaceFPS", "encoderCurrentFPS", "beforeEncoderFPS",
                     "sinkOverflowDropFPS", "encoderDropFPS", "encoderQueueDropFPS", "idleEncoderFPS")
            lines.append(f"  {label} sender " + " ".join(f"{k}={values[k]}" for k in names if k in values))
        elif kind == "forward pace":
            fields = ("attempted", "sent", "queue_p95_us", "work_p95_us")
            if not all(k in counts for k in fields) or not 0 <= counts["sent"] <= counts["attempted"] or not counts["attempted"]:
                findings.append(f"INSUFFICIENT: {label} incomplete forward window")
                continue
            lines.append(f"  {label} forward " + " ".join(f"{k}={counts[k]}" for k in fields))
            if counts["queue_p95_us"] > 66666:
                findings.append(f"QUEUE_111: {where} local forwarding queue p95 estimate over 66.7 ms")
            if counts["sent"] < counts["attempted"]:
                findings.append(f"FORWARD_111: {where} some forwarding attempts were unsuccessful")
        else:
            n, fwd = counts.get("n", 0), counts.get("fwd", -1)
            if not n or not 0 <= fwd <= n:
                findings.append(f"INSUFFICIENT: {label} invalid frame counts")
                continue
            cluster += 1
            label += f" n={n} fwd={fwd}"
            if not fwd:
                findings.append(f"NO_FORWARD: {label}; check scene visibility, IDR and readiness")
            pairs = {k: tuple(map(int, v.split("/"))) for k, v in values.items() if "/" in v}
            pts = values["pts_us"] if counts.get("pts_n") and "pts_us" in pairs else "unknown"
            lines.append(f"  {label} mean/max us: arrival={values.get('arrival_us', '?')} "
                         f"read={values.get('read_us', '?')} work={values.get('work_us', '?')} "
                         f"pts={pts} pts_n={counts.get('pts_n', '?')}")
            if not counts.get("samples") or not all(k in pairs for k in ("arrival_us", "work_us", "read_us")):
                findings.append(f"INSUFFICIENT: {where} partial 111 timing window")
                continue
            if pairs["arrival_us"][1] > 80000:
                findings.append(f"GAP_111: {where} long arrival interval; idle maps can update rarely")
            if pairs["work_us"][1] > 66666:
                findings.append(f"WORK_111: {where} long local receiver work")
            if pts != "unknown" and pairs["pts_us"][1] > 80000:
                findings.append(f"PTS_111: {where} long sender interval; check idle vs moving scene")

    has_timing = False
    # Each timing record is a separate histogram, not a count of lost frames.
    for number, line in enumerate(renderer.splitlines(), 1):
        m = re.search(r"altscreen_render(\[[a-z ]+\])? timing (\w+) n=(\d+) mean_us=\d+ "
                      r"p50_us=\d+ p95_us=(\d+) p99_us=\d+ max_us=(\d+) over33=\d+ over66=(\d+)", line)
        if not m:
            continue
        domain, stage, n, p95, peak, slow = m.groups()
        label = f"renderer:{number} 111 {domain or ''} {stage}"
        lines.append(f"  {label} n={n} p95_us={p95} max_us={peak} over66={slow}")
        has_timing |= n != "0"
        if n == "0":
            findings.append(f"INSUFFICIENT: {label} no samples")
        elif slow != "0":
            if stage in ("socket_arrivals", "sender_gaps"):
                findings.append(f"GAP_111: {label} interval over 66.7 ms; check frame cap and idle time")
            else:
                findings.append(f"STAGE_111: {label} durations over 66.7 ms (not frame losses)")
    if not main and not cluster:
        findings.append("INSUFFICIENT: no usable 110 or 111 receiver windows")
    if not main or not cluster:
        lines.append(f"  Missing receiver windows for {('110' if not main else '')} {('111' if not cluster else '')}".rstrip())
    if not has_timing:
        lines.append("  Renderer timing unavailable; display latency unknown.")


def analyze_dir(profile_dir: Path) -> tuple[str, list[str]]:
    def read(name: str) -> str:
        p = profile_dir / name
        return p.read_text(encoding="latin-1", errors="replace") if p.exists() else ""

    pf0 = parse_pf_queues(read("pf_before.txt"))
    pf1 = parse_pf_queues(read("pf_after.txt"))
    ns0 = parse_netstat_s(read("netstat_before.txt"))
    ns1 = parse_netstat_s(read("netstat_after.txt"))
    uap = parse_uap0_samples(read("uap0_samples.txt"))
    ping_log = read("ping_iphone.txt")
    ping = parse_ping(ping_log)
    media = read("media_logs.txt")
    wifi = parse_wifi_info(read("wifi_after.txt") or read("wifi_before.txt"))

    lines = [f"=== MHI2Q CarPlay Network Profile: {profile_dir.name} ==="]
    verdicts: list[str] = []

    # 1. Wi-Fi radio config
    if wifi:
        lines.append("Wi-Fi uap0 : " + ", ".join(f"{k}={v}" for k, v in sorted(wifi.items())))
        if "DISABLED" in wifi.get("wmm_vi_ampdu", ""):
            verdicts.append("WIFI_WMM: TID 4/5 (Video) A-MPDU is DISABLED")
        if wifi.get("rxwinsize") and int(wifi["rxwinsize"]) <= 16:
            verdicts.append(f"WIFI_BA: rxwinsize={wifi['rxwinsize']} <= 16")

    # 2. PF ALTQ queue deltas
    if pf1:
        lines.append("PF ALTQ deltas (pkts / dropped):")
        for q in sorted(pf1):
            p1, b1, d1, _ = pf1[q]
            if q not in pf0 or any(a < b for a, b in zip(pf1[q], pf0[q])):
                lines.append(f"  {q}: baseline missing or counters reset")
                continue
            p0, b0, d0, _ = pf0[q]
            dp, db, dd = p1 - p0, b1 - b0, d1 - d0
            if dp > 0 or dd > 0:
                lines.append(f"  {q:12s}: +{dp:6d} pkts ({db/1024.0:8.1f} KB), dropped=+{dd}")
            if dd > 0 and q in ("video_out", "video_ack", "med_out", "med_ack", "control_out", "audio_out", "default_out"):
                verdicts.append(f"PF_DROP: queue {q} dropped +{dd} packets during capture")

    # 3. uap0 interface throughput & errors
    if len(uap) >= 2:
        pairs = list(zip(uap, uap[1:]))
        totals = ("ibytes", "obytes", "ierrs", "oerrs")
        reset = any(b[k] < a[k] for a, b in pairs for k in totals)
        if reset or any("time" not in row for row in uap) or any(b["time"] <= a["time"] for a, b in pairs):
            lines.append("uap0 L2    : rate unknown (timestamps missing or counters reset)")
        else:
            elapsed = uap[-1]["time"] - uap[0]["time"]
            rx_mbps = (uap[-1]["ibytes"] - uap[0]["ibytes"]) * 8e-6 / elapsed
            tx_mbps = (uap[-1]["obytes"] - uap[0]["obytes"]) * 8e-6 / elapsed
            lines.append(f"uap0 L2    : RX avg={rx_mbps:.2f} Mbps, TX avg={tx_mbps:.2f} Mbps over {elapsed}s")
        dierr = uap[-1]["ierrs"] - uap[0]["ierrs"]
        doerr = uap[-1]["oerrs"] - uap[0]["oerrs"]
        if not reset and (dierr > 0 or doerr > 0):
            verdicts.append(f"WIFI_ERR: uap0 interface errors Ierrs=+{dierr} Oerrs=+{doerr}")

    # 4. TCP/UDP stack deltas
    if ns1:
        deltas = {k: ns1[k] - ns0[k] for k in ns1.keys() & ns0.keys() if ns1[k] >= ns0[k]}
        lines.append("TCP/UDP deltas: " + (", ".join(f"{k}=+{deltas[k]}" for k in sorted(deltas)) or "unknown"))
        for key, threshold in (("tcp_retrans_pkts", 20), ("tcp_ooo_pkts", 50), ("tcp_dup_acks", 50)):
            if deltas.get(key, 0) > threshold:
                verdicts.append(f"TCP_LOSS: elevated TCP recovery ({key}=+{deltas[key]})")
        if deltas.get("udp_full_sock", 0):
            verdicts.append(f"UDP_DROP: socket buffer overflow drops=+{deltas['udp_full_sock']}")

    # 5. Ping RTT & loss to iPhone
    loss = f"{ping['loss_pct']:.1f}%" if ping["loss_pct"] >= 0 else "unknown"
    if ping.get("count", 0) > 0:
        lines.append(
            f"Ping iPhone: n={int(ping['count'])} loss={loss} "
            f"min={ping['min_ms']:.1f}ms p50={ping['p50_ms']:.1f}ms p95={ping['p95_ms']:.1f}ms max={ping['max_ms']:.1f}ms"
        )
        if ping["loss_pct"] > 1.0 or ping["p95_ms"] > 45.0:
            verdicts.append(
                f"PING: iPhone RTT p95={ping['p95_ms']:.1f}ms max={ping['max_ms']:.1f}ms loss={loss}"
            )

    elif ping["loss_pct"] >= 0:
        verdicts.append(f"PING: no timed replies, reported packet loss {ping['loss_pct']:.1f}%")

    elif ping_log.strip():
        verdicts.append("INSUFFICIENT: no usable ping measurements")

    report_displays(media, read("altscreen_render.txt"), lines, verdicts)
    if not verdicts:
        verdicts.append("NO_FLAGS: no thresholds exceeded in available windows; missing stages unknown")

    lines.append("OBSERVATIONS:")
    for v in verdicts:
        lines.append(f"  - {v}")
    return "\n".join(lines), verdicts


def self_test() -> None:
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "wifi_after.txt").write_text(
            "=== uaputl aggrpriotbl ===\nTID 4: 255 255\n=== uaputl addbapara ===\nrxwinsize=16\ntxwinsize=16\n"
        )
        (d / "pf_before.txt").write_text(
            "queue med_out on uap0 priority 2 priq( red )\n  [ pkts: 100 bytes: 10000 dropped pkts: 0 bytes: 0 ]\n"
        )
        (d / "pf_after.txt").write_text(
            "queue med_out on uap0 priority 2 priq( red )\n  [ pkts: 900 bytes: 900000 dropped pkts: 42 bytes: 42000 ]\n"
        )
        (d / "netstat_before.txt").write_text("10 data packets retransmitted\n5 out-of-order packets\n2 duplicate ACKs\n")
        (d / "netstat_after.txt").write_text("45 data packets retransmitted\n120 out-of-order packets\n95 duplicate ACKs\n")
        (d / "uap0_samples.txt").write_text(
            "uap0 1500 <Link> aa:bb:cc 1000 0 1000000 500 0 100000 0\n"
            "uap0 1500 <Link> aa:bb:cc 2000 3 2500000 900 0 150000 0\n"
        )
        (d / "ping_iphone.txt").write_text(
            "64 bytes from 10.173.189.2: icmp_seq=1 ttl=64 time=18.2 ms\n"
            "64 bytes from 10.173.189.2: icmp_seq=2 ttl=64 time=84.5 ms\n"
            "2 packets transmitted, 2 packets received, 4.0% packet loss\n"
        )
        (d / "media_logs.txt").write_text(
            "[WMEDIA] 110 stats: fps=54.2 kbps=11800 frames=108 bytes=2950000 read_avg_us=1200 read_max_us=92000 aead_avg_us=140 aead_max_us=380 gap_max_ms=115\n"
        )
        report, verdicts = analyze_dir(d)
        joined = "\n".join(verdicts)
        for tag in ("WIFI_WMM", "WIFI_BA", "PF_DROP", "WIFI_ERR", "TCP_LOSS", "PING:", "GAP_110"):
            assert tag in joined, f"missing {tag} in:\n{report}"
    print("analyze_net_profile self-test: PASS (detected all 7 sample observations)")


def main() -> None:
    if len(sys.argv) < 2 or sys.argv[1] == "--self-test":
        self_test()
        return
    report, _ = analyze_dir(Path(sys.argv[1]))
    print(report)


if __name__ == "__main__":
    main()
