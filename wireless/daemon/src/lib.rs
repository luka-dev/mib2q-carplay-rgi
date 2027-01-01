//! Byte transport between the btstack graft's local socket and an iAP2 link.
//! This crate is an offline prototype; authentication and CarPlay control follow.

mod bt_reconnect;
pub mod carplay_control;
pub mod control;
mod device_name;
mod factory_identity;
pub mod file_mfi;
mod file_transfer;
pub mod iap_tunnel;
pub mod log;
pub mod mfi;
pub mod net_diag;
#[cfg(feature = "native-api-lab")]
#[path = "../probes/native_api_mfi.rs"]
pub mod native_api_mfi;
pub mod receiver_control;
mod recovery;
pub use recovery::{remove_peer_name, save_peer_name};
pub mod settings_client;
#[cfg(unix)]
pub mod si_control;
#[cfg(all(feature = "software-mfi-test", unix, not(target_os = "nto")))]
pub mod software_mfi_test;
mod uap_watch;
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
pub use uap_watch::verify_wireless_ap;
pub mod wifi_ie;

use iap2_link::{CONTROL_SESSION_ID, Event, LinkConfig, LinkEngine, LinkState};
use std::collections::VecDeque;
use std::io::{self, Read, Write};

pub const MAX_DATA: usize = 5035;
pub const HEADER_LEN: usize = 8;
pub const TYPE_CONNECTED: u8 = 1;
pub const TYPE_DATA: u8 = 2;
pub const TYPE_DISCONNECTED: u8 = 3;
const TYPE_CONNECT_REQUEST: u8 = 4;
const TYPE_CONNECT_CANCEL: u8 = 5;
const TYPE_CONNECT_READY: u8 = 6;
const TYPE_TX_STALLED: u8 = 7;

// The graft splits each bridge frame at the connected peer's RFCOMM payload
// limit and waits for SDK transmit completion between pieces.
pub const BRIDGE_TX_CHUNK: usize = MAX_DATA;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BridgeFrame {
    pub kind: u8,
    pub generation: u32,
    pub data: Vec<u8>,
}

impl BridgeFrame {
    pub fn encode(&self) -> io::Result<Vec<u8>> {
        if !valid_bridge_frame(self.kind, self.data.len(), self.generation) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid bridge frame",
            ));
        }
        let mut out = Vec::with_capacity(HEADER_LEN + self.data.len());
        out.push(self.kind);
        out.push(0);
        out.extend_from_slice(&(self.data.len() as u16).to_le_bytes());
        out.extend_from_slice(&self.generation.to_le_bytes());
        out.extend_from_slice(&self.data);
        Ok(out)
    }
}

fn valid_bridge_frame(kind: u8, length: usize, generation: u32) -> bool {
    match kind {
        TYPE_CONNECTED => matches!(length, 0 | 6),
        TYPE_DATA => (1..=MAX_DATA).contains(&length),
        TYPE_DISCONNECTED => length == 0,
        TYPE_TX_STALLED => generation != 0 && length == 0,
        TYPE_CONNECT_REQUEST => generation == 0 && length == 6,
        TYPE_CONNECT_CANCEL | TYPE_CONNECT_READY => generation == 0 && length == 0,
        _ => false,
    }
}

const MAX_DECODER_BUFFER: usize = (HEADER_LEN + MAX_DATA) * 4;

#[derive(Default)]
pub struct FrameDecoder {
    buffered: Vec<u8>,
}

impl FrameDecoder {
    pub fn feed(&mut self, bytes: &[u8]) -> io::Result<Vec<BridgeFrame>> {
        if self.buffered.len().saturating_add(bytes.len()) > MAX_DECODER_BUFFER {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "bridge frame buffer overflow",
            ));
        }
        self.buffered.extend_from_slice(bytes);
        let mut frames = Vec::new();
        let mut offset = 0usize;
        while self.buffered.len() - offset >= HEADER_LEN {
            let head = &self.buffered[offset..];
            let kind = head[0];
            let reserved = head[1];
            let length = u16::from_le_bytes([head[2], head[3]]) as usize;
            let generation = u32::from_le_bytes([head[4], head[5], head[6], head[7]]);
            if reserved != 0 || !valid_bridge_frame(kind, length, generation) {
                self.buffered.clear();
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "malformed bridge frame",
                ));
            }
            if head.len() < HEADER_LEN + length {
                break;
            }
            frames.push(BridgeFrame {
                kind,
                generation,
                data: head[HEADER_LEN..HEADER_LEN + length].to_vec(),
            });
            offset += HEADER_LEN + length;
        }
        if offset > 0 {
            self.buffered.drain(..offset);
        }
        Ok(frames)
    }
}

#[derive(Default)]
pub struct BridgeLink {
    generation: Option<u32>,
    engine: Option<LinkEngine>,
    outbound: VecDeque<BridgeFrame>,
    control: VecDeque<Vec<u8>>,
    files: VecDeque<Vec<u8>>,
    authenticated: bool,
    transfers: file_transfer::Transfers,
    dead: bool,
}

impl BridgeLink {
    pub fn generation(&self) -> Option<u32> {
        self.generation
    }
    pub fn is_normal(&self) -> bool {
        self.engine
            .as_ref()
            .is_some_and(|e| e.state() == LinkState::Normal)
    }
    pub fn dead(&self) -> bool {
        self.dead
    }
    pub fn next_outbound(&mut self) -> Option<BridgeFrame> {
        self.outbound.pop_front()
    }
    pub fn next_control(&mut self) -> Option<Vec<u8>> {
        self.control.pop_front()
    }
    pub fn next_file(&mut self) -> Option<Vec<u8>> { self.files.pop_front() }

    pub fn send_control(&mut self, frame: Vec<u8>, now_ms: u64) -> io::Result<()> {
        let Some(engine) = &mut self.engine else {
            return Err(io::Error::new(io::ErrorKind::NotConnected, "no iAP2 link"));
        };
        if engine.state() != LinkState::Normal {
            return Err(io::Error::new(
                io::ErrorKind::NotConnected,
                "iAP2 not negotiated",
            ));
        }
        engine.send(CONTROL_SESSION_ID, frame, now_ms);
        self.drain_engine();
        Ok(())
    }

    pub fn handle(&mut self, frame: BridgeFrame, now_ms: u64) {
        match frame.kind {
            TYPE_CONNECTED => {
                if self.generation == Some(frame.generation) {
                    return;
                }
                self.generation = Some(frame.generation);
                self.outbound.clear();
                self.control.clear();
                self.files.clear();
                self.authenticated=false;self.transfers.clear();
                self.dead = false;
                let mut engine = LinkEngine::new(LinkConfig::default());
                engine.start(false, now_ms);
                self.engine = Some(engine);
            }
            TYPE_DISCONNECTED | TYPE_TX_STALLED if self.generation == Some(frame.generation) => {
                self.engine = None;
                self.generation = None;
                self.dead = false;
                self.outbound.clear();
                self.control.clear();
                self.files.clear();
                self.authenticated=false;self.transfers.clear();
            }
            TYPE_DATA if self.generation == Some(frame.generation) => {
                if let Some(engine) = &mut self.engine {
                    engine.feed(&frame.data, now_ms);
                }
            }
            _ => return,
        }
        self.drain_engine();
    }

    pub fn advance(&mut self, now_ms: u64) {
        if let Some(engine) = &mut self.engine {
            engine.advance_time(now_ms);
        }
        self.drain_engine();
    }

    fn drain_engine(&mut self) {
        let Some(engine) = &mut self.engine else {
            return;
        };
        let generation = self.generation.expect("engine requires generation");
        let bytes = engine.take_output();
        self.queue_outbound_bytes(generation, &bytes);
        let engine = self.engine.as_mut().expect("engine still active");
        while let Some(event) = engine.poll_event() {
            match event {
                Event::Control(data) => self.control.push_back(data),
                Event::FileTransfer(data) => {
                    if !self.authenticated {continue;}
                    if data.len()>MAX_DATA {
                        crate::wlog!("[iap2-link] dropping oversized FileTransfer packet len={}", data.len());
                    } else {
                        if self.files.len()>=512 {
                            crate::wlog!("[iap2-link] FileTransfer queue full (512); evicting oldest");
                            self.files.pop_front();
                        }
                        self.files.push_back(data);
                    }
                }
                Event::Dead { reason } => {
                    crate::wlog!("[iap2-link] dead: {:?}", reason);
                    self.dead = true;
                }
                _ => {}
            }
        }
        if engine.state() == LinkState::Dead {
            self.dead = true;
        }
    }

    fn queue_outbound_bytes(&mut self, generation: u32, bytes: &[u8]) {
        for chunk in bytes.chunks(BRIDGE_TX_CHUNK) {
            self.outbound.push_back(BridgeFrame {
                kind: TYPE_DATA,
                generation,
                data: chunk.to_vec(),
            });
        }
    }
}

fn drain_control<A: control::AuthProvider>(
    link: &mut BridgeLink,
    machine: &mut Option<control::ControlMachine<A>>,
    reader: &mut control::CsmReader,
    now_ms: u64,
) -> io::Result<Vec<Vec<u8>>> {
    let mut gated_replies = Vec::new();
    while let Some(bytes) = link.next_control() {
        for frame in reader.push(&bytes).map_err(io::Error::other)? {
            let Some(machine) = machine.as_mut() else {
                continue;
            };
            if let Some(reply) = machine.handle(&frame).map_err(io::Error::other)? {
                if control::message_id(&reply).map_err(io::Error::other)? == 0x4301 {
                    gated_replies.push(reply);
                } else {
                    link.send_control(reply, now_ms)?;
                }
            }
            link.authenticated=machine.phase()==control::Phase::Authenticated;
        }
    }
    Ok(gated_replies)
}

fn schedule_receiver_starts(
    link: &BridgeLink,
    current_peer: Option<&receiver_control::PeerIdentity>,
    receiver: &receiver_control::ReceiverWorker,
    pending: &mut VecDeque<(u32, Vec<u8>)>,
    replies: Vec<Vec<u8>>,
) -> io::Result<()> {
    for reply in replies {
        let generation = link
            .generation()
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotConnected, "no RFCOMM generation"))?;
        receiver.set_peer(current_peer.cloned())?;
        receiver.start(generation)?;
        pending.push_back((generation, reply));
    }
    Ok(())
}

fn rfcomm_owns_semantic(
    current_peer: Option<&receiver_control::PeerIdentity>,
    lost_link: &recovery::LostLinkRecovery,
    recovery: &recovery::Recovery,
    tunnel_active: bool,
    media_active: bool,
    active_media_peer: Option<&str>,
) -> bool {
    if tunnel_active {
        return false;
    }
    if lost_link.owns_receiver() {
        return matches!(
            (current_peer, lost_link.active_peer()),
            (Some(rfcomm), Some(active)) if rfcomm.key == active.key
        );
    }
    if media_active && !recovery.is_session_active() {
        return matches!(
            (current_peer, active_media_peer),
            (Some(rfcomm), Some(owner_key)) if rfcomm.key == owner_key
        );
    }
    true
}

struct CachedRfcommIdEntry {
    generation: u32,
    payload: Vec<u8>,
    installed: bool,
}

#[derive(Default)]
struct CachedRfcommId {
    entry: Option<CachedRfcommIdEntry>,
}

impl CachedRfcommId {
    fn set(&mut self, generation: u32, payload: Vec<u8>, installed: bool) {
        self.entry = Some(CachedRfcommIdEntry {
            generation,
            payload,
            installed,
        });
    }

    fn clear(&mut self) {
        self.entry = None;
    }

    fn mark_uninstalled(&mut self) {
        if let Some(entry) = self.entry.as_mut() {
            entry.installed = false;
        }
    }

    fn flush(
        &mut self,
        generation: u32,
        current_peer: Option<&receiver_control::PeerIdentity>,
        receiver: &receiver_control::ReceiverWorker,
    ) -> io::Result<()> {
        if let Some(entry) = self.entry.as_mut() {
            if entry.generation == generation && !entry.installed {
                receiver.set_peer(current_peer.cloned())?;
                receiver.identification(entry.generation, entry.payload.clone())?;
                entry.installed = true;
            }
        }
        Ok(())
    }
}

struct PendingConnect {
    generation: u32,
    #[cfg_attr(not(any(test, target_os = "nto")), allow(dead_code))]
    peer_key: String,
    dispatched: bool,
}

#[derive(Default)]
struct PendingConnectSlots {
    synthetic: Option<PendingConnect>,
    rfcomm: Option<PendingConnect>,
}

impl PendingConnectSlots {
    fn set_synthetic(&mut self, generation: u32, peer_key: String, dispatched: bool) {
        self.synthetic = Some(PendingConnect {
            generation,
            peer_key,
            dispatched,
        });
    }

    fn set_rfcomm(&mut self, generation: u32, peer_key: String, dispatched: bool) {
        self.rfcomm = Some(PendingConnect {
            generation,
            peer_key,
            dispatched,
        });
    }

    fn clear_synthetic(&mut self) {
        self.synthetic = None;
    }

    fn clear_synthetic_if(&mut self, generation: u32) {
        if self
            .synthetic
            .as_ref()
            .is_some_and(|p| p.generation == generation)
        {
            self.synthetic = None;
        }
    }

    fn clear_rfcomm(&mut self) {
        self.rfcomm = None;
    }

    fn clear_rfcomm_if(&mut self, generation: u32) {
        if self
            .rfcomm
            .as_ref()
            .is_some_and(|p| p.generation == generation)
        {
            self.rfcomm = None;
        }
    }

    fn clear_all(&mut self) {
        self.synthetic = None;
        self.rfcomm = None;
    }

    fn pause_dispatched(&mut self) {
        if let Some(p) = self.synthetic.as_mut() {
            p.dispatched = false;
        }
        if let Some(p) = self.rfcomm.as_mut() {
            p.dispatched = false;
        }
    }

    fn any_pending(&self) -> bool {
        self.synthetic.is_some() || self.rfcomm.is_some()
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum BssEdge {
    Ready,
    StillWaiting,
    Stopped,
    BecameReady,
}

struct BssGate {
    was_ready: bool,
    logged_wait: bool,
    pending_manual_seq: Option<u32>,
    rearms: u8,
    /// The most recent wait was caused by MMI power standby (not a uap0 BSS stop).
    standby_wait: bool,
}

impl BssGate {
    const MAX_REARMS: u8 = 4;

    fn new(bss_ready: Option<&std::sync::atomic::AtomicBool>, standby: bool) -> Self {
        Self {
            was_ready: !Self::is_waiting(bss_ready, standby),
            logged_wait: false,
            pending_manual_seq: None,
            rearms: 0,
            standby_wait: standby,
        }
    }

    /// Idle wireless recovery must wait while uap0 BSS is stopped OR the MMI is in
    /// power standby (uap0 AP is torn down; an SI_ACTIVATE would only time out HMI's
    /// 10 s ActivatingSubsystem and leave an orphaned dio_manager on wake).
    fn is_waiting(bss_ready: Option<&std::sync::atomic::AtomicBool>, standby: bool) -> bool {
        standby || bss_ready.is_some_and(|flag| !flag.load(std::sync::atomic::Ordering::Acquire))
    }

    fn poll(&mut self, bss_ready: Option<&std::sync::atomic::AtomicBool>, standby: bool) -> BssEdge {
        let ready = !Self::is_waiting(bss_ready, standby);
        if !ready {
            if standby {
                self.standby_wait = true;
            } else if self.was_ready {
                self.standby_wait = false;
            }
            if self.was_ready {
                self.was_ready = false;
                self.logged_wait = true;
                BssEdge::Stopped
            } else {
                if !self.logged_wait {
                    self.logged_wait = true;
                    crate::wlog!(
                        "[wireless-bt] deferring cold-boot reconnect until {}",
                        if standby { "MMI leaves power standby" } else { "uap0 BSS is started" }
                    );
                }
                BssEdge::StillWaiting
            }
        } else if !self.was_ready {
            self.was_ready = true;
            self.logged_wait = false;
            BssEdge::BecameReady
        } else {
            BssEdge::Ready
        }
    }

    fn woke_from_standby(&self) -> bool {
        self.standby_wait
    }

    fn defer_manual(&mut self, seq: u32) {
        self.pending_manual_seq = Some(seq);
    }

    fn take_deferred_manual(&mut self) -> Option<u32> {
        self.pending_manual_seq.take()
    }

    fn can_rearm(&self) -> bool {
        self.rearms < Self::MAX_REARMS
    }

    fn note_rearm(&mut self) {
        self.rearms = self.rearms.saturating_add(1);
    }

    fn reset_rearms(&mut self) {
        self.rearms = 0;
    }
}

#[allow(clippy::too_many_arguments)]
fn publish_peer_name<A: control::AuthProvider>(
    machine: &mut Option<control::ControlMachine<A>>,
    peer: &mut Option<receiver_control::PeerIdentity>,
    receiver: &receiver_control::ReceiverWorker,
    generation: Option<u32>,
    recovery: &recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    tunnel_active: bool,
    cached_rfcomm_id: &mut CachedRfcommId,
    policy_path: &std::path::Path,
) -> io::Result<()> {
    let active_media_peer = receiver.active_media_peer();
    let semantic_allowed = rfcomm_owns_semantic(
        peer.as_ref(),
        lost_link,
        recovery,
        tunnel_active,
        receiver.is_media_active(),
        active_media_peer.as_deref(),
    );
    if semantic_allowed {
        if let Some(gen_id) = generation {
            cached_rfcomm_id.flush(gen_id, peer.as_ref(), receiver)?;
        }
    }
    if let Some(control) = machine.as_mut() {
        if let (Some(generation), Some(identify)) = (generation, control.take_identification()) {
            if semantic_allowed {
                receiver.set_peer(peer.clone())?;
                receiver.identification(generation, identify.clone())?;
                cached_rfcomm_id.set(generation, identify, true);
            } else {
                cached_rfcomm_id.set(generation, identify, false);
            }
        }
        while let Some(frame) = control.take_semantic() {
            if semantic_allowed {
                if let Some(generation) = generation {
                    if let Err(error) = receiver.semantic(generation, 1, frame) {
                        crate::wlog!("[bridge] semantic drop gen={generation}: {error}");
                    }
                }
            }
        }
        // Metadata stays off the link timer thread. The receiver worker
        // rechecks native SI identity before forwarding the raw CSM frame.
        while let Some(frame) = control.take_metadata() {
            if semantic_allowed {
                if let Some(generation) = generation {
                    let _ = receiver.now_playing(generation, frame);
                }
            }
        }
    }
    if let Some(name) = machine.as_mut().and_then(|m| m.take_peer_name()) {
        if let Some(identity) = peer.as_mut() {
            recovery::save_peer_name(policy_path, &identity.key, &name);
            lost_link.update_peer_name(&identity.key, &name);
            if identity.name != name {
                identity.name = name;
                if semantic_allowed {
                    receiver.set_peer(Some(identity.clone()))?;
                }
            }
        }
    }
    Ok(())
}

#[derive(Debug, Default, PartialEq, Eq)]
struct StartAction {
    rfcomm_started: bool,
    synthetic_connect: Option<(u32, String)>,
}

/// Accessory->device iAP2 control messages that must only traverse the Wi-Fi
/// CarPlay iAPChannel tunnel, never BT RFCOMM:
/// - AppLinks (0xAD00/0xAD02/0xAD03): iOS ACCAppLinksManager breaks on the first
///   subscriber matching certSerial, so RFCOMM shadows the Wi-Fi tunnel.
/// - Location (0xFFFB), Route Guidance (0x5200/0x5203), and Destination Sharing
///   (0x10DA/0x10DC/0x10DD): not declared on RFCOMM Identification and must never
///   leak onto RFCOMM across a link transition (including an unacknowledged bridge
///   output frame).
fn is_tunnel_only_control_msg(frame: &[u8]) -> bool {
    if frame.len() < 6 || frame[0] != 0x40 || frame[1] != 0x40 {
        return false;
    }
    matches!(
        u16::from_be_bytes([frame[4], frame[5]]),
        0xad00
            | 0xad02
            | 0xad03
            | 0x5200
            | 0x5203
            | 0x10da
            | 0x10dc
            | 0x10dd
            | control::LOCATION_INFORMATION
    )
}

#[allow(clippy::too_many_arguments)]
fn complete_receiver_starts<A: control::AuthProvider>(
    link: &mut BridgeLink,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
    current_peer: Option<&receiver_control::PeerIdentity>,
    receiver: &receiver_control::ReceiverWorker,
    pending: &mut VecDeque<(u32, Vec<u8>)>,
    now_ms: u64,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    cached_rfcomm_id: &mut CachedRfcommId,
) -> io::Result<StartAction> {
    use std::sync::atomic::{AtomicU64, Ordering};
    static DROPPED_TUNNEL_ONLY: AtomicU64 = AtomicU64::new(0);
    while let Some((generation,frame))=receiver.try_outgoing() {
        if tunnel.send_control(generation, frame.clone(), now_ms) {
            continue;
        }
        if is_tunnel_only_control_msg(&frame) {
            let count = DROPPED_TUNNEL_ONLY.fetch_add(1, Ordering::Relaxed) + 1;
            if count <= 16 || count % 50 == 0 {
                let msgid = u16::from_be_bytes([frame[4], frame[5]]);
                crate::wlog!(
                    "[bridge] dropping tunnel-only tx=0x{msgid:04X} len={} gen={generation:#x} (drop #{count})",
                    frame.len()
                );
            }
            continue;
        }
        if link.generation()==Some(generation) && link.is_normal() { link.send_control(frame,now_ms)?; }
    }
    let active_media_peer = receiver.active_media_peer();
    let semantic_allowed = rfcomm_owns_semantic(
        current_peer,
        lost_link,
        recovery,
        tunnel.generation().is_some(),
        receiver.is_media_active(),
        active_media_peer.as_deref(),
    );
    while let Some(frame)=link.next_file() {
        /* Only authenticated control can start a receiver. Worker also checks
         * the native SI admission before accepting any transfer payload. */
        if let Some(generation)=link.generation() {
            let file_id = frame.first().copied().unwrap_or(0);
            let file_len = frame.len();
            if !semantic_allowed {
                // Only reject new FileTransfer Setup frames (opcode 4); silently
                // drop malformed, data, or terminal frames without mutating transfers.
                if frame.len() >= 2 && (frame[1] & 0x0f) == 4 {
                    if let Some(engine) = &mut link.engine {
                        engine.send(iap2_link::FILE_TRANSFER_SESSION_ID, vec![file_id, 2], now_ms);
                    }
                    link.drain_engine();
                }
                continue;
            }
            let (forward, mut replies)=link.transfers.accept(&frame);
            if forward {
                if let Err(err) = receiver.semantic(generation, 2, frame) {
                    crate::wlog!("[bridge] semantic file drop gen={generation} id={file_id} len={file_len}: {err}");
                    link.transfers.cancel(file_id);
                    replies.retain(|r| r[0] != file_id);
                    replies.push([file_id, 2]);
                }
            }
            for reply in replies {
                if let Some(engine)=&mut link.engine {engine.send(iap2_link::FILE_TRANSFER_SESSION_ID,reply.to_vec(),now_ms);}
            }
            link.drain_engine();
        }
    }
    let mut action = StartAction::default();
    while let Some((generation, result)) = receiver.try_result()? {
        if lost_link.is_synthetic(generation) {
            match result {
                Ok(_) => {
                    // Only suppress synthetic /ctrl-int/1/connect when RFCOMM owns or
                    // is starting a CarPlay session; an idle/unpaired RFCOMM peer must
                    // not block an explicit manual wireless connect to another phone.
                    if recovery.is_session_active() || !pending.is_empty() {
                        let _ = lost_link.start_succeeded_at(generation, now_ms);
                        lost_link.clear_active();
                    } else if let Some(peer) = lost_link.start_succeeded_at(generation, now_ms) {
                        action.synthetic_connect = Some((generation, peer.key));
                    }
                }
                Err(error) => {
                    let denied = error.kind() == io::ErrorKind::PermissionDenied;
                    lost_link.probe_failed_at(generation, denied, now_ms);
                    crate::wlog!("[wireless-recovery] synthetic START generation {generation}: {error}");
                }
            }
            continue;
        }
        let Some(index) = pending.iter().position(|(value, _)| *value == generation) else {
            continue; // An old generation finished after a reset.
        };
        let (_, reply) = pending.remove(index).unwrap();
        if link.generation() != Some(generation) {
            continue;
        }
        let id = match result {
            Ok(id) => id,
            Err(error) => {
                if error.kind() == io::ErrorKind::PermissionDenied {
                    recovery.denied(generation);
                    lost_link.clear();
                } else {
                    recovery.started(generation, false, now_ms);
                }
                crate::wlog!("[receiver-control] START generation {generation}: {error}");
                continue;
            }
        };
        if !link.is_normal() || !recovery.is_starting(generation) {
            receiver.reset()?;
            cached_rfcomm_id.mark_uninstalled();
            continue;
        }
        let reply = match control::bind_receiver_identity(&reply, &id) {
            Ok(reply) => reply,
            Err(error) => {
                recovery.started(generation, false, now_ms);
                crate::wlog!("[receiver-control] identity generation {generation}: {error}");
                receiver.reset()?;
                cached_rfcomm_id.mark_uninstalled();
                continue;
            }
        };
        link.send_control(reply.clone(), now_ms)?;
        for sub in [
            control::ControlMachine::<control::UnavailableAuth>::metadata_subscription(),
            control::ControlMachine::<control::UnavailableAuth>::call_state_subscription(),
            control::ControlMachine::<control::UnavailableAuth>::communications_subscription(),
            control::ControlMachine::<control::UnavailableAuth>::list_updates_subscription(20, 20),
            control::ControlMachine::<control::UnavailableAuth>::power_subscription(),
        ] {
            link.send_control(sub, now_ms)?;
        }
        recovery.set_bound_reply(generation, reply);
        recovery.started(generation, true, now_ms);
        action.rfcomm_started = true;
    }
    Ok(action)
}

const NEW_PROBE_DEFER_MS: u64 = 20_000;

/// Short-lived buffer for an MMI-initiated new-peer BT probe that arrived while
/// the bridge/receiver was transiently occupied (e.g. previous session tearing down).
#[derive(Default)]
struct PendingNewProbe {
    slot: Option<([u8; 6], u64)>,
}

impl PendingNewProbe {
    fn defer(&mut self, peer: [u8; 6], now_ms: u64) {
        self.slot = Some((peer, now_ms.saturating_add(NEW_PROBE_DEFER_MS)));
    }

    fn clear(&mut self) {
        self.slot = None;
    }

    fn forget_peer(&mut self, key: &str) {
        if let Some(addr) = bt_reconnect::sdk_address(key) {
            if self.slot.is_some_and(|(peer, _)| peer == addr) {
                self.slot = None;
            }
        }
    }

    fn take_ready(&mut self, now_ms: u64, occupied: bool) -> Option<[u8; 6]> {
        if let Some((_, deadline)) = self.slot {
            if now_ms > deadline {
                self.slot = None;
                return None;
            }
        }
        if occupied {
            return None;
        }
        self.slot.take().map(|(peer, _)| peer)
    }
}

#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
const HMI_WAIT_FALLBACK_MS: u64 = 35_000;
#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
const HMI_SETTINGS_SETTLE_MS: u64 = 2_000;
#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
const UPLINK_WAIT_NO_MODEM_FALLBACK_MS: u64 = 45_000;
#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
const UPLINK_WAIT_FALLBACK_MS: u64 = 125_000;
#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
const UPLINK_ECM1_POLL_INTERVAL_MS: u64 = 500;

/// Cold-boot gate for QNX HMI readiness. Opens on whichever comes first:
/// 1. `/tmp/startupFinishedFlag` (stock HMI startup complete),
/// 2. Java `CarPlaySettingsServer` (`:19811`, started inside `TerminalModeBapCombi.init()`
///    after `DSISmartphoneIntegration` registers) connected + `HMI_SETTINGS_SETTLE_MS` (2s)
///    so `DSIBluetooth` & `LastmodeAppReached` settle cleanly (~16-18s faster than waiting
///    for unrelated Nav/Speech/Gracenote subsystems to write `startupFinishedFlag`),
/// 3. `HMI_WAIT_FALLBACK_MS` (35s) fail-open safety net, or
/// 4. Immediate bypass on an explicit manual HMI tap / new-peer BT probe.
#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
struct HmiStartupGate {
    flag_path: std::path::PathBuf,
    started_ms: u64,
    settings_seen_at: Option<u64>,
    ready: bool,
    logged_wait: bool,
}

#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
impl HmiStartupGate {
    fn new(flag_path: std::path::PathBuf, started_ms: u64) -> Self {
        Self {
            flag_path,
            started_ms,
            settings_seen_at: None,
            ready: false,
            logged_wait: false,
        }
    }

    fn mark_ready(&mut self, reason: &str) {
        if !self.ready {
            self.ready = true;
            crate::wlog!("[wireless-bt] HMI ready ({reason}); cold-boot connect enabled");
        }
    }

    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    fn is_waiting(&mut self, now_ms: u64) -> bool {
        self.is_waiting_with(now_ms, settings_client::is_hmi_connected())
    }

    #[cfg(test)]
    fn is_waiting(&mut self, now_ms: u64) -> bool {
        self.is_waiting_with(now_ms, false)
    }

    fn is_waiting_with(&mut self, now_ms: u64, settings_connected: bool) -> bool {
        if self.ready {
            return false;
        }
        if self.flag_path.exists() {
            self.ready = true;
            crate::wlog!("[wireless-bt] HMI startupFinishedFlag seen; cold-boot connect enabled");
            return false;
        }
        if settings_connected {
            let seen_at = *self.settings_seen_at.get_or_insert(now_ms);
            if now_ms >= seen_at.saturating_add(HMI_SETTINGS_SETTLE_MS) {
                self.ready = true;
                crate::wlog!(
                    "[wireless-bt] Java HMI settings connected (+{}s settle); cold-boot connect enabled",
                    HMI_SETTINGS_SETTLE_MS / 1000
                );
                return false;
            }
        }
        if now_ms >= self.started_ms.saturating_add(HMI_WAIT_FALLBACK_MS) {
            self.ready = true;
            crate::wlog!("[wireless-bt] HMI wait fallback elapsed (35s); proceeding with reconnect");
            return false;
        }
        if !self.logged_wait {
            self.logged_wait = true;
            crate::wlog!("[wireless-bt] deferring cold-boot connect until HMI/TerminalMode ready");
        }
        true
    }
}

/// Optional cold-boot gate when "Car Wi-Fi Internet" (`wifi_internet=1`) is enabled.
/// Defers automatic CarPlay connect until eSIM/SIM brings up DHCP Option 3
/// (`!/tmp/dhcp.opts` + `ppp*_connected`/`uselocalnet`, with our pre-WAN
/// `/tmp/dhcp2.opts` guard released) AND `wifi_ie` applies `0x8032`
/// (after any pre-uplink `sta_deauth`), or fails open on `0x8022` after:
/// - `UPLINK_WAIT_NO_MODEM_FALLBACK_MS` (45s) when `/tmp/dhcp.opts` is still present and
///   `ecm1` is down (no SIM / underground garage / WLAN data disabled), or
/// - `fallback_ms` (125s) when WLAN router is enabled (`!dhcp.opts`) or `ecm1` is `IFF_UP`
///   (covers real ~93-100s dual-APN eSIM cold-boot activation with margin).
#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
struct UplinkStartupGate {
    dhcp_opts_path: std::path::PathBuf,
    dhcp2_opts_path: std::path::PathBuf,
    ppp1_path: std::path::PathBuf,
    ppp2_path: std::path::PathBuf,
    uselocalnet_path: std::path::PathBuf,
    started_ms: u64,
    fallback_ms: u64,
    cached_ecm1_up: bool,
    next_ecm1_poll_ms: u64,
    ready: bool,
    logged_wait: bool,
}

#[cfg(any(test, all(target_os = "nto", not(feature = "native-api-lab"))))]
impl UplinkStartupGate {
    fn new(
        dhcp_opts_path: std::path::PathBuf,
        dhcp2_opts_path: std::path::PathBuf,
        ppp1_path: std::path::PathBuf,
        ppp2_path: std::path::PathBuf,
        uselocalnet_path: std::path::PathBuf,
        started_ms: u64,
        fallback_ms: u64,
    ) -> Self {
        Self {
            dhcp_opts_path,
            dhcp2_opts_path,
            ppp1_path,
            ppp2_path,
            uselocalnet_path,
            started_ms,
            fallback_ms,
            cached_ecm1_up: false,
            next_ecm1_poll_ms: 0,
            ready: false,
            logged_wait: false,
        }
    }

    fn mark_ready(&mut self, reason: &str) {
        if !self.ready {
            self.ready = true;
            crate::wlog!("[wireless-bt] car uplink wait bypassed ({reason})");
        }
    }

    fn poll_ecm1_up(&mut self, now_ms: u64, query: impl FnOnce() -> bool) -> bool {
        if now_ms >= self.next_ecm1_poll_ms {
            self.cached_ecm1_up = query();
            self.next_ecm1_poll_ms = now_ms.saturating_add(UPLINK_ECM1_POLL_INTERVAL_MS);
        }
        self.cached_ecm1_up
    }

    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    fn is_waiting(&mut self, now_ms: u64) -> bool {
        if self.ready {
            return false;
        }
        let want_internet = wifi_ie::current_wifi_internet_setting();
        if !want_internet {
            return self.is_waiting_detailed(now_ms, false, false, false);
        }
        let ecm1_up = self.poll_ecm1_up(now_ms, wifi_ie::is_ecm1_up);
        self.is_waiting_detailed(
            now_ms,
            want_internet,
            wifi_ie::is_internet_ie_applied(),
            ecm1_up,
        )
    }

    #[cfg(test)]
    fn is_waiting_with(&mut self, now_ms: u64, want_internet: bool, ie_applied: bool) -> bool {
        self.is_waiting_detailed(now_ms, want_internet, ie_applied, false)
    }

    fn is_waiting_detailed(
        &mut self,
        now_ms: u64,
        want_internet: bool,
        ie_applied: bool,
        ecm1_up: bool,
    ) -> bool {
        if self.ready {
            return false;
        }
        if !want_internet {
            if now_ms >= self.started_ms.saturating_add(self.fallback_ms) {
                self.ready = true;
            }
            return false;
        }
        let uplink_ready = wifi_ie::is_uplink_ready_for_dual_ecm_with_guard(
            &self.dhcp_opts_path,
            &self.dhcp2_opts_path,
            &self.ppp1_path,
            &self.ppp2_path,
            &self.uselocalnet_path,
            ecm1_up,
        );
        if uplink_ready && ie_applied {
            self.ready = true;
            crate::wlog!("[wireless-bt] car uplink + 0x8032 ready; cold-boot connect enabled");
            return false;
        }
        let modem_active = !self.dhcp_opts_path.exists() || ecm1_up;
        let effective_fallback = if modem_active {
            self.fallback_ms
        } else {
            self.fallback_ms.min(UPLINK_WAIT_NO_MODEM_FALLBACK_MS)
        };
        if now_ms >= self.started_ms.saturating_add(effective_fallback) {
            self.ready = true;
            crate::wlog!(
                "[wireless-bt] car uplink wait timed out ({}s, {}); proceeding on 0x8022",
                effective_fallback / 1000,
                if modem_active { "modem active" } else { "no WAN router" }
            );
            return false;
        }
        if !self.logged_wait {
            self.logged_wait = true;
            crate::wlog!(
                "[wireless-bt] deferring cold-boot connect until car uplink (eSIM/SIM DHCP router) is ready"
            );
        }
        true
    }
}

#[allow(clippy::too_many_arguments)]
fn step_control<
    A: control::AuthProvider,
    #[cfg(any(test, target_os = "nto"))] O: carplay_control::ConnectorOps,
>(
    link: &mut BridgeLink,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
    machine: &mut Option<control::ControlMachine<A>>,
    csm_reader: &mut control::CsmReader,
    current_peer: &mut Option<receiver_control::PeerIdentity>,
    receiver: &receiver_control::ReceiverWorker,
    pending_starts: &mut VecDeque<(u32, Vec<u8>)>,
    now_ms: u64,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    bt_runtime: &mut recovery::BtRuntimeState,
    cached_rfcomm_id: &mut CachedRfcommId,
    pending_connects: &mut PendingConnectSlots,
    waiting_for_bss: bool,
    waiting_for_hmi: bool,
    policy_path: &std::path::Path,
    #[cfg(any(test, target_os = "nto"))] config: &control::Config,
    #[cfg(any(test, target_os = "nto"))] connector: &mut carplay_control::ConnectorSlot<O>,
) -> io::Result<()> {
    let replies = drain_control(link, machine, csm_reader, now_ms)?;
    if machine.as_mut().is_some_and(|m| m.take_wireless_refused()) {
        if let Some(peer) = current_peer.as_ref() {
            if bt_runtime.add_fallback(&peer.key) {
                crate::wlog!(
                    "[wireless-bt] iOS declined Wireless CarPlay (0x4300 available=false); unblocked BT fallback for {}",
                    peer.key
                );
            }
        }
    }
    let tunnel_active = tunnel.generation().is_some();
    publish_peer_name(
        machine,
        current_peer,
        receiver,
        link.generation(),
        recovery,
        lost_link,
        tunnel_active,
        cached_rfcomm_id,
        policy_path,
    )?;
    let defer_rfcomm = lost_link.owns_receiver()
        || lost_link.blocks_rfcomm_peer(current_peer.as_ref().map(|p| p.key.as_str()))
        || tunnel_active
        || receiver.is_media_active()
        || waiting_for_bss
        || waiting_for_hmi;
    let restored = machine.as_mut().is_some_and(|m| m.take_wireless_restored());
    let mut accepted_replies = Vec::new();
    for reply in replies {
        if let Some(g) = link.generation() {
            if defer_rfcomm {
                recovery.defer_offer(g, reply);
            } else if recovery.offer(g, reply.clone()) {
                accepted_replies.push(reply);
            }
            if restored {
                recovery.resume_after_end(g, now_ms);
            }
        }
    }
    if !accepted_replies.is_empty() {
        // Accepted RFCOMM offer supersedes any in-flight synthetic DNS-SD probe.
        recovery.probe_cancelled();
        lost_link.cancel_probe();
        lost_link.clear_active();
        pending_connects.clear_synthetic();
        #[cfg(any(test, target_os = "nto"))]
        connector.reset();
        // Set peer BEFORE installing cached RFCOMM identification so the worker
        // never retries B's identification against an outgoing peer binding.
        receiver.set_peer(current_peer.clone())?;
        if let Some(gen_id) = link.generation() {
            cached_rfcomm_id.flush(gen_id, current_peer.as_ref(), receiver)?;
        }
    }
    schedule_receiver_starts(link, current_peer.as_ref(), receiver, pending_starts, accepted_replies)?;
    let action = complete_receiver_starts(
        link,
        tunnel,
        current_peer.as_ref(),
        receiver,
        pending_starts,
        now_ms,
        recovery,
        lost_link,
        cached_rfcomm_id,
    )?;
    if action.rfcomm_started {
        if let Some(peer) = current_peer.as_ref() {
            lost_link.remember(peer.clone());
            pending_connects.clear_synthetic();
            if let Some(generation) = link.generation() {
                let mut dispatched = false;
                #[cfg(any(test, target_os = "nto"))]
                if !waiting_for_bss {
                    recovery.probe_cancelled();
                    lost_link.cancel_probe();
                    connector.start(config.clone(), peer.key.clone(), generation);
                    dispatched = true;
                }
                #[cfg(not(any(test, target_os = "nto")))]
                if !waiting_for_bss {
                    dispatched = true;
                }
                pending_connects.set_rfcomm(generation, peer.key.clone(), dispatched);
            }
        }
    }
    if let Some((generation, peer_key)) = action.synthetic_connect {
        let mut dispatched = false;
        #[cfg(any(test, target_os = "nto"))]
        if !waiting_for_bss {
            recovery.probe_cancelled();
            connector.start(config.clone(), peer_key.clone(), generation);
            dispatched = true;
        }
        #[cfg(not(any(test, target_os = "nto")))]
        if !waiting_for_bss {
            dispatched = true;
        }
        pending_connects.set_synthetic(generation, peer_key, dispatched);
    }
    Ok(())
}

/// What the link loop must ask of the receiver after a recovery event.
#[derive(Debug, PartialEq, Eq)]
#[cfg_attr(not(any(test, target_os = "nto")), allow(dead_code))]
enum RecoveryAction {
    Nothing,
    /// Re-admit the authenticated RFCOMM generation with its gated reply.
    RfcommStart(u32, Vec<u8>),
    /// Ask SI to admit the reachable peer that has no RFCOMM link.
    SyntheticStart(u32, String, String),
}

/// Route one terminal probe result into the ledger that launched it. A
/// failure always clears the in-flight marker: the bounded lost-link ledger
/// re-arms its next attempt, the RFCOMM ledger retries after a pause.
#[cfg(any(test, target_os = "nto"))]
fn apply_probe_outcome_with_peer(
    outcome: carplay_control::ProbeOutcome,
    matched_peer: Option<&str>,
    rfcomm_present: bool,
    available: bool,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    now_ms: u64,
) -> RecoveryAction {
    use carplay_control::ProbeOutcome;
    let generation = match outcome {
        ProbeOutcome::Reachable(generation) | ProbeOutcome::Failed(generation) => generation,
    };
    let use_rfcomm = rfcomm_present && !(lost_link.is_synthetic(generation) && lost_link.is_busy());
    match (outcome, use_rfcomm) {
        (ProbeOutcome::Reachable(generation), true) => recovery
            .reachable(generation, available)
            .map_or(RecoveryAction::Nothing, |reply| {
                RecoveryAction::RfcommStart(generation, reply)
            }),
        (ProbeOutcome::Failed(generation), true) => {
            recovery.probe_failed(generation, now_ms);
            RecoveryAction::Nothing
        }
        (ProbeOutcome::Reachable(generation), false) => lost_link
            .probe_reachable_peer(generation, matched_peer, now_ms)
            .map_or(RecoveryAction::Nothing, |peer| {
                crate::wlog!(
                    "[wireless-recovery] reachable peer {} without RFCOMM; requesting SI admission",
                    peer.key
                );
                RecoveryAction::SyntheticStart(generation, peer.key, peer.name)
            }),
        (ProbeOutcome::Failed(generation), false) => {
            lost_link.probe_failed_at(generation, false, now_ms);
            let (attempts, limit) = lost_link.attempts();
            crate::wlog!(
                "[wireless-recovery] probe generation {generation:#x} failed (attempt {attempts}/{limit}{})",
                if attempts >= limit { ", entering passive uap0 watch" } else { "" }
            );
            RecoveryAction::Nothing
        }
    }
}

#[cfg(any(test, target_os = "nto"))]
#[cfg_attr(target_os = "nto", allow(dead_code))]
fn apply_probe_outcome(
    outcome: carplay_control::ProbeOutcome,
    rfcomm_present: bool,
    available: bool,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    now_ms: u64,
) -> RecoveryAction {
    apply_probe_outcome_with_peer(
        outcome,
        None,
        rfcomm_present,
        available,
        recovery,
        lost_link,
        now_ms,
    )
}

/// Handle receiver phase transitions when no RFCOMM link is open.
/// Suppresses wireless DNS-SD probing while wired USB CarPlay owns SI
/// (Workstream A), deferring recovery until SI reports wired release.
#[cfg_attr(not(test), allow(dead_code))]
fn handle_phase_without_rfcomm(
    phase: receiver_control::ReceiverPhase,
    wired_active: bool,
    lost_link: &mut recovery::LostLinkRecovery,
    now_ms: u64,
) -> bool {
    handle_phase_without_rfcomm_detail(phase, wired_active, lost_link, now_ms, false).0
}

fn handle_phase_without_rfcomm_detail(
    phase: receiver_control::ReceiverPhase,
    wired_active: bool,
    lost_link: &mut recovery::LostLinkRecovery,
    now_ms: u64,
    synthetic: bool,
) -> (bool, bool) {
    match phase {
        receiver_control::ReceiverPhase::Connecting
        | receiver_control::ReceiverPhase::Streaming => {
            lost_link.cancel_probe();
            (true, false)
        }
        receiver_control::ReceiverPhase::Waiting => {
            /* Keep both an in-flight synthetic START (lost_link.starting) and an in-flight
             * /ctrl-int/1/connect alive while the receiver is Waiting for AirPlay media! */
            (false, false)
        }
        receiver_control::ReceiverPhase::Ended
        | receiver_control::ReceiverPhase::Restarted => {
            if wired_active {
                lost_link.cancel_probe();
                crate::wlog!(
                    "[wireless-recovery] wired CarPlay active after {phase:?}; deferring wireless recovery until wired release"
                );
                (true, false)
            } else {
                let armed = if synthetic {
                    lost_link.arm_after_synthetic_end(now_ms)
                } else {
                    lost_link.arm_after_media_end(now_ms)
                };
                if armed {
                    crate::wlog!(
                        "[wireless-recovery] RFCOMM absent after {phase:?}; armed bounded DNS-SD recovery"
                    );
                }
                (true, armed)
            }
        }
        _ => (false, false),
    }
}

/// SI finished releasing a wired CarPlay session. A live authenticated RFCOMM
/// link takes precedence and is re-admitted directly; otherwise arm the
/// bounded multi-peer search, if SI's policy still allows automatic connects.
fn apply_wired_release(
    release: u32,
    rfcomm: Option<u32>,
    available: bool,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    policy_path: &std::path::Path,
    now_ms: u64,
) -> RecoveryAction {
    if let Some(generation) = rfcomm {
        if let Some(reply) = recovery.wired_released(generation, available) {
            crate::wlog!(
                "[wireless-recovery] wired release #{release}: re-admitting RFCOMM generation {generation}"
            );
            return RecoveryAction::RfcommStart(generation, reply);
        }
        if recovery.is_session_active() || recovery.is_denied() {
            crate::wlog!(
                "[wireless-recovery] wired release #{release}: RFCOMM generation {generation} active or denied; ignoring"
            );
            return RecoveryAction::Nothing;
        }
        crate::wlog!(
            "[wireless-recovery] wired release #{release}: RFCOMM generation {generation} has no pending start; falling back to DNS-SD recovery"
        );
    }
    let peers = recovery::wired_release_peers(policy_path, lost_link.peer());
    if !peers.is_empty() {
        let primary = peers[0].key.clone();
        let count = peers.len();
        if lost_link.arm_wired_release_peers(peers, now_ms) {
            crate::wlog!(
                "[wireless-recovery] wired release #{release}: no RFCOMM; armed bounded DNS-SD recovery ({count} peer(s), primary {primary})"
            );
        } else {
            crate::wlog!(
                "[wireless-recovery] wired release #{release}: SI admission already in flight"
            );
        }
    } else {
        crate::wlog!(
            "[wireless-recovery] wired release #{release}: no eligible peer (policy or no known phone)"
        );
    }
    RecoveryAction::Nothing
}

/// User explicitly tapped a wireless phone in Audi Smartphone Interface while
/// idle. Re-admit a live RFCOMM link immediately, or arm an immediate 0 ms
/// DNS-SD probe for all known wireless peers (even if `auto=0` or `watching`).
#[cfg_attr(not(test), allow(dead_code))]
fn apply_manual_connect(
    seq: u32,
    rfcomm: Option<u32>,
    available: bool,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    policy_path: &std::path::Path,
    now_ms: u64,
) -> RecoveryAction {
    apply_manual_connect_detail(
        seq,
        rfcomm,
        None,
        available,
        recovery,
        lost_link,
        policy_path,
        None,
        now_ms,
    )
    .0
}

#[allow(clippy::too_many_arguments)]
fn prepare_manual_connect_bt(
    seq: u32,
    rfcomm_generation: Option<u32>,
    preferred_key: Option<&str>,
    lost_link: &recovery::LostLinkRecovery,
    bt_runtime: &mut recovery::BtRuntimeState,
    bt_reconnect: &mut bt_reconnect::BtReconnect,
    policy_path: &std::path::Path,
    now_ms: u64,
) -> Option<BridgeFrame> {
    if let Some(key) = preferred_key {
        if bt_runtime.clear_fallback(key) {
            crate::wlog!(
                "[wireless-bt] manual connect #{seq}: cleared bt_fallback for tapped peer {key}"
            );
        }
    } else if bt_runtime.clear_all_fallback() {
        crate::wlog!("[wireless-bt] manual connect #{seq}: cleared bt_fallback for manual tap");
    }
    if rfcomm_generation.is_some() {
        return None;
    }
    let preferred_sdk = preferred_key
        .and_then(bt_reconnect::sdk_address)
        .or_else(|| {
            recovery::manual_connect_peers(policy_path, lost_link.peer(), None)
                .into_iter()
                .filter_map(|p| bt_reconnect::sdk_address(&p.key))
                .next()
        });
    bt_reconnect.trigger_manual(now_ms, preferred_sdk, policy_path)
}

#[allow(clippy::too_many_arguments)]
fn apply_wake_signal(
    rfcomm_generation: Option<u32>,
    tunnel_active: bool,
    wired_active: bool,
    media_active: bool,
    waiting_for_bss: bool,
    lost_link: &mut recovery::LostLinkRecovery,
    bt_runtime: &mut recovery::BtRuntimeState,
    bt_reconnect: &mut bt_reconnect::BtReconnect,
    policy_path: &std::path::Path,
    now_ms: u64,
) {
    if wired_active || media_active || lost_link.owns_receiver() || tunnel_active {
        return;
    }
    if bt_runtime.clear_all_fallback() {
        crate::wlog!("[wireless-bt] wake signal: cleared bt_fallback");
    }
    bt_reconnect.arm(now_ms);
    if rfcomm_generation.is_none()
        && !waiting_for_bss
        && !lost_link.is_busy()
        && !lost_link.has_manual_priority()
    {
        let peers = recovery::read_eligible_peers(policy_path);
        if !peers.is_empty() {
            lost_link.arm_cold_start_peers(peers, now_ms);
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn apply_manual_connect_detail(
    seq: u32,
    rfcomm: Option<u32>,
    rfcomm_peer_key: Option<&str>,
    available: bool,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    policy_path: &std::path::Path,
    preferred_key: Option<&str>,
    now_ms: u64,
) -> (RecoveryAction, bool) {
    if lost_link.owns_receiver() {
        crate::wlog!(
            "[wireless-recovery] manual connect #{seq}: synthetic receiver already owns session; ignoring"
        );
        return (RecoveryAction::Nothing, false);
    }
    let rfcomm_matches_target = preferred_key.is_none_or(|target| rfcomm_peer_key == Some(target));
    if let Some(generation) = rfcomm {
        if rfcomm_matches_target {
            if let Some(reply) = recovery.manual_connect(generation, available) {
                crate::wlog!(
                    "[wireless-recovery] manual connect #{seq}: re-admitting RFCOMM generation {generation}"
                );
                return (RecoveryAction::RfcommStart(generation, reply), false);
            }
            if recovery.is_session_active() {
                crate::wlog!(
                    "[wireless-recovery] manual connect #{seq}: RFCOMM generation {generation} already active"
                );
                return (RecoveryAction::Nothing, false);
            }
            crate::wlog!(
                "[wireless-recovery] manual connect #{seq}: RFCOMM generation {generation} has no CarPlay session; falling back to DNS-SD probe"
            );
        } else {
            crate::wlog!(
                "[wireless-recovery] manual connect #{seq}: tapped peer {:?} differs from RFCOMM peer {:?}; probing tapped peer via DNS-SD",
                preferred_key, rfcomm_peer_key
            );
        }
    }
    let peers = recovery::manual_connect_peers(policy_path, lost_link.peer(), preferred_key);
    if !peers.is_empty() {
        let primary = peers[0].key.clone();
        let count = peers.len();
        if lost_link.arm_manual_connect_peers(peers, now_ms) {
            crate::wlog!(
                "[wireless-recovery] manual connect #{seq}: armed immediate DNS-SD probe ({count} peer(s), primary {primary})"
            );
            return (RecoveryAction::Nothing, true);
        } else {
            crate::wlog!(
                "[wireless-recovery] manual connect #{seq}: SI admission already in flight"
            );
        }
    } else {
        crate::wlog!(
            "[wireless-recovery] manual connect #{seq}: no eligible peer (wireless disabled or no known phone)"
        );
    }
    (RecoveryAction::Nothing, false)
}

fn run_recovery_action(
    action: RecoveryAction,
    current_peer: Option<&receiver_control::PeerIdentity>,
    receiver: &receiver_control::ReceiverWorker,
    pending_starts: &mut VecDeque<(u32, Vec<u8>)>,
    lost_link: &mut recovery::LostLinkRecovery,
    cached_rfcomm_id: &mut CachedRfcommId,
    pending_connects: &mut PendingConnectSlots,
) -> io::Result<()> {
    match action {
        RecoveryAction::Nothing => {}
        RecoveryAction::RfcommStart(generation, reply) => {
            lost_link.clear_active();
            lost_link.cancel_probe();
            pending_connects.clear_synthetic();
            receiver.set_peer(current_peer.cloned())?;
            cached_rfcomm_id.flush(generation, current_peer, receiver)?;
            receiver.start(generation)?;
            pending_starts.push_back((generation, reply));
        }
        RecoveryAction::SyntheticStart(generation, key, name) => {
            if current_peer.is_none_or(|p| p.key != key) {
                receiver.clear_rfcomm_identification()?;
                cached_rfcomm_id.mark_uninstalled();
            }
            receiver.set_peer(Some(receiver_control::PeerIdentity { key, name }))?;
            receiver.start(generation)?;
        }
    }
    Ok(())
}

pub fn serve_stream<
    S: Read + Write,
    A: control::AuthProvider,
    R: receiver_control::ReceiverControl + Send + 'static,
>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    auth_factory: impl FnMut() -> A,
    receiver_control: R,
) -> io::Result<()> {
    let receiver = receiver_control::ReceiverWorker::new(receiver_control);
    serve_stream_with_receiver(stream, time_ms, config, auth_factory, &receiver)
}

/// Daemon-lifetime worker: RFCOMM/TCP loss must not drop an active IP media
/// heartbeat. The caller resets bootstrap ownership when a stream ends.
pub fn serve_stream_with_receiver<S: Read + Write, A: control::AuthProvider>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    auth_factory: impl FnMut() -> A,
    receiver: &receiver_control::ReceiverWorker,
) -> io::Result<()> {
    serve_stream_with_receiver_and_tunnel(stream, time_ms, config, auth_factory, receiver, None)
}

pub fn serve_stream_with_receiver_and_tunnel<S: Read + Write, A: control::AuthProvider>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    auth_factory: impl FnMut() -> A,
    receiver: &receiver_control::ReceiverWorker,
    tunnel_listener: Option<&std::net::TcpListener>,
) -> io::Result<()> {
    let mut tunnel = iap_tunnel::TunnelServer::<A>::default();
    serve_stream_with_tunnel_server(
        stream,
        time_ms,
        config,
        auth_factory,
        receiver,
        tunnel_listener,
        &mut tunnel,
    )
}

/// Daemon-lifetime Wi-Fi iAPChannel tunnel survives graft EOF/reconnects.
pub fn serve_stream_with_tunnel_server<S: Read + Write, A: control::AuthProvider>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    auth_factory: impl FnMut() -> A,
    receiver: &receiver_control::ReceiverWorker,
    tunnel_listener: Option<&std::net::TcpListener>,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
) -> io::Result<()> {
    serve_stream_with_tunnel_and_bss(
        stream,
        time_ms,
        config,
        auth_factory,
        receiver,
        tunnel_listener,
        tunnel,
        None,
    )
}

/// Guards an open RFCOMM generation that has not yet completed iAP2 link
/// negotiation, identification, and MFi authentication. Without a bound here, a
/// cold-boot RFCOMM link that stays silent before `Phase::Authenticated` holds
/// `link.generation().is_some()` indefinitely, locking out both `bt_reconnect`
/// redials and `lost_link` DNS-SD probes until the user toggles Bluetooth.
const RFCOMM_HANDSHAKE_TIMEOUT_MS: u64 = 18_000;
const RFCOMM_HANDSHAKE_RETRY_DELAY_MS: u64 = 1_500;
// Allow the graft's 5s event-4 deadline to run before retiring the daemon's
// generation locally (also bounds the wait with older grafts).
const RFCOMM_DISCONNECT_ACK_TIMEOUT_MS: u64 = 7_000;
const MAX_CONSECUTIVE_HANDSHAKE_STALLS: u8 = 3;

#[derive(Default)]
struct RfcommHandshakeWatchdog {
    pending: Option<(u32, u64)>,
    disconnect_requested: Option<(u32, u64)>,
    stalled_peer: Option<String>,
    consecutive_stalls: u8,
}

impl RfcommHandshakeWatchdog {
    fn on_generation(&mut self, generation: Option<u32>, now_ms: u64) {
        self.pending = generation.map(|g| (g, now_ms));
        self.disconnect_requested = None;
    }

    fn mark_authenticated(&mut self, generation: u32) {
        if self.pending.is_some_and(|(g, _)| g == generation) {
            self.pending = None;
            self.reset_stalls();
        }
    }

    fn reset_stalls(&mut self) {
        self.stalled_peer = None;
        self.consecutive_stalls = 0;
    }

    fn is_timed_out(&self, generation: u32, now_ms: u64) -> bool {
        self.pending.is_some_and(|(g, started)| {
            g == generation && now_ms.saturating_sub(started) >= RFCOMM_HANDSHAKE_TIMEOUT_MS
        })
    }

    fn record_stall(&mut self, peer_key: Option<&str>) -> u8 {
        self.pending = None;
        match peer_key {
            Some(key) if self.stalled_peer.as_deref() == Some(key) => {
                self.consecutive_stalls = self.consecutive_stalls.saturating_add(1);
            }
            Some(key) => {
                self.stalled_peer = Some(key.to_string());
                self.consecutive_stalls = 1;
            }
            None => {
                self.stalled_peer = None;
                self.consecutive_stalls = self.consecutive_stalls.saturating_add(1);
            }
        }
        self.consecutive_stalls
    }
}

#[allow(clippy::too_many_arguments)]
fn handle_rfcomm_generation_change<S: Read + Write, A: control::AuthProvider>(
    stream: &mut S,
    now_ms: u64,
    old_generation: Option<u32>,
    peer: Option<receiver_control::PeerIdentity>,
    failed: bool,
    waiting_for_startup: bool,
    rfcomm_handshake: &mut RfcommHandshakeWatchdog,
    link: &mut BridgeLink,
    config: &control::Config,
    auth_factory: &mut impl FnMut() -> A,
    machine: &mut Option<control::ControlMachine<A>>,
    csm_reader: &mut control::CsmReader,
    current_peer: &mut Option<receiver_control::PeerIdentity>,
    pending_starts: &mut VecDeque<(u32, Vec<u8>)>,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    bt_runtime: &mut recovery::BtRuntimeState,
    bt_reconnect: &mut bt_reconnect::BtReconnect,
    policy_path: &std::path::Path,
    receiver: &receiver_control::ReceiverWorker,
    tunnel: &iap_tunnel::TunnelServer<A>,
    cached_rfcomm_id: &mut CachedRfcommId,
    pending_connects: &mut PendingConnectSlots,
    rfcomm_disconnect_sent: &mut Option<(u32, u64)>,
    #[cfg(any(test, target_os = "nto"))] connector: &mut carplay_control::ConnectorSlot<
        impl carplay_control::ConnectorOps,
    >,
) -> io::Result<()> {
    let old_rfcomm_owned = old_generation.is_some()
        && (recovery.is_session_active() || !pending_starts.is_empty());
    let preserve_synthetic_receiver = lost_link.owns_receiver() && !old_rfcomm_owned;
    let preserve_synthetic_probe = !old_rfcomm_owned
        && if link.generation().is_some() {
            // Live RFCOMM connected: only keep a synthetic probe alive if the user
            // explicitly tapped a different phone on the HMI. Background cold-start
            // probes yield immediately so they cannot steal SI admission mid-handshake.
            lost_link.blocks_rfcomm_peer(peer.as_ref().map(|p| p.key.as_str()))
        } else {
            // RFCOMM dropped: keep any in-flight synthetic probe or manual tap alive.
            lost_link.is_busy() || lost_link.has_manual_priority()
        };
    let authenticated = machine.as_ref().is_some_and(|m| m.phase() == control::Phase::Authenticated);
    let stalled = failed && !authenticated;
    let awaiting_media = failed && recovery.is_session_active()
        && !tunnel.is_authenticated() && !receiver.is_streaming();
    if authenticated && let Some(generation) = old_generation {
        rfcomm_handshake.mark_authenticated(generation);
    }
    rfcomm_handshake.on_generation(link.generation(), now_ms);
    cached_rfcomm_id.clear();
    pending_connects.clear_rfcomm();
    *rfcomm_disconnect_sent = None;
    recovery.reset(link.generation());
    if link.generation().is_some() {
        if !preserve_synthetic_receiver && !preserve_synthetic_probe {
            lost_link.cancel_probe();
        }
        bt_reconnect.connected();
    } else {
        let stalls = if stalled {
            rfcomm_handshake.record_stall(current_peer.as_ref().map(|p| p.key.as_str()))
        } else {
            0
        };
        let retry_exhausted = stalls > MAX_CONSECUTIVE_HANDSHAKE_STALLS;
        if !preserve_synthetic_receiver && (retry_exhausted || awaiting_media)
            && let Some(peer) = current_peer.as_ref()
            && bt_runtime.add_fallback(&peer.key)
        {
            crate::wlog!("[wireless-bt] RFCOMM failure released BT fallback for {} (pre-auth stalls={stalls})", peer.key);
        }
        let lost_peer = current_peer
            .as_ref()
            .and_then(|p: &receiver_control::PeerIdentity| bt_reconnect::sdk_address(&p.key));
        if retry_exhausted && let Some(peer) = lost_peer {
            bt_reconnect.suppress_stalled_peer(peer);
        }
        if !preserve_synthetic_receiver
            && !tunnel.is_authenticated()
            && !receiver.is_media_active()
            && !retry_exhausted
        {
            let cancel = if failed {
                bt_reconnect.trigger_after(now_ms, RFCOMM_HANDSHAKE_RETRY_DELAY_MS, lost_peer, policy_path)
            } else {
                bt_reconnect.trigger(now_ms, lost_peer, policy_path)
            };
            if let Some(cancel) = cancel {
                stream.write_all(&cancel.encode()?)?;
            }
        }
    }
    *current_peer = peer;
    bt_runtime.set_rfcomm_active(current_peer.as_ref().map(|p| p.key.as_str()));
    pending_starts.clear();
    if !preserve_synthetic_receiver && !preserve_synthetic_probe {
        receiver.reset()?;
        receiver.set_peer(current_peer.clone())?;
        lost_link.cancel_probe();
        #[cfg(any(test, target_os = "nto"))]
        connector.reset();
    } else {
        receiver.clear_rfcomm_identification()?;
        if !preserve_synthetic_receiver {
            #[cfg(any(test, target_os = "nto"))]
            if let Some(old_gen) = old_generation {
                connector.reset_if_generation(old_gen);
            }
        }
    }
    *machine = link
        .generation()
        .map(|_| control::ControlMachine::new(config.clone(), auth_factory()));
    *csm_reader = control::CsmReader::default();
    if stalled && !waiting_for_startup
        && !receiver.is_wired_active() && !receiver.is_media_active()
        && tunnel.generation().is_none()
        && !lost_link.owns_receiver() && !lost_link.is_busy() && !lost_link.has_manual_priority()
    {
        lost_link.arm_cold_start_peers(recovery::read_eligible_peers(policy_path), now_ms);
    }
    Ok(())
}

/// Drive the `btstack` graft bridge loop, handling Wi-Fi CarPlay tunnel state,
/// BSS readiness, and recovery.
#[allow(clippy::too_many_arguments)]
pub fn serve_stream_with_tunnel_and_bss<S: Read + Write, A: control::AuthProvider>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    auth_factory: impl FnMut() -> A,
    receiver: &receiver_control::ReceiverWorker,
    tunnel_listener: Option<&std::net::TcpListener>,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
    bss_ready: Option<&std::sync::atomic::AtomicBool>,
) -> io::Result<()> {
    #[cfg(target_os = "nto")]
    let connector = carplay_control::ConnectorSlot::default();
    #[cfg(all(test, not(target_os = "nto")))]
    let connector = carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default());
    let policy_path = std::path::PathBuf::from(
        std::env::var("CARPLAY_SI_POLICY_PATH")
            .unwrap_or_else(|_| "/mnt/persist/carplay/wireless_policy.conf".into()),
    );
    serve_stream_inner(
        stream,
        time_ms,
        config,
        auth_factory,
        receiver,
        tunnel_listener,
        tunnel,
        bss_ready,
        policy_path,
        #[cfg(any(test, target_os = "nto"))]
        connector,
    )
}

const RFCOMM_DISCONNECT_RETRY_MS: u64 = 5_000;
/// How long AirPlay streams before the phone's RFCOMM link is dropped. The iPhone starts the
/// music around the moment streaming begins, and in a car it once paused itself half a second
/// after the link was dropped (a suspicion, not proven). Later than the hook's
/// `IAP_DISABLE_BT_HOLD_MS`, so that a log tells the two apart.
#[cfg(not(test))]
const RFCOMM_DISCONNECT_HOLD_MS: u64 = 12_000;
#[cfg(test)]
const RFCOMM_DISCONNECT_HOLD_MS: u64 = 300;

/// Starts or keeps the hold for `generation`; true once it is over. A gap in `ready` restarts it.
fn rfcomm_hold_over(
    hold: &mut Option<(u32, u64)>,
    ready: bool,
    generation: u32,
    now_ms: u64,
) -> bool {
    if !ready {
        *hold = None;
        return false;
    }
    match *hold {
        Some((held_gen, since)) if held_gen == generation => {
            now_ms.saturating_sub(since) >= RFCOMM_DISCONNECT_HOLD_MS
        }
        _ => {
            crate::wlog!(
                "[bridge] holding BT RFCOMM gen={generation} for {RFCOMM_DISCONNECT_HOLD_MS} ms while the music starts"
            );
            *hold = Some((generation, now_ms));
            false
        }
    }
}

fn rfcomm_disconnect_due(sent: Option<(u32, u64)>, generation: u32, now_ms: u64) -> bool {
    match sent {
        None => true,
        Some((sent_gen, sent_at)) => {
            sent_gen != generation || now_ms.saturating_sub(sent_at) >= RFCOMM_DISCONNECT_RETRY_MS
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn serve_stream_inner<
    S: Read + Write,
    A: control::AuthProvider,
    #[cfg(any(test, target_os = "nto"))] O: carplay_control::ConnectorOps,
>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    auth_factory: impl FnMut() -> A,
    receiver: &receiver_control::ReceiverWorker,
    tunnel_listener: Option<&std::net::TcpListener>,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
    bss_ready: Option<&std::sync::atomic::AtomicBool>,
    policy_path: std::path::PathBuf,
    #[cfg(any(test, target_os = "nto"))] connector: carplay_control::ConnectorSlot<O>,
) -> io::Result<()> {
    serve_stream_inner_with_runtime(
        stream, time_ms, config, auth_factory, receiver, tunnel_listener, tunnel,
        bss_ready, policy_path, recovery::BtRuntimeState::from_env(),
        #[cfg(any(test, target_os = "nto"))]
        connector,
    )
}

#[allow(clippy::too_many_arguments)]
fn serve_stream_inner_with_runtime<
    S: Read + Write,
    A: control::AuthProvider,
    #[cfg(any(test, target_os = "nto"))] O: carplay_control::ConnectorOps,
>(
    stream: &mut S,
    time_ms: impl Fn() -> u64,
    config: &control::Config,
    mut auth_factory: impl FnMut() -> A,
    receiver: &receiver_control::ReceiverWorker,
    tunnel_listener: Option<&std::net::TcpListener>,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
    bss_ready: Option<&std::sync::atomic::AtomicBool>,
    policy_path: std::path::PathBuf,
    mut bt_runtime: recovery::BtRuntimeState,
    #[cfg(any(test, target_os = "nto"))] mut connector: carplay_control::ConnectorSlot<O>,
) -> io::Result<()> {
    let mut decoder = FrameDecoder::default();
    let mut link = BridgeLink::default();
    let mut machine: Option<control::ControlMachine<A>> = None;
    let mut current_peer = None;
    let mut csm_reader = control::CsmReader::default();

    let mut pending_starts = VecDeque::new();
    let mut recovery = recovery::Recovery::default();
    let mut lost_link = recovery::LostLinkRecovery::default();
    let mut uap_watcher = uap_watch::UapWatcher::from_env();
    let mut bt_wake = uap_watch::BtWakeWatcher::new("/tmp/carplay_bt_wake".into());
    let mut bt_probe = uap_watch::BtWakeWatcher::new("/tmp/carplay_bt_probe".into());
    let mut pending_new_probe = PendingNewProbe::default();
    let mut bt_reconnect = bt_reconnect::BtReconnect::default();
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let mut hmi_gate = HmiStartupGate::new(
        std::path::PathBuf::from("/tmp/startupFinishedFlag"),
        time_ms(),
    );
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let mut uplink_gate = UplinkStartupGate::new(
        std::path::PathBuf::from(wifi_ie::CAR_DHCP_OPTS_PATH),
        std::path::PathBuf::from(wifi_ie::CAR_DHCP2_OPTS_PATH),
        std::path::PathBuf::from(wifi_ie::CAR_PPP_CONNECTED_PATH),
        std::path::PathBuf::from(wifi_ie::CAR_PPP2_CONNECTED_PATH),
        std::path::PathBuf::from(wifi_ie::CAR_USELOCALNET_PATH),
        0,
        UPLINK_WAIT_FALLBACK_MS,
    );
    let mut bss_gate = BssGate::new(bss_ready, receiver.is_standby());
    let mut cached_rfcomm_id = CachedRfcommId::default();
    let mut pending_connects = PendingConnectSlots::default();
    let mut rfcomm_disconnect_sent: Option<(u32, u64)> = None;
    let mut rfcomm_handshake = RfcommHandshakeWatchdog::default();
    let mut rfcomm_hold: Option<(u32, u64)> = None;
    let cold_peers = recovery::read_eligible_peers(&policy_path);
    if !cold_peers.is_empty() {
        lost_link.arm_cold_start_peers(cold_peers, time_ms());
    }
    // A release, manual tap, or in-flight START result/phase from a prior graft
    // socket is history; advance the session epoch so even a slow in-flight
    // Start(1) from the prior graft socket can never collide with a fresh gen 1.
    while receiver.try_wired_release().is_some() {}
    while receiver.try_manual_connect().is_some() {}
    while receiver.try_wake() {}
    receiver.begin_stream_session()?;
    let mut buf = [0u8; 4096];
    loop {
        let mut frames = match stream.read(&mut buf) {
            Ok(0) => {
                bt_runtime.set_rfcomm_active(None);
                return Ok(());
            }
            Ok(n) => decoder.feed(&buf[..n])?,
            Err(e) if matches!(e.kind(), io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted) => Vec::new(),
            Err(e) => {
                bt_runtime.set_rfcomm_active(None);
                return Err(e);
            }
        };
        if let Some((generation, requested)) = rfcomm_handshake.disconnect_requested
            && time_ms().saturating_sub(requested) >= RFCOMM_DISCONNECT_ACK_TIMEOUT_MS
        {
            // A real acknowledgement already in this read takes precedence.
            frames.push(BridgeFrame { kind: TYPE_DISCONNECTED, generation, data: Vec::new() });
        }
        for frame in frames {
            match frame.kind {
                TYPE_CONNECT_READY => {
                    bt_reconnect.ready(time_ms());
                    continue;
                }
                TYPE_CONNECT_REQUEST | TYPE_CONNECT_CANCEL => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "wrong bridge frame direction",
                    ));
                }
                _ => {}
            }
            let old_generation = link.generation();
            let awaiting_close = rfcomm_handshake.disconnect_requested
                .is_some_and(|(generation, _)| generation == frame.generation);
            if awaiting_close && frame.kind == TYPE_DATA {
                continue;
            }
            let failed = frame.kind == TYPE_TX_STALLED
                || (frame.kind == TYPE_DISCONNECTED && awaiting_close);
            let peer = if frame.kind == TYPE_CONNECTED && frame.data.len() == 6 {
                let mut p = receiver_control::PeerIdentity::from_sdk_address(
                    frame.data.as_slice().try_into().unwrap(),
                );
                if let Some(saved) = recovery::lookup_peer_name(&policy_path, &p.key) {
                    p.name = saved;
                }
                Some(p)
            } else {
                None
            };
            #[cfg(target_os = "nto")]
            match frame.kind {
                TYPE_CONNECTED => crate::wlog!(
                    "[bridge] RFCOMM connected gen={} peer={:?}",
                    frame.generation,
                    peer.as_ref().map(|p| p.key.as_str())
                ),
                TYPE_DISCONNECTED | TYPE_TX_STALLED => crate::wlog!(
                    "[bridge] RFCOMM disconnected gen={} failed={failed}",
                    frame.generation
                ),
                TYPE_DATA if frame.data == iap2_link::IAP2_MARKER => {
                    crate::wlog!("[bridge] iAP2 marker received from RFCOMM");
                }
                _ => {}
            }
            let waiting_for_bss_now = BssGate::is_waiting(bss_ready, receiver.is_standby());
            #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
            let waiting_for_hmi_now = {
                let gate_now = time_ms();
                hmi_gate.is_waiting(gate_now) || uplink_gate.is_waiting(gate_now)
            };
            #[cfg(not(all(target_os = "nto", not(feature = "native-api-lab"))))]
            let waiting_for_hmi_now = false;
            let gen_now_ms = time_ms();
            link.handle(frame, gen_now_ms);
            if link.generation() != old_generation {
                handle_rfcomm_generation_change(
                    stream,
                    gen_now_ms,
                    old_generation,
                    peer,
                    failed,
                    waiting_for_bss_now || waiting_for_hmi_now,
                    &mut rfcomm_handshake,
                    &mut link,
                    config,
                    &mut auth_factory,
                    &mut machine,
                    &mut csm_reader,
                    &mut current_peer,
                    &mut pending_starts,
                    &mut recovery,
                    &mut lost_link,
                    &mut bt_runtime,
                    &mut bt_reconnect,
                    &policy_path,
                    receiver,
                    tunnel,
                    &mut cached_rfcomm_id,
                    &mut pending_connects,
                    &mut rfcomm_disconnect_sent,
                    #[cfg(any(test, target_os = "nto"))]
                    &mut connector,
                )?;
            }
            step_control(
                &mut link,
                tunnel,
                &mut machine,
                &mut csm_reader,
                &mut current_peer,
                receiver,
                &mut pending_starts,
                time_ms(),
                &mut recovery,
                &mut lost_link,
                &mut bt_runtime,
                &mut cached_rfcomm_id,
                &mut pending_connects,
                waiting_for_bss_now,
                waiting_for_hmi_now,
                &policy_path,
                #[cfg(any(test, target_os = "nto"))]
                config,
                #[cfg(any(test, target_os = "nto"))]
                &mut connector,
            )?;
        }
        let now_ms = time_ms();
        let prev_tunnel_gen = tunnel.generation();
        tunnel.poll(tunnel_listener, now_ms, config, &mut auth_factory, receiver);
        if tunnel.generation().is_some() || tunnel.generation() != prev_tunnel_gen {
            cached_rfcomm_id.mark_uninstalled();
        }
        while let Some((key, name)) = receiver.try_renamed_peer() {
            recovery::save_peer_name(&policy_path, &key, &name);
            lost_link.update_peer_name(&key, &name);
            if let Some(peer) = current_peer.as_mut() {
                if peer.key == key {
                    peer.name = name;
                }
            }
        }
        while let Some(key) = receiver.try_forgotten_peer() {
            crate::wlog!("[wireless] forgetting peer deleted from MMI: {key}");
            recovery::remove_peer_name(&policy_path, &key);
            lost_link.forget_peer(&key);
            pending_new_probe.forget_peer(&key);
            if let Some(cancel) = bt_reconnect.forget_peer(&key, now_ms) {
                stream.write_all(&cancel.encode()?)?;
            }
        }
        link.advance(now_ms);
        let waiting_for_bss_now = BssGate::is_waiting(bss_ready, receiver.is_standby());
        let mut got_wake = false;
        while receiver.try_wake() {
            got_wake = true;
        }
        if got_wake {
            rfcomm_handshake.reset_stalls();
            bt_reconnect.clear_stalled_peers();
            apply_wake_signal(
                link.generation(),
                tunnel.generation().is_some(),
                receiver.is_wired_active(),
                receiver.is_media_active(),
                waiting_for_bss_now,
                &mut lost_link,
                &mut bt_runtime,
                &mut bt_reconnect,
                &policy_path,
                now_ms,
            );
        }
        #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
        let mut waiting_for_hmi = hmi_gate.is_waiting(now_ms) || uplink_gate.is_waiting(now_ms);
        #[cfg(not(all(target_os = "nto", not(feature = "native-api-lab"))))]
        let mut waiting_for_hmi = false;
        step_control(
            &mut link,
            tunnel,
            &mut machine,
            &mut csm_reader,
            &mut current_peer,
            receiver,
            &mut pending_starts,
            now_ms,
            &mut recovery,
            &mut lost_link,
            &mut bt_runtime,
            &mut cached_rfcomm_id,
            &mut pending_connects,
            waiting_for_bss_now,
            waiting_for_hmi,
            &policy_path,
            #[cfg(any(test, target_os = "nto"))]
            config,
            #[cfg(any(test, target_os = "nto"))]
            &mut connector,
        )?;
        let wired_active = receiver.is_wired_active();
        let media_active = receiver.is_media_active();
        let available = machine.as_ref().is_some_and(|m| m.wireless_available());
        let standby_now = receiver.is_standby();
        let waiting_for_bss = match bss_gate.poll(bss_ready, standby_now) {
            BssEdge::Ready => false,
            BssEdge::StillWaiting => true,
            BssEdge::Stopped => {
                crate::wlog!(
                    "[wireless-bt] {}; pausing wireless reconnect",
                    if standby_now { "MMI power standby" } else { "uap0 BSS stopped" }
                );
                lost_link.cancel_probe();
                recovery.probe_cancelled();
                pending_connects.pause_dispatched();
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
                if let Some(cancel) = bt_reconnect.tick(now_ms, true, &policy_path) {
                    stream.write_all(&cancel.encode()?)?;
                }
                true
            }
            BssEdge::BecameReady => {
                crate::wlog!(
                    "[wireless-bt] {}; proceeding with wireless reconnect",
                    if bss_gate.woke_from_standby() { "MMI left power standby" } else { "uap0 BSS ready" }
                );
                rfcomm_handshake.reset_stalls();
                bt_reconnect.clear_stalled_peers();
                bt_reconnect.arm(now_ms);
                let mut handled_bss_edge = false;
                if let Some(pending_seq) = bss_gate.take_deferred_manual() {
                    if receiver.is_wired_active()
                        || lost_link.owns_receiver()
                        || receiver.is_media_active()
                        || tunnel.generation().is_some()
                    {
                        crate::wlog!(
                            "[wireless-recovery] deferred manual connect #{pending_seq}: superseded by active session; ignoring"
                        );
                    } else {
                        let manual_peer_file = recovery::manual_peer_path();
                        let preferred_key =
                            recovery::read_manual_connect_peer(&manual_peer_file, pending_seq);
                        if let Some(cancel) = prepare_manual_connect_bt(
                            pending_seq,
                            link.generation(),
                            preferred_key.as_deref(),
                            &lost_link,
                            &mut bt_runtime,
                            &mut bt_reconnect,
                            &policy_path,
                            now_ms,
                        ) {
                            stream.write_all(&cancel.encode()?)?;
                        }
                        let (action, armed_probe) = apply_manual_connect_detail(
                            pending_seq,
                            link.generation(),
                            current_peer.as_ref().map(|p| p.key.as_str()),
                            available,
                            &mut recovery,
                            &mut lost_link,
                            &policy_path,
                            preferred_key.as_deref(),
                            now_ms,
                        );
                        if action != RecoveryAction::Nothing {
                            handled_bss_edge = true;
                            recovery.probe_cancelled();
                            lost_link.cancel_probe();
                            #[cfg(any(test, target_os = "nto"))]
                            connector.reset();
                        } else if armed_probe {
                            handled_bss_edge = true;
                            recovery.probe_cancelled();
                            #[cfg(any(test, target_os = "nto"))]
                            connector.reset();
                        }
                        run_recovery_action(
                            action,
                            current_peer.as_ref(),
                            receiver,
                            &mut pending_starts,
                            &mut lost_link,
                            &mut cached_rfcomm_id,
                            &mut pending_connects,
                        )?;
                    }
                }
                if pending_connects.any_pending() {
                    handled_bss_edge = true;
                }
                /* A wake from MMI standby is a deliberate power edge, not a uap0 BSS flap:
                 * always re-arm cold-start probes, without spending the flap budget. */
                let from_standby = bss_gate.woke_from_standby();
                if !handled_bss_edge
                    && (from_standby || bss_gate.can_rearm())
                    && link.generation().is_none()
                    && !wired_active
                    && !media_active
                    && !lost_link.owns_receiver()
                    && !lost_link.is_busy()
                {
                    let peers = recovery::read_eligible_peers(&policy_path);
                    if !peers.is_empty() {
                        if !from_standby {
                            bss_gate.note_rearm();
                        }
                        lost_link.arm_cold_start_peers(peers, now_ms);
                    }
                }
                false
            }
        };
        // Dispatch any suspended or deferred Connect whenever BSS is ready (not
        // solely on a one-shot rising edge) so a transient BSS flap cannot strand it.
        if !waiting_for_bss && !wired_active {
            if let Some(syn) = pending_connects.synthetic.as_mut() {
                if lost_link.active_generation() != Some(syn.generation) {
                    pending_connects.clear_synthetic();
                } else if !syn.dispatched {
                    #[cfg(any(test, target_os = "nto"))]
                    if !connector.is_active() {
                        recovery.probe_cancelled();
                        connector.start(config.clone(), syn.peer_key.clone(), syn.generation);
                        syn.dispatched = true;
                    }
                    #[cfg(not(any(test, target_os = "nto")))]
                    {
                        syn.dispatched = true;
                    }
                }
            }
            if let Some(rfc) = pending_connects.rfcomm.as_mut() {
                if link.generation() != Some(rfc.generation)
                    || !available
                    || !recovery.is_awaiting_media(rfc.generation)
                {
                    pending_connects.clear_rfcomm();
                } else if !rfc.dispatched && pending_starts.is_empty() && !lost_link.owns_receiver()
                {
                    #[cfg(any(test, target_os = "nto"))]
                    if !connector.is_active() {
                        recovery.probe_cancelled();
                        lost_link.cancel_probe();
                        connector.start(config.clone(), rfc.peer_key.clone(), rfc.generation);
                        rfc.dispatched = true;
                    }
                    #[cfg(not(any(test, target_os = "nto")))]
                    {
                        rfc.dispatched = true;
                    }
                }
            }
        }
        while let Some((generation, phase)) = receiver.try_phase() {
            let wired_now = receiver.is_wired_active();
            let synthetic = lost_link.is_synthetic(generation);
            let valid_synthetic = synthetic && lost_link.owns_generation(generation);
            let valid_rfcomm =
                !synthetic && generation != 0 && link.generation() == Some(generation);
            if phase == receiver_control::ReceiverPhase::Streaming
                && (valid_synthetic || valid_rfcomm)
            {
                bss_gate.reset_rearms();
                if valid_synthetic {
                    lost_link.mark_streaming(generation);
                }
                let owner_peer = if valid_synthetic {
                    lost_link.active_peer()
                } else {
                    current_peer.as_ref()
                };
                if let Some(peer) = owner_peer {
                    bt_runtime.clear_fallback(&peer.key);
                    bt_reconnect.peer_streaming(&peer.key);
                    rfcomm_handshake.reset_stalls();
                }
            }
            if synthetic {
                if !valid_synthetic {
                    if matches!(
                        phase,
                        receiver_control::ReceiverPhase::Ended
                            | receiver_control::ReceiverPhase::Restarted
                    ) && link.generation().is_none()
                        && !lost_link.is_busy()
                        && !lost_link.has_manual_priority()
                        && !lost_link.owns_receiver()
                    {
                        let (reset_conn, arm_bt) = handle_phase_without_rfcomm_detail(
                            phase,
                            wired_now,
                            &mut lost_link,
                            now_ms,
                            true,
                        );
                        if arm_bt {
                            bt_reconnect.arm(now_ms);
                        }
                        if reset_conn {
                            #[cfg(any(test, target_os = "nto"))]
                            connector.reset();
                        }
                    }
                    continue;
                }
                if phase == receiver_control::ReceiverPhase::Connecting {
                    lost_link.mark_connecting(generation);
                }
                if matches!(
                    phase,
                    receiver_control::ReceiverPhase::Connecting
                        | receiver_control::ReceiverPhase::Streaming
                        | receiver_control::ReceiverPhase::Draining
                        | receiver_control::ReceiverPhase::Ended
                        | receiver_control::ReceiverPhase::Restarted
                        | receiver_control::ReceiverPhase::Blocked
                ) {
                    pending_connects.clear_synthetic_if(generation);
                }
                if matches!(
                    phase,
                    receiver_control::ReceiverPhase::Ended
                        | receiver_control::ReceiverPhase::Restarted
                        | receiver_control::ReceiverPhase::Blocked
                ) && lost_link.active_generation() == Some(generation)
                {
                    lost_link.clear_active();
                    #[cfg(any(test, target_os = "nto"))]
                    if phase == receiver_control::ReceiverPhase::Blocked {
                        connector.reset_if_generation(generation);
                    }
                }
                let (reset_conn, arm_bt) = handle_phase_without_rfcomm_detail(
                    phase,
                    wired_now,
                    &mut lost_link,
                    now_ms,
                    true,
                );
                if arm_bt && link.generation().is_none() {
                    bt_reconnect.arm(now_ms);
                }
                if reset_conn {
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset_if_generation(generation);
                }
            } else if recovery.observe(generation, phase, now_ms) {
                crate::wlog!("[wireless-recovery] generation {generation}: {phase:?}");
                if matches!(
                    phase,
                    receiver_control::ReceiverPhase::Connecting
                        | receiver_control::ReceiverPhase::Streaming
                        | receiver_control::ReceiverPhase::Draining
                        | receiver_control::ReceiverPhase::Ended
                        | receiver_control::ReceiverPhase::Restarted
                        | receiver_control::ReceiverPhase::Blocked
                ) {
                    pending_connects.clear_rfcomm_if(generation);
                }
                if recovery.connect_attempts_exhausted() {
                    if let Some(peer) = current_peer.as_ref() {
                        if bt_runtime.add_fallback(&peer.key) {
                            crate::wlog!(
                                "[wireless-bt] connect attempts exhausted after {phase:?} while RFCOMM alive; unblocked BT fallback for {}",
                                peer.key
                            );
                        }
                    }
                }
                #[cfg(any(test, target_os = "nto"))]
                connector.reset_if_generation(generation);
            } else if ((link.generation().is_none()
                && (generation == 0
                    || matches!(
                        phase,
                        receiver_control::ReceiverPhase::Ended
                            | receiver_control::ReceiverPhase::Restarted
                    )))
                || (generation == 0
                    && !recovery.is_session_active()
                    && matches!(
                        phase,
                        receiver_control::ReceiverPhase::Ended
                            | receiver_control::ReceiverPhase::Restarted
                    )))
                && !lost_link.is_busy()
                && !lost_link.has_manual_priority()
                && !lost_link.owns_receiver()
            {
                let (reset_conn, arm_bt) = handle_phase_without_rfcomm_detail(
                    phase,
                    wired_now,
                    &mut lost_link,
                    now_ms,
                    false,
                );
                if arm_bt && link.generation().is_none() {
                    bt_reconnect.arm(now_ms);
                }
                if reset_conn {
                    #[cfg(any(test, target_os = "nto"))]
                    if !recovery.is_probing() {
                        connector.reset();
                    }
                }
            }
        }
        // Refresh wired/media snapshots after draining try_phase() so an Ended/Restarted
        // transition published on the worker never gets cancelled by a pre-phase snapshot.
        let wired_active = receiver.is_wired_active();
        let media_active = receiver.is_media_active();
        // Always guard hung synthetic SI START regardless of whether an idle
        // RFCOMM peer is connected.
        if !media_active {
            if let Some(stale_gen) = lost_link.starting_timed_out(now_ms) {
                crate::wlog!(
                    "[wireless-recovery] synthetic START generation {stale_gen:#x} timed out; resetting idle receiver"
                );
                lost_link.clear_active();
                pending_connects.clear_synthetic();
                receiver.reset()?;
                cached_rfcomm_id.mark_uninstalled();
                #[cfg(any(test, target_os = "nto"))]
                connector.reset_if_generation(stale_gen);
            } else if !wired_active && !waiting_for_bss {
                if let Some(stale_gen) = lost_link.awaiting_media_timed_out(now_ms) {
                    crate::wlog!(
                        "[wireless-recovery] synthetic session generation {stale_gen:#x} timed out awaiting AirPlay media; resetting idle receiver"
                    );
                    pending_connects.clear_synthetic();
                    receiver.reset()?;
                    cached_rfcomm_id.mark_uninstalled();
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset_if_generation(stale_gen);
                }
            }
        }
        // 3x25s Stage::AwaitingMedia connect retry watchdog on live RFCOMM
        // (suppressed while wired USB CarPlay, stopped uap0 BSS, or synthetic
        // session owns SI).
        if let Some(gen_id) = link.generation() {
            /* Continuously advance uap0 baseline while RFCOMM is open so accumulated
             * CarPlay Wi-Fi packets never trigger a false uap0 probe on BT drop. */
            uap_watcher.refresh_baseline(now_ms);
            if !wired_active
                && !waiting_for_bss
                && !waiting_for_hmi
                && !media_active
                && tunnel.generation().is_none()
                && !lost_link.owns_receiver()
                && !lost_link.is_busy()
                && !lost_link.blocks_rfcomm_peer(current_peer.as_ref().map(|p| p.key.as_str()))
                && pending_starts.is_empty()
            {
                if let Some(reply) = recovery.resume_deferred(gen_id, available) {
                    crate::wlog!(
                        "[wireless-recovery] generation {gen_id}: resuming deferred RFCOMM offer"
                    );
                    recovery.probe_cancelled();
                    lost_link.cancel_probe();
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset();
                    receiver.set_peer(current_peer.clone())?;
                    cached_rfcomm_id.flush(gen_id, current_peer.as_ref(), receiver)?;
                    schedule_receiver_starts(
                        &link,
                        current_peer.as_ref(),
                        receiver,
                        &mut pending_starts,
                        vec![reply],
                    )?;
                }
            }
            if !wired_active && !waiting_for_bss && !lost_link.owns_receiver() {
                if !waiting_for_hmi
                    && !media_active
                    && tunnel.generation().is_none()
                    && !lost_link.is_busy()
                    && !lost_link.blocks_rfcomm_peer(current_peer.as_ref().map(|p| p.key.as_str()))
                    && pending_starts.is_empty()
                    && let Some(reply) = recovery.busy_retry_due(gen_id, now_ms, available)
                {
                    crate::wlog!(
                        "[wireless-recovery] generation {gen_id}: retrying SI START after transient busy"
                    );
                    recovery.probe_cancelled();
                    lost_link.cancel_probe();
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset();
                    receiver.set_peer(current_peer.clone())?;
                    cached_rfcomm_id.flush(gen_id, current_peer.as_ref(), receiver)?;
                    receiver.start(gen_id)?;
                    pending_starts.push_back((gen_id, reply));
                }
                match recovery.awaiting_media_tick(gen_id, now_ms, available) {
                    recovery::ConnectRetryAction::None => {}
                    recovery::ConnectRetryAction::RetryConnect(bound_reply) => {
                        crate::wlog!(
                            "[wireless-recovery] generation {gen_id} AwaitingMedia timeout; retrying 0x4301 + connect"
                        );
                        if link.is_normal() {
                            link.send_control(bound_reply, now_ms)?;
                        }
                        #[cfg(any(test, target_os = "nto"))]
                        if let Some(peer) = current_peer.as_ref() {
                            recovery.probe_cancelled();
                            lost_link.cancel_probe();
                            connector.reset();
                            connector.start(config.clone(), peer.key.clone(), gen_id);
                        }
                    }
                    recovery::ConnectRetryAction::BounceReceiver(template) => {
                        crate::wlog!(
                            "[wireless-recovery] generation {gen_id} AwaitingMedia timeout #2; bouncing idle receiver for final attempt"
                        );
                        receiver.reset()?;
                        cached_rfcomm_id.mark_uninstalled();
                        pending_connects.clear_rfcomm();
                        pending_starts.clear();
                        #[cfg(any(test, target_os = "nto"))]
                        {
                            recovery.probe_cancelled();
                            lost_link.cancel_probe();
                            connector.reset();
                        }
                        receiver.set_peer(current_peer.clone())?;
                        cached_rfcomm_id.flush(gen_id, current_peer.as_ref(), receiver)?;
                        receiver.start(gen_id)?;
                        pending_starts.push_back((gen_id, template));
                    }
                    recovery::ConnectRetryAction::Exhausted => {
                        pending_connects.clear_rfcomm();
                        #[cfg(any(test, target_os = "nto"))]
                        {
                            recovery.probe_cancelled();
                            connector.reset_if_generation(gen_id);
                        }
                        if let Some(peer) = current_peer.as_ref() {
                            if bt_runtime.add_fallback(&peer.key) {
                                crate::wlog!(
                                    "[wireless-bt] connect retries exhausted while RFCOMM alive; unblocked BT fallback for {}",
                                    peer.key
                                );
                            }
                        }
                    }
                }
            }
        } else if wired_active {
            lost_link.cancel_probe();
            lost_link.clear_active();
            pending_connects.clear_all();
            uap_watcher.refresh_baseline(now_ms);
            #[cfg(any(test, target_os = "nto"))]
            connector.reset();
        } else if media_active {
            /* Receiver is Waiting, Connecting, Streaming, or Draining: suppress
             * uap0 polling (`!media_active` below already gates DNS-SD probes)
             * without wiping `lost_link.armed` during failed-Start draining and
             * without resetting an active TaskMode::Connect. */
            uap_watcher.refresh_baseline(now_ms);
        } else if !waiting_for_bss && uap_watcher.poll(now_ms) {
            let peers = recovery::wired_release_peers(&policy_path, lost_link.peer());
            if !peers.is_empty() {
                bt_reconnect.arm(now_ms);
            }
            if lost_link.on_uap_activity(peers, now_ms) {
                crate::wlog!("[wireless-recovery] uap0 client activity detected; re-armed multi-peer DNS-SD + BT reconnect");
            }
        }
        while let Some(release) = receiver.try_wired_release() {
            /* Re-read live wired/media/tunnel state (published before wired_tx.send in
             * ReceiverWorker) so a normal unplug release is never discarded against an
             * older loop snapshot, and a delayed release never preempts an active session. */
            if receiver.is_wired_active()
                || receiver.is_media_active()
                || lost_link.owns_receiver()
                || tunnel.generation().is_some()
            {
                crate::wlog!(
                    "[wireless-recovery] wired release #{release}: superseded by active session; ignoring"
                );
                continue;
            }
            if link.generation().is_none() {
                bt_reconnect.arm(now_ms);
            }
            if BssGate::is_waiting(bss_ready, receiver.is_standby()) {
                if let Some(gen_id) = link.generation() {
                    if recovery.mark_deferred(gen_id, available) {
                        crate::wlog!(
                            "[wireless-recovery] wired release #{release}: uap0 BSS stopped; deferring RFCOMM generation {gen_id}"
                        );
                        continue;
                    }
                    if recovery.is_session_active() || recovery.is_denied() {
                        continue;
                    }
                }
                let _ = apply_wired_release(
                    release,
                    None,
                    available,
                    &mut recovery,
                    &mut lost_link,
                    &policy_path,
                    now_ms,
                );
                continue;
            }
            let action = apply_wired_release(
                release,
                link.generation(),
                available,
                &mut recovery,
                &mut lost_link,
                &policy_path,
                now_ms,
            );
            if action != RecoveryAction::Nothing {
                // The re-admission supersedes any same-peer probe in flight.
                recovery.probe_cancelled();
                lost_link.cancel_probe();
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            }
            run_recovery_action(
                action,
                current_peer.as_ref(),
                receiver,
                &mut pending_starts,
                &mut lost_link,
                &mut cached_rfcomm_id,
                &mut pending_connects,
            )?;
        }
        while let Some(seq) = receiver.try_manual_connect() {
            rfcomm_handshake.reset_stalls();
            bt_reconnect.clear_stalled_peers();
            #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
            {
                hmi_gate.mark_ready("manual HMI tap");
                uplink_gate.mark_ready("manual HMI tap");
            }
            waiting_for_hmi = false;
            if receiver.is_wired_active()
                || lost_link.owns_receiver()
                || receiver.is_media_active()
                || tunnel.generation().is_some()
            {
                crate::wlog!(
                    "[wireless-recovery] manual connect #{seq}: superseded by active session; ignoring"
                );
                continue;
            }
            if BssGate::is_waiting(bss_ready, receiver.is_standby()) {
                bss_gate.defer_manual(seq);
                crate::wlog!(
                    "[wireless-recovery] manual connect #{seq}: uap0 BSS stopped; deferring until BSS restarts"
                );
                continue;
            }
            let manual_peer_file = recovery::manual_peer_path();
            let preferred_key = recovery::read_manual_connect_peer(&manual_peer_file, seq);
            if let Some(cancel) = prepare_manual_connect_bt(
                seq,
                link.generation(),
                preferred_key.as_deref(),
                &lost_link,
                &mut bt_runtime,
                &mut bt_reconnect,
                &policy_path,
                now_ms,
            ) {
                stream.write_all(&cancel.encode()?)?;
            }
            let (action, armed_probe) = apply_manual_connect_detail(
                seq,
                link.generation(),
                current_peer.as_ref().map(|p| p.key.as_str()),
                available,
                &mut recovery,
                &mut lost_link,
                &policy_path,
                preferred_key.as_deref(),
                now_ms,
            );
            if action != RecoveryAction::Nothing {
                recovery.probe_cancelled();
                lost_link.cancel_probe();
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            } else if armed_probe {
                recovery.probe_cancelled();
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            }
            run_recovery_action(
                action,
                current_peer.as_ref(),
                receiver,
                &mut pending_starts,
                &mut lost_link,
                &mut cached_rfcomm_id,
                &mut pending_connects,
            )?;
        }
        #[cfg(any(test, target_os = "nto"))]
        {
            let rfcomm_present = link.generation().is_some();
            if receiver.is_wired_active() {
                connector.reset();
                recovery.probe_cancelled();
                lost_link.cancel_probe();
                lost_link.clear_active();
                pending_connects.clear_all();
            } else {
                if let Some(rfcomm_gen) = link.generation() {
                    if !available {
                        connector.reset_if_generation(rfcomm_gen);
                        recovery.probe_cancelled();
                    }
                }
                if let Some(outcome) = connector.tick(now_ms) {
                    let matched = connector.take_matched_peer();
                    let action = apply_probe_outcome_with_peer(
                        outcome,
                        matched.as_deref(),
                        rfcomm_present,
                        available,
                        &mut recovery,
                        &mut lost_link,
                        now_ms,
                    );
                    run_recovery_action(
                        action,
                        current_peer.as_ref(),
                        receiver,
                        &mut pending_starts,
                        &mut lost_link,
                        &mut cached_rfcomm_id,
                        &mut pending_connects,
                    )?;
                }
                if !waiting_for_bss {
                    let mut rfcomm_probed = false;
                    if rfcomm_present
                        && !waiting_for_hmi
                        && !media_active
                        && tunnel.generation().is_none()
                        && !lost_link.is_busy()
                        && !lost_link.blocks_rfcomm_peer(current_peer.as_ref().map(|p| p.key.as_str()))
                        && !lost_link.owns_receiver()
                        && !connector.is_active()
                        && let Some(peer) = current_peer.as_ref()
                        && let Some(generation) = recovery.probe_due(now_ms, available)
                    {
                        connector.probe(config.clone(), peer.key.clone(), generation);
                        rfcomm_probed = true;
                    }
                    if !rfcomm_probed
                        && !connector.is_active()
                        && !recovery.is_probing()
                        && !recovery.is_session_active()
                        && !media_active
                        && !waiting_for_hmi
                    {
                        if let Some((generation, peers)) = lost_link.probe_due_peers(now_ms) {
                            let keys: Vec<String> = peers.into_iter().map(|p| p.key).collect();
                            crate::wlog!(
                                "[wireless-recovery] probing {:?} (generation {generation:#x})",
                                keys
                            );
                            connector.probe_any(config.clone(), keys, generation);
                        }
                    }
                }
            }
        }
        let occupied = link.generation().is_some()
            || tunnel.generation().is_some()
            || receiver.is_wired_active()
            || receiver.is_media_active();
        if bt_reconnect.is_supported() {
            let wake = bt_wake.poll(now_ms);
            let new_probe = bt_probe.poll(now_ms);
            if let Some(wake) = wake.filter(|_| !occupied) {
                if let Some(cancel) = bt_reconnect.trigger(now_ms, wake.peer, &policy_path) {
                    stream.write_all(&cancel.encode()?)?;
                }
                if !waiting_for_bss {
                    let peers = recovery::wired_release_peers(&policy_path, lost_link.peer());
                    if lost_link.on_uap_activity(peers, now_ms) {
                        crate::wlog!(
                            "[wireless-recovery] BT wake detected; armed multi-peer DNS-SD probe"
                        );
                    }
                }
            }
            if let Some(peer) = new_probe.and_then(|w| w.peer) {
                let peer_id = receiver_control::PeerIdentity::from_sdk_address(peer);
                crate::wlog!(
                    "[wireless-bt] new-peer BT probe received for {} (occupied={occupied})",
                    peer_id.key
                );
                #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
                {
                    hmi_gate.mark_ready("new-peer bt probe");
                    uplink_gate.mark_ready("new-peer bt probe");
                }
                waiting_for_hmi = false;
                if !occupied {
                    pending_new_probe.clear();
                    if let Some(cancel) =
                        bt_reconnect.trigger_new_peer_probe(now_ms, peer, &policy_path)
                    {
                        stream.write_all(&cancel.encode()?)?;
                    }
                } else {
                    pending_new_probe.defer(peer, now_ms);
                }
            } else if let Some(peer) = pending_new_probe.take_ready(now_ms, occupied) {
                let peer_id = receiver_control::PeerIdentity::from_sdk_address(peer);
                crate::wlog!(
                    "[wireless-bt] dispatching deferred new-peer BT probe for {}",
                    peer_id.key
                );
                #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
                {
                    hmi_gate.mark_ready("new-peer bt probe");
                    uplink_gate.mark_ready("new-peer bt probe");
                }
                waiting_for_hmi = false;
                if let Some(cancel) =
                    bt_reconnect.trigger_new_peer_probe(now_ms, peer, &policy_path)
                {
                    stream.write_all(&cancel.encode()?)?;
                }
            }
        }
        if !waiting_for_hmi
            && !waiting_for_bss
            && let Some(frame) = bt_reconnect.tick(now_ms, occupied, &policy_path)
        {
            if frame.kind == TYPE_CONNECT_REQUEST {
                let peer = receiver_control::PeerIdentity::from_sdk_address(
                    frame.data.as_slice().try_into().unwrap(),
                );
                crate::wlog!("[wireless-bt] requesting outbound iAP2 for {}", peer.key);
            }
            stream.write_all(&frame.encode()?)?;
        }
        /* Once Wi-Fi iAPChannel is authenticated AND AirPlay has been Streaming for
         * RFCOMM_DISCONNECT_HOLD_MS, tear down
         * the active CarPlay peer's BT RFCOMM + CMGR ACL hold so the shared 2.4 GHz
         * SD8787 radio (and iPhone 2.4 GHz radio) leave BT-coex mode. Never drop a
         * different passenger phone's BT RFCOMM link. Check this before flushing
         * link.next_outbound() so we never write FRAME_DATA into a closing RFCOMM
         * channel (which would hit RF_MAX_PAYLOAD <= 0 in btstack graft). */
        if let Some(rfcomm_gen) = link.generation() {
            let active_media_peer = receiver.active_media_peer();
            let rfcomm_matches_media = matches!(
                (current_peer.as_ref(), active_media_peer.as_deref()),
                (Some(rfcomm), Some(owner)) if rfcomm.key == owner
            );
            let ready =
                tunnel.is_authenticated() && receiver.is_streaming() && rfcomm_matches_media;
            if rfcomm_hold_over(&mut rfcomm_hold, ready, rfcomm_gen, now_ms)
                && rfcomm_disconnect_due(rfcomm_disconnect_sent, rfcomm_gen, now_ms)
            {
                crate::wlog!(
                    "[bridge] disconnecting BT RFCOMM gen={rfcomm_gen} peer={} (Wi-Fi iAPChannel authenticated + Streaming)",
                    current_peer
                        .as_ref()
                        .map(|p| p.key.as_str())
                        .unwrap_or("unknown")
                );
                let frame = BridgeFrame {
                    kind: TYPE_DISCONNECTED,
                    generation: rfcomm_gen,
                    data: Vec::new(),
                };
                stream.write_all(&frame.encode()?)?;
                rfcomm_disconnect_sent = Some((rfcomm_gen, now_ms));
            }
        }
        let rfcomm_disconnecting = link.generation().is_some_and(|rfcomm_gen| {
            matches!(rfcomm_disconnect_sent, Some((sent_gen, _)) if sent_gen == rfcomm_gen)
        });
        while let Some(frame) = link.next_outbound() {
            if !rfcomm_disconnecting {
                stream.write_all(&frame.encode()?)?;
            }
        }
        if let Some(rfcomm_gen) = link.generation() {
            if machine
                .as_ref()
                .is_some_and(|m| m.phase() == control::Phase::Authenticated)
            {
                rfcomm_handshake.mark_authenticated(rfcomm_gen);
                if let Some(peer) = current_peer.as_ref() {
                    bt_reconnect.peer_streaming(&peer.key);
                }
            }
        }
        let handshake_timed_out = link
            .generation()
            .is_some_and(|gen_id| rfcomm_handshake.is_timed_out(gen_id, now_ms));
        if !rfcomm_disconnecting && (link.dead() || handshake_timed_out)
            && let Some(generation) = link.generation()
        {
            crate::wlog!(
                "[bridge] RFCOMM handshake/link failure gen={generation} peer={} timed_out={handshake_timed_out} normal={} phase={:?}; waiting for graft disconnect",
                current_peer.as_ref().map_or("unknown", |peer| peer.key.as_str()),
                link.is_normal(),
                machine.as_ref().map(|m| m.phase()),
            );
            stream.write_all(&BridgeFrame {
                kind: TYPE_DISCONNECTED,
                generation,
                data: Vec::new(),
            }.encode()?)?;
            rfcomm_disconnect_sent = Some((generation, now_ms));
            rfcomm_handshake.disconnect_requested = Some((generation, now_ms));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use iap2_link::{
        IAP2_MARKER, LinkPacketHeader, LinkSynchronizationPayload, LspSession, gen_checksum,
    };
    use std::time::{Duration, Instant};

    struct RejectReceiver;
    impl receiver_control::ReceiverControl for RejectReceiver {
        fn start(&mut self, _: u32) -> io::Result<()> {
            Err(io::Error::other("receiver not ready"))
        }
        fn stop(&mut self, _: u32) -> io::Result<()> {
            panic!("a failed START must not be followed by STOP")
        }
    }

    #[test]
    fn rejected_receiver_never_sends_carplay_start_reply() {
        let mut link = BridgeLink {
            generation: Some(27),
            ..BridgeLink::default()
        };
        let receiver = receiver_control::ReceiverWorker::new(RejectReceiver);
        let mut pending = VecDeque::new();
        schedule_receiver_starts(&link, None, &receiver, &mut pending, vec![vec![1]]).unwrap();
        let deadline = Instant::now() + Duration::from_secs(1);
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let mut cached_rfcomm_id = CachedRfcommId::default();
        loop {
            match complete_receiver_starts(
                &mut link,
                &mut tunnel,
                None,
                &receiver,
                &mut pending,
                0,
                &mut recovery,
                &mut lost_link,
                &mut cached_rfcomm_id,
            ) {
                Ok(action) if !action.rfcomm_started && action.synthetic_connect.is_none() && pending.is_empty() => break,
                Ok(action) if !action.rfcomm_started && action.synthetic_connect.is_none() && Instant::now() < deadline => {
                    std::thread::sleep(Duration::from_millis(1))
                }
                other => panic!("unexpected receiver gate result: {other:?}"),
            }
        }
        assert!(link.outbound.is_empty());
        assert_eq!(link.generation(), Some(27));
    }

    fn link_frame(
        control: u8,
        seq: u8,
        ack: u8,
        session_id: u8,
        payload: Option<&[u8]>,
    ) -> Vec<u8> {
        let len = payload.map_or(9, |p| p.len() + 10) as u16;
        let mut bytes = LinkPacketHeader {
            length: len,
            control,
            seq,
            ack,
            session_id,
        }
        .pack()
        .to_vec();
        if let Some(p) = payload {
            bytes.extend_from_slice(p);
            bytes.push(gen_checksum(p));
        }
        bytes
    }

    #[test]
    fn fragmented_bridge_frames_and_validation() {
        let frame = BridgeFrame {
            kind: TYPE_DATA,
            generation: 7,
            data: vec![1, 2, 3],
        }
        .encode()
        .unwrap();
        let mut decoder = FrameDecoder::default();
        assert!(decoder.feed(&frame[..5]).unwrap().is_empty());
        assert!(decoder.feed(&frame[5..9]).unwrap().is_empty());
        assert_eq!(
            decoder.feed(&frame[9..]).unwrap(),
            vec![BridgeFrame {
                kind: TYPE_DATA,
                generation: 7,
                data: vec![1, 2, 3]
            }]
        );
        assert!(decoder.feed(&[2, 1, 0, 0, 0, 0, 0, 0]).is_err());
    }

    #[test]
    fn connect_control_frames_require_generation_zero_and_exact_lengths() {
        let mut decoder = FrameDecoder::default();
        for (kind, data) in [
            (TYPE_CONNECT_READY, vec![]),
            (TYPE_CONNECT_REQUEST, vec![1, 2, 3, 4, 5, 6]),
            (TYPE_CONNECT_CANCEL, vec![]),
        ] {
            let frame = BridgeFrame { kind, generation: 0, data };
            let mut wire = frame.encode().unwrap();
            assert!(decoder.feed(&wire[..4]).unwrap().is_empty());
            assert_eq!(decoder.feed(&wire[4..]).unwrap(), [frame]);
            wire[4] = 1;
            assert_eq!(decoder.feed(&wire).unwrap_err().kind(), io::ErrorKind::InvalidData);
            wire[4] = 0;
            wire[2] ^= 1;
            assert_eq!(decoder.feed(&wire).unwrap_err().kind(), io::ErrorKind::InvalidData);
        }
    }

    #[test]
    fn outbound_frames_preserve_large_link_byte_stream() {
        let bytes: Vec<u8> = (0..(MAX_DATA * 2 + 17)).map(|i| i as u8).collect();
        let mut link = BridgeLink::default();
        link.queue_outbound_bytes(42, &bytes);
        let mut recovered = Vec::new();
        let mut lengths = Vec::new();
        while let Some(frame) = link.next_outbound() {
            lengths.push(frame.data.len());
            let encoded = frame.encode().unwrap();
            let mut decoder = FrameDecoder::default();
            let decoded = decoder.feed(&encoded).unwrap();
            assert_eq!(decoded, vec![frame.clone()]);
            assert_eq!(frame.generation, 42);
            recovered.extend(frame.data);
        }
        assert_eq!(lengths, vec![MAX_DATA, MAX_DATA, 17]);
        assert_eq!(recovered, bytes);
    }

    #[test]
    fn generation_resets_link_and_ignores_stale_bytes() {
        let mut link = BridgeLink::default();
        link.handle(
            BridgeFrame {
                kind: TYPE_CONNECTED,
                generation: 7,
                data: vec![],
            },
            0,
        );
        let mut marker = Vec::new();
        while let Some(f) = link.next_outbound() {
            marker.extend(f.data);
        }
        assert_eq!(marker, IAP2_MARKER);
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 6,
                data: vec![0],
            },
            1,
        );
        assert!(link.next_outbound().is_none());
        link.handle(
            BridgeFrame {
                kind: TYPE_CONNECTED,
                generation: 8,
                data: vec![],
            },
            2,
        );
        assert_eq!(link.generation(), Some(8));
        link.handle(
            BridgeFrame {
                kind: TYPE_DISCONNECTED,
                generation: 7,
                data: vec![],
            },
            3,
        );
        assert_eq!(link.generation(), Some(8));
    }

    #[test]
    fn synthetic_phone_completes_passive_link_handshake() {
        let mut link = BridgeLink::default();
        let connected = BridgeFrame {
            kind: TYPE_CONNECTED,
            generation: 1,
            data: vec![],
        };
        link.handle(connected, 0);
        link.next_outbound();
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 1,
                data: IAP2_MARKER.to_vec(),
            },
            0,
        );
        let mut syn = Vec::new();
        while let Some(f) = link.next_outbound() {
            syn.extend(f.data);
        }
        assert_eq!(&syn[..2], &[0xFF, 0x5A]);
        let lsp = LinkSynchronizationPayload {
            max_outgoing: 8,
            max_len: 1024,
            retransmission_timeout: 1000,
            ack_timeout: 100,
            max_retransmissions: 3,
            max_ack: 2,
            sessions: vec![LspSession {
                id: 10,
                kind: 0,
                version: 1,
            }],
        };
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 1,
                data: link_frame(0x80, 0x2A, 0, 0, Some(&lsp.pack())),
            },
            1,
        );
        while link.next_outbound().is_some() {}
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 1,
                data: link_frame(0x40, 0, 99, 0, None),
            },
            2,
        );
        assert!(link.is_normal());
    }

    #[test]
    fn phone_control_request_produces_identification_on_bridge() {
        use control::{AuthProvider, Config, ControlMachine, CsmReader};
        use iap2_csm::{
            CsmMessage,
            messages::identification::{IdentificationInformation, StartIdentification},
        };
        struct TestAuth;
        impl AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![1])
            }
            fn sign(&mut self, _: &[u8]) -> Result<Vec<u8>, String> {
                Ok(vec![2])
            }
        }
        let config = Config {
            name: "Audi Test".into(),
            manufacturer: "Audi".into(),
            model: "MHI2Q".into(),
            serial: "test".into(),
            firmware: "test".into(),
            hardware: "test".into(),
            bt_mac: [1, 2, 3, 4, 5, 6],
            ssid: "Test-AP".into(),
            passphrase: "testpass".into(),
            channel: 11,
            ip_address: "fe80::1".into(),
            airplay_port: 7000,
            device_id: "01:02:03:04:05:06".into(),
            pairing_id: None,
            source_version: "test".into(),
            vehicle_engine: iap2_csm::messages::identification::EngineType::Gas,
            language: "en".into(),
            supported_languages: vec!["en".into()],
            vehicle_display_name: "Audi".into(),
            destination_sharing: true,
            no_position: Default::default(),
            no_library: Default::default(),
            maps_display_name: "Audi".into(),
        };
        let mut link = BridgeLink::default();
        link.handle(
            BridgeFrame {
                kind: TYPE_CONNECTED,
                generation: 12,
                data: vec![],
            },
            0,
        );
        link.next_outbound();
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 12,
                data: IAP2_MARKER.to_vec(),
            },
            0,
        );
        while link.next_outbound().is_some() {}
        let lsp = LinkSynchronizationPayload {
            max_outgoing: 8,
            max_len: 1024,
            retransmission_timeout: 1000,
            ack_timeout: 100,
            max_retransmissions: 3,
            max_ack: 2,
            sessions: vec![LspSession {
                id: 10,
                kind: 0,
                version: 1,
            }],
        };
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 12,
                data: link_frame(0x80, 0x2A, 0, 0, Some(&lsp.pack())),
            },
            1,
        );
        while link.next_outbound().is_some() {}
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 12,
                data: link_frame(0x40, 0, 99, 0, None),
            },
            2,
        );
        assert!(link.is_normal());

        let request = StartIdentification {}.encode();
        link.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 12,
                data: link_frame(0x40, 0x2B, 99, 10, Some(&request)),
            },
            3,
        );
        let mut machine = Some(ControlMachine::new(config, TestAuth));
        let mut reader = CsmReader::default();
        assert!(
            drain_control(&mut link, &mut machine, &mut reader, 3)
                .unwrap()
                .is_empty()
        );
        let mut out = Vec::new();
        while let Some(frame) = link.next_outbound() {
            out.extend(frame.data);
        }
        let marker = out.windows(2).position(|w| w == [0x40, 0x40]).unwrap();
        let csm_len = u16::from_be_bytes([out[marker + 2], out[marker + 3]]) as usize;
        let ident = IdentificationInformation::decode(&out[marker..marker + csm_len]).unwrap();
        assert_eq!(ident.name, "Audi Test");
        assert!(
            ident
                .wireless_car_play_transport_component
                .unwrap()
                .supports_car_play
        );
    }

    /// The production path from connector worker to recovery ledger, with a
    /// scripted network and an injected clock. Before the fix a DNS-SD
    /// timeout produced no outcome and left `probing` set forever.
    fn probe_round(
        slot: &mut carplay_control::ConnectorSlot<carplay_control::testing::ScriptedOps>,
        lost_link: &mut recovery::LostLinkRecovery,
        recovery: &mut recovery::Recovery,
        now: u64,
    ) -> Option<RecoveryAction> {
        let (generation, peer) = lost_link.probe_due(now)?;
        slot.probe(carplay_control::testing::config(), peer.key, generation);
        let outcome = carplay_control::testing::settle(slot, now);
        Some(apply_probe_outcome(outcome, false, false, recovery, lost_link, now))
    }

    #[test]
    fn dns_sd_timeout_retries_on_backoff_until_the_peer_is_reachable() {
        use carplay_control::testing::{ScriptedOps, Step};
        let ops = ScriptedOps::new(&[Step::DiscoveryTimeout, Step::Unreachable, Step::Reachable]);
        let mut slot = carplay_control::ConnectorSlot::new(ops.clone());
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        let peer = receiver_control::PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        lost_link.arm_cold_start(peer.clone(), 0);
        assert_eq!(probe_round(&mut slot, &mut lost_link, &mut recovery, 1_999), None);
        // Attempt 1: browse deadline passes with no peer.
        assert_eq!(
            probe_round(&mut slot, &mut lost_link, &mut recovery, 2_000),
            Some(RecoveryAction::Nothing)
        );
        assert_eq!(lost_link.attempts(), (1, 3));
        // The failure released the in-flight marker; backoff, not a strand.
        assert_eq!(probe_round(&mut slot, &mut lost_link, &mut recovery, 7_999), None);
        // Attempt 2: peer resolved but refused the TCP check.
        assert_eq!(
            probe_round(&mut slot, &mut lost_link, &mut recovery, 8_000),
            Some(RecoveryAction::Nothing)
        );
        assert_eq!(probe_round(&mut slot, &mut lost_link, &mut recovery, 21_999), None);
        // Attempt 3: reachable, so SI admission is requested for that peer.
        let action = probe_round(&mut slot, &mut lost_link, &mut recovery, 22_000).unwrap();
        let RecoveryAction::SyntheticStart(generation, key, _) = action else {
            panic!("expected SI admission request, got {action:?}");
        };
        assert_eq!(key, peer.key);
        assert!(lost_link.is_synthetic(generation));
        assert_eq!(lost_link.start_succeeded(generation).unwrap().key, peer.key);
        assert_eq!(ops.0.discoveries.load(std::sync::atomic::Ordering::Acquire), 3);
        assert_eq!(probe_round(&mut slot, &mut lost_link, &mut recovery, u64::MAX), None);
    }

    #[test]
    fn dns_sd_timeouts_exhaust_three_attempts_and_a_new_event_rearms() {
        use carplay_control::testing::{ScriptedOps, Step};
        let ops = ScriptedOps::new(&[]); // Every browse times out.
        let mut slot = carplay_control::ConnectorSlot::new(ops.clone());
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        let peer = receiver_control::PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        lost_link.arm_cold_start(peer, 0);
        for now in [2_000, 8_000, 22_000] {
            assert_eq!(
                probe_round(&mut slot, &mut lost_link, &mut recovery, now),
                Some(RecoveryAction::Nothing)
            );
        }
        assert_eq!(lost_link.attempts(), (3, 3));
        for now in [22_001, 60_000, 3_600_000, u64::MAX] {
            assert_eq!(probe_round(&mut slot, &mut lost_link, &mut recovery, now), None);
        }
        assert_eq!(ops.0.discoveries.load(std::sync::atomic::Ordering::Acquire), 3);
        // Exhausted is not dead: a wired release starts a fresh bounded search.
        let path = std::env::temp_dir().join(format!("mhi2q-exhaust-pol-{}.conf", std::process::id()));
        std::fs::write(&path, "wireless=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\n").unwrap();
        ops.0.steps.lock().unwrap().push_back(Step::Reachable);
        assert_eq!(
            apply_wired_release(7, None, false, &mut recovery, &mut lost_link, &path, 100_000),
            RecoveryAction::Nothing
        );
        assert_eq!(probe_round(&mut slot, &mut lost_link, &mut recovery, 101_999), None);
        assert!(matches!(
            probe_round(&mut slot, &mut lost_link, &mut recovery, 102_000),
            Some(RecoveryAction::SyntheticStart(_, key, _)) if key == "bt:01:02:03:04:05:06"
        ));
        std::fs::remove_file(&path).unwrap();
    }

    #[test]
    fn late_probe_results_never_cross_between_rfcomm_and_lost_link_ledgers() {
        use carplay_control::ProbeOutcome;
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        lost_link.arm_cold_start(receiver_control::PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]), 0);
        let (synthetic, _) = lost_link.probe_due(2_000).unwrap();
        // RFCOMM connected meanwhile: the probe was cancelled, a stale result is inert.
        lost_link.cancel_probe();
        recovery.reset(Some(5));
        for outcome in [ProbeOutcome::Reachable(synthetic), ProbeOutcome::Failed(synthetic)] {
            assert_eq!(
                apply_probe_outcome(outcome, true, true, &mut recovery, &mut lost_link, 3_000),
                RecoveryAction::Nothing
            );
        }
        assert!(lost_link.probe_due(u64::MAX).is_none());
        // RFCOMM ledger: a failed probe re-probes after its pause, then starts.
        assert!(recovery.offer(5, vec![7]));
        recovery.started(5, false, 3_000);
        assert_eq!(recovery.probe_due(5_000, true), Some(5));
        assert_eq!(
            apply_probe_outcome(ProbeOutcome::Failed(5), true, true, &mut recovery, &mut lost_link, 20_000),
            RecoveryAction::Nothing
        );
        assert_eq!(recovery.probe_due(24_999, true), None);
        assert_eq!(recovery.probe_due(25_000, true), Some(5));
        // A result for an RFCOMM generation that no longer has a link is dropped.
        assert_eq!(
            apply_probe_outcome(ProbeOutcome::Reachable(5), false, true, &mut recovery, &mut lost_link, 26_000),
            RecoveryAction::Nothing
        );
        assert_eq!(
            apply_probe_outcome(ProbeOutcome::Reachable(5), true, true, &mut recovery, &mut lost_link, 26_000),
            RecoveryAction::RfcommStart(5, vec![7])
        );
    }

    #[test]
    fn wired_release_prefers_live_rfcomm_and_otherwise_obeys_si_policy() {
        let path = std::env::temp_dir().join(format!("mhi2q-wired-rel-{}.conf", std::process::id()));
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        // Auto-connect disabled: a USB unplug must not start a background search.
        std::fs::write(&path, "wireless=1\nauto=0\nlast_used=bt:01:02:03:04:05:06\n").unwrap();
        assert_eq!(
            apply_wired_release(1, None, false, &mut recovery, &mut lost_link, &path, 1_000),
            RecoveryAction::Nothing
        );
        assert!(lost_link.probe_due(u64::MAX).is_none());
        std::fs::write(&path, "wireless=1\nauto=1\nlast_used=bt:01:02:03:04:05:06\n").unwrap();
        // RFCOMM up with a start refused while wired owned SI: re-admit it,
        // and leave the no-RFCOMM search unarmed.
        recovery.reset(Some(9));
        assert!(recovery.offer(9, vec![4, 3]));
        recovery.started(9, false, 1_000);
        assert_eq!(
            apply_wired_release(2, Some(9), true, &mut recovery, &mut lost_link, &path, 2_000),
            RecoveryAction::RfcommStart(9, vec![4, 3])
        );
        assert_eq!(
            apply_wired_release(3, Some(9), true, &mut recovery, &mut lost_link, &path, 2_100),
            RecoveryAction::Nothing
        );
        assert!(lost_link.probe_due(u64::MAX).is_none());
        // No RFCOMM: arm the bounded search for SI's last-used phone.
        assert_eq!(
            apply_wired_release(4, None, false, &mut recovery, &mut lost_link, &path, 10_000),
            RecoveryAction::Nothing
        );
        assert!(lost_link.probe_due(11_999).is_none());
        let (generation, peer) = lost_link.probe_due(12_000).unwrap();
        assert_eq!(peer.key, "bt:01:02:03:04:05:06");
        assert!(lost_link.is_synthetic(generation));
        std::fs::remove_file(&path).unwrap();
    }

    #[test]
    fn wired_preemption_suppresses_arm_after_media_end_until_wired_release() {
        let mut lost_link = recovery::LostLinkRecovery::default();
        let peer = receiver_control::PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        lost_link.remember(peer.clone());
        // Wireless session ends because USB CarPlay preempted SI (`wired_active = true`).
        assert!(handle_phase_without_rfcomm(
            receiver_control::ReceiverPhase::Ended,
            true,
            &mut lost_link,
            10_000,
        ));
        // Must NOT launch any wireless DNS-SD probes while wired CarPlay owns SI.
        assert!(lost_link.probe_due(15_000).is_none());
        assert!(lost_link.probe_due(100_000).is_none());
        // Once USB is unplugged, wired release arms bounded recovery cleanly.
        let path = std::env::temp_dir().join(format!("mhi2q-preempt-pol-{}.conf", std::process::id()));
        std::fs::write(&path, "wireless=1\nauto=1\nlast_used=bt:06:05:04:03:02:01\n").unwrap();
        let mut recovery = recovery::Recovery::default();
        assert_eq!(
            apply_wired_release(1, None, false, &mut recovery, &mut lost_link, &path, 200_000),
            RecoveryAction::Nothing
        );
        let (_, chosen) = lost_link.probe_due(202_000).unwrap();
        assert_eq!(chosen.key, peer.key);
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn awaiting_media_retries_three_times_then_releases_bt_fallback() {
        let fb = std::env::temp_dir().join(format!("mhi2q-fb-retry-{}", std::process::id()));
        let rf = std::env::temp_dir().join(format!("mhi2q-rf-retry-{}", std::process::id()));
        let mut bt = recovery::BtRuntimeState::new(fb.clone(), rf.clone());
        let peer = receiver_control::PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        bt.set_rfcomm_active(Some(&peer.key));
        assert_eq!(std::fs::read_to_string(&rf).unwrap().trim(), "01:02:03:04:05:06");
        assert!(!fb.exists());

        let mut r = recovery::Recovery::default();
        r.reset(Some(7));
        assert!(r.offer(7, vec![0x43, 0x01]));
        r.set_bound_reply(7, vec![0x43, 0x01, 0x99]);
        r.started(7, true, 1_000);
        let t = recovery::AWAITING_MEDIA_TIMEOUT_MS;
        // Before timeout: nothing (never interrupts an active AirPlay pairing/SETUP)
        assert_eq!(
            r.awaiting_media_tick(7, 1_000 + t - 1, true),
            recovery::ConnectRetryAction::None
        );
        // Attempt 1 timed out -> attempt 2 retries bound 0x4301 + connect
        assert_eq!(
            r.awaiting_media_tick(7, 1_000 + t, true),
            recovery::ConnectRetryAction::RetryConnect(vec![0x43, 0x01, 0x99])
        );
        assert!(!fb.exists());
        // Attempt 2 timed out -> attempt 3 bounces idle receiver
        assert_eq!(
            r.awaiting_media_tick(7, 1_000 + 2 * t, true),
            recovery::ConnectRetryAction::BounceReceiver(vec![0x43, 0x01])
        );
        r.started(7, true, 2_000 + 2 * t);
        // Attempt 3 timed out -> Exhausted -> unblock BT fallback!
        assert_eq!(
            r.awaiting_media_tick(7, 2_000 + 3 * t, true),
            recovery::ConnectRetryAction::Exhausted
        );
        assert!(bt.add_fallback(&peer.key));
        assert_eq!(std::fs::read_to_string(&fb).unwrap().trim(), "01:02:03:04:05:06");
        // Streaming clears fallback again.
        assert!(bt.clear_fallback(&peer.key));
        assert!(!fb.exists());
        bt.set_rfcomm_active(None);
        assert!(!rf.exists());
    }

    #[test]
    fn dead_battery_exhaustion_enters_passive_watch_and_rearms_on_uap_activity() {
        let path = std::env::temp_dir().join(format!("mhi2q-multi-pol-{}.conf", std::process::id()));
        std::fs::write(
            &path,
            "version=1\nwireless=1\nusb=1\nauto=1\nbt_guard=1\nlast_used=bt:06:05:04:03:02:01\nknown=bt:06:05:04:03:02:01\nknown=bt:16:15:14:13:12:11\ndenied=bt:26:25:24:23:22:21\n",
        )
        .unwrap();
        let peers = recovery::read_eligible_peers(&path);
        assert_eq!(peers.len(), 2);
        assert_eq!(peers[0].key, "bt:06:05:04:03:02:01");
        assert_eq!(peers[1].key, "bt:16:15:14:13:12:11");

        let mut lost_link = recovery::LostLinkRecovery::default();
        lost_link.arm_cold_start_peers(peers.clone(), 0);
        for now in [2_000u64, 8_000, 22_000] {
            let (g, list) = lost_link.probe_due_peers(now).unwrap();
            assert_eq!(list.len(), 2);
            lost_link.probe_failed(g, false);
        }
        // Exhausted -> silent passive watching mode (zero probes until uap0 activity).
        assert!(lost_link.is_watching());
        assert!(lost_link.probe_due_peers(300_000).is_none());
        // Second phone joins uap0 later -> uap0 watcher re-arms immediately!
        assert!(lost_link.on_uap_activity(peers.clone(), 300_000));
        // Cooldown prevents re-arm spam within 15s.
        let (g4, _) = lost_link.probe_due_peers(300_000).unwrap();
        // Multi-peer discovery matches the second phone!
        let matched = lost_link
            .probe_reachable_peer(g4, Some("bt:16:15:14:13:12:11"), 301_000)
            .unwrap();
        assert_eq!(matched.key, "bt:16:15:14:13:12:11");
        assert_eq!(lost_link.start_succeeded(g4).unwrap().key, "bt:16:15:14:13:12:11");
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn wireless_to_wired_to_wireless_roundtrip_with_live_rfcomm() {
        let path = std::env::temp_dir().join(format!("mhi2q-rt-pol-{}.conf", std::process::id()));
        std::fs::write(&path, "wireless=1\nauto=1\nlast_used=bt:06:05:04:03:02:01\n").unwrap();
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        recovery.reset(Some(11));
        assert!(recovery.offer(11, vec![0x43, 0x01]));
        recovery.started(11, true, 1_000);
        assert!(recovery.observe(11, receiver_control::ReceiverPhase::Streaming, 1_500));
        // USB plugged in -> SI preempts wireless -> ReceiverPhase::Blocked.
        assert!(recovery.observe(11, receiver_control::ReceiverPhase::Blocked, 5_000));
        assert_eq!(recovery.probe_due(20_000, true), None);
        // USB unplugged -> wired_release immediately re-admits live RFCOMM from Blocked!
        assert_eq!(
            apply_wired_release(1, Some(11), true, &mut recovery, &mut lost_link, &path, 30_000),
            RecoveryAction::RfcommStart(11, vec![0x43, 0x01])
        );
        // Second round-trip where policy explicitly denied -> never auto-resumed on wired_release.
        recovery.reset(Some(12));
        assert!(recovery.offer(12, vec![0x43, 0x01]));
        recovery.denied(12);
        assert_eq!(
            apply_wired_release(2, Some(12), true, &mut recovery, &mut lost_link, &path, 40_000),
            RecoveryAction::Nothing
        );
        // Manual HMI tap overrides Denied on live RFCOMM, and arms immediate 0ms probe when RFCOMM is absent even with auto=0!
        assert_eq!(
            apply_manual_connect(1, Some(12), true, &mut recovery, &mut lost_link, &path, 41_000),
            RecoveryAction::RfcommStart(12, vec![0x43, 0x01])
        );
        std::fs::write(&path, "wireless=1\nauto=0\nlast_used=bt:06:05:04:03:02:01\ndenied=bt:06:05:04:03:02:01\n").unwrap();
        assert_eq!(
            apply_manual_connect(2, None, false, &mut recovery, &mut lost_link, &path, 50_000),
            RecoveryAction::Nothing
        );
        let (mg, mpeers) = lost_link.probe_due_peers(50_000).unwrap();
        assert!(lost_link.is_synthetic(mg));
        assert_eq!(mpeers[0].key, "bt:06:05:04:03:02:01");
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn cold_boot_synthetic_start_sends_connect_and_media_active_blocks_uap_spam() {
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, AtomicU8, AtomicUsize, Ordering};

        #[derive(Clone, Default)]
        struct ColdBootOps {
            discovery_costs: Arc<std::sync::Mutex<Vec<Duration>>>,
            connects: Arc<AtomicUsize>,
            probes: Arc<AtomicUsize>,
            phase: Arc<AtomicU8>,
        }
        impl carplay_control::ConnectorOps for ColdBootOps {
            fn discover(
                &self,
                peer: &str,
                _: Duration,
                _: &AtomicBool,
            ) -> Result<carplay_control::Controller, String> {
                assert_eq!(peer, "bt:06:05:04:03:02:01");
                // The network is scripted. Measure only time inside discovery,
                // not SI admission, loop cadence or the DNS-SD timeout budget.
                let begin = Instant::now();
                std::thread::sleep(Duration::from_millis(25));
                self.discovery_costs.lock().unwrap().push(begin.elapsed());
                Ok(carplay_control::Controller {
                    address: "127.0.0.1:7001".parse().unwrap(),
                    host_name: "iphone.local.".into(),
                })
            }
            fn reach(&self, _: &carplay_control::Controller) -> io::Result<()> {
                self.probes.fetch_add(1, Ordering::AcqRel);
                Ok(())
            }
            fn connect(
                &self,
                _: &carplay_control::Controller,
                _: u64,
                _: &str,
                permission: &AtomicBool,
            ) -> io::Result<u16> {
                assert!(permission.load(Ordering::Acquire), "Connect must not be cancelled while Waiting!");
                self.connects.fetch_add(1, Ordering::AcqRel);
                // Simulate iPhone immediately entering AirPlay Streaming after /ctrl-int/1/connect!
                self.phase.store(2, Ordering::Release);
                Ok(200)
            }
            fn pause(&self, permission: &AtomicBool) -> bool {
                permission.load(Ordering::Acquire)
            }
        }

        struct ColdBootReceiver {
            starts: Arc<AtomicUsize>,
            phase: Arc<AtomicU8>,
        }
        impl receiver_control::ReceiverControl for ColdBootReceiver {
            fn start(&mut self, _: u32) -> io::Result<()> {
                self.starts.fetch_add(1, Ordering::AcqRel);
                self.phase.store(1, Ordering::Release);
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                self.phase.store(0, Ordering::Release);
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("cold-boot-id".into())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                Ok(match self.phase.load(Ordering::Acquire) {
                    1 => receiver_control::ReceiverPhase::Waiting,
                    2 => receiver_control::ReceiverPhase::Streaming,
                    _ => receiver_control::ReceiverPhase::Unknown,
                })
            }
        }

        struct IdleBridge {
            stop: Arc<AtomicBool>,
            clock: Arc<std::sync::atomic::AtomicU64>,
        }
        impl Read for IdleBridge {
            fn read(&mut self, _: &mut [u8]) -> io::Result<usize> {
                // Advance only after serve_stream_inner has armed its cold start.
                self.clock.fetch_max(5_000, Ordering::AcqRel);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(10));
                Err(io::Error::from(io::ErrorKind::WouldBlock))
            }
        }
        impl Write for IdleBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let policy_path = std::env::temp_dir().join(format!("mhi2q-cold-e2e-{}.conf", std::process::id()));
        let lease_path = std::env::temp_dir().join(format!("mhi2q-cold-lease-{}.leases", std::process::id()));
        let fb_path = std::env::temp_dir().join(format!("mhi2q-cold-fb-{}", std::process::id()));
        let rf_path = std::env::temp_dir().join(format!("mhi2q-cold-rf-{}", std::process::id()));
        let ready_path = std::env::temp_dir().join(format!("mhi2q-cold-ready-{}", std::process::id()));
        std::fs::write(&policy_path, "wireless=1\nauto=1\nlast_used=bt:06:05:04:03:02:01\n").unwrap();
        std::fs::write(&lease_path, "lease1\n").unwrap();
        // SAFETY: isolated test env vars for unique temp paths.
        unsafe {
            std::env::set_var("CARPLAY_SI_POLICY_PATH", &policy_path);
            std::env::set_var("CP_DHCP_LEASES", &lease_path);
            std::env::set_var("CP_BT_FALLBACK_PATH", &fb_path);
            std::env::set_var("CP_RFCOMM_ACTIVE_PATH", &rf_path);
            std::env::set_var("CP_WIRELESS_READY_PATH", &ready_path);
        }

        let phase = Arc::new(AtomicU8::new(0));
        let starts = Arc::new(AtomicUsize::new(0));
        let ops = ColdBootOps {
            discovery_costs: Default::default(),
            connects: Arc::new(AtomicUsize::new(0)),
            probes: Arc::new(AtomicUsize::new(0)),
            phase: phase.clone(),
        };
        let receiver = receiver_control::ReceiverWorker::new(ColdBootReceiver {
            starts: starts.clone(),
            phase: phase.clone(),
        });
        let stop = Arc::new(AtomicBool::new(false));
        let stop_bg = stop.clone();
        let connects_bg = ops.connects.clone();
        let lease_bg = lease_path.clone();
        let t0 = Instant::now();
        let clock_offset = Arc::new(std::sync::atomic::AtomicU64::new(0));
        let clock_bg = clock_offset.clone();

        let driver = std::thread::spawn(move || {
            let deadline = Instant::now() + Duration::from_secs(5);
            while connects_bg.load(Ordering::Acquire) == 0 && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(10));
            }
            // Now touch lease file repeatedly while Streaming + advance clock > 30s:
            // media_active MUST suppress any new uap0 probe!
            for step in 1..=3u64 {
                clock_bg.store(5_000 + step * 10_000, Ordering::Release);
                let _ = std::fs::write(&lease_bg, format!("lease-update-{step}\n"));
                std::thread::sleep(Duration::from_millis(50));
            }
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = IdleBridge { stop, clock: clock_offset.clone() };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64 + clock_offset.load(Ordering::Acquire),
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(ops.clone()),
        )
        .unwrap();
        driver.join().unwrap();

        assert_eq!(ops.probes.load(Ordering::Acquire), 1, "must probe exactly once (no uap0 spam while Streaming)");
        assert_eq!(starts.load(Ordering::Acquire), 1, "must START receiver once");
        assert_eq!(ops.connects.load(Ordering::Acquire), 1, "media_active must NOT cancel GET /ctrl-int/1/connect while Waiting!");

        let _ = std::fs::remove_file(&policy_path);
        let _ = std::fs::remove_file(&lease_path);
        let _ = std::fs::remove_file(&fb_path);
        let _ = std::fs::remove_file(&rf_path);
        let _ = std::fs::remove_file(&ready_path);
        let costs = ops.discovery_costs.lock().unwrap();
        eprintln!("synthetic reconnect: injected=25ms, discovery={costs:?}, total={:?}", costs.iter().sum::<Duration>());
        assert_eq!(costs.len(), 1, "same synthetic START should not browse twice");
    }

    #[test]
    fn bt_reset_with_retained_streaming_media_keeps_media_active_true() {
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, Ordering};

        struct RetainedStreamingReceiver {
            streaming: Arc<AtomicBool>,
        }
        impl receiver_control::ReceiverControl for RetainedStreamingReceiver {
            fn start(&mut self, _: u32) -> io::Result<()> {
                self.streaming.store(true, Ordering::Release);
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                // Simulate SiReceiverControl retaining live Wi-Fi media across BT disableBluetooth:
                // stop() returns Ok(()) while poll() continues returning Streaming!
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("retained-id".into())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                if self.streaming.load(Ordering::Acquire) {
                    Ok(receiver_control::ReceiverPhase::Streaming)
                } else {
                    Ok(receiver_control::ReceiverPhase::Ended)
                }
            }
        }

        let streaming = Arc::new(AtomicBool::new(false));
        let worker = receiver_control::ReceiverWorker::new(RetainedStreamingReceiver {
            streaming: streaming.clone(),
        });
        worker.start(1).unwrap();
        let deadline = Instant::now() + Duration::from_secs(2);
        while worker.try_result().unwrap().is_none() {
            assert!(Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(5));
        }
        assert!(worker.is_media_active());
        // BT drops -> worker.reset() runs -> media_active MUST remain true immediately!
        worker.reset().unwrap();
        std::thread::sleep(Duration::from_millis(100));
        assert!(
            worker.is_media_active(),
            "Command::Reset must NOT drop media_active to false while SI retains Streaming media"
        );
        // Once media truly ends, next reset/poll clears media_active.
        streaming.store(false, Ordering::Release);
        worker.reset().unwrap();
        let deadline = Instant::now() + Duration::from_secs(2);
        while worker.is_media_active() {
            assert!(Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    #[test]
    fn cancel_probe_preserves_in_flight_synthetic_starting() {
        let mut lost = recovery::LostLinkRecovery::default();
        let peer = receiver_control::PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        lost.arm_cold_start_peers(vec![peer.clone()], 0);
        let (gen_id, _) = lost.probe_due_peers(3_000).unwrap();
        let chosen = lost.probe_reachable_peer(gen_id, Some(&peer.key), 3_100).unwrap();
        assert_eq!(chosen.key, peer.key);
        // Even if media_active triggers cancel_probe() before start_succeeded() drains:
        lost.cancel_probe();
        assert_eq!(
            lost.start_succeeded(gen_id).map(|p| p.key),
            Some(peer.key),
            "cancel_probe() must not drop an in-flight synthetic START result"
        );
    }

    #[test]
    fn bss_not_ready_defers_cold_boot_bt_reconnect_and_probes_until_started() {
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

        struct GatedBridge {
            inbound: VecDeque<u8>,
            sent_connects: Arc<AtomicUsize>,
            stop: Arc<AtomicBool>,
        }
        impl Read for GatedBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                if !self.inbound.is_empty() {
                    let n = buf.len().min(self.inbound.len());
                    for slot in &mut buf[..n] {
                        *slot = self.inbound.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(10));
                Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"))
            }
        }
        impl Write for GatedBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                if buf.first() == Some(&TYPE_CONNECT_REQUEST) {
                    self.sent_connects.fetch_add(1, Ordering::AcqRel);
                }
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let policy_path = std::env::temp_dir().join(format!("cp_bss_gate_policy_{}.conf", std::process::id()));
        std::fs::write(&policy_path, "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let ready_frame = BridgeFrame { kind: TYPE_CONNECT_READY, generation: 0, data: vec![] }.encode().unwrap();
        let sent_connects = Arc::new(AtomicUsize::new(0));
        let stop = Arc::new(AtomicBool::new(false));
        let bss_ready = Arc::new(AtomicBool::new(false));
        let clock_ms = Arc::new(std::sync::atomic::AtomicU64::new(0));
        let ops = carplay_control::testing::ScriptedOps::default();
        let ops_state = Arc::clone(&ops.0);
        let receiver = receiver_control::ReceiverWorker::new(receiver_control::LoopbackReceiverControl::new(5000).unwrap());

        let sent_bg = Arc::clone(&sent_connects);
        let bss_bg = Arc::clone(&bss_ready);
        let stop_bg = Arc::clone(&stop);
        let clock_bg = Arc::clone(&clock_ms);
        let ops_bg = Arc::clone(&ops_state);
        let driver = std::thread::spawn(move || {
            // Advance virtual clock well past cold-start DNS-SD due time (1500 ms) while BSS is down.
            clock_bg.store(5_000, Ordering::Release);
            std::thread::sleep(Duration::from_millis(80));
            assert_eq!(sent_bg.load(Ordering::Acquire), 0, "must not send outbound BT connect before uap0 BSS starts");
            assert_eq!(ops_bg.discoveries.load(Ordering::Acquire), 0, "must not run DNS-SD probe before uap0 BSS starts");
            bss_bg.store(true, Ordering::Release);
            // Advance virtual clock past post-BSS-ready cold-start DNS-SD backoff (1500 ms).
            std::thread::sleep(Duration::from_millis(30));
            clock_bg.store(10_000, Ordering::Release);
            let deadline = Instant::now() + Duration::from_secs(2);
            while (sent_bg.load(Ordering::Acquire) == 0 || ops_bg.discoveries.load(Ordering::Acquire) == 0)
                && Instant::now() < deadline
            {
                std::thread::sleep(Duration::from_millis(10));
            }
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = GatedBridge {
            inbound: ready_frame.into(),
            sent_connects: Arc::clone(&sent_connects),
            stop: Arc::clone(&stop),
        };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let clock_read = Arc::clone(&clock_ms);
        serve_stream_inner(
            &mut bridge,
            || clock_read.load(Ordering::Acquire),
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            Some(&bss_ready),
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(ops),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        assert!(sent_connects.load(Ordering::Acquire) >= 1, "must send outbound BT connect once uap0 BSS starts");
        assert!(ops_state.discoveries.load(Ordering::Acquire) >= 1, "must run DNS-SD probe once uap0 BSS starts");
    }

    #[test]
    fn manual_connect_falls_back_to_dnssd_probe_when_idle_rfcomm_peer_has_no_carplay() {
        let path = std::env::temp_dir().join(format!(
            "mhi2q-manual-idle-rfcomm-{}.conf",
            std::process::id()
        ));
        std::fs::write(
            &path,
            "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n",
        )
        .unwrap();

        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        // Second phone holds RFCOMM generation 3 with 0x4E0D Available, but never sent 0x4300.
        recovery.reset(Some(3));
        assert!(!recovery.is_session_active());
        assert_eq!(
            apply_manual_connect(1, Some(3), true, &mut recovery, &mut lost_link, &path, 10_000),
            RecoveryAction::Nothing
        );
        // Must have fallen back to arming an immediate synthetic DNS-SD probe for last_used!
        let (mg, peers) = lost_link.probe_due_peers(10_000).unwrap();
        assert!(lost_link.is_synthetic(mg));
        assert_eq!(peers[0].key, "bt:54:D4:A9:52:E2:F8");
        // Synthetic probe Reachable must still yield SyntheticStart even while RFCOMM gen 3 is open.
        assert_eq!(
            apply_probe_outcome_with_peer(
                carplay_control::ProbeOutcome::Reachable(mg),
                Some("bt:54:D4:A9:52:E2:F8"),
                true,
                true,
                &mut recovery,
                &mut lost_link,
                10_100,
            ),
            RecoveryAction::SyntheticStart(
                mg,
                "bt:54:D4:A9:52:E2:F8".into(),
                "iPhone".into(),
            )
        );
        let _ = lost_link.start_succeeded(mg);

        // Contrast: when RFCOMM generation 3 actually owns an active CarPlay session,
        // manual connect must NOT arm a fallback DNS-SD probe.
        assert!(recovery.offer(3, vec![0x43, 0x01]));
        assert!(recovery.is_session_active());
        assert_eq!(
            apply_manual_connect(2, Some(3), true, &mut recovery, &mut lost_link, &path, 20_000),
            RecoveryAction::Nothing
        );
        assert!(lost_link.probe_due_peers(20_000).is_none());
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn bss_stop_cancels_and_restart_rearms_bt_reconnect() {
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

        struct CycleBridge {
            inbound: VecDeque<u8>,
            sent_connects: Arc<AtomicUsize>,
            sent_cancels: Arc<AtomicUsize>,
            stop: Arc<AtomicBool>,
        }
        impl Read for CycleBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                if !self.inbound.is_empty() {
                    let n = buf.len().min(self.inbound.len());
                    for slot in &mut buf[..n] {
                        *slot = self.inbound.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(5));
                Err(io::Error::from(io::ErrorKind::WouldBlock))
            }
        }
        impl Write for CycleBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                if let Some(&kind) = buf.first() {
                    if kind == TYPE_CONNECT_REQUEST {
                        self.sent_connects.fetch_add(1, Ordering::AcqRel);
                    } else if kind == TYPE_CONNECT_CANCEL {
                        self.sent_cancels.fetch_add(1, Ordering::AcqRel);
                    }
                }
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> { Ok(()) }
        }

        let policy_path = std::env::temp_dir().join(format!(
            "mhi2q-bss-cycle-{}.conf",
            std::process::id()
        ));
        std::fs::write(&policy_path, "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let ready_frame = BridgeFrame { kind: TYPE_CONNECT_READY, generation: 0, data: vec![] }.encode().unwrap();
        let sent_connects = Arc::new(AtomicUsize::new(0));
        let sent_cancels = Arc::new(AtomicUsize::new(0));
        let stop = Arc::new(AtomicBool::new(false));
        let bss_ready = Arc::new(AtomicBool::new(true));
        let receiver = receiver_control::ReceiverWorker::new(receiver_control::LoopbackReceiverControl::new(5000).unwrap());

        let connects_bg = Arc::clone(&sent_connects);
        let cancels_bg = Arc::clone(&sent_cancels);
        let bss_bg = Arc::clone(&bss_ready);
        let stop_bg = Arc::clone(&stop);
        let driver = std::thread::spawn(move || {
            let wait_for = |counter: &AtomicUsize, target: usize| {
                let deadline = Instant::now() + Duration::from_secs(2);
                while counter.load(Ordering::Acquire) < target && Instant::now() < deadline {
                    std::thread::sleep(Duration::from_millis(10));
                }
            };
            // 1. Initial connect fires while uap0 BSS is up.
            wait_for(&connects_bg, 1);
            // 2. ClampS Off stops uap0 -> must emit TYPE_CONNECT_CANCEL.
            bss_bg.store(false, Ordering::Release);
            wait_for(&cancels_bg, 1);
            let count_while_stopped = connects_bg.load(Ordering::Acquire);
            std::thread::sleep(Duration::from_millis(60));
            assert_eq!(connects_bg.load(Ordering::Acquire), count_while_stopped);
            // 3. Warm wake-up restarts uap0 -> must re-arm and send a fresh connect request.
            bss_bg.store(true, Ordering::Release);
            wait_for(&connects_bg, count_while_stopped + 1);
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = CycleBridge {
            inbound: ready_frame.into(),
            sent_connects: Arc::clone(&sent_connects),
            sent_cancels: Arc::clone(&sent_cancels),
            stop: Arc::clone(&stop),
        };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let t0 = Instant::now();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            Some(&bss_ready),
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        assert!(sent_cancels.load(Ordering::Acquire) >= 1, "must cancel in-flight BT connect when uap0 BSS stops");
        assert!(sent_connects.load(Ordering::Acquire) >= 2, "must re-arm BT connect when uap0 BSS restarts");
    }

    #[test]
    fn bss_gate_standby_pauses_without_bss_monitor_and_wake_is_flagged() {
        use std::sync::atomic::AtomicBool;
        // Default field config: CP_BSS_MONITOR off => no bss_ready flag at all.
        let mut gate = BssGate::new(None, false);
        assert!(gate.poll(None, false) == BssEdge::Ready);
        assert!(gate.poll(None, true) == BssEdge::Stopped, "MMI standby must pause idle recovery");
        assert!(BssGate::is_waiting(None, true));
        assert!(gate.poll(None, true) == BssEdge::StillWaiting);
        assert!(gate.poll(None, false) == BssEdge::BecameReady);
        assert!(gate.woke_from_standby());
        assert!(gate.poll(None, false) == BssEdge::Ready);
        // A real uap0 BSS stop is still reported as non-standby.
        let flag = AtomicBool::new(false);
        assert!(gate.poll(Some(&flag), false) == BssEdge::Stopped);
        flag.store(true, std::sync::atomic::Ordering::Release);
        assert!(gate.poll(Some(&flag), false) == BssEdge::BecameReady);
        assert!(!gate.woke_from_standby());
        // Daemon (re)started while the MMI already sleeps.
        let mut cold = BssGate::new(None, true);
        assert!(cold.poll(None, true) == BssEdge::StillWaiting);
        assert!(cold.poll(None, false) == BssEdge::BecameReady);
        // Standby wake while wifi_ie holds bss_ready=false to restore Custom IE/WMM/TX power
        // must keep woke_from_standby() true until bss_ready returns true.
        flag.store(true, std::sync::atomic::Ordering::Release);
        assert!(gate.poll(Some(&flag), false) == BssEdge::Ready);
        assert!(gate.poll(Some(&flag), true) == BssEdge::Stopped);
        flag.store(false, std::sync::atomic::Ordering::Release);
        assert!(gate.poll(Some(&flag), false) == BssEdge::StillWaiting);
        flag.store(true, std::sync::atomic::Ordering::Release);
        assert!(gate.poll(Some(&flag), false) == BssEdge::BecameReady);
        assert!(gate.woke_from_standby());
    }

    #[test]
    fn mmi_standby_cancels_and_wake_rearms_bt_reconnect_without_bss_monitor() {
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

        struct CycleBridge {
            inbound: VecDeque<u8>,
            sent_connects: Arc<AtomicUsize>,
            sent_cancels: Arc<AtomicUsize>,
            stop: Arc<AtomicBool>,
        }
        impl Read for CycleBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                if !self.inbound.is_empty() {
                    let n = buf.len().min(self.inbound.len());
                    for slot in &mut buf[..n] {
                        *slot = self.inbound.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(5));
                Err(io::Error::from(io::ErrorKind::WouldBlock))
            }
        }
        impl Write for CycleBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                if let Some(&kind) = buf.first() {
                    if kind == TYPE_CONNECT_REQUEST {
                        self.sent_connects.fetch_add(1, Ordering::AcqRel);
                    } else if kind == TYPE_CONNECT_CANCEL {
                        self.sent_cancels.fetch_add(1, Ordering::AcqRel);
                    }
                }
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> { Ok(()) }
        }

        let policy_path = std::env::temp_dir().join(format!(
            "mhi2q-standby-cycle-{}.conf",
            std::process::id()
        ));
        std::fs::write(&policy_path, "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let ready_frame = BridgeFrame { kind: TYPE_CONNECT_READY, generation: 0, data: vec![] }.encode().unwrap();
        let sent_connects = Arc::new(AtomicUsize::new(0));
        let sent_cancels = Arc::new(AtomicUsize::new(0));
        let stop = Arc::new(AtomicBool::new(false));
        let receiver = receiver_control::ReceiverWorker::new(receiver_control::LoopbackReceiverControl::new(5000).unwrap());
        let policy = receiver.policy_sender();

        let connects_bg = Arc::clone(&sent_connects);
        let cancels_bg = Arc::clone(&sent_cancels);
        let stop_bg = Arc::clone(&stop);
        let driver = std::thread::spawn(move || {
            let wait_for = |counter: &AtomicUsize, target: usize| {
                let deadline = Instant::now() + Duration::from_secs(2);
                while counter.load(Ordering::Acquire) < target && Instant::now() < deadline {
                    std::thread::sleep(Duration::from_millis(10));
                }
            };
            wait_for(&connects_bg, 1);
            // MMI_STATE_STANDBY published by Java (standby=1): cancel and stay quiet.
            assert!(policy.set_standby(true));
            wait_for(&cancels_bg, 1);
            let count_while_asleep = connects_bg.load(Ordering::Acquire);
            std::thread::sleep(Duration::from_millis(120));
            assert_eq!(
                connects_bg.load(Ordering::Acquire),
                count_while_asleep,
                "no outbound iAP2 / SI_ACTIVATE while the MMI sleeps"
            );
            // Wake (standby=0): re-arm and dial again.
            assert!(policy.set_standby(false));
            wait_for(&connects_bg, count_while_asleep + 1);
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = CycleBridge {
            inbound: ready_frame.into(),
            sent_connects: Arc::clone(&sent_connects),
            sent_cancels: Arc::clone(&sent_cancels),
            stop: Arc::clone(&stop),
        };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let t0 = Instant::now();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        assert!(sent_cancels.load(Ordering::Acquire) >= 1, "must cancel in-flight BT connect on MMI standby");
        assert!(sent_connects.load(Ordering::Acquire) >= 2, "must re-arm BT connect on MMI wake");
    }

    #[test]
    fn idle_rfcomm_unavailable_and_disconnect_preserve_manual_synthetic_session() {
        use std::sync::{Arc, Mutex};
        use std::sync::atomic::{AtomicBool, AtomicU8, AtomicUsize, Ordering};

        #[derive(Clone, Default)]
        struct ManualOps {
            connects: Arc<AtomicUsize>,
            phase: Arc<AtomicU8>,
        }
        impl carplay_control::ConnectorOps for ManualOps {
            fn discover(
                &self,
                _: &str,
                _: Duration,
                _: &AtomicBool,
            ) -> Result<carplay_control::Controller, String> {
                Ok(carplay_control::Controller {
                    address: "127.0.0.1:7001".parse().unwrap(),
                    host_name: "luka-iphone.local.".into(),
                })
            }
            fn reach(&self, _: &carplay_control::Controller) -> io::Result<()> {
                Ok(())
            }
            fn connect(
                &self,
                _: &carplay_control::Controller,
                _: u64,
                _: &str,
                permission: &AtomicBool,
            ) -> io::Result<u16> {
                assert!(
                    permission.load(Ordering::Acquire),
                    "idle RFCOMM !available must NEVER cancel synthetic /ctrl-int/1/connect"
                );
                self.connects.fetch_add(1, Ordering::AcqRel);
                self.phase.store(2, Ordering::Release); // Streaming
                Ok(200)
            }
            fn pause(&self, _: &AtomicBool) -> bool {
                false
            }
        }

        struct ManualReceiver {
            starts: Arc<AtomicUsize>,
            stops: Arc<AtomicUsize>,
            phase: Arc<AtomicU8>,
            manual_pending: Arc<AtomicBool>,
        }
        impl receiver_control::ReceiverControl for ManualReceiver {
            fn start(&mut self, _: u32) -> io::Result<()> {
                self.starts.fetch_add(1, Ordering::AcqRel);
                self.phase.store(1, Ordering::Release); // Waiting
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                self.stops.fetch_add(1, Ordering::AcqRel);
                self.phase.store(0, Ordering::Release);
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-manual".into())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                Ok(match self.phase.load(Ordering::Acquire) {
                    1 => receiver_control::ReceiverPhase::Waiting,
                    2 => receiver_control::ReceiverPhase::Streaming,
                    _ => receiver_control::ReceiverPhase::Ended,
                })
            }
            fn take_manual_connect(&mut self) -> Option<u32> {
                self.manual_pending.swap(false, Ordering::AcqRel).then_some(1)
            }
        }

        struct ScriptedBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            stop: Arc<AtomicBool>,
        }
        impl Read for ScriptedBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if !q.is_empty() {
                    let n = buf.len().min(q.len());
                    for slot in &mut buf[..n] {
                        *slot = q.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                drop(q);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(5));
                Err(io::Error::from(io::ErrorKind::WouldBlock))
            }
        }
        impl Write for ScriptedBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> { Ok(buf.len()) }
            fn flush(&mut self) -> io::Result<()> { Ok(()) }
        }

        let policy_path = std::env::temp_dir().join(format!(
            "mhi2q-idle-rfcomm-drop-{}.conf",
            std::process::id()
        ));
        std::fs::write(&policy_path, "wireless=1\nauto=0\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let phase = Arc::new(AtomicU8::new(0));
        let starts = Arc::new(AtomicUsize::new(0));
        let stops = Arc::new(AtomicUsize::new(0));
        let manual_pending = Arc::new(AtomicBool::new(false));
        let ops = ManualOps {
            connects: Arc::new(AtomicUsize::new(0)),
            phase: phase.clone(),
        };
        let receiver = receiver_control::ReceiverWorker::new(ManualReceiver {
            starts: starts.clone(),
            stops: stops.clone(),
            phase: phase.clone(),
            manual_pending: manual_pending.clone(),
        });

        let inbound = Arc::new(Mutex::new(VecDeque::new()));
        // Phone B connects on RFCOMM gen=3 (never sends 0x4E0D or 0x4300 -> available == false!).
        let conn_b = BridgeFrame {
            kind: TYPE_CONNECTED,
            generation: 3,
            data: vec![0xa7, 0x79, 0xbd, 0x35, 0x92, 0x00],
        }
        .encode()
        .unwrap();
        inbound.lock().unwrap().extend(conn_b);

        let stop = Arc::new(AtomicBool::new(false));
        let inbound_bg = inbound.clone();
        let manual_bg = manual_pending.clone();
        let connects_bg = ops.connects.clone();
        let stop_bg = stop.clone();
        let driver = std::thread::spawn(move || {
            // Let Phone B attach on RFCOMM (available=false).
            std::thread::sleep(Duration::from_millis(40));
            // User taps Phone A in MMI -> manual connect falls back to DNS-SD probe + synthetic START + /ctrl-int/1/connect!
            manual_bg.store(true, Ordering::Release);
            let deadline = Instant::now() + Duration::from_secs(3);
            while connects_bg.load(Ordering::Acquire) == 0 && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(10));
            }
            assert_eq!(connects_bg.load(Ordering::Acquire), 1, "synthetic connect must succeed despite idle RFCOMM !available");
            // Now Phone B disconnects RFCOMM -> MUST NOT stop Phone A's live synthetic session!
            let disc_b = BridgeFrame {
                kind: TYPE_DISCONNECTED,
                generation: 3,
                data: vec![],
            }
            .encode()
            .unwrap();
            inbound_bg.lock().unwrap().extend(disc_b);
            std::thread::sleep(Duration::from_millis(80));
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = ScriptedBridge {
            inbound,
            stop,
        };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let t0 = Instant::now();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(ops.clone()),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        assert_eq!(starts.load(Ordering::Acquire), 1, "synthetic START should fire once");
        assert_eq!(ops.connects.load(Ordering::Acquire), 1, "synthetic connect must run once");
        assert_eq!(
            stops.load(Ordering::Acquire),
            0,
            "idle RFCOMM disconnect must NOT reset/stop Phone A's live synthetic session"
        );
    }

    #[test]
    fn synthetic_ownership_defers_competing_rfcomm_offer_and_isolates_connector_resets() {
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        let peer_a = receiver_control::PeerIdentity::from_sdk_address([0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8]);
        lost_link.arm_manual_connect_peers(vec![peer_a.clone()], 0);
        let (syn_gen, _) = lost_link.probe_due_peers(0).unwrap();
        let _ = lost_link.probe_reachable_peer(syn_gen, Some(&peer_a.key), 100).unwrap();
        assert!(lost_link.owns_receiver());
        let _ = lost_link.start_succeeded(syn_gen).unwrap();
        assert!(lost_link.owns_receiver());
        assert_eq!(lost_link.active_generation(), Some(syn_gen));

        // Competing RFCOMM phone B sends 0x4300 while A owns receiver -> deferred (Blocked), not Starting.
        recovery.reset(Some(3));
        recovery.defer_offer(3, vec![0x43, 0x01]);
        assert!(!recovery.is_session_active());
        // Once synthetic ownership clears, deferred offer can auto-resume.
        lost_link.clear_active();
        assert!(!lost_link.owns_receiver());
        assert_eq!(recovery.resume_deferred(3, true), Some(vec![0x43, 0x01]));
        assert!(recovery.is_session_active());

        // Re-arm synthetic ownership and verify RFCOMM remember() clears active_gen + active_peer.
        lost_link.arm_manual_connect_peers(vec![peer_a.clone()], 1000);
        let (syn_gen2, _) = lost_link.probe_due_peers(1000).unwrap();
        let _ = lost_link.probe_reachable_peer(syn_gen2, Some(&peer_a.key), 1100).unwrap();
        let _ = lost_link.start_succeeded(syn_gen2).unwrap();
        assert!(lost_link.owns_receiver());
        let peer_b = receiver_control::PeerIdentity::from_sdk_address([0x11, 0x22, 0x33, 0x44, 0x55, 0x66]);
        let idle_rec = recovery::Recovery::default();
        assert!(!rfcomm_owns_semantic(Some(&peer_b), &lost_link, &idle_rec, false, false, None));
        assert!(rfcomm_owns_semantic(Some(&peer_a), &lost_link, &idle_rec, false, false, None));
        assert!(!rfcomm_owns_semantic(Some(&peer_a), &lost_link, &idle_rec, true, false, None));
        lost_link.remember(peer_b.clone());
        assert!(!lost_link.owns_receiver());
        assert_eq!(lost_link.active_generation(), None);
        assert!(rfcomm_owns_semantic(Some(&peer_b), &lost_link, &idle_rec, false, false, None));
        assert!(!rfcomm_owns_semantic(Some(&peer_b), &lost_link, &idle_rec, true, false, None));
        // When RFCOMM-started Phone A retains active media after BT drop, passenger B must be blocked
        // while Phone A itself (if tunnel closed) is still allowed.
        assert!(!rfcomm_owns_semantic(Some(&peer_b), &lost_link, &idle_rec, false, true, Some(&peer_a.key)));
        assert!(!rfcomm_owns_semantic(Some(&peer_b), &lost_link, &idle_rec, false, true, None));
        assert!(rfcomm_owns_semantic(Some(&peer_a), &lost_link, &idle_rec, false, true, Some(&peer_a.key)));

        // ConnectorSlot::reset_if_generation never cancels another generation's task.
        let mut slot = carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default());
        slot.start(carplay_control::testing::config(), peer_a.key, syn_gen);
        assert_eq!(slot.active_generation(), Some(syn_gen));
        assert!(!slot.reset_if_generation(3));
        assert_eq!(slot.active_generation(), Some(syn_gen));
        assert!(slot.reset_if_generation(syn_gen));
        assert_eq!(slot.active_generation(), None);
    }

    #[test]
    fn rfcomm_drop_during_inflight_synthetic_probe_preserves_probe_without_wedging() {
        use std::sync::{Arc, Mutex};
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

        struct SlowProbeOps {
            release_probe: Arc<AtomicBool>,
            probe_started: Arc<AtomicBool>,
            connects: Arc<AtomicUsize>,
        }
        impl Clone for SlowProbeOps {
            fn clone(&self) -> Self {
                Self {
                    release_probe: Arc::clone(&self.release_probe),
                    probe_started: Arc::clone(&self.probe_started),
                    connects: Arc::clone(&self.connects),
                }
            }
        }
        impl carplay_control::ConnectorOps for SlowProbeOps {
            fn discover(
                &self,
                _peer: &str,
                _timeout: Duration,
                permission: &AtomicBool,
            ) -> Result<carplay_control::Controller, String> {
                self.probe_started.store(true, Ordering::Release);
                let deadline = Instant::now() + Duration::from_secs(2);
                while !self.release_probe.load(Ordering::Acquire) && Instant::now() < deadline {
                    std::thread::sleep(Duration::from_millis(5));
                }
                assert!(
                    permission.load(Ordering::Acquire),
                    "mid-probe idle RFCOMM drop must NOT cancel in-flight synthetic probe"
                );
                Ok(carplay_control::Controller {
                    address: "127.0.0.1:7001".parse().unwrap(),
                    host_name: "luka-iphone.local.".into(),
                })
            }
            fn reach(&self, _: &carplay_control::Controller) -> io::Result<()> {
                Ok(())
            }
            fn connect(
                &self,
                _: &carplay_control::Controller,
                _: u64,
                _: &str,
                permission: &AtomicBool,
            ) -> io::Result<u16> {
                assert!(permission.load(Ordering::Acquire));
                self.connects.fetch_add(1, Ordering::AcqRel);
                Ok(200)
            }
            fn pause(&self, _: &AtomicBool) -> bool {
                false
            }
        }

        struct ManualControl {
            manual_trigger: Arc<AtomicBool>,
            starts: Arc<AtomicUsize>,
        }
        impl receiver_control::ReceiverControl for ManualControl {
            fn start(&mut self, _: u32) -> io::Result<()> {
                self.starts.fetch_add(1, Ordering::AcqRel);
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-mid-probe".into())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                if self.starts.load(Ordering::Acquire) > 0 {
                    Ok(receiver_control::ReceiverPhase::Waiting)
                } else {
                    Ok(receiver_control::ReceiverPhase::Ended)
                }
            }
            fn take_manual_connect(&mut self) -> Option<u32> {
                if self.manual_trigger.swap(false, Ordering::AcqRel) {
                    Some(1)
                } else {
                    None
                }
            }
        }

        struct ScriptedBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            stop: Arc<AtomicBool>,
        }
        impl Read for ScriptedBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if !q.is_empty() {
                    let n = buf.len().min(q.len());
                    for slot in &mut buf[..n] {
                        *slot = q.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                drop(q);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(10));
                Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"))
            }
        }
        impl Write for ScriptedBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let policy_path = std::env::temp_dir().join(format!(
            "cp_rfcomm_drop_mid_probe_{}.conf",
            std::process::id()
        ));
        std::fs::write(&policy_path, "wireless=1\nauto=0\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let manual_trigger = Arc::new(AtomicBool::new(false));
        let starts = Arc::new(AtomicUsize::new(0));
        let receiver = receiver_control::ReceiverWorker::new(ManualControl {
            manual_trigger: Arc::clone(&manual_trigger),
            starts: Arc::clone(&starts),
        });

        let release_probe = Arc::new(AtomicBool::new(false));
        let probe_started = Arc::new(AtomicBool::new(false));
        let connects = Arc::new(AtomicUsize::new(0));
        let ops = SlowProbeOps {
            release_probe: Arc::clone(&release_probe),
            probe_started: Arc::clone(&probe_started),
            connects: Arc::clone(&connects),
        };

        let conn_b = BridgeFrame {
            kind: TYPE_CONNECTED,
            generation: 5,
            data: vec![0x66, 0x55, 0x44, 0x33, 0x22, 0x11],
        }
        .encode()
        .unwrap();
        let inbound = Arc::new(Mutex::new(VecDeque::from(conn_b)));
        let stop = Arc::new(AtomicBool::new(false));

        let inbound_bg = Arc::clone(&inbound);
        let manual_bg = Arc::clone(&manual_trigger);
        let started_bg = Arc::clone(&probe_started);
        let release_bg = Arc::clone(&release_probe);
        let connects_bg = Arc::clone(&connects);
        let stop_bg = Arc::clone(&stop);
        let driver = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(40));
            // User taps Phone A while idle RFCOMM B is connected -> launches synthetic probe.
            manual_bg.store(true, Ordering::Release);
            let deadline = Instant::now() + Duration::from_secs(4);
            while !started_bg.load(Ordering::Acquire) && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(10));
            }
            if !started_bg.load(Ordering::Acquire) {
                stop_bg.store(true, Ordering::Release);
                panic!("synthetic probe must start");
            }
            // Idle RFCOMM B disconnects MID-PROBE (before probe finishes, owns_receiver==false).
            let disc_b = BridgeFrame {
                kind: TYPE_DISCONNECTED,
                generation: 5,
                data: vec![],
            }
            .encode()
            .unwrap();
            inbound_bg.lock().unwrap().extend(disc_b);
            std::thread::sleep(Duration::from_millis(50));
            // Now let the synthetic probe complete -> must STILL reach START + /ctrl-int/1/connect!
            release_bg.store(true, Ordering::Release);
            let deadline2 = Instant::now() + Duration::from_secs(3);
            while connects_bg.load(Ordering::Acquire) == 0 && Instant::now() < deadline2 {
                std::thread::sleep(Duration::from_millis(10));
            }
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = ScriptedBridge { inbound, stop };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let t0 = Instant::now();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(ops),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        assert_eq!(starts.load(Ordering::Acquire), 1, "synthetic START must succeed after mid-probe RFCOMM drop");
        assert_eq!(connects.load(Ordering::Acquire), 1, "synthetic connect must fire without probing wedge");
    }

    #[test]
    fn detached_gen0_ended_rearms_bt_reconnect_and_lost_link() {
        use std::sync::{Arc, Mutex};
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

        struct DetachedPhaseControl {
            phase: Arc<Mutex<receiver_control::ReceiverPhase>>,
        }
        impl receiver_control::ReceiverControl for DetachedPhaseControl {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                Ok(*self.phase.lock().unwrap())
            }
        }

        struct RecBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            sent_connects: Arc<AtomicUsize>,
            stop: Arc<AtomicBool>,
        }
        impl Read for RecBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if !q.is_empty() {
                    let n = buf.len().min(q.len());
                    for slot in &mut buf[..n] {
                        *slot = q.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                drop(q);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(10));
                Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"))
            }
        }
        impl Write for RecBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                if buf.first() == Some(&TYPE_CONNECT_REQUEST) {
                    self.sent_connects.fetch_add(1, Ordering::AcqRel);
                }
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let policy_path = std::env::temp_dir().join(format!(
            "cp_gen0_ended_rearm_{}.conf",
            std::process::id()
        ));
        std::fs::write(&policy_path, "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let phase = Arc::new(Mutex::new(receiver_control::ReceiverPhase::Streaming));
        let receiver = receiver_control::ReceiverWorker::new(DetachedPhaseControl {
            phase: Arc::clone(&phase),
        });
        let inbound = Arc::new(Mutex::new(VecDeque::new()));
        let sent_connects = Arc::new(AtomicUsize::new(0));
        let stop = Arc::new(AtomicBool::new(false));

        let phase_bg = Arc::clone(&phase);
        let inbound_bg = Arc::clone(&inbound);
        let sent_bg = Arc::clone(&sent_connects);
        let stop_bg = Arc::clone(&stop);
        let driver = std::thread::spawn(move || {
            // Let the first 2s heartbeat publish Streaming -> media_active=true.
            std::thread::sleep(Duration::from_millis(2150));
            // Deliver TYPE_CONNECT_READY while retained media is Streaming: occupied=true cancels/suppresses BT connect.
            let ready = BridgeFrame { kind: TYPE_CONNECT_READY, generation: 0, data: vec![] }
                .encode()
                .unwrap();
            inbound_bg.lock().unwrap().extend(ready);
            std::thread::sleep(Duration::from_millis(200));
            assert_eq!(sent_bg.load(Ordering::Acquire), 0, "no BT connect while retained media is Streaming");
            // Retained media ends with generation=0 (detached after RFCOMM reset) -> must re-arm bt_reconnect!
            *phase_bg.lock().unwrap() = receiver_control::ReceiverPhase::Ended;
            let deadline = Instant::now() + Duration::from_secs(5);
            while sent_bg.load(Ordering::Acquire) == 0 && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(20));
            }
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = RecBridge {
            inbound,
            sent_connects: Arc::clone(&sent_connects),
            stop: Arc::clone(&stop),
        };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let t0 = Instant::now();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        assert!(
            sent_connects.load(Ordering::Acquire) >= 1,
            "detached gen=0 Ended must re-arm bt_reconnect and send outbound connect"
        );
    }

    #[test]
    fn wired_release_during_bss_stop_marks_deferred_without_stranding_starting() {
        let mut recovery = recovery::Recovery::default();
        recovery.reset(Some(9));
        // RFCOMM offer starts, then USB CarPlay preempts it -> Stage::Blocked.
        assert!(recovery.offer(9, vec![0x43, 0x01]));
        recovery.started(9, true, 100);
        assert!(recovery.observe(9, receiver_control::ReceiverPhase::Blocked, 200));
        assert!(!recovery.is_session_active());

        // Wired release occurs while uap0 BSS is stopped: mark_deferred keeps stage
        // in Blocked (never Starting) and marks deferred=true so BSS restart resumes it.
        assert!(recovery.mark_deferred(9, true));
        assert!(!recovery.is_session_active());
        // Manual tap would still work too, and auto-resume returns the saved reply exactly once.
        assert_eq!(recovery.resume_deferred(9, true), Some(vec![0x43, 0x01]));
        assert!(recovery.is_session_active());
        assert_eq!(recovery.resume_deferred(9, true), None);
    }

    #[test]
    fn synthetic_start_clears_cross_peer_cached_id_and_rejects_stale_synthetic_phases() {
        let mut lost_link = recovery::LostLinkRecovery::default();
        let peer_a = receiver_control::PeerIdentity::from_sdk_address([0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8]);
        let peer_b = receiver_control::PeerIdentity::from_sdk_address([0x11, 0x22, 0x33, 0x44, 0x55, 0x66]);

        lost_link.arm_manual_connect_peers(vec![peer_a.clone()], 0);
        let (gen1, _) = lost_link.probe_due_peers(0).unwrap();
        let _ = lost_link.probe_reachable_peer(gen1, Some(&peer_a.key), 100).unwrap();
        assert!(lost_link.owns_generation(gen1));
        assert!(!lost_link.owns_generation(gen1.wrapping_add(1)));
        let _ = lost_link.start_succeeded(gen1).unwrap();
        assert!(lost_link.owns_generation(gen1));
        // While active synthetic session owns SI, manual tap must not re-arm a duplicate probe.
        assert!(!lost_link.arm_manual_connect_peers(vec![peer_a.clone()], 200));
        // Stale synthetic generation is rejected by owns_generation.
        let stale_gen = gen1.wrapping_sub(1).max(0x8000_0001);
        if stale_gen != gen1 {
            assert!(!lost_link.owns_generation(stale_gen));
        }

        // Cross-peer SyntheticStart clears installed RFCOMM identification while retaining
        // the cached bytes so a subsequent RfcommStart for peer B can reinstall them.
        let receiver = receiver_control::ReceiverWorker::new(
            receiver_control::LoopbackReceiverControl::new(5000).unwrap(),
        );
        let mut pending_starts = VecDeque::new();
        let mut cached_id = CachedRfcommId::default();
        cached_id.set(7u32, vec![0x40, 0x00, 0x00, 0x04], true);
        let mut pending_connects = PendingConnectSlots::default();
        run_recovery_action(
            RecoveryAction::SyntheticStart(gen1, peer_a.key.clone(), peer_a.name.clone()),
            Some(&peer_b),
            &receiver,
            &mut pending_starts,
            &mut lost_link,
            &mut cached_id,
            &mut pending_connects,
        )
        .unwrap();
        assert_eq!(cached_id.entry.as_ref().map(|e| e.installed), Some(false));
    }

    #[test]
    fn hmi_startup_gate_waits_for_startup_finished_flag_and_fails_open() {
        let dir = std::env::temp_dir().join(format!("mhi2q-hmi-gate-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let flag = dir.join("startupFinishedFlag");

        // Waiting while flag is absent (even if carplay_settings exists elsewhere).
        let mut gate = HmiStartupGate::new(flag.clone(), 5_000);
        assert!(gate.is_waiting(5_000));
        assert!(gate.is_waiting(39_999));

        // Creating the flag immediately opens the gate without waiting for fallback.
        std::fs::write(&flag, b"").unwrap();
        assert!(!gate.is_waiting(20_000));
        // Once open, stays open even if flag is later removed.
        let _ = std::fs::remove_file(&flag);
        assert!(!gate.is_waiting(21_000));

        // Fallback opens at started_ms + 35_000 ms if flag never appears.
        let mut fallback_gate = HmiStartupGate::new(flag.clone(), 10_000);
        assert!(fallback_gate.is_waiting(44_999));
        assert!(!fallback_gate.is_waiting(45_000));

        // Java SettingsSrv (:19811) connected opens the gate after HMI_SETTINGS_SETTLE_MS (2s).
        let mut settings_gate = HmiStartupGate::new(flag.clone(), 10_000);
        assert!(settings_gate.is_waiting_with(27_000, false));
        assert!(settings_gate.is_waiting_with(28_000, true));
        assert!(settings_gate.is_waiting_with(28_000 + HMI_SETTINGS_SETTLE_MS - 1, true));
        assert!(!settings_gate.is_waiting_with(28_000 + HMI_SETTINGS_SETTLE_MS, true));
        assert!(!settings_gate.is_waiting_with(28_000 + HMI_SETTINGS_SETTLE_MS + 1, false));

        // Explicit manual HMI tap opens the gate immediately.
        let mut manual_gate = HmiStartupGate::new(flag, 10_000);
        assert!(manual_gate.is_waiting(12_000));
        manual_gate.mark_ready("manual HMI tap");
        assert!(!manual_gate.is_waiting(12_001));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn uplink_startup_gate_waits_only_when_wifi_internet_enabled_or_times_out() {
        let dir = std::env::temp_dir().join(format!("mhi2q-uplink-gate-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let dhcp_opts = dir.join("dhcp.opts");
        let dhcp2_opts = dir.join("dhcp2.opts");
        let ppp1 = dir.join("ppp_connected");
        let ppp2 = dir.join("ppp2_connected");
        let uselocalnet = dir.join("uselocalnet");
        std::fs::write(&dhcp_opts, "3\n").unwrap();

        // wifi_internet=0 never waits even if eSIM is still down.
        let mut gate = UplinkStartupGate::new(
            dhcp_opts.clone(),
            dhcp2_opts.clone(),
            ppp1.clone(),
            ppp2.clone(),
            uselocalnet.clone(),
            0,
            UPLINK_WAIT_FALLBACK_MS,
        );
        assert!(!gate.is_waiting_with(1_000, false, false));

        // EU single-APN SIM (ecm1 DOWN): pre-WAN dhcp2.opts guard keeps gate closed
        // until guard is removed + 0x8032 applied.
        std::fs::write(&dhcp2_opts, "3\n").unwrap();
        assert!(gate.is_waiting_detailed(1_000, true, false, false));
        std::fs::remove_file(&dhcp_opts).unwrap();
        std::fs::write(&ppp1, "").unwrap();
        assert!(gate.is_waiting_detailed(1_500, true, true, false));
        std::fs::remove_file(&dhcp2_opts).unwrap();
        assert!(gate.is_waiting_detailed(2_000, true, false, false));
        assert!(!gate.is_waiting_detailed(2_500, true, true, false));

        // US dual-APN eSIM (ecm1 IFF_UP): ppp_connected alone must keep waiting until ppp2_connected
        // and dhcp2.opts carries stock DNS (not our "3" guard), covering real ~93-100s cold boot.
        std::fs::write(&dhcp2_opts, "3\n").unwrap();
        let mut dual_gate = UplinkStartupGate::new(
            dhcp_opts.clone(),
            dhcp2_opts.clone(),
            ppp1.clone(),
            ppp2.clone(),
            uselocalnet.clone(),
            0,
            UPLINK_WAIT_FALLBACK_MS,
        );
        assert!(dual_gate.is_waiting_detailed(43_000, true, true, true));
        assert!(dual_gate.is_waiting_detailed(95_000, true, true, true));
        std::fs::write(&dhcp2_opts, "6,10.0.0.1,10.173.189.1\n").unwrap();
        std::fs::write(&ppp2, "").unwrap();
        assert!(!dual_gate.is_waiting_detailed(99_000, true, true, true));

        // No SIM / offline garage (dhcp.opts still present, ecm1 DOWN): fails open early at 45s.
        std::fs::write(&dhcp_opts, "3\n").unwrap();
        let mut no_sim_gate = UplinkStartupGate::new(
            dhcp_opts.clone(),
            dhcp2_opts.clone(),
            dir.join("missing_ppp1"),
            dir.join("missing_ppp2"),
            dir.join("missing_localnet"),
            0,
            UPLINK_WAIT_FALLBACK_MS,
        );
        assert!(no_sim_gate.is_waiting_detailed(UPLINK_WAIT_NO_MODEM_FALLBACK_MS - 1, true, false, false));
        assert!(!no_sim_gate.is_waiting_detailed(UPLINK_WAIT_NO_MODEM_FALLBACK_MS, true, false, false));

        // Active modem (!dhcp.opts or ecm1 UP) gets the full 125s fallback budget.
        let mut slow_esim_gate = UplinkStartupGate::new(
            dhcp_opts.clone(),
            dhcp2_opts.clone(),
            dir.join("missing_ppp1"),
            dir.join("missing_ppp2"),
            dir.join("missing_localnet"),
            0,
            UPLINK_WAIT_FALLBACK_MS,
        );
        assert!(slow_esim_gate.is_waiting_detailed(UPLINK_WAIT_NO_MODEM_FALLBACK_MS, true, false, true));
        assert!(slow_esim_gate.is_waiting_detailed(95_000, true, false, true));
        assert!(slow_esim_gate.is_waiting_detailed(UPLINK_WAIT_FALLBACK_MS - 1, true, false, true));
        assert!(!slow_esim_gate.is_waiting_detailed(UPLINK_WAIT_FALLBACK_MS, true, false, true));

        // Manual HMI tap opens the uplink gate immediately.
        let mut manual_gate = UplinkStartupGate::new(
            dhcp_opts,
            dhcp2_opts,
            ppp1,
            ppp2,
            uselocalnet,
            0,
            UPLINK_WAIT_FALLBACK_MS,
        );
        // ecm1 IFF_UP query is throttled to UPLINK_ECM1_POLL_INTERVAL_MS (500ms) so the
        // 20ms main loop does not hammer QNX io-pkt with getifaddrs().
        let mut ecm1_calls = 0usize;
        assert!(!manual_gate.poll_ecm1_up(1_000, || {
            ecm1_calls += 1;
            false
        }));
        assert!(!manual_gate.poll_ecm1_up(1_000 + UPLINK_ECM1_POLL_INTERVAL_MS - 1, || {
            ecm1_calls += 1;
            true
        }));
        assert_eq!(ecm1_calls, 1);
        assert!(manual_gate.poll_ecm1_up(1_000 + UPLINK_ECM1_POLL_INTERVAL_MS, || {
            ecm1_calls += 1;
            true
        }));
        assert_eq!(ecm1_calls, 2);

        assert!(manual_gate.is_waiting_with(5_000, true, false));
        manual_gate.mark_ready("manual HMI tap");
        assert!(!manual_gate.is_waiting_with(5_001, true, false));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn pending_new_probe_defers_across_occupied_expires_and_forgets_peer() {
        let peer_a = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06];
        let peer_b = [0x11, 0x12, 0x13, 0x14, 0x15, 0x16];
        let mut pending = PendingNewProbe::default();

        // While occupied, probe stays buffered and is dispatched once idle inside TTL.
        pending.defer(peer_a, 1_000);
        assert_eq!(pending.take_ready(2_000, true), None);
        assert_eq!(pending.take_ready(2_000, false), Some(peer_a));
        assert_eq!(pending.take_ready(2_001, false), None);

        // Past NEW_PROBE_DEFER_MS TTL, stale probe is discarded cleanly.
        pending.defer(peer_a, 10_000);
        assert_eq!(
            pending.take_ready(10_000 + NEW_PROBE_DEFER_MS + 1, false),
            None
        );

        // Forgetting the buffered peer clears only that peer.
        pending.defer(peer_a, 50_000);
        pending.forget_peer("bt:11:12:13:14:15:16");
        assert_eq!(pending.take_ready(51_000, true), None);
        pending.forget_peer("bt:01:02:03:04:05:06");
        assert_eq!(pending.take_ready(51_000, false), None);

        // A newer probe overwrites an older buffered probe.
        pending.defer(peer_a, 60_000);
        pending.defer(peer_b, 61_000);
        assert_eq!(pending.take_ready(62_000, false), Some(peer_b));
    }

    #[test]
    fn authenticated_wifi_tunnel_disconnects_same_peer_rfcomm_without_retriggering_bt() {
        use std::net::{TcpListener, TcpStream};
        use std::sync::{Arc, Mutex};
        use std::sync::atomic::{AtomicBool, Ordering};

        #[derive(Clone, Default)]
        struct TestAuth;
        impl control::AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![0x30, 0x82, 0x01, 0x00])
            }
            fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
                Ok(challenge.to_vec())
            }
        }

        struct StreamingReceiverControl;
        impl receiver_control::ReceiverControl for StreamingReceiverControl {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-123".into())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                Ok(receiver_control::ReceiverPhase::Streaming)
            }
        }

        struct InspectBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            outbound: Arc<Mutex<Vec<BridgeFrame>>>,
            stop: Arc<AtomicBool>,
        }
        impl Read for InspectBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if !q.is_empty() {
                    let n = buf.len().min(q.len());
                    for slot in &mut buf[..n] {
                        *slot = q.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                drop(q);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(10));
                Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"))
            }
        }
        impl Write for InspectBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                let mut dec = FrameDecoder::default();
                if let Ok(frames) = dec.feed(buf) {
                    self.outbound.lock().unwrap().extend(frames);
                }
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        fn csm(id: u16, body: &[u8]) -> Vec<u8> {
            let len = (6 + body.len()) as u16;
            let mut out = vec![0x40, 0x40];
            out.extend_from_slice(&len.to_be_bytes());
            out.extend_from_slice(&id.to_be_bytes());
            out.extend_from_slice(body);
            out
        }

        // First verify helper throttling semantics directly.
        assert!(rfcomm_disconnect_due(None, 3, 100));
        assert!(!rfcomm_disconnect_due(Some((3, 100)), 3, 4_999));
        assert!(rfcomm_disconnect_due(Some((3, 100)), 3, 5_100));
        assert!(rfcomm_disconnect_due(Some((3, 100)), 5, 101));

        // The link stays up while the music starts; a gap or a new link starts over.
        let mut hold = None;
        assert!(!rfcomm_hold_over(&mut hold, true, 3, 1_000));
        assert!(!rfcomm_hold_over(&mut hold, true, 3, 1_299));
        assert!(rfcomm_hold_over(&mut hold, true, 3, 1_300));
        assert!(!rfcomm_hold_over(&mut hold, false, 3, 1_301));
        assert!(!rfcomm_hold_over(&mut hold, true, 3, 1_400));
        assert!(!rfcomm_hold_over(&mut hold, true, 5, 1_800));
        assert!(rfcomm_hold_over(&mut hold, true, 5, 2_100));

        let policy_path = std::env::temp_dir().join(format!(
            "cp_wifi_disconnect_rfcomm_{}.conf",
            std::process::id()
        ));
        std::fs::write(
            &policy_path,
            "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n",
        )
        .unwrap();

        let peer_a_sdk = [0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8];
        let peer_b_sdk = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66];
        let peer_a = receiver_control::PeerIdentity::from_sdk_address(peer_a_sdk);

        let receiver = receiver_control::ReceiverWorker::new(StreamingReceiverControl);
        // Simulate active streaming session owned by peer A.
        receiver.set_peer(Some(peer_a)).unwrap();
        receiver.start(3).unwrap();
        let deadline = Instant::now() + Duration::from_secs(4);
        while !receiver.is_streaming() && Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(20));
        }
        assert!(receiver.is_streaming());

        let tunnel_listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let tunnel_addr = tunnel_listener.local_addr().unwrap();
        tunnel_listener.set_nonblocking(true).unwrap();

        let inbound = Arc::new(Mutex::new(VecDeque::new()));
        let outbound = Arc::new(Mutex::new(Vec::<BridgeFrame>::new()));
        let stop = Arc::new(AtomicBool::new(false));

        // 1. Connect graft ready + peer A on RFCOMM gen=3.
        {
            let mut q = inbound.lock().unwrap();
            q.extend(
                BridgeFrame {
                    kind: TYPE_CONNECT_READY,
                    generation: 0,
                    data: vec![],
                }
                .encode()
                .unwrap(),
            );
            q.extend(
                BridgeFrame {
                    kind: TYPE_CONNECTED,
                    generation: 3,
                    data: peer_a_sdk.to_vec(),
                }
                .encode()
                .unwrap(),
            );
        }

        let inbound_bg = Arc::clone(&inbound);
        let outbound_bg = Arc::clone(&outbound);
        let stop_bg = Arc::clone(&stop);
        let driver = std::thread::spawn(move || {
            // 2. Open Wi-Fi iAPChannel tunnel and complete 0x1D02 + 0xAA05 auth.
            let mut sock = TcpStream::connect(tunnel_addr).unwrap();
            sock.set_nonblocking(true).unwrap();
            let mut phone_link = LinkEngine::new(LinkConfig {
                max_outgoing: 4,
                control_version: 2,
                zero_ack: true,
                ..LinkConfig::default()
            });
            phone_link.start(false, 0);
            let mut phone_csm = control::CsmReader::default();
            let mut sent_req_ident = false;
            let mut sent_auth_req = false;
            let mut sent_auth_ok = false;
            let mut saw_disconnect_gen3 = false;
            let mut sent_passenger_b = false;
            let start = Instant::now();
            while start.elapsed() < Duration::from_secs(4) {
                let now = start.elapsed().as_millis() as u64;
                let mut buf = [0u8; 4096];
                while let Ok(n) = sock.read(&mut buf) {
                    if n == 0 {
                        break;
                    }
                    phone_link.feed(&buf[..n], now);
                }
                phone_link.advance_time(now);
                while let Some(ev) = phone_link.poll_event() {
                    if let Event::Control(bytes) = ev {
                        for f in phone_csm.push(&bytes).unwrap() {
                            match control::message_id(&f).unwrap() {
                                0x1D01 => {
                                    phone_link.send(CONTROL_SESSION_ID, csm(0x1D02, &[]), now);
                                    if !sent_auth_req {
                                        sent_auth_req = true;
                                        phone_link.send(CONTROL_SESSION_ID, csm(0xAA00, &[]), now);
                                    }
                                }
                                0xAA01 if !sent_auth_ok => {
                                    sent_auth_ok = true;
                                    phone_link.send(CONTROL_SESSION_ID, csm(0xAA05, &[]), now);
                                }
                                _ => {}
                            }
                        }
                    }
                }
                if phone_link.state() == LinkState::Normal && !sent_req_ident {
                    sent_req_ident = true;
                    phone_link.send(CONTROL_SESSION_ID, csm(0x1D00, &[]), now);
                }
                let out = phone_link.take_output();
                if !out.is_empty() {
                    let _ = sock.write_all(&out);
                }

                if !saw_disconnect_gen3 {
                    let got = outbound_bg
                        .lock()
                        .unwrap()
                        .iter()
                        .any(|f| f.kind == TYPE_DISCONNECTED && f.generation == 3);
                    if got {
                        saw_disconnect_gen3 = true;
                        // Simulate graft acknowledging RFCOMM gen=3 closed.
                        inbound_bg.lock().unwrap().extend(
                            BridgeFrame {
                                kind: TYPE_DISCONNECTED,
                                generation: 3,
                                data: vec![],
                            }
                            .encode()
                            .unwrap(),
                        );
                    }
                } else if !sent_passenger_b {
                    std::thread::sleep(Duration::from_millis(80));
                    sent_passenger_b = true;
                    // Passenger phone B connects over RFCOMM gen=5: must NOT be disconnected!
                    inbound_bg.lock().unwrap().extend(
                        BridgeFrame {
                            kind: TYPE_CONNECTED,
                            generation: 5,
                            data: peer_b_sdk.to_vec(),
                        }
                        .encode()
                        .unwrap(),
                    );
                    std::thread::sleep(Duration::from_millis(120));
                    break;
                }
                std::thread::sleep(Duration::from_millis(10));
            }
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = InspectBridge {
            inbound,
            outbound: Arc::clone(&outbound),
            stop,
        };
        let mut tunnel = iap_tunnel::TunnelServer::<TestAuth>::default();
        let t0 = Instant::now();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || TestAuth,
            &receiver,
            Some(&tunnel_listener),
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        )
        .unwrap();
        driver.join().unwrap();

        let _ = std::fs::remove_file(&policy_path);
        let frames = outbound.lock().unwrap();
        assert!(
            frames
                .iter()
                .any(|f| f.kind == TYPE_DISCONNECTED && f.generation == 3),
            "daemon must disconnect active CarPlay peer RFCOMM gen=3 once Wi-Fi iAPChannel authenticates; got {frames:?}"
        );
        assert!(
            !frames
                .iter()
                .any(|f| f.kind == TYPE_DISCONNECTED && f.generation == 5),
            "daemon must NEVER disconnect passenger phone B RFCOMM gen=5; got {frames:?}"
        );
        assert!(
            !frames.iter().any(|f| f.kind == TYPE_CONNECT_REQUEST),
            "daemon must NOT trigger bt_reconnect after intentional RFCOMM disconnect during streaming; got {frames:?}"
        );
    }

    #[test]
    fn manual_connect_clears_fallback_and_arms_bt_reconnect_with_auto_zero() {
        let base = std::env::temp_dir().join(format!("mhi2q-manual-bt-{}", std::process::id()));
        let policy_path = base.with_extension("policy");
        let fallback_path = base.with_extension("fallback");
        let rfcomm_path = base.with_extension("rfcomm");
        std::fs::write(
            &policy_path,
            "wireless=1\nauto=0\nlast_used=bt:01:02:03:04:05:06\nknown=bt:11:12:13:14:15:16\n",
        )
        .unwrap();

        let mut bt_runtime = recovery::BtRuntimeState::new(fallback_path.clone(), rfcomm_path);
        assert!(bt_runtime.add_fallback("bt:01:02:03:04:05:06"));
        assert!(bt_runtime.add_fallback("bt:11:12:13:14:15:16"));
        let mut bt_reconnect = bt_reconnect::BtReconnect::default();
        bt_reconnect.ready(0);
        assert_eq!(bt_reconnect.tick(0, false, &policy_path), None);
        let lost_link = recovery::LostLinkRecovery::default();

        assert!(prepare_manual_connect_bt(
            1,
            None,
            Some("bt:01:02:03:04:05:06"),
            &lost_link,
            &mut bt_runtime,
            &mut bt_reconnect,
            &policy_path,
            100,
        )
        .is_none());
        let fb_after = std::fs::read_to_string(&fallback_path).unwrap();
        assert!(!fb_after.contains("06:05:04:03:02:01"));
        assert!(fb_after.contains("16:15:14:13:12:11"));
        let dial = bt_reconnect.tick(100, false, &policy_path).unwrap();
        assert_eq!(dial.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(dial.data, [1, 2, 3, 4, 5, 6]);

        // Unspecified peer tap clears all remaining fallback entries.
        assert!(prepare_manual_connect_bt(
            2,
            None,
            None,
            &lost_link,
            &mut bt_runtime,
            &mut bt_reconnect,
            &policy_path,
            200,
        )
        .is_none());
        assert!(!fallback_path.exists());

        let _ = std::fs::remove_file(&policy_path);
        let _ = std::fs::remove_file(&fallback_path);
    }

    #[test]
    fn wake_signal_clears_fallback_and_rearms_idle_bt_and_lost_link() {
        let base = std::env::temp_dir().join(format!("mhi2q-wake-signal-{}", std::process::id()));
        let policy_path = base.with_extension("policy");
        let fallback_path = base.with_extension("fallback");
        let rfcomm_path = base.with_extension("rfcomm");
        std::fs::write(&policy_path, "wireless=1\nlast_used=bt:01:02:03:04:05:06\n").unwrap();

        let mut bt_runtime = recovery::BtRuntimeState::new(fallback_path.clone(), rfcomm_path);
        assert!(bt_runtime.add_fallback("bt:01:02:03:04:05:06"));
        let mut bt_reconnect = bt_reconnect::BtReconnect::default();
        bt_reconnect.ready(0);
        // Stop/clear bt_reconnect as if suppressed before idle.
        assert_eq!(bt_reconnect.tick(0, true, &policy_path), None);
        let mut lost_link = recovery::LostLinkRecovery::default();

        // While wired CarPlay is active, wake must not clear fallback or disturb sessions.
        apply_wake_signal(
            None,
            false,
            true,
            false,
            false,
            &mut lost_link,
            &mut bt_runtime,
            &mut bt_reconnect,
            &policy_path,
            500,
        );
        assert!(fallback_path.exists());
        assert_eq!(bt_reconnect.tick(500, false, &policy_path), None);
        assert!(lost_link.probe_due_peers(10_000).is_none());

        // When idle (standby -> ignition ON), wake clears fallback and re-arms both BT & mDNS probes.
        apply_wake_signal(
            None,
            false,
            false,
            false,
            false,
            &mut lost_link,
            &mut bt_runtime,
            &mut bt_reconnect,
            &policy_path,
            1_000,
        );
        assert!(!fallback_path.exists());
        let dial = bt_reconnect.tick(1_000, false, &policy_path).unwrap();
        assert_eq!(dial.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(dial.data, [1, 2, 3, 4, 5, 6]);
        assert!(lost_link.probe_due_peers(5_000).is_some());

        let _ = std::fs::remove_file(&policy_path);
        let _ = std::fs::remove_file(&fallback_path);
    }

    #[test]
    fn iap2_link_dead_resets_generation_without_dropping_bridge() {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, AtomicU64, Ordering},
        };

        struct TestAuth;
        impl control::AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![0xAA, 0xBB])
            }
            fn sign(&mut self, _challenge: &[u8]) -> Result<Vec<u8>, String> {
                Ok(vec![0xCC, 0xDD])
            }
        }

        struct TestBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            outbound: Arc<Mutex<Vec<BridgeFrame>>>,
            dec: FrameDecoder,
            stop: Arc<AtomicBool>,
        }
        impl Read for TestBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if q.is_empty() {
                    if self.stop.load(Ordering::Acquire) {
                        return Ok(0);
                    }
                    return Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"));
                }
                let n = q.len().min(buf.len());
                for b in buf.iter_mut().take(n) {
                    *b = q.pop_front().unwrap();
                }
                Ok(n)
            }
        }
        impl Write for TestBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                let frames = self.dec.feed(buf)?;
                self.outbound.lock().unwrap().extend(frames);
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        fn csm(id: u16, body: &[u8]) -> Vec<u8> {
            let len = (6 + body.len()) as u16;
            let mut out = vec![0x40, 0x40];
            out.extend_from_slice(&len.to_be_bytes());
            out.extend_from_slice(&id.to_be_bytes());
            out.extend_from_slice(body);
            out
        }

        let now_ms = Arc::new(AtomicU64::new(0));
        let inbound = Arc::new(Mutex::new(VecDeque::<u8>::new()));
        let outbound = Arc::new(Mutex::new(Vec::<BridgeFrame>::new()));
        let stop = Arc::new(AtomicBool::new(false));
        let peer_sdk = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66];
        let policy_path = std::env::temp_dir().join(format!(
            "carplay_link_dead_test_{}.conf",
            std::process::id()
        ));
        let _ = std::fs::write(&policy_path, "wireless=1\n");

        let receiver = receiver_control::ReceiverWorker::new(RejectReceiver);

        // Start RFCOMM gen=1 and send iAP2 marker.
        {
            let mut inb = inbound.lock().unwrap();
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECTED,
                    generation: 1,
                    data: peer_sdk.to_vec(),
                }
                .encode()
                .unwrap(),
            );
            inb.extend(
                BridgeFrame {
                    kind: TYPE_DATA,
                    generation: 1,
                    data: IAP2_MARKER.to_vec(),
                }
                .encode()
                .unwrap(),
            );
        }

        let now_bg = Arc::clone(&now_ms);
        let inb_bg = Arc::clone(&inbound);
        let out_bg = Arc::clone(&outbound);
        let stop_bg = Arc::clone(&stop);

        let driver = std::thread::spawn(move || {
            let mut phone_link = LinkEngine::new(LinkConfig::default());
            phone_link.start(true, 0);
            let mut sent_auth_req = false;
            let mut triggered_dead = false;
            let mut saw_disconnect_gen1 = false;
            let mut read_idx = 0usize;

            let wall_start = Instant::now();
            while wall_start.elapsed() < Duration::from_secs(4) {
                let t = now_bg.load(Ordering::Acquire);
                let mut new_data = Vec::new();
                let mut saw_gen2_data = false;
                {
                    let frames = out_bg.lock().unwrap();
                    while read_idx < frames.len() {
                        let f = &frames[read_idx];
                        read_idx += 1;
                        if f.kind == TYPE_DATA && f.generation == 1 && !triggered_dead {
                            new_data.extend_from_slice(&f.data);
                        } else if f.kind == TYPE_DISCONNECTED && f.generation == 1 {
                            saw_disconnect_gen1 = true;
                        } else if f.kind == TYPE_DATA && f.generation == 2 {
                            saw_gen2_data = true;
                        }
                    }
                }
                if saw_gen2_data {
                    break;
                }

                if !new_data.is_empty() && !triggered_dead {
                    phone_link.feed(&new_data, t);
                }
                if !triggered_dead {
                    phone_link.advance_time(t);
                    if phone_link.state() == LinkState::Normal && !sent_auth_req {
                        sent_auth_req = true;
                        phone_link.send(CONTROL_SESSION_ID, csm(0xAA00, &[]), t);
                    }
                    let out = phone_link.take_output();
                    if !out.is_empty() {
                        inb_bg.lock().unwrap().extend(
                            BridgeFrame {
                                kind: TYPE_DATA,
                                generation: 1,
                                data: out,
                            }
                            .encode()
                            .unwrap(),
                        );
                        if sent_auth_req {
                            // Stop ACKing from here so daemon's 0xAA01 packet exhausts retransmissions.
                            triggered_dead = true;
                        }
                    }
                } else if !saw_disconnect_gen1 {
                    now_bg.fetch_add(1_000, Ordering::Release);
                } else {
                    inb_bg.lock().unwrap().extend(
                        BridgeFrame {
                            kind: TYPE_CONNECTED,
                            generation: 2,
                            data: peer_sdk.to_vec(),
                        }
                        .encode()
                        .unwrap(),
                    );
                }
                std::thread::sleep(Duration::from_millis(10));
            }
            stop_bg.store(true, Ordering::Release);
        });

        let mut bridge = TestBridge {
            inbound,
            outbound: Arc::clone(&outbound),
            dec: FrameDecoder::default(),
            stop,
        };
        let mut tunnel = iap_tunnel::TunnelServer::<TestAuth>::default();
        let now_fn = || now_ms.load(Ordering::Acquire);
        let result = serve_stream_inner(
            &mut bridge,
            now_fn,
            &carplay_control::testing::config(),
            || TestAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        );
        driver.join().unwrap();
        let _ = std::fs::remove_file(&policy_path);

        assert!(
            result.is_ok(),
            "link.dead() must not drop the bridge TCP session: {result:?}"
        );
        let frames = outbound.lock().unwrap();
        assert!(
            frames
                .iter()
                .any(|f| f.kind == TYPE_DISCONNECTED && f.generation == 1),
            "daemon must request graft disconnect for dead gen=1; got {frames:?}"
        );
    }

    #[test]
    fn tunnel_only_control_msg_classifier_blocks_carplay_only_outgoing() {
        for id in [0xad00u16, 0xad02, 0xad03, 0x5200, 0x5203, 0x10da, 0x10dc, 0x10dd, 0xfffb] {
            let f = [0x40, 0x40, 0x00, 0x06, (id >> 8) as u8, id as u8];
            assert!(is_tunnel_only_control_msg(&f), "expected 0x{id:04x} blocked on RFCOMM");
        }
        // StartNowPlaying (0x5000), StartCallState (0x4154), Power (0xAE00),
        // incoming device->accessory IDs, and short/malformed frames pass through.
        for id in [0x5000u16, 0x4154, 0xae00, 0xad01, 0xad04, 0x5201, 0x5202, 0x5204, 0x10db] {
            let f = [0x40, 0x40, 0x00, 0x06, (id >> 8) as u8, id as u8];
            assert!(!is_tunnel_only_control_msg(&f), "0x{id:04x} must not be classified as tunnel-only outgoing");
        }
        assert!(!is_tunnel_only_control_msg(&[0x40, 0x40, 0x00, 0x05, 0xad]));
        assert!(!is_tunnel_only_control_msg(&[0x00, 0x00, 0x00, 0x06, 0xad, 0x00]));
    }

    /// Drive the real daemon loop with a phone that keeps Bluetooth up while its Wi-Fi
    /// goes off and on. The phone never joins the AP by itself (every DNS-SD probe times
    /// out), so only a new 0x4301 can bring CarPlay back. `script` receives the phone and
    /// returns the number of 0x4301 the car sent.
    fn run_wifi_toggle_phone(
        tag: &str,
        script: impl FnOnce(&mut WifiTogglePhone) -> usize + Send + 'static,
    ) -> usize {
        use std::sync::atomic::{AtomicBool, Ordering};
        use std::sync::{Arc, Mutex};

        #[derive(Default)]
        struct TestAuth;
        impl control::AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![0x30, 0x82, 0x01, 0x00])
            }
            fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
                Ok(challenge.to_vec())
            }
        }
        struct PhaseControl(Arc<Mutex<receiver_control::ReceiverPhase>>);
        impl receiver_control::ReceiverControl for PhaseControl {
            fn start(&mut self, _: u32) -> io::Result<()> {
                *self.0.lock().unwrap() = receiver_control::ReceiverPhase::Waiting;
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-123".into())
            }
            fn poll(&mut self) -> io::Result<receiver_control::ReceiverPhase> {
                Ok(*self.0.lock().unwrap())
            }
        }
        struct PhoneBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            outbound: Arc<Mutex<VecDeque<BridgeFrame>>>,
            stop: Arc<AtomicBool>,
        }
        impl Read for PhoneBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if !q.is_empty() {
                    let n = buf.len().min(q.len());
                    for slot in &mut buf[..n] {
                        *slot = q.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                drop(q);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(5));
                Err(io::Error::from(io::ErrorKind::WouldBlock))
            }
        }
        impl Write for PhoneBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                self.outbound
                    .lock()
                    .unwrap()
                    .extend(FrameDecoder::default().feed(buf).unwrap());
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let policy_path =
            std::env::temp_dir().join(format!("cp_wifi_toggle_{tag}_{}.conf", std::process::id()));
        std::fs::write(&policy_path, "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\n").unwrap();

        let phase = Arc::new(Mutex::new(receiver_control::ReceiverPhase::Unknown));
        let receiver = receiver_control::ReceiverWorker::new(PhaseControl(Arc::clone(&phase)));
        let inbound = Arc::new(Mutex::new(VecDeque::new()));
        let outbound = Arc::new(Mutex::new(VecDeque::new()));
        let stop = Arc::new(AtomicBool::new(false));

        let mut phone = WifiTogglePhone::new(Arc::clone(&inbound), Arc::clone(&outbound), phase);
        let stop_bg = Arc::clone(&stop);
        let driver = std::thread::spawn(move || {
            let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| script(&mut phone)));
            stop_bg.store(true, Ordering::Release);
            result
        });

        let mut bridge = PhoneBridge { inbound, outbound, stop };
        let mut tunnel = iap_tunnel::TunnelServer::<TestAuth>::default();
        let t0 = Instant::now();
        let served = serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64,
            &carplay_control::testing::config(),
            || TestAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        );
        let starts = driver.join().unwrap();
        let _ = std::fs::remove_file(&policy_path);
        served.unwrap();
        starts.unwrap_or_else(|panic| std::panic::resume_unwind(panic))
    }

    struct WifiTogglePhone {
        inbound: std::sync::Arc<std::sync::Mutex<VecDeque<u8>>>,
        outbound: std::sync::Arc<std::sync::Mutex<VecDeque<BridgeFrame>>>,
        phase: std::sync::Arc<std::sync::Mutex<receiver_control::ReceiverPhase>>,
        link: LinkEngine,
        reader: control::CsmReader,
        epoch: Instant,
        authenticated: bool,
        starts: usize,
    }

    impl WifiTogglePhone {
        const GENERATION: u32 = 3;

        fn new(
            inbound: std::sync::Arc<std::sync::Mutex<VecDeque<u8>>>,
            outbound: std::sync::Arc<std::sync::Mutex<VecDeque<BridgeFrame>>>,
            phase: std::sync::Arc<std::sync::Mutex<receiver_control::ReceiverPhase>>,
        ) -> Self {
            Self {
                inbound,
                outbound,
                phase,
                link: LinkEngine::new(LinkConfig::default()),
                reader: control::CsmReader::default(),
                epoch: Instant::now(),
                authenticated: false,
                starts: 0,
            }
        }

        fn bridge(&self, kind: u8, data: Vec<u8>) {
            let frame = BridgeFrame { kind, generation: Self::GENERATION, data };
            self.inbound.lock().unwrap().extend(frame.encode().unwrap());
        }

        fn send(&mut self, frame: Vec<u8>) {
            let now = self.epoch.elapsed().as_millis() as u64;
            self.link.send(CONTROL_SESSION_ID, frame, now);
        }

        /// Exchange iAP2 traffic until `done` or the time limit; returns whether `done` held.
        fn run_until(&mut self, limit: Duration, done: impl Fn(&Self) -> bool) -> bool {
            let deadline = Instant::now() + limit;
            loop {
                let now = self.epoch.elapsed().as_millis() as u64;
                let frames: Vec<BridgeFrame> = self.outbound.lock().unwrap().drain(..).collect();
                for frame in frames {
                    if frame.kind == TYPE_DATA && frame.generation == Self::GENERATION {
                        self.link.feed(&frame.data, now);
                    }
                }
                self.link.advance_time(now);
                while let Some(event) = self.link.poll_event() {
                    let Event::Control(bytes) = event else { continue };
                    for frame in self.reader.push(&bytes).unwrap() {
                        let reply: &[u16] = match control::message_id(&frame).unwrap() {
                            0x1D01 => &[0x1D02, 0xAA00],
                            0xAA01 => {
                                self.authenticated = true;
                                &[0xAA05]
                            }
                            0x4301 => {
                                self.starts += 1;
                                &[]
                            }
                            _ => &[],
                        };
                        for id in reply {
                            let [hi, lo] = id.to_be_bytes();
                            self.link.send(CONTROL_SESSION_ID, vec![0x40, 0x40, 0, 6, hi, lo], now);
                        }
                    }
                }
                let out = self.link.take_output();
                if !out.is_empty() {
                    self.bridge(TYPE_DATA, out);
                }
                if done(self) {
                    return true;
                }
                if Instant::now() >= deadline {
                    return false;
                }
                std::thread::sleep(Duration::from_millis(5));
            }
        }

        /// Open RFCOMM and complete Identification and MFi authentication.
        fn connect_bluetooth(&mut self) {
            self.bridge(TYPE_CONNECTED, vec![0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8]);
            self.link.start(false, 0);
            assert!(self.run_until(Duration::from_secs(5), |p| p.link.state() == LinkState::Normal));
            self.send(vec![0x40, 0x40, 0, 6, 0x1D, 0x00]);
            assert!(self.run_until(Duration::from_secs(5), |p| p.authenticated));
        }

        /// 0x4E0D: the phone reports whether wireless CarPlay can be used right now.
        fn report_status(&mut self, available: bool) {
            use iap2_csm::CsmMessage;
            use iap2_csm::messages::car_play::{WirelessCarPlayStatus, WirelessCarPlayUpdate};
            let status = if available {
                WirelessCarPlayStatus::Available
            } else {
                WirelessCarPlayStatus::Unavailable
            };
            self.send(WirelessCarPlayUpdate { status }.encode());
        }

        /// 0x4300: the phone offers (or declines) CarPlay to this car.
        fn offer(&mut self, available: bool) {
            use iap2_csm::CsmMessage;
            use iap2_csm::messages::car_play::{
                CarPlayAvailability, CarPlayAvailabilityWirelessAttributes,
            };
            self.send(
                CarPlayAvailability {
                    wired_attributes: None,
                    wireless_attributes: Some(CarPlayAvailabilityWirelessAttributes {
                        available: Some(available),
                        bluetooth_transport_identifier: None,
                    }),
                }
                .encode(),
            );
        }

        fn set_phase(&self, phase: receiver_control::ReceiverPhase) {
            *self.phase.lock().unwrap() = phase;
        }
    }

    #[test]
    fn wifi_back_on_after_bluetooth_reconnected_without_wifi_starts_carplay() {
        let starts = run_wifi_toggle_phone("redial", |phone| {
            // The car redialed over Bluetooth while the phone's Wi-Fi was still off.
            phone.connect_bluetooth();
            phone.report_status(false);
            phone.offer(false);
            phone.run_until(Duration::from_millis(400), |_| false);
            assert_eq!(phone.starts, 0, "no CarPlay start while the phone reports it unavailable");
            // Wi-Fi is switched on again; Bluetooth never dropped.
            phone.report_status(true);
            phone.run_until(Duration::from_secs(6), |p| p.starts > 0);
            phone.starts
        });
        assert_eq!(starts, 1, "the car must start CarPlay once Wi-Fi is back");
    }

    #[test]
    fn wifi_toggled_before_the_car_notices_restarts_carplay_when_the_session_ends() {
        use receiver_control::ReceiverPhase;
        let starts = run_wifi_toggle_phone("quick", |phone| {
            phone.connect_bluetooth();
            phone.report_status(true);
            phone.offer(true);
            assert!(phone.run_until(Duration::from_secs(5), |p| p.starts == 1));
            phone.set_phase(ReceiverPhase::Streaming);
            phone.run_until(Duration::from_millis(2_300), |_| false);
            // Off and on again while the receiver still counts the old session as running.
            phone.report_status(false);
            phone.report_status(true);
            phone.run_until(Duration::from_millis(300), |_| false);
            assert_eq!(phone.starts, 1, "the running session is left alone");
            phone.set_phase(ReceiverPhase::Ended);
            phone.run_until(Duration::from_secs(6), |p| p.starts > 1);
            phone.starts
        });
        assert_eq!(starts, 2, "the car must start CarPlay again once the old session ends");
    }

    #[test]
    fn wifi_off_and_on_during_session_restarts_carplay_over_live_bluetooth() {
        use receiver_control::ReceiverPhase;
        let starts = run_wifi_toggle_phone("session", |phone| {
            phone.connect_bluetooth();
            phone.report_status(true);
            phone.offer(true);
            assert!(phone.run_until(Duration::from_secs(5), |p| p.starts == 1));
            phone.set_phase(ReceiverPhase::Streaming);
            phone.run_until(Duration::from_millis(2_300), |_| false);
            // A repeated status while CarPlay is running changes nothing.
            phone.report_status(true);
            phone.run_until(Duration::from_millis(300), |_| false);
            assert_eq!(phone.starts, 1);
            phone.report_status(false);
            phone.set_phase(ReceiverPhase::Ended);
            phone.run_until(Duration::from_millis(2_500), |_| false);
            assert_eq!(phone.starts, 1, "no CarPlay start while the phone reports it unavailable");
            phone.report_status(true);
            phone.run_until(Duration::from_secs(6), |p| p.starts > 1);
            phone.starts
        });
        assert_eq!(starts, 2, "the car must start CarPlay again once Wi-Fi is back");
    }

    #[test]
    fn wifi_off_reported_by_the_offer_first_still_restarts_carplay() {
        use receiver_control::ReceiverPhase;
        let starts = run_wifi_toggle_phone("offer-first", |phone| {
            phone.connect_bluetooth();
            phone.report_status(true);
            phone.offer(true);
            assert!(phone.run_until(Duration::from_secs(5), |p| p.starts == 1));
            phone.set_phase(ReceiverPhase::Streaming);
            phone.run_until(Duration::from_millis(2_300), |_| false);
            // Same event as above, but 0x4300 available=false comes before 0x4E0D.
            phone.offer(false);
            phone.report_status(false);
            phone.set_phase(ReceiverPhase::Ended);
            phone.run_until(Duration::from_millis(2_500), |_| false);
            assert_eq!(phone.starts, 1, "no CarPlay start while the phone reports it unavailable");
            phone.report_status(true);
            phone.run_until(Duration::from_secs(6), |p| p.starts > 1);
            phone.starts
        });
        assert_eq!(starts, 2, "the car must start CarPlay again once Wi-Fi is back");
    }

    #[test]
    fn wifi_flap_without_offer_or_after_explicit_refusal_never_starts_carplay() {
        // Stale bond: 0x4E0D flaps without any 0x4300 offer on the link.
        let starts_no_offer = run_wifi_toggle_phone("no-offer", |phone| {
            phone.connect_bluetooth();
            phone.report_status(true);
            phone.report_status(false);
            phone.report_status(true);
            phone.run_until(Duration::from_millis(500), |p| p.starts > 0);
            phone.starts
        });
        assert_eq!(starts_no_offer, 0, "0x4E0D flap without 0x4300 must not start CarPlay");

        // Explicit refusal: 0x4300 available=false while Wi-Fi was not unavailable, then flap.
        let starts_refused = run_wifi_toggle_phone("refused", |phone| {
            phone.connect_bluetooth();
            phone.offer(false);
            phone.report_status(false);
            phone.report_status(true);
            phone.run_until(Duration::from_millis(500), |p| p.starts > 0);
            phone.starts
        });
        assert_eq!(starts_refused, 0, "0x4E0D flap after explicit 0x4300 refusal must not start CarPlay");
    }

    #[test]
    fn resume_after_end_expires_when_session_survives_or_preempts_or_exhausts() {
        use receiver_control::ReceiverPhase;
        let t = recovery::AWAITING_MEDIA_TIMEOUT_MS;
        let w = recovery::RESUME_AFTER_END_WINDOW_MS;

        // 1. Streaming survives past the resume window -> later Ended must not force immediate resume.
        let mut r = recovery::Recovery::default();
        r.reset(Some(1));
        assert!(r.offer(1, vec![0x43, 0x01]));
        r.started(1, true, 100);
        assert!(r.observe(1, ReceiverPhase::Streaming, 200));
        r.resume_after_end(1, 1_000);
        assert!(r.observe(1, ReceiverPhase::Ended, 1_000 + w + 1));
        assert_eq!(r.resume_deferred(1, true), None);

        // 2. Streaming ends within the window -> immediate deferred resume fires once.
        let mut r2 = recovery::Recovery::default();
        r2.reset(Some(2));
        assert!(r2.offer(2, vec![0x43, 0x01]));
        r2.started(2, true, 100);
        assert!(r2.observe(2, ReceiverPhase::Streaming, 200));
        r2.resume_after_end(2, 1_000);
        assert!(r2.observe(2, ReceiverPhase::Ended, 1_000 + 5_000));
        assert_eq!(r2.resume_deferred(2, true), Some(vec![0x43, 0x01]));

        // 3. Flap during Streaming followed by Blocked -> stale resume_after_end is cleared.
        let mut r3 = recovery::Recovery::default();
        r3.reset(Some(3));
        assert!(r3.offer(3, vec![0x43, 0x01]));
        r3.started(3, true, 100);
        assert!(r3.observe(3, ReceiverPhase::Streaming, 200));
        r3.resume_after_end(3, 1_000);
        assert!(r3.observe(3, ReceiverPhase::Blocked, 2_000));
        assert_eq!(r3.resume_deferred(3, true), None);

        // 4. Flap during AwaitingMedia followed by Exhausted -> must not re-run 3 attempts.
        let mut r4 = recovery::Recovery::default();
        r4.reset(Some(4));
        assert!(r4.offer(4, vec![0x43, 0x01]));
        r4.started(4, true, 1_000);
        r4.resume_after_end(4, 2_000);
        assert!(matches!(
            r4.awaiting_media_tick(4, 1_000 + t, true),
            recovery::ConnectRetryAction::RetryConnect(_)
        ));
        assert!(matches!(
            r4.awaiting_media_tick(4, 1_000 + 2 * t, true),
            recovery::ConnectRetryAction::BounceReceiver(_)
        ));
        r4.started(4, true, 1_000 + 2 * t);
        assert_eq!(
            r4.awaiting_media_tick(4, 1_000 + 3 * t, true),
            recovery::ConnectRetryAction::Exhausted
        );
        assert_eq!(r4.resume_deferred(4, true), None);
    }

    #[test]
    fn iap2_detect_and_negotiate_timeout_marks_link_dead() {
        // 1) DetectIap2Support times out after bounded resends (12s).
        let mut link = BridgeLink::default();
        link.handle(
            BridgeFrame {
                kind: TYPE_CONNECTED,
                generation: 1,
                data: vec![1, 2, 3, 4, 5, 6],
            },
            0,
        );
        for step in 1..=11u64 {
            link.advance(step * 1_000);
            assert!(
                !link.dead(),
                "detect must not time out prematurely at {}ms",
                step * 1_000
            );
        }
        link.advance(12_000);
        assert!(link.dead(), "silent DetectIap2Support must enter LinkState::Dead at 12s");

        // 2) Negotiate times out after bounded SYN resends (12s).
        let mut link2 = BridgeLink::default();
        link2.handle(
            BridgeFrame {
                kind: TYPE_CONNECTED,
                generation: 2,
                data: vec![1, 2, 3, 4, 5, 6],
            },
            0,
        );
        link2.handle(
            BridgeFrame {
                kind: TYPE_DATA,
                generation: 2,
                data: IAP2_MARKER.to_vec(),
            },
            100,
        );
        for step in 1..=23u64 {
            link2.advance(100 + step * 500);
            assert!(
                !link2.dead(),
                "negotiate must not time out prematurely at {}ms",
                100 + step * 500
            );
        }
        link2.advance(100 + 24 * 500);
        assert!(link2.dead(), "silent Negotiate must enter LinkState::Dead at 12s");
    }

    #[test]
    fn stalled_rfcomm_before_iap2_marker_disconnects_and_redials_after_delay() {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, AtomicU64, Ordering},
        };

        struct TestAuth;
        impl control::AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![0xAA, 0xBB])
            }
            fn sign(&mut self, _challenge: &[u8]) -> Result<Vec<u8>, String> {
                Ok(vec![0xCC, 0xDD])
            }
        }

        struct TestBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            outbound: Arc<Mutex<Vec<BridgeFrame>>>,
            dec: FrameDecoder,
            stop: Arc<AtomicBool>,
        }
        impl Read for TestBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if q.is_empty() {
                    if self.stop.load(Ordering::Acquire) {
                        return Ok(0);
                    }
                    return Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"));
                }
                let n = q.len().min(buf.len());
                for b in buf.iter_mut().take(n) {
                    *b = q.pop_front().unwrap();
                }
                Ok(n)
            }
        }
        impl Write for TestBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                let frames = self.dec.feed(buf)?;
                self.outbound.lock().unwrap().extend(frames);
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let now_ms = Arc::new(AtomicU64::new(0));
        let inbound = Arc::new(Mutex::new(VecDeque::<u8>::new()));
        let outbound = Arc::new(Mutex::new(Vec::<BridgeFrame>::new()));
        let stop = Arc::new(AtomicBool::new(false));
        let peer_sdk = [0x23, 0x8b, 0xb5, 0x70, 0x3b, 0x50];
        let policy_path = std::env::temp_dir().join(format!(
            "carplay_stalled_detect_test_{}.conf",
            std::process::id()
        ));
        let _ = std::fs::write(
            &policy_path,
            "wireless=1\nauto=1\nlast_used=bt:23:8b:b5:70:3b:50\nknown=bt:23:8b:b5:70:3b:50\n",
        );

        let receiver = receiver_control::ReceiverWorker::new(RejectReceiver);

        {
            let mut inb = inbound.lock().unwrap();
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECT_READY,
                    generation: 0,
                    data: Vec::new(),
                }
                .encode()
                .unwrap(),
            );
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECTED,
                    generation: 1,
                    data: peer_sdk.to_vec(),
                }
                .encode()
                .unwrap(),
            );
        }

        let now_bg = Arc::clone(&now_ms);
        let out_bg = Arc::clone(&outbound);
        let stop_bg = Arc::clone(&stop);

        let driver = std::thread::spawn(move || {
            let mut saw_disconnect_at: Option<u64> = None;
            let mut saw_redial_at: Option<u64> = None;
            let mut read_idx = 0usize;
            let wall_start = Instant::now();
            while wall_start.elapsed() < Duration::from_secs(4) {
                let t = now_bg.load(Ordering::Acquire);
                {
                    let frames = out_bg.lock().unwrap();
                    while read_idx < frames.len() {
                        let f = &frames[read_idx];
                        read_idx += 1;
                        if f.kind == TYPE_DISCONNECTED && f.generation == 1 {
                            saw_disconnect_at.get_or_insert(t);
                        } else if f.kind == TYPE_CONNECT_REQUEST
                            && f.data == peer_sdk
                            && saw_disconnect_at.is_some()
                        {
                            saw_redial_at.get_or_insert(t);
                        }
                    }
                }
                if saw_redial_at.is_some() {
                    break;
                }
                now_bg.fetch_add(500, Ordering::Release);
                std::thread::sleep(Duration::from_millis(5));
            }
            stop_bg.store(true, Ordering::Release);
            (saw_disconnect_at, saw_redial_at)
        });

        let mut bridge = TestBridge {
            inbound,
            outbound: Arc::clone(&outbound),
            dec: FrameDecoder::default(),
            stop,
        };
        let mut tunnel = iap_tunnel::TunnelServer::<TestAuth>::default();
        let now_fn = || now_ms.load(Ordering::Acquire);
        let result = serve_stream_inner(
            &mut bridge,
            now_fn,
            &carplay_control::testing::config(),
            || TestAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        );
        let (disc_at, redial_at) = driver.join().unwrap();
        let _ = std::fs::remove_file(&policy_path);

        assert!(result.is_ok(), "stalled detect teardown must keep bridge alive: {result:?}");
        let disc_at = disc_at.expect("daemon must disconnect silent gen=1");
        let redial_at = redial_at.expect("daemon must redial peer after disconnecting silent gen=1");
        assert!(
            redial_at >= disc_at.saturating_add(RFCOMM_HANDSHAKE_RETRY_DELAY_MS),
            "redial ({redial_at}ms) must wait for RFCOMM disconnect settle after teardown ({disc_at}ms)"
        );
    }

    #[test]
    fn stalled_rfcomm_after_link_normal_without_auth_disconnects_and_redials() {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, AtomicU64, Ordering},
        };

        struct TestAuth;
        impl control::AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![0xAA, 0xBB])
            }
            fn sign(&mut self, _challenge: &[u8]) -> Result<Vec<u8>, String> {
                Ok(vec![0xCC, 0xDD])
            }
        }

        struct TestBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            outbound: Arc<Mutex<Vec<BridgeFrame>>>,
            dec: FrameDecoder,
            stop: Arc<AtomicBool>,
        }
        impl Read for TestBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if q.is_empty() {
                    if self.stop.load(Ordering::Acquire) {
                        return Ok(0);
                    }
                    return Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"));
                }
                let n = q.len().min(buf.len());
                for b in buf.iter_mut().take(n) {
                    *b = q.pop_front().unwrap();
                }
                Ok(n)
            }
        }
        impl Write for TestBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                let frames = self.dec.feed(buf)?;
                self.outbound.lock().unwrap().extend(frames);
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let now_ms = Arc::new(AtomicU64::new(0));
        let inbound = Arc::new(Mutex::new(VecDeque::<u8>::new()));
        let outbound = Arc::new(Mutex::new(Vec::<BridgeFrame>::new()));
        let stop = Arc::new(AtomicBool::new(false));
        let peer_sdk = [0x23, 0x8b, 0xb5, 0x70, 0x3b, 0x50];
        let policy_path = std::env::temp_dir().join(format!(
            "carplay_stalled_normal_test_{}.conf",
            std::process::id()
        ));
        let _ = std::fs::write(
            &policy_path,
            "wireless=1\nauto=1\nlast_used=bt:23:8b:b5:70:3b:50\nknown=bt:23:8b:b5:70:3b:50\n",
        );

        let receiver = receiver_control::ReceiverWorker::new(RejectReceiver);

        {
            let mut inb = inbound.lock().unwrap();
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECT_READY,
                    generation: 0,
                    data: Vec::new(),
                }
                .encode()
                .unwrap(),
            );
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECTED,
                    generation: 1,
                    data: peer_sdk.to_vec(),
                }
                .encode()
                .unwrap(),
            );
            inb.extend(
                BridgeFrame {
                    kind: TYPE_DATA,
                    generation: 1,
                    data: IAP2_MARKER.to_vec(),
                }
                .encode()
                .unwrap(),
            );
        }

        let now_bg = Arc::clone(&now_ms);
        let inb_bg = Arc::clone(&inbound);
        let out_bg = Arc::clone(&outbound);
        let stop_bg = Arc::clone(&stop);

        let driver = std::thread::spawn(move || {
            let mut phone_link = LinkEngine::new(LinkConfig::default());
            phone_link.start(true, 0);
            let mut reached_normal = false;
            let mut saw_disconnect = false;
            let mut saw_redial = false;
            let mut read_idx = 0usize;
            let wall_start = Instant::now();
            while wall_start.elapsed() < Duration::from_secs(4) {
                let t = now_bg.load(Ordering::Acquire);
                let mut new_data = Vec::new();
                {
                    let frames = out_bg.lock().unwrap();
                    while read_idx < frames.len() {
                        let f = &frames[read_idx];
                        read_idx += 1;
                        if f.kind == TYPE_DATA && f.generation == 1 {
                            new_data.extend_from_slice(&f.data);
                        } else if f.kind == TYPE_DISCONNECTED && f.generation == 1 {
                            saw_disconnect = true;
                        } else if f.kind == TYPE_CONNECT_REQUEST
                            && f.data == peer_sdk
                            && saw_disconnect
                        {
                            saw_redial = true;
                        }
                    }
                }
                if saw_redial {
                    break;
                }
                if !new_data.is_empty() && !saw_disconnect {
                    phone_link.feed(&new_data, t);
                }
                if !reached_normal {
                    phone_link.advance_time(t);
                    let out = phone_link.take_output();
                    if !out.is_empty() {
                        inb_bg.lock().unwrap().extend(
                            BridgeFrame {
                                kind: TYPE_DATA,
                                generation: 1,
                                data: out,
                            }
                            .encode()
                            .unwrap(),
                        );
                    }
                    if phone_link.state() == LinkState::Normal {
                        // Link is Normal, but phone stays silent and never sends 0xAA00/0x1D00.
                        reached_normal = true;
                    }
                } else {
                    now_bg.fetch_add(1_000, Ordering::Release);
                }
                std::thread::sleep(Duration::from_millis(5));
            }
            stop_bg.store(true, Ordering::Release);
            (reached_normal, saw_disconnect, saw_redial)
        });

        let mut bridge = TestBridge {
            inbound,
            outbound: Arc::clone(&outbound),
            dec: FrameDecoder::default(),
            stop,
        };
        let mut tunnel = iap_tunnel::TunnelServer::<TestAuth>::default();
        let now_fn = || now_ms.load(Ordering::Acquire);
        let result = serve_stream_inner(
            &mut bridge,
            now_fn,
            &carplay_control::testing::config(),
            || TestAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        );
        let (reached_normal, saw_disconnect, saw_redial) = driver.join().unwrap();
        let _ = std::fs::remove_file(&policy_path);

        assert!(result.is_ok(), "watchdog teardown must keep bridge alive: {result:?}");
        assert!(reached_normal, "test phone must negotiate LinkState::Normal first");
        assert!(saw_disconnect, "watchdog must disconnect gen=1 stalled in AwaitIdentification");
        assert!(saw_redial, "daemon must redial peer after pre-auth handshake timeout");
    }

    #[test]
    fn rfcomm_handshake_watchdog_tracks_auth_stalls_and_resets_cleanly() {
        let mut w = RfcommHandshakeWatchdog::default();
        w.on_generation(Some(1), 1_000);
        assert!(!w.is_timed_out(1, 1_000 + RFCOMM_HANDSHAKE_TIMEOUT_MS - 1));
        assert!(w.is_timed_out(1, 1_000 + RFCOMM_HANDSHAKE_TIMEOUT_MS));

        // Authenticated generation never times out and clears stall history.
        assert_eq!(w.record_stall(Some("bt:23:8b:b5:70:3b:50")), 1);
        assert_eq!(w.record_stall(Some("bt:23:8b:b5:70:3b:50")), 2);
        assert_eq!(w.record_stall(Some("bt:23:8b:b5:70:3b:50")), 3);
        assert_eq!(w.record_stall(Some("bt:23:8b:b5:70:3b:50")), 4);
        w.on_generation(Some(2), 50_000);
        w.mark_authenticated(2);
        assert!(!w.is_timed_out(2, 500_000));
        assert_eq!(w.record_stall(Some("bt:23:8b:b5:70:3b:50")), 1);

        // Switching peer restarts the per-peer stall count.
        assert_eq!(w.record_stall(Some("bt:aa:bb:cc:dd:ee:ff")), 1);
    }

    #[test]
    fn cold_boot_rfcomm_waits_for_graft_and_falls_back_after_four_stalls() {
        use std::cell::Cell;
        use std::sync::atomic::Ordering;

        struct TimedBridge<'a> {
            clock: &'a Cell<u64>,
            steps: VecDeque<(u64, Vec<u8>)>,
            outgoing: Vec<(u64, BridgeFrame)>,
            decoder: FrameDecoder,
            fallback_path: std::path::PathBuf,
            fallback_at_eof: Option<String>,
            ops: carplay_control::testing::ScriptedOps,
        }
        impl Read for TimedBridge<'_> {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let Some((at, bytes)) = self.steps.pop_front() else {
                    let deadline = Instant::now() + Duration::from_secs(1);
                    while self.ops.0.discoveries.load(Ordering::Acquire) == 0 && Instant::now() < deadline {
                        std::thread::sleep(Duration::from_millis(1));
                    }
                    self.fallback_at_eof = std::fs::read_to_string(&self.fallback_path).ok();
                    return Ok(0);
                };
                self.clock.set(at);
                if bytes.is_empty() {
                    return Err(io::ErrorKind::WouldBlock.into());
                }
                buf[..bytes.len()].copy_from_slice(&bytes);
                Ok(bytes.len())
            }
        }
        impl Write for TimedBridge<'_> {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                self.outgoing.extend(self.decoder.feed(buf)?.into_iter().map(|frame| (self.clock.get(), frame)));
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> { Ok(()) }
        }

        // test_all.sh supplies real graft output from both events and the forced
        // close. A standalone Cargo run uses the same recorded wire format.
        let trace = std::env::var_os("CP_RFCOMM_BRIDGE_TRACE").filter(|path| !path.is_empty()).map_or_else(
            || vec![3, 0, 0, 0, 1, 0, 0, 0, 7, 0, 0, 0, 3, 0, 0, 0, 7, 0, 0, 0, 7, 0, 0, 0],
            |path| std::fs::read(path).unwrap(),
        );
        assert_eq!(trace.len(), 3 * HEADER_LEN);
        let peer = [0x23, 0x8b, 0xb5, 0x70, 0x3b, 0x50];
        let connected = |generation| BridgeFrame {
            kind: TYPE_CONNECTED, generation, data: peer.to_vec(),
        }.encode().unwrap();
        let ready = BridgeFrame { kind: TYPE_CONNECT_READY, generation: 0, data: vec![] }.encode().unwrap();
        let duplicate = BridgeFrame { kind: TYPE_DISCONNECTED, generation: 5, data: vec![] }.encode().unwrap();
        let scratch = std::env::temp_dir().join(format!("rfcomm-bridge-regression-{}", std::process::id()));
        std::fs::create_dir_all(&scratch).unwrap();
        let policy = scratch.join("policy.conf");
        let fallback = scratch.join("bt_fallback");
        std::fs::write(&policy, "wireless=1\nauto=1\nknown=bt:23:8b:b5:70:3b:50\n").unwrap();
        let clock = Cell::new(0);
        let ops = carplay_control::testing::ScriptedOps::default();
        let mut bridge = TimedBridge {
            clock: &clock,
            steps: VecDeque::from([
                (0, [ready, connected(1)].concat()),
                (18_000, vec![]), // Daemon requests close; the graft still owns the generation.
                (19_500, vec![]),
                (22_000, trace[..8].to_vec()), // Delayed event 4.
                (23_499, vec![]),
                (23_500, vec![]),
                (23_501, connected(3)),
                (33_501, trace[8..16].to_vec()), // Graft send timeout with no event 4.
                (35_001, vec![]),
                (35_002, connected(5)),
                (53_002, vec![]), // Legacy graft: suppress dialing until the ACK deadline.
                (60_001, vec![]),
                (60_002, vec![]),
                (61_502, vec![]),
                (61_503, connected(7)),
                (63_000, duplicate), // Late close for the old generation.
                (66_503, trace[16..].to_vec()), // Fourth stall, now with event 4.
                (68_503, vec![]),
                (68_504, vec![]),
                (78_000, vec![]),
            ]),
            outgoing: Vec::new(),
            decoder: FrameDecoder::default(),
            fallback_path: fallback.clone(),
            fallback_at_eof: None,
            ops: ops.clone(),
        };
        let receiver = receiver_control::ReceiverWorker::new(RejectReceiver);
        let mut tunnel = iap_tunnel::TunnelServer::default();
        serve_stream_inner_with_runtime(
            &mut bridge, || clock.get(), &carplay_control::testing::config(),
            || control::UnavailableAuth, &receiver, None, &mut tunnel, None, policy,
            recovery::BtRuntimeState::new(fallback, scratch.join("rfcomm_active")),
            carplay_control::ConnectorSlot::new(ops.clone()),
        ).unwrap();
        std::fs::remove_dir_all(scratch).unwrap();

        let dials: Vec<_> = bridge.outgoing.iter().filter(|(_, frame)| frame.kind == TYPE_CONNECT_REQUEST)
            .map(|(at, frame)| (*at, frame.data.as_slice())).collect();
        assert_eq!(dials, [(23_500, &peer[..]), (35_001, &peer[..]), (61_502, &peer[..])]);
        let closes: Vec<_> = bridge.outgoing.iter().filter(|(_, frame)| frame.kind == TYPE_DISCONNECTED)
            .map(|(at, frame)| (*at, frame.generation)).collect();
        assert_eq!(closes, [(18_000, 1), (53_002, 5)]);
        assert_eq!(bridge.fallback_at_eof.as_deref(), Some("50:3B:70:B5:8B:23\n"));
        assert_eq!(ops.0.discoveries.load(Ordering::Acquire), 1);
    }

    #[test]
    fn complete_receiver_starts_skips_dead_rfcomm_link_without_dropping_bridge() {
        use std::sync::{
            Arc,
            atomic::{AtomicUsize, Ordering},
        };

        struct CountingReceiver {
            stops: Arc<AtomicUsize>,
        }
        impl receiver_control::ReceiverControl for CountingReceiver {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                self.stops.fetch_add(1, Ordering::AcqRel);
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("01:02:03:04:05:06".into())
            }
        }

        let mut link = BridgeLink::default();
        link.handle(
            BridgeFrame {
                kind: TYPE_CONNECTED,
                generation: 9,
                data: vec![0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8],
            },
            0,
        );
        for step in 1..=30 {
            link.advance(step * 1_000);
        }
        assert!(link.dead(), "link must transition to dead after detect timeout");
        assert!(!link.is_normal());
        assert_eq!(link.generation(), Some(9), "dead link retains generation while awaiting graft close");
        link.outbound.clear();

        let stops = Arc::new(AtomicUsize::new(0));
        let receiver = receiver_control::ReceiverWorker::new(CountingReceiver {
            stops: Arc::clone(&stops),
        });
        let mut recovery = recovery::Recovery::default();
        recovery.reset(Some(9));
        let template = vec![0x40, 0x40, 0, 6, 0x43, 0x01];
        assert!(recovery.offer(9, template.clone()));
        let mut pending = VecDeque::new();
        schedule_receiver_starts(&link, None, &receiver, &mut pending, vec![template]).unwrap();

        let mut lost_link = recovery::LostLinkRecovery::default();
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        let mut cached_rfcomm_id = CachedRfcommId::default();
        let deadline = Instant::now() + Duration::from_secs(2);
        loop {
            let action = complete_receiver_starts(
                &mut link,
                &mut tunnel,
                None,
                &receiver,
                &mut pending,
                31_000,
                &mut recovery,
                &mut lost_link,
                &mut cached_rfcomm_id,
            )
            .expect("completing START on a dead RFCOMM link must not error and drop the bridge");
            assert!(!action.rfcomm_started);
            if pending.is_empty() {
                break;
            }
            assert!(Instant::now() < deadline, "START result did not arrive in time");
            std::thread::sleep(Duration::from_millis(2));
        }
        assert!(link.outbound.is_empty(), "dead link must not receive 0x4301 or subscriptions");
        let stop_deadline = Instant::now() + Duration::from_secs(1);
        while stops.load(Ordering::Acquire) == 0 && Instant::now() < stop_deadline {
            std::thread::sleep(Duration::from_millis(2));
        }
        assert!(stops.load(Ordering::Acquire) >= 1, "orphaned receiver START must be reset");
    }

    #[test]
    fn authenticated_rfcomm_link_survives_handshake_watchdog() {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, AtomicU64, Ordering},
        };

        struct TestAuth;
        impl control::AuthProvider for TestAuth {
            fn certificate(&mut self) -> Result<Vec<u8>, String> {
                Ok(vec![0xAA, 0xBB])
            }
            fn sign(&mut self, _challenge: &[u8]) -> Result<Vec<u8>, String> {
                Ok(vec![0xCC, 0xDD])
            }
        }

        struct TestBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            outbound: Arc<Mutex<Vec<BridgeFrame>>>,
            dec: FrameDecoder,
            stop: Arc<AtomicBool>,
        }
        impl Read for TestBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if q.is_empty() {
                    if self.stop.load(Ordering::Acquire) {
                        return Ok(0);
                    }
                    return Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"));
                }
                let n = q.len().min(buf.len());
                for b in buf.iter_mut().take(n) {
                    *b = q.pop_front().unwrap();
                }
                Ok(n)
            }
        }
        impl Write for TestBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                let frames = self.dec.feed(buf)?;
                self.outbound.lock().unwrap().extend(frames);
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let now_ms = Arc::new(AtomicU64::new(0));
        let inbound = Arc::new(Mutex::new(VecDeque::<u8>::new()));
        let outbound = Arc::new(Mutex::new(Vec::<BridgeFrame>::new()));
        let stop = Arc::new(AtomicBool::new(false));
        let peer_sdk = [0x23, 0x8b, 0xb5, 0x70, 0x3b, 0x50];
        let policy_path = std::env::temp_dir().join(format!(
            "carplay_auth_survives_watchdog_{}.conf",
            std::process::id()
        ));
        let _ = std::fs::write(
            &policy_path,
            "wireless=1\nauto=1\nlast_used=bt:23:8b:b5:70:3b:50\nknown=bt:23:8b:b5:70:3b:50\n",
        );

        let receiver = receiver_control::ReceiverWorker::new(RejectReceiver);
        {
            let mut inb = inbound.lock().unwrap();
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECT_READY,
                    generation: 0,
                    data: Vec::new(),
                }
                .encode()
                .unwrap(),
            );
            inb.extend(
                BridgeFrame {
                    kind: TYPE_CONNECTED,
                    generation: 1,
                    data: peer_sdk.to_vec(),
                }
                .encode()
                .unwrap(),
            );
        }

        let now_bg = Arc::clone(&now_ms);
        let inb_bg = Arc::clone(&inbound);
        let out_bg = Arc::clone(&outbound);
        let stop_bg = Arc::clone(&stop);

        let driver = std::thread::spawn(move || {
            let mut phone_link = LinkEngine::new(LinkConfig::default());
            phone_link.start(false, 0);
            let mut reader = control::CsmReader::default();
            let mut sent_start_id = false;
            let mut authenticated = false;
            let mut auth_settled_ticks = 0u32;
            let mut saw_disconnect = false;
            let mut read_idx = 0usize;
            let wall_start = Instant::now();
            while wall_start.elapsed() < Duration::from_secs(5) {
                let t = now_bg.load(Ordering::Acquire);
                let mut new_data = Vec::new();
                {
                    let frames = out_bg.lock().unwrap();
                    while read_idx < frames.len() {
                        let f = &frames[read_idx];
                        read_idx += 1;
                        if f.kind == TYPE_DATA && f.generation == 1 {
                            new_data.extend_from_slice(&f.data);
                        } else if f.kind == TYPE_DISCONNECTED && f.generation == 1 {
                            saw_disconnect = true;
                        }
                    }
                }
                if saw_disconnect {
                    break;
                }
                if !new_data.is_empty() {
                    phone_link.feed(&new_data, t);
                }
                phone_link.advance_time(t);
                while let Some(event) = phone_link.poll_event() {
                    let Event::Control(bytes) = event else { continue };
                    for frame in reader.push(&bytes).unwrap() {
                        let reply: &[u16] = match control::message_id(&frame).unwrap() {
                            0x1D01 => &[0x1D02, 0xAA00],
                            0xAA01 => {
                                authenticated = true;
                                &[0xAA05]
                            }
                            _ => &[],
                        };
                        for id in reply {
                            let [hi, lo] = id.to_be_bytes();
                            phone_link.send(CONTROL_SESSION_ID, vec![0x40, 0x40, 0, 6, hi, lo], t);
                        }
                    }
                }
                if phone_link.state() == LinkState::Normal && !sent_start_id {
                    sent_start_id = true;
                    phone_link.send(CONTROL_SESSION_ID, vec![0x40, 0x40, 0, 6, 0x1D, 0x00], t);
                }
                let out = phone_link.take_output();
                if !out.is_empty() {
                    inb_bg.lock().unwrap().extend(
                        BridgeFrame {
                            kind: TYPE_DATA,
                            generation: 1,
                            data: out,
                        }
                        .encode()
                        .unwrap(),
                    );
                }
                if authenticated {
                    // Let 0xAA05 reach the daemon and get ACKed before jumping past the 18s watchdog.
                    auth_settled_ticks += 1;
                    if auth_settled_ticks > 10 {
                        let next_t = now_bg.fetch_add(1_000, Ordering::AcqRel) + 1_000;
                        if next_t >= RFCOMM_HANDSHAKE_TIMEOUT_MS + 10_000 && auth_settled_ticks > 45 {
                            break;
                        }
                    }
                }
                std::thread::sleep(Duration::from_millis(5));
            }
            stop_bg.store(true, Ordering::Release);
            (authenticated, saw_disconnect, now_bg.load(Ordering::Acquire))
        });

        let mut bridge = TestBridge {
            inbound,
            outbound: Arc::clone(&outbound),
            dec: FrameDecoder::default(),
            stop,
        };
        let mut tunnel = iap_tunnel::TunnelServer::<TestAuth>::default();
        let now_fn = || now_ms.load(Ordering::Acquire);
        let result = serve_stream_inner(
            &mut bridge,
            now_fn,
            &carplay_control::testing::config(),
            || TestAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default()),
        );
        let (authenticated, saw_disconnect, final_ms) = driver.join().unwrap();
        let _ = std::fs::remove_file(&policy_path);

        assert!(result.is_ok(), "authenticated link loop must exit cleanly: {result:?}");
        assert!(authenticated, "test phone must complete iAP2 auth before advancing past watchdog");
        assert!(
            final_ms >= RFCOMM_HANDSHAKE_TIMEOUT_MS + 10_000,
            "virtual clock must advance past RFCOMM_HANDSHAKE_TIMEOUT_MS (got {final_ms}ms)"
        );
        assert!(
            !saw_disconnect,
            "authenticated RFCOMM link must NOT be disconnected by the 18s handshake watchdog"
        );
    }

    #[test]
    fn cold_boot_rfcomm_connect_cancels_auto_synthetic_probe_before_si_steal() {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering},
        };

        struct BlockingColdProbeOps {
            probe_started: Arc<AtomicBool>,
            probe_cancelled: Arc<AtomicBool>,
            release_probe: Arc<AtomicBool>,
        }
        impl Clone for BlockingColdProbeOps {
            fn clone(&self) -> Self {
                Self {
                    probe_started: Arc::clone(&self.probe_started),
                    probe_cancelled: Arc::clone(&self.probe_cancelled),
                    release_probe: Arc::clone(&self.release_probe),
                }
            }
        }
        impl carplay_control::ConnectorOps for BlockingColdProbeOps {
            fn discover(
                &self,
                _peer: &str,
                _timeout: Duration,
                permission: &AtomicBool,
            ) -> Result<carplay_control::Controller, String> {
                self.probe_started.store(true, Ordering::Release);
                let deadline = Instant::now() + Duration::from_secs(3);
                while !self.release_probe.load(Ordering::Acquire) && Instant::now() < deadline {
                    if !permission.load(Ordering::Acquire) {
                        self.probe_cancelled.store(true, Ordering::Release);
                        return Err("cancelled".into());
                    }
                    std::thread::sleep(Duration::from_millis(5));
                }
                if !permission.load(Ordering::Acquire) {
                    self.probe_cancelled.store(true, Ordering::Release);
                }
                Ok(carplay_control::Controller {
                    address: "127.0.0.1:7001".parse().unwrap(),
                    host_name: "luka-iphone.local.".into(),
                })
            }
            fn reach(&self, _: &carplay_control::Controller) -> io::Result<()> {
                Ok(())
            }
            fn connect(
                &self,
                _: &carplay_control::Controller,
                _: u64,
                _: &str,
                _: &AtomicBool,
            ) -> io::Result<u16> {
                Ok(200)
            }
            fn pause(&self, _: &AtomicBool) -> bool {
                false
            }
        }

        struct RecordingReceiver {
            synthetic_starts: Arc<AtomicUsize>,
        }
        impl receiver_control::ReceiverControl for RecordingReceiver {
            fn start(&mut self, generation: u32) -> io::Result<()> {
                if generation >= 0x8000_0000 {
                    self.synthetic_starts.fetch_add(1, Ordering::AcqRel);
                }
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-cold-race".into())
            }
        }

        struct ScriptedBridge {
            inbound: Arc<Mutex<VecDeque<u8>>>,
            stop: Arc<AtomicBool>,
        }
        impl Read for ScriptedBridge {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let mut q = self.inbound.lock().unwrap();
                if !q.is_empty() {
                    let n = buf.len().min(q.len());
                    for slot in &mut buf[..n] {
                        *slot = q.pop_front().unwrap();
                    }
                    return Ok(n);
                }
                drop(q);
                if self.stop.load(Ordering::Acquire) {
                    return Ok(0);
                }
                std::thread::sleep(Duration::from_millis(5));
                Err(io::Error::new(io::ErrorKind::WouldBlock, "wait"))
            }
        }
        impl Write for ScriptedBridge {
            fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
                Ok(buf.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let peer_sdk = [0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8];
        let policy_path = std::env::temp_dir().join(format!(
            "cp_cold_boot_rfcomm_cancels_auto_probe_{}.conf",
            std::process::id()
        ));
        std::fs::write(
            &policy_path,
            "wireless=1\nauto=1\nlast_used=bt:54:D4:A9:52:E2:F8\nknown=bt:54:D4:A9:52:E2:F8\n",
        )
        .unwrap();

        let probe_started = Arc::new(AtomicBool::new(false));
        let probe_cancelled = Arc::new(AtomicBool::new(false));
        let release_probe = Arc::new(AtomicBool::new(false));
        let synthetic_starts = Arc::new(AtomicUsize::new(0));
        let now_ms = Arc::new(AtomicU64::new(0));
        let inbound = Arc::new(Mutex::new(VecDeque::<u8>::new()));
        let stop = Arc::new(AtomicBool::new(false));

        let ops = BlockingColdProbeOps {
            probe_started: Arc::clone(&probe_started),
            probe_cancelled: Arc::clone(&probe_cancelled),
            release_probe: Arc::clone(&release_probe),
        };
        let receiver = receiver_control::ReceiverWorker::new(RecordingReceiver {
            synthetic_starts: Arc::clone(&synthetic_starts),
        });

        let now_bg = Arc::clone(&now_ms);
        let inb_bg = Arc::clone(&inbound);
        let started_bg = Arc::clone(&probe_started);
        let cancelled_bg = Arc::clone(&probe_cancelled);
        let release_bg = Arc::clone(&release_probe);
        let stop_bg = Arc::clone(&stop);

        let driver = std::thread::spawn(move || {
            // Advance virtual clock past the 2 s cold-start probe backoff so the automatic mDNS probe starts.
            let deadline = Instant::now() + Duration::from_secs(2);
            while !started_bg.load(Ordering::Acquire) && Instant::now() < deadline {
                now_bg.fetch_add(1_000, Ordering::AcqRel);
                std::thread::sleep(Duration::from_millis(10));
            }
            let saw_started = started_bg.load(Ordering::Acquire);
            // Live RFCOMM connects for the same phone while the automatic probe is in flight.
            inb_bg.lock().unwrap().extend(
                BridgeFrame {
                    kind: TYPE_CONNECTED,
                    generation: 1,
                    data: peer_sdk.to_vec(),
                }
                .encode()
                .unwrap(),
            );
            let cancel_deadline = Instant::now() + Duration::from_secs(2);
            while !cancelled_bg.load(Ordering::Acquire) && Instant::now() < cancel_deadline {
                std::thread::sleep(Duration::from_millis(5));
            }
            release_bg.store(true, Ordering::Release);
            std::thread::sleep(Duration::from_millis(40));
            stop_bg.store(true, Ordering::Release);
            (saw_started, cancelled_bg.load(Ordering::Acquire))
        });

        let mut bridge = ScriptedBridge { inbound, stop };
        let mut tunnel = iap_tunnel::TunnelServer::default();
        let res = serve_stream_inner(
            &mut bridge,
            || now_ms.load(Ordering::Acquire),
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
            None,
            policy_path.clone(),
            carplay_control::ConnectorSlot::new(ops),
        );
        let (saw_started, saw_cancelled) = driver.join().unwrap();
        let _ = std::fs::remove_file(&policy_path);

        assert!(res.is_ok(), "bridge loop must exit cleanly: {res:?}");
        assert!(saw_started, "cold-start auto probe must start before RFCOMM connects");
        assert!(
            saw_cancelled,
            "live RFCOMM connect must immediately cancel an automatic cold-start synthetic probe"
        );
        assert_eq!(
            synthetic_starts.load(Ordering::Acquire),
            0,
            "cancelled cold-start probe must never steal SI admission from live RFCOMM"
        );
    }
}
