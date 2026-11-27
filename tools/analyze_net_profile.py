#!/usr/bin/env python3
"""Analyze a live MHI2Q CarPlay network profile captured by scripts/net_profile_hu.sh
and diagnose the exact throughput / pixelation bottleneck layer.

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
    """Parse 1 Hz `netstat -I uap0 -b` rows (QNX/BSD format)."""
    rows = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 10 and parts[0].startswith("uap0") and parts[2].startswith("<Link"):
            # Name Mtu Network Address Ipkts Ierrs Ibytes Opkts Oerrs Obytes Coll
            try:
                rows.append({
                    "ipkts": int(parts[4]),
                    "ierrs": int(parts[5]),
                    "ibytes": int(parts[6]),
                    "opkts": int(parts[7]),
                    "oerrs": int(parts[8]),
                    "obytes": int(parts[9]),
                })
            except ValueError:
                pass
        elif len(parts) == 6 and parts[0].startswith("uap0") and parts[2].startswith("<Link"):
            # QNX netstat -I uap0 -b: Name Mtu Network Address Ibytes Obytes
            try:
                rows.append({
                    "ipkts": 0,
                    "ierrs": 0,
                    "ibytes": int(parts[4]),
                    "opkts": 0,
                    "oerrs": 0,
                    "obytes": int(parts[5]),
                })
            except ValueError:
                pass
        elif len(parts) >= 9 and parts[0].startswith("uap0") and parts[4].isdigit():
            # Variant without Address column
            try:
                rows.append({
                    "ipkts": int(parts[3]),
                    "ierrs": int(parts[4]),
                    "ibytes": int(parts[5]),
                    "opkts": int(parts[6]),
                    "oerrs": int(parts[7]),
                    "obytes": int(parts[8]),
                })
            except ValueError:
                pass
    return rows


def parse_ping(text: str) -> dict[str, float]:
    rtts = [float(m.group(1)) for m in re.finditer(r"time[=<]\s*([0-9.]+)\s*ms", text)]
    loss_m = re.search(r"([0-9.]+)%\s+packet loss", text)
    loss = float(loss_m.group(1)) if loss_m else -1.0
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
        r"110 stats:\s*fps=([0-9.]+)\s+kbps=(\d+)\s+frames=(\d+)\s+bytes=(\d+)\s+"
        r"read_avg_us=(\d+)\s+read_max_us=(\d+)\s+aead_avg_us=(\d+)\s+aead_max_us=(\d+)\s+gap_max_ms=(\d+)"
    )
    for m in pat.finditer(text):
        rows.append({
            "fps": float(m.group(1)),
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


def analyze_dir(profile_dir: Path) -> tuple[str, list[str]]:
    def read(name: str) -> str:
        p = profile_dir / name
        return p.read_text(encoding="latin-1", errors="replace") if p.exists() else ""

    pf0 = parse_pf_queues(read("pf_before.txt"))
    pf1 = parse_pf_queues(read("pf_after.txt"))
    ns0 = parse_netstat_s(read("netstat_before.txt"))
    ns1 = parse_netstat_s(read("netstat_after.txt"))
    uap = parse_uap0_samples(read("uap0_samples.txt"))
    ping = parse_ping(read("ping_iphone.txt"))
    s110 = parse_110_stats(read("media_logs.txt"))
    wifi = parse_wifi_info(read("wifi_after.txt") or read("wifi_before.txt"))

    lines = [f"=== MHI2Q CarPlay Network Profile: {profile_dir.name} ==="]
    verdicts: list[str] = []

    # 1. Wi-Fi radio config
    if wifi:
        lines.append("Wi-Fi uap0 : " + ", ".join(f"{k}={v}" for k, v in sorted(wifi.items())))
        if "DISABLED" in wifi.get("wmm_vi_ampdu", ""):
            verdicts.append("WIFI_WMM: TID 4/5 (Video) A-MPDU is DISABLED — apply Wave 1 wifi_ie WMM tune")
        if wifi.get("rxwinsize") and int(wifi["rxwinsize"]) <= 16:
            verdicts.append(f"WIFI_BA: rxwinsize={wifi['rxwinsize']} <= 16 — raise addbapara to 32")

    # 2. PF ALTQ queue deltas
    pf_drops_total = 0
    if pf1:
        lines.append("PF ALTQ deltas (pkts / dropped):")
        for q in sorted(pf1):
            p1, b1, d1, _ = pf1[q]
            p0, b0, d0, _ = pf0.get(q, (0, 0, 0, 0))
            dp, db, dd = p1 - p0, b1 - b0, d1 - d0
            if dp > 0 or dd > 0:
                lines.append(f"  {q:12s}: +{dp:6d} pkts ({db/1024.0:8.1f} KB), dropped=+{dd}")
            pf_drops_total += max(0, dd)
            if dd > 0 and q in ("video_out", "video_ack", "med_out", "med_ack", "control_out", "audio_out", "default_out"):
                verdicts.append(f"PF_DROP: queue {q} dropped +{dd} packets during capture")

    # 3. uap0 interface throughput & errors
    if len(uap) >= 2:
        rx_mbps = [max(0, uap[i]["ibytes"] - uap[i - 1]["ibytes"]) * 8.0 / 1e6 for i in range(1, len(uap))]
        tx_mbps = [max(0, uap[i]["obytes"] - uap[i - 1]["obytes"]) * 8.0 / 1e6 for i in range(1, len(uap))]
        dierr = uap[-1]["ierrs"] - uap[0]["ierrs"]
        doerr = uap[-1]["oerrs"] - uap[0]["oerrs"]
        lines.append(
            f"uap0 L2    : RX avg={statistics.mean(rx_mbps):.2f} Mbps (max={max(rx_mbps):.2f}), "
            f"TX avg={statistics.mean(tx_mbps):.2f} Mbps, Ierrs=+{dierr}, Oerrs=+{doerr}"
        )
        if dierr > 0 or doerr > 0:
            verdicts.append(f"WIFI_ERR: uap0 interface errors Ierrs=+{dierr} Oerrs=+{doerr}")

    # 4. TCP/UDP stack deltas
    if ns1:
        retrans = max(0, ns1.get("tcp_retrans_pkts", 0) - ns0.get("tcp_retrans_pkts", 0))
        ooo = max(0, ns1.get("tcp_ooo_pkts", 0) - ns0.get("tcp_ooo_pkts", 0))
        dupack = max(0, ns1.get("tcp_dup_acks", 0) - ns0.get("tcp_dup_acks", 0))
        udp_drop = max(0, ns1.get("udp_full_sock", 0) - ns0.get("udp_full_sock", 0))
        lines.append(f"TCP/UDP    : retrans=+{retrans} ooo=+{ooo} dup_acks=+{dupack} udp_buf_drops=+{udp_drop}")
        if ooo > 50 or dupack > 50 or retrans > 20:
            verdicts.append(f"TCP_LOSS: elevated TCP recovery (retrans=+{retrans}, ooo=+{ooo}, dup_acks=+{dupack})")
        if udp_drop > 0:
            verdicts.append(f"UDP_DROP: socket buffer overflow drops=+{udp_drop} (check SO_RCVBUF)")

    # 5. Ping RTT & loss to iPhone
    if ping.get("count", 0) > 0:
        lines.append(
            f"Ping iPhone: n={int(ping['count'])} loss={ping['loss_pct']:.1f}% "
            f"min={ping['min_ms']:.1f}ms p50={ping['p50_ms']:.1f}ms p95={ping['p95_ms']:.1f}ms max={ping['max_ms']:.1f}ms"
        )
        if ping["loss_pct"] > 1.0 or ping["p95_ms"] > 45.0:
            verdicts.append(
                f"RF_JITTER: iPhone RTT p95={ping['p95_ms']:.1f}ms max={ping['max_ms']:.1f}ms loss={ping['loss_pct']:.1f}% (2.4 GHz congestion / BT coex / iPhone PS)"
            )

    # 6. Main screen 110 telemetry
    if s110:
        fps_avg = statistics.mean(r["fps"] for r in s110)
        kbps_avg = statistics.mean(r["kbps"] for r in s110)
        kbps_min = min(r["kbps"] for r in s110)
        r_max = max(r["read_max_us"] for r in s110)
        a_avg = statistics.mean(r["aead_avg_us"] for r in s110)
        a_max = max(r["aead_max_us"] for r in s110)
        gap_max = max(r["gap_max_ms"] for r in s110)
        lines.append(
            f"Screen 110 : windows={len(s110)} fps_avg={fps_avg:.1f} kbps_avg={kbps_avg:.0f} (min={kbps_min:.0f}) "
            f"read_max={r_max/1000.0:.1f}ms aead_avg={a_avg:.0f}us (max={a_max:.0f}us) gap_max={gap_max:.0f}ms"
        )
        if a_avg > 3000.0:
            verdicts.append(f"CPU_AEAD: screen 110 ChaCha20 avg={a_avg:.0f}us (>3ms/frame)")
        if gap_max > 80.0 and a_max < 3000.0:
            verdicts.append(
                f"NET_STALL: screen 110 frame gap_max={gap_max:.0f}ms while AEAD max={a_max:.0f}us -> pure network/socket stall"
            )

    if not verdicts:
        verdicts.append("HEALTHY: no PF drops, low RTT/loss, and smooth 110 delivery")

    lines.append("BOTTLENECK VERDICT:")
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
        for tag in ("WIFI_WMM", "WIFI_BA", "PF_DROP", "WIFI_ERR", "TCP_LOSS", "RF_JITTER", "NET_STALL"):
            assert tag in joined, f"missing {tag} in:\n{report}"
    print("analyze_net_profile self-test: PASS (detected all 7 bottleneck signatures)")


def main() -> None:
    if len(sys.argv) < 2 or sys.argv[1] == "--self-test":
        self_test()
        return
    report, _ = analyze_dir(Path(sys.argv[1]))
    print(report)


if __name__ == "__main__":
    main()
