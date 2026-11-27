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
}

impl BtReconnect {
    pub fn ready(&mut self, now: u64) {
        self.supported = true;
        self.arm(now);
    }

    pub fn arm(&mut self, now: u64) {
        if self.supported && self.due.is_none() {
            self.attempt = 0;
            self.due = Some(now);
            self.preferred = None;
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
        self.arm(now);
        if preferred.is_some() {
            self.preferred = preferred;
        }
        cancel
    }

    pub fn connected(&mut self) {
        self.due = None;
        self.peer = None;
    }

    pub fn tick(&mut self, now: u64, suppressed: bool, policy: &Path) -> Option<BridgeFrame> {
        if suppressed {
            return self.stop();
        }
        let due = self.due.is_some_and(|due| now >= due);
        if self.due.is_none() && now >= self.request_until {
            self.peer = None;
        }
        if !due && (self.peer.is_none() || now < self.policy_due) {
            return None;
        }
        self.policy_due = now.saturating_add(POLICY_INTERVAL_MS);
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
}
