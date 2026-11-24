//! RFCOMM is a bootstrap lifetime, not a media-session lifetime. This ledger
//! never infers native teardown from TCP/DNS failure or SI INITIALIZED alone.
use crate::receiver_control::{PeerIdentity, ReceiverPhase};
use std::path::Path;

const LOST_LINK_MAX_ATTEMPTS: u8 = 3;
const LOST_LINK_BACKOFF_MS: [u64; 3] = [5_000, 10_000, 20_000];
const COLD_START_BACKOFF_MS: [u64; 3] = [2_000, 6_000, 14_000];
#[cfg(any(test, target_os = "nto"))]
const RFCOMM_PROBE_RETRY_MS: u64 = 5_000;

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

    /// SI reported that a wired CarPlay session ended and its DIO child is
    /// gone. A phone that only brings its ordinary Bluetooth profiles back
    /// never opens the iAP2 RFCOMM channel, so look for the eligible peer on
    /// the AP ourselves. An SI admission already in flight is left alone.
    pub fn arm_wired_release(&mut self, peer: PeerIdentity, now: u64) -> bool {
        if self.starting {
            return false;
        }
        self.arm_cold_start(peer, now);
        true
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

    pub fn peer(&self) -> Option<&PeerIdentity> {
        self.peer.as_ref()
    }

    /// Probes launched since the last arm, and the bound.
    #[cfg(any(test, target_os = "nto"))]
    pub fn attempts(&self) -> (u8, u8) {
        (self.attempts, LOST_LINK_MAX_ATTEMPTS)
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

/// The fields of SI's persisted policy store (`wireless_policy.conf`) that
/// decide whether the daemon may look for a phone on its own.
struct Policy {
    wireless: bool,
    auto_connect: bool,
    last_used: Option<String>,
    denied: Vec<String>,
}

fn read_policy(path: &Path) -> Option<Policy> {
    let text = std::fs::read_to_string(path).ok()?;
    let mut policy = Policy {
        wireless: true,
        auto_connect: true,
        last_used: None,
        denied: Vec::new(),
    };
    for raw in text.lines() {
        let line = raw.trim();
        if let Some(v) = line.strip_prefix("wireless=") {
            policy.wireless = v != "0";
        } else if let Some(v) = line.strip_prefix("auto=") {
            policy.auto_connect = v != "0";
        } else if let Some(v) = line.strip_prefix("last_used=") {
            if v.starts_with("bt:") && v.len() == 20 {
                policy.last_used = Some(v.to_string());
            }
        } else if let Some(v) = line.strip_prefix("denied=") {
            policy.denied.push(v.to_string());
        }
    }
    Some(policy)
}

fn eligible(policy: &Policy, key: &str) -> bool {
    if !policy.wireless || !policy.auto_connect || policy.denied.iter().any(|d| d == key) {
        return false;
    }
    let Some(bytes) = key
        .strip_prefix("bt:")
        .and_then(|hex| crate::wifi_ie::parse_mac(hex).ok())
    else {
        return false;
    };
    bytes != [0; 6] && bytes != [0xFF; 6]
}

/// Read the persisted SI Stage 1 policy store (`wireless_policy.conf`) to find
/// an eligible `last_used` peer for cold-start discovery. Returns `None` if
/// wireless or auto-connect is disabled, or if `last_used` is permanently denied.
pub fn read_cold_start_peer(path: &Path) -> Option<PeerIdentity> {
    let policy = read_policy(path)?;
    let key = policy.last_used.clone()?;
    eligible(&policy, &key).then(|| PeerIdentity {
        key,
        name: "iPhone".to_string(),
    })
}

/// Peer to look for after a wired release. SI's `last_used` wins; the peer
/// this daemon last authenticated is the fallback when SI has recorded none.
/// A missing store means SI's defaults (wireless and auto-connect allowed).
/// Disabled wireless/auto-connect or a permanent refusal yields `None`.
pub fn wired_release_peer(path: &Path, remembered: Option<&PeerIdentity>) -> Option<PeerIdentity> {
    let policy = read_policy(path).unwrap_or(Policy {
        wireless: true,
        auto_connect: true,
        last_used: None,
        denied: Vec::new(),
    });
    let peer = match &policy.last_used {
        Some(key) => PeerIdentity {
            key: key.clone(),
            name: remembered
                .filter(|p| &p.key == key)
                .map_or_else(|| "iPhone".to_string(), |p| p.name.clone()),
        },
        None => remembered?.clone(),
    };
    eligible(&policy, &peer.key).then_some(peer)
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
    /// The same-peer probe for a live RFCOMM link ended without reaching the
    /// phone. Clear the in-flight marker and look again after a pause; the
    /// link itself bounds this loop, since any reset replaces the ledger.
    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_failed(&mut self, generation: u32, now: u64) {
        if self.generation != Some(generation) || self.stage != Stage::AwaitPeer || !self.probing {
            return;
        }
        self.probing = false;
        self.due = now.saturating_add(RFCOMM_PROBE_RETRY_MS);
    }
    /// SI released the wired session while this authenticated RFCOMM link was
    /// waiting (its START was refused as busy). The phone holds no AP
    /// credentials yet, so no DNS-SD probe can succeed: hand back the gated
    /// start reply and admit it again now.
    pub fn wired_released(&mut self, generation: u32, available: bool) -> Option<Vec<u8>> {
        if self.generation != Some(generation) || self.stage != Stage::AwaitPeer || !available {
            return None;
        }
        let reply = self.template.clone()?;
        self.stage = Stage::Starting;
        self.probing = false;
        Some(reply)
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
    #[test]
    fn rfcomm_probe_failure_clears_in_flight_marker_and_retries_after_pause() {
        let mut r = Recovery::default();
        r.reset(Some(4));
        assert!(r.offer(4, vec![9]));
        r.started(4, false, 0); // SI busy: wait for the peer.
        assert_eq!(r.probe_due(2_000, true), Some(4));
        assert_eq!(r.probe_due(900_000, true), None); // In flight.
        r.probe_failed(3, 20_000); // Stale generation: ignored.
        assert_eq!(r.probe_due(900_000, true), None);
        r.probe_failed(4, 20_000);
        assert_eq!(r.probe_due(24_999, true), None);
        assert_eq!(r.probe_due(25_000, true), Some(4));
        assert_eq!(r.reachable(4, true), Some(vec![9]));
        r.probe_failed(4, 30_000); // No probe in flight any more.
        assert_eq!(r.probe_due(999_999, true), None);
    }
    #[test]
    fn wired_release_readmits_waiting_rfcomm_start_exactly_once() {
        let mut r = Recovery::default();
        r.reset(Some(4));
        assert_eq!(r.wired_released(4, true), None); // Nothing gated yet.
        assert!(r.offer(4, vec![9]));
        assert_eq!(r.wired_released(4, true), None); // START already in flight.
        r.started(4, false, 0);
        assert_eq!(r.wired_released(5, true), None);
        assert_eq!(r.wired_released(4, false), None);
        assert_eq!(r.probe_due(2_000, true), Some(4));
        assert_eq!(r.wired_released(4, true), Some(vec![9]));
        assert_eq!(r.wired_released(4, true), None);
        assert_eq!(r.probe_due(999_999, true), None);
        r.started(4, true, 3_000);
        r.observe(4, ReceiverPhase::Streaming, 3_100);
        assert_eq!(r.wired_released(4, true), None); // Never restarts live media.
        r.reset(Some(6));
        assert!(r.offer(6, vec![1]));
        r.denied(6);
        assert_eq!(r.wired_released(6, true), None); // Policy denial stays blocked.
    }
    #[test]
    fn wired_release_arms_bounded_probes_and_rearms_after_exhaustion() {
        let mut l = LostLinkRecovery::default();
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        assert!(l.arm_wired_release(peer.clone(), 100_000));
        assert!(l.probe_due(101_999).is_none());
        let (g1, p1) = l.probe_due(102_000).unwrap();
        assert_eq!(p1.key, peer.key);
        l.probe_failed(g1, false);
        let (g2, _) = l.probe_due(108_000).unwrap();
        l.probe_failed(g2, false);
        let (g3, _) = l.probe_due(122_000).unwrap();
        assert_eq!(l.attempts(), (3, 3));
        l.probe_failed(g3, false);
        assert!(l.probe_due(u64::MAX).is_none()); // Exhausted, never spins.
        // A later release is a new event and gets a fresh budget.
        assert!(l.arm_wired_release(peer.clone(), 500_000));
        let (g4, _) = l.probe_due(502_000).unwrap();
        assert!(l.probe_reachable(g4).is_some());
        assert!(!l.arm_wired_release(peer, 503_000)); // SI admission in flight.
        assert!(l.start_succeeded(g4).is_some());
    }
    #[test]
    fn wired_release_peer_follows_si_policy_and_falls_back_to_remembered_peer() {
        let path = std::env::temp_dir().join(format!("mhi2q-wired-pol-{}.conf", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let mut remembered = PeerIdentity::from_sdk_address([0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F]);
        remembered.name = "Lab iPhone".into();
        // No store: SI defaults allow auto-connect, only a remembered peer exists.
        assert!(wired_release_peer(&path, None).is_none());
        assert_eq!(wired_release_peer(&path, Some(&remembered)).unwrap().key, remembered.key);
        std::fs::write(&path, "version=1\nwireless=1\nusb=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\n").unwrap();
        let chosen = wired_release_peer(&path, Some(&remembered)).unwrap();
        assert_eq!((chosen.key.as_str(), chosen.name.as_str()), ("bt:01:02:03:04:05:06", "iPhone"));
        std::fs::write(&path, "version=1\nwireless=1\nauto=1\nlast_used=bt:0A:0B:0C:0D:0E:0F\n").unwrap();
        assert_eq!(wired_release_peer(&path, Some(&remembered)).unwrap().name, "Lab iPhone");
        std::fs::write(&path, "version=1\nwireless=1\nauto=1\n").unwrap();
        assert_eq!(wired_release_peer(&path, Some(&remembered)).unwrap().key, remembered.key);
        for blocked in [
            "wireless=1\nauto=0\nlast_used=bt:01:02:03:04:05:06\n",
            "wireless=0\nauto=1\nlast_used=bt:01:02:03:04:05:06\n",
            "wireless=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\ndenied=bt:01:02:03:04:05:06\n",
            "wireless=1\nauto=1\ndenied=bt:0A:0B:0C:0D:0E:0F\n",
            "wireless=1\nauto=1\nlast_used=bt:00:00:00:00:00:00\n",
        ] {
            std::fs::write(&path, blocked).unwrap();
            assert!(wired_release_peer(&path, Some(&remembered)).is_none(), "{blocked}");
        }
        let _ = std::fs::remove_file(&path);
    }
}
