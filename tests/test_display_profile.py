"""Synthetic windows formatted like the HU log writers. No network or HU."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from analyze_net_profile import analyze_dir

MAIN = ("[WMEDIA] 110 stats: fps=30.0 kbps=3000 frames=60 bytes=750000 "
        "read_avg_us=1200 read_max_us=5200 aead_avg_us=140 aead_max_us=380 gap_max_ms=33")
CLUSTER = ("[altscreen] 111 pace gen=7 n=300 fwd=300 arrival_us=33333/35000 samples=299 zero=0 "
           "read_us=20000/34999 work_us=150/800 pts_us=33333/35000 pts_n=299 bad=1 "
           "recv_calls=100 poll_calls=2 would_block=2 bytes=90000")
RENDER = ("altscreen_render[qnx] timing present_queue n=300 mean_us=15000 p50_us=16384 "
          "p95_us=91234 p99_us=91234 max_us=91234 over33=27 over66=4")


class DisplayProfile(unittest.TestCase):
    def profile(self, media="", renderer="", **files):
        with tempfile.TemporaryDirectory() as td:
            for name, body in dict(media_logs=media, altscreen_render=renderer, **files).items():
                (Path(td) / (name + ".txt")).write_text(body)
            return analyze_dir(Path(td))[0]

    def test_absence_is_not_success(self):
        for report in (self.profile(), self.profile("111 pace gen=?"), self.profile("110 stats: fps=1..2")):
            self.assertIn("INSUFFICIENT", report)
            self.assertNotIn("HEALTHY", report)

    def test_ping_without_replies(self):
        result = self.profile(ping_iphone="5 packets transmitted, 0 received, 100% packet loss")
        self.assertIn("100.0%", result)
        self.assertNotIn("HEALTHY", result)

    def test_truncated_ping(self):
        for partial in ("time=58.0 ms", "time=58.0 ms\ntime=1..3 ms\n100..0% packet loss"):
            report = self.profile(MAIN+"\n"+CLUSTER, ping_iphone=partial)
            self.assertIn("loss=unknown", report)
            self.assertIn("PING: iPhone RTT", report)
            self.assertNotIn("RF_JITTER", report)
        self.assertIn("INSUFFICIENT", self.profile(MAIN, ping_iphone="time=1..3 ms"))

    def test_incomplete_renderer(self):
        for line in ("altscreen_render[qnx]: timing owner_gen=7 last_seq=300 mailbox=1 superseded=0",
                     RENDER[:60], RENDER.replace("n=300", "n=0")):
            self.assertIn("display latency unknown", self.profile(MAIN, line))

    def test_interface_elapsed_seconds(self):
        a = "=== SAMPLE 0 123 ===\nuap0 1500 <Link> aa 0 0"
        b = "=== SAMPLE 1 125 ===\nuap0 1500 <Link> aa 2000000 1000"
        self.assertIn("RX avg=8.00 Mbps", self.profile(MAIN, uap0_samples=a+"\n"+b))
        self.assertNotIn("RX avg=", self.profile(MAIN, uap0_samples=b+"\n"+a))

    def test_no_invented_counter_delta(self):
        result = self.profile(netstat_after="800 data packets retransmitted",
                              pf_after="queue med_out on uap0\npkts: 150 bytes: 1900 dropped pkts: 20 bytes: 100")
        self.assertNotIn("TCP_LOSS", result)
        self.assertNotIn("PF_DROP", result)

    def test_regular(self):
        result = self.profile(MAIN + "\n" + CLUSTER)
        self.assertIn("110", result)
        self.assertIn("111", result)
        self.assertIn("NO_FLAGS", result)

    def test_independent_gaps(self):
        result = self.profile(MAIN.replace("gap_max_ms=33", "gap_max_ms=120") + "\n" + CLUSTER)
        self.assertIn("GAP_110", result)
        self.assertNotIn("GAP_111", result)
        self.assertNotIn("NET_STALL", result)
        self.assertNotIn("pure network", result)
        result = self.profile(MAIN + "\n" + CLUSTER.replace("33333/35000", "33333/123000", 1))
        self.assertIn("GAP_111", result)
        self.assertNotIn("GAP_110", result)

    def test_idle_unknown_pts(self):
        result = self.profile(CLUSTER.replace("pts_n=299", "pts_n=0").replace("33333/35000", "120000/600000"))
        self.assertIn("pts=unknown", result)
        self.assertIn("idle", result)
        self.assertNotIn("NET_STALL", result)

    def test_zero_forward_and_truncation(self):
        for line in (CLUSTER.replace("fwd=300", "fwd=0"), "111 pace gen=9 n=300 fwd=0"):
            result = self.profile(line)
            self.assertIn("NO_FORWARD", result)
            self.assertNotIn("HEALTHY", result)
            self.assertNotIn("dropped 300", result)

    def test_same_generation_reused(self):
        result = self.profile("111 pace begin gen=7 maxFPS=30\n" + CLUSTER +
                              "\n111 pace begin gen=7 maxFPS=15\n" + CLUSTER.replace("fwd=300","fwd=0"))
        self.assertIn("session=1 gen=7 n=300 fwd=300", result)
        self.assertIn("session=2 gen=7 n=300 fwd=0", result)
        self.assertNotIn("n=600", result)

    def test_unrelated_generation_and_malformed_begin(self):
        for begin in ("111 pace begin gen=8 maxFPS=15", "111 pace begin gen=?"):
            result = self.profile(begin + "\n" + CLUSTER)
            self.assertIn("session=unknown gen=7 n=300", result)

    def test_local_queue_and_renderer(self):
        forward = "forward pace gen=7 attempted=300 sent=298 queue_p95_us=98421 work_p95_us=2048"
        result = self.profile(CLUSTER + "\n" + forward, RENDER)
        self.assertIn("queue_p95_us=98421", result)
        self.assertIn("present_queue", result)
        self.assertIn("over66=4", result)
        self.assertIn("QUEUE_111", result)
        self.assertIn("STAGE_111", result)
        self.assertNotIn("dropped", result)

    def test_insufficient_counts_and_nonadjacent_rows(self):
        for media in ("111 pace gen=1 n=0 fwd=0", "111 pace gen=3 n=1 fwd=2",
                      MAIN.replace("frames=60", "frames=0"), MAIN.replace(" kbps=", "\nkbps=")):
            report = self.profile(media)
            self.assertIn("INSUFFICIENT", report)
            self.assertNotIn("NO_FLAGS", report)

    def test_sender_telemetry_keeps_own_units(self):
        result = self.profile("111 sender gen=7 after_au=2 valid=0x284 submitSurfaceFPS=18.000 "
                              "sinkOverflowDropFPS=2.000 encoderCurrentFPS=30.000")
        self.assertIn("sinkOverflowDropFPS=2.000", result)
        self.assertNotIn("HEALTHY", result)


if __name__ == "__main__":
    unittest.main()
