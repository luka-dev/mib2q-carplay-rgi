//! Accessory-to-phone CarPlay Control request after DNS-SD discovery.

use std::io::{self, Read, Write};
use std::net::{SocketAddr, TcpStream};
use std::time::Duration;

#[cfg(target_os = "nto")]
pub mod qnx_dns_sd;

const CONNECT_PATH: &str = "/ctrl-int/1/connect";
const MAX_RESPONSE_HEADER: usize = 8192;

#[derive(Debug, Clone)]
pub struct Controller {
    pub address: SocketAddr,
    pub host_name: String,
}

pub fn receiver_device_id(mac: [u8; 6]) -> u64 {
    u64::from_be_bytes([0, 0, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]])
}

/// Parse the single `id=` MAC from a CarPlay Control TXT record and return the
/// first matching peer key in `peers` (preserving priority order, e.g. `last_used`
/// first). Rejects missing, malformed, or duplicate `id=` fields.
pub fn txt_matching_peer<'a>(txt: &[u8], peers: &'a [String]) -> Option<&'a str> {
    let mut remaining = txt;
    let mut id = None;
    while !remaining.is_empty() {
        let size = remaining[0] as usize;
        remaining = &remaining[1..];
        if size == 0 || size > remaining.len() {
            return None;
        }
        let field = &remaining[..size];
        remaining = &remaining[size..];
        if field.len() >= 3 && field[..3].eq_ignore_ascii_case(b"id=") {
            if id.is_some() {
                return None;
            }
            id = std::str::from_utf8(&field[3..])
                .ok()
                .and_then(|s| crate::wifi_ie::parse_mac(s).ok());
            if id.is_none() {
                return None;
            }
        }
    }
    let advertised = id?;
    for peer in peers {
        let Some(mut address) = peer
            .strip_prefix("bt:")
            .and_then(|s| crate::wifi_ie::parse_mac(s).ok())
        else {
            continue;
        };
        // Pinned btstack helper 0x157A8C formats SDK bytes [5]..[0]. Keep the
        // established SI key unchanged; reverse only for conventional TXT MAC.
        address.reverse();
        if advertised == address {
            return Some(peer.as_str());
        }
    }
    None
}

/// The authenticated RFCOMM peer is mandatory: never select another phone
/// merely because its Bonjour response arrived first.
pub fn txt_matches_peer(txt: &[u8], peer: &str) -> bool {
    let single = [peer.to_string()];
    txt_matching_peer(txt, &single).is_some()
}

/// Terminal result of one same-peer reachability probe. Cancelled work has
/// no outcome: whoever cancelled it already owns the recovery state.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProbeOutcome {
    Reachable(u32),
    /// Discovery timed out or failed, the TCP check failed, the worker died,
    /// or the attempt overran its deadline. Retrying is the caller's policy.
    Failed(u32),
}

/// A probe is one 15 s DNS-SD browse plus one 2 s TCP check. Past this the
/// slot reports `Failed` itself rather than leave recovery waiting forever.
#[cfg(any(test, target_os = "nto"))]
pub const PROBE_DEADLINE_MS: u64 = 25_000;

/// Allow one TCP timeout for SI to admit a lost-link recovery. A slower
/// START still gets the normal discovery path.
#[cfg(any(test, target_os = "nto"))]
const PROBE_REUSE_MS: u64 = 2_000;

/// Network side of one connector attempt; a seam for deterministic tests.
#[cfg(any(test, target_os = "nto"))]
pub trait ConnectorOps: Send + Sync + 'static {
    fn discover(
        &self,
        peer: &str,
        timeout: Duration,
        permission: &std::sync::atomic::AtomicBool,
    ) -> Result<Controller, String>;
    fn discover_any(
        &self,
        peers: &[String],
        timeout: Duration,
        permission: &std::sync::atomic::AtomicBool,
    ) -> Result<(String, Controller), String> {
        let first = peers.first().ok_or_else(|| "no eligible peers".to_string())?;
        self.discover(first, timeout, permission)
            .map(|controller| (first.clone(), controller))
    }
    fn reach(&self, controller: &Controller) -> io::Result<()>;
    /// Keep the checked connection across synthetic START. Scripted transports
    /// can model reach/connect without a real socket.
    fn open_probe(&self, controller: &Controller) -> io::Result<Option<TcpStream>> {
        self.reach(controller).map(|()| None)
    }
    fn connect(
        &self,
        controller: &Controller,
        receiver_id: u64,
        source_version: &str,
        permission: &std::sync::atomic::AtomicBool,
    ) -> io::Result<u16>;
    /// Pause between Connect-mode attempts; false once cancelled.
    fn pause(&self, permission: &std::sync::atomic::AtomicBool) -> bool {
        for _ in 0..20 {
            if !permission.load(std::sync::atomic::Ordering::Acquire) {
                return false;
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        true
    }
}

#[cfg(target_os = "nto")]
#[derive(Default)]
pub struct QnxOps;
#[cfg(target_os = "nto")]
impl ConnectorOps for QnxOps {
    fn discover(
        &self,
        peer: &str,
        timeout: Duration,
        permission: &std::sync::atomic::AtomicBool,
    ) -> Result<Controller, String> {
        let interface = if cfg!(feature = "native-api-lab") {
            "ecm0"
        } else {
            "uap0"
        };
        qnx_dns_sd::discover_for(interface, peer, timeout, permission)
    }
    fn discover_any(
        &self,
        peers: &[String],
        timeout: Duration,
        permission: &std::sync::atomic::AtomicBool,
    ) -> Result<(String, Controller), String> {
        let interface = if cfg!(feature = "native-api-lab") {
            "ecm0"
        } else {
            "uap0"
        };
        qnx_dns_sd::discover_for_any(interface, peers, timeout, permission)
    }
    fn reach(&self, controller: &Controller) -> io::Result<()> {
        self.open_probe(controller).map(drop)
    }
    fn open_probe(&self, controller: &Controller) -> io::Result<Option<TcpStream>> {
        TcpStream::connect_timeout(&controller.address, Duration::from_secs(2)).map(Some)
    }
    fn connect(
        &self,
        controller: &Controller,
        receiver_id: u64,
        source_version: &str,
        permission: &std::sync::atomic::AtomicBool,
    ) -> io::Result<u16> {
        let stream = TcpStream::connect_timeout(&controller.address, Duration::from_secs(2))?;
        connect_on_stream(stream, controller, receiver_id, source_version, permission)
    }
}

#[cfg(any(test, target_os = "nto"))]
#[derive(Clone, Copy, PartialEq, Eq)]
enum TaskMode {
    Connect,
    Probe,
    LostLinkProbe,
}
#[cfg(any(test, target_os = "nto"))]
#[derive(Clone)]
struct TaskSpec {
    config: crate::control::Config,
    peers: Vec<String>,
    generation: u32,
    mode: TaskMode,
}
#[cfg(any(test, target_os = "nto"))]
struct Task {
    spec: TaskSpec,
    active: std::sync::Arc<std::sync::atomic::AtomicBool>,
    result: Option<std::sync::mpsc::Receiver<ProbeMatch>>,
    handle: std::thread::JoinHandle<()>,
    deadline_ms: u64,
    reported: bool,
}
#[cfg(any(test, target_os = "nto"))]
impl Task {
    fn cancel(&mut self) {
        self.active.store(false, std::sync::atomic::Ordering::Release);
        // Wired ownership can suspend tick indefinitely. Drop a queued socket
        // now and reject late results, but keep the handle to serialize workers.
        self.result = None;
    }
}
#[cfg(any(test, target_os = "nto"))]
struct ProbeMatch {
    peer: String,
    controller: Controller,
    stream: Option<TcpStream>,
    checked_at: std::time::Instant,
}
#[cfg(any(test, target_os = "nto"))]
impl ProbeMatch {
    fn fresh(&self) -> bool {
        self.checked_at.elapsed() < Duration::from_millis(PROBE_REUSE_MS)
    }

    fn ready(&self) -> bool {
        // A pending FIN, error, or unsolicited bytes make this an unsafe HTTP
        // stream. Fail closed if the platform cannot check it without blocking.
        if let Some(stream) = &self.stream {
            if stream.set_nonblocking(true).is_err()
                || !matches!(stream.peek(&mut [0]), Err(e) if e.kind() == io::ErrorKind::WouldBlock)
                || stream.set_nonblocking(false).is_err()
            {
                return false;
            }
        }
        self.fresh()
    }
}
#[cfg(any(test, target_os = "nto"))]
struct ProbeHandoff {
    generation: u32,
    config: crate::control::Config,
    expires_ms: u64,
    found: ProbeMatch,
}
#[cfg(any(test, target_os = "nto"))]
pub struct ConnectorSlot<O: ConnectorOps> {
    ops: std::sync::Arc<O>,
    task: Option<Task>,
    /// Successor waiting for the previous worker to exit, with the deadline
    /// it was given when `tick` first saw it blocked.
    pending: Option<(TaskSpec, Option<u64>)>,
    last_matched_peer: Option<String>,
    handoff: Option<ProbeHandoff>,
}
#[cfg(target_os = "nto")]
impl Default for ConnectorSlot<QnxOps> {
    fn default() -> Self {
        Self::new(QnxOps)
    }
}

/// One worker attempt. Connect mode retries until accepted or cancelled; a
/// probe is a single attempt whose every exit is a terminal result.
#[cfg(any(test, target_os = "nto"))]
fn run_task<O: ConnectorOps>(
    ops: &O,
    spec: &TaskSpec,
    permission: &std::sync::atomic::AtomicBool,
    mut handoff: Option<ProbeMatch>,
) -> Option<ProbeMatch> {
    use std::sync::atomic::Ordering;
    let device_id = match crate::wifi_ie::parse_mac(&spec.config.device_id) {
        Ok(mac) => receiver_device_id(mac),
        Err(_) => {
            crate::wlog!("[carplay-control] invalid receiver device id");
            return None;
        }
    };
    let probe = spec.mode != TaskMode::Connect;
    while permission.load(Ordering::Acquire) {
        let mut stream = None;
        let checked = handoff.take().filter(ProbeMatch::ready);
        let reused_address = checked.as_ref().is_some_and(|found| found.stream.is_none());
        let discovered = if let Some(found) = checked {
            stream = found.stream;
            Ok((found.peer, found.controller))
        } else if spec.peers.len() == 1 {
            ops.discover(&spec.peers[0], Duration::from_secs(15), permission)
                .map(|c| (spec.peers[0].clone(), c))
        } else {
            ops.discover_any(&spec.peers, Duration::from_secs(15), permission)
        };
        match discovered {
            Ok((peer_key, controller)) if permission.load(Ordering::Acquire) => {
                if probe {
                    let result = if spec.mode == TaskMode::LostLinkProbe {
                        ops.open_probe(&controller)
                    } else {
                        ops.reach(&controller).map(|()| None)
                    };
                    return match result {
                        Ok(stream) if permission.load(Ordering::Acquire) => {
                            let checked_at = std::time::Instant::now();
                            crate::wlog!("[carplay-control] peer {peer_key} reachability accepted");
                            Some(ProbeMatch {
                                peer: peer_key,
                                controller,
                                stream,
                                checked_at,
                            })
                        }
                        Err(error) => {
                            crate::wlog!("[carplay-control] attempt: {error}");
                            None
                        }
                        _ => None,
                    };
                }
                let result = if let Some(stream) = stream {
                    connect_on_stream(
                        stream,
                        &controller,
                        device_id,
                        &spec.config.source_version,
                        permission,
                    )
                } else {
                    ops.connect(
                        &controller,
                        device_id,
                        &spec.config.source_version,
                        permission,
                    )
                };
                match result {
                    Ok(status) if permission.load(Ordering::Acquire) => {
                        crate::wlog!(
                            "[carplay-control] connect accepted: HTTP {status} (peer {peer_key})"
                        );
                        return None;
                    }
                    Err(error) => {
                        crate::wlog!("[carplay-control] attempt: {error}");
                        // Refusal precedes any HTTP exchange. Once a request
                        // might have been sent, retain the normal retry pause.
                        if reused_address && error.kind() == io::ErrorKind::ConnectionRefused {
                            continue;
                        }
                    }
                    _ => return None,
                }
            }
            Err(error) if permission.load(Ordering::Acquire) => {
                crate::wlog!("[carplay-control] discovery: {error}");
                if probe {
                    return None;
                }
            }
            _ => return None,
        }
        if !ops.pause(permission) {
            return None;
        }
    }
    None
}

#[cfg(any(test, target_os = "nto"))]
impl<O: ConnectorOps> ConnectorSlot<O> {
    pub fn new(ops: O) -> Self {
        Self {
            ops: std::sync::Arc::new(ops),
            task: None,
            pending: None,
            last_matched_peer: None,
            handoff: None,
        }
    }
    fn request(
        &mut self,
        config: crate::control::Config,
        peers: Vec<String>,
        generation: u32,
        mode: TaskMode,
    ) {
        if self.task.as_ref().is_some_and(|t| {
            t.spec.generation == generation
                && t.spec.peers == peers
                && t.spec.config == config
                && t.spec.mode == mode
                && t.active.load(std::sync::atomic::Ordering::Acquire)
        }) {
            return;
        }
        let handoff = self.handoff.take().filter(|h| {
            mode == TaskMode::Connect
                && h.generation == generation
                && h.config == config
                && peers.first() == Some(&h.found.peer)
        });
        self.reset();
        self.handoff = handoff;
        self.pending = Some((
            TaskSpec {
                config,
                peers,
                generation,
                mode,
            },
            None,
        ));
    }
    pub fn start(&mut self, config: crate::control::Config, peer: String, generation: u32) {
        self.request(config, vec![peer], generation, TaskMode::Connect);
    }
    pub fn probe(&mut self, config: crate::control::Config, peer: String, generation: u32) {
        self.request(config, vec![peer], generation, TaskMode::Probe);
    }
    /// Lost-link recovery can hand the probe socket to its synthetic START,
    /// including when policy supplies just one eligible peer.
    pub fn probe_any(&mut self, config: crate::control::Config, peers: Vec<String>, generation: u32) {
        self.request(config, peers, generation, TaskMode::LostLinkProbe);
    }
    pub fn take_matched_peer(&mut self) -> Option<String> {
        self.last_matched_peer.take()
    }
    /// Generation currently owned by this connector (pending or live task).
    pub fn active_generation(&self) -> Option<u32> {
        if let Some((spec, _)) = &self.pending {
            return Some(spec.generation);
        }
        self.task.as_ref().and_then(|t| {
            t.active
                .load(std::sync::atomic::Ordering::Acquire)
                .then_some(t.spec.generation)
        })
    }
    /// True while any pending or live task (Probe or Connect) is active.
    pub fn is_active(&self) -> bool {
        self.active_generation().is_some()
    }
    /// Cancel only the task or pending probe result owned by `generation`.
    pub fn reset_if_generation(&mut self, generation: u32) -> bool {
        if self.active_generation() == Some(generation)
            || self.handoff.as_ref().is_some_and(|h| h.generation == generation)
        {
            self.reset();
            true
        } else {
            false
        }
    }
    pub fn reset(&mut self) {
        self.pending = None;
        self.last_matched_peer = None;
        self.handoff = None;
        if let Some(task) = &mut self.task {
            task.cancel();
        }
    }
    /// Retire cancelled work before launching its successor. Never join an
    /// in-flight DNS/TCP operation on the iAP2 timer thread. Every probe that
    /// was not cancelled yields exactly one `ProbeOutcome`.
    pub fn tick(&mut self, now_ms: u64) -> Option<ProbeOutcome> {
        use std::sync::{
            Arc,
            atomic::{AtomicBool, Ordering},
        };
        let mut outcome = None;
        if self.handoff.as_ref().is_some_and(|h| now_ms >= h.expires_ms || !h.found.fresh()) {
            self.handoff = None;
        }
        if self.task.as_ref().is_some_and(|t| t.handle.is_finished()) {
            let task = self.task.take().unwrap();
            let joined = task.handle.join().is_ok();
            if task.spec.mode != TaskMode::Connect
                && !task.reported
                && task.active.load(Ordering::Acquire)
            {
                let found = task.result
                    .filter(|_| joined && now_ms < task.deadline_ms)
                    .and_then(|rx| rx.try_recv().ok());
                outcome = Some(if let Some(found) = found {
                    self.last_matched_peer = Some(found.peer.clone());
                    if task.spec.mode == TaskMode::LostLinkProbe && found.fresh() {
                        self.handoff = Some(ProbeHandoff {
                            generation: task.spec.generation,
                            config: task.spec.config,
                            expires_ms: task.deadline_ms.min(now_ms.saturating_add(PROBE_REUSE_MS)),
                            found,
                        });
                    }
                    ProbeOutcome::Reachable(task.spec.generation)
                } else {
                    self.last_matched_peer = None;
                    ProbeOutcome::Failed(task.spec.generation)
                });
            }
        } else if let Some(task) = self.task.as_mut() {
            if task.spec.mode != TaskMode::Connect
                && !task.reported
                && task.active.load(Ordering::Acquire)
                && now_ms >= task.deadline_ms
            {
                // Overran: withdraw permission so a late success cannot be
                // reported, and fail the attempt once.
                task.cancel();
                task.reported = true;
                self.last_matched_peer = None;
                crate::wlog!(
                    "[carplay-control] probe generation {} overran {PROBE_DEADLINE_MS} ms",
                    task.spec.generation
                );
                outcome = Some(ProbeOutcome::Failed(task.spec.generation));
            }
        }
        if self.task.is_some() {
            // A probe queued behind a worker that will not exit still ends.
            if outcome.is_none() {
                if let Some((spec, deadline)) = self.pending.as_mut() {
                    if spec.mode != TaskMode::Connect {
                        let limit = *deadline.get_or_insert(now_ms.saturating_add(PROBE_DEADLINE_MS));
                        if now_ms >= limit {
                            outcome = Some(ProbeOutcome::Failed(spec.generation));
                            self.pending = None;
                        }
                    }
                }
            }
            return outcome;
        }
        if let Some((spec, _)) = self.pending.take() {
            let active = Arc::new(AtomicBool::new(true));
            let permission = active.clone();
            let handoff = self.handoff.take().map(|h| h.found);
            let worker = spec.clone();
            let ops = self.ops.clone();
            let (tx, rx) = std::sync::mpsc::channel();
            let handle = std::thread::spawn(move || {
                if let Some(found) = run_task(&*ops, &worker, &permission, handoff) {
                    let _ = tx.send(found);
                }
            });
            self.task = Some(Task {
                spec,
                active,
                result: Some(rx),
                handle,
                deadline_ms: now_ms.saturating_add(PROBE_DEADLINE_MS),
                reported: false,
            });
        }
        outcome
    }
}
#[cfg(any(test, target_os = "nto"))]
impl<O: ConnectorOps> Drop for ConnectorSlot<O> {
    fn drop(&mut self) {
        self.reset();
    }
}

#[cfg(any(test, target_os = "nto"))]
fn connect_on_stream(
    mut stream: TcpStream,
    controller: &Controller,
    id: u64,
    version: &str,
    permission: &std::sync::atomic::AtomicBool,
) -> io::Result<u16> {
    use std::sync::atomic::Ordering;
    stream.set_read_timeout(Some(Duration::from_secs(2)))?;
    stream.set_write_timeout(Some(Duration::from_secs(2)))?;
    if !permission.load(Ordering::Acquire) {
        return Err(io::Error::new(
            io::ErrorKind::Interrupted,
            "cancelled CarPlay connect",
        ));
    }
    send_connect(&mut stream, &controller.host_name, id, version)
}

/// Scripted network for slot and recovery tests: each probe pops one step.
#[cfg(test)]
pub(crate) mod testing {
    use super::*;
    use std::collections::VecDeque;
    use std::sync::Mutex;
    use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum Step {
        /// DNS-SD browse deadline passed with no matching peer.
        DiscoveryTimeout,
        /// Peer resolved, TCP reachability check refused.
        Unreachable,
        Reachable,
        /// Worker panics.
        Panic,
        /// Discovery blocks until the test releases it, ignoring cancellation.
        Hang,
    }
    #[derive(Default)]
    pub struct Script {
        pub steps: Mutex<VecDeque<Step>>,
        pub discoveries: AtomicUsize,
        pub release: AtomicBool,
        current: Mutex<Option<Step>>,
    }
    #[derive(Clone, Default)]
    pub struct ScriptedOps(pub std::sync::Arc<Script>);
    impl ScriptedOps {
        pub fn new(steps: &[Step]) -> Self {
            let ops = Self::default();
            ops.0.steps.lock().unwrap().extend(steps.iter().copied());
            ops
        }
    }
    impl ConnectorOps for ScriptedOps {
        fn discover(&self, _: &str, _: Duration, _: &AtomicBool) -> Result<Controller, String> {
            self.0.discoveries.fetch_add(1, Ordering::AcqRel);
            let step = self
                .0
                .steps
                .lock()
                .unwrap()
                .pop_front()
                .unwrap_or(Step::DiscoveryTimeout);
            *self.0.current.lock().unwrap() = Some(step);
            match step {
                Step::DiscoveryTimeout => Err("DNS-SD timeout".into()),
                Step::Panic => panic!("scripted worker panic"),
                Step::Hang => {
                    while !self.0.release.load(Ordering::Acquire) {
                        std::thread::sleep(Duration::from_millis(1));
                    }
                    Err("released".into())
                }
                _ => Ok(Controller {
                    address: "127.0.0.1:9".parse().unwrap(),
                    host_name: "phone.local.".into(),
                }),
            }
        }
        fn reach(&self, _: &Controller) -> io::Result<()> {
            match *self.0.current.lock().unwrap() {
                Some(Step::Reachable) => Ok(()),
                _ => Err(io::Error::from(io::ErrorKind::ConnectionRefused)),
            }
        }
        fn connect(&self, _: &Controller, _: u64, _: &str, _: &AtomicBool) -> io::Result<u16> {
            Ok(200)
        }
        fn pause(&self, permission: &AtomicBool) -> bool {
            permission.load(Ordering::Acquire)
        }
    }
    pub fn config() -> crate::control::Config {
        crate::control::Config {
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
        }
    }
    /// Tick with a frozen injected clock until the worker reports. The wall
    /// clock only bounds a broken test; it never decides an outcome.
    pub fn settle<O: ConnectorOps>(slot: &mut ConnectorSlot<O>, now_ms: u64) -> ProbeOutcome {
        let limit = std::time::Instant::now() + Duration::from_secs(10);
        loop {
            if let Some(outcome) = slot.tick(now_ms) {
                return outcome;
            }
            assert!(std::time::Instant::now() < limit, "probe never completed");
            std::thread::sleep(Duration::from_millis(1));
        }
    }
}

fn valid_header_value(value: &str) -> bool {
    !value.is_empty() && value.bytes().all(|byte| (0x20..=0x7e).contains(&byte))
}

pub fn connect(controller: &Controller, receiver_id: u64, source_version: &str) -> io::Result<u16> {
    if !valid_header_value(&controller.host_name) || !valid_header_value(source_version) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "invalid HTTP header value",
        ));
    }
    let mut stream = TcpStream::connect_timeout(&controller.address, Duration::from_secs(5))?;
    stream.set_read_timeout(Some(Duration::from_secs(5)))?;
    stream.set_write_timeout(Some(Duration::from_secs(5)))?;
    send_connect(
        &mut stream,
        &controller.host_name,
        receiver_id,
        source_version,
    )
}

pub fn send_connect<S: Read + Write>(
    stream: &mut S,
    host_name: &str,
    receiver_id: u64,
    source_version: &str,
) -> io::Result<u16> {
    if !valid_header_value(host_name) || !valid_header_value(source_version) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "invalid HTTP header value",
        ));
    }
    let request = format!(
        "GET {CONNECT_PATH} HTTP/1.1\r\nHost: {host_name}\r\nUser-Agent: AirPlay/{source_version}\r\nAirPlay-Receiver-Device-ID: {receiver_id}\r\nConnection: close\r\n\r\n"
    );
    stream.write_all(request.as_bytes())?;
    let mut response = Vec::new();
    let mut buffer = [0u8; 1024];
    loop {
        let count = stream.read(&mut buffer)?;
        if count == 0 {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "no HTTP response header",
            ));
        }
        response.extend_from_slice(&buffer[..count]);
        if response.windows(4).any(|part| part == b"\r\n\r\n") {
            break;
        }
        if response.len() > MAX_RESPONSE_HEADER {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "HTTP header too large",
            ));
        }
    }
    if response.len() > MAX_RESPONSE_HEADER {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "HTTP header too large",
        ));
    }
    let line_end = response
        .windows(2)
        .position(|part| part == b"\r\n")
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "missing HTTP status line"))?;
    let status_line = std::str::from_utf8(&response[..line_end])
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "invalid HTTP status line"))?;
    let mut parts = status_line.split_whitespace();
    let version = parts.next().unwrap_or_default();
    if !matches!(version, "HTTP/1.0" | "HTTP/1.1") {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "invalid HTTP version",
        ));
    }
    let status = parts
        .next()
        .and_then(|value| value.parse::<u16>().ok())
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "invalid HTTP status"))?;
    if !(200..300).contains(&status) {
        return Err(io::Error::other(format!("CarPlay Control HTTP {status}")));
    }
    Ok(status)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    #[test]
    fn discovery_correlates_sdk_order_and_rejects_ambiguous_or_foreign_txt() {
        let text = b"id=01:02:03:04:05:06";
        let mut txt = vec![text.len() as u8];
        txt.extend_from_slice(text);
        assert!(txt_matches_peer(&txt, "bt:06:05:04:03:02:01"));
        assert!(!txt_matches_peer(&txt, "bt:01:02:03:04:05:06"));
        assert!(!txt_matches_peer(&txt, "bt:00:00:00:00:00:00"));
        assert!(!txt_matches_peer(&[], "bt:06:05:04:03:02:01"));
        for n in 1..txt.len() {
            assert!(!txt_matches_peer(&txt[..n], "bt:06:05:04:03:02:01"));
        }
        txt.extend_from_slice(&txt.clone());
        assert!(!txt_matches_peer(&txt, "bt:06:05:04:03:02:01"));
    }

    #[test]
    fn sends_control_connect_to_discovered_phone() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let address = listener.local_addr().unwrap();
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            let mut request = Vec::new();
            let mut chunk = [0u8; 256];
            while !request.ends_with(b"\r\n\r\n") {
                let count = stream.read(&mut chunk).unwrap();
                assert_ne!(count, 0);
                request.extend_from_slice(&chunk[..count]);
            }
            let request = String::from_utf8(request).unwrap();
            assert!(request.starts_with("GET /ctrl-int/1/connect HTTP/1.1\r\n"));
            assert!(request.contains("Host: iphone.local.\r\n"));
            assert!(request.contains("AirPlay-Receiver-Device-ID: 73588229205\r\n"));
            stream
                .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
                .unwrap();
        });
        let controller = Controller {
            address,
            host_name: "iphone.local.".into(),
        };
        let id = receiver_device_id([0x00, 0x11, 0x22, 0x33, 0x44, 0x55]);
        assert_eq!(connect(&controller, id, "280.33.8").unwrap(), 200);
        server.join().unwrap();
    }

    #[test]
    fn rejects_non_success_and_header_injection() {
        struct Duplex {
            response: std::io::Cursor<Vec<u8>>,
            request: Vec<u8>,
        }
        impl Read for Duplex {
            fn read(&mut self, output: &mut [u8]) -> io::Result<usize> {
                self.response.read(output)
            }
        }
        impl Write for Duplex {
            fn write(&mut self, input: &[u8]) -> io::Result<usize> {
                self.request.write(input)
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }
        let mut socket = Duplex {
            response: std::io::Cursor::new(b"HTTP/1.1 403 Forbidden\r\n\r\n".to_vec()),
            request: Vec::new(),
        };
        assert!(send_connect(&mut socket, "phone.local.", 1, "280.33.8").is_err());
        assert!(socket.request.starts_with(b"GET /ctrl-int/1/connect"));
        assert!(send_connect(&mut socket, "phone\r\nEvil: 1", 1, "280.33.8").is_err());
    }
    #[test]
    fn every_probe_exit_is_one_terminal_outcome() {
        use testing::{ScriptedOps, Step, config, settle};
        let ops = ScriptedOps::new(&[
            Step::DiscoveryTimeout,
            Step::Unreachable,
            Step::Panic,
            Step::Reachable,
        ]);
        let mut slot = ConnectorSlot::new(ops.clone());
        let peer = "bt:06:05:04:03:02:01".to_string();
        for (generation, expected) in [
            (11, ProbeOutcome::Failed(11)),
            (12, ProbeOutcome::Failed(12)),
            (13, ProbeOutcome::Failed(13)),
            (14, ProbeOutcome::Reachable(14)),
        ] {
            slot.probe(config(), peer.clone(), generation);
            assert_eq!(settle(&mut slot, 0), expected);
            // Reported once; an idle slot stays silent.
            for _ in 0..3 {
                assert_eq!(slot.tick(0), None);
            }
        }
        // One browse per probe: a failed probe never loops inside the worker.
        assert_eq!(ops.0.discoveries.load(std::sync::atomic::Ordering::Acquire), 4);
        let mut bad = config();
        bad.device_id = "not-a-mac".into();
        slot.probe(bad, peer, 15);
        assert_eq!(settle(&mut slot, 0), ProbeOutcome::Failed(15));
    }

    // Each new browse returns a different endpoint, even for the same peer.
    // This lets the test distinguish reuse, fresh discovery and stale retries.
    #[derive(Default)]
    struct RecoveryOps {
        discoveries: std::sync::Mutex<Vec<String>>,
        connects: std::sync::Mutex<Vec<u16>>,
        refuse_first: bool,
    }

    impl ConnectorOps for RecoveryOps {
        fn discover(
            &self,
            peer: &str,
            _: Duration,
            _: &std::sync::atomic::AtomicBool,
        ) -> Result<Controller, String> {
            let mut searches = self.discoveries.lock().unwrap();
            searches.push(peer.into());
            Ok(Controller {
                address: ([127, 0, 0, 1], 7000 + searches.len() as u16).into(),
                host_name: "test.local.".into(),
            })
        }

        fn discover_any(
            &self,
            peers: &[String],
            timeout: Duration,
            permission: &std::sync::atomic::AtomicBool,
        ) -> Result<(String, Controller), String> {
            let peer = peers.last().unwrap();
            self.discover(peer, timeout, permission).map(|c| (peer.clone(), c))
        }

        fn reach(&self, _: &Controller) -> io::Result<()> {
            Ok(())
        }

        fn connect(
            &self,
            controller: &Controller,
            _: u64,
            _: &str,
            _: &std::sync::atomic::AtomicBool,
        ) -> io::Result<u16> {
            let port = controller.address.port();
            self.connects.lock().unwrap().push(port);
            if self.refuse_first && port == 7001 {
                return Err(io::ErrorKind::ConnectionRefused.into());
            }
            Ok(200)
        }

        fn pause(&self, _: &std::sync::atomic::AtomicBool) -> bool {
            false // stale endpoint must fall back before the normal retry pause
        }
    }

    const PHONE_A: &str = "bt:06:05:04:03:02:01";
    const PHONE_B: &str = "bt:16:15:14:13:12:11";
    const SYNTHETIC: u32 = 0x8000_0001;

    fn probe_second_phone(refuse_first: bool) -> ConnectorSlot<RecoveryOps> {
        let mut slot = ConnectorSlot::new(RecoveryOps { refuse_first, ..Default::default() });
        slot.probe_any(testing::config(), vec![PHONE_A.into(), PHONE_B.into()], SYNTHETIC);
        assert_eq!(testing::settle(&mut slot, 100), ProbeOutcome::Reachable(SYNTHETIC));
        assert_eq!(slot.take_matched_peer().as_deref(), Some(PHONE_B));
        slot
    }

    fn finish_connect(slot: &mut ConnectorSlot<RecoveryOps>, now_ms: u64) {
        let limit = std::time::Instant::now() + Duration::from_secs(5);
        while slot.is_active() {
            assert_eq!(slot.tick(now_ms), None);
            assert!(std::time::Instant::now() < limit, "connect worker never completed");
            std::thread::yield_now();
        }
    }

    #[test]
    fn synthetic_reconnect_reuses_only_the_matched_phone_once() {
        let mut slot = probe_second_phone(false);
        for now in [101, 102] {
            slot.start(testing::config(), PHONE_B.into(), SYNTHETIC);
            finish_connect(&mut slot, now);
        }
        assert_eq!(*slot.ops.discoveries.lock().unwrap(), [PHONE_B, PHONE_B]);
        assert_eq!(*slot.ops.connects.lock().unwrap(), [7001, 7002]);
    }

    #[test]
    fn synthetic_reconnect_rejects_stale_or_cancelled_discovery() {
        for reason in ["phone", "generation", "reset", "ssid", "expired"] {
            let mut slot = probe_second_phone(false);
            let mut config = testing::config();
            let mut generation = SYNTHETIC;
            let mut peer = PHONE_B;
            let mut now = 101;
            match reason {
                "phone" => peer = PHONE_A,
                "generation" => generation += 1,
                "reset" => slot.reset(), // BSS stopped or manual takeover
                "ssid" => config.ssid = "Other-AP".into(),
                "expired" => now += PROBE_DEADLINE_MS,
                _ => unreachable!(),
            }
            slot.start(config, peer.into(), generation);
            finish_connect(&mut slot, now);
            assert_eq!(*slot.ops.discoveries.lock().unwrap(), [PHONE_B, peer], "{reason}");
            assert_eq!(*slot.ops.connects.lock().unwrap(), [7002], "{reason}");
        }
    }

    #[test]
    fn synthetic_reconnect_refused_endpoint_triggers_immediate_fresh_search() {
        let mut slot = probe_second_phone(true);
        slot.start(testing::config(), PHONE_B.into(), SYNTHETIC);
        finish_connect(&mut slot, 101);
        assert_eq!(*slot.ops.discoveries.lock().unwrap(), [PHONE_B, PHONE_B]);
        assert_eq!(*slot.ops.connects.lock().unwrap(), [7001, 7002]);
    }

    #[test]
    fn cancelled_probe_reports_nothing_and_successor_still_completes() {
        use testing::{ScriptedOps, Step, config, settle};
        let ops = ScriptedOps::new(&[Step::Hang, Step::Reachable]);
        let mut slot = ConnectorSlot::new(ops.clone());
        slot.probe(config(), "bt:06:05:04:03:02:01".into(), 21);
        assert_eq!(slot.tick(0), None);
        // Cancel only once the worker is inside its (uninterruptible) browse.
        let limit = std::time::Instant::now() + Duration::from_secs(10);
        while ops.0.discoveries.load(std::sync::atomic::Ordering::Acquire) == 0 {
            assert!(std::time::Instant::now() < limit, "worker never started");
            std::thread::sleep(Duration::from_millis(1));
        }
        slot.reset();
        slot.probe(config(), "bt:06:05:04:03:02:01".into(), 22);
        assert_eq!(slot.tick(1), None); // Old worker still inside discovery.
        ops.0.release.store(true, std::sync::atomic::Ordering::Release);
        assert_eq!(settle(&mut slot, 2), ProbeOutcome::Reachable(22));
    }

    #[test]
    fn overrunning_and_blocked_probes_fail_at_their_injected_deadline() {
        use testing::{ScriptedOps, Step, config};
        let ops = ScriptedOps::new(&[Step::Hang]);
        let mut slot = ConnectorSlot::new(ops.clone());
        let peer = "bt:06:05:04:03:02:01".to_string();
        slot.probe(config(), peer.clone(), 31);
        assert_eq!(slot.tick(1_000), None);
        let limit = std::time::Instant::now() + Duration::from_secs(10);
        while ops.0.discoveries.load(std::sync::atomic::Ordering::Acquire) == 0 {
            assert!(std::time::Instant::now() < limit, "worker never started");
            std::thread::sleep(Duration::from_millis(1));
        }
        assert_eq!(slot.tick(1_000 + PROBE_DEADLINE_MS - 1), None);
        assert_eq!(
            slot.tick(1_000 + PROBE_DEADLINE_MS),
            Some(ProbeOutcome::Failed(31))
        );
        assert_eq!(slot.tick(1_000 + PROBE_DEADLINE_MS + 1), None);
        // The stuck worker still occupies the slot; its successor is bounded too.
        slot.probe(config(), peer, 32);
        assert_eq!(slot.tick(40_000), None);
        assert_eq!(slot.tick(40_000 + PROBE_DEADLINE_MS - 1), None);
        assert_eq!(
            slot.tick(40_000 + PROBE_DEADLINE_MS),
            Some(ProbeOutcome::Failed(32))
        );
        assert_eq!(slot.tick(90_000), None);
        ops.0.release.store(true, std::sync::atomic::Ordering::Release);
    }

    use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

    struct LoopbackProbeOps {
        addr: SocketAddr,
        browses: AtomicUsize,
        connects: AtomicUsize,
        retries: AtomicUsize,
    }

    impl ConnectorOps for LoopbackProbeOps {
        fn discover(
            &self,
            _peer: &str,
            _timeout: Duration,
            _stop: &AtomicBool,
        ) -> Result<Controller, String> {
            self.browses.fetch_add(1, Ordering::SeqCst);
            Ok(Controller {
                address: self.addr,
                host_name: "iphone.local.".to_string(),
            })
        }

        fn reach(&self, controller: &Controller) -> io::Result<()> {
            self.open_probe(controller).map(drop)
        }

        fn open_probe(&self, controller: &Controller) -> io::Result<Option<TcpStream>> {
            TcpStream::connect_timeout(&controller.address, Duration::from_secs(2)).map(Some)
        }

        fn connect(
            &self,
            _controller: &Controller,
            _session: u64,
            _host: &str,
            _stop: &AtomicBool,
        ) -> io::Result<u16> {
            self.connects.fetch_add(1, Ordering::SeqCst);
            Ok(200)
        }

        fn pause(&self, _stop: &AtomicBool) -> bool {
            self.retries.fetch_add(1, Ordering::SeqCst) == 0
        }
    }

    fn loopback_probe(rfcomm: bool) -> (ConnectorSlot<LoopbackProbeOps>, TcpStream) {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let mut slot = ConnectorSlot::new(LoopbackProbeOps {
            addr: listener.local_addr().unwrap(),
            browses: std::sync::atomic::AtomicUsize::new(0),
            connects: std::sync::atomic::AtomicUsize::new(0),
            retries: std::sync::atomic::AtomicUsize::new(0),
        });
        if rfcomm {
            slot.probe(testing::config(), PHONE_B.into(), SYNTHETIC);
        } else {
            slot.probe_any(testing::config(), vec![PHONE_B.into()], SYNTHETIC);
        }
        assert_eq!(slot.tick(0), None);
        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while !slot.task.as_ref().unwrap().handle.is_finished() {
            assert!(std::time::Instant::now() < deadline, "probe worker timed out");
            std::thread::yield_now();
        }
        listener.set_nonblocking(true).unwrap();
        let (peer_socket, _) = listener.accept().unwrap();
        peer_socket
            .set_read_timeout(Some(Duration::from_secs(5)))
            .unwrap();
        (slot, peer_socket)
    }

    fn loopback_handoff() -> (ConnectorSlot<LoopbackProbeOps>, TcpStream) {
        let (mut slot, peer_socket) = loopback_probe(false);
        assert_eq!(slot.tick(0), Some(ProbeOutcome::Reachable(SYNTHETIC)));
        assert_eq!(slot.take_matched_peer().as_deref(), Some(PHONE_B));
        (slot, peer_socket)
    }

    fn finish_loopback(
        slot: &mut ConnectorSlot<LoopbackProbeOps>,
        now_ms: u64,
        expected: (usize, usize, usize),
    ) {
        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while slot.is_active() {
            assert!(std::time::Instant::now() < deadline, "connect worker timed out");
            assert_eq!(slot.tick(now_ms), None);
            std::thread::yield_now();
        }
        assert_eq!(
            (
                slot.ops.browses.load(Ordering::SeqCst),
                slot.ops.connects.load(Ordering::SeqCst),
                slot.ops.retries.load(Ordering::SeqCst),
            ),
            expected
        );
    }

    #[test]
    fn probe_socket_reused_for_live_http_get_and_http_error_falls_back_after_pause() {
        for ok in [true, false] {
            let (mut slot, mut peer_socket) = loopback_handoff();
            slot.start(testing::config(), PHONE_B.into(), SYNTHETIC);
            assert_eq!(slot.tick(0), None);

            let mut req = Vec::new();
            while !req.ends_with(b"\r\n\r\n") {
                let mut buf = [0u8; 256];
                let n = peer_socket.read(&mut buf).unwrap();
                assert_ne!(n, 0, "probe socket closed before HTTP GET");
                req.extend_from_slice(&buf[..n]);
            }
            assert!(
                req.starts_with(b"GET /ctrl-int/1/connect HTTP/1.1\r\nHost: iphone.local.\r\n")
            );
            peer_socket
                .write_all(if ok {
                    b"HTTP/1.1 200 OK\r\n\r\n"
                } else {
                    b"HTTP/1.1 403 Forbidden\r\n\r\n"
                })
                .unwrap();

            finish_loopback(&mut slot, 0, if ok { (1, 0, 0) } else { (2, 1, 1) });
            assert_eq!(peer_socket.read(&mut [0u8; 1]).unwrap(), 0);

            // Handoff is single-use: a second start must perform fresh discovery.
            slot.start(testing::config(), PHONE_B.into(), SYNTHETIC);
            finish_loopback(&mut slot, 0, if ok { (2, 1, 0) } else { (3, 2, 1) });
        }
    }

    #[test]
    fn dirty_or_closed_probe_socket_falls_back_immediately_without_pause() {
        for send_fin in [true, false] {
            let (mut slot, mut peer_socket) = loopback_handoff();
            if send_fin {
                peer_socket.shutdown(std::net::Shutdown::Write).unwrap();
            } else {
                peer_socket.write_all(b"?").unwrap();
            }
            let client = slot.handoff.as_ref().unwrap().found.stream.as_ref().unwrap();
            client
                .set_read_timeout(Some(Duration::from_secs(5)))
                .unwrap();
            assert_eq!(client.peek(&mut [0u8; 1]).unwrap(), usize::from(!send_fin));

            slot.start(testing::config(), PHONE_B.into(), SYNTHETIC);
            finish_loopback(&mut slot, 0, (2, 1, 0));
            match peer_socket.read(&mut [0u8; 1]) {
                Ok(n) => assert_eq!(n, 0),
                Err(e) => assert_eq!(e.kind(), io::ErrorKind::ConnectionReset),
            }
        }
    }

    #[test]
    fn reset_closes_queued_probe_socket_without_another_tick_and_rfcomm_never_retains_it() {
        let (mut slot, mut peer_socket) = loopback_probe(false);
        slot.reset();
        assert_eq!(peer_socket.read(&mut [0u8; 1]).unwrap(), 0);
        assert_eq!(slot.tick(0), None);

        let (mut rfcomm_slot, mut rfcomm_peer) = loopback_probe(true);
        assert_eq!(rfcomm_peer.read(&mut [0u8; 1]).unwrap(), 0);
        assert_eq!(
            rfcomm_slot.tick(0),
            Some(ProbeOutcome::Reachable(SYNTHETIC))
        );
        assert!(rfcomm_slot.handoff.is_none());
    }
}
