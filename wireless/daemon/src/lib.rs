//! Byte transport between the btstack graft's local socket and an iAP2 link.
//! This crate is an offline prototype; authentication and CarPlay control follow.

mod bt_reconnect;
pub mod carplay_control;
pub mod control;
mod device_name;
mod factory_identity;
mod file_transfer;
pub mod iap_tunnel;
pub mod mfi;
#[cfg(feature = "native-api-lab")]
#[path = "../probes/native_api_mfi.rs"]
pub mod native_api_mfi;
pub mod receiver_control;
mod recovery;
pub use recovery::save_peer_name;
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
            TYPE_DISCONNECTED if self.generation == Some(frame.generation) => {
                self.engine = None;
                self.generation = None;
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
                        eprintln!("[iap2-link] dropping oversized FileTransfer packet len={}", data.len());
                    } else {
                        if self.files.len()>=512 {
                            eprintln!("[iap2-link] FileTransfer queue full (512); evicting oldest");
                            self.files.pop_front();
                        }
                        self.files.push_back(data);
                    }
                }
                Event::Dead { reason } => {
                    eprintln!("[iap2-link] dead: {:?}", reason);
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
    receiver: &receiver_control::ReceiverWorker,
    pending: &mut VecDeque<(u32, Vec<u8>)>,
    replies: Vec<Vec<u8>>,
) -> io::Result<()> {
    for reply in replies {
        let generation = link
            .generation()
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotConnected, "no RFCOMM generation"))?;
        receiver.start(generation)?;
        pending.push_back((generation, reply));
    }
    Ok(())
}

fn publish_peer_name<A: control::AuthProvider>(
    machine: &mut Option<control::ControlMachine<A>>,
    peer: &mut Option<receiver_control::PeerIdentity>,
    receiver: &receiver_control::ReceiverWorker,
    generation: Option<u32>,
    lost_link: &mut recovery::LostLinkRecovery,
    policy_path: &std::path::Path,
) -> io::Result<()> {
    if let Some(control) = machine.as_mut() {
        if let (Some(generation),Some(identify))=(generation,control.take_identification()) {
            receiver.identification(generation,identify)?;
        }
        while let Some(frame)=control.take_semantic() {
            if let Some(generation)=generation {
                if let Err(error) = receiver.semantic(generation, 1, frame) {
                    eprintln!("[bridge] semantic drop gen={generation}: {error}");
                }
            }
        }
        // Metadata stays off the link timer thread. The receiver worker
        // rechecks native SI identity before forwarding the raw CSM frame.
        while let Some(frame) = control.take_metadata() {
            if let Some(generation) = generation {
                let _ = receiver.now_playing(generation, frame);
            }
        }
    }
    if let Some(name) = machine.as_mut().and_then(|m| m.take_peer_name()) {
        if let Some(identity) = peer.as_mut() {
            recovery::save_peer_name(policy_path, &identity.key, &name);
            lost_link.update_peer_name(&identity.key, &name);
            if identity.name != name {
                identity.name = name;
                receiver.set_peer(Some(identity.clone()))?;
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

fn complete_receiver_starts<A: control::AuthProvider>(
    link: &mut BridgeLink,
    tunnel: &mut iap_tunnel::TunnelServer<A>,
    receiver: &receiver_control::ReceiverWorker,
    pending: &mut VecDeque<(u32, Vec<u8>)>,
    now_ms: u64,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
) -> io::Result<StartAction> {
    while let Some((generation,frame))=receiver.try_outgoing() {
        if tunnel.send_control(generation, frame.clone(), now_ms) {
            continue;
        }
        if link.generation()==Some(generation) && link.is_normal() { link.send_control(frame,now_ms)?; }
    }
    while let Some(frame)=link.next_file() {
        /* Only authenticated control can start a receiver. Worker also checks
         * the native SI admission before accepting any transfer payload. */
        if let Some(generation)=link.generation() {
            let file_id = frame.first().copied().unwrap_or(0);
            let file_len = frame.len();
            let (forward, mut replies)=link.transfers.accept(&frame);
            if forward {
                if let Err(err) = receiver.semantic(generation, 2, frame) {
                    eprintln!("[bridge] semantic file drop gen={generation} id={file_id} len={file_len}: {err}");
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
                    // Never launch synthetic /ctrl-int/1/connect after real RFCOMM arrived.
                    if link.generation().is_some() {
                        let _ = lost_link.start_succeeded(generation);
                    } else if let Some(peer) = lost_link.start_succeeded(generation) {
                        action.synthetic_connect = Some((generation, peer.key));
                    }
                }
                Err(error) => {
                    let denied = error.kind() == io::ErrorKind::PermissionDenied;
                    lost_link.probe_failed_at(generation, denied, now_ms);
                    eprintln!("[wireless-recovery] synthetic START generation {generation}: {error}");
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
                eprintln!("[receiver-control] START generation {generation}: {error}");
                continue;
            }
        };
        let reply = match control::bind_receiver_identity(&reply, &id) {
            Ok(reply) => reply,
            Err(error) => {
                recovery.started(generation, false, now_ms);
                eprintln!("[receiver-control] identity generation {generation}: {error}");
                receiver.reset()?;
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
    policy_path: &std::path::Path,
    #[cfg(any(test, target_os = "nto"))] config: &control::Config,
    #[cfg(any(test, target_os = "nto"))] connector: &mut carplay_control::ConnectorSlot<O>,
) -> io::Result<()> {
    let replies = drain_control(link, machine, csm_reader, now_ms)?;
    if machine.as_mut().is_some_and(|m| m.take_wireless_refused()) {
        if let Some(peer) = current_peer.as_ref() {
            if bt_runtime.add_fallback(&peer.key) {
                eprintln!(
                    "[wireless-bt] iOS declined Wireless CarPlay (0x4300 available=false); unblocked BT fallback for {}",
                    peer.key
                );
            }
        }
    }
    publish_peer_name(
        machine,
        current_peer,
        receiver,
        link.generation(),
        lost_link,
        policy_path,
    )?;
    let replies = replies
        .into_iter()
        .filter(|reply| {
            link.generation()
                .is_some_and(|g| recovery.offer(g, reply.clone()))
        })
        .collect();
    schedule_receiver_starts(link, receiver, pending_starts, replies)?;
    let action = complete_receiver_starts(
        link,
        tunnel,
        receiver,
        pending_starts,
        now_ms,
        recovery,
        lost_link,
    )?;
    if action.rfcomm_started {
        if let Some(peer) = current_peer.as_ref() {
            lost_link.remember(peer.clone());
            #[cfg(any(test, target_os = "nto"))]
            if let Some(generation) = link.generation() {
                connector.start(config.clone(), peer.key.clone(), generation);
            }
        }
    }
    #[cfg(any(test, target_os = "nto"))]
    if let Some((generation, peer_key)) = action.synthetic_connect {
        connector.start(config.clone(), peer_key, generation);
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
    match (outcome, rfcomm_present) {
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
                eprintln!(
                    "[wireless-recovery] reachable peer {} without RFCOMM; requesting SI admission",
                    peer.key
                );
                RecoveryAction::SyntheticStart(generation, peer.key, peer.name)
            }),
        (ProbeOutcome::Failed(generation), false) => {
            lost_link.probe_failed_at(generation, false, now_ms);
            let (attempts, limit) = lost_link.attempts();
            eprintln!(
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
fn handle_phase_without_rfcomm(
    phase: receiver_control::ReceiverPhase,
    wired_active: bool,
    lost_link: &mut recovery::LostLinkRecovery,
    now_ms: u64,
) -> bool {
    match phase {
        receiver_control::ReceiverPhase::Connecting
        | receiver_control::ReceiverPhase::Streaming => {
            lost_link.cancel_probe();
            true
        }
        receiver_control::ReceiverPhase::Waiting => {
            /* Keep both an in-flight synthetic START (lost_link.starting) and an in-flight
             * /ctrl-int/1/connect alive while the receiver is Waiting for AirPlay media! */
            false
        }
        receiver_control::ReceiverPhase::Ended
        | receiver_control::ReceiverPhase::Restarted => {
            if wired_active {
                lost_link.cancel_probe();
                eprintln!(
                    "[wireless-recovery] wired CarPlay active after {phase:?}; deferring wireless recovery until wired release"
                );
            } else if lost_link.arm_after_media_end(now_ms) {
                eprintln!(
                    "[wireless-recovery] RFCOMM absent after {phase:?}; armed bounded DNS-SD recovery"
                );
            }
            true
        }
        _ => false,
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
        return match recovery.wired_released(generation, available) {
            Some(reply) => {
                eprintln!(
                    "[wireless-recovery] wired release #{release}: re-admitting RFCOMM generation {generation}"
                );
                RecoveryAction::RfcommStart(generation, reply)
            }
            None => {
                eprintln!(
                    "[wireless-recovery] wired release #{release}: RFCOMM generation {generation} has no pending start"
                );
                RecoveryAction::Nothing
            }
        };
    }
    let peers = recovery::wired_release_peers(policy_path, lost_link.peer());
    if !peers.is_empty() {
        let primary = peers[0].key.clone();
        let count = peers.len();
        if lost_link.arm_wired_release_peers(peers, now_ms) {
            eprintln!(
                "[wireless-recovery] wired release #{release}: no RFCOMM; armed bounded DNS-SD recovery ({count} peer(s), primary {primary})"
            );
        } else {
            eprintln!(
                "[wireless-recovery] wired release #{release}: SI admission already in flight"
            );
        }
    } else {
        eprintln!(
            "[wireless-recovery] wired release #{release}: no eligible peer (policy or no known phone)"
        );
    }
    RecoveryAction::Nothing
}

/// User explicitly tapped a wireless phone in Audi Smartphone Interface while
/// idle. Re-admit a live RFCOMM link immediately, or arm an immediate 0 ms
/// DNS-SD probe for all known wireless peers (even if `auto=0` or `watching`).
fn apply_manual_connect(
    seq: u32,
    rfcomm: Option<u32>,
    available: bool,
    recovery: &mut recovery::Recovery,
    lost_link: &mut recovery::LostLinkRecovery,
    policy_path: &std::path::Path,
    now_ms: u64,
) -> RecoveryAction {
    if let Some(generation) = rfcomm {
        return match recovery.manual_connect(generation, available) {
            Some(reply) => {
                eprintln!(
                    "[wireless-recovery] manual connect #{seq}: re-admitting RFCOMM generation {generation}"
                );
                RecoveryAction::RfcommStart(generation, reply)
            }
            None => {
                eprintln!(
                    "[wireless-recovery] manual connect #{seq}: RFCOMM generation {generation} already active or unavailable"
                );
                RecoveryAction::Nothing
            }
        };
    }
    let peers = recovery::manual_connect_peers(policy_path, lost_link.peer());
    if !peers.is_empty() {
        let primary = peers[0].key.clone();
        let count = peers.len();
        if lost_link.arm_manual_connect_peers(peers, now_ms) {
            eprintln!(
                "[wireless-recovery] manual connect #{seq}: armed immediate DNS-SD probe ({count} peer(s), primary {primary})"
            );
        } else {
            eprintln!(
                "[wireless-recovery] manual connect #{seq}: SI admission already in flight"
            );
        }
    } else {
        eprintln!(
            "[wireless-recovery] manual connect #{seq}: no eligible peer (wireless disabled or no known phone)"
        );
    }
    RecoveryAction::Nothing
}

fn run_recovery_action(
    action: RecoveryAction,
    receiver: &receiver_control::ReceiverWorker,
    pending_starts: &mut VecDeque<(u32, Vec<u8>)>,
) -> io::Result<()> {
    match action {
        RecoveryAction::Nothing => {}
        RecoveryAction::RfcommStart(generation, reply) => {
            receiver.start(generation)?;
            pending_starts.push_back((generation, reply));
        }
        RecoveryAction::SyntheticStart(generation, key, name) => {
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
    #[cfg(target_os = "nto")]
    let connector = carplay_control::ConnectorSlot::default();
    #[cfg(all(test, not(target_os = "nto")))]
    let connector = carplay_control::ConnectorSlot::new(carplay_control::testing::ScriptedOps::default());
    serve_stream_inner(
        stream,
        time_ms,
        config,
        auth_factory,
        receiver,
        tunnel_listener,
        tunnel,
        #[cfg(any(test, target_os = "nto"))]
        connector,
    )
}

fn serve_stream_inner<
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
    let mut bt_runtime = recovery::BtRuntimeState::from_env();
    let mut uap_watcher = uap_watch::UapWatcher::from_env();
    let mut bt_wake = uap_watch::BtWakeWatcher::new("/tmp/carplay_bt_wake".into());
    let mut bt_reconnect = bt_reconnect::BtReconnect::default();
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let boot_started_ms = time_ms();
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let mut hmi_ready_at: Option<u64> = None;
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let mut logged_hmi_wait = false;
    let policy_path = std::path::PathBuf::from(
        std::env::var("MHI2Q_SI_POLICY_PATH")
            .unwrap_or_else(|_| "/mnt/persist/mhi2q-carplay/wireless_policy.conf".into()),
    );
    let cold_peers = recovery::read_eligible_peers(&policy_path);
    if !cold_peers.is_empty() {
        lost_link.arm_cold_start_peers(cold_peers, time_ms());
    }
    // A release or manual tap that happened while no graft socket was served is
    // history; the cold-start arm above already covers this stream.
    while receiver.try_wired_release().is_some() {}
    while receiver.try_manual_connect().is_some() {}
    let mut buf = [0u8; 4096];
    loop {
        match stream.read(&mut buf) {
            Ok(0) => {
                bt_runtime.set_rfcomm_active(None);
                return Ok(());
            }
            Ok(n) => {
                for frame in decoder.feed(&buf[..n])? {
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
                        TYPE_CONNECTED => eprintln!(
                            "[bridge] RFCOMM connected gen={} peer={:?}",
                            frame.generation,
                            peer.as_ref().map(|p| p.key.as_str())
                        ),
                        TYPE_DISCONNECTED => eprintln!(
                            "[bridge] RFCOMM disconnected gen={}",
                            frame.generation
                        ),
                        TYPE_DATA if frame.data == iap2_link::IAP2_MARKER => {
                            eprintln!("[bridge] iAP2 marker received from RFCOMM");
                        }
                        _ => {}
                    }
                    link.handle(frame, time_ms());
                    if link.generation() != old_generation {
                        recovery.reset(link.generation());
                        if link.generation().is_some() {
                            lost_link.cancel_probe();
                            bt_reconnect.connected();
                        } else {
                            let lost_peer = current_peer.as_ref()
                                .and_then(|p: &receiver_control::PeerIdentity| bt_reconnect::sdk_address(&p.key));
                            if let Some(cancel) = bt_reconnect.trigger(time_ms(), lost_peer, &policy_path) {
                                stream.write_all(&cancel.encode()?)?;
                            }
                        }
                        receiver.reset()?;
                        current_peer = peer;
                        bt_runtime.set_rfcomm_active(current_peer.as_ref().map(|p| p.key.as_str()));
                        receiver.set_peer(current_peer.clone())?;
                        pending_starts.clear();
                        #[cfg(any(test, target_os = "nto"))]
                        connector.reset();
                        machine = link
                            .generation()
                            .map(|_| control::ControlMachine::new(config.clone(), auth_factory()));
                        csm_reader = control::CsmReader::default();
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
                        &policy_path,
                        #[cfg(any(test, target_os = "nto"))]
                        config,
                        #[cfg(any(test, target_os = "nto"))]
                        &mut connector,
                    )?;
                }
            }
            Err(e)
                if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => {
            }
            Err(e) => {
                bt_runtime.set_rfcomm_active(None);
                return Err(e);
            }
        }
        let now_ms = time_ms();
        tunnel.poll(tunnel_listener, now_ms, config, &mut auth_factory, receiver);
        while let Some((key, name)) = receiver.try_renamed_peer() {
            recovery::save_peer_name(&policy_path, &key, &name);
            lost_link.update_peer_name(&key, &name);
            if let Some(peer) = current_peer.as_mut() {
                if peer.key == key {
                    peer.name = name;
                }
            }
        }
        link.advance(now_ms);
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
            &policy_path,
            #[cfg(any(test, target_os = "nto"))]
            config,
            #[cfg(any(test, target_os = "nto"))]
            &mut connector,
        )?;
        let wired_active = receiver.is_wired_active();
        let media_active = receiver.is_media_active();
        while let Some((generation, phase)) = receiver.try_phase() {
            if phase == receiver_control::ReceiverPhase::Streaming {
                if let Some(peer) = current_peer.as_ref().or_else(|| lost_link.peer()) {
                    bt_runtime.clear_fallback(&peer.key);
                }
            }
            if recovery.observe(generation, phase, now_ms) {
                eprintln!("[wireless-recovery] generation {generation}: {phase:?}");
                if recovery.connect_attempts_exhausted() {
                    if let Some(peer) = current_peer.as_ref() {
                        if bt_runtime.add_fallback(&peer.key) {
                            eprintln!(
                                "[wireless-bt] connect attempts exhausted after {phase:?} while RFCOMM alive; unblocked BT fallback for {}",
                                peer.key
                            );
                        }
                    }
                }
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            } else if link.generation().is_none()
                && handle_phase_without_rfcomm(phase, wired_active, &mut lost_link, now_ms)
            {
                bt_reconnect.arm(now_ms);
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            }
        }
        let available = machine.as_ref().is_some_and(|m| m.wireless_available());
        // 3x25s Stage::AwaitingMedia connect retry watchdog on live RFCOMM
        // (suppressed while wired USB CarPlay owns SI).
        if let Some(gen_id) = link.generation() {
            /* Continuously advance uap0 baseline while RFCOMM is open so accumulated
             * CarPlay Wi-Fi packets never trigger a false uap0 probe on BT drop. */
            uap_watcher.refresh_baseline(now_ms);
            if !wired_active {
                if let Some(reply) = recovery.busy_retry_due(gen_id, now_ms, available) {
                    eprintln!(
                        "[wireless-recovery] generation {gen_id}: retrying SI START after transient busy"
                    );
                    receiver.start(gen_id)?;
                    pending_starts.push_back((gen_id, reply));
                }
            match recovery.awaiting_media_tick(gen_id, now_ms, available) {
                recovery::ConnectRetryAction::None => {}
                recovery::ConnectRetryAction::RetryConnect(bound_reply) => {
                    eprintln!(
                        "[wireless-recovery] generation {gen_id} AwaitingMedia timeout; retrying 0x4301 + connect"
                    );
                    if link.is_normal() {
                        link.send_control(bound_reply, now_ms)?;
                    }
                    #[cfg(any(test, target_os = "nto"))]
                    if let Some(peer) = current_peer.as_ref() {
                        connector.reset();
                        connector.start(config.clone(), peer.key.clone(), gen_id);
                    }
                }
                recovery::ConnectRetryAction::BounceReceiver(template) => {
                    eprintln!(
                        "[wireless-recovery] generation {gen_id} AwaitingMedia timeout #2; bouncing idle receiver for final attempt"
                    );
                    receiver.reset()?;
                    pending_starts.clear();
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset();
                    receiver.start(gen_id)?;
                    pending_starts.push_back((gen_id, template));
                }
                recovery::ConnectRetryAction::Exhausted => {
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset();
                    if let Some(peer) = current_peer.as_ref() {
                        if bt_runtime.add_fallback(&peer.key) {
                            eprintln!(
                                "[wireless-bt] connect retries exhausted while RFCOMM alive; unblocked BT fallback for {}",
                                peer.key
                            );
                        }
                    }
                }
            }
            }
        } else {
            if !media_active {
                if let Some(stale_gen) = lost_link.starting_timed_out(now_ms) {
                    eprintln!(
                        "[wireless-recovery] synthetic START generation {stale_gen:#x} timed out; resetting idle receiver"
                    );
                    receiver.reset()?;
                    #[cfg(any(test, target_os = "nto"))]
                    connector.reset();
                }
            }
            if wired_active {
                lost_link.cancel_probe();
                uap_watcher.refresh_baseline(now_ms);
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            } else if media_active {
                /* Receiver is Waiting, Connecting, Streaming, or Draining: suppress
                 * uap0/DNS-SD discovery probes so we never spam multicast or
                 * self-cannibalize, but NEVER reset `connector` here! While Waiting,
                 * `connector` runs TaskMode::Connect (`GET /ctrl-int/1/connect`) to
                 * initiate AirPlay; `handle_phase_without_rfcomm` resets it once
                 * Connecting or Streaming begins. */
                lost_link.cancel_probe();
                uap_watcher.refresh_baseline(now_ms);
            } else if uap_watcher.poll(now_ms) {
                let peers = recovery::wired_release_peers(&policy_path, lost_link.peer());
                if !peers.is_empty() {
                    bt_reconnect.arm(now_ms);
                }
                if lost_link.on_uap_activity(peers, now_ms) {
                    eprintln!("[wireless-recovery] uap0 client activity detected; re-armed multi-peer DNS-SD + BT reconnect");
                }
            }
        }
        while let Some(release) = receiver.try_wired_release() {
            /* Re-read live wired_active (published before wired_tx.send in ReceiverWorker)
             * so a normal unplug release is never discarded against an older loop snapshot. */
            if receiver.is_wired_active() {
                eprintln!(
                    "[wireless-recovery] wired release #{release}: superseded by active wired session; ignoring"
                );
                continue;
            }
            if link.generation().is_none() {
                bt_reconnect.arm(now_ms);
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
                #[cfg(any(test, target_os = "nto"))]
                connector.reset();
            }
            run_recovery_action(action, receiver, &mut pending_starts)?;
        }
        while let Some(seq) = receiver.try_manual_connect() {
            if receiver.is_wired_active() {
                eprintln!(
                    "[wireless-recovery] manual connect #{seq}: superseded by active wired session; ignoring"
                );
                continue;
            }
            let action = apply_manual_connect(
                seq,
                link.generation(),
                available,
                &mut recovery,
                &mut lost_link,
                &policy_path,
                now_ms,
            );
            #[cfg(any(test, target_os = "nto"))]
            if action != RecoveryAction::Nothing || link.generation().is_none() {
                connector.reset();
            }
            run_recovery_action(action, receiver, &mut pending_starts)?;
        }
        #[cfg(any(test, target_os = "nto"))]
        {
            let rfcomm_present = link.generation().is_some();
            if rfcomm_present && !available {
                connector.reset();
                recovery.probe_cancelled();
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
                run_recovery_action(action, receiver, &mut pending_starts)?;
            }
            if rfcomm_present {
                if wired_active {
                    connector.reset();
                    recovery.probe_cancelled();
                } else if let (Some(generation), Some(peer)) =
                    (recovery.probe_due(now_ms, available), &current_peer)
                {
                    connector.probe(config.clone(), peer.key.clone(), generation);
                }
            } else if !wired_active && !media_active {
                if let Some((generation, peers)) = lost_link.probe_due_peers(now_ms) {
                    let keys: Vec<String> = peers.into_iter().map(|p| p.key).collect();
                    eprintln!(
                        "[wireless-recovery] probing {:?} (generation {generation:#x})",
                        keys
                    );
                    connector.probe_any(config.clone(), keys, generation);
                }
            }
        }
        #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
        let waiting_for_hmi = {
            if hmi_ready_at.is_none() {
                if std::path::Path::new("/tmp/carplay_settings").exists()
                    || std::path::Path::new("/tmp/startupFinishedFlag").exists()
                {
                    // /tmp/carplay_settings is written by Java TerminalModeBapCombi init (~28s);
                    // add a 2s grace so StartupManager#startFull() and SI finish before first ACTIVATE.
                    hmi_ready_at = Some(now_ms.saturating_add(2_000));
                    eprintln!("[wireless-bt] HMI ready marker seen; arming cold-boot reconnect in 2s");
                } else if now_ms >= boot_started_ms.saturating_add(30_000) {
                    hmi_ready_at = Some(now_ms);
                    eprintln!("[wireless-bt] HMI wait fallback elapsed (30s); proceeding with reconnect");
                } else if !logged_hmi_wait {
                    logged_hmi_wait = true;
                    eprintln!("[wireless-bt] deferring cold-boot outbound iAP2 until HMI is ready");
                }
            }
            hmi_ready_at.is_none_or(|ready_ms| now_ms < ready_ms)
        };
        #[cfg(not(all(target_os = "nto", not(feature = "native-api-lab"))))]
        let waiting_for_hmi = false;
        let wake = bt_wake.poll(now_ms);
        let occupied = link.generation().is_some()
            || receiver.is_wired_active()
            || receiver.is_media_active();
        if let Some(wake) = wake.filter(|_| !occupied)
            && let Some(cancel) = bt_reconnect.trigger(now_ms, wake.peer, &policy_path)
        {
            stream.write_all(&cancel.encode()?)?;
        }
        if !waiting_for_hmi
            && let Some(frame) = bt_reconnect.tick(now_ms, occupied, &policy_path)
        {
            if frame.kind == TYPE_CONNECT_REQUEST {
                let peer = receiver_control::PeerIdentity::from_sdk_address(
                    frame.data.as_slice().try_into().unwrap(),
                );
                eprintln!("[wireless-bt] requesting outbound iAP2 for {}", peer.key);
            }
            stream.write_all(&frame.encode()?)?;
        }
        while let Some(frame) = link.next_outbound() {
            stream.write_all(&frame.encode()?)?;
        }
        if link.dead() {
            bt_runtime.set_rfcomm_active(None);
            return Err(io::Error::new(
                io::ErrorKind::ConnectionAborted,
                "iAP2 link dead",
            ));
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
        schedule_receiver_starts(&link, &receiver, &mut pending, vec![vec![1]]).unwrap();
        let deadline = Instant::now() + Duration::from_secs(1);
        let mut recovery = recovery::Recovery::default();
        let mut lost_link = recovery::LostLinkRecovery::default();
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        loop {
            match complete_receiver_starts(&mut link, &mut tunnel, &receiver, &mut pending, 0, &mut recovery, &mut lost_link) {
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
            connects: Arc<AtomicUsize>,
            probes: Arc<AtomicUsize>,
            phase: Arc<AtomicU8>,
        }
        impl carplay_control::ConnectorOps for ColdBootOps {
            fn discover(
                &self,
                _: &str,
                _: Duration,
                _: &AtomicBool,
            ) -> Result<carplay_control::Controller, String> {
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
        }
        impl Read for IdleBridge {
            fn read(&mut self, _: &mut [u8]) -> io::Result<usize> {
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
            std::env::set_var("MHI2Q_SI_POLICY_PATH", &policy_path);
            std::env::set_var("MHI2Q_CP_DHCP_LEASES", &lease_path);
            std::env::set_var("MHI2Q_CP_BT_FALLBACK_PATH", &fb_path);
            std::env::set_var("MHI2Q_CP_RFCOMM_ACTIVE_PATH", &rf_path);
            std::env::set_var("MHI2Q_CP_WIRELESS_READY_PATH", &ready_path);
        }

        let phase = Arc::new(AtomicU8::new(0));
        let starts = Arc::new(AtomicUsize::new(0));
        let ops = ColdBootOps {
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
            // Advance virtual clock past COLD_START_BACKOFF_MS[0] (2s) so probe fires immediately.
            clock_bg.store(5_000, Ordering::Release);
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

        let mut bridge = IdleBridge { stop };
        let mut tunnel = iap_tunnel::TunnelServer::<control::UnavailableAuth>::default();
        serve_stream_inner(
            &mut bridge,
            || t0.elapsed().as_millis() as u64 + clock_offset.load(Ordering::Acquire),
            &carplay_control::testing::config(),
            || control::UnavailableAuth,
            &receiver,
            None,
            &mut tunnel,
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
}
