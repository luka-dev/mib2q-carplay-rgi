//! SI-owned receiver admission. SI is authoritative for device/child lifetime;
//! the existing receiver bridge is authoritative for AirPlay readiness and pi.
use crate::receiver_control::{
    LoopbackReceiverControl, PeerIdentity, ReceiverControl, ReceiverPhase,
};
use std::io::{self, Read, Write};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const SIZE: usize = 192;
const HELLO: u8 = 1;
const SNAPSHOT: u8 = 2;
const UPSERT: u8 = 3;
const ACTIVATE: u8 = 4;
const CANCEL: u8 = 5;
const SET_POLICY: u8 = 9;
const FORGET_PEER: u8 = 12;

#[derive(Debug, Clone, Copy)]
struct Reply {
    epoch: u64,
    result: u32,
    device: u32,
    session: u32,
    app: i32,
    state: i32,
    active_device: u32,
    child: u32,
    /// Word 60: bit 0 phone present, bit 1 wired CarPlay active, bits 2..7
    /// manual-connect counter from HMI taps, bits 8..31 SI's wired-release
    /// counter. An SI without the counters sends zero.
    wired_active: bool,
    manual_connect: u32,
    wired_release: u32,
}
const WIRED_ACTIVE: u32 = 2;
const MANUAL_CONNECT_SHIFT: u32 = 2;
const MANUAL_CONNECT_MASK: u32 = 0x3F;
fn word(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}
fn put(bytes: &mut [u8], offset: usize, value: u32) {
    bytes[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}
fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}
fn field(out: &mut [u8], value: &str) -> io::Result<()> {
    if value.is_empty() || value.len() >= out.len() || value.chars().any(char::is_control) {
        return Err(invalid("invalid SI text field"));
    }
    out[..value.len()].copy_from_slice(value.as_bytes());
    Ok(())
}
fn encode(
    operation: u8,
    flags: u8,
    request: u32,
    epoch: u64,
    daemon: u32,
    link: u32,
    session: u32,
    peer: &PeerIdentity,
) -> io::Result<[u8; SIZE]> {
    let mut bytes = [0; SIZE];
    bytes[..4].copy_from_slice(b"SIW2");
    bytes[4] = 2;
    bytes[5] = operation;
    bytes[6] = flags;
    put(&mut bytes, 8, SIZE as u32);
    put(&mut bytes, 12, request);
    bytes[16..24].copy_from_slice(&epoch.to_le_bytes());
    put(&mut bytes, 24, daemon);
    put(&mut bytes, 28, link);
    put(&mut bytes, 160, session);
    if !peer
        .key
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || b":-_".contains(&b))
    {
        return Err(invalid("invalid SI phone key"));
    }
    field(&mut bytes[32..64], &peer.key)?;
    field(&mut bytes[64..160], &peer.name)?;
    Ok(bytes)
}
fn decode(bytes: &[u8; SIZE], operation: u8, request: u32) -> io::Result<Reply> {
    if &bytes[..4] != b"SIR2"
        || bytes[4] != 2
        || bytes[5] != operation
        || bytes[6..8] != [0, 0]
        || word(bytes, 8) != SIZE as u32
        || word(bytes, 12) != request
        || bytes[24..32]
            .iter()
            .chain(bytes[64..].iter())
            .any(|&b| b != 0)
    {
        return Err(invalid("invalid SI response envelope"));
    }
    Ok(Reply {
        epoch: u64::from_le_bytes(bytes[16..24].try_into().unwrap()),
        result: word(bytes, 32),
        device: word(bytes, 36),
        session: word(bytes, 40),
        app: word(bytes, 44) as i32,
        state: word(bytes, 48) as i32,
        active_device: word(bytes, 52),
        child: word(bytes, 56),
        wired_active: word(bytes, 60) & WIRED_ACTIVE != 0,
        manual_connect: (word(bytes, 60) >> MANUAL_CONNECT_SHIFT) & MANUAL_CONNECT_MASK,
        wired_release: word(bytes, 60) >> 8,
    })
}

/// Edge detector over SI's wired-release and manual-connect counters. Both
/// belong to one SI epoch: the first reply of an epoch is only a baseline, so
/// neither a daemon start nor an SI restart triggers a spurious edge.
#[derive(Debug, Default)]
struct WiredWatch {
    epoch: u64,
    counter: u32,
    wired_active: bool,
    pending: Option<u32>,
    manual_counter: u32,
    manual_pending: Option<u32>,
}
impl WiredWatch {
    fn observe(&mut self, reply: &Reply) {
        self.wired_active = reply.wired_active;
        if self.epoch != reply.epoch {
            self.epoch = reply.epoch;
            self.counter = reply.wired_release;
            self.pending = None;
            self.manual_counter = reply.manual_connect;
            self.manual_pending = None;
        } else {
            if self.counter != reply.wired_release {
                self.counter = reply.wired_release;
                self.pending = Some(reply.wired_release);
            }
            if self.manual_counter != reply.manual_connect {
                self.manual_counter = reply.manual_connect;
                self.manual_pending = Some(reply.manual_connect);
            }
        }
    }
}

/// A key no phone can have: SNAPSHOT for it reads SI state and touches no
/// phone record or admission freshness.
fn watch_identity() -> PeerIdentity {
    PeerIdentity {
        key: "wired-release-watch".into(),
        name: "watch".into(),
    }
}
const WATCH_DEADLINE: Duration = Duration::from_secs(1);

#[derive(Clone)]
struct Client {
    path: PathBuf,
    daemon: u32,
    serial: Arc<Mutex<u32>>,
    wired: Arc<Mutex<WiredWatch>>,
}
impl Client {
    fn new(path: PathBuf) -> io::Result<Self> {
        if !path.is_absolute() || path.as_os_str().len() > 100 {
            return Err(invalid(
                "SI endpoint must be an absolute local socket path of at most 100 bytes",
            ));
        }
        let mut random = [0; 4];
        std::fs::File::open("/dev/urandom")
            .map_err(|e| io::Error::new(e.kind(), format!("SI epoch random open: {e}")))?
            .read_exact(&mut random)
            .map_err(|e| io::Error::new(e.kind(), format!("SI epoch random read: {e}")))?;
        let daemon = u32::from_ne_bytes(random).max(1);
        Ok(Self {
            path,
            daemon,
            serial: Arc::new(Mutex::new(0)),
            wired: Arc::new(Mutex::new(WiredWatch::default())),
        })
    }
    fn call(
        &self,
        operation: u8,
        epoch: u64,
        link: u32,
        session: u32,
        peer: &PeerIdentity,
    ) -> io::Result<Reply> {
        self.call_within(operation, epoch, link, session, peer, Duration::from_secs(5))
    }
    fn call_within(
        &self,
        operation: u8,
        epoch: u64,
        link: u32,
        session: u32,
        peer: &PeerIdentity,
        budget: Duration,
    ) -> io::Result<Reply> {
        self.call_within_flags(operation, 0, epoch, link, session, peer, budget)
    }
    fn call_within_flags(
        &self,
        operation: u8,
        flags: u8,
        epoch: u64,
        link: u32,
        session: u32,
        peer: &PeerIdentity,
        budget: Duration,
    ) -> io::Result<Reply> {
        let request = {
            let mut counter = self
                .serial
                .lock()
                .map_err(|_| invalid("SI request ledger poisoned"))?;
            *counter = counter
                .checked_add(1)
                .ok_or_else(|| invalid("SI request sequence exhausted"))?;
            *counter
        };
        let bytes = encode(
            operation,
            flags,
            request,
            epoch,
            self.daemon,
            link,
            session,
            peer,
        )?;
        let deadline = Instant::now() + budget;
        loop {
            let exchange = (|| -> io::Result<[u8; SIZE]> {
                let mut stream = UnixStream::connect(&self.path)?;
                let remaining = deadline.saturating_duration_since(Instant::now());
                if remaining.is_zero() {
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "SI request deadline",
                    ));
                }
                stream.set_read_timeout(Some(remaining.min(Duration::from_secs(2))))?;
                stream.set_write_timeout(Some(remaining.min(Duration::from_secs(2))))?;
                stream.write_all(&bytes)?;
                let mut response = [0; SIZE];
                stream.read_exact(&mut response)?;
                Ok(response)
            })();
            let response = match exchange {
                Ok(response) => response,
                Err(error)
                    if Instant::now() < deadline
                        && matches!(
                            error.kind(),
                            io::ErrorKind::TimedOut
                                | io::ErrorKind::WouldBlock
                                | io::ErrorKind::UnexpectedEof
                                | io::ErrorKind::ConnectionReset
                                | io::ErrorKind::BrokenPipe
                        ) =>
                {
                    // Unknown outcome: retry the exact request ID/payload.
                    // SI's retained result prevents a second native action.
                    std::thread::sleep(Duration::from_millis(20));
                    continue;
                }
                Err(error) => return Err(error),
            };
            let reply = decode(&response, operation, request)?;
            if reply.epoch == 0 {
                return Err(invalid("empty SI epoch"));
            }
            if operation != HELLO && reply.epoch != epoch {
                return Err(io::Error::new(
                    io::ErrorKind::ConnectionAborted,
                    "SI restarted during request",
                ));
            }
            match reply.result {
                0 => {
                    if let Ok(mut wired) = self.wired.lock() {
                        wired.observe(&reply);
                    }
                    return Ok(reply);
                }
                6 if Instant::now() < deadline => std::thread::sleep(Duration::from_millis(20)),
                3 | 6 => return Err(io::Error::new(io::ErrorKind::WouldBlock, "SI busy")),
                2 => return Err(invalid("stale SI session/link/daemon epoch")),
                7 => {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        "SI policy denied",
                    ));
                }
                8 => {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        "SI coding denied (check 5F CarPlay coding and USB=iPod)",
                    ));
                }
                9 => {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        "SI FEC denied (verify SI appFecInfo / FEC 00060800)",
                    ));
                }
                10 => {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        "SI device/method denied",
                    ));
                }
                11 => {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        "SI FEC and coding denied (verify SI appFecInfo / 00060800 and 5F CarPlay/USB=iPod coding)",
                    ));
                }
                _ => {
                    return Err(io::Error::other(format!(
                        "SI operation {operation} rejected: {}",
                        reply.result
                    )));
                }
            }
        }
    }
}
#[derive(Clone)]
struct Binding {
    peer: PeerIdentity,
    epoch: u64,
    /// Monotonic SI-side link ID for this daemon epoch (never poisoned by high
    /// synthetic recovery generations when RFCOMM reconnects with low IDs).
    link: u32,
    /// Caller-side generation (RFCOMM or synthetic) for stop/identity validation.
    caller_link: u32,
    session: u32,
    device: u32,
    child: u32,
    draining: bool,
    /// True after SI watchdog/auto-reconnect replaced `child` with a fresh
    /// unstarted `dio_manager` that has not yet received `OP_START`.
    awaiting_restart_start: bool,
    ready_at: Instant,
}
const RESTART_IDLE_WAIT: Duration = Duration::from_secs(12);
fn startup_wait(value:Option<&str>)->io::Result<Duration> {
    let milliseconds=match value {
        None=>12_000,
        Some(v) if !v.is_empty()&&v.bytes().all(|b|b.is_ascii_digit())=>
            v.parse::<u64>().map_err(|_|invalid("invalid SI startup wait"))?,
        _=>return Err(invalid("invalid SI startup wait")),
    };
    if !(1000..=60_000).contains(&milliseconds){return Err(invalid("SI startup wait outside 1000..60000 ms"));}
    Ok(Duration::from_millis(milliseconds))
}
#[derive(Clone)]
pub struct SiReceiverControl {
    client: Client,
    receiver: LoopbackReceiverControl,
    peer: Option<PeerIdentity>,
    binding: Option<Binding>,
    feature_link: Option<u32>,
    next_si_link: u32,
    startup_wait: Duration,
    restart_idle_wait: Duration,
    /// SI epoch the unbound wired-release watch last greeted.
    watch_epoch: Option<u64>,
    watch_failed: bool,
    /// Last policy flags pushed from Java (:19811); re-sent automatically after SI restart.
    last_policy: Option<u8>,
    /// Deferred FORGET_PEER for the current binding `(epoch, device, session)` while
    /// its old DIO child is still draining; once SI zeroes the slot, SNAPSHOT returns
    /// device=0/session=0 in the same epoch and lifecycle poll/stop treat it as ended.
    forgotten_binding: Option<(u64, u32, u32)>,
}
impl SiReceiverControl {
    pub fn new(path: impl AsRef<Path>, airplay_port: u32) -> io::Result<Self> {
        Ok(Self {
            client: Client::new(path.as_ref().into())?,
            receiver: LoopbackReceiverControl::new(airplay_port)?,
            peer: None,
            binding: None,
            feature_link: None,
            next_si_link: 0,
            startup_wait: startup_wait(std::env::var("CP_SI_STARTUP_WAIT_MS").ok().as_deref())?,
            restart_idle_wait: RESTART_IDLE_WAIT,
            watch_epoch: None,
            watch_failed: false,
            last_policy: None,
            forgotten_binding: None,
        })
    }
    /// With no wireless admission nothing else talks to SI, so a wired-only
    /// session would end unseen. Read SI's snapshot for a key that names no
    /// phone; every accepted reply feeds the release counter. Failures are
    /// expected while SI is down and are logged once per outage.
    fn watch_unbound(&mut self) {
        let peer = watch_identity();
        let result = (|| -> io::Result<()> {
            let epoch = match self.watch_epoch {
                Some(epoch) => epoch,
                None => {
                    let hello = self
                        .client
                        .call_within(HELLO, 0, 1, 0, &peer, WATCH_DEADLINE)?;
                    self.watch_epoch = Some(hello.epoch);
                    if let Some(flags) = self.last_policy {
                        let _ = self.client.call_within_flags(
                            SET_POLICY,
                            flags,
                            hello.epoch,
                            0,
                            0,
                            &peer,
                            WATCH_DEADLINE,
                        );
                    }
                    hello.epoch
                }
            };
            self.client
                .call_within(SNAPSHOT, epoch, 1, 0, &peer, WATCH_DEADLINE)
                .map(|_| ())
        })();
        match result {
            Ok(()) => {
                if self.watch_failed {
                    crate::wlog!("[si-control] wired-release watch restored");
                }
                self.watch_failed = false;
            }
            Err(error) => {
                // A restarted SI has a new epoch and a new counter: greet it again.
                self.watch_epoch = None;
                if !self.watch_failed {
                    crate::wlog!("[si-control] wired-release watch unavailable: {error}");
                }
                self.watch_failed = true;
            }
        }
    }
    fn snapshot(&self, b: &Binding) -> io::Result<Reply> {
        let state = self
            .client
            .call(SNAPSHOT, b.epoch, b.link, b.session, &b.peer)?;
        if state.device != b.device || state.session != b.session {
            return Err(invalid("SI receiver session changed"));
        }
        Ok(state)
    }
    fn snapshot_for_lifecycle(&self, b: &Binding) -> io::Result<Option<Reply>> {
        let state = self
            .client
            .call(SNAPSHOT, b.epoch, b.link, b.session, &b.peer)?;
        if self.forgotten_binding == Some((b.epoch, b.device, b.session))
            && state.epoch == b.epoch
            && state.device == 0
            && state.session == 0
            && state.child == 0
        {
            return Ok(None);
        }
        if state.device != b.device || state.session != b.session {
            return Err(invalid("SI receiver session changed"));
        }
        Ok(Some(state))
    }
    fn begin(&mut self, generation: u32, peer: PeerIdentity) -> Result<(), (io::Error, bool)> {
        // If SI respawned an unstarted child for a DIFFERENT peer, immediately
        // cancel that stale binding (without removing from SI's deviceList) so
        // the new peer can be admitted on the next retry instead of hitting
        // SI_BUSY indefinitely.
        if let Some(stale) = self
            .binding
            .as_ref()
            .filter(|b| b.awaiting_restart_start && !b.draining && b.peer.key != peer.key)
            .cloned()
        {
            let cancelled = self
                .client
                .call(
                    CANCEL,
                    stale.epoch,
                    stale.link,
                    stale.session,
                    &stale.peer,
                )
                .is_ok();
            if cancelled {
                if let Some(current) = self.binding.as_mut() {
                    current.awaiting_restart_start = false;
                    current.draining = true;
                }
            }
            return Err((io::Error::new(io::ErrorKind::WouldBlock, "SI busy"), false));
        }
        // Reuse the active SI link whenever re-admitting the SAME peer on a
        // non-draining binding (e.g. after SI watchdog `Restarted` when RFCOMM
        // reconnects with a new generation, or synthetic DNS-SD recovery) so
        // SI UPSERT re-attaches in-place instead of rejecting with SI_BUSY.
        // Allocate a strictly monotonic new SI link for every fresh admission
        // so high synthetic IDs never poison subsequent low RFCOMM IDs.
        let si_link = if let Some(b) = self
            .binding
            .as_ref()
            .filter(|b| b.peer.key == peer.key && !b.draining)
        {
            b.link
        } else {
            let next = self
                .next_si_link
                .checked_add(1)
                .ok_or_else(|| (invalid("SI link sequence exhausted"), false))?;
            self.next_si_link = next;
            next
        };
        let hello = self
            .client
            .call(HELLO, 0, si_link, 0, &peer)
            .map_err(|e| (e, false))?;
        let present = self
            .client
            .call(UPSERT, hello.epoch, si_link, hello.session, &peer)
            .map_err(|e| (e, false))?;
        let existing = if present.app == 0 && present.active_device == present.device {
            present.session
        } else {
            0
        };
        let started = self
            .client
            .call(ACTIVATE, hello.epoch, si_link, existing, &peer)
            .map_err(|e| (e, false))?;
        if started.device == 0 || started.session == 0 {
            return Err((invalid("SI returned an empty admission"), false));
        }
        let prev_binding = self.binding.clone();
        let prev_feature_link = self.feature_link;
        let prev_live_child = prev_binding.as_ref().and_then(|b| {
            if b.peer.key == peer.key
                && !b.draining
                && !b.awaiting_restart_start
                && b.epoch == hello.epoch
                && b.device == started.device
                && b.session == started.session
                && b.child != 0
            {
                Some(b.child)
            } else {
                None
            }
        });
        let mut binding = Binding {
            peer,
            epoch: hello.epoch,
            link: si_link,
            caller_link: generation,
            session: started.session,
            device: started.device,
            child: 0,
            draining: false,
            awaiting_restart_start: true,
            ready_at: Instant::now(),
        };
        self.binding = Some(binding.clone());
        self.forgotten_binding = None;
        self.feature_link=Some(generation);
        self.receiver.bind_si(binding.epoch, binding.session);
        // SI owns its native startup budget (10 s on HU, 30 s in TCG).
        // Do not cancel a valid initializing child at the old 8 s cutoff.
        let deadline = Instant::now() + self.startup_wait;
        let mut last = None;
        while Instant::now() < deadline {
            let state = match self.snapshot(&binding) {
                Ok(state) => state,
                Err(error) => {
                    if binding.child == 0 && prev_live_child.is_some() {
                        // Transient snapshot error before observing the already-live child:
                        // restore the previous live binding so stop() does not see
                        // awaiting_restart_start=true and kill an active streaming session.
                        self.binding = prev_binding;
                        self.feature_link = prev_feature_link;
                        return Err((error, false));
                    }
                    return Err((error, true));
                }
            };
            if state.active_device != binding.device || state.app != 0 {
                return Err((io::Error::other("SI stopped/preempted wireless activation"), true));
            }
            if state.child != 0 {
                if binding.child != 0 && binding.child != state.child {
                    return Err((invalid("SI changed receiver child during admission"), true));
                }
                binding.child = state.child;
                if prev_live_child == Some(state.child) {
                    // Same already-started child survived RFCOMM drop; keep live-media
                    // stop() guard intact if receiver.start() transiently errors.
                    binding.awaiting_restart_start = false;
                }
                self.receiver.bind_child(state.child);
                self.binding = Some(binding.clone());
                match self.receiver.start(si_link) {
                    Ok(()) => {
                        // The phone's pre-media grace starts at receiver
                        // READY, not at SI admission before native startup.
                        let current = self.binding.as_mut().unwrap();
                        current.awaiting_restart_start = false;
                        current.ready_at = Instant::now();
                        return Ok(());
                    },
                    Err(error)
                        if matches!(
                            error.kind(),
                            io::ErrorKind::WouldBlock
                                | io::ErrorKind::TimedOut
                                | io::ErrorKind::ConnectionRefused
                                | io::ErrorKind::ConnectionReset
                                | io::ErrorKind::ConnectionAborted
                                | io::ErrorKind::BrokenPipe
                                | io::ErrorKind::UnexpectedEof
                        ) =>
                    {
                        last = Some(error);
                    }
                    Err(error) => return Err((error, true)),
                }
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        Err((
            last.unwrap_or_else(|| {
                io::Error::new(io::ErrorKind::TimedOut, "SI receiver startup timed out")
            }),
            true,
        ))
    }

    fn control_epoch(&mut self, peer: &PeerIdentity) -> io::Result<u64> {
        if let Some(binding) = &self.binding {
            return Ok(binding.epoch);
        }
        if let Some(epoch) = self.watch_epoch {
            return Ok(epoch);
        }
        let hello = self
            .client
            .call_within(HELLO, 0, 1, 0, peer, WATCH_DEADLINE)?;
        self.watch_epoch = Some(hello.epoch);
        Ok(hello.epoch)
    }
}
impl ReceiverControl for SiReceiverControl {
    fn semantic(&mut self,generation:u32,kind:u8,data:&[u8])->io::Result<()> {
        let b=self.binding.as_ref().ok_or_else(||invalid("semantic input without admission"))?;
        let tunnel = crate::receiver_control::is_tunnel_generation(generation);
        if generation==0||(kind!=0&&self.feature_link.unwrap_or(b.caller_link)!=generation)||
           b.draining||b.awaiting_restart_start||(!tunnel && self.peer.as_ref().is_none_or(|p|p.key!=b.peer.key)){return Err(invalid("stale semantic peer/link"));}
        let s=self.snapshot(b)?;
        if s.app!=0||s.active_device!=b.device||s.child!=b.child{return Err(invalid("semantic child changed"));}
        // A fresh authenticated Identify (or Wi-Fi iAPChannel tunnel after
        // disableBluetooth) may reattach iAP2 to retained IP media. Never
        // rewrite the immutable native child's SI birth link.
        self.receiver.semantic(b.link,kind,data)?;
        if kind==0 {self.feature_link=Some(generation);}
        Ok(())
    }
    fn semantic_outgoing(&mut self,generation:u32)->io::Result<Option<Vec<u8>>> {
        let b=self.binding.as_ref().ok_or_else(||invalid("semantic output without admission"))?;
        let tunnel = crate::receiver_control::is_tunnel_generation(generation);
        if self.feature_link.unwrap_or(b.caller_link)!=generation||b.draining||b.awaiting_restart_start||
           (!tunnel && self.peer.as_ref().is_none_or(|p|p.key!=b.peer.key)){return Err(invalid("stale semantic output"));}
        let s=self.snapshot(b)?;
        if s.app!=0||s.active_device!=b.device||s.child!=b.child{return Err(invalid("semantic output child changed"));}
        self.receiver.semantic_outgoing(b.link)
    }
    fn now_playing(&mut self, generation: u32, frame: &[u8]) -> io::Result<()> {
        let binding = self
            .binding
            .as_ref()
            .ok_or_else(|| invalid("metadata without admission"))?;
        let tunnel = crate::receiver_control::is_tunnel_generation(generation);
        if self.feature_link.unwrap_or(binding.caller_link) != generation
            || binding.draining
            || binding.awaiting_restart_start
            || (!tunnel && self.peer.as_ref().is_none_or(|p| p.key != binding.peer.key))
        {
            return Err(invalid("metadata from stale peer/generation"));
        }
        let state = self.snapshot(binding)?;
        if state.app != 0 || state.active_device != binding.device || state.child != binding.child {
            return Err(invalid("metadata native receiver changed"));
        }
        self.receiver.now_playing(binding.link, frame)
    }
    fn set_policy(&mut self, flags: u8) -> io::Result<()> {
        self.last_policy = Some(flags);
        let peer = watch_identity();
        let epoch = self.control_epoch(&peer)?;
        let res = self.client.call_within_flags(
            SET_POLICY,
            flags,
            epoch,
            0,
            0,
            &peer,
            WATCH_DEADLINE,
        );
        if res.is_err() {
            self.watch_epoch = None;
        }
        res.map(|_| ())
    }

    fn forget_peer(&mut self, key: &str) -> io::Result<()> {
        let peer = PeerIdentity {
            key: key.to_string(),
            name: "iPhone".into(),
        };
        let epoch = self.control_epoch(&watch_identity())?;
        let res = self
            .client
            .call_within(FORGET_PEER, epoch, 0, 0, &peer, WATCH_DEADLINE);
        match res {
            Ok(reply) => {
                if let Some(binding) = self
                    .binding
                    .as_ref()
                    .filter(|b| b.peer.key.eq_ignore_ascii_case(key))
                {
                    if reply.device == 0 {
                        self.binding = None;
                        self.forgotten_binding = None;
                    } else {
                        self.forgotten_binding =
                            Some((binding.epoch, binding.device, binding.session));
                    }
                }
                Ok(())
            }
            Err(error) => {
                self.watch_epoch = None;
                Err(error)
            }
        }
    }
    fn set_peer(&mut self, peer: Option<PeerIdentity>) -> io::Result<()> {
        self.peer = peer.clone();
        if let (Some(identity), Some(binding)) = (&peer, &self.binding) {
            if !binding.draining
                && self.forgotten_binding.is_none()
                && identity.key == binding.peer.key
                && identity.name != binding.peer.name
            {
                let reply = self.client.call(
                    UPSERT,
                    binding.epoch,
                    binding.link,
                    binding.session,
                    identity,
                )?;
                if reply.device != binding.device || reply.session != binding.session {
                    return Err(invalid("SI changed identity during phone rename"));
                }
                self.binding.as_mut().unwrap().peer = identity.clone();
            }
        }
        Ok(())
    }
    fn update_peer_name(&mut self, name: &str) -> io::Result<Option<String>> {
        if let Some(binding) = &self.binding {
            if !binding.draining && self.forgotten_binding.is_none() {
                let mut updated = binding.peer.clone();
                if updated.name != name {
                    updated.name = name.to_string();
                    let reply = self.client.call(
                        UPSERT,
                        binding.epoch,
                        binding.link,
                        binding.session,
                        &updated,
                    )?;
                    if reply.device != binding.device || reply.session != binding.session {
                        return Err(invalid("SI changed identity during phone rename"));
                    }
                    self.binding.as_mut().unwrap().peer = updated.clone();
                }
                if let Some(peer) = self.peer.as_mut() {
                    if peer.key == updated.key {
                        peer.name = updated.name.clone();
                    }
                }
                return Ok(Some(updated.key));
            }
        }
        Ok(None)
    }
    fn start(&mut self, generation: u32) -> io::Result<()> {
        if generation == 0 {
            return Err(invalid("zero RFCOMM generation"));
        }
        let peer = self
            .peer
            .clone()
            .ok_or_else(|| invalid("SI mode requires RFCOMM peer identity"))?;
        if peer.key == "bt:00:00:00:00:00:00" || peer.key == "bt:FF:FF:FF:FF:FF:FF" {
            return Err(invalid("invalid RFCOMM peer identity"));
        }
        match self.begin(generation, peer) {
            Ok(()) => Ok(()),
            Err((error, should_stop)) => {
                if should_stop {
                    let _ = self.stop(generation);
                }
                Err(error)
            }
        }
    }
    fn stop(&mut self, generation: u32) -> io::Result<()> {
        let Some(binding) = self.binding.clone() else {
            return Ok(());
        };
        if generation != binding.caller_link {
            return Err(invalid("wrong SI receiver generation"));
        }
        let Some(state) = self.snapshot_for_lifecycle(&binding)? else {
            self.binding = None;
            self.forgotten_binding = None;
            return Ok(());
        };
        if state.app == -1 && state.child == 0 {
            self.binding = None;
            self.forgotten_binding = None;
            return Ok(());
        }
        if state.app != -1 && (state.app != 0 || state.active_device != binding.device) {
            // Another owner (e.g., wired CarPlay) already preempted SI; do not
            // cancel its context or retain a stale binding for our peer.
            self.binding = None;
            self.forgotten_binding = None;
            return Ok(());
        }
        if binding.draining {
            if state.app == 0
                && state.active_device == binding.device
                && state.child != 0
                && state.child != binding.child
            {
                // SI watchdog raced to respawn a child before SI_CANCEL took
                // effect; re-issue CANCEL (SI marks cancelling=1 so prepare()
                // rejects further respawns without removing the phone from SI's
                // deviceList, which would poison HMI TMDeviceControl Connecting).
                let cancelled = self
                    .client
                    .call(
                        CANCEL,
                        binding.epoch,
                        binding.link,
                        binding.session,
                        &binding.peer,
                    )
                    .is_ok();
                if cancelled {
                    self.binding.as_mut().unwrap().child = state.child;
                }
            }
            return Err(io::Error::new(
                io::ErrorKind::WouldBlock,
                "SI native cleanup pending",
            ));
        }
        // A lost bootstrap link does not terminate established native IP media.
        // SI/DIO retain ownership; 3 is SERVICE_STARTED, 5 is INITIALIZED
        // while its native media notification may still be queued.
        // An unstarted watchdog replacement child has no live media to preserve.
        if !binding.awaiting_restart_start && matches!(state.state, 3 | 5) {
            match self.receiver.stop(binding.link) {
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                    // The receiver, rather than SI INITIALIZED alone, confirms
                    // an active native media session that must survive BT loss.
                    // Keep the correlated binding in the daemon-lifetime
                    // worker. Bootstrap ownership ends, while HEALTH/native
                    // cleanup continue even before RFCOMM comes back.
                    // A new link cannot replace this native admission until
                    // SI has reaped it; UPSERT keeps that gate authoritative.
                    return Ok(());
                }
                // Any non-BUSY error (e.g., BAD_REQUEST when START never became
                // active, or ConnectionRefused if DIO is down) means there is no
                // live media session to preserve; proceed to CANCEL (without
                // REMOVE so the phone stays in SI's deviceList across reconnect).
                Err(_) | Ok(()) => (),
            }
        }
        self.client.call(
            CANCEL,
            binding.epoch,
            binding.link,
            binding.session,
            &binding.peer,
        )?;
        let current = self.binding.as_mut().unwrap();
        current.awaiting_restart_start = false;
        current.draining = true;
        Err(io::Error::new(
            io::ErrorKind::WouldBlock,
            "SI native cleanup pending",
        ))
    }
    fn pairing_identity(&mut self, generation: u32) -> io::Result<String> {
        let binding = self
            .binding
            .as_ref()
            .ok_or_else(|| invalid("SI receiver is not admitted"))?;
        if binding.caller_link != generation || binding.draining || binding.awaiting_restart_start {
            return Err(invalid("wrong or unready receiver generation"));
        }
        let identity = self.receiver.pairing_identity(binding.link)?;
        let state = self.snapshot(binding)?;
        if state.app != 0 || state.active_device != binding.device || state.child != binding.child {
            return Err(invalid("SI receiver changed before StartSession"));
        }
        Ok(identity)
    }
    fn take_wired_release(&mut self) -> Option<u32> {
        let mut wired = self.client.wired.lock().ok()?;
        let release = wired.pending.take()?;
        crate::wlog!(
            "[si-control] wired CarPlay released (SI release #{release}, epoch {:x})",
            wired.epoch
        );
        Some(release)
    }
    fn take_manual_connect(&mut self) -> Option<u32> {
        let mut wired = self.client.wired.lock().ok()?;
        let seq = wired.manual_pending.take()?;
        crate::wlog!(
            "[si-control] manual HMI connect requested (SI seq #{seq}, epoch {:x})",
            wired.epoch
        );
        Some(seq)
    }
    fn wired_active(&self) -> bool {
        self.client
            .wired
            .lock()
            .ok()
            .is_some_and(|w| w.wired_active)
    }
    fn poll(&mut self) -> io::Result<ReceiverPhase> {
        let Some(binding) = self.binding.clone() else {
            self.watch_unbound();
            return Ok(ReceiverPhase::Unknown);
        };
        let Some(state) = (match self.snapshot_for_lifecycle(&binding) {
            Ok(state) => state,
            Err(error) if error.kind() == io::ErrorKind::ConnectionAborted => {
                let fresh = self.client.call(HELLO, 0, binding.link, 0, &binding.peer)?;
                if fresh.epoch == binding.epoch {
                    return Err(invalid("SI restart epoch did not change"));
                }
                if fresh.app == -1 && fresh.child == 0 {
                    self.binding = None;
                    self.forgotten_binding = None;
                    return Ok(ReceiverPhase::Ended);
                }
                // Fresh SI may already own wired media. Never cancel it with
                // an old process's context, or infer readiness from RPC loss.
                return Ok(ReceiverPhase::Blocked);
            }
            Err(error) => return Err(error),
        }) else {
            self.binding = None;
            self.forgotten_binding = None;
            return Ok(ReceiverPhase::Ended);
        };
        // SI clears its retained child only after kill(pid,0) confirms exit.
        // A socket error alone never authorizes a second receiver generation.
        if state.app == -1 && state.child == 0 {
            self.binding = None;
            self.forgotten_binding = None;
            return Ok(ReceiverPhase::Ended);
        }
        if state.app == -1 {
            return Ok(ReceiverPhase::Draining);
        } // Old child still alive.
        if state.app != 0 || state.active_device != binding.device {
            return Ok(ReceiverPhase::Blocked);
        }
        if binding.draining {
            if state.app == 0
                && state.active_device == binding.device
                && state.child != 0
                && state.child != binding.child
            {
                let cancelled = self
                    .client
                    .call(
                        CANCEL,
                        binding.epoch,
                        binding.link,
                        binding.session,
                        &binding.peer,
                    )
                    .is_ok();
                if cancelled {
                    self.binding.as_mut().unwrap().child = state.child;
                }
            }
            return Ok(ReceiverPhase::Draining);
        }
        if binding.awaiting_restart_start && binding.ready_at.elapsed() >= self.restart_idle_wait {
            // Check expiry BEFORE `state.child != binding.child` so a child
            // crash-looping faster than the 2s heartbeat (or transiently at
            // child == 0 mid-respawn) cannot shadow the 12s CANCEL failsafe.
            self.client.call(
                CANCEL,
                binding.epoch,
                binding.link,
                binding.session,
                &binding.peer,
            )?;
            let current = self.binding.as_mut().unwrap();
            if state.child != 0 {
                current.child = state.child;
            }
            current.awaiting_restart_start = false;
            current.draining = true;
            return Ok(ReceiverPhase::Draining);
        }
        if state.child != binding.child {
            if state.child == 0 {
                return Ok(ReceiverPhase::Draining);
            }
            // Native SI watchdog may replace a crashed DIO while retaining
            // the same device/session/link. Its snapshot is authoritative;
            // a new Start/identity check must still validate the new CPRX
            // endpoint before the phone receives another 4301.
            let current = self.binding.as_mut().unwrap();
            current.child = state.child;
            if !current.awaiting_restart_start {
                current.awaiting_restart_start = true;
                current.ready_at = Instant::now();
            }
            return Ok(ReceiverPhase::Restarted);
        }
        if binding.awaiting_restart_start {
            // The replacement DIO has not received OP_START yet, so OP_HEALTH
            // would reject with status 2 (NotStarted) and wedge poll() forever.
            return Ok(ReceiverPhase::Unknown);
        }
        let is_bad_request = |error: &io::Error| {
            error.kind() == io::ErrorKind::Other && error.to_string().ends_with(": 2")
        };
        let already_stopped = match self.receiver.check_health(binding.link) {
            Ok(()) => false,
            Err(error) if is_bad_request(&error) => true,
            Err(error) => return Err(error),
        };
        let phase = if already_stopped {
            ReceiverPhase::Ended
        } else {
            match self.receiver.observe(binding.link) {
                Ok(phase) => phase,
                Err(error) if is_bad_request(&error) => ReceiverPhase::Ended,
                Err(error) => return Err(error),
            }
        };
        /* Must exceed the daemon's 2x25s AwaitingMedia retry + bounce schedule (50s) so
         * Retry #2 gets its full 25s window and Attempt #3 can cleanly bounce the receiver.
         * Only triggers on truly idle Waiting (0), never during active AirPlay SETUP (5). */
        let startup_idle =
            phase == ReceiverPhase::Waiting && binding.ready_at.elapsed() > Duration::from_secs(55);
        if phase == ReceiverPhase::Ended || startup_idle {
            // Serialized idle-stop checks the context again; a newly arriving
            // media SETUP wins over the startup timeout, never forcibly drains.
            if !already_stopped {
                match self.receiver.stop(binding.link) {
                    Ok(()) => (),
                    // SETUP won the idle-stop race. The hook's authenticated
                    // pre-RECORD deadline remains authoritative; do not emit
                    // an error or cancel a context merely for existing.
                    Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                        return Ok(ReceiverPhase::Waiting);
                    }
                    Err(error) if is_bad_request(&error) => (),
                    Err(error) => return Err(error),
                }
            }
            self.client.call(
                CANCEL,
                binding.epoch,
                binding.link,
                binding.session,
                &binding.peer,
            )?;
            self.binding.as_mut().unwrap().draining = true;
            return Ok(ReceiverPhase::Draining);
        }
        Ok(phase)
    }
}

#[derive(Clone)]
pub enum ConfiguredReceiverControl {
    Standalone(LoopbackReceiverControl),
    Si(SiReceiverControl),
}
impl ConfiguredReceiverControl {
    pub fn from_env(airplay_port: u32) -> io::Result<Self> {
        match std::env::var("CP_SI_CONTROL") {
            Ok(path) if !path.is_empty() => {
                Ok(Self::Si(SiReceiverControl::new(path, airplay_port)?))
            }
            Ok(_) => Err(invalid("empty CP_SI_CONTROL")),
            Err(std::env::VarError::NotPresent) => Ok(Self::Standalone(
                LoopbackReceiverControl::new(airplay_port)?,
            )),
            Err(_) => Err(invalid("invalid CP_SI_CONTROL")),
        }
    }
}
impl ReceiverControl for ConfiguredReceiverControl {
    fn semantic(&mut self,g:u32,k:u8,d:&[u8])->io::Result<()> {
        match self {Self::Si(c)=>c.semantic(g,k,d),Self::Standalone(c)=>c.semantic(g,k,d)}
    }
    fn semantic_outgoing(&mut self,g:u32)->io::Result<Option<Vec<u8>>> {
        match self {Self::Si(c)=>c.semantic_outgoing(g),Self::Standalone(c)=>c.semantic_outgoing(g)}
    }
    fn now_playing(&mut self, generation: u32, frame: &[u8]) -> io::Result<()> {
        match self {
            Self::Si(control) => control.now_playing(generation, frame),
            Self::Standalone(control) => control.now_playing(generation, frame),
        }
    }
    fn set_policy(&mut self, flags: u8) -> io::Result<()> {
        match self {
            Self::Standalone(c) => c.set_policy(flags),
            Self::Si(c) => c.set_policy(flags),
        }
    }
    fn forget_peer(&mut self, key: &str) -> io::Result<()> {
        match self {
            Self::Standalone(_) => Ok(()),
            Self::Si(c) => c.forget_peer(key),
        }
    }
    fn set_peer(&mut self, p: Option<PeerIdentity>) -> io::Result<()> {
        match self {
            Self::Standalone(c) => c.set_peer(p),
            Self::Si(c) => c.set_peer(p),
        }
    }
    fn update_peer_name(&mut self, name: &str) -> io::Result<Option<String>> {
        match self {
            Self::Standalone(c) => c.update_peer_name(name),
            Self::Si(c) => c.update_peer_name(name),
        }
    }
    fn start(&mut self, g: u32) -> io::Result<()> {
        match self {
            Self::Standalone(c) => c.start(g),
            Self::Si(c) => c.start(g),
        }
    }
    fn stop(&mut self, g: u32) -> io::Result<()> {
        match self {
            Self::Standalone(c) => c.stop(g),
            Self::Si(c) => c.stop(g),
        }
    }
    fn pairing_identity(&mut self, g: u32) -> io::Result<String> {
        match self {
            Self::Standalone(c) => c.pairing_identity(g),
            Self::Si(c) => c.pairing_identity(g),
        }
    }
    fn poll(&mut self) -> io::Result<ReceiverPhase> {
        match self {
            Self::Standalone(c) => c.poll(),
            Self::Si(c) => c.poll(),
        }
    }
    fn take_wired_release(&mut self) -> Option<u32> {
        match self {
            Self::Standalone(c) => c.take_wired_release(),
            Self::Si(c) => c.take_wired_release(),
        }
    }
    fn take_manual_connect(&mut self) -> Option<u32> {
        match self {
            Self::Standalone(c) => c.take_manual_connect(),
            Self::Si(c) => c.take_manual_connect(),
        }
    }
    fn wired_active(&self) -> bool {
        match self {
            Self::Standalone(c) => c.wired_active(),
            Self::Si(c) => c.wired_active(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn premedia_grace_begins_after_receiver_ready_ack() {
        use std::net::{SocketAddr,TcpListener};use std::os::unix::net::UnixListener;
        let path=std::env::temp_dir().join(format!("si-ready-clock-{}.sock",std::process::id()));
        let _=std::fs::remove_file(&path);let unix=UnixListener::bind(&path).unwrap();
        let tcp=TcpListener::bind("127.0.0.1:0").unwrap();let SocketAddr::V4(address)=tcp.local_addr().unwrap()else{unreachable!()};
        let si=std::thread::spawn(move|| {
            for op in [HELLO,UPSERT,ACTIVATE,SNAPSHOT] {
                let (mut stream,_)=unix.accept().unwrap();let mut request=[0;SIZE];stream.read_exact(&mut request).unwrap();assert_eq!(request[5],op);
                let mut reply=[0;SIZE];reply[..4].copy_from_slice(b"SIR2");reply[4]=2;reply[5]=op;
                put(&mut reply,8,SIZE as u32);put(&mut reply,12,word(&request,12));reply[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o,v) in [(36,101),(40,19),(44,0),(48,5),(52,101),(56,200)]{put(&mut reply,o,v);}
                stream.write_all(&reply).unwrap();
            }
        });
        let media=std::thread::spawn(move|| {
            let (mut stream,_)=tcp.accept().unwrap();let mut request=[0;32];stream.read_exact(&mut request).unwrap();assert_eq!(request[5],1);
            std::thread::sleep(Duration::from_millis(50));let ack=Instant::now();stream.write_all(b"CPRA\x02\0\0\0").unwrap();ack
        });
        let mut c=SiReceiverControl::new(&path,5000).unwrap();c.receiver.test_endpoint(address);
        c.set_peer(Some(PeerIdentity::from_sdk_address([6,5,4,3,2,1]))).unwrap();c.start(8).unwrap();
        assert!(c.binding.as_ref().unwrap().ready_at>=media.join().unwrap());
        si.join().unwrap();std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn startup_wait_is_bounded_and_outlasts_native_si_startup() {
        assert_eq!(startup_wait(None).unwrap(),Duration::from_secs(12));
        assert_eq!(startup_wait(Some("40000")).unwrap(),Duration::from_secs(40));
        for invalid in ["","999","60001","-1000"," 12000","12s","18446744073709551616"] {
            assert!(startup_wait(Some(invalid)).is_err(),"{invalid}");
        }
    }
    #[test]
    fn authenticated_reattach_keeps_native_birth_link_and_rejects_old_feature_link() {
        use std::net::{SocketAddr,TcpListener};use std::os::unix::net::UnixListener;
        let path=std::env::temp_dir().join(format!("si-feature-reattach-{}.sock",std::process::id()));
        let _=std::fs::remove_file(&path);let unix=UnixListener::bind(&path).unwrap();
        let tcp=TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address)=tcp.local_addr().unwrap()else{unreachable!()};
        let si=std::thread::spawn(move|| {
            for _ in 0..4 {
                let (mut stream,_)=unix.accept().unwrap();let mut request=[0;SIZE];stream.read_exact(&mut request).unwrap();
                assert_eq!(request[5],SNAPSHOT);assert_eq!(word(&request,28),8);
                let mut reply=[0;SIZE];reply[..6].copy_from_slice(b"SIR2\x02\x02");
                put(&mut reply,8,SIZE as u32);put(&mut reply,12,word(&request,12));reply[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o,v) in [(36,101),(40,19),(44,0),(48,3),(52,101),(56,200)] {put(&mut reply,o,v);}
                stream.write_all(&reply).unwrap();
            }
        });
        let media=std::thread::spawn(move|| {
            for operation in [9u8,9,10,8] {
                let (mut stream,_)=tcp.accept().unwrap();let mut head=[0;32];stream.read_exact(&mut head).unwrap();
                assert_eq!(head[5],operation);assert_eq!(&head[8..12],&8u32.to_le_bytes());
                if operation==10 {let mut ack=[0;4];stream.read_exact(&mut ack).unwrap();assert_eq!(ack,[0;4]);}
                else {let mut size=[0;2];stream.read_exact(&mut size).unwrap();let mut data=vec![0;u16::from_le_bytes(size)as usize];stream.read_exact(&mut data).unwrap();}
                stream.write_all(b"CPRA\x02\0\0\0").unwrap();
                if operation==10 {stream.write_all(b"\x01\0\0\0\x06\0@@\0\x06\x52\0").unwrap();}
            }
        });
        let peer=PeerIdentity::from_sdk_address([6,5,4,3,2,1]);let mut c=SiReceiverControl::new(&path,5000).unwrap();
        c.receiver.test_endpoint(address);c.receiver.bind_si(42,19);c.peer=Some(peer.clone());
        c.binding=Some(Binding{peer,epoch:42,link:8,caller_link:8,session:19,device:101,child:200,draining:false,awaiting_restart_start:false,ready_at:Instant::now()});
        assert!(c.semantic(9,1,b"@@\0\x06\x52\x01").is_err());
        c.semantic(9,0,b"@@\0\x06\x1d\x01").unwrap();
        c.semantic(9,1,b"@@\0\x06\x52\x01").unwrap();
        assert!(c.semantic_outgoing(9).unwrap().is_some());c.now_playing(9,b"@@\0\x06\x50\x01").unwrap();
        assert!(c.semantic(8,1,b"@@\0\x06\x52\x01").is_err());
        assert!(c.now_playing(8,b"@@\0\x06\x50\x01").is_err());
        c.peer=Some(PeerIdentity::from_sdk_address([1,2,3,4,5,6]));assert!(c.semantic(10,0,b"Identify").is_err());
        assert_eq!(c.binding.as_ref().unwrap().link,8);
        si.join().unwrap();media.join().unwrap();std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn native_end_does_not_rearm_until_si_idle_and_old_child_exited() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-media-end-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            // Active; context disappeared; cancel accepted; idle with live old
            // child; only then idle with the retained child cleared by SI.
            for (operation, app, child) in [
                (SNAPSHOT, 0, 200),
                (SNAPSHOT, 0, 200),
                (CANCEL, 0, 200),
                (SNAPSHOT, -1, 200),
                (SNAPSHOT, -1, 0),
            ] {
                let (mut stream, _) = unix.accept().unwrap();
                stream
                    .set_read_timeout(Some(Duration::from_secs(2)))
                    .unwrap();
                let mut request = [0; SIZE];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(request[5], operation);
                assert_eq!(word(&request, 160), 19);
                let mut response = [0; SIZE];
                response[..4].copy_from_slice(b"SIR2");
                response[4] = 2;
                response[5] = operation;
                put(&mut response, 8, 192);
                put(&mut response, 12, word(&request, 12));
                response[16..24].copy_from_slice(&42u64.to_le_bytes());
                put(&mut response, 36, 101);
                put(&mut response, 40, 19);
                put(&mut response, 44, app as u32);
                put(&mut response, 48, 5);
                put(&mut response, 52, if app == 0 { 101 } else { 0 });
                put(&mut response, 56, child);
                stream.write_all(&response).unwrap();
            }
        });
        let media = std::thread::spawn(move || {
            for (operation, state) in [(7, 7), (6, 7), (7, 4), (6, 4), (2, 0)] {
                let (mut stream, _) = tcp.accept().unwrap();
                stream
                    .set_read_timeout(Some(Duration::from_secs(2)))
                    .unwrap();
                let mut request = [0; 32];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(&request[..5], b"CPRX\x03");
                assert_eq!(request[5], operation);
                assert_eq!(word(&request, 8), 8);
                assert_eq!(word(&request, 24), 19);
                stream.write_all(b"CPRA\x02\0\0\0").unwrap();
                stream.write_all(&[state, 0, 0, 0]).unwrap();
            }
        });
        let peer = PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.receiver.bind_si(42, 19);
        c.binding = Some(Binding {
            peer,
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Streaming);
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Draining);
        assert!(c.binding.is_some());
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Draining);
        assert!(c.binding.is_some());
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Ended);
        assert!(c.binding.is_none());
        si.join().unwrap();
        media.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn si_restart_waits_for_fresh_idle_without_cancelling_wired_context() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-fresh-epoch-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let listener = UnixListener::bind(&path).unwrap();
        let server = std::thread::spawn(move || {
            for (operation, app, active) in [
                (SNAPSHOT, 0, 1),
                (HELLO, 0, 1),
                (SNAPSHOT, -1, 0),
                (HELLO, -1, 0),
            ] {
                let (mut stream, _) = listener.accept().unwrap();
                stream
                    .set_read_timeout(Some(Duration::from_secs(2)))
                    .unwrap();
                let mut request = [0; SIZE];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(request[5], operation);
                let mut response = [0; SIZE];
                response[..4].copy_from_slice(b"SIR2");
                response[4] = 2;
                response[5] = operation;
                put(&mut response, 8, SIZE as u32);
                put(&mut response, 12, word(&request, 12));
                response[16..24].copy_from_slice(&99u64.to_le_bytes());
                put(&mut response, 44, app as u32);
                put(&mut response, 52, active);
                stream.write_all(&response).unwrap();
            }
        });
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.binding = Some(Binding {
            peer: PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]),
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Blocked);
        assert!(c.binding.is_some());
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Ended);
        assert!(c.binding.is_none());
        server.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn rfcomm_reset_retains_active_binding_and_health_without_detach() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path =
            std::env::temp_dir().join(format!("si-detached-health-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            for _ in 0..2 {
                let (mut stream, _) = unix.accept().unwrap();
                stream
                    .set_read_timeout(Some(Duration::from_secs(2)))
                    .unwrap();
                let mut request = [0; SIZE];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(request[5], SNAPSHOT); // No DETACH/CANCEL on lost bootstrap.
                let mut response = [0; SIZE];
                response[..4].copy_from_slice(b"SIR2");
                response[4] = 2;
                response[5] = SNAPSHOT;
                put(&mut response, 8, SIZE as u32);
                put(&mut response, 12, word(&request, 12));
                response[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (offset, value) in [(36, 101), (40, 19), (44, 0), (48, 5), (52, 101), (56, 200)]
                {
                    put(&mut response, offset, value);
                }
                stream.write_all(&response).unwrap();
            }
        });
        let media = std::thread::spawn(move || {
            for (operation, busy) in [(2, true), (7, false), (6, false)] {
                let (mut stream, _) = tcp.accept().unwrap();
                stream
                    .set_read_timeout(Some(Duration::from_secs(2)))
                    .unwrap();
                let mut request = [0; 32];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(request[5], operation);
                stream
                    .write_all(if busy {
                        b"CPRA\x02\x03\0\0"
                    } else {
                        b"CPRA\x02\0\0\0"
                    })
                    .unwrap();
                if !busy {
                    stream.write_all(&[7, 0, 0, 0]).unwrap();
                }
            }
        });
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.receiver.bind_si(42, 19);
        c.binding = Some(Binding {
            peer: PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]),
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        c.stop(8).unwrap();
        assert!(c.binding.is_some());
        c.set_peer(None).unwrap();
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Streaming);
        assert_eq!(c.binding.as_ref().unwrap().session, 19);
        si.join().unwrap();
        media.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn live_phone_rename_only_upserts_the_same_transport_and_session() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-rename-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let listener = UnixListener::bind(&path).unwrap();
        let mut control = SiReceiverControl::new(&path, 5000).unwrap();
        let mut peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        control.peer = Some(peer.clone());
        control.binding = Some(Binding {
            peer: peer.clone(),
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream
                .set_read_timeout(Some(Duration::from_secs(2)))
                .unwrap();
            let mut request = [0; SIZE];
            stream.read_exact(&mut request).unwrap();
            assert_eq!(request[5], UPSERT);
            assert_eq!(&request[32..53], b"bt:01:02:03:04:05:06\0");
            assert_eq!(&request[64..78], b"Actual iPhone\0");
            assert_eq!(word(&request, 28), 8);
            assert_eq!(word(&request, 160), 19);
            let mut response = [0; SIZE];
            response[..4].copy_from_slice(b"SIR2");
            response[4] = 2;
            response[5] = UPSERT;
            put(&mut response, 8, 192);
            put(&mut response, 12, word(&request, 12));
            response[16..24].copy_from_slice(&42u64.to_le_bytes());
            put(&mut response, 36, 101);
            put(&mut response, 40, 19);
            stream.write_all(&response).unwrap();
            listener.set_nonblocking(true).unwrap();
            listener
        });
        peer.name = "Actual iPhone".into();
        control.set_peer(Some(peer.clone())).unwrap();
        let listener = server.join().unwrap();
        assert_eq!(control.binding.as_ref().unwrap().peer.name, peer.name);
        assert_eq!(control.binding.as_ref().unwrap().child, 200);
        control.set_peer(Some(peer)).unwrap(); // Duplicate name does not republish.
        control
            .set_peer(Some(PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1])))
            .unwrap();
        assert_eq!(control.binding.as_ref().unwrap().device, 101);
        assert_eq!(
            listener.accept().unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
        std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn wire_matches_c_layout_and_rejects_wrong_envelopes() {
        let p = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        let f = encode(UPSERT, 0, 9, 0x1122334455667788, 7, 3, 0, &p).unwrap();
        assert_eq!(&f[16..24], &0x1122334455667788u64.to_le_bytes());
        assert_eq!(&f[32..53], b"bt:01:02:03:04:05:06\0");
        let mut r = [0; SIZE];
        r[..4].copy_from_slice(b"SIR2");
        r[4] = 2;
        r[5] = UPSERT;
        put(&mut r, 8, 192);
        put(&mut r, 12, 9);
        put(&mut r, 36, 100);
        assert_eq!(decode(&r, UPSERT, 9).unwrap().device, 100);
        r[190] = 1;
        assert!(decode(&r, UPSERT, 9).is_err());
        r[190] = 0;
        assert!(decode(&r, ACTIVATE, 9).is_err());
    }
    #[test]
    fn unbound_watch_reports_each_wired_release_once_and_rebaselines_per_si_epoch() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-wired-watch-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let listener = UnixListener::bind(&path).unwrap();
        // (operation, reply epoch, result, word 60)
        let script: Vec<(u8, u64, u32, u32)> = vec![
            (HELLO, 42, 0, 3 << 8),           // Daemon start: baseline, no event.
            (SNAPSHOT, 42, 0, 3 << 8),
            (SNAPSHOT, 42, 0, (3 << 8) | 2),  // Wired became active.
            (SNAPSHOT, 42, 0, 4 << 8),        // Released.
            (SNAPSHOT, 42, 0, 4 << 8),
            (SNAPSHOT, 42, 0, 5 << 8),        // Second unplug: a new event.
            (SNAPSHOT, 99, 2, 0),             // SI restarted: stale epoch.
            (HELLO, 99, 0, 0),                // New baseline, counter restarted.
            (SNAPSHOT, 99, 0, 0),
            (SNAPSHOT, 99, 0, 1 << 8),
        ];
        let served = script.clone();
        let server = std::thread::spawn(move || {
            for (operation, epoch, result, flags) in served {
                let (mut stream, _) = listener.accept().unwrap();
                let mut request = [0; SIZE];
                stream.read_exact(&mut request).unwrap();
                assert_eq!(request[5], operation);
                assert_eq!(&request[32..52], b"wired-release-watch\0");
                assert_eq!(word(&request, 28), 1);
                let mut reply = [0; SIZE];
                reply[..4].copy_from_slice(b"SIR2");
                reply[4] = 2;
                reply[5] = operation;
                put(&mut reply, 8, SIZE as u32);
                put(&mut reply, 12, word(&request, 12));
                reply[16..24].copy_from_slice(&epoch.to_le_bytes());
                put(&mut reply, 32, result);
                put(&mut reply, 44, u32::MAX);
                put(&mut reply, 60, flags);
                stream.write_all(&reply).unwrap();
            }
        });
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        let poll = |c: &mut SiReceiverControl| {
            assert_eq!(c.poll().unwrap(), ReceiverPhase::Unknown);
            c.take_wired_release()
        };
        assert_eq!(poll(&mut c), None); // HELLO + SNAPSHOT
        assert_eq!(poll(&mut c), None);
        assert!(c.client.wired.lock().unwrap().wired_active);
        assert_eq!(poll(&mut c), Some(4));
        assert!(!c.client.wired.lock().unwrap().wired_active);
        assert_eq!(poll(&mut c), None);
        assert_eq!(poll(&mut c), Some(5));
        assert_eq!(poll(&mut c), None); // Restart detected, watch re-greets next.
        assert!(c.watch_failed && c.watch_epoch.is_none());
        assert_eq!(poll(&mut c), None); // HELLO + SNAPSHOT at the new epoch.
        assert!(!c.watch_failed);
        assert_eq!(poll(&mut c), Some(1));
        server.join().unwrap();
        std::fs::remove_file(&path).unwrap();
        // SI absent: quiet Unknown, never an error for the heartbeat to repeat.
        assert_eq!(poll(&mut c), None);
        assert!(c.watch_failed);
    }
    #[test]
    fn release_counter_shares_the_presence_word_and_old_si_reads_as_zero() {
        let mut r = [0; SIZE];
        r[..4].copy_from_slice(b"SIR2");
        r[4] = 2;
        r[5] = SNAPSHOT;
        put(&mut r, 8, 192);
        put(&mut r, 12, 9);
        r[16..24].copy_from_slice(&7u64.to_le_bytes());
        put(&mut r, 60, 1); // An SI without the counter: presence only.
        let old = decode(&r, SNAPSHOT, 9).unwrap();
        assert_eq!((old.wired_active, old.wired_release), (false, 0));
        put(&mut r, 60, 0x00AB_CD03);
        let new = decode(&r, SNAPSHOT, 9).unwrap();
        assert_eq!((new.wired_active, new.wired_release), (true, 0xABCD));
        let mut watch = WiredWatch::default();
        watch.observe(&old);
        assert_eq!(watch.pending, None);
        watch.observe(&old);
        assert_eq!(watch.pending, None); // A constant zero never fires.
        watch.observe(&new);
        assert_eq!(watch.pending, Some(0xABCD));
    }
    #[test]
    fn missing_peer_never_contacts_or_starts_si() {
        let mut c = SiReceiverControl::new("/tmp/nonexistent-si-test", 5000).unwrap();
        assert_eq!(c.start(1).unwrap_err().kind(), io::ErrorKind::InvalidData);
        assert!(c.binding.is_none());
    }
    #[test]
    fn lost_ack_and_pending_retry_exact_request_then_reject_restart() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-rpc-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let listener = UnixListener::bind(&path).unwrap();
        let client = Client::new(path.clone()).unwrap();
        let server = std::thread::spawn(move || {
            let mut original = None;
            for attempt in 0..4 {
                let (mut stream, _) = listener.accept().unwrap();
                stream
                    .set_read_timeout(Some(Duration::from_secs(2)))
                    .unwrap();
                let mut f = [0; SIZE];
                stream.read_exact(&mut f).unwrap();
                if attempt < 3 {
                    if let Some(old) = original {
                        assert_eq!(f, old);
                    } else {
                        original = Some(f);
                    }
                }
                if attempt == 0 {
                    continue;
                } // mutation may have applied; reply lost
                let mut response = [0; SIZE];
                response[..4].copy_from_slice(b"SIR2");
                response[4] = 2;
                response[5] = f[5];
                put(&mut response, 8, 192);
                put(&mut response, 12, word(&f, 12));
                response[16..24]
                    .copy_from_slice(&(if attempt == 3 { 99u64 } else { 42u64 }).to_le_bytes());
                put(&mut response, 32, if attempt == 1 { 6 } else { 0 });
                stream.write_all(&response).unwrap();
            }
        });
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        assert_eq!(client.call(UPSERT, 42, 3, 0, &peer).unwrap().epoch, 42);
        assert_eq!(
            client.call(SNAPSHOT, 42, 3, 0, &peer).unwrap_err().kind(),
            io::ErrorKind::ConnectionAborted
        );
        server.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }
    #[test]
    fn stop_after_failed_start_cancels_without_removing_when_bridge_not_active() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-stop-inactive-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            for op in [SNAPSHOT, CANCEL] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o, v) in [(36, 101), (40, 19), (44, 0), (48, 5), (52, 101), (56, 200)] {
                    put(&mut rep, o, v);
                }
                stream.write_all(&rep).unwrap();
            }
        });
        let media = std::thread::spawn(move || {
            let (mut stream, _) = tcp.accept().unwrap();
            let mut req = [0; 32];
            stream.read_exact(&mut req).unwrap();
            assert_eq!(req[5], 2);
            // Bridge returns BAD_REQUEST (2) because START never became active.
            stream.write_all(b"CPRA\x02\x02\0\0").unwrap();
        });
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.receiver.bind_si(42, 19);
        c.binding = Some(Binding {
            peer: PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]),
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        assert_eq!(c.stop(8).unwrap_err().kind(), io::ErrorKind::WouldBlock);
        assert!(c.binding.as_ref().unwrap().draining);
        si.join().unwrap();
        media.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn draining_stop_reissues_cancel_without_remove_if_si_respawns_child() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-drain-respawn-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let si = std::thread::spawn(move || {
            for (op, app, child) in [
                (SNAPSHOT, 0i32, 300u32), // SI watchdog respawned child 300 != 200
                (CANCEL, 0, 300),
                (SNAPSHOT, -1, 0),        // Now cleanly drained!
            ] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o, v) in [
                    (36, 101),
                    (40, 19),
                    (44, app as u32),
                    (48, 5),
                    (52, if app == 0 { 101 } else { 0 }),
                    (56, child),
                ] {
                    put(&mut rep, o, v);
                }
                stream.write_all(&rep).unwrap();
            }
        });
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.binding = Some(Binding {
            peer: PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]),
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: true,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        assert_eq!(c.stop(8).unwrap_err().kind(), io::ErrorKind::WouldBlock);
        assert_eq!(c.binding.as_ref().unwrap().child, 300);
        c.stop(8).unwrap();
        assert!(c.binding.is_none());
        si.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn synthetic_high_generation_never_poisons_subsequent_rfcomm_si_link() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-monotonic-link-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            let mut max_seen_link = 0u32;
            let mut seen_links = Vec::new();
            // 1) Synthetic 0x8000_0001: HELLO, UPSERT, ACTIVATE (returns SI_BUSY=3 -> stops)
            // 2) RFCOMM 1: HELLO, UPSERT, ACTIVATE (succeeds), SNAPSHOT (child ready)
            for (op, result, child, session) in [
                (HELLO, 0u32, 0u32, 0u32),
                (UPSERT, 0, 0, 0),
                (ACTIVATE, 3, 0, 0),
                (HELLO, 0, 0, 0),
                (UPSERT, 0, 0, 0),
                (ACTIVATE, 0, 0, 21),
                (SNAPSHOT, 0, 305, 21),
            ] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                let req_link = word(&req, 28);
                if op == UPSERT {
                    // Mimic si_controller.c:351: reject any lower link within same daemon epoch!
                    assert!(
                        req_link >= max_seen_link,
                        "SI_STALE poison: req_link={req_link} < max_seen_link={max_seen_link}"
                    );
                    max_seen_link = req_link;
                    seen_links.push(req_link);
                }
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&77u64.to_le_bytes());
                put(&mut rep, 32, result);
                put(&mut rep, 36, 101);
                put(&mut rep, 40, session);
                put(&mut rep, 44, if session != 0 { 0 } else { u32::MAX });
                put(&mut rep, 48, 5);
                put(&mut rep, 52, if session != 0 { 101 } else { 0 });
                put(&mut rep, 56, child);
                stream.write_all(&rep).unwrap();
            }
            assert_eq!(seen_links, vec![1, 2]);
        });
        let media = std::thread::spawn(move || {
            let (mut stream, _) = tcp.accept().unwrap();
            let mut req = [0; 32];
            stream.read_exact(&mut req).unwrap();
            assert_eq!(req[5], 1);
            assert_eq!(word(&req, 8), 2);
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
        });
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.set_peer(Some(PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]))).unwrap();
        // Synthetic high generation fails ACTIVATE after UPSERT:
        assert!(c.start(0x8000_0001).is_err());
        // Subsequent genuine RFCOMM gen=1 must get strictly higher SI link (2 > 1) and succeed!
        c.start(1).unwrap();
        assert_eq!(c.binding.as_ref().unwrap().link, 2);
        assert_eq!(c.binding.as_ref().unwrap().caller_link, 1);
        si.join().unwrap();
        media.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn same_caller_restarted_reuses_si_link_without_si_busy() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-reuse-link-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            for op in [HELLO, UPSERT, ACTIVATE, SNAPSHOT] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                if matches!(op, UPSERT | ACTIVATE | SNAPSHOT) {
                    // Must reuse existing binding.link=8, never allocate a new link that hits SI_BUSY!
                    assert_eq!(word(&req, 28), 8);
                }
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o, v) in [(36, 101), (40, 19), (44, 0), (48, 5), (52, 101), (56, 201)] {
                    put(&mut rep, o, v);
                }
                stream.write_all(&rep).unwrap();
            }
        });
        let media = std::thread::spawn(move || {
            let (mut stream, _) = tcp.accept().unwrap();
            let mut req = [0; 32];
            stream.read_exact(&mut req).unwrap();
            assert_eq!(req[5], 1);
            assert_eq!(word(&req, 8), 8);
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
        });
        let peer = PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.peer = Some(peer.clone());
        c.next_si_link = 8;
        c.binding = Some(Binding {
            peer,
            epoch: 42,
            link: 8,
            caller_link: 5,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        c.start(5).unwrap();
        assert_eq!(c.binding.as_ref().unwrap().link, 8);
        assert_eq!(c.binding.as_ref().unwrap().caller_link, 5);
        assert_eq!(c.binding.as_ref().unwrap().child, 201);
        si.join().unwrap();
        media.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn update_peer_name_renames_active_binding_in_place_without_rfcomm_peer() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("si-wifi-rename-{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let listener = UnixListener::bind(&path).unwrap();
        let mut control = SiReceiverControl::new(&path, 5000).unwrap();
        let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        // Simulate Wi-Fi iAPChannel after disableBluetooth: RFCOMM peer is None, binding is live!
        control.peer = None;
        control.binding = Some(Binding {
            peer,
            epoch: 42,
            link: 8,
            caller_link: 8,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream
                .set_read_timeout(Some(Duration::from_secs(2)))
                .unwrap();
            let mut request = [0; SIZE];
            stream.read_exact(&mut request).unwrap();
            assert_eq!(request[5], UPSERT);
            assert_eq!(&request[32..53], b"bt:01:02:03:04:05:06\0");
            assert_eq!(&request[64..76], b"Luka iPhone\0");
            assert_eq!(word(&request, 28), 8);
            let mut reply = [0; SIZE];
            reply[..4].copy_from_slice(b"SIR2");
            reply[4] = 2;
            reply[5] = UPSERT;
            put(&mut reply, 8, SIZE as u32);
            put(&mut reply, 12, word(&request, 12));
            reply[16..24].copy_from_slice(&42u64.to_le_bytes());
            for (o, v) in [(36, 101), (40, 19), (44, 0), (48, 5), (52, 101), (56, 200)] {
                put(&mut reply, o, v);
            }
            stream.write_all(&reply).unwrap();
        });
        let key = control.update_peer_name("Luka iPhone").unwrap();
        assert_eq!(key.as_deref(), Some("bt:01:02:03:04:05:06"));
        assert_eq!(control.binding.as_ref().unwrap().peer.name, "Luka iPhone");
        server.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn restarted_same_peer_new_rfcomm_generation_reuses_si_link_and_starts() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!(
            "si-restarted-new-gen-{}.sock",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            // 1) poll() sees watchdog child 201 != 200 -> Restarted
            // 2) start(3) sends HELLO, UPSERT, ACTIVATE, SNAPSHOT all reusing si_link=8
            for op in [SNAPSHOT, HELLO, UPSERT, ACTIVATE, SNAPSHOT] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                if matches!(op, UPSERT | ACTIVATE | SNAPSHOT) {
                    assert_eq!(
                        word(&req, 28),
                        8,
                        "must reuse active si_link=8 instead of hitting SI_BUSY"
                    );
                }
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o, v) in [(36, 101), (40, 19), (44, 0), (48, 5), (52, 101), (56, 201)] {
                    put(&mut rep, o, v);
                }
                stream.write_all(&rep).unwrap();
            }
        });
        let media = std::thread::spawn(move || {
            // Semantic before start(3) must NOT reach bridge; only OP_START(link=8) arrives.
            let (mut stream, _) = tcp.accept().unwrap();
            let mut req = [0; 32];
            stream.read_exact(&mut req).unwrap();
            assert_eq!(req[5], 1);
            assert_eq!(word(&req, 8), 8);
            stream.write_all(b"CPRA\x02\0\0\0").unwrap();
        });
        let peer = PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.peer = Some(peer.clone());
        c.next_si_link = 8;
        c.binding = Some(Binding {
            peer,
            epoch: 42,
            link: 8,
            caller_link: 1,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Restarted);
        assert!(c.binding.as_ref().unwrap().awaiting_restart_start);
        assert_eq!(
            c.semantic(3, 0, b"@@\0\x06\x1d\x01").unwrap_err().kind(),
            io::ErrorKind::InvalidData
        );
        // Phone reconnects on brand new RFCOMM generation 3 (caller_link 1 -> 3).
        c.start(3).unwrap();
        let b = c.binding.as_ref().unwrap();
        assert_eq!(b.link, 8);
        assert_eq!(b.caller_link, 3);
        assert_eq!(b.child, 201);
        assert!(!b.awaiting_restart_start);
        si.join().unwrap();
        media.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn restarted_unstarted_child_skips_health_and_cancels_after_grace() {
        use std::net::{SocketAddr, TcpListener};
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!(
            "si-restarted-idle-cancel-{}.sock",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let tcp = TcpListener::bind("127.0.0.1:0").unwrap();
        tcp.set_nonblocking(true).unwrap();
        let SocketAddr::V4(address) = tcp.local_addr().unwrap() else {
            unreachable!()
        };
        let si = std::thread::spawn(move || {
            for (op, app, child) in [
                (SNAPSHOT, 0i32, 201u32), // Restarted (200 -> 201)
                (SNAPSHOT, 0, 201),       // Inside grace -> Unknown (no OP_HEALTH!)
                (SNAPSHOT, 0, 201),       // After grace -> CANCEL -> Draining (no REMOVE)
                (CANCEL, 0, 201),
                (SNAPSHOT, -1, 0),        // Cleanly drained -> Ended, binding cleared
            ] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o, v) in [
                    (36, 101),
                    (40, 19),
                    (44, app as u32),
                    (48, 5),
                    (52, if app == 0 { 101 } else { 0 }),
                    (56, child),
                ] {
                    put(&mut rep, o, v);
                }
                stream.write_all(&rep).unwrap();
            }
        });
        let peer = PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.receiver.test_endpoint(address);
        c.restart_idle_wait = Duration::from_millis(60);
        c.binding = Some(Binding {
            peer,
            epoch: 42,
            link: 8,
            caller_link: 1,
            session: 19,
            device: 101,
            child: 200,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Restarted);
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Unknown);
        // Must NEVER hit the unstarted TCP bridge with OP_HEALTH!
        assert_eq!(tcp.accept().unwrap_err().kind(), io::ErrorKind::WouldBlock);
        std::thread::sleep(Duration::from_millis(75));
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Draining);
        assert!(c.binding.as_ref().unwrap().draining);
        assert!(!c.binding.as_ref().unwrap().awaiting_restart_start);
        assert_eq!(c.poll().unwrap(), ReceiverPhase::Ended);
        assert!(c.binding.is_none());
        si.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn different_peer_start_cancels_unstarted_restarted_binding() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!(
            "si-restarted-other-peer-{}.sock",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let si = std::thread::spawn(move || {
            for op in [CANCEL] {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                assert_eq!(req[5], op);
                assert_eq!(&req[32..53], b"bt:06:05:04:03:02:01\0");
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = op;
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                for (o, v) in [(36, 101), (40, 19), (44, 0), (48, 5), (52, 101), (56, 201)] {
                    put(&mut rep, o, v);
                }
                stream.write_all(&rep).unwrap();
            }
        });
        let peer_a = PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        let peer_b = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.binding = Some(Binding {
            peer: peer_a,
            epoch: 42,
            link: 8,
            caller_link: 1,
            session: 19,
            device: 101,
            child: 201,
            draining: false,
            awaiting_restart_start: true,
            ready_at: Instant::now(),
        });
        c.peer = Some(peer_b);
        let err = c.start(2).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::WouldBlock);
        assert!(c.binding.as_ref().unwrap().draining);
        assert!(!c.binding.as_ref().unwrap().awaiting_restart_start);
        si.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn forget_peer_sends_op12_and_clears_matching_binding() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!(
            "si-forget-peer-{}.sock",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&path);
        let unix = UnixListener::bind(&path).unwrap();
        let si = std::thread::spawn(move || {
            let (mut stream, _) = unix.accept().unwrap();
            let mut req = [0; SIZE];
            stream.read_exact(&mut req).unwrap();
            assert_eq!(req[5], FORGET_PEER);
            assert_eq!(&req[32..53], b"bt:06:05:04:03:02:01\0");
            let mut rep = [0; SIZE];
            rep[..4].copy_from_slice(b"SIR2");
            rep[4] = 2;
            rep[5] = FORGET_PEER;
            put(&mut rep, 8, SIZE as u32);
            put(&mut rep, 12, word(&req, 12));
            rep[16..24].copy_from_slice(&42u64.to_le_bytes());
            for (o, v) in [(36, 0), (40, 0), (44, 0), (48, 0), (52, 0), (56, 0)] {
                put(&mut rep, o, v);
            }
            rep[44..48].copy_from_slice(&(-1i32).to_le_bytes());
            stream.write_all(&rep).unwrap();
        });
        let peer_a = PeerIdentity::from_sdk_address([6, 5, 4, 3, 2, 1]);
        let mut c = SiReceiverControl::new(&path, 5000).unwrap();
        c.binding = Some(Binding {
            peer: peer_a,
            epoch: 42,
            link: 8,
            caller_link: 1,
            session: 19,
            device: 101,
            child: 0,
            draining: false,
            awaiting_restart_start: false,
            ready_at: Instant::now(),
        });
        c.forget_peer("bt:06:05:04:03:02:01").unwrap();
        assert!(c.binding.is_none());
        si.join().unwrap();
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn deferred_forget_releases_binding_when_slot_disappears_on_poll_and_stop() {
        use std::os::unix::net::UnixListener;
        for via_stop in [false, true] {
            let path = std::env::temp_dir().join(format!(
                "si-deferred-forget-{}-{}.sock",
                via_stop,
                std::process::id()
            ));
            let _ = std::fs::remove_file(&path);
            let unix = UnixListener::bind(&path).unwrap();
            let si = std::thread::spawn(move || {
                for step in 0..2 {
                    let (mut stream, _) = unix.accept().unwrap();
                    let mut req = [0; SIZE];
                    stream.read_exact(&mut req).unwrap();
                    let mut rep = [0; SIZE];
                    rep[..4].copy_from_slice(b"SIR2");
                    rep[4] = 2;
                    rep[5] = req[5];
                    put(&mut rep, 8, SIZE as u32);
                    put(&mut rep, 12, word(&req, 12));
                    rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                    if step == 0 {
                        assert_eq!(req[5], FORGET_PEER);
                        // Deferred forget while old child is still draining: returns original device/session.
                        put(&mut rep, 36, 100);
                        put(&mut rep, 40, 1);
                        rep[44..48].copy_from_slice(&(-1i32).to_le_bytes());
                        put(&mut rep, 56, 1234);
                    } else {
                        assert_eq!(req[5], SNAPSHOT);
                        // Child exited and slot was zeroed: device=0, session=0, child=0 in same epoch.
                        rep[44..48].copy_from_slice(&(-1i32).to_le_bytes());
                    }
                    stream.write_all(&rep).unwrap();
                }
            });
            let mut c = SiReceiverControl::new(&path, 57343).unwrap();
            c.binding = Some(Binding {
                peer: PeerIdentity {
                    key: "bt:06:05:04:03:02:01".into(),
                    name: "iPhone".into(),
                },
                epoch: 42,
                link: 1,
                caller_link: 1,
                session: 1,
                device: 100,
                child: 1234,
                draining: false,
                awaiting_restart_start: false,
                ready_at: Instant::now(),
            });
            c.forget_peer("bt:06:05:04:03:02:01").unwrap();
            assert!(c.binding.is_some());
            /* Rename during deferred forget must NOT send UPSERT and re-add the phone. */
            assert_eq!(c.update_peer_name("RenamedPhone").unwrap(), None);
            if via_stop {
                c.stop(1).unwrap();
            } else {
                assert_eq!(c.poll().unwrap(), ReceiverPhase::Ended);
            }
            assert!(c.binding.is_none());
            si.join().unwrap();
            std::fs::remove_file(path).unwrap();
        }
    }

    #[test]
    fn specific_si_denial_codes_map_to_permission_denied_with_reason() {
        use std::os::unix::net::UnixListener;
        let cases = [
            (7u32, "SI policy denied"),
            (8u32, "SI coding denied"),
            (9u32, "SI FEC denied"),
            (10u32, "SI device/method denied"),
            (11u32, "SI FEC and coding denied"),
        ];
        for (code, expected_substr) in cases {
            let path = std::env::temp_dir().join(format!(
                "si-denied-code-{}-{}.sock",
                code,
                std::process::id()
            ));
            let _ = std::fs::remove_file(&path);
            let unix = UnixListener::bind(&path).unwrap();
            let si = std::thread::spawn(move || {
                let (mut stream, _) = unix.accept().unwrap();
                let mut req = [0; SIZE];
                stream.read_exact(&mut req).unwrap();
                let mut rep = [0; SIZE];
                rep[..4].copy_from_slice(b"SIR2");
                rep[4] = 2;
                rep[5] = req[5];
                put(&mut rep, 8, SIZE as u32);
                put(&mut rep, 12, word(&req, 12));
                rep[16..24].copy_from_slice(&42u64.to_le_bytes());
                put(&mut rep, 32, code);
                rep[44..48].copy_from_slice(&(-1i32).to_le_bytes());
                stream.write_all(&rep).unwrap();
            });
            let client = Client::new(path.clone()).unwrap();
            let peer = PeerIdentity::from_sdk_address([1, 2, 3, 4, 5, 6]);
            let err = client.call(ACTIVATE, 42, 1, 0, &peer).unwrap_err();
            assert_eq!(err.kind(), io::ErrorKind::PermissionDenied);
            assert!(
                err.to_string().contains(expected_substr),
                "code {code}: got {err:?}, expected substring {expected_substr:?}"
            );
            si.join().unwrap();
            std::fs::remove_file(path).unwrap();
        }
    }
}
