//! Local contract with the in-process dio receiver bridge.
//!
//! START is acknowledged only after the stock AirPlay receiver is ready on
//! the same port sent in CarPlayStartSession. The bridge checks that port and
//! fails closed when the receiver or its QNX lifecycle is not ready.

use std::collections::VecDeque;
use std::io::{self, Read, Write};
use std::net::{Ipv4Addr, SocketAddrV4, TcpStream};
use std::sync::mpsc::{self, Receiver, Sender, SyncSender, TryRecvError};
use std::sync::{Arc,atomic::{AtomicBool,AtomicU32,AtomicUsize,Ordering}};
use std::thread::{self, JoinHandle};
use std::time::Duration;

const ADDRESS: SocketAddrV4 = SocketAddrV4::new(Ipv4Addr::LOCALHOST, 57343);
const VERSION: u8 = 2;
const OP_START: u8 = 1;
const OP_STOP: u8 = 2;
const OP_IDENTITY: u8 = 5;
const OP_STATUS: u8 = 6;
const OP_HEALTH: u8 = 7;
const OP_NOW_PLAYING: u8 = 8;
const OP_IAP2: u8 = 9;
const OP_IAP2_POLL: u8 = 10;

pub const TUNNEL_GEN_BASE: u32 = 0x4000_0000;

pub fn is_tunnel_generation(generation: u32) -> bool {
    (TUNNEL_GEN_BASE..0x8000_0000).contains(&generation)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ReceiverPhase {
    Unknown,
    Waiting,
    /// Authenticated encrypted AirPlay session created (pair-verify done, SETUP running).
    Connecting,
    Streaming,
    Draining,
    Ended,
    /// SI replaced its child within the same authenticated admission.
    Restarted,
    Blocked,
}

struct BridgeReply {
    identity: Option<String>,
    observation: Option<ReceiverPhase>,
    semantic: Option<Vec<u8>>,
    semantic_sequence: u32,
}

pub trait ReceiverControl {
    fn semantic(&mut self,_generation:u32,_kind:u8,_data:&[u8])->io::Result<()> {
        Err(io::Error::new(io::ErrorKind::Unsupported,"wireless semantic channel unavailable"))
    }
    fn semantic_outgoing(&mut self,_generation:u32)->io::Result<Option<Vec<u8>>> { Ok(None) }
    fn now_playing(&mut self, _generation: u32, _frame: &[u8]) -> io::Result<()> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "native metadata unavailable",
        ))
    }
    fn set_policy(&mut self, _flags: u8) -> io::Result<()> {
        Ok(())
    }
    fn forget_peer(&mut self, _key: &str) -> io::Result<()> {
        Ok(())
    }
    fn set_peer(&mut self, _peer: Option<PeerIdentity>) -> io::Result<()> {
        Ok(())
    }
    /// Live in-place rename for the active admission (used by Wi-Fi iAPChannel
    /// when DeviceInformationUpdate arrives without a live BT RFCOMM link).
    /// Returns the active peer key if an active peer/binding was updated.
    fn update_peer_name(&mut self, _name: &str) -> io::Result<Option<String>> {
        Ok(None)
    }
    fn poll(&mut self) -> io::Result<ReceiverPhase> {
        Ok(ReceiverPhase::Unknown)
    }
    /// SI's wired-release counter, once per observed change. This is an
    /// event rather than a receiver phase: it needs no wireless admission.
    fn take_wired_release(&mut self) -> Option<u32> {
        None
    }
    /// SI's manual-connect counter, incremented when the user taps a wireless
    /// phone in Audi Smartphone Interface while idle.
    fn take_manual_connect(&mut self) -> Option<u32> {
        None
    }
    /// True while SI reports an active wired CarPlay session. Used to suppress
    /// wireless DNS-SD probes during USB preemption until wired releases.
    fn wired_active(&self) -> bool {
        false
    }
    fn start(&mut self, generation: u32) -> io::Result<()>;
    fn stop(&mut self, generation: u32) -> io::Result<()>;
    fn pairing_identity(&mut self, _generation: u32) -> io::Result<String> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "receiver has no pairing identity contract",
        ))
    }
}

#[derive(Clone, Debug)]
pub struct PeerIdentity {
    pub key: String,
    pub name: String,
}
impl PeerIdentity {
    /// Stable SDK address bytes; no assumption about presentation byte order.
    pub fn from_sdk_address(address: [u8; 6]) -> Self {
        Self {
            key: format!(
                "bt:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
                address[0], address[1], address[2], address[3], address[4], address[5]
            ),
            name: "iPhone".into(),
        }
    }
}

pub struct LoopbackReceiverControl {
    airplay_port: u16,
    si: Option<(u64, u32)>,
    address: SocketAddrV4,
    semantic_input: u32,
    semantic_output: u32,
    semantic_child: u32,
    active_generation: Option<u32>,
    stream: Option<TcpStream>,
    stream_long_timeout: bool,
}

impl Clone for LoopbackReceiverControl {
    fn clone(&self) -> Self {
        Self {
            airplay_port: self.airplay_port,
            si: self.si,
            address: self.address,
            semantic_input: self.semantic_input,
            semantic_output: self.semantic_output,
            semantic_child: self.semantic_child,
            active_generation: self.active_generation,
            stream: None,
            stream_long_timeout: false,
        }
    }
}

impl LoopbackReceiverControl {
    pub fn new(airplay_port: u32) -> io::Result<Self> {
        let airplay_port = u16::try_from(airplay_port)
            .ok()
            .filter(|port| *port != 0)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "invalid AirPlay port"))?;
        Ok(Self {
            airplay_port,
            si: None,
            address: ADDRESS,
            semantic_input:0,semantic_output:0,semantic_child:0,
            active_generation: None,
            stream: None,
            stream_long_timeout: false,
        })
    }

    pub fn bind_si(&mut self, epoch: u64, session: u32) {
        if self.si!=Some((epoch,session)){
            self.semantic_input=0;self.semantic_output=0;self.semantic_child=0;
            self.stream=None;
        }
        self.si = Some((epoch, session));
    }
    pub fn bind_child(&mut self,child:u32) {
        if self.semantic_child!=child {
            self.semantic_input=0;self.semantic_output=0;self.semantic_child=child;
            self.stream=None;
        }
    }

    fn request(&mut self, operation: u8, generation: u32) -> io::Result<()> {
        self.exchange_persistent(operation, generation, None)
            .map(|_| ())
    }

    #[cfg(test)]
    fn request_to(
        address: SocketAddrV4,
        operation: u8,
        generation: u32,
        airplay_port: u16,
    ) -> io::Result<()> {
        Self::exchange_to(address, operation, generation, airplay_port).map(|_| ())
    }

    #[cfg(test)]
    fn exchange_to(
        address: SocketAddrV4,
        operation: u8,
        generation: u32,
        airplay_port: u16,
    ) -> io::Result<Option<String>> {
        Self::exchange_bound(address, operation, generation, airplay_port, None).map(|r| r.identity)
    }

    fn exchange_bound(
        address: SocketAddrV4,
        operation: u8,
        generation: u32,
        airplay_port: u16,
        si: Option<(u64, u32)>,
    ) -> io::Result<BridgeReply> {
        Self::exchange_payload(address, operation, generation, airplay_port, si, None)
    }
    fn validate_payload(
        operation: u8,
        si: Option<(u64, u32)>,
        payload: Option<&[u8]>,
    ) -> io::Result<()> {
        if let Some(frame) = payload {
            if si.is_none() || !matches!(operation,OP_NOW_PLAYING|OP_IAP2|OP_IAP2_POLL) ||
                (operation==OP_NOW_PLAYING && (frame.len()<6 || frame.len()>4096)) ||
                (operation==OP_IAP2 && (frame.len()<6 || frame.len()>8192 || frame[0]>2 || frame[1..5]==[0;4])) ||
                (operation==OP_IAP2_POLL && frame.len()!=4)
            {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "invalid metadata envelope",
                ));
            }
        }
        Ok(())
    }

    fn exchange_payload(
        address: SocketAddrV4,
        operation: u8,
        generation: u32,
        airplay_port: u16,
        si: Option<(u64, u32)>,
        payload: Option<&[u8]>,
    ) -> io::Result<BridgeReply> {
        Self::validate_payload(operation, si, payload)?;
        let timeout = if operation == OP_START {
            Duration::from_secs(12)
        } else {
            Duration::from_secs(2)
        };
        let mut stream = TcpStream::connect_timeout(&address.into(), timeout)?;
        let _ = stream.set_nodelay(true);
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(timeout))?;
        Self::exchange_on_stream(&mut stream, operation, generation, airplay_port, si, payload)
            .map_err(|(err, _)| err)
    }

    /// Reuse a persistent loopback TCP connection across calls (especially 20 Hz OP_IAP2_POLL
    /// and FileTransfer bursts) so io-pkt does not cycle ~20 TIME_WAIT sockets per second.
    fn exchange_persistent(
        &mut self,
        operation: u8,
        generation: u32,
        payload: Option<&[u8]>,
    ) -> io::Result<BridgeReply> {
        Self::validate_payload(operation, self.si, payload)?;
        let long_timeout = operation == OP_START;
        let timeout = if long_timeout {
            Duration::from_secs(12)
        } else {
            Duration::from_secs(2)
        };
        for _ in 0..2 {
            let (mut stream, was_cached) = match self.stream.take() {
                Some(s) => {
                    if self.stream_long_timeout != long_timeout {
                        if s.set_read_timeout(Some(timeout)).is_err()
                            || s.set_write_timeout(Some(timeout)).is_err()
                        {
                            continue;
                        }
                        self.stream_long_timeout = long_timeout;
                    }
                    (s, true)
                }
                None => {
                    let s = TcpStream::connect_timeout(&self.address.into(), timeout)?;
                    let _ = s.set_nodelay(true);
                    s.set_read_timeout(Some(timeout))?;
                    s.set_write_timeout(Some(timeout))?;
                    self.stream_long_timeout = long_timeout;
                    (s, false)
                }
            };
            match Self::exchange_on_stream(
                &mut stream,
                operation,
                generation,
                self.airplay_port,
                self.si,
                payload,
            ) {
                Ok(reply) => {
                    self.stream = Some(stream);
                    return Ok(reply);
                }
                Err((error, retryable_stale))
                    if was_cached
                        && retryable_stale
                        && matches!(
                            error.kind(),
                            io::ErrorKind::BrokenPipe
                                | io::ErrorKind::ConnectionReset
                                | io::ErrorKind::ConnectionAborted
                                | io::ErrorKind::UnexpectedEof
                        ) =>
                {
                    continue;
                }
                Err((error, _)) => return Err(error),
            }
        }
        unreachable!()
    }

    /// Returns `(error, stale_before_reply)`: `stale_before_reply == true` only when the error
    /// occurred writing the request or reading byte 0 of `CPRA` on an idle/reused socket.
    fn exchange_on_stream(
        stream: &mut TcpStream,
        operation: u8,
        generation: u32,
        airplay_port: u16,
        si: Option<(u64, u32)>,
        payload: Option<&[u8]>,
    ) -> Result<BridgeReply, (io::Error, bool)> {
        let mut request = [0u8; 16];
        request[..4].copy_from_slice(b"CPRX");
        request[4] = if si.is_some() { 3 } else { VERSION };
        request[5] = operation;
        request[8..12].copy_from_slice(&generation.to_le_bytes());
        request[12..14].copy_from_slice(&airplay_port.to_le_bytes());
        stream.write_all(&request).map_err(|e| (e, true))?;
        if let Some((epoch, session)) = si {
            let mut context = [0; 16];
            context[..8].copy_from_slice(&epoch.to_le_bytes());
            context[8..12].copy_from_slice(&session.to_le_bytes());
            stream.write_all(&context).map_err(|e| (e, true))?;
        }
        if let Some(frame) = payload {
            if operation!=OP_IAP2_POLL {
                stream.write_all(&(frame.len() as u16).to_le_bytes()).map_err(|e| (e, true))?;
            }
            stream.write_all(frame).map_err(|e| (e, true))?;
        }
        let mut response = [0u8; 8];
        let mut resp_read = 0usize;
        while resp_read < response.len() {
            match stream.read(&mut response[resp_read..]) {
                Ok(0) => {
                    return Err((
                        io::Error::new(
                            io::ErrorKind::UnexpectedEof,
                            "failed to fill whole buffer",
                        ),
                        resp_read == 0,
                    ));
                }
                Ok(n) => resp_read += n,
                Err(ref e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err((e, resp_read == 0)),
            }
        }
        if response[..4] != *b"CPRA" || response[4] != VERSION || response[6..8] != [0, 0] {
            return Err((
                io::Error::new(
                    io::ErrorKind::InvalidData,
                    "invalid receiver bridge response",
                ),
                false,
            ));
        }
        if response[5] != 0 {
            let kind = if matches!(response[5],1|3) {
                io::ErrorKind::WouldBlock
            } else {
                io::ErrorKind::Other
            };
            return Err((
                io::Error::new(
                    kind,
                    format!(
                        "receiver bridge rejected operation {operation}: {}",
                        response[5]
                    ),
                ),
                false,
            ));
        }
        if operation == OP_IDENTITY {
            let mut size = [0u8; 2];
            stream.read_exact(&mut size).map_err(|e| (e, false))?;
            let size = u16::from_le_bytes(size) as usize;
            if size == 0 || size > 252 {
                return Err((
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        "invalid receiver pairing ID length",
                    ),
                    false,
                ));
            }
            let mut bytes = vec![0; size];
            stream.read_exact(&mut bytes).map_err(|e| (e, false))?;
            let id = String::from_utf8(bytes)
                .map_err(|e| (io::Error::new(io::ErrorKind::InvalidData, e), false))?;
            crate::control::validate_pairing_id(&id)
                .map_err(|e| (io::Error::new(io::ErrorKind::InvalidData, e), false))?;
            return Ok(BridgeReply {
                identity: Some(id),
                observation: None,
                semantic: None,
                semantic_sequence:0,
            });
        }
        let mut semantic_sequence=0;
        let semantic=if operation==OP_IAP2_POLL {
            if si.is_none() { return Err((io::Error::other("semantic poll requires SI binding"), false)); }
            let mut header=[0;6];stream.read_exact(&mut header).map_err(|e| (e, false))?;
            semantic_sequence=u32::from_le_bytes(header[..4].try_into().unwrap());
            let size=u16::from_le_bytes(header[4..6].try_into().unwrap()) as usize;
            if size>512 { return Err((io::Error::other("oversized semantic output"), false)); }
            if size==0 { None } else {
                let mut frame=vec![0;size];stream.read_exact(&mut frame).map_err(|e| (e, false))?;
                let id=crate::control::message_id(&frame).map_err(|e| (io::Error::other(e), false))?;
                if !matches!(
                    id,
                    0x10da
                        | 0x10dc
                        | 0x10dd
                        | 0x5000
                        | crate::control::SET_NOW_PLAYING
                        | crate::control::START_LIBRARY_INFORMATION
                        | crate::control::PLAY_LIBRARY_CURRENT_SELECTION
                        | 0x5200
                        | 0x5203
                        | 0xa101
                        | 0xfffb
                        | 0x4154
                        | 0x4157
                        | 0x415b
                        | 0x415c
                        | 0x415d
                        | 0x415f
                        | 0x4160
                        | 0x4170
                        | 0xae00
                        | 0xad00
                        | 0xad02
                        | 0xad03
                ) {
                    return Err((io::Error::other("forbidden semantic output"), false));
                }
                Some(frame)
            }
        } else {None};
        let observation = if operation == OP_STATUS || operation == OP_HEALTH {
            let mut state = [0; 4];
            stream.read_exact(&mut state).map_err(|e| (e, false))?;
            if state[1..] != [0, 0, 0] {
                return Err((
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        "invalid receiver observation",
                    ),
                    false,
                ));
            }
            Some(match state[0] {
                0 => ReceiverPhase::Waiting,
                5 => ReceiverPhase::Connecting,
                7 => ReceiverPhase::Streaming,
                4 => ReceiverPhase::Ended,
                _ => {
                    return Err((
                        io::Error::new(
                            io::ErrorKind::InvalidData,
                            "invalid receiver media flags",
                        ),
                        false,
                    ));
                }
            })
        } else {
            None
        };
        Ok(BridgeReply {
            identity: None,
            observation,
            semantic,
            semantic_sequence,
        })
    }

    pub fn observe(&mut self, generation: u32) -> io::Result<ReceiverPhase> {
        self.exchange_persistent(OP_STATUS, generation, None)?
            .observation
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "missing media status"))
    }
    pub fn check_health(&mut self, generation: u32) -> io::Result<()> {
        self.exchange_persistent(OP_HEALTH, generation, None)
            .map(|_| ())
    }
    #[cfg(test)]
    pub(crate) fn test_endpoint(&mut self, address: SocketAddrV4) {
        self.address = address;
        self.stream = None;
    }
}

impl ReceiverControl for LoopbackReceiverControl {
    fn semantic(&mut self,generation:u32,kind:u8,data:&[u8])->io::Result<()> {
        if self.si.is_none()||kind>2||data.is_empty()||data.len()>8187{return Err(io::Error::new(io::ErrorKind::Unsupported,"invalid semantic input/binding"));}
        self.semantic_input=self.semantic_input.checked_add(1).ok_or_else(||io::Error::other("semantic sequence exhausted"))?;
        let mut frame=Vec::with_capacity(data.len()+5);frame.push(kind);frame.extend(self.semantic_input.to_le_bytes());frame.extend_from_slice(data);
        for attempt in 0..3 {
            match self.exchange_persistent(OP_IAP2,generation,Some(&frame)) {
                Ok(_)=>return Ok(()),
                Err(error) if attempt<2&&matches!(error.kind(),io::ErrorKind::TimedOut|io::ErrorKind::WouldBlock|
                    io::ErrorKind::BrokenPipe|io::ErrorKind::ConnectionReset|io::ErrorKind::ConnectionAborted|
                    io::ErrorKind::ConnectionRefused|io::ErrorKind::UnexpectedEof)=>{thread::sleep(Duration::from_millis(50));},
                Err(error)=>return Err(error),
            }
        }
        unreachable!()
    }
    fn semantic_outgoing(&mut self,generation:u32)->io::Result<Option<Vec<u8>>> {
        if self.si.is_none(){return Ok(None);}
        let ack=self.semantic_output.to_le_bytes();
        let reply=self.exchange_persistent(OP_IAP2_POLL,generation,Some(&ack))?;
        if reply.semantic.is_some() {
            if reply.semantic_sequence<=self.semantic_output{return Err(io::Error::other("stale semantic output sequence"));}
            self.semantic_output=reply.semantic_sequence;
        } else if reply.semantic_sequence!=self.semantic_output{return Err(io::Error::other("empty semantic output changed sequence"));}
        Ok(reply.semantic)
    }
    fn now_playing(&mut self, generation: u32, frame: &[u8]) -> io::Result<()> {
        if self.si.is_none() {
            return Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "metadata requires SI context",
            ));
        }
        // Native metadata updates are state assignments, so a repeated
        // frame after a lost acknowledgement is idempotent. Keep partial
        // updates ordered and bound to the same native admission.
        for attempt in 0..3 {
            match self.exchange_persistent(OP_NOW_PLAYING,generation,Some(frame)) {
                Ok(_)=>return Ok(()),
                Err(error) if attempt<2&&matches!(error.kind(),io::ErrorKind::TimedOut|io::ErrorKind::WouldBlock|
                    io::ErrorKind::BrokenPipe|io::ErrorKind::ConnectionReset|io::ErrorKind::ConnectionAborted|
                    io::ErrorKind::ConnectionRefused|io::ErrorKind::UnexpectedEof)=>thread::sleep(Duration::from_millis(50)),
                Err(error)=>return Err(error),
            }
        }
        unreachable!()
    }
    fn start(&mut self, generation: u32) -> io::Result<()> {
        self.request(OP_START, generation)?;
        self.active_generation = Some(generation);
        Ok(())
    }

    fn stop(&mut self, generation: u32) -> io::Result<()> {
        let result = self.request(OP_STOP, generation);
        if result.is_ok() {
            self.active_generation = None;
        }
        result
    }

    fn poll(&mut self) -> io::Result<ReceiverPhase> {
        let Some(generation) = self.active_generation else {
            return Ok(ReceiverPhase::Unknown);
        };
        match self.observe(generation) {
            Ok(phase) => {
                if phase == ReceiverPhase::Ended {
                    self.active_generation = None;
                }
                Ok(phase)
            }
            // Bridge rejects OP_STATUS with BAD_REQUEST (2) when the receiver
            // process restarted without this generation active.
            Err(error) if error.kind() == io::ErrorKind::Other && error.to_string().ends_with(": 2") => {
                self.active_generation = None;
                Ok(ReceiverPhase::Ended)
            }
            Err(error) => Err(error),
        }
    }
    fn pairing_identity(&mut self, generation: u32) -> io::Result<String> {
        self.exchange_persistent(OP_IDENTITY, generation, None)?
            .identity
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "missing receiver pairing ID"))
    }
}

/// Owns the single receiver generation associated with one RFCOMM stream.
pub struct ReceiverLease<R: ReceiverControl> {
    control: R,
    active: Option<u32>,
    draining: bool,
}

impl<R: ReceiverControl> ReceiverLease<R> {
    pub fn new(control: R) -> Self {
        Self {
            control,
            active: None,
            draining: false,
        }
    }

    pub fn start(&mut self, generation: u32) -> io::Result<()> {
        if self.active == Some(generation) && !self.draining {
            return Ok(());
        }
        self.reset();
        if self.active.is_some() {
            return Err(io::Error::new(
                io::ErrorKind::WouldBlock,
                "previous receiver generation did not stop",
            ));
        }
        self.control.start(generation)?;
        self.active = Some(generation);
        self.draining = false;
        Ok(())
    }

    pub fn reset(&mut self) {
        if let Some(generation) = self.active {
            for attempt in 0..20 {
                match self.control.stop(generation) {
                    Ok(()) => {
                        self.active = None;
                        self.draining = false;
                        return;
                    }
                    Err(error) if error.kind() == io::ErrorKind::WouldBlock && attempt < 19 => {
                        thread::sleep(Duration::from_millis(100));
                    }
                    Err(error) => {
                        self.draining = true;
                        crate::wlog!("[receiver-control] stop generation {generation}: {error}");
                        return;
                    }
                }
            }
        }
    }
}

impl<R: ReceiverControl> Drop for ReceiverLease<R> {
    fn drop(&mut self) {
        self.reset();
    }
}

const MAX_PENDING_METADATA: usize = 32;
// Wi-Fi iAPChannel delivers cover-art JPEGs (up to 800 KB) in rapid bursts of
// 50-800 FileTransfer chunks; keep generous headroom so no chunk drops mid-image.
const MAX_PENDING_SEMANTIC: usize = 1024;

fn try_reserve_slot(counter: &AtomicUsize, cap: usize) -> bool {
    let mut cur = counter.load(Ordering::Acquire);
    loop {
        if cur >= cap {
            return false;
        }
        match counter.compare_exchange_weak(cur, cur + 1, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => return true,
            Err(next) => cur = next,
        }
    }
}

enum Command {
    Start(u32, u32),
    Reset,
    ClearRfcommIdentification,
    TunnelClosed(u32),
    Peer(Option<PeerIdentity>),
    PeerName(String),
    Identification(u32, u32, Vec<u8>),
    Semantic(u32, u8, Vec<u8>),
    Metadata(u32, Vec<u8>),
    SetPolicy(u8),
    ForgetPeer(String),
    Wake,
}

#[derive(Clone)]
pub struct PolicySender {
    commands: Sender<Command>,
    standby: Arc<AtomicBool>,
    standby_wake_epoch: Arc<AtomicU32>,
}

impl PolicySender {
    /// MMI power standby (DSIPowerManagement not ON/ON_TEL) as published by Java.
    /// Returns true when the value changed.
    pub fn set_standby(&self, standby: bool) -> bool {
        let prev = self.standby.swap(standby, Ordering::AcqRel);
        if prev && !standby {
            self.standby_wake_epoch.fetch_add(1, Ordering::AcqRel);
        }
        prev != standby
    }

    pub fn set_policy(&self, flags: u8) {
        let _ = self.commands.send(Command::SetPolicy(flags));
    }

    pub fn forget_peer(&self, key: String) {
        let _ = self.commands.send(Command::ForgetPeer(key));
    }

    pub fn wake(&self) {
        let _ = self.commands.send(Command::Wake);
    }
}

enum ReceiverEvent {
    StartResult(u32, io::Result<String>),
    Phase(u32, ReceiverPhase),
    WiredRelease(u32),
    ManualConnect(u32),
}

/// Keeps a slow QNX receiver START/STOP out of the iAP2 link timer loop.
/// Commands remain ordered, so a reset after an in-flight START releases the
/// generation even if the acknowledgement arrives after the RFCOMM disconnect.
pub struct ReceiverWorker {
    commands: Sender<Command>,
    metadata_queued: Arc<AtomicUsize>,
    semantic_queued: Arc<AtomicUsize>,
    outgoing: Receiver<(u32, u32, u32, Vec<u8>)>,
    delivery_epoch: Arc<AtomicU32>,
    tunnel_outgoing_epoch: Arc<AtomicU32>,
    session_epoch: Arc<AtomicU32>,
    wired_active: Arc<AtomicBool>,
    media_active: Arc<AtomicBool>,
    streaming: Arc<AtomicBool>,
    active_media_peer: Arc<std::sync::Mutex<Option<String>>>,
    events: Receiver<(u32, ReceiverEvent)>,
    peeked: std::sync::Mutex<Option<ReceiverEvent>>,
    thread: Option<JoinHandle<()>>,
    renamed_peers: Receiver<(String, String)>,
    forgotten_peers: Receiver<String>,
    wakes: Receiver<()>,
    standby: Arc<AtomicBool>,
    standby_wake_epoch: Arc<AtomicU32>,
}

impl ReceiverWorker {
    pub fn new<R: ReceiverControl + Send + 'static>(control: R) -> Self {
        let (commands, requests) = mpsc::channel();
        let metadata_queued = Arc::new(AtomicUsize::new(0));
        let worker_metadata_queued = metadata_queued.clone();
        let semantic_queued = Arc::new(AtomicUsize::new(0));
        let worker_semantic_queued = semantic_queued.clone();
        let (outgoing_tx, outgoing) = mpsc::sync_channel::<(u32, u32, u32, Vec<u8>)>(32);
        let delivery_epoch=Arc::new(AtomicU32::new(1));let worker_epoch=delivery_epoch.clone();
        let tunnel_outgoing_epoch = Arc::new(AtomicU32::new(1));
        let session_epoch = Arc::new(AtomicU32::new(1));
        let worker_session_epoch = session_epoch.clone();
        let wired_active = Arc::new(AtomicBool::new(false));
        let worker_wired_active = wired_active.clone();
        let media_active = Arc::new(AtomicBool::new(false));
        let worker_media_active = media_active.clone();
        let streaming = Arc::new(AtomicBool::new(false));
        let worker_streaming = streaming.clone();
        let active_media_peer: Arc<std::sync::Mutex<Option<String>>> =
            Arc::new(std::sync::Mutex::new(None));
        let worker_active_media_peer = active_media_peer.clone();
        let (events_tx, events) = mpsc::channel();
        let (renamed_tx, renamed_peers) = mpsc::channel();
        let (forgotten_tx, forgotten_peers) = mpsc::channel();
        let (wake_tx, wakes) = mpsc::sync_channel::<()>(4);
        let thread = thread::spawn(move || {
            const HEARTBEAT_INTERVAL: Duration = Duration::from_secs(2);
            const IDLE_WATCH_INTERVAL: Duration = Duration::from_millis(500);

            let mut lease = ReceiverLease::new(control);
            let mut current: Option<(u32, u32)> = None;
            let mut previous = None;
            let mut suppress_failed_start_end = false;
            let mut last_peer_key: Option<String> = None;
            let mut polled = std::time::Instant::now();
            let mut current_id_epoch: u64 = 0;
            let mut identification: Option<(u32, u64, u32, Vec<u8>)> = None;
            let mut pending_semantic: VecDeque<(u32, u64, u8, Vec<u8>)> = VecDeque::new();
            let mut pending_metadata: VecDeque<(u32, u64, Vec<u8>)> = VecDeque::new();
            let mut semantic_ready = false;
            let mut semantic_polled = std::time::Instant::now();
            let mut semantic_retry = std::time::Instant::now();
            let mut desired_policy: Option<u8> = None;
            let mut applied_policy: Option<u8> = None;
            let mut policy_retry = std::time::Instant::now();
            let mut pending_forgets: VecDeque<String> = VecDeque::new();
            let mut forget_retry = std::time::Instant::now();
            let mut next_command: Option<Command> = None;

            let clear_semantic = |q: &mut VecDeque<(u32, u64, u8, Vec<u8>)>| {
                let n = q.len();
                if n > 0 {
                    q.clear();
                    worker_semantic_queued.fetch_sub(n, Ordering::AcqRel);
                }
            };
            let clear_metadata = |q: &mut VecDeque<(u32, u64, Vec<u8>)>| {
                let n = q.len();
                if n > 0 {
                    q.clear();
                    worker_metadata_queued.fetch_sub(n, Ordering::AcqRel);
                }
            };

            'worker: loop {
                /* Drain the single ordered command/data FIFO so Identification,
                 * TunnelClosed, Semantic and Metadata preserve exact caller
                 * order across replacements and rollbacks. */
                let mut did_work = false;
                loop {
                    let command = if let Some(cmd) = next_command.take() {
                        cmd
                    } else {
                        match requests.try_recv() {
                            Ok(cmd) => cmd,
                            Err(TryRecvError::Empty) => break,
                            Err(TryRecvError::Disconnected) => break 'worker,
                        }
                    };
                    did_work = true;
                    match command {
                        Command::Identification(generation, tunnel_epoch, frame) => {
                            /* Never let a passenger BT RFCOMM Identification clobber a
                             * live Wi-Fi iAPChannel tunnel's semantic session. */
                            let keep_tunnel = !is_tunnel_generation(generation)
                                && identification
                                    .as_ref()
                                    .is_some_and(|(g, _, _, _)| is_tunnel_generation(*g));
                            if !keep_tunnel {
                                if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                    break 'worker;
                                }
                                current_id_epoch = current_id_epoch.wrapping_add(1);
                                clear_semantic(&mut pending_semantic);
                                clear_metadata(&mut pending_metadata);
                                identification =
                                    Some((generation, current_id_epoch, tunnel_epoch, frame));
                                semantic_ready = false;
                                semantic_retry = std::time::Instant::now();
                            }
                        }
                        Command::Semantic(origin, kind, data) => {
                            if let Some((active_gen, id_epoch, _, _)) = &identification
                                && *active_gen == origin
                            {
                                pending_semantic.push_back((origin, *id_epoch, kind, data));
                            } else {
                                worker_semantic_queued.fetch_sub(1, Ordering::AcqRel);
                            }
                        }
                        Command::Metadata(origin, frame) => {
                            if let Some((active_gen, id_epoch, _, _)) = &identification
                                && *active_gen == origin
                            {
                                pending_metadata.push_back((origin, *id_epoch, frame));
                            } else {
                                worker_metadata_queued.fetch_sub(1, Ordering::AcqRel);
                            }
                        }
                        Command::Peer(peer) => {
                            last_peer_key = peer.as_ref().map(|p| p.key.clone());
                            let keep_tunnel = identification
                                .as_ref()
                                .is_some_and(|(g, _, _, _)| is_tunnel_generation(*g));
                            if peer.is_none() && !keep_tunnel {
                                clear_metadata(&mut pending_metadata);
                            }
                            if let Err(error) = lease.control.set_peer(peer) {
                                crate::wlog!("[receiver-control] peer identity rejected: {error}");
                            }
                        }
                        Command::PeerName(name) => match lease.control.update_peer_name(&name) {
                            Ok(Some(key)) => {
                                let _ = renamed_tx.send((key, name));
                            }
                            Ok(None) => {}
                            Err(error) => {
                                crate::wlog!("[receiver-control] peer rename rejected: {error}");
                            }
                        },
                        Command::Start(generation, epoch) => {
                            if epoch != worker_session_epoch.load(Ordering::Acquire) {
                                continue;
                            }
                            let prev_media_active = worker_media_active.load(Ordering::Acquire);
                            let keep_tunnel = identification
                                .as_ref()
                                .is_some_and(|(g, _, _, _)| is_tunnel_generation(*g));
                            let result = lease.start(generation).and_then(|()| {
                                let identity = lease.control.pairing_identity(generation);
                                if identity.is_err() {
                                    lease.reset();
                                }
                                identity
                            });
                            if result.is_ok() || !keep_tunnel {
                                if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                    break 'worker;
                                }
                                clear_semantic(&mut pending_semantic);
                                semantic_ready = false;
                                semantic_retry = std::time::Instant::now();
                                clear_metadata(&mut pending_metadata);
                            }
                            if result.is_ok() {
                                current = Some((generation, epoch));
                                previous = None;
                                suppress_failed_start_end = false;
                                worker_streaming.store(false, Ordering::Release);
                                *worker_active_media_peer
                                    .lock()
                                    .unwrap_or_else(|e| e.into_inner()) = last_peer_key.clone();
                            }
                            let is_active =
                                result.is_ok() || lease.active.is_some() || prev_media_active;
                            if result.is_err() && !prev_media_active {
                                suppress_failed_start_end = true;
                            }
                            if !is_active {
                                worker_streaming.store(false, Ordering::Release);
                                *worker_active_media_peer
                                    .lock()
                                    .unwrap_or_else(|e| e.into_inner()) = None;
                            }
                            worker_media_active.store(is_active, Ordering::Release);
                            worker_wired_active
                                .store(lease.control.wired_active(), Ordering::Release);
                            let _ = events_tx.send((
                                epoch,
                                ReceiverEvent::StartResult(generation, result),
                            ));
                            if let Some(release) = lease.control.take_wired_release() {
                                let _ = events_tx.send((
                                    worker_session_epoch.load(Ordering::Acquire),
                                    ReceiverEvent::WiredRelease(release),
                                ));
                            }
                        }
                        Command::Reset => {
                            /* BT RFCOMM loss after disableBluetooth must NOT tear down a live
                             * Wi-Fi iAPChannel semantic session on TUNNEL_GEN_BASE. */
                            let keep_tunnel = identification
                                .as_ref()
                                .is_some_and(|(g, _, _, _)| is_tunnel_generation(*g));
                            if !keep_tunnel {
                                if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                    break 'worker;
                                }
                                current_id_epoch = current_id_epoch.wrapping_add(1);
                                clear_semantic(&mut pending_semantic);
                                semantic_ready = false;
                                identification = None;
                                clear_metadata(&mut pending_metadata);
                            }
                            let had_active = lease.active.is_some()
                                || worker_media_active.load(Ordering::Acquire);
                            current = None;
                            previous = None;
                            lease.reset();
                            if lease.active.is_some() {
                                worker_media_active.store(true, Ordering::Release);
                            } else if let Ok(phase) = lease.control.poll() {
                                let effective_phase =
                                    if phase == ReceiverPhase::Unknown && had_active {
                                        ReceiverPhase::Ended
                                    } else {
                                        phase
                                    };
                                let is_active = matches!(
                                    effective_phase,
                                    ReceiverPhase::Waiting
                                        | ReceiverPhase::Connecting
                                        | ReceiverPhase::Streaming
                                        | ReceiverPhase::Draining
                                );
                                if !is_active {
                                    *worker_active_media_peer
                                        .lock()
                                        .unwrap_or_else(|e| e.into_inner()) = None;
                                }
                                worker_media_active.store(is_active, Ordering::Release);
                                worker_streaming.store(
                                    effective_phase == ReceiverPhase::Streaming,
                                    Ordering::Release,
                                );
                                worker_wired_active
                                    .store(lease.control.wired_active(), Ordering::Release);
                                if matches!(
                                    effective_phase,
                                    ReceiverPhase::Waiting
                                        | ReceiverPhase::Connecting
                                        | ReceiverPhase::Streaming
                                ) {
                                    suppress_failed_start_end = false;
                                }
                                if matches!(
                                    effective_phase,
                                    ReceiverPhase::Ended | ReceiverPhase::Restarted
                                ) {
                                    lease.active = None;
                                    lease.draining = false;
                                    semantic_ready = false;
                                    if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                        break 'worker;
                                    }
                                    if !suppress_failed_start_end {
                                        let _ = events_tx.send((
                                            worker_session_epoch.load(Ordering::Acquire),
                                            ReceiverEvent::Phase(0, effective_phase),
                                        ));
                                        previous = Some(effective_phase);
                                    }
                                    if effective_phase == ReceiverPhase::Ended {
                                        suppress_failed_start_end = false;
                                    }
                                }
                            }
                            worker_wired_active
                                .store(lease.control.wired_active(), Ordering::Release);
                            if let Some(release) = lease.control.take_wired_release() {
                                let _ = events_tx.send((
                                    worker_session_epoch.load(Ordering::Acquire),
                                    ReceiverEvent::WiredRelease(release),
                                ));
                            }
                        }
                        Command::ClearRfcommIdentification => {
                            let keep_tunnel = identification
                                .as_ref()
                                .is_some_and(|(g, _, _, _)| is_tunnel_generation(*g));
                            if !keep_tunnel {
                                if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                    break 'worker;
                                }
                                current_id_epoch = current_id_epoch.wrapping_add(1);
                                clear_semantic(&mut pending_semantic);
                                semantic_ready = false;
                                identification = None;
                                clear_metadata(&mut pending_metadata);
                            }
                        }
                        Command::TunnelClosed(gen_id) => {
                            if identification.as_ref().is_some_and(|(g, _, _, _)| *g == gen_id) {
                                if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                    break 'worker;
                                }
                                current_id_epoch = current_id_epoch.wrapping_add(1);
                                clear_semantic(&mut pending_semantic);
                                semantic_ready = false;
                                identification = None;
                                clear_metadata(&mut pending_metadata);
                            }
                        }
                        Command::SetPolicy(flags) => {
                            desired_policy = Some(flags);
                            if applied_policy != Some(flags) {
                                match lease.control.set_policy(flags) {
                                    Ok(()) => applied_policy = Some(flags),
                                    Err(error) => {
                                        applied_policy = None;
                                        policy_retry =
                                            std::time::Instant::now() + Duration::from_millis(500);
                                        crate::wlog!("[receiver-control] policy push deferred: {error}");
                                    }
                                }
                            }
                        }
                        Command::ForgetPeer(key) => {
                            let _ = forgotten_tx.send(key.clone());
                            pending_forgets.retain(|k| !k.eq_ignore_ascii_case(&key));
                            if let Err(error) = lease.control.forget_peer(&key) {
                                forget_retry =
                                    std::time::Instant::now() + Duration::from_millis(500);
                                crate::wlog!(
                                    "[receiver-control] forget peer deferred for {key}: {error}"
                                );
                                pending_forgets.push_back(key);
                            }
                        }
                        Command::Wake => {
                            let _ = wake_tx.try_send(());
                        }
                    }
                }
                if let Some(flags) = desired_policy
                    && applied_policy != Some(flags)
                    && std::time::Instant::now() >= policy_retry
                {
                    match lease.control.set_policy(flags) {
                        Ok(()) => {
                            applied_policy = Some(flags);
                            did_work = true;
                        }
                        Err(_) => {
                            policy_retry =
                                std::time::Instant::now() + Duration::from_millis(500);
                        }
                    }
                }
                if !pending_forgets.is_empty() && std::time::Instant::now() >= forget_retry {
                    if let Some(key) = pending_forgets.front().cloned() {
                        match lease.control.forget_peer(&key) {
                            Ok(()) => {
                                pending_forgets.pop_front();
                                did_work = true;
                            }
                            Err(_) => {
                                forget_retry =
                                    std::time::Instant::now() + Duration::from_millis(500);
                            }
                        }
                    }
                }
                /* Authenticated bootstrap and native media have independent
                 * lifetimes. SI can retain IP media across an RFCOMM reset;
                 * the control implementation revalidates that admission. */
                if let Some((generation, id_epoch, tunnel_epoch, frame)) = &identification {
                    let generation = *generation;
                    let id_epoch = *id_epoch;
                    let tunnel_epoch = *tunnel_epoch;
                    if !semantic_ready && std::time::Instant::now()>=semantic_retry {
                        semantic_retry=std::time::Instant::now()+Duration::from_millis(250);
                        match lease.control.semantic(generation,0,frame) {
                            Ok(())=>{semantic_ready=true;did_work=true;},
                            Err(error) if error.kind()==io::ErrorKind::Unsupported=>{},
                            Err(error) if lease.active.is_none() && error.kind()==io::ErrorKind::InvalidData=>{},
                            Err(error)=>crate::wlog!("[receiver-control] semantic begin rejected: {error}"),
                        }
                    }
                    if semantic_ready {
                        for _ in 0..32 {
                            let Some((origin, epoch, kind, data)) = pending_semantic.pop_front() else { break; };
                            worker_semantic_queued.fetch_sub(1, Ordering::AcqRel);
                            did_work = true;
                            if origin == generation && epoch == id_epoch {
                                if let Err(error)=lease.control.semantic(generation,kind,&data) {
                                    crate::wlog!("[receiver-control] semantic input rejected: {error}");
                                    clear_semantic(&mut pending_semantic);
                                    semantic_ready=false;
                                    break;
                                }
                            }
                        }
                        if semantic_ready && semantic_polled.elapsed()>=Duration::from_millis(50) {
                            semantic_polled=std::time::Instant::now();
                            match lease.control.semantic_outgoing(generation) {
                                Ok(Some(frame))=> {
                                    did_work = true;
                                    if outgoing_tx.try_send((generation, worker_epoch.load(Ordering::Acquire), tunnel_epoch, frame)).is_err(){semantic_ready=false;}
                                    else { semantic_polled = std::time::Instant::now() - Duration::from_millis(50); }
                                },
                                Ok(None)=>{},
                                Err(error)=>{
                                    crate::wlog!("[receiver-control] semantic poll rejected: {error}");
                                    semantic_ready = false;
                                    semantic_retry = std::time::Instant::now() + Duration::from_millis(250);
                                }
                            }
                        }
                    }
                } else {
                    clear_semantic(&mut pending_semantic);
                    clear_metadata(&mut pending_metadata);
                }
                if semantic_ready
                    && let Some((generation, id_epoch, _, _)) = &identification
                {
                    let generation = *generation;
                    let id_epoch = *id_epoch;
                    for _ in 0..16 {
                        let Some((origin, epoch, frame)) = pending_metadata.pop_front() else { break; };
                        worker_metadata_queued.fetch_sub(1, Ordering::AcqRel);
                        did_work = true;
                        if origin == generation && epoch == id_epoch {
                            if let Err(error) = lease.control.now_playing(generation, &frame) {
                                crate::wlog!("[receiver-control] metadata rejected: {error}");
                            }
                        }
                    }
                }
                let poll_interval = if current.is_none()
                    && !worker_media_active.load(Ordering::Acquire)
                {
                    IDLE_WATCH_INTERVAL
                } else {
                    HEARTBEAT_INTERVAL
                };
                if polled.elapsed() >= poll_interval {
                    match lease.control.poll() {
                        Ok(phase) => {
                            let is_active = matches!(
                                phase,
                                ReceiverPhase::Waiting
                                    | ReceiverPhase::Connecting
                                    | ReceiverPhase::Streaming
                                    | ReceiverPhase::Draining
                            );
                            if !is_active {
                                *worker_active_media_peer
                                    .lock()
                                    .unwrap_or_else(|e| e.into_inner()) = None;
                            }
                            worker_media_active.store(is_active, Ordering::Release);
                            worker_streaming.store(
                                phase == ReceiverPhase::Streaming,
                                Ordering::Release,
                            );
                            worker_wired_active
                                .store(lease.control.wired_active(), Ordering::Release);
                            if matches!(
                                phase,
                                ReceiverPhase::Waiting
                                    | ReceiverPhase::Connecting
                                    | ReceiverPhase::Streaming
                            ) {
                                suppress_failed_start_end = false;
                            }
                            if matches!(
                                phase,
                                ReceiverPhase::Ended
                                    | ReceiverPhase::Restarted
                                    | ReceiverPhase::Blocked
                            ) {
                                lease.active = None;
                                lease.draining = false;
                                semantic_ready = false;
                                if worker_epoch.fetch_add(1, Ordering::AcqRel) == u32::MAX {
                                    break 'worker;
                                }
                            }
                            let emit_phase = current.is_some()
                                || (!suppress_failed_start_end
                                    && matches!(
                                        phase,
                                        ReceiverPhase::Ended | ReceiverPhase::Restarted
                                    ));
                            if emit_phase {
                                let (generation, epoch) = current.unwrap_or((
                                    0,
                                    worker_session_epoch.load(Ordering::Acquire),
                                ));
                                if previous != Some(phase) {
                                    let _ = events_tx.send((
                                        epoch,
                                        ReceiverEvent::Phase(generation, phase),
                                    ));
                                    previous = Some(phase);
                                }
                            }
                            if phase == ReceiverPhase::Ended {
                                current = None;
                                suppress_failed_start_end = false;
                            }
                        }
                        Err(error) => crate::wlog!("[receiver-control] heartbeat: {error}"),
                    }
                    /* Publish updated wired_active BEFORE enqueuing wired_release so the link
                     * loop never observes the release paired with a stale wired_active=true! */
                    worker_wired_active.store(lease.control.wired_active(), Ordering::Release);
                    let cur_epoch = worker_session_epoch.load(Ordering::Acquire);
                    if let Some(release) = lease.control.take_wired_release() {
                        let _ = events_tx.send((cur_epoch, ReceiverEvent::WiredRelease(release)));
                    }
                    if let Some(seq) = lease.control.take_manual_connect() {
                        let _ = events_tx.send((cur_epoch, ReceiverEvent::ManualConnect(seq)));
                    }
                    polled = std::time::Instant::now();
                }
                if !did_work {
                    let wait_interval = if current.is_none()
                        && !worker_media_active.load(Ordering::Acquire)
                    {
                        IDLE_WATCH_INTERVAL
                    } else {
                        HEARTBEAT_INTERVAL
                    };
                    match requests.recv_timeout(
                        Duration::from_millis(10)
                            .min(wait_interval.saturating_sub(polled.elapsed())),
                    ) {
                        Ok(command) => next_command = Some(command),
                        Err(mpsc::RecvTimeoutError::Disconnected) => break 'worker,
                        Err(mpsc::RecvTimeoutError::Timeout) => {}
                    }
                }
            }
        });
        Self {
            commands,
            metadata_queued,
            semantic_queued,
            outgoing,
            delivery_epoch,
            tunnel_outgoing_epoch,
            session_epoch,
            wired_active,
            media_active,
            streaming,
            active_media_peer,
            events,
            peeked: std::sync::Mutex::new(None),
            thread: Some(thread),
            renamed_peers,
            forgotten_peers,
            wakes,
            standby: Arc::new(AtomicBool::new(false)),
            standby_wake_epoch: Arc::new(AtomicU32::new(0)),
        }
    }

    pub fn policy_sender(&self) -> PolicySender {
        PolicySender {
            commands: self.commands.clone(),
            standby: self.standby.clone(),
            standby_wake_epoch: self.standby_wake_epoch.clone(),
        }
    }

    /// True while the MMI is in power standby: idle wireless recovery (BT reconnect,
    /// DNS-SD probes, RFCOMM admission) must not spawn dio_manager with uap0 down.
    pub fn is_standby(&self) -> bool {
        self.standby.load(Ordering::Acquire)
    }

    pub fn standby_flag(&self) -> Arc<AtomicBool> {
        self.standby.clone()
    }

    pub fn standby_wake_epoch_flag(&self) -> Arc<AtomicU32> {
        self.standby_wake_epoch.clone()
    }

    pub fn media_active_flag(&self) -> Arc<AtomicBool> {
        self.media_active.clone()
    }

    /// Fence all in-flight and queued `Start` results/phases from a prior graft
    /// socket so a restarted btstack RFCOMM generation `1` can never collide.
    pub fn begin_stream_session(&self) -> io::Result<()> {
        let prev = self.session_epoch.fetch_add(1, Ordering::AcqRel);
        if prev.wrapping_add(1) == 0 {
            self.session_epoch.store(1, Ordering::Release);
        }
        if let Ok(mut slot) = self.peeked.lock() {
            *slot = None;
        }
        loop {
            match self.events.try_recv() {
                Ok(_) => continue,
                Err(TryRecvError::Empty) => return Ok(()),
                Err(TryRecvError::Disconnected) => {
                    return Err(io::Error::new(
                        io::ErrorKind::BrokenPipe,
                        "receiver worker stopped",
                    ));
                }
            }
        }
    }

    pub fn start(&self, generation: u32) -> io::Result<()> {
        let epoch = self.session_epoch.load(Ordering::Acquire);
        self.commands
            .send(Command::Start(generation, epoch))
            .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "receiver worker stopped"))
    }
    pub fn now_playing(&self, generation: u32, frame: Vec<u8>) -> io::Result<()> {
        if !try_reserve_slot(&self.metadata_queued, MAX_PENDING_METADATA) {
            return Err(io::Error::new(
                io::ErrorKind::WouldBlock,
                "metadata backlog full",
            ));
        }
        if self
            .commands
            .send(Command::Metadata(generation, frame))
            .is_err()
        {
            self.metadata_queued.fetch_sub(1, Ordering::AcqRel);
            return Err(io::Error::new(
                io::ErrorKind::BrokenPipe,
                "receiver worker stopped",
            ));
        }
        Ok(())
    }
    pub fn identification(&self,generation:u32,frame:Vec<u8>)->io::Result<()> {
        if generation==0||frame.len()>4096{return Err(io::Error::other("invalid identification"));}
        let tunnel_epoch = if is_tunnel_generation(generation) {
            self.tunnel_outgoing_epoch.fetch_add(1, Ordering::AcqRel).wrapping_add(1)
        } else {
            0
        };
        self.commands.send(Command::Identification(generation, tunnel_epoch, frame)).map_err(|_|io::Error::other("receiver worker stopped"))
    }
    pub fn clear_rfcomm_identification(&self) -> io::Result<()> {
        self.commands
            .send(Command::ClearRfcommIdentification)
            .map_err(|_| io::Error::other("receiver worker stopped"))
    }
    pub fn semantic(&self,generation:u32,kind:u8,data:Vec<u8>)->io::Result<()> {
        if data.len()>8187||kind<1||kind>2{return Err(io::Error::other("invalid semantic input"));}
        if !try_reserve_slot(&self.semantic_queued, MAX_PENDING_SEMANTIC) {
            return Err(io::Error::new(
                io::ErrorKind::WouldBlock,
                "semantic backlog full",
            ));
        }
        if self
            .commands
            .send(Command::Semantic(generation, kind, data))
            .is_err()
        {
            self.semantic_queued.fetch_sub(1, Ordering::AcqRel);
            return Err(io::Error::new(
                io::ErrorKind::BrokenPipe,
                "receiver worker stopped",
            ));
        }
        Ok(())
    }
    pub fn try_outgoing(&self)->Option<(u32,Vec<u8>)> {
        while let Ok((generation, epoch, tunnel_epoch, frame)) = self.outgoing.try_recv() {
            if epoch == self.delivery_epoch.load(Ordering::Acquire)
                && (!is_tunnel_generation(generation)
                    || tunnel_epoch == self.tunnel_outgoing_epoch.load(Ordering::Acquire))
            {
                return Some((generation, frame));
            }
        }
        None
    }

    pub fn reset(&self) -> io::Result<()> {
        self.commands
            .send(Command::Reset)
            .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "receiver worker stopped"))
    }

    pub fn tunnel_closed(&self, generation: u32) -> io::Result<()> {
        if is_tunnel_generation(generation) {
            self.tunnel_outgoing_epoch.fetch_add(1, Ordering::AcqRel);
        }
        self.commands
            .send(Command::TunnelClosed(generation))
            .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "receiver worker stopped"))
    }

    pub fn is_media_active(&self) -> bool {
        self.media_active.load(Ordering::Acquire)
    }

    pub fn is_streaming(&self) -> bool {
        self.streaming.load(Ordering::Acquire)
    }

    pub fn active_media_peer(&self) -> Option<String> {
        self.active_media_peer
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    pub fn set_peer(&self, peer: Option<PeerIdentity>) -> io::Result<()> {
        self.commands
            .send(Command::Peer(peer))
            .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "receiver worker stopped"))
    }

    pub fn update_peer_name(&self, name: String) -> io::Result<()> {
        self.commands
            .send(Command::PeerName(name))
            .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "receiver worker stopped"))
    }

    pub fn try_renamed_peer(&self) -> Option<(String, String)> {
        self.renamed_peers.try_recv().ok()
    }

    pub fn try_forgotten_peer(&self) -> Option<String> {
        self.forgotten_peers.try_recv().ok()
    }

    pub fn try_wake(&self) -> bool {
        self.wakes.try_recv().is_ok()
    }

    fn fill_peeked(&self, slot: &mut Option<ReceiverEvent>) -> io::Result<()> {
        if slot.is_some() {
            return Ok(());
        }
        let expected = self.session_epoch.load(Ordering::Acquire);
        loop {
            match self.events.try_recv() {
                Ok((epoch, event)) if epoch == expected => {
                    *slot = Some(event);
                    return Ok(());
                }
                Ok(_) => continue,
                Err(TryRecvError::Empty) => return Ok(()),
                Err(TryRecvError::Disconnected) => {
                    return Err(io::Error::new(
                        io::ErrorKind::BrokenPipe,
                        "receiver worker stopped",
                    ));
                }
            }
        }
    }

    pub fn try_result(&self) -> io::Result<Option<(u32, io::Result<String>)>> {
        let mut slot = self.peeked.lock().unwrap_or_else(|e| e.into_inner());
        self.fill_peeked(&mut slot)?;
        if matches!(slot.as_ref(), Some(ReceiverEvent::StartResult(..))) {
            if let Some(ReceiverEvent::StartResult(generation, result)) = slot.take() {
                return Ok(Some((generation, result)));
            }
        }
        Ok(None)
    }
    pub fn try_phase(&self) -> Option<(u32, ReceiverPhase)> {
        let mut slot = self.peeked.lock().unwrap_or_else(|e| e.into_inner());
        let _ = self.fill_peeked(&mut slot);
        if matches!(slot.as_ref(), Some(ReceiverEvent::Phase(..))) {
            if let Some(ReceiverEvent::Phase(generation, phase)) = slot.take() {
                return Some((generation, phase));
            }
        }
        None
    }
    pub fn try_wired_release(&self) -> Option<u32> {
        let mut slot = self.peeked.lock().unwrap_or_else(|e| e.into_inner());
        let _ = self.fill_peeked(&mut slot);
        if matches!(slot.as_ref(), Some(ReceiverEvent::WiredRelease(..))) {
            if let Some(ReceiverEvent::WiredRelease(release)) = slot.take() {
                return Some(release);
            }
        }
        None
    }
    pub fn try_manual_connect(&self) -> Option<u32> {
        let mut slot = self.peeked.lock().unwrap_or_else(|e| e.into_inner());
        let _ = self.fill_peeked(&mut slot);
        if matches!(slot.as_ref(), Some(ReceiverEvent::ManualConnect(..))) {
            if let Some(ReceiverEvent::ManualConnect(seq)) = slot.take() {
                return Some(seq);
            }
        }
        None
    }
    pub fn is_wired_active(&self) -> bool {
        self.wired_active.load(Ordering::Acquire)
    }
}

impl Drop for ReceiverWorker {
    fn drop(&mut self) {
        // Closing the command channel lets the worker drop its lease, which
        // sends STOP for any accepted generation before this session returns.
        let (replacement, _) = mpsc::channel();
        self.commands = replacement;
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn metadata_retries_not_ready_and_lost_ack_with_the_same_bound_frame() {
        let listener=TcpListener::bind("127.0.0.1:0").unwrap();
        let std::net::SocketAddr::V4(address)=listener.local_addr().unwrap()else{unreachable!()};
        let server=std::thread::spawn(move|| {
            let mut original=vec![];
            for attempt in 0..3 {
                let (mut stream,_)=listener.accept().unwrap();let mut packet=vec![0;40];stream.read_exact(&mut packet).unwrap();
                assert_eq!(&packet[..6],b"CPRX\x03\x08");assert_eq!(&packet[16..24],&42u64.to_le_bytes());
                if attempt==0{original=packet.clone();}else{assert_eq!(original,packet);}
                stream.write_all(match attempt{0=>&b"CPRA\x02\x01\0\0"[..],1=>&b"CPRA\x02"[..],_=>&b"CPRA\x02\0\0\0"[..]}).unwrap();
            }
        });
        let mut client=LoopbackReceiverControl::new(5000).unwrap();client.test_endpoint(address);client.bind_si(42,7);
        client.now_playing(3,b"@@\0\x06\x50\x01").unwrap();server.join().unwrap();
    }
    #[test]
    fn authenticated_feature_channel_survives_a_busy_new_media_start() {
        struct Retained(Sender<(u32,u8)>);
        impl ReceiverControl for Retained {
            fn start(&mut self,_:u32)->io::Result<()> {Err(io::Error::from(io::ErrorKind::WouldBlock))}
            fn stop(&mut self,_:u32)->io::Result<()> {panic!("no accepted media lease")}
            fn semantic(&mut self,g:u32,k:u8,_:&[u8])->io::Result<()> {self.0.send((g,k)).unwrap();Ok(())}
            fn now_playing(&mut self,g:u32,_:&[u8])->io::Result<()> {self.0.send((g,8)).unwrap();Ok(())}
        }
        let (tx,rx)=mpsc::channel();let worker=ReceiverWorker::new(Retained(tx));
        worker.identification(9,vec![1]).unwrap();
        assert_eq!(rx.recv_timeout(Duration::from_secs(1)).unwrap(),(9,0));
        worker.start(9).unwrap();
        assert_eq!(rx.recv_timeout(Duration::from_secs(1)).unwrap(),(9,0));
        worker.semantic(9,1,vec![2]).unwrap();worker.now_playing(9,vec![3]).unwrap();
        let mut kinds=vec![rx.recv_timeout(Duration::from_secs(1)).unwrap(),rx.recv_timeout(Duration::from_secs(1)).unwrap()];
        kinds.sort();assert_eq!(kinds,vec![(9,1),(9,8)]);
        worker.semantic(8,1,vec![4]).unwrap();worker.reset().unwrap();drop(worker);
        assert!(rx.try_recv().is_err());
    }
    #[test]
    fn semantic_file_burst_drains_without_dropping_chunks() {
        struct BurstSink(Sender<(u32, u8, Vec<u8>)>);
        impl ReceiverControl for BurstSink {
            fn start(&mut self, _: u32) -> io::Result<()> { Ok(()) }
            fn stop(&mut self, _: u32) -> io::Result<()> { Ok(()) }
            fn semantic(&mut self, g: u32, k: u8, d: &[u8]) -> io::Result<()> {
                self.0.send((g, k, d.to_vec())).unwrap();
                Ok(())
            }
        }
        let (tx, rx) = mpsc::channel();
        let worker = ReceiverWorker::new(BurstSink(tx));
        worker.identification(0x4000_0001, vec![1]).unwrap();
        assert_eq!(rx.recv_timeout(Duration::from_secs(1)).unwrap().1, 0);
        for i in 0..128u8 {
            worker.semantic(0x4000_0001, 2, vec![134, 0, i]).unwrap();
        }
        for i in 0..128u8 {
            let (gen_id, kind, data) = rx.recv_timeout(Duration::from_secs(1)).unwrap();
            assert_eq!((gen_id, kind, data), (0x4000_0001, 2, vec![134, 0, i]));
        }
    }
    #[test]
    fn semantic_outgoing_discards_old_child_even_on_same_link_generation() {
        let (commands, _cmd_rx) = mpsc::channel();
        let (tx,outgoing)=mpsc::sync_channel(4);
        let (ev_tx,events)=mpsc::channel();let (_,renamed_peers)=mpsc::channel();let (_,forgotten_peers)=mpsc::channel();let (_,wakes)=mpsc::sync_channel(1);
        let worker=ReceiverWorker{commands,
            metadata_queued:Arc::new(AtomicUsize::new(0)),
            semantic_queued:Arc::new(AtomicUsize::new(0)),
            outgoing,
            delivery_epoch:Arc::new(AtomicU32::new(3)),
            tunnel_outgoing_epoch:Arc::new(AtomicU32::new(1)),
            session_epoch:Arc::new(AtomicU32::new(1)),
            wired_active:Arc::new(AtomicBool::new(false)),
            media_active:Arc::new(AtomicBool::new(false)),
            streaming:Arc::new(AtomicBool::new(false)),
            active_media_peer:Arc::new(std::sync::Mutex::new(None)),
            events,peeked:std::sync::Mutex::new(None),renamed_peers,forgotten_peers,wakes,
            standby:Arc::new(AtomicBool::new(false)),
            standby_wake_epoch:Arc::new(AtomicU32::new(0)),thread:None};
        tx.send((7,2,0,vec![1])).unwrap();tx.send((7,3,0,vec![2])).unwrap();
        assert_eq!(worker.try_outgoing(),Some((7,vec![2])));
        tx.send((7,3,0,vec![3])).unwrap();worker.delivery_epoch.store(4,Ordering::Release);
        assert!(worker.try_outgoing().is_none());
        /* Synchronous tunnel outgoing fence: tunnel_closed / same-gen re-identification
         * immediately retires queued stale tunnel outgoing frames before worker wakes. */
        let tgen = TUNNEL_GEN_BASE + 1;
        worker.tunnel_outgoing_epoch.store(2, Ordering::Release);
        tx.send((tgen, 4, 2, vec![0x52, 0x00])).unwrap();
        worker.tunnel_closed(tgen).unwrap();
        assert!(worker.try_outgoing().is_none());
        tx.send((tgen, 4, 3, vec![0x52, 0x00])).unwrap();
        worker.identification(tgen, vec![1]).unwrap();
        assert!(worker.try_outgoing().is_none());
        let cur_te = worker.tunnel_outgoing_epoch.load(Ordering::Acquire);
        tx.send((tgen, 4, cur_te, vec![0x52, 0x00])).unwrap();
        assert_eq!(worker.try_outgoing(), Some((tgen, vec![0x52, 0x00])));
        /* Session epoch fencing drops in-flight Start(1) results/phases from prior graft sockets. */
        ev_tx.send((1,ReceiverEvent::StartResult(1,Ok("old-pi".into())))).unwrap();
        ev_tx.send((1,ReceiverEvent::Phase(1,ReceiverPhase::Ended))).unwrap();
        worker.begin_stream_session().unwrap();
        ev_tx.send((1,ReceiverEvent::StartResult(1,Ok("late-old-pi".into())))).unwrap();
        ev_tx.send((2,ReceiverEvent::StartResult(1,Ok("fresh-pi".into())))).unwrap();
        ev_tx.send((1,ReceiverEvent::Phase(1,ReceiverPhase::Blocked))).unwrap();
        ev_tx.send((2,ReceiverEvent::Phase(1,ReceiverPhase::Streaming))).unwrap();
        /* Strict FIFO ordering: try_phase() must NOT overtake an unconsumed StartResult! */
        assert_eq!(worker.try_phase(), None);
        assert_eq!(worker.try_result().unwrap().unwrap().1.unwrap(), "fresh-pi");
        assert_eq!(worker.try_phase(), Some((1, ReceiverPhase::Streaming)));
        /* Strict FIFO ordering in reverse: try_result() must NOT overtake an unconsumed Phase! */
        ev_tx.send((2,ReceiverEvent::Phase(1,ReceiverPhase::Ended))).unwrap();
        ev_tx.send((2,ReceiverEvent::StartResult(1,Ok("bounced-pi".into())))).unwrap();
        assert!(worker.try_result().unwrap().is_none());
        assert_eq!(worker.try_phase(), Some((1, ReceiverPhase::Ended)));
        assert_eq!(worker.try_result().unwrap().unwrap().1.unwrap(), "bounced-pi");
        /* Strict FIFO ordering: WiredRelease & ManualConnect must NOT overtake Phase(Ended)! */
        ev_tx.send((2,ReceiverEvent::Phase(1,ReceiverPhase::Ended))).unwrap();
        ev_tx.send((2,ReceiverEvent::WiredRelease(9))).unwrap();
        ev_tx.send((2,ReceiverEvent::ManualConnect(10))).unwrap();
        assert_eq!(worker.try_wired_release(), None);
        assert_eq!(worker.try_manual_connect(), None);
        assert_eq!(worker.try_phase(), Some((1, ReceiverPhase::Ended)));
        assert_eq!(worker.try_manual_connect(), None);
        assert_eq!(worker.try_wired_release(), Some(9));
        assert_eq!(worker.try_manual_connect(), Some(10));
    }
    #[test]
    fn semantic_tcp_retry_reuses_sequence_and_new_child_resets_it() {
        use super::*;
        let listener=TcpListener::bind("127.0.0.1:0").unwrap();
        let std::net::SocketAddr::V4(address)=listener.local_addr().unwrap()else{unreachable!()};
        let server=std::thread::spawn(move|| {
            let mut first=Vec::new();
            for (index,sequence) in [1u32,1,2,1].into_iter().enumerate() {
                let (mut stream,_)=listener.accept().unwrap();let mut head=[0;34];stream.read_exact(&mut head).unwrap();
                assert_eq!(&head[..6],b"CPRX\x03\x09");
                assert_eq!(&head[16..24],&42u64.to_le_bytes());
                let size=u16::from_le_bytes(head[32..34].try_into().unwrap())as usize;
                let mut data=vec![0;size];stream.read_exact(&mut data).unwrap();
                assert_eq!(data[0],2);assert_eq!(u32::from_le_bytes(data[1..5].try_into().unwrap()),sequence);
                if index==0 {first=data;continue;}
                if index==1 {assert_eq!(data,first);}
                stream.write_all(b"CPRA\x02\0\0\0").unwrap();
            }
        });
        let mut client=LoopbackReceiverControl::new(5000).unwrap();client.test_endpoint(address);client.bind_si(42,7);client.bind_child(1234);
        client.semantic(3,2,&[129,0x80]).unwrap();client.bind_child(1234);
        client.semantic(3,2,&[129,0x40]).unwrap();client.bind_child(1235);
        client.semantic(3,2,&[129,0x80]).unwrap();server.join().unwrap();
    }
    #[test]
    fn semantic_output_ack_waits_for_a_complete_tcp_reply() {
        use super::*;
        let listener=TcpListener::bind("127.0.0.1:0").unwrap();
        let std::net::SocketAddr::V4(address)=listener.local_addr().unwrap()else{unreachable!()};
        let server=std::thread::spawn(move|| {
            for (index,ack) in [0u32,0,1].into_iter().enumerate() {
                let (mut stream,_)=listener.accept().unwrap();let mut request=[0;36];stream.read_exact(&mut request).unwrap();
                assert_eq!(&request[..6],b"CPRX\x03\x0a");assert_eq!(&request[32..36],&ack.to_le_bytes());
                stream.write_all(b"CPRA\x02\0\0\0").unwrap();
                stream.write_all(&1u32.to_le_bytes()).unwrap();
                stream.write_all(&(if index==2{0u16}else{6}).to_le_bytes()).unwrap();
                if index<2 {stream.write_all(if index==0{b"@"}else{b"@@\0\x06\x52\0"}).unwrap();}
            }
        });
        let mut client=LoopbackReceiverControl::new(5000).unwrap();client.test_endpoint(address);client.bind_si(42,7);client.bind_child(1234);
        assert_eq!(client.semantic_outgoing(3).unwrap_err().kind(),io::ErrorKind::UnexpectedEof);
        assert_eq!(client.semantic_outgoing(3).unwrap(),Some(b"@@\0\x06\x52\0".to_vec()));
        assert!(client.semantic_outgoing(3).unwrap().is_none());server.join().unwrap();
    }
    #[test]
    fn persistent_connection_reuses_single_tcp_stream_and_recovers_on_server_close() {
        use super::*;
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let std::net::SocketAddr::V4(address) = listener.local_addr().unwrap() else {
            unreachable!()
        };
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let mut poll_req = [0u8; 36];
            stream.read_exact(&mut poll_req).unwrap();
            assert_eq!(&poll_req[..6], b"CPRX\x03\x0a");
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
            stream.write_all(&0u32.to_le_bytes()).unwrap();
            stream.write_all(&0u16.to_le_bytes()).unwrap();

            stream.read_exact(&mut poll_req).unwrap();
            assert_eq!(&poll_req[..6], b"CPRX\x03\x0a");
            assert_eq!(u32::from_le_bytes(poll_req[32..36].try_into().unwrap()), 0);
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
            stream.write_all(&1u32.to_le_bytes()).unwrap();
            stream.write_all(&6u16.to_le_bytes()).unwrap();
            stream.write_all(b"@@\0\x06\x52\0").unwrap();

            let mut status_req = [0u8; 32];
            stream.read_exact(&mut status_req).unwrap();
            assert_eq!(&status_req[..6], b"CPRX\x03\x06");
            stream.write_all(&[b'C', b'P', b'R', b'A', 2, 0, 0, 0, 7, 0, 0, 0]).unwrap();
            drop(stream);

            let (mut stream2, _) = listener.accept().unwrap();
            stream2.read_exact(&mut poll_req).unwrap();
            assert_eq!(u32::from_le_bytes(poll_req[32..36].try_into().unwrap()), 1);
            stream2.write_all(b"CPRA\x02\0\0\0").unwrap();
            stream2.write_all(&1u32.to_le_bytes()).unwrap();
            stream2.write_all(&0u16.to_le_bytes()).unwrap();
        });
        let mut client = LoopbackReceiverControl::new(5000).unwrap();
        client.test_endpoint(address);
        client.bind_si(42, 7);
        client.bind_child(1234);
        assert!(client.semantic_outgoing(3).unwrap().is_none());
        assert_eq!(
            client.semantic_outgoing(3).unwrap(),
            Some(b"@@\0\x06\x52\0".to_vec())
        );
        assert_eq!(client.observe(3).unwrap(), ReceiverPhase::Streaming);
        assert!(client.semantic_outgoing(3).unwrap().is_none());
        server.join().unwrap();
    }

    #[test]
    fn semantic_outgoing_allows_applinks_messages_and_rejects_unknown() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let std::net::SocketAddr::V4(address) = listener.local_addr().unwrap() else {
            unreachable!()
        };
        let allowed_ids: [u16; 3] = [0xad00, 0xad02, 0xad03];
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let mut poll_req = [0u8; 36];
            for (i, &id) in allowed_ids.iter().enumerate() {
                stream.read_exact(&mut poll_req).unwrap();
                let seq = (i + 1) as u32;
                let frame = [0x40, 0x40, 0, 6, (id >> 8) as u8, id as u8];
                stream.write_all(b"CPRA\x02\0\0\0").unwrap();
                stream.write_all(&seq.to_le_bytes()).unwrap();
                stream.write_all(&(frame.len() as u16).to_le_bytes()).unwrap();
                stream.write_all(&frame).unwrap();
            }
            // Reject an undeclared message ID.
            stream.read_exact(&mut poll_req).unwrap();
            let bad = [0x40, 0x40, 0, 6, 0xde, 0xad];
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
            stream.write_all(&4u32.to_le_bytes()).unwrap();
            stream.write_all(&(bad.len() as u16).to_le_bytes()).unwrap();
            stream.write_all(&bad).unwrap();
        });
        let mut client = LoopbackReceiverControl::new(5000).unwrap();
        client.test_endpoint(address);
        client.bind_si(42, 7);
        client.bind_child(1234);
        for &id in &allowed_ids {
            let expected = vec![0x40, 0x40, 0, 6, (id >> 8) as u8, id as u8];
            assert_eq!(client.semantic_outgoing(3).unwrap(), Some(expected));
        }
        let err = client.semantic_outgoing(3).unwrap_err();
        assert!(err.to_string().contains("forbidden semantic output"), "unexpected err: {err}");
        server.join().unwrap();
    }
    use super::*;
    use std::cell::RefCell;
    use std::net::TcpListener;
    use std::rc::Rc;
    use std::sync::mpsc;

    #[test]
    fn metadata_envelope_is_bounded_and_bound_to_native_session() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let std::net::SocketAddr::V4(address) = listener.local_addr().unwrap() else {
            unreachable!()
        };
        let frame = b"@@\0\x06\x50\x01";
        for (op, si, payload) in [
            (OP_NOW_PLAYING, None, &frame[..]),
            (OP_START, Some((42, 7)), &frame[..]),
            (OP_NOW_PLAYING, Some((42, 7)), &[][..]),
            (OP_NOW_PLAYING, Some((42, 7)), &[0u8; 4097][..]),
        ] {
            assert_eq!(
                LoopbackReceiverControl::exchange_payload(address, op, 3, 5000, si, Some(payload))
                    .err()
                    .unwrap()
                    .kind(),
                io::ErrorKind::InvalidInput
            );
        }
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let mut request = [0u8; 40];
            stream.read_exact(&mut request).unwrap();
            assert_eq!(&request[..8], b"CPRX\x03\x08\0\0");
            assert_eq!(&request[8..12], &3u32.to_le_bytes());
            assert_eq!(&request[16..24], &42u64.to_le_bytes());
            assert_eq!(&request[24..28], &7u32.to_le_bytes());
            assert_eq!(&request[28..32], &[0; 4]);
            assert_eq!(&request[32..34], &6u16.to_le_bytes());
            assert_eq!(&request[34..], b"@@\0\x06\x50\x01");
            for byte in b"CPRA\x02\0\0\0" {
                stream.write_all(&[*byte]).unwrap();
            }
        });
        LoopbackReceiverControl::exchange_payload(
            address,
            OP_NOW_PLAYING,
            3,
            5000,
            Some((42, 7)),
            Some(frame),
        )
        .unwrap();
        server.join().unwrap();
    }

    #[test]
    fn status_flags_are_strict_and_generation_bound() {
        for (flags, expected) in [
            (0, Some(ReceiverPhase::Waiting)),
            (5, Some(ReceiverPhase::Connecting)),
            (7, Some(ReceiverPhase::Streaming)),
            (4, Some(ReceiverPhase::Ended)),
            (1, None),
            (6, None),
            (8, None),
        ] {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let std::net::SocketAddr::V4(address) = listener.local_addr().unwrap() else {
                unreachable!()
            };
            let server = std::thread::spawn(move || {
                let (mut stream, _) = listener.accept().unwrap();
                let mut request = [0; 32];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(&request[..6], b"CPRX\x03\x06");
                assert_eq!(&request[8..12], &3u32.to_le_bytes());
                assert_eq!(&request[24..28], &7u32.to_le_bytes());
                stream
                    .write_all(&[b'C', b'P', b'R', b'A', 2, 0, 0, 0, flags, 0, 0, 0])
                    .unwrap();
            });
            let result =
                LoopbackReceiverControl::exchange_bound(address, OP_STATUS, 3, 5000, Some((42, 7)));
            match expected {
                Some(p) => assert_eq!(result.unwrap().observation, Some(p)),
                None => assert!(result.is_err()),
            }
            server.join().unwrap();
        }
    }

    #[derive(Default)]
    struct State {
        calls: Vec<(u8, u32)>,
        reject_start: bool,
        busy_stops: usize,
    }

    struct Mock(Rc<RefCell<State>>);
    impl ReceiverControl for Mock {
        fn start(&mut self, generation: u32) -> io::Result<()> {
            let mut state = self.0.borrow_mut();
            state.calls.push((OP_START, generation));
            if state.reject_start {
                return Err(io::Error::other("not ready"));
            }
            Ok(())
        }
        fn stop(&mut self, generation: u32) -> io::Result<()> {
            let mut state = self.0.borrow_mut();
            state.calls.push((OP_STOP, generation));
            if state.busy_stops > 0 {
                state.busy_stops -= 1;
                return Err(io::Error::from(io::ErrorKind::WouldBlock));
            }
            Ok(())
        }
    }

    #[test]
    fn lease_stops_only_the_accepted_generation() {
        let state = Rc::new(RefCell::new(State::default()));
        {
            let mut lease = ReceiverLease::new(Mock(state.clone()));
            lease.start(7).unwrap();
            lease.start(7).unwrap();
            lease.start(8).unwrap();
        }
        assert_eq!(
            state.borrow().calls,
            [(OP_START, 7), (OP_STOP, 7), (OP_START, 8), (OP_STOP, 8)]
        );
    }

    #[test]
    fn failed_start_can_retry_and_stops_only_accepted_generation() {
        let state = Rc::new(RefCell::new(State {
            reject_start: true,
            ..State::default()
        }));
        {
            let mut lease = ReceiverLease::new(Mock(state.clone()));
            assert!(lease.start(9).is_err());
            state.borrow_mut().reject_start = false;
            lease.start(9).unwrap();
        }
        assert_eq!(
            state.borrow().calls,
            [(OP_START, 9), (OP_START, 9), (OP_STOP, 9)]
        );
    }

    #[test]
    fn busy_stop_retries_before_releasing_generation() {
        let state = Rc::new(RefCell::new(State {
            busy_stops: 2,
            ..State::default()
        }));
        let mut lease = ReceiverLease::new(Mock(state.clone()));
        lease.start(11).unwrap();
        lease.reset();
        assert!(lease.active.is_none());
        assert_eq!(
            state.borrow().calls,
            [(OP_START, 11), (OP_STOP, 11), (OP_STOP, 11), (OP_STOP, 11)]
        );
    }

    #[test]
    fn failed_stop_blocks_new_generation() {
        let state = Rc::new(RefCell::new(State {
            busy_stops: 20,
            ..State::default()
        }));
        let mut lease = ReceiverLease::new(Mock(state.clone()));
        lease.start(11).unwrap();
        assert_eq!(
            lease.start(12).unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
        assert_eq!(lease.active, Some(11));
        assert!(!state.borrow().calls.contains(&(OP_START, 12)));
        state.borrow_mut().busy_stops = 0;
        lease.reset();
        assert!(lease.active.is_none());
    }

    #[test]
    fn loopback_wire_contract_carries_generation_and_requires_ack() {
        let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
        let address = match listener.local_addr().unwrap() {
            std::net::SocketAddr::V4(address) => address,
            _ => unreachable!(),
        };
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let mut request = [0u8; 16];
            stream.read_exact(&mut request).unwrap();
            assert_eq!(&request[..8], b"CPRX\x02\x01\0\0");
            assert_eq!(&request[8..12], &0x1234_5678u32.to_le_bytes());
            assert_eq!(&request[12..14], &5000u16.to_le_bytes());
            assert_eq!(&request[14..], &[0, 0]);
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
        });
        LoopbackReceiverControl::request_to(address, OP_START, 0x1234_5678, 5000).unwrap();
        server.join().unwrap();
    }

    #[test]
    fn invalid_advertised_port_is_rejected_before_connect() {
        assert!(LoopbackReceiverControl::new(0).is_err());
        assert!(LoopbackReceiverControl::new(65_536).is_err());
    }

    #[test]
    fn identity_response_is_bounded_validated_and_reassembled() {
        for (payload, valid) in [
            (b"\x06\0id-123".to_vec(), true),
            (b"\0\0".to_vec(), false),
            (b"\xfd\0".to_vec(), false),
            (b"\x06\0short".to_vec(), false),
            (b"\x03\0a\0b".to_vec(), false),
            (b"\x01\0\xff".to_vec(), false),
        ] {
            let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
            let address = match listener.local_addr().unwrap() {
                std::net::SocketAddr::V4(address) => address,
                _ => unreachable!(),
            };
            let server = std::thread::spawn(move || {
                let (mut stream, _) = listener.accept().unwrap();
                let mut request = [0u8; 16];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(&request[..8], b"CPRX\x02\x05\0\0");
                assert_eq!(&request[8..12], &37u32.to_le_bytes());
                for byte in b"CPRA\x02\0\0\0".iter().chain(payload.iter()) {
                    stream.write_all(&[*byte]).unwrap();
                }
            });
            let result = LoopbackReceiverControl::exchange_to(address, OP_IDENTITY, 37, 5000);
            if valid {
                assert_eq!(result.unwrap().as_deref(), Some("id-123"));
            } else {
                assert!(result.is_err());
            }
            server.join().unwrap();
        }
    }

    #[test]
    fn worker_stops_receiver_when_identity_is_missing() {
        struct MissingIdentity(mpsc::Sender<(u8, u32)>);
        impl ReceiverControl for MissingIdentity {
            fn start(&mut self, g: u32) -> io::Result<()> {
                self.0.send((OP_START, g)).unwrap();
                Ok(())
            }
            fn stop(&mut self, g: u32) -> io::Result<()> {
                self.0.send((OP_STOP, g)).unwrap();
                Ok(())
            }
        }
        let (calls, recorded) = mpsc::channel();
        let worker = ReceiverWorker::new(MissingIdentity(calls));
        worker.start(29).unwrap();
        assert_eq!(
            recorded.recv_timeout(Duration::from_secs(1)).unwrap(),
            (OP_START, 29)
        );
        assert_eq!(
            recorded.recv_timeout(Duration::from_secs(1)).unwrap(),
            (OP_STOP, 29)
        );
        drop(worker);
    }

    #[test]
    fn worker_does_not_block_link_and_resets_after_late_start() {
        struct SlowReceiver {
            entered: mpsc::Sender<()>,
            release: mpsc::Receiver<()>,
            calls: mpsc::Sender<(u8, u32)>,
        }
        impl ReceiverControl for SlowReceiver {
            fn start(&mut self, generation: u32) -> io::Result<()> {
                self.entered.send(()).unwrap();
                self.release.recv().unwrap();
                self.calls.send((OP_START, generation)).unwrap();
                Ok(())
            }
            fn stop(&mut self, generation: u32) -> io::Result<()> {
                self.calls.send((OP_STOP, generation)).unwrap();
                Ok(())
            }
        }
        let (entered, observed) = mpsc::channel();
        let (release, held) = mpsc::channel();
        let (calls, recorded) = mpsc::channel();
        let worker = ReceiverWorker::new(SlowReceiver {
            entered,
            release: held,
            calls,
        });
        worker.start(17).unwrap();
        observed.recv_timeout(Duration::from_secs(1)).unwrap();
        assert!(worker.try_result().unwrap().is_none());
        worker.reset().unwrap();
        release.send(()).unwrap();
        drop(worker);
        assert_eq!(recorded.recv().unwrap(), (OP_START, 17));
        assert_eq!(recorded.recv().unwrap(), (OP_STOP, 17));
    }
    #[test]
    fn si_wire_contract_binds_full_epoch_and_session() {
        let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
        let address = match listener.local_addr().unwrap() {
            std::net::SocketAddr::V4(a) => a,
            _ => unreachable!(),
        };
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream
                .set_read_timeout(Some(Duration::from_secs(2)))
                .unwrap();
            let mut f = [0; 32];
            stream.read_exact(&mut f).unwrap();
            assert_eq!(&f[..8], b"CPRX\x03\x01\0\0");
            assert_eq!(&f[16..24], &0x123456789abcdef0u64.to_le_bytes());
            assert_eq!(&f[24..28], &7u32.to_le_bytes());
            assert_eq!(&f[28..], [0; 4]);
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
        });
        LoopbackReceiverControl::exchange_bound(
            address,
            OP_START,
            3,
            5000,
            Some((0x123456789abcdef0, 7)),
        )
        .unwrap();
        server.join().unwrap();
    }
    #[test]
    fn worker_reports_ended_phase_even_after_rfcomm_reset() {
        use std::sync::atomic::{AtomicBool, Ordering};
        struct DetachedEnd(Arc<AtomicBool>);
        impl ReceiverControl for DetachedEnd {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn poll(&mut self) -> io::Result<ReceiverPhase> {
                if self.0.load(Ordering::Acquire) {
                    Ok(ReceiverPhase::Ended)
                } else {
                    Ok(ReceiverPhase::Streaming)
                }
            }
        }
        let ended = Arc::new(AtomicBool::new(false));
        let worker = ReceiverWorker::new(DetachedEnd(ended.clone()));
        worker.reset().unwrap();
        ended.store(true, Ordering::Release);
        let deadline = std::time::Instant::now() + Duration::from_secs(3);
        let mut observed = None;
        while std::time::Instant::now() < deadline {
            if let Some(item) = worker.try_phase() {
                observed = Some(item);
                break;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        assert_eq!(observed, Some((0, ReceiverPhase::Ended)));
        drop(worker);
    }
    #[test]
    fn wired_release_reaches_the_link_loop_without_any_wireless_admission() {
        use super::*;
        struct Unbound(u32);
        impl ReceiverControl for Unbound {
            fn start(&mut self, _: u32) -> io::Result<()> {
                panic!("a wired release must not start a receiver by itself")
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn take_wired_release(&mut self) -> Option<u32> {
                self.0 += 1;
                // Two distinct releases, then quiet: neither is deduplicated.
                (self.0 <= 2).then_some(self.0)
            }
        }
        let worker = ReceiverWorker::new(Unbound(0));
        let deadline = std::time::Instant::now() + Duration::from_secs(10);
        let mut seen = Vec::new();
        while seen.len() < 2 && std::time::Instant::now() < deadline {
            match worker.try_wired_release() {
                Some(release) => seen.push(release),
                None => std::thread::sleep(Duration::from_millis(10)),
            }
        }
        assert_eq!(seen, vec![1, 2]);
        assert!(worker.try_phase().is_none());
    }
    #[test]
    fn standalone_loopback_poll_tracks_streaming_and_ended() {
        let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
        let address = match listener.local_addr().unwrap() {
            std::net::SocketAddr::V4(v4) => v4,
            _ => unreachable!(),
        };
        let server = thread::spawn(move || {
            for (expected_op, status, obs) in [
                (OP_START, 0u8, None),
                (OP_STATUS, 0u8, Some(0u8)),
                (OP_STATUS, 0u8, Some(5u8)),
                (OP_STATUS, 0u8, Some(7u8)),
                (OP_STATUS, 2u8, None),
            ] {
                let (mut stream, _) = listener.accept().unwrap();
                let mut req = [0u8; 16];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(&req[..4], b"CPRX");
                assert_eq!(req[4], VERSION);
                assert_eq!(req[5], expected_op);
                stream.write_all(&[b'C', b'P', b'R', b'A', VERSION, status, 0, 0]).unwrap();
                if let Some(flags) = obs {
                    stream.write_all(&[flags, 0, 0, 0]).unwrap();
                }
            }
        });
        let mut client = LoopbackReceiverControl::new(5000).unwrap();
        client.test_endpoint(address);
        assert_eq!(client.poll().unwrap(), ReceiverPhase::Unknown);
        client.start(1).unwrap();
        assert_eq!(client.poll().unwrap(), ReceiverPhase::Waiting);
        assert_eq!(client.poll().unwrap(), ReceiverPhase::Connecting);
        assert_eq!(client.poll().unwrap(), ReceiverPhase::Streaming);
        // BAD_REQUEST (2) after receiver process restart clears active_generation and reports Ended.
        assert_eq!(client.poll().unwrap(), ReceiverPhase::Ended);
        assert_eq!(client.poll().unwrap(), ReceiverPhase::Unknown);
        server.join().unwrap();
    }

    #[test]
    fn worker_media_active_tracks_start_draining_and_reset() {
        use std::sync::atomic::{AtomicU8, Ordering};
        struct PhaseReceiver(Arc<AtomicU8>);
        impl ReceiverControl for PhaseReceiver {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-123".into())
            }
            fn poll(&mut self) -> io::Result<ReceiverPhase> {
                Ok(match self.0.load(Ordering::Acquire) {
                    1 => ReceiverPhase::Waiting,
                    2 => ReceiverPhase::Streaming,
                    3 => ReceiverPhase::Draining,
                    4 => ReceiverPhase::Ended,
                    _ => ReceiverPhase::Unknown,
                })
            }
        }
        let phase = Arc::new(AtomicU8::new(0));
        let worker = ReceiverWorker::new(PhaseReceiver(phase.clone()));
        assert!(!worker.is_media_active());
        phase.store(1, Ordering::Release);
        worker.start(1).unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while worker.try_result().unwrap().is_none() {
            assert!(std::time::Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(5));
        }
        assert!(worker.is_media_active());
        // Draining keeps media_active=true so uap_watcher does not self-cannibalize.
        phase.store(3, Ordering::Release);
        let deadline = std::time::Instant::now() + Duration::from_secs(4);
        while worker.try_phase().is_none() {
            assert!(std::time::Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(20));
        }
        assert!(worker.is_media_active());
        // Reset clears media_active immediately once stop succeeds.
        phase.store(0, Ordering::Release);
        worker.reset().unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while worker.is_media_active() {
            assert!(std::time::Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(10));
        }
        drop(worker);
    }

    #[test]
    fn worker_reset_forwards_one_shot_ended_from_sync_poll() {
        use std::sync::atomic::{AtomicBool, Ordering};
        struct OneShotEnd {
            fired: AtomicBool,
            reset_called: Arc<AtomicBool>,
        }
        impl ReceiverControl for OneShotEnd {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                self.reset_called.store(true, Ordering::Release);
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-123".into())
            }
            fn poll(&mut self) -> io::Result<ReceiverPhase> {
                if self.reset_called.load(Ordering::Acquire)
                    && !self.fired.swap(true, Ordering::AcqRel)
                {
                    Ok(ReceiverPhase::Ended)
                } else {
                    Ok(ReceiverPhase::Streaming)
                }
            }
        }
        let reset_called = Arc::new(AtomicBool::new(false));
        let worker = ReceiverWorker::new(OneShotEnd {
            fired: AtomicBool::new(false),
            reset_called,
        });
        worker.start(1).unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while worker.try_result().unwrap().is_none() {
            assert!(std::time::Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(5));
        }
        worker.reset().unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        let mut got_ended = false;
        while std::time::Instant::now() < deadline {
            if let Some((_, phase)) = worker.try_phase() {
                if phase == ReceiverPhase::Ended {
                    got_ended = true;
                    break;
                }
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert!(got_ended, "Command::Reset sync poll swallowed one-shot Ended!");
        drop(worker);
    }

    #[test]
    fn worker_reset_synthesizes_ended_when_stop_already_cleared_binding() {
        use std::sync::atomic::{AtomicBool, Ordering};
        struct ClearedOnStop {
            cleared: AtomicBool,
        }
        impl ReceiverControl for ClearedOnStop {
            fn start(&mut self, _: u32) -> io::Result<()> {
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                // Mirrors SiReceiverControl::stop() seeing app=-1, child=0 and clearing binding.
                self.cleared.store(true, Ordering::Release);
                Ok(())
            }
            fn pairing_identity(&mut self, _: u32) -> io::Result<String> {
                Ok("id-123".into())
            }
            fn poll(&mut self) -> io::Result<ReceiverPhase> {
                if self.cleared.load(Ordering::Acquire) {
                    Ok(ReceiverPhase::Unknown)
                } else {
                    Ok(ReceiverPhase::Streaming)
                }
            }
        }
        let worker = ReceiverWorker::new(ClearedOnStop {
            cleared: AtomicBool::new(false),
        });
        worker.start(1).unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while worker.try_result().unwrap().is_none() {
            assert!(std::time::Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(5));
        }
        assert!(worker.is_media_active());
        worker.reset().unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        let mut got_ended = false;
        while std::time::Instant::now() < deadline {
            if let Some((_, phase)) = worker.try_phase() {
                if phase == ReceiverPhase::Ended {
                    got_ended = true;
                    break;
                }
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert!(
            got_ended,
            "Command::Reset must synthesize Ended when stop() already cleared SI binding"
        );
        assert!(!worker.is_media_active());
        drop(worker);
    }

    #[test]
    fn lease_start_does_not_short_circuit_draining_generation() {
        struct DrainingControl {
            allow_stop: bool,
            starts: usize,
        }
        impl ReceiverControl for DrainingControl {
            fn start(&mut self, _: u32) -> io::Result<()> {
                self.starts += 1;
                Ok(())
            }
            fn stop(&mut self, _: u32) -> io::Result<()> {
                if self.allow_stop {
                    Ok(())
                } else {
                    Err(io::Error::other("still draining"))
                }
            }
        }
        let mut lease = ReceiverLease::new(DrainingControl {
            allow_stop: false,
            starts: 0,
        });
        lease.start(7).unwrap();
        assert_eq!(lease.control.starts, 1);
        /* Same generation while healthy short-circuits. */
        lease.start(7).unwrap();
        assert_eq!(lease.control.starts, 1);
        /* Failed reset marks lease draining; BounceReceiver start(7) MUST NOT short-circuit to Ok. */
        lease.reset();
        let err = lease.start(7).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::WouldBlock);
        assert_eq!(lease.control.starts, 1);
        /* Once stop completes, start(7) actually restarts generation 7. */
        lease.control.allow_stop = true;
        lease.start(7).unwrap();
        assert_eq!(lease.control.starts, 2);
    }

    #[test]
    fn worker_preserves_order_across_close_replace_and_same_gen_reidentify() {
        use std::sync::{Condvar, Mutex};

        #[derive(Clone, Debug, PartialEq, Eq)]
        enum Ev {
            Begin(u32, u8),
            Sem(u32, u8, u8),
            Meta(u32, u8),
        }

        struct PausedControl {
            log: Arc<Mutex<Vec<Ev>>>,
            paused: Arc<(Mutex<bool>, Condvar)>,
            release: Arc<(Mutex<bool>, Condvar)>,
            poll_count: usize,
        }
        impl ReceiverControl for PausedControl {
            fn start(&mut self, _: u32) -> io::Result<()> { Ok(()) }
            fn stop(&mut self, _: u32) -> io::Result<()> { Ok(()) }
            fn semantic(&mut self, gen_id: u32, kind: u8, data: &[u8]) -> io::Result<()> {
                let tag = data.last().copied().unwrap_or(0);
                let ev = if kind == 0 {
                    Ev::Begin(gen_id, tag)
                } else {
                    Ev::Sem(gen_id, kind, tag)
                };
                self.log.lock().unwrap().push(ev);
                Ok(())
            }
            fn now_playing(&mut self, gen_id: u32, frame: &[u8]) -> io::Result<()> {
                self.log
                    .lock()
                    .unwrap()
                    .push(Ev::Meta(gen_id, frame.last().copied().unwrap_or(0)));
                Ok(())
            }
            fn semantic_outgoing(&mut self, _: u32) -> io::Result<Option<Vec<u8>>> {
                self.poll_count += 1;
                if self.poll_count == 1 {
                    let (m, cv) = &*self.paused;
                    *m.lock().unwrap() = true;
                    cv.notify_all();
                    let (rm, rcv) = &*self.release;
                    let mut g = rm.lock().unwrap();
                    while !*g {
                        g = rcv.wait(g).unwrap();
                    }
                }
                Ok(None)
            }
        }

        for mode in ["replace", "two_steps", "one_step"] {
            let log = Arc::new(Mutex::new(Vec::new()));
            let paused = Arc::new((Mutex::new(false), Condvar::new()));
            let release = Arc::new((Mutex::new(false), Condvar::new()));
            let worker = ReceiverWorker::new(PausedControl {
                log: log.clone(),
                paused: paused.clone(),
                release: release.clone(),
                poll_count: 0,
            });
            let g1 = TUNNEL_GEN_BASE + 1;
            let g2 = if mode == "replace" { TUNNEL_GEN_BASE + 2 } else { g1 };
            worker.identification(g1, vec![0x40, 0x40, 0, 7, 0x1D, 0x01, 1]).unwrap();
            {
                let (m, cv) = &*paused;
                let mut g = m.lock().unwrap();
                while !*g {
                    g = cv.wait(g).unwrap();
                }
            }
            // Worker is paused inside semantic_outgoing after first BEGIN(g1, 1).
            // Enqueue stale frame on g1, transition, then fresh BEGIN + frames on g2.
            worker.semantic(g1, 1, vec![0x40, 0x40, 0, 7, 0x52, 0x01, 0xAA]).unwrap();
            worker.now_playing(g1, vec![0x40, 0x40, 0, 7, 0x50, 0x01, 0xAB]).unwrap();
            if mode == "replace" || mode == "two_steps" {
                worker.tunnel_closed(g1).unwrap();
            }
            worker.identification(g2, vec![0x40, 0x40, 0, 7, 0x1D, 0x01, 2]).unwrap();
            worker.semantic(g2, 1, vec![0x40, 0x40, 0, 7, 0x52, 0x01, 0xBB]).unwrap();
            worker.semantic(g2, 2, vec![7, 4, 0xCC]).unwrap();
            worker.now_playing(g2, vec![0x40, 0x40, 0, 7, 0x50, 0x01, 0xDD]).unwrap();

            {
                let (rm, rcv) = &*release;
                *rm.lock().unwrap() = true;
                rcv.notify_all();
            }

            let deadline = std::time::Instant::now() + Duration::from_secs(2);
            while std::time::Instant::now() < deadline {
                if log.lock().unwrap().len() >= 5 {
                    break;
                }
                std::thread::sleep(Duration::from_millis(5));
            }
            let events = log.lock().unwrap().clone();
            assert_eq!(
                events,
                vec![
                    Ev::Begin(g1, 1),
                    Ev::Begin(g2, 2),
                    Ev::Sem(g2, 1, 0xBB),
                    Ev::Sem(g2, 2, 0xCC),
                    Ev::Meta(g2, 0xDD),
                ],
                "mode={mode}: stale frames leaked or fresh frames reordered/dropped"
            );
            drop(worker);
        }
    }
}
