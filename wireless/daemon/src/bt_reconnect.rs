use crate::{BridgeFrame, TYPE_CONNECT_CANCEL, TYPE_CONNECT_REQUEST};
use std::path::Path;

// Give stock Bluetooth time to establish a link, then space attempts farther
// apart and wait for a wake or RFCOMM loss once the boot budget is exhausted.
const BACKOFF_MS: [u64; 6] = [0, 2_000, 4_000, 8_000, 15_000, 30_000];
const POLICY_INTERVAL_MS: u64 = 1_000;
const REQUEST_LIFETIME_MS: u64 = 13_000;

#[derive(Default)]
pub(crate) struct BtReconnect {
    supported: bool,
    attempt: usize,
    due: Option<u64>,
    peer: Option<[u8; 6]>,
    policy_due: u64,
    request_until: u64,
    preferred: Option<[u8; 6]>,
    one_shot_probe: Option<[u8; 6]>,
    one_shot_active: bool,
    arm_deferred: bool,
}

impl BtReconnect {
    pub fn ready(&mut self, now: u64) {
        self.supported = true;
        self.arm(now);
    }

    pub fn arm(&mut self, now: u64) {
        if !self.supported {
            return;
        }
        if self.one_shot_active && self.due.is_none() && now >= self.request_until {
            self.peer = None;
            self.one_shot_active = false;
        }
        if self.one_shot_active {
            self.arm_deferred = true;
            return;
        }
        if self.due.is_none() {
            self.attempt = 0;
            self.due = Some(now);
            self.preferred = None;
            self.arm_deferred = false;
        }
    }

    pub fn trigger(
        &mut self,
        now: u64,
        preferred: Option<[u8; 6]>,
        policy: &Path,
    ) -> Option<BridgeFrame> {
        if !self.supported {
            return None;
        }
        let preferred = preferred.filter(|address| {
            crate::recovery::read_eligible_peers(policy)
                .iter()
                .filter_map(|p| sdk_address(&p.key))
                .any(|eligible| &eligible == address)
        });
        let cancel = if preferred.is_some() && self.peer.is_some() && self.peer != preferred {
            self.stop()
        } else {
            None
        };
        if self.one_shot_probe.take().is_some() {
            // A queued one-shot probe sets `due = Some(...)` without resetting `attempt`;
            // clear `due` so `arm(now)` resets `attempt = 0` for the known-peer wake.
            self.due = None;
        }
        self.arm_deferred = false;
        self.arm(now);
        if preferred.is_some() {
            self.preferred = preferred;
        }
        cancel
    }

    /// Trigger a single bounded outbound SDP+RFCOMM probe for a brand-new BT phone
    /// connected/paired from MMI (not yet in `wireless_policy.conf` `known=`).
    /// Never retries on failure so Android phones are probed at most once without disruption.
    pub fn trigger_new_peer_probe(
        &mut self,
        now: u64,
        address: [u8; 6],
        policy: &Path,
    ) -> Option<BridgeFrame> {
        if !self.supported || !crate::recovery::is_wireless_enabled_and_not_denied(policy, address) {
            return None;
        }
        if self.peer == Some(address) && self.one_shot_active && now < self.request_until {
            return None;
        }
        let cancel = if self.peer.is_some() {
            self.stop()
        } else {
            None
        };
        self.one_shot_probe = Some(address);
        self.due = Some(now);
        cancel
    }

    pub fn connected(&mut self) {
        self.due = None;
        self.peer = None;
        self.one_shot_probe = None;
        self.one_shot_active = false;
        self.arm_deferred = false;
    }

    pub fn tick(&mut self, now: u64, suppressed: bool, policy: &Path) -> Option<BridgeFrame> {
        if suppressed {
            return self.stop();
        }
        if self.due.is_none() && now >= self.request_until {
            self.peer = None;
            let was_one_shot = self.one_shot_active;
            self.one_shot_active = false;
            if was_one_shot && self.arm_deferred {
                self.arm_deferred = false;
                self.attempt = 0;
                self.due = Some(now);
                self.preferred = None;
            }
        }
        let due = self.due.is_some_and(|due| now >= due);
        if !due && (self.peer.is_none() || now < self.policy_due) {
            return None;
        }
        self.policy_due = now.saturating_add(POLICY_INTERVAL_MS);
        if self.one_shot_active {
            if let Some(peer) = self.peer {
                if !crate::recovery::is_wireless_enabled_and_not_denied(policy, peer) {
                    return self.stop();
                }
            }
            if !due {
                return None;
            }
        }
        if due {
            if let Some(probe_addr) = self.one_shot_probe.take() {
                if !crate::recovery::is_wireless_enabled_and_not_denied(policy, probe_addr) {
                    self.due = None;
                    return None;
                }
                self.peer = Some(probe_addr);
                self.one_shot_active = true;
                self.request_until = now.saturating_add(REQUEST_LIFETIME_MS);
                self.due = None;
                return Some(BridgeFrame {
                    kind: TYPE_CONNECT_REQUEST,
                    generation: 0,
                    data: probe_addr.to_vec(),
                });
            }
        }
        let peers = crate::recovery::read_eligible_peers(policy);
        let addresses = peers.iter().filter_map(|peer| sdk_address(&peer.key));
        // Retain the selected peer while this cycle owns a possible graft
        // attempt. Recheck eligibility even after the retry budget expires.
        if self
            .peer
            .is_some_and(|peer| !addresses.clone().any(|addr| addr == peer))
        {
            return self.stop();
        }
        if !due {
            return None;
        }
        let preferred = self
            .preferred
            .filter(|addr| addresses.clone().any(|peer| &peer == addr));
        let Some(peer) = self
            .peer
            .or(preferred)
            .or_else(|| addresses.into_iter().next())
        else {
            return self.stop();
        };
        self.peer = Some(peer);
        self.one_shot_active = false;
        self.request_until = now.saturating_add(REQUEST_LIFETIME_MS);
        self.attempt += 1;
        self.due = BACKOFF_MS
            .get(self.attempt)
            .map(|delay| now.saturating_add(*delay));
        Some(BridgeFrame {
            kind: TYPE_CONNECT_REQUEST,
            generation: 0,
            data: peer.to_vec(),
        })
    }

    fn stop(&mut self) -> Option<BridgeFrame> {
        self.due = None;
        self.one_shot_probe = None;
        self.one_shot_active = false;
        self.arm_deferred = false;
        self.peer.take().map(|_| BridgeFrame {
            kind: TYPE_CONNECT_CANCEL,
            generation: 0,
            data: Vec::new(),
        })
    }
}

pub(crate) fn sdk_address(key: &str) -> Option<[u8; 6]> {
    crate::wifi_ie::parse_mac(key.strip_prefix("bt:")?).ok()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    #[test]
    fn boots_only_after_ready_and_sends_sdk_byte_order_with_bounded_retries() {
        let p =
            std::env::temp_dir().join(format!("mhi2q-bt-reconnect-boot-{}", std::process::id()));
        let mut f = std::fs::File::create(&p).unwrap();
        writeln!(
            f,
            "known=bt:01:02:03:04:05:06\nlast_used=bt:54:D4:A9:52:E2:F8"
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.arm(0);
        assert_eq!(retry.tick(0, false, &p), None);
        retry.ready(0);
        let mut now = 0;
        for delay in BACKOFF_MS {
            now += delay;
            let frame = retry.tick(now, false, &p).unwrap();
            assert_eq!(
                frame.encode().unwrap(),
                [4, 0, 6, 0, 0, 0, 0, 0, 0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8]
            );
        }
        assert_eq!(retry.tick(now + 60_000, false, &p), None);
        retry.arm(now + 60_001);
        assert_eq!(
            retry.tick(now + 60_001, false, &p).unwrap().kind,
            TYPE_CONNECT_REQUEST
        );
        retry.connected();
        assert_eq!(retry.tick(now + 90_000, false, &p), None);
        retry.arm(now + 90_001);
        assert_eq!(
            retry.tick(now + 90_001, false, &p).unwrap().kind,
            TYPE_CONNECT_REQUEST
        );
        std::fs::remove_file(p).unwrap();
    }

    #[test]
    fn wake_can_switch_to_another_eligible_phone() {
        let p =
            std::env::temp_dir().join(format!("mhi2q-bt-reconnect-wake-{}", std::process::id()));
        std::fs::write(
            &p,
            "last_used=bt:01:02:03:04:05:06\nknown=bt:06:05:04:03:02:01\n",
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().data, [1, 2, 3, 4, 5, 6]);
        assert_eq!(retry.trigger(1, Some([0; 6]), &p), None);
        assert_eq!(
            retry.trigger(2, Some([6, 5, 4, 3, 2, 1]), &p).unwrap().kind,
            TYPE_CONNECT_CANCEL
        );
        assert_eq!(retry.tick(2, false, &p).unwrap().data, [6, 5, 4, 3, 2, 1]);
        std::fs::remove_file(p).unwrap();
    }

    #[test]
    fn wired_and_denied_cancel_pending_attempt() {
        let p =
            std::env::temp_dir().join(format!("mhi2q-bt-reconnect-policy-{}", std::process::id()));
        let known = "known=bt:01:02:03:04:05:06\n";
        std::fs::write(&p, known).unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().kind, TYPE_CONNECT_REQUEST);
        assert_eq!(retry.tick(1, true, &p).unwrap().kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(2, true, &p), None);
        retry.arm(3);
        assert_eq!(retry.tick(3, false, &p).unwrap().kind, TYPE_CONNECT_REQUEST);
        std::fs::write(&p, format!("{known}denied=bt:01:02:03:04:05:06\n")).unwrap();
        assert_eq!(
            retry.tick(1_003, false, &p).unwrap().kind,
            TYPE_CONNECT_CANCEL
        );
        retry.arm(1_004);
        assert_eq!(retry.tick(1_004, false, &p), None);
        std::fs::remove_file(p).unwrap();
    }

    #[test]
    fn new_peer_probe_is_single_shot_and_respects_wireless_and_denied() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-new-probe-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&p);
        let new_phone = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01];

        let mut retry = BtReconnect::default();
        // Not ready yet -> ignored
        assert_eq!(retry.trigger_new_peer_probe(0, new_phone, &p), None);

        retry.ready(0);
        // Fresh unit (no wireless_policy.conf yet): normal tick sends nothing
        assert_eq!(retry.tick(0, false, &p), None);

        // Brand-new phone paired from MMI triggers a single bounded probe
        assert_eq!(retry.trigger_new_peer_probe(100, new_phone, &p), None);
        let frame = retry.tick(100, false, &p).unwrap();
        assert_eq!(frame.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(frame.data, new_phone);

        // Must NOT retry after REQUEST_LIFETIME_MS (Android / non-CarPlay safety)
        assert_eq!(retry.tick(100 + 2_000, false, &p), None);
        assert_eq!(retry.tick(100 + REQUEST_LIFETIME_MS, false, &p), None);
        assert_eq!(retry.tick(100 + 60_000, false, &p), None);

        // Denied phone is never probed
        std::fs::write(&p, "wireless=1\ndenied=bt:AA:BB:CC:DD:EE:01\n").unwrap();
        assert_eq!(retry.trigger_new_peer_probe(70_000, new_phone, &p), None);
        assert_eq!(retry.tick(70_000, false, &p), None);

        // Wireless OFF disables new-peer probing
        std::fs::write(&p, "wireless=0\n").unwrap();
        assert_eq!(retry.trigger_new_peer_probe(80_000, new_phone, &p), None);
        assert_eq!(retry.tick(80_000, false, &p), None);

        // Cancels in-flight probe if user denies phone mid-probe
        std::fs::write(&p, "wireless=1\n").unwrap();
        assert_eq!(retry.trigger_new_peer_probe(90_000, new_phone, &p), None);
        assert_eq!(
            retry.tick(90_000, false, &p).unwrap().kind,
            TYPE_CONNECT_REQUEST
        );
        std::fs::write(&p, "wireless=0\n").unwrap();
        assert_eq!(
            retry.tick(91_000, false, &p).unwrap().kind,
            TYPE_CONNECT_CANCEL
        );

        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn arm_during_one_shot_is_deferred_and_trigger_resets_attempt_budget() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-defer-{}",
            std::process::id()
        ));
        let known = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06];
        let unknown = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x02];
        std::fs::write(&p, "wireless=1\nknown=bt:01:02:03:04:05:06\n").unwrap();

        let mut retry = BtReconnect::default();
        retry.ready(0);
        // Exhaust known-peer backoff budget (6 attempts)
        let mut now = 0;
        for delay in BACKOFF_MS {
            now += delay;
            assert_eq!(retry.tick(now, false, &p).unwrap().data, known);
        }
        now += REQUEST_LIFETIME_MS + 1;
        assert_eq!(retry.tick(now, false, &p), None);

        // Scenario A: one-shot probe in flight + arm() arrives -> runs as soon as one-shot expires
        assert_eq!(retry.trigger_new_peer_probe(now, unknown, &p), None);
        assert_eq!(retry.tick(now, false, &p).unwrap().data, unknown);
        retry.arm(now + 1_000);
        assert_eq!(retry.tick(now + 2_000, false, &p), None);
        // At expiry, deferred arm fires immediately for known peer
        assert_eq!(
            retry.tick(now + REQUEST_LIFETIME_MS, false, &p).unwrap().data,
            known
        );

        // Scenario B: queued one-shot probe replaced by trigger() gets full retry budget (attempt reset to 0)
        // First exhaust again
        let mut t = now + REQUEST_LIFETIME_MS;
        for delay in &BACKOFF_MS[1..] {
            t += *delay;
            assert_eq!(retry.tick(t, false, &p).unwrap().data, known);
        }
        t += REQUEST_LIFETIME_MS + 1;
        assert_eq!(retry.tick(t, false, &p), None);

        // Queue one-shot without ticking, then known-peer trigger arrives
        assert_eq!(retry.trigger_new_peer_probe(t, unknown, &p), None);
        assert_eq!(retry.trigger(t + 1, Some(known), &p), None);
        let mut t2 = t + 1;
        for delay in BACKOFF_MS {
            t2 += delay;
            assert_eq!(retry.tick(t2, false, &p).unwrap().data, known);
        }

        let _ = std::fs::remove_file(&p);
    }
}
