//! RFCOMM is a bootstrap lifetime, not a media-session lifetime. This ledger
//! never infers native teardown from TCP/DNS failure or SI INITIALIZED alone.
use crate::receiver_control::{PeerIdentity, ReceiverPhase};
use std::path::Path;

const LOST_LINK_MAX_ATTEMPTS: u8 = 3;
const LOST_LINK_BACKOFF_MS: [u64; 3] = [5_000, 10_000, 20_000];
const COLD_START_BACKOFF_MS: [u64; 3] = [2_000, 6_000, 14_000];

/// Bounded recovery for a previously authenticated peer when RFCOMM is absent
/// (either after RFCOMM drop + IP media end, or at cold boot for `last_used`).
/// Never loops indefinitely and always yields to a live RFCOMM connection or
/// SI policy denial.
#[derive(Debug, Clone)]
pub struct LostLinkRecovery {
    peer: Option<PeerIdentity>,
    armed: bool,
    cold_start: bool,
    probing: bool,
    starting: bool,
    attempts: u8,
    due: u64,
    synthetic_generation: u32,
}

impl Default for LostLinkRecovery {
    fn default() -> Self {
        Self {
            peer: None,
            armed: false,
            cold_start: false,
            probing: false,
            starting: false,
            attempts: 0,
            due: 0,
            synthetic_generation: 0x8000_0000,
        }
    }
}

impl LostLinkRecovery {
    pub fn remember(&mut self, peer: PeerIdentity) {
        self.peer = Some(peer);
        self.armed = false;
        self.cold_start = false;
        self.probing = false;
        self.starting = false;
        self.attempts = 0;
    }

    pub fn clear(&mut self) {
        self.peer = None;
        self.armed = false;
        self.cold_start = false;
        self.probing = false;
        self.starting = false;
        self.attempts = 0;
    }

    pub fn cancel_probe(&mut self) {
        self.armed = false;
        self.probing = false;
        self.starting = false;
    }

    pub fn arm_cold_start(&mut self, peer: PeerIdentity, now: u64) {
        self.peer = Some(peer);
        self.armed = true;
        self.cold_start = true;
        self.probing = false;
        self.starting = false;
        self.attempts = 0;
        self.due = now.saturating_add(COLD_START_BACKOFF_MS[0]);
    }

    pub fn arm_after_media_end(&mut self, now: u64) -> bool {
        if self.peer.is_none() {
            return false;
        }
        self.armed = true;
        self.cold_start = false;
        self.probing = false;
        self.starting = false;
        self.attempts = 0;
        self.due = now.saturating_add(LOST_LINK_BACKOFF_MS[0]);
        true
    }

    #[cfg(test)]
    pub fn peer(&self) -> Option<&PeerIdentity> {
        self.peer.as_ref()
    }

    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_due(&mut self, now: u64) -> Option<(u32, PeerIdentity)> {
        if !self.armed
            || self.probing
            || self.starting
            || self.attempts >= LOST_LINK_MAX_ATTEMPTS
            || now < self.due
        {
            return None;
        }
        let peer = self.peer.clone()?;
        self.synthetic_generation = self.synthetic_generation.wrapping_add(1).max(0x8000_0001);
        self.probing = true;
        self.attempts = self.attempts.saturating_add(1);
        let schedule = if self.cold_start {
            &COLD_START_BACKOFF_MS
        } else {
            &LOST_LINK_BACKOFF_MS
        };
        let next_idx = (self.attempts as usize).min(schedule.len() - 1);
        self.due = now.saturating_add(schedule[next_idx]);
        if self.attempts >= LOST_LINK_MAX_ATTEMPTS {
            self.armed = false;
        }
        Some((self.synthetic_generation, peer))
    }

    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_reachable(&mut self, generation: u32) -> Option<PeerIdentity> {
        if !self.probing || generation != self.synthetic_generation {
            return None;
        }
        self.probing = false;
        self.starting = true;
        self.armed = false;
        self.peer.clone()
    }

    pub fn start_succeeded(&mut self, generation: u32) -> Option<PeerIdentity> {
        if !self.starting || generation != self.synthetic_generation {
            return None;
        }
        self.starting = false;
        self.armed = false;
        self.peer.clone()
    }

    pub fn probe_failed(&mut self, generation: u32, denied: bool) {
        if generation != self.synthetic_generation {
            return;
        }
        self.probing = false;
        self.starting = false;
        if denied {
            self.clear();
        } else if self.peer.is_some() && self.attempts < LOST_LINK_MAX_ATTEMPTS {
            self.armed = true;
        }
    }

    pub fn is_synthetic(&self, generation: u32) -> bool {
        generation >= 0x8000_0001
    }
}

/// Read the persisted SI Stage 1 policy store (`wireless_policy.conf`) to find
/// an eligible `last_used` peer for cold-start discovery. Returns `None` if
/// wireless or auto-connect is disabled, or if `last_used` is permanently denied.
pub fn read_cold_start_peer(path: &Path) -> Option<PeerIdentity> {
    let text = std::fs::read_to_string(path).ok()?;
    let mut wireless = true;
    let mut auto_connect = true;
    let mut last_used: Option<String> = None;
    let mut denied: Vec<String> = Vec::new();
    for raw in text.lines() {
        let line = raw.trim();
        if let Some(v) = line.strip_prefix("wireless=") {
            wireless = v != "0";
        } else if let Some(v) = line.strip_prefix("auto=") {
            auto_connect = v != "0";
        } else if let Some(v) = line.strip_prefix("last_used=") {
            if v.starts_with("bt:") && v.len() == 20 {
                last_used = Some(v.to_string());
            }
        } else if let Some(v) = line.strip_prefix("denied=") {
            denied.push(v.to_string());
        }
    }
    if !wireless || !auto_connect {
        return None;
    }
    let key = last_used?;
    if denied.iter().any(|d| d == &key) {
        return None;
    }
    let hex = key.strip_prefix("bt:")?;
    let bytes = crate::wifi_ie::parse_mac(hex).ok()?;
    if bytes == [0; 6] || bytes == [0xFF; 6] {
        return None;
    }
    Some(PeerIdentity {
        key,
        name: "iPhone".to_string(),
    })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Stage {
    Dormant,
    Starting,
    AwaitingMedia,
    Streaming,
    Draining,
    Blocked,
    AwaitPeer,
}

pub struct Recovery {
    generation: Option<u32>,
    template: Option<Vec<u8>>,
    stage: Stage,
    due: u64,
    probing: bool,
}
impl Default for Recovery {
    fn default() -> Self {
        Self {
            generation: None,
            template: None,
            stage: Stage::Dormant,
            due: 0,
            probing: false,
        }
    }
}
impl Recovery {
    pub fn reset(&mut self, generation: Option<u32>) {
        *self = Self {
            generation,
            ..Self::default()
        };
    }
    pub fn offer(&mut self, generation: u32, reply: Vec<u8>) -> bool {
        if self.generation != Some(generation) {
            return false;
        }
        self.template = Some(reply);
        if !matches!(self.stage, Stage::Dormant | Stage::AwaitPeer) {
            return false;
        }
        self.stage = Stage::Starting;
        self.probing = false;
        true
    }
    pub fn started(&mut self, generation: u32, success: bool, now: u64) {
        if self.generation != Some(generation) || self.stage != Stage::Starting {
            return;
        }
        self.stage = if success {
            Stage::AwaitingMedia
        } else {
            Stage::AwaitPeer
        };
        self.due = now.saturating_add(2000);
        self.probing = false;
    }
    pub fn observe(&mut self, generation: u32, phase: ReceiverPhase, now: u64) -> bool {
        if self.generation != Some(generation) {
            return false;
        }
        let next = match phase {
            ReceiverPhase::Streaming => Stage::Streaming,
            ReceiverPhase::Draining => Stage::Draining,
            ReceiverPhase::Blocked => Stage::Blocked,
            ReceiverPhase::Ended | ReceiverPhase::Restarted => Stage::AwaitPeer,
            _ => return false,
        };
        self.stage = next;
        self.probing = false;
        self.due = now.saturating_add(1000);
        true // Cancel any old discovery/connect task on this native transition.
    }
    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_due(&mut self, now: u64, available: bool) -> Option<u32> {
        if !available
            || self.stage != Stage::AwaitPeer
            || self.probing
            || self.template.is_none()
            || now < self.due
        {
            return None;
        }
        self.probing = true;
        self.generation
    }
    #[cfg(any(test, target_os = "nto"))]
    pub fn reachable(&mut self, generation: u32, available: bool) -> Option<Vec<u8>> {
        if self.generation != Some(generation)
            || self.stage != Stage::AwaitPeer
            || !self.probing
            || !available
        {
            return None;
        }
        self.stage = Stage::Starting;
        self.probing = false;
        self.template.clone()
    }
    pub fn denied(&mut self, generation: u32) {
        if self.generation != Some(generation) {
            return;
        }
        self.stage = Stage::Blocked;
        self.probing = false;
    }
    #[cfg(target_os = "nto")]
    pub fn probe_cancelled(&mut self) {
        if self.stage == Stage::AwaitPeer {
            self.probing = false;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn unchanged_bt_waits_for_native_end_then_same_peer_probe() {
        let mut r = Recovery::default();
        r.reset(Some(7));
        assert!(r.offer(7, vec![1]));
        assert!(!r.offer(7, vec![1]));
        r.started(7, true, 0);
        r.observe(7, ReceiverPhase::Streaming, 1);
        assert!(!r.offer(7, vec![2]));
        assert_eq!(r.probe_due(99999, true), None);
        r.observe(7, ReceiverPhase::Draining, 100000);
        assert_eq!(r.probe_due(200000, true), None);
        r.observe(7, ReceiverPhase::Ended, 200001);
        assert_eq!(r.probe_due(201000, true), None);
        assert_eq!(r.probe_due(201001, false), None);
        assert_eq!(r.probe_due(201001, true), Some(7));
        assert_eq!(r.probe_due(999999, true), None);
        assert_eq!(r.reachable(6, true), None);
        assert_eq!(r.reachable(7, true), Some(vec![2]));
        r.started(7, true, 201100);
        r.observe(7, ReceiverPhase::Streaming, 201200);
        assert!(!r.offer(7, vec![3])); // Repeated phone availability cannot re-activate.
        r.reset(Some(8));
        assert!(!r.observe(7, ReceiverPhase::Ended, 400000));
        assert_eq!(r.probe_due(500000, true), None);
    }
    #[test]
    fn native_si_child_restart_rechecks_peer_without_repeating_bluetooth_auth() {
        let mut r = Recovery::default();
        r.reset(Some(7));
        assert!(r.offer(7, vec![1]));
        r.started(7, true, 0);
        r.observe(7, ReceiverPhase::Streaming, 1);
        assert!(r.observe(7, ReceiverPhase::Restarted, 2));
        assert_eq!(r.probe_due(1001, true), None);
        assert_eq!(r.probe_due(1002, false), None);
        assert_eq!(r.probe_due(1002, true), Some(7));
        assert_eq!(r.reachable(7, true), Some(vec![1]));
        assert!(!r.offer(7, vec![2]));
    }
    #[test]
    fn wired_preemption_and_failed_start_never_skip_cleanup_signal() {
        let mut r = Recovery::default();
        r.reset(Some(1));
        assert!(r.offer(1, vec![1]));
        r.started(1, false, 0);
        r.observe(1, ReceiverPhase::Draining, 1);
        assert_eq!(r.probe_due(999999, true), None);
        r.observe(1, ReceiverPhase::Blocked, 2);
        assert!(!r.offer(1, vec![2]));
        assert_eq!(r.probe_due(999999, true), None);
        r.observe(1, ReceiverPhase::Ended, 1000);
        assert_eq!(r.probe_due(2000, true), Some(1));
    }
    #[test]
    fn policy_denial_blocks_auto_retry_until_new_generation() {
        let mut r = Recovery::default();
        r.reset(Some(9));
        assert!(r.offer(9, vec![1]));
        r.denied(9);
        assert!(!r.offer(9, vec![2]));
        assert_eq!(r.probe_due(999_999, true), None);
        assert_eq!(r.reachable(9, true), None);
        r.reset(Some(10));
        assert!(r.offer(10, vec![3]));
    }
    #[test]
    fn lost_rfcomm_recovery_bounded_backoff_and_disarm() {
        let mut l = LostLinkRecovery::default();
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        assert!(!l.arm_after_media_end(100));
        l.remember(peer.clone());
        assert!(l.arm_after_media_end(1000));
        assert!(l.probe_due(5999).is_none());
        let (g1, p1) = l.probe_due(6000).unwrap();
        assert_eq!(p1.key, peer.key);
        assert!(l.is_synthetic(g1));
        assert!(l.probe_due(100_000).is_none()); // Still probing.
        l.probe_failed(g1, false);
        assert!(l.probe_due(15999).is_none());
        let (g2, _) = l.probe_due(16000).unwrap();
        assert_ne!(g1, g2);
        // Reachable probe waits for SI START before connect, and re-arms on transient failure.
        assert!(l.probe_reachable(g2).is_some());
        assert!(l.probe_due(999_999).is_none());
        l.probe_failed(g2, false);
        assert!(l.probe_due(35999).is_none());
        let (g3, _) = l.probe_due(36000).unwrap();
        assert!(l.probe_reachable(g3).is_some());
        assert!(l.start_succeeded(g3).is_some());
        // Bounded: 3 attempts exhausted, never retries again.
        assert!(l.probe_due(999_999).is_none());
    }
    #[test]
    fn lost_rfcomm_policy_denial_disarms_recovery() {
        let mut l = LostLinkRecovery::default();
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        l.remember(peer);
        assert!(l.arm_after_media_end(0));
        let (g1, _) = l.probe_due(5000).unwrap();
        l.probe_failed(g1, true);
        assert!(l.peer().is_none());
        assert!(!l.arm_after_media_end(10000));
        assert!(l.probe_due(999_999).is_none());
    }
    #[test]
    fn cold_start_reads_last_used_policy_and_skips_when_disabled_or_denied() {
        let path = std::env::temp_dir().join(format!("mhi2q-cold-pol-{}.conf", std::process::id()));
        std::fs::write(
            &path,
            "version=1\nwireless=1\nusb=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\n",
        )
        .unwrap();
        let peer = read_cold_start_peer(&path).unwrap();
        assert_eq!(peer.key, "bt:01:02:03:04:05:06");

        std::fs::write(
            &path,
            "version=1\nwireless=1\nusb=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\ndenied=bt:01:02:03:04:05:06\n",
        )
        .unwrap();
        assert!(read_cold_start_peer(&path).is_none());

        std::fs::write(
            &path,
            "version=1\nwireless=1\nusb=1\nauto=0\nlast_used=bt:01:02:03:04:05:06\n",
        )
        .unwrap();
        assert!(read_cold_start_peer(&path).is_none());

        std::fs::write(
            &path,
            "version=1\nwireless=0\nusb=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\n",
        )
        .unwrap();
        assert!(read_cold_start_peer(&path).is_none());
        let _ = std::fs::remove_file(&path);
    }
}
