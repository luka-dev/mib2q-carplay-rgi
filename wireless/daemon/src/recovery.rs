//! RFCOMM is a bootstrap lifetime, not a media-session lifetime. This ledger
//! never infers native teardown from TCP/DNS failure or SI INITIALIZED alone.
use crate::receiver_control::{PeerIdentity, ReceiverPhase};
use std::collections::BTreeSet;
use std::path::{Path, PathBuf};

const LOST_LINK_MAX_ATTEMPTS: u8 = 3;
const LOST_LINK_BACKOFF_MS: [u64; 3] = [5_000, 10_000, 20_000];
const COLD_START_BACKOFF_MS: [u64; 3] = [2_000, 6_000, 14_000];
const UAP_ACTIVITY_COOLDOWN_MS: u64 = 15_000;
pub const SYNTHETIC_START_TIMEOUT_MS: u64 = 30_000;
/* Must exceed first-time Wi-Fi join + SRP-6a 3072-bit pair-setup/verify (~15-18 s
 * under QEMU TCG or cold iOS join) while staying under SI's 55 s idle-teardown. */
pub const AWAITING_MEDIA_TIMEOUT_MS: u64 = 25_000;
/// Bounded window after a 0x4E0D Wi-Fi toggle during an active session: if the
/// receiver reports Ended/Restarted within this window, immediately resume the
/// restored offer; if the session survives longer, expire the stale intent.
pub const RESUME_AFTER_END_WINDOW_MS: u64 = 30_000;
pub const MAX_CONNECT_ATTEMPTS: u8 = 3;
const MAX_SI_BUSY_RETRIES: u8 = 5;
#[cfg(any(test, target_os = "nto"))]
const RFCOMM_PROBE_RETRY_MS: u64 = 5_000;

/// Convert an SI/btstack SDK-order peer key (`bt:06:05:04:03:02:01`) into a
/// canonical uppercase Bluetooth MAC (`01:02:03:04:05:06`) matching DSIBluetooth
/// and DNS-SD TXT `id=`.
pub fn canonical_mac_from_peer_key(key: &str) -> Option<String> {
    let mut bytes = key
        .strip_prefix("bt:")
        .and_then(|hex| crate::wifi_ie::parse_mac(hex).ok())?;
    if bytes == [0; 6] || bytes == [0xFF; 6] {
        return None;
    }
    bytes.reverse();
    Some(format!(
        "{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]
    ))
}

/// Manages runtime coordination files read by Java `CarPlayBtProfileGuard`:
/// - `/tmp/carplay_rfcomm_active`: canonical MAC of the currently connected
///   iAP2 RFCOMM peer (allows immediate HFP disconnect once ACL+RFCOMM is up).
/// - `/tmp/carplay_bt_fallback`: canonical MACs explicitly released back to
///   ordinary Bluetooth HFP/A2DP (ONLY on iOS 0x4300 refusal or 3x15s Wi-Fi
///   connect failure while BT RFCOMM is alive — NEVER on dead battery/absent phone).
#[derive(Debug, Clone)]
pub struct BtRuntimeState {
    fallback_path: PathBuf,
    rfcomm_path: PathBuf,
    ready_path: PathBuf,
    fallback_macs: BTreeSet<String>,
    rfcomm_mac: Option<String>,
}

impl BtRuntimeState {
    pub fn from_env() -> Self {
        let fallback_path = PathBuf::from(
            std::env::var("CP_BT_FALLBACK_PATH")
                .unwrap_or_else(|_| "/tmp/carplay_bt_fallback".into()),
        );
        let rfcomm_path = PathBuf::from(
            std::env::var("CP_RFCOMM_ACTIVE_PATH")
                .unwrap_or_else(|_| "/tmp/carplay_rfcomm_active".into()),
        );
        let ready_path = PathBuf::from(
            std::env::var("CP_WIRELESS_READY_PATH")
                .unwrap_or_else(|_| "/tmp/carplay_wireless_ready".into()),
        );
        Self::new_with_ready(fallback_path, rfcomm_path, ready_path)
    }

    pub fn new(fallback_path: PathBuf, rfcomm_path: PathBuf) -> Self {
        let ready_path = rfcomm_path.with_file_name("carplay_wireless_ready");
        Self::new_with_ready(fallback_path, rfcomm_path, ready_path)
    }

    pub fn new_with_ready(fallback_path: PathBuf, rfcomm_path: PathBuf, ready_path: PathBuf) -> Self {
        let state = Self {
            fallback_path,
            rfcomm_path,
            ready_path,
            fallback_macs: BTreeSet::new(),
            rfcomm_mac: None,
        };
        // Clean stale runtime markers from any previous daemon/ignition cycle and mark daemon ready.
        state.write_fallback();
        state.write_rfcomm();
        Self::write_atomic(&state.ready_path, "1\n");
        state
    }

    pub fn set_rfcomm_active(&mut self, peer_key: Option<&str>) {
        let next = peer_key.and_then(canonical_mac_from_peer_key);
        if self.rfcomm_mac == next {
            return;
        }
        self.rfcomm_mac = next;
        self.write_rfcomm();
    }

    pub fn add_fallback(&mut self, peer_key: &str) -> bool {
        let Some(mac) = canonical_mac_from_peer_key(peer_key) else {
            return false;
        };
        if !self.fallback_macs.insert(mac) {
            return false;
        }
        self.write_fallback();
        true
    }

    pub fn clear_fallback(&mut self, peer_key: &str) -> bool {
        let Some(mac) = canonical_mac_from_peer_key(peer_key) else {
            return false;
        };
        if !self.fallback_macs.remove(&mac) {
            return false;
        }
        self.write_fallback();
        true
    }

    pub fn clear_all_fallback(&mut self) -> bool {
        if self.fallback_macs.is_empty() {
            return false;
        }
        self.fallback_macs.clear();
        self.write_fallback();
        true
    }

    fn write_atomic(path: &Path, content: &str) {
        if content.is_empty() {
            let _ = std::fs::remove_file(path);
            return;
        }
        let tmp = PathBuf::from(format!("{}.tmp.{}", path.display(), std::process::id()));
        if std::fs::write(&tmp, content).is_ok() {
            if std::fs::rename(&tmp, path).is_err() {
                let _ = std::fs::remove_file(&tmp);
                /* QNX RAM /tmp can refuse cross-entry rename; fall back to direct write. */
                let _ = std::fs::write(path, content);
            }
        } else {
            let _ = std::fs::write(path, content);
        }
    }

    fn write_fallback(&self) {
        let mut out = String::new();
        for mac in &self.fallback_macs {
            out.push_str(mac);
            out.push('\n');
        }
        Self::write_atomic(&self.fallback_path, &out);
    }

    fn write_rfcomm(&self) {
        match &self.rfcomm_mac {
            Some(mac) => Self::write_atomic(&self.rfcomm_path, &format!("{mac}\n")),
            None => Self::write_atomic(&self.rfcomm_path, ""),
        }
    }
}

impl Drop for BtRuntimeState {
    fn drop(&mut self) {
        /* Always clear ephemeral RFCOMM/ready markers on ANY exit path (including `?` errors). */
        let _ = std::fs::remove_file(&self.rfcomm_path);
        let _ = std::fs::remove_file(&self.ready_path);
    }
}

/// Bounded recovery for previously authenticated peers when RFCOMM is absent
/// (either after RFCOMM drop + IP media end, at cold boot for `known=` peers,
/// after wired CarPlay release, or when a known phone re-joins `uap0`).
/// Never loops indefinitely when no phone is present; transitions silently into
/// zero-TX `watching` mode and always yields to live RFCOMM, wired CarPlay, or
/// SI policy denial.
#[derive(Debug, Clone)]
pub struct LostLinkRecovery {
    peers: Vec<PeerIdentity>,
    armed: bool,
    cold_start: bool,
    manual_priority: bool,
    probing: bool,
    starting: bool,
    active_gen: Option<u32>,
    active_peer: Option<PeerIdentity>,
    session_streamed: bool,
    watching: bool,
    attempts: u8,
    due: u64,
    starting_since: u64,
    awaiting_media_since: Option<u64>,
    uap_cooldown_until: u64,
    synthetic_generation: u32,
}

#[cfg(any(test, target_os = "nto"))]
static NEXT_SYNTHETIC_GEN: std::sync::atomic::AtomicU32 =
    std::sync::atomic::AtomicU32::new(0x8000_0001);

impl Default for LostLinkRecovery {
    fn default() -> Self {
        Self {
            peers: Vec::new(),
            armed: false,
            cold_start: false,
            manual_priority: false,
            probing: false,
            starting: false,
            active_gen: None,
            active_peer: None,
            session_streamed: false,
            watching: false,
            attempts: 0,
            due: 0,
            starting_since: 0,
            awaiting_media_since: None,
            uap_cooldown_until: 0,
            synthetic_generation: 0x8000_0000,
        }
    }
}

impl LostLinkRecovery {
    pub fn remember(&mut self, peer: PeerIdentity) {
        self.peers.retain(|p| p.key != peer.key);
        self.peers.insert(0, peer);
        self.armed = false;
        self.cold_start = false;
        self.manual_priority = false;
        self.probing = false;
        self.starting = false;
        self.active_gen = None;
        self.active_peer = None;
        self.awaiting_media_since = None;
        self.session_streamed = false;
        self.watching = true;
        self.attempts = 0;
    }

    pub fn update_peer_name(&mut self, key: &str, name: &str) {
        for peer in &mut self.peers {
            if peer.key == key {
                peer.name = name.to_string();
            }
        }
        if let Some(active) = self.active_peer.as_mut() {
            if active.key == key {
                active.name = name.to_string();
            }
        }
    }

    pub fn clear(&mut self) {
        self.peers.clear();
        self.armed = false;
        self.cold_start = false;
        self.manual_priority = false;
        self.probing = false;
        self.starting = false;
        self.active_gen = None;
        self.active_peer = None;
        self.awaiting_media_since = None;
        self.session_streamed = false;
        self.watching = false;
        self.attempts = 0;
    }

    pub fn cancel_probe(&mut self) {
        self.armed = false;
        self.manual_priority = false;
        self.probing = false;
    }

    pub fn arm_cold_start(&mut self, peer: PeerIdentity, now: u64) {
        self.arm_cold_start_peers(vec![peer], now);
    }

    pub fn arm_cold_start_peers(&mut self, peers: Vec<PeerIdentity>, now: u64) {
        if peers.is_empty() {
            return;
        }
        self.peers = peers;
        self.armed = true;
        self.cold_start = true;
        self.manual_priority = false;
        self.probing = false;
        self.starting = false;
        self.session_streamed = false;
        self.watching = true;
        self.attempts = 0;
        self.due = now.saturating_add(COLD_START_BACKOFF_MS[0]);
    }

    /// SI reported that a wired CarPlay session ended and its DIO child is
    /// gone. A phone that only brings its ordinary Bluetooth profiles back
    /// never opens the iAP2 RFCOMM channel, so look for eligible peers on
    /// the AP ourselves. An SI admission already in flight is left alone.
    pub fn arm_wired_release(&mut self, peer: PeerIdentity, now: u64) -> bool {
        self.arm_wired_release_peers(vec![peer], now)
    }

    pub fn arm_wired_release_peers(&mut self, peers: Vec<PeerIdentity>, now: u64) -> bool {
        if self.owns_receiver() || peers.is_empty() {
            return false;
        }
        self.arm_cold_start_peers(peers, now);
        true
    }

    /// Explicit HMI tap in Audi Smartphone Interface: immediately arm a fresh
    /// bounded discovery (0 ms delay, bypassing `uap0` cooldown and `watching`
    /// exhaustion) unless a synthetic SI admission is already starting or active.
    pub fn arm_manual_connect_peers(&mut self, peers: Vec<PeerIdentity>, now: u64) -> bool {
        if self.owns_receiver() || peers.is_empty() {
            return false;
        }
        self.peers = peers;
        self.armed = true;
        self.cold_start = true;
        self.manual_priority = true;
        self.probing = false;
        self.starting = false;
        self.session_streamed = false;
        self.watching = true;
        self.attempts = 0;
        self.due = now;
        true
    }

    /// True while an explicit HMI manual-tap probe sequence is armed or active so
    /// idle RFCOMM recovery for a different peer cannot starve the tapped phone.
    pub fn has_manual_priority(&self) -> bool {
        self.manual_priority && (self.armed || self.probing || self.starting)
    }

    /// True when an armed/active manual-tap probe targets a *different* peer than
    /// the given RFCOMM peer, so another phone's RFCOMM cannot steal the switch
    /// while the tapped phone's OWN RFCOMM `0x4300` is still admitted immediately.
    pub fn blocks_rfcomm_peer(&self, rfcomm_peer_key: Option<&str>) -> bool {
        self.has_manual_priority()
            && !matches!(
                (rfcomm_peer_key, self.peers.first()),
                (Some(rfcomm_key), Some(target)) if rfcomm_key == target.key
            )
    }

    pub fn mark_connecting(&mut self, generation: u32) {
        if self.active_gen == Some(generation) {
            self.awaiting_media_since = None;
        }
    }

    pub fn mark_streaming(&mut self, generation: u32) {
        if self.active_gen == Some(generation) {
            self.awaiting_media_since = None;
            self.session_streamed = true;
        }
    }

    pub fn arm_after_media_end(&mut self, now: u64) -> bool {
        if self.peers.is_empty() {
            return false;
        }
        self.armed = true;
        self.cold_start = false;
        self.manual_priority = false;
        self.probing = false;
        self.starting = false;
        self.session_streamed = false;
        self.watching = true;
        self.attempts = 0;
        self.due = now.saturating_add(LOST_LINK_BACKOFF_MS[0]);
        true
    }

    /// Re-arm bounded discovery when a synthetic CarPlay session ends. If the
    /// session actually reached `Streaming`, reset the attempt budget for fresh
    /// recovery; if it timed out in `Waiting` without ever streaming (e.g. phone
    /// locked / CarPlay disabled), preserve `attempts` so we stop after 3 tries
    /// instead of hijacking the MMI screen every 60s forever.
    pub fn arm_after_synthetic_end(&mut self, now: u64) -> bool {
        if self.session_streamed {
            return self.arm_after_media_end(now);
        }
        self.manual_priority = false;
        self.probing = false;
        self.starting = false;
        self.watching = !self.peers.is_empty();
        if self.peers.is_empty() || self.attempts >= LOST_LINK_MAX_ATTEMPTS {
            self.armed = false;
            return false;
        }
        let schedule = if self.cold_start {
            &COLD_START_BACKOFF_MS
        } else {
            &LOST_LINK_BACKOFF_MS
        };
        let delay = schedule
            .get(self.attempts as usize)
            .copied()
            .unwrap_or(*schedule.last().unwrap());
        self.armed = true;
        self.due = now.saturating_add(delay);
        true
    }

    /// Passive `uap0` client activity (DHCP lease update or RX burst) arrived
    /// while idle in `watching` mode (e.g., driver entered car late, or a dead
    /// phone booted on charger). Arm a fresh bounded discovery with a 15s cooldown.
    pub fn on_uap_activity(&mut self, peers: Vec<PeerIdentity>, now: u64) -> bool {
        if self.armed
            || self.probing
            || self.starting
            || peers.is_empty()
            || now < self.uap_cooldown_until
        {
            return false;
        }
        self.peers = peers;
        self.armed = true;
        self.cold_start = true;
        self.manual_priority = false;
        self.probing = false;
        self.starting = false;
        self.session_streamed = false;
        self.watching = true;
        self.attempts = 0;
        self.due = now;
        self.uap_cooldown_until = now.saturating_add(UAP_ACTIVITY_COOLDOWN_MS);
        true
    }

    pub fn is_watching(&self) -> bool {
        self.watching
    }

    /// True when a synthetic DNS-SD probe or SI START is currently in flight.
    pub fn is_busy(&self) -> bool {
        self.probing || self.starting
    }

    /// True while a synthetic admission is starting or owns the active receiver session.
    pub fn owns_receiver(&self) -> bool {
        self.starting || self.active_gen.is_some()
    }

    /// True only for the exact synthetic generation currently starting or owning the receiver.
    pub fn owns_generation(&self, generation: u32) -> bool {
        (self.starting && generation == self.synthetic_generation)
            || self.active_gen == Some(generation)
    }

    pub fn active_generation(&self) -> Option<u32> {
        self.active_gen
    }

    pub fn active_peer(&self) -> Option<&PeerIdentity> {
        self.active_peer.as_ref()
    }

    pub fn clear_active(&mut self) {
        self.active_gen = None;
        self.active_peer = None;
        self.awaiting_media_since = None;
    }

    /// Forget a peer deleted from MMI Connection Manager: purge it from
    /// active/cold-start recovery state and clear probing if no other peers remain.
    pub fn forget_peer(&mut self, key: &str) {
        if !valid_bt_peer_key(key) {
            return;
        }
        self.peers.retain(|p| !p.key.eq_ignore_ascii_case(key));
        if self
            .active_peer
            .as_ref()
            .is_some_and(|p| p.key.eq_ignore_ascii_case(key))
        {
            self.active_peer = None;
        }
        if self.peers.is_empty() {
            self.clear();
        }
    }

    pub fn peer(&self) -> Option<&PeerIdentity> {
        self.peers.first()
    }

    pub fn peers(&self) -> &[PeerIdentity] {
        &self.peers
    }

    /// Probes launched since the last arm, and the bound.
    #[cfg(any(test, target_os = "nto"))]
    pub fn attempts(&self) -> (u8, u8) {
        (self.attempts, LOST_LINK_MAX_ATTEMPTS)
    }

    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_due_peers(&mut self, now: u64) -> Option<(u32, Vec<PeerIdentity>)> {
        if !self.armed
            || self.probing
            || self.starting
            || self.attempts >= LOST_LINK_MAX_ATTEMPTS
            || now < self.due
            || self.peers.is_empty()
        {
            return None;
        }
        let peers = self.peers.clone();
        // Process-monotonic synthetic generation so recreating LostLinkRecovery
        // across a graft reconnect can never collide with an in-flight START.
        let mut next = NEXT_SYNTHETIC_GEN.fetch_add(1, std::sync::atomic::Ordering::AcqRel);
        if next < 0x8000_0001 {
            let _ = NEXT_SYNTHETIC_GEN.compare_exchange(
                next.wrapping_add(1),
                0x8000_0002,
                std::sync::atomic::Ordering::AcqRel,
                std::sync::atomic::Ordering::Relaxed,
            );
            next = 0x8000_0001;
        }
        self.synthetic_generation = next;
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
        Some((self.synthetic_generation, peers))
    }

    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_due(&mut self, now: u64) -> Option<(u32, PeerIdentity)> {
        self.probe_due_peers(now)
            .map(|(gen_id, mut peers)| (gen_id, peers.remove(0)))
    }

    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_reachable_peer(
        &mut self,
        generation: u32,
        matched_key: Option<&str>,
        now: u64,
    ) -> Option<PeerIdentity> {
        if !self.probing || generation != self.synthetic_generation {
            return None;
        }
        let chosen = if let Some(key) = matched_key {
            if let Some(pos) = self.peers.iter().position(|p| p.key == key) {
                let p = self.peers.remove(pos);
                self.peers.insert(0, p.clone());
                p
            } else {
                PeerIdentity {
                    key: key.to_string(),
                    name: "iPhone".into(),
                }
            }
        } else {
            self.peers.first()?.clone()
        };
        self.probing = false;
        self.starting = true;
        self.active_peer = Some(chosen.clone());
        self.starting_since = now;
        self.armed = false;
        Some(chosen)
    }

    #[cfg(any(test, target_os = "nto"))]
    pub fn probe_reachable(&mut self, generation: u32) -> Option<PeerIdentity> {
        self.probe_reachable_peer(generation, None, 0)
    }

    pub fn starting_timed_out(&mut self, now: u64) -> Option<u32> {
        if !self.starting
            || now.saturating_sub(self.starting_since) < SYNTHETIC_START_TIMEOUT_MS
        {
            return None;
        }
        let gen_id = self.synthetic_generation;
        self.starting = false;
        self.active_gen = None;
        self.active_peer = None;
        if !self.peers.is_empty() && self.attempts < LOST_LINK_MAX_ATTEMPTS {
            self.armed = true;
        } else {
            self.manual_priority = false;
        }
        Some(gen_id)
    }

    pub fn start_succeeded(&mut self, generation: u32) -> Option<PeerIdentity> {
        self.start_succeeded_at(generation, 0)
    }

    pub fn start_succeeded_at(&mut self, generation: u32, now: u64) -> Option<PeerIdentity> {
        if !self.starting || generation != self.synthetic_generation {
            return None;
        }
        self.starting = false;
        self.armed = false;
        self.manual_priority = false;
        self.session_streamed = false;
        self.active_gen = Some(generation);
        self.awaiting_media_since = Some(now);
        if self.active_peer.is_none() {
            self.active_peer = self.peers.first().cloned();
        }
        self.active_peer.clone()
    }

    /// Guard a synthetic SI session whose `/ctrl-int/1/connect` was accepted
    /// (or ignored by the phone) but never progressed to `Connecting` or
    /// `Streaming`, instead of waiting for SI's ~60 s idle teardown.
    pub fn awaiting_media_timed_out(&mut self, now: u64) -> Option<u32> {
        let gen_id = self.active_gen?;
        let since = self.awaiting_media_since?;
        if self.session_streamed || now.saturating_sub(since) < AWAITING_MEDIA_TIMEOUT_MS {
            return None;
        }
        self.awaiting_media_since = None;
        self.active_gen = None;
        self.active_peer = None;
        if !self.peers.is_empty() && self.attempts < LOST_LINK_MAX_ATTEMPTS {
            let schedule = if self.cold_start {
                &COLD_START_BACKOFF_MS
            } else {
                &LOST_LINK_BACKOFF_MS
            };
            let next_idx = (self.attempts as usize).min(schedule.len() - 1);
            self.due = now.saturating_add(schedule[next_idx]);
            self.armed = true;
        } else {
            self.manual_priority = false;
        }
        Some(gen_id)
    }

    pub fn probe_failed(&mut self, generation: u32, denied: bool) {
        self.probe_failed_at(generation, denied, 0);
    }

    pub fn probe_failed_at(&mut self, generation: u32, denied: bool, now: u64) {
        if (!self.probing && !self.starting) || generation != self.synthetic_generation {
            return;
        }
        let was_starting = self.starting;
        self.probing = false;
        self.starting = false;
        if was_starting && (self.active_gen.is_none() || self.active_gen == Some(generation)) {
            self.active_gen = None;
            self.active_peer = None;
        }
        if denied {
            self.clear();
        } else if !self.peers.is_empty() && self.attempts < LOST_LINK_MAX_ATTEMPTS {
            if now > 0 {
                let schedule = if self.cold_start {
                    &COLD_START_BACKOFF_MS
                } else {
                    &LOST_LINK_BACKOFF_MS
                };
                let next_idx = (self.attempts as usize).min(schedule.len() - 1);
                let after_finish = now.saturating_add(schedule[next_idx]);
                if after_finish > self.due {
                    self.due = after_finish;
                }
            }
            self.armed = true;
        } else {
            self.manual_priority = false;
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
    bt_guard: bool,
    last_used: Option<String>,
    known: Vec<String>,
    denied: Vec<String>,
}

impl Default for Policy {
    fn default() -> Self {
        Self {
            wireless: true,
            auto_connect: true,
            bt_guard: true,
            last_used: None,
            known: Vec::new(),
            denied: Vec::new(),
        }
    }
}

fn read_policy(path: &Path) -> Option<Policy> {
    let text = std::fs::read_to_string(path).ok()?;
    let mut policy = Policy::default();
    for raw in text.lines() {
        let line = raw.trim();
        if let Some(v) = line.strip_prefix("wireless=") {
            policy.wireless = v != "0";
        } else if let Some(v) = line.strip_prefix("auto=") {
            policy.auto_connect = v != "0";
        } else if let Some(v) = line.strip_prefix("bt_guard=") {
            policy.bt_guard = v != "0";
        } else if let Some(v) = line.strip_prefix("last_used=") {
            if v.starts_with("bt:") && v.len() == 20 {
                policy.last_used = Some(v.to_string());
            }
        } else if let Some(v) = line.strip_prefix("known=") {
            if v.starts_with("bt:")
                && v.len() == 20
                && !policy.known.iter().any(|k| k.eq_ignore_ascii_case(v))
            {
                policy.known.push(v.to_string());
            }
        } else if let Some(v) = line.strip_prefix("denied=") {
            policy.denied.push(v.to_string());
        }
    }
    Some(policy)
}

fn valid_bt_peer_key(key: &str) -> bool {
    let Some(bytes) = key
        .strip_prefix("bt:")
        .and_then(|hex| crate::wifi_ie::parse_mac(hex).ok())
    else {
        return false;
    };
    bytes != [0; 6] && bytes != [0xFF; 6]
}

fn peer_names_path(policy_path: &Path) -> PathBuf {
    policy_path.with_file_name("wireless_peer_names.conf")
}

/// Load persisted custom phone display names (`bt:XX:...\t<UTF-8 name>`) stored
/// alongside `wireless_policy.conf` so cold-start and Wi-Fi-only discovery keep
/// each iPhone's real name without altering `si_adapter.so`'s policy format.
pub fn load_peer_names(policy_path: &Path) -> Vec<(String, String)> {
    let path = peer_names_path(policy_path);
    let Ok(text) = std::fs::read_to_string(&path) else {
        return Vec::new();
    };
    let mut out: Vec<(String, String)> = Vec::new();
    for raw in text.lines() {
        let Some((key, name_raw)) = raw.split_once('\t') else {
            continue;
        };
        let key = key.trim();
        if !valid_bt_peer_key(key) {
            continue;
        }
        let Ok(name) = crate::device_name::normalize(name_raw) else {
            continue;
        };
        if let Some(slot) = out.iter_mut().find(|(k, _)| k == key) {
            slot.1 = name;
        } else if out.len() < 16 {
            out.push((key.to_string(), name));
        }
    }
    out
}

pub fn lookup_peer_name(policy_path: &Path, key: &str) -> Option<String> {
    if !valid_bt_peer_key(key) {
        return None;
    }
    load_peer_names(policy_path)
        .into_iter()
        .find(|(k, _)| k == key)
        .map(|(_, name)| name)
}

fn write_peer_names(policy_path: &Path, entries: &[(String, String)]) {
    let path = peer_names_path(policy_path);
    if entries.is_empty() {
        let _ = std::fs::remove_file(&path);
        return;
    }
    let mut body = String::new();
    for (k, v) in entries {
        body.push_str(k);
        body.push('\t');
        body.push_str(v);
        body.push('\n');
    }
    if let Some(parent) = path.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let tmp = path.with_extension("tmp");
    if std::fs::write(&tmp, &body).is_ok() && std::fs::rename(&tmp, &path).is_ok() {
        return;
    }
    let _ = std::fs::remove_file(&tmp);
    let _ = std::fs::write(&path, &body);
}

/// Persist a verified phone display name alongside `wireless_policy.conf`.
/// Skips flash writes when the stored name is already identical.
pub fn save_peer_name(policy_path: &Path, key: &str, name: &str) {
    if !valid_bt_peer_key(key) {
        return;
    }
    let Ok(clean) = crate::device_name::normalize(name) else {
        return;
    };
    let mut entries = load_peer_names(policy_path);
    if entries.iter().any(|(k, v)| k == key && v == &clean) {
        return;
    }
    entries.retain(|(k, _)| k != key);
    entries.insert(0, (key.to_string(), clean));
    entries.truncate(16);
    write_peer_names(policy_path, &entries);
}

/// Remove a forgotten peer's custom display name from `wireless_peer_names.conf`.
pub fn remove_peer_name(policy_path: &Path, key: &str) {
    if !valid_bt_peer_key(key) {
        return;
    }
    let mut entries = load_peer_names(policy_path);
    let before = entries.len();
    entries.retain(|(k, _)| !k.eq_ignore_ascii_case(key));
    if entries.len() != before {
        write_peer_names(policy_path, &entries);
    }
}

fn cached_name(names: &[(String, String)], key: &str) -> Option<String> {
    names.iter().find(|(k, _)| k == key).map(|(_, n)| n.clone())
}

fn resolve_peer_name(
    key: &str,
    remembered: Option<&PeerIdentity>,
    names: &[(String, String)],
) -> String {
    if let Some(rem) = remembered.filter(|p| p.key == key) {
        if rem.name != "iPhone" {
            return rem.name.clone();
        }
    }
    if let Some(saved) = cached_name(names, key) {
        return saved;
    }
    remembered
        .filter(|p| p.key == key)
        .map_or_else(|| "iPhone".to_string(), |p| p.name.clone())
}

fn eligible(policy: &Policy, key: &str) -> bool {
    if !policy.wireless || !policy.auto_connect || policy.denied.iter().any(|d| d.eq_ignore_ascii_case(key)) {
        return false;
    }
    valid_bt_peer_key(key)
}

/// True iff Wireless CarPlay is enabled in `wireless_policy.conf` (default: enabled
/// when the file does not exist yet on a fresh unit).
pub fn is_wireless_enabled(path: &Path) -> bool {
    read_policy(path).is_none_or(|policy| policy.wireless)
}

/// True iff Wireless CarPlay is enabled in `wireless_policy.conf` (default: enabled
/// when the file does not exist yet on a fresh unit) and `sdk_addr` is a valid non-denied
/// peer key. Used by `BtReconnect::trigger_new_peer_probe` so a brand-new phone paired
/// from MMI can receive a single bounded outbound CarPlay SDP/RFCOMM probe before it
/// appears in `known=`.
pub fn is_wireless_enabled_and_not_denied(path: &Path, sdk_addr: [u8; 6]) -> bool {
    let key = format!(
        "bt:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
        sdk_addr[0], sdk_addr[1], sdk_addr[2], sdk_addr[3], sdk_addr[4], sdk_addr[5]
    );
    if !valid_bt_peer_key(&key) {
        return false;
    }
    let policy = read_policy(path).unwrap_or_default();
    if !policy.wireless {
        return false;
    }
    !policy
        .denied
        .iter()
        .any(|d| d.eq_ignore_ascii_case(&key))
}

/// Read all eligible persisted peers (`last_used` first, followed by other
/// `known=` peers, excluding `denied=`) for multi-phone cold-start and `uap0`
/// presence discovery.
pub fn read_eligible_peers(path: &Path) -> Vec<PeerIdentity> {
    let Some(policy) = read_policy(path) else {
        return Vec::new();
    };
    let names = load_peer_names(path);
    let mut out = Vec::new();
    let mut push_if = |key: &str| {
        if eligible(&policy, key)
            && !out
                .iter()
                .any(|p: &PeerIdentity| p.key.eq_ignore_ascii_case(key))
        {
            out.push(PeerIdentity {
                key: key.to_string(),
                name: resolve_peer_name(key, None, &names),
            });
        }
    };
    if let Some(lu) = &policy.last_used {
        push_if(lu);
    }
    for key in &policy.known {
        push_if(key);
    }
    out
}

/// Read the persisted SI Stage 1 policy store (`wireless_policy.conf`) to find
/// an eligible `last_used` (or first `known`) peer for cold-start discovery.
pub fn read_cold_start_peer(path: &Path) -> Option<PeerIdentity> {
    read_eligible_peers(path).into_iter().next()
}

/// Eligible peers to look for after a wired release (`last_used` first, then
/// `known=`, falling back to the daemon's remembered peer).
pub fn wired_release_peers(
    path: &Path,
    remembered: Option<&PeerIdentity>,
) -> Vec<PeerIdentity> {
    let policy = read_policy(path).unwrap_or_default();
    let names = load_peer_names(path);
    let mut out = Vec::new();
    let mut push_key = |key: &str| {
        if eligible(&policy, key)
            && !out
                .iter()
                .any(|p: &PeerIdentity| p.key.eq_ignore_ascii_case(key))
        {
            out.push(PeerIdentity {
                key: key.to_string(),
                name: resolve_peer_name(key, remembered, &names),
            });
        }
    };
    if let Some(lu) = &policy.last_used {
        push_key(lu);
    }
    for key in &policy.known {
        push_key(key);
    }
    if policy.last_used.is_none() && policy.known.is_empty() {
        if let Some(rem) = remembered {
            push_key(&rem.key);
        }
    }
    out
}

/// Peer to look for after a wired release. SI's `last_used` wins; the peer
/// this daemon last authenticated is the fallback when SI has recorded none.
pub fn wired_release_peer(path: &Path, remembered: Option<&PeerIdentity>) -> Option<PeerIdentity> {
    wired_release_peers(path, remembered).into_iter().next()
}

/// Path where SI writes the exact tapped wireless peer key (`bt:XX:...`) on manual tap.
pub fn manual_peer_path() -> PathBuf {
    std::env::var_os("CARPLAY_SI_MANUAL_PEER_PATH")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/tmp/carplay_manual_peer"))
}

/// Read the tapped wireless peer key written by `si_control_manual_connect()`,
/// matching the exact `manual_connect` sequence number (`<seq> <key>`) so a
/// stale file from an earlier tap can never misdirect a later manual connect.
pub fn read_manual_connect_peer(path: &Path, expected_seq: u32) -> Option<String> {
    let text = std::fs::read_to_string(path).ok()?;
    let line = text.lines().next()?.trim();
    let mut parts = line.split_whitespace();
    let seq_str = parts.next()?;
    let key = parts.next()?;
    if parts.next().is_some() {
        return None;
    }
    let file_seq: u32 = seq_str.parse().ok()?;
    (file_seq == expected_seq && valid_bt_peer_key(key)).then(|| key.to_string())
}

/// Peers eligible for an explicit manual HMI connect tap. Respects global
/// `wireless=0` disable, prioritizes `preferred_key` (the exact tapped peer)
/// before `last_used`/`known`, and allows connecting even when `auto=0` or a
/// prior refusal was just cleared by the manual tap.
pub fn manual_connect_peers(
    path: &Path,
    remembered: Option<&PeerIdentity>,
    preferred_key: Option<&str>,
) -> Vec<PeerIdentity> {
    let policy = read_policy(path).unwrap_or_default();
    if !policy.wireless {
        return Vec::new();
    }
    let names = load_peer_names(path);
    let mut out = Vec::new();
    let mut push_key = |key: &str| {
        if !valid_bt_peer_key(key) || out.iter().any(|p: &PeerIdentity| p.key == key) {
            return;
        }
        out.push(PeerIdentity {
            key: key.to_string(),
            name: resolve_peer_name(key, remembered, &names),
        });
    };
    if let Some(pref) = preferred_key {
        push_key(pref);
    }
    if let Some(lu) = &policy.last_used {
        push_key(lu);
    }
    for key in &policy.known {
        push_key(key);
    }
    if let Some(rem) = remembered {
        push_key(&rem.key);
    }
    out
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConnectRetryAction {
    None,
    /// Attempt 2: re-send bound 0x4301 and re-trigger /ctrl-int/1/connect.
    RetryConnect(Vec<u8>),
    /// Attempt 3: bounce idle receiver (reset -> start -> 0x4301 + connect).
    BounceReceiver(Vec<u8>),
    /// All 3x15s attempts failed while RFCOMM is live -> release BT fallback.
    Exhausted,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Stage {
    Dormant,
    Starting,
    AwaitingMedia,
    Connecting,
    Streaming,
    Draining,
    /// Temporarily preempted by another SI owner (e.g. wired USB CarPlay).
    Blocked,
    /// Explicitly refused by SI policy (SI_DENIED); never auto-resumes.
    Denied,
    AwaitPeer,
}

pub struct Recovery {
    generation: Option<u32>,
    template: Option<Vec<u8>>,
    bound_reply: Option<Vec<u8>>,
    stage: Stage,
    due: u64,
    probing: bool,
    deferred: bool,
    connect_attempts: u8,
    busy_retries: u8,
    last_start_failed: bool,
    awaiting_media_since: u64,
    resume_after_end_until: Option<u64>,
}
impl Default for Recovery {
    fn default() -> Self {
        Self {
            generation: None,
            template: None,
            bound_reply: None,
            stage: Stage::Dormant,
            due: 0,
            probing: false,
            deferred: false,
            connect_attempts: 0,
            busy_retries: 0,
            last_start_failed: false,
            awaiting_media_since: 0,
            resume_after_end_until: None,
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
    /// True while the current RFCOMM generation owns or is starting a CarPlay
    /// session (must not be preempted by a fallback synthetic DNS-SD probe).
    pub fn is_session_active(&self) -> bool {
        matches!(
            self.stage,
            Stage::Starting
                | Stage::AwaitingMedia
                | Stage::Connecting
                | Stage::Streaming
                | Stage::Draining
        )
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
        self.deferred = false;
        self.resume_after_end_until = None;
        self.connect_attempts = 0;
        self.busy_retries = 0;
        self.last_start_failed = false;
        true
    }
    /// Record an RFCOMM CarPlay StartSession template without preempting an
    /// already-active synthetic session (First-Connected-Wins) or starting
    /// while the AP BSS is stopped. Moves Dormant to Blocked and marks the
    /// offer deferred so it resumes automatically once the blocker clears (or
    /// immediately on a manual tap).
    pub fn defer_offer(&mut self, generation: u32, reply: Vec<u8>) {
        if self.generation != Some(generation) {
            return;
        }
        self.template = Some(reply);
        if self.stage == Stage::Dormant {
            self.stage = Stage::Blocked;
            self.probing = false;
            self.deferred = true;
            self.resume_after_end_until = None;
        } else if matches!(self.stage, Stage::Blocked | Stage::AwaitPeer) {
            self.probing = false;
            self.deferred = true;
            self.resume_after_end_until = None;
        }
    }
    /// The phone lost and regained Wi-Fi before the receiver noticed: if the
    /// session still counted as running ends within `RESUME_AFTER_END_WINDOW_MS`,
    /// promote the offer to deferred so it resumes immediately. If the session
    /// survives longer, is preempted (`Blocked`), or `AwaitingMedia` exhausts,
    /// the bounded intent expires cleanly instead of firing a stale restart.
    pub fn resume_after_end(&mut self, generation: u32, now: u64) {
        if self.generation == Some(generation)
            && matches!(
                self.stage,
                Stage::AwaitingMedia | Stage::Connecting | Stage::Streaming | Stage::Draining
            )
        {
            self.resume_after_end_until = Some(now.saturating_add(RESUME_AFTER_END_WINDOW_MS));
        }
    }
    /// True while the current RFCOMM generation is in `Stage::Starting`.
    pub fn is_starting(&self, generation: u32) -> bool {
        self.generation == Some(generation) && self.stage == Stage::Starting
    }
    /// True while the current RFCOMM generation is explicitly policy-denied.
    pub fn is_denied(&self) -> bool {
        self.stage == Stage::Denied
    }
    /// True while the current RFCOMM generation is in `Stage::AwaitingMedia`.
    pub fn is_awaiting_media(&self, generation: u32) -> bool {
        self.generation == Some(generation) && self.stage == Stage::AwaitingMedia
    }
    /// Mark an eligible RFCOMM offer as deferred (e.g. when a wired release
    /// occurs while uap0 BSS is stopped) without mutating `stage` to `Starting`.
    /// Also accepts `Streaming`/`Draining` in case a wired release is dequeued
    /// before the matching `Ended`/`Blocked` phase on the next loop iteration.
    pub fn mark_deferred(&mut self, generation: u32, available: bool) -> bool {
        if self.generation != Some(generation)
            || !matches!(
                self.stage,
                Stage::Blocked | Stage::AwaitPeer | Stage::Streaming | Stage::Draining
            )
            || !available
            || self.template.is_none()
        {
            return false;
        }
        self.probing = false;
        self.deferred = true;
        true
    }
    /// Auto-resume an RFCOMM offer that was deferred while a synthetic session
    /// owned the receiver or uap0 BSS was stopped. Never bypasses an explicit
    /// policy denial or wired-active block.
    pub fn resume_deferred(&mut self, generation: u32, available: bool) -> Option<Vec<u8>> {
        if self.generation != Some(generation)
            || !self.deferred
            || !matches!(self.stage, Stage::Blocked | Stage::AwaitPeer)
            || !available
        {
            return None;
        }
        let reply = self.template.clone()?;
        self.stage = Stage::Starting;
        self.deferred = false;
        self.resume_after_end_until = None;
        self.probing = false;
        self.connect_attempts = 0;
        self.busy_retries = 0;
        self.last_start_failed = false;
        self.bound_reply = None;
        Some(reply)
    }
    pub fn set_bound_reply(&mut self, generation: u32, reply: Vec<u8>) {
        if self.generation == Some(generation) {
            self.bound_reply = Some(reply);
        }
    }
    pub fn started(&mut self, generation: u32, success: bool, now: u64) {
        if self.generation != Some(generation) || self.stage != Stage::Starting {
            return;
        }
        if success {
            self.stage = Stage::AwaitingMedia;
            self.connect_attempts = self.connect_attempts.saturating_add(1);
            self.busy_retries = 0;
            self.last_start_failed = false;
            self.awaiting_media_since = now;
        } else {
            self.stage = Stage::AwaitPeer;
            self.last_start_failed = true;
        }
        self.due = now.saturating_add(2000);
        self.probing = false;
    }
    /// Bounded direct SI START retry when a START request just failed (e.g.
    /// transient `SI busy` right as a previous session finishes tearing down)
    /// before `0x4301` was bound. The phone cannot join `uap0` Wi-Fi until it
    /// receives `0x4301`, so retrying SI admission directly avoids stalling on
    /// an unreachable DNS-SD probe.
    pub fn busy_retry_due(&mut self, generation: u32, now: u64, available: bool) -> Option<Vec<u8>> {
        if !available
            || self.generation != Some(generation)
            || self.stage != Stage::AwaitPeer
            || !self.last_start_failed
            || self.bound_reply.is_some()
            || self.probing
            || self.busy_retries >= MAX_SI_BUSY_RETRIES
            || now < self.due
        {
            return None;
        }
        let reply = self.template.clone()?;
        self.busy_retries = self.busy_retries.saturating_add(1);
        self.stage = Stage::Starting;
        self.last_start_failed = false;
        self.probing = false;
        Some(reply)
    }
    /// Watchdog for `Stage::AwaitingMedia`: retries up to 3x15s if the phone
    /// does not establish AirPlay media after receiving 0x4301 / connect.
    /// Attempt 2 re-sends bound 0x4301 + connect; attempt 3 bounces the idle
    /// receiver; after attempt 3 fails while RFCOMM is alive, reports Exhausted
    /// so Bluetooth HFP/A2DP fallback is unblocked.
    pub fn awaiting_media_tick(
        &mut self,
        generation: u32,
        now: u64,
        available: bool,
    ) -> ConnectRetryAction {
        if self.generation != Some(generation)
            || self.stage != Stage::AwaitingMedia
            || now.saturating_sub(self.awaiting_media_since) < AWAITING_MEDIA_TIMEOUT_MS
        {
            return ConnectRetryAction::None;
        }
        if !available {
            self.stage = Stage::AwaitPeer;
            self.due = now.saturating_add(2000);
            self.probing = false;
            self.resume_after_end_until = None;
            return ConnectRetryAction::None;
        }
        if self.connect_attempts < MAX_CONNECT_ATTEMPTS - 1 {
            self.connect_attempts = self.connect_attempts.saturating_add(1);
            self.awaiting_media_since = now;
            if let Some(reply) = self.bound_reply.clone().or_else(|| self.template.clone()) {
                return ConnectRetryAction::RetryConnect(reply);
            }
        }
        if self.connect_attempts == MAX_CONNECT_ATTEMPTS - 1 {
            if let Some(template) = self.template.clone() {
                self.stage = Stage::Starting;
                self.probing = false;
                self.bound_reply = None;
                return ConnectRetryAction::BounceReceiver(template);
            }
        }
        self.stage = Stage::AwaitPeer;
        self.probing = false;
        self.resume_after_end_until = None;
        self.due = now.saturating_add(5_000);
        ConnectRetryAction::Exhausted
    }
    pub fn observe(&mut self, generation: u32, phase: ReceiverPhase, now: u64) -> bool {
        if self.generation != Some(generation)
            || matches!(self.stage, Stage::Starting | Stage::Denied)
        {
            return false;
        }
        let next = match phase {
            ReceiverPhase::Connecting => {
                self.deferred = false;
                self.resume_after_end_until = None;
                self.last_start_failed = false;
                Stage::Connecting
            }
            ReceiverPhase::Streaming => {
                self.connect_attempts = 0;
                self.deferred = false;
                self.resume_after_end_until = None;
                self.last_start_failed = false;
                Stage::Streaming
            }
            ReceiverPhase::Draining => Stage::Draining,
            ReceiverPhase::Blocked => {
                self.bound_reply = None;
                self.resume_after_end_until = None;
                self.last_start_failed = false;
                Stage::Blocked
            }
            ReceiverPhase::Ended | ReceiverPhase::Restarted => {
                self.bound_reply = None;
                if self.resume_after_end_until.take().is_some_and(|until| now <= until) {
                    self.deferred = true;
                }
                Stage::AwaitPeer
            }
            _ => return false,
        };
        self.stage = next;
        self.probing = false;
        self.due = now.saturating_add(if self.last_start_failed { 2000 } else { 1000 });
        true // Cancel any old discovery/connect task on this native transition.
    }
    /// True after an Ended/Restarted transition when MAX_CONNECT_ATTEMPTS
    /// failed before ever reaching Streaming on the current RFCOMM link.
    pub fn connect_attempts_exhausted(&self) -> bool {
        self.stage == Stage::AwaitPeer && self.connect_attempts >= MAX_CONNECT_ATTEMPTS
    }
    pub fn is_probing(&self) -> bool {
        self.probing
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
        self.connect_attempts = 0;
        self.busy_retries = 0;
        self.last_start_failed = false;
        self.bound_reply = None;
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
    /// waiting (either its START was refused as busy -> AwaitPeer, or its live
    /// wireless session was preempted by USB -> Blocked). Hand back the gated
    /// start reply and admit it again now; explicit policy Denied stays refused.
    pub fn wired_released(&mut self, generation: u32, available: bool) -> Option<Vec<u8>> {
        if self.generation != Some(generation)
            || !matches!(self.stage, Stage::AwaitPeer | Stage::Blocked)
            || !available
        {
            return None;
        }
        let reply = self.template.clone()?;
        self.stage = Stage::Starting;
        self.deferred = false;
        self.resume_after_end_until = None;
        self.probing = false;
        self.connect_attempts = 0;
        self.busy_retries = 0;
        self.bound_reply = None;
        Some(reply)
    }
    /// Explicit HMI tap in Audi Smartphone Interface: re-admit a waiting,
    /// blocked, or previously policy-denied live RFCOMM link immediately.
    pub fn manual_connect(&mut self, generation: u32, available: bool) -> Option<Vec<u8>> {
        if self.generation != Some(generation)
            || !matches!(self.stage, Stage::AwaitPeer | Stage::Blocked | Stage::Denied)
            || !available
        {
            return None;
        }
        let reply = self.template.clone()?;
        self.stage = Stage::Starting;
        self.deferred = false;
        self.resume_after_end_until = None;
        self.probing = false;
        self.connect_attempts = 0;
        self.busy_retries = 0;
        self.bound_reply = None;
        Some(reply)
    }
    pub fn denied(&mut self, generation: u32) {
        if self.generation != Some(generation) {
            return;
        }
        self.stage = Stage::Denied;
        self.deferred = false;
        self.probing = false;
    }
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
        // USB preempted live wireless session while RFCOMM remained open -> Stage::Blocked.
        assert!(r.observe(4, ReceiverPhase::Blocked, 4_000));
        // Once USB unplugs, wired_released must re-admit from Stage::Blocked!
        assert_eq!(r.wired_released(4, true), Some(vec![9]));
        assert_eq!(r.wired_released(4, true), None);
        r.reset(Some(6));
        assert!(r.offer(6, vec![1]));
        r.denied(6);
        assert_eq!(r.wired_released(6, true), None); // Explicit policy denial stays refused.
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
    #[test]
    fn transient_si_busy_retries_start_directly_before_wifi_probe() {
        let mut r = Recovery::default();
        r.reset(Some(3));
        assert!(r.offer(3, vec![0x43, 0x01]));
        r.started(3, false, 1_000); // SI busy before 0x4301 was ever sent
        assert_eq!(r.busy_retry_due(3, 2_999, true), None);
        assert_eq!(r.busy_retry_due(3, 3_000, false), None);
        // Up to 5 bounded direct retries, 2 s apart
        let mut t = 3_000;
        for _ in 0..5 {
            assert_eq!(r.busy_retry_due(3, t, true), Some(vec![0x43, 0x01]));
            assert_eq!(r.busy_retry_due(3, t + 10_000, true), None); // Starting in flight
            r.started(3, false, t + 100);
            t += 2_100;
        }
        // Exhausted: does not spin forever
        assert_eq!(r.busy_retry_due(3, t + 10_000, true), None);
        // Once bound_reply was sent, busy_retry_due never fires (normal Wi-Fi probe applies)
        r.reset(Some(4));
        assert!(r.offer(4, vec![0x43, 0x01]));
        r.set_bound_reply(4, vec![0x43, 0x01, 0xAA]);
        r.started(4, true, 1_000);
        r.observe(4, ReceiverPhase::Ended, 2_000);
        assert_eq!(r.busy_retry_due(4, 10_000, true), None);
    }

    #[test]
    fn failed_start_followed_by_draining_and_ended_still_retries_si_start() {
        let mut r = Recovery::default();
        r.reset(Some(1));
        assert!(r.offer(1, vec![0x43, 0x01]));
        // Cold-boot START fails (bridge rejected 1:1); SiReceiverControl::start()
        // calls stop(), which emits Draining then Ended before the 2s retry timer.
        r.started(1, false, 29_000);
        assert!(r.observe(1, ReceiverPhase::Draining, 29_050));
        assert_eq!(r.busy_retry_due(1, 35_000, true), None); // Never retry while Draining.
        assert!(r.observe(1, ReceiverPhase::Ended, 29_500));
        assert_eq!(r.busy_retry_due(1, 31_499, true), None);
        assert_eq!(r.busy_retry_due(1, 31_500, true), Some(vec![0x43, 0x01]));
        // Once retry succeeds and session connects, later Ended must NOT trigger busy_retry_due.
        r.set_bound_reply(1, vec![0x43, 0x01, 0xBB]);
        r.started(1, true, 32_000);
        assert!(r.observe(1, ReceiverPhase::Connecting, 32_500));
        assert!(r.observe(1, ReceiverPhase::Ended, 35_000));
        assert_eq!(r.busy_retry_due(1, 40_000, true), None);
    }

    #[test]
    fn peer_name_cache_persists_custom_utf8_names_across_cold_start_and_wired_release() {
        let dir = std::env::temp_dir().join(format!("mhi2q-peer-names-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let policy = dir.join("wireless_policy.conf");
        std::fs::write(
            &policy,
            "version=1\nwireless=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\nknown=bt:AA:BB:CC:DD:EE:FF\n",
        )
        .unwrap();

        save_peer_name(&policy, "bt:01:02:03:04:05:06", "Лука iPhone 16");
        save_peer_name(&policy, "bt:AA:BB:CC:DD:EE:FF", "Anna's iPhone");
        // Control chars / invalid MACs must be ignored cleanly.
        save_peer_name(&policy, "bt:00:00:00:00:00:00", "BadMac");
        save_peer_name(&policy, "bt:01:02:03:04:05:06", "Bad\nName");

        assert_eq!(
            lookup_peer_name(&policy, "bt:01:02:03:04:05:06").as_deref(),
            Some("Лука iPhone 16")
        );
        let peers = read_eligible_peers(&policy);
        assert_eq!(peers.len(), 2);
        assert_eq!(peers[0].key, "bt:01:02:03:04:05:06");
        assert_eq!(peers[0].name, "Лука iPhone 16");
        assert_eq!(peers[1].key, "bt:AA:BB:CC:DD:EE:FF");
        assert_eq!(peers[1].name, "Anna's iPhone");

        // Wired release and manual connect preserve cached custom names even when remembered is default.
        let default_rem = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        let wr = wired_release_peers(&policy, Some(&default_rem));
        assert_eq!(wr[0].name, "Лука iPhone 16");
        let mc = manual_connect_peers(&policy, Some(&default_rem), None);
        let mc_pref = manual_connect_peers(&policy, Some(&default_rem), Some("bt:AA:BB:CC:DD:EE:FF"));
        assert_eq!(mc_pref[0].key, "bt:AA:BB:CC:DD:EE:FF");
        assert_eq!(mc[0].name, "Лука iPhone 16");

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn observe_ignores_pre_start_phases_while_starting() {
        let mut r = Recovery::default();
        r.reset(Some(1));
        assert!(r.offer(1, vec![0x43, 0x01]));
        r.started(1, true, 1_000);
        assert!(r.observe(1, ReceiverPhase::Blocked, 2_000));
        // USB unplugs -> wired_released moves Blocked -> Starting.
        assert_eq!(r.wired_released(1, true), Some(vec![0x43, 0x01]));
        assert!(r.is_starting(1));
        // Stale pre-start Ended/Draining/Blocked queued ahead of StartResult in the
        // worker FIFO MUST NOT clobber Stage::Starting!
        assert!(!r.observe(1, ReceiverPhase::Ended, 2_010));
        assert!(!r.observe(1, ReceiverPhase::Draining, 2_020));
        assert!(!r.observe(1, ReceiverPhase::Blocked, 2_030));
        assert!(r.is_starting(1));
        // StartResult arrives cleanly and transitions Starting -> AwaitingMedia.
        r.started(1, true, 2_050);
        assert!(r.is_awaiting_media(1));
        assert!(r.observe(1, ReceiverPhase::Streaming, 2_500));
        // Policy denial (Stage::Denied) MUST NOT be clobbered by late Ended/Restarted/Blocked.
        r.denied(1);
        assert!(!r.observe(1, ReceiverPhase::Ended, 3_000));
        assert!(!r.observe(1, ReceiverPhase::Restarted, 3_010));
        assert!(!r.observe(1, ReceiverPhase::Blocked, 3_020));
        assert_eq!(r.probe_due(100_000, true), None);
    }

    #[test]
    fn synthetic_waiting_timeout_exhausts_after_three_attempts_without_streaming() {
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        let mut ll = LostLinkRecovery::default();
        ll.arm_cold_start(peer, 0);
        let mut now = 2_000u64;
        for attempt in 0..3 {
            let (gen_id, _) = ll.probe_due_peers(now).unwrap();
            let _ = ll.probe_reachable_peer(gen_id, None, now).unwrap();
            let _ = ll.start_succeeded(gen_id).unwrap();
            // Receiver never reached Streaming (55s Waiting -> Ended).
            ll.clear_active();
            now += 60_000;
            let rearmed = ll.arm_after_synthetic_end(now);
            assert_eq!(rearmed, attempt < 2, "attempt {attempt} rearm mismatch");
            now += 60_000;
        }
        assert!(ll.probe_due_peers(u64::MAX).is_none());
        assert!(ll.is_watching());

        // If a synthetic session DOES reach Streaming, ending resets the 3-attempt budget.
        ll.arm_manual_connect_peers(vec![PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6])], now);
        let (gen_id, _) = ll.probe_due_peers(now).unwrap();
        let _ = ll.probe_reachable_peer(gen_id, None, now).unwrap();
        let _ = ll.start_succeeded(gen_id).unwrap();
        ll.mark_streaming(gen_id);
        ll.clear_active();
        assert!(ll.arm_after_synthetic_end(now + 10_000));
        assert!(ll.probe_due_peers(now + 15_000).is_some());
    }

    #[test]
    fn reachable_resets_connect_attempts_and_busy_retries() {
        let mut r = Recovery::default();
        r.reset(Some(5));
        assert!(r.offer(5, vec![0x43, 0x01]));
        r.started(5, true, 0);
        assert!(matches!(r.awaiting_media_tick(5, 25_000, true), ConnectRetryAction::RetryConnect(_)));
        assert!(matches!(r.awaiting_media_tick(5, 50_000, true), ConnectRetryAction::BounceReceiver(_)));
        r.started(5, true, 51_000);
        assert!(matches!(r.awaiting_media_tick(5, 76_000, true), ConnectRetryAction::Exhausted));
        // Phone comes back on uap0 -> probe -> reachable -> fresh 3-attempt budget!
        assert_eq!(r.probe_due(82_000, true), Some(5));
        assert_eq!(r.reachable(5, true), Some(vec![0x43, 0x01]));
        r.started(5, true, 83_000);
        assert!(matches!(
            r.awaiting_media_tick(5, 108_000, true),
            ConnectRetryAction::RetryConnect(_)
        ));
    }

    #[test]
    fn synthetic_awaiting_media_timeout_clears_idle_session_and_respects_connecting() {
        let mut ll = LostLinkRecovery::default();
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        ll.arm_cold_start(peer, 0);
        let (g1, _) = ll.probe_due_peers(2_000).unwrap();
        let _ = ll.probe_reachable_peer(g1, None, 2_100).unwrap();
        let _ = ll.start_succeeded_at(g1, 3_000).unwrap();

        assert_eq!(ll.awaiting_media_timed_out(3_000 + AWAITING_MEDIA_TIMEOUT_MS - 1), None);
        assert_eq!(ll.active_generation(), Some(g1));
        assert_eq!(ll.awaiting_media_timed_out(3_000 + AWAITING_MEDIA_TIMEOUT_MS), Some(g1));
        assert_eq!(ll.active_generation(), None);
        // Re-armed within the 3-attempt budget for attempt 2.
        let (g2, _) = ll.probe_due_peers(3_000 + AWAITING_MEDIA_TIMEOUT_MS + 6_000).unwrap();
        let _ = ll.probe_reachable_peer(g2, None, 40_000).unwrap();
        let _ = ll.start_succeeded_at(g2, 41_000).unwrap();
        // Once Connecting arrives, awaiting_media timeout is disarmed.
        ll.mark_connecting(g2);
        assert_eq!(ll.awaiting_media_timed_out(41_000 + AWAITING_MEDIA_TIMEOUT_MS + 60_000), None);
        assert_eq!(ll.active_generation(), Some(g2));
    }
}
