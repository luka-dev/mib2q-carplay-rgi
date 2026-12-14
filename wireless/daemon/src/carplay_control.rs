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
        TcpStream::connect_timeout(&controller.address, Duration::from_secs(2)).map(|_| ())
    }
    fn connect(
        &self,
        controller: &Controller,
        receiver_id: u64,
        source_version: &str,
        permission: &std::sync::atomic::AtomicBool,
    ) -> io::Result<u16> {
        connect_cancellable(controller, receiver_id, source_version, permission)
    }
}

#[cfg(any(test, target_os = "nto"))]
#[derive(Clone, Copy, PartialEq, Eq)]
enum TaskMode {
    Connect,
    Probe,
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
    success: std::sync::Arc<std::sync::atomic::AtomicBool>,
    matched_peer: std::sync::Arc<std::sync::Mutex<Option<String>>>,
    handle: std::thread::JoinHandle<()>,
    deadline_ms: u64,
    reported: bool,
}
#[cfg(any(test, target_os = "nto"))]
pub struct ConnectorSlot<O: ConnectorOps> {
    ops: std::sync::Arc<O>,
    task: Option<Task>,
    /// Successor waiting for the previous worker to exit, with the deadline
    /// it was given when `tick` first saw it blocked.
    pending: Option<(TaskSpec, Option<u64>)>,
    last_matched_peer: Option<String>,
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
    matched_peer: &std::sync::Mutex<Option<String>>,
) -> bool {
    use std::sync::atomic::Ordering;
    let device_id = match crate::wifi_ie::parse_mac(&spec.config.device_id) {
        Ok(mac) => receiver_device_id(mac),
        Err(_) => {
            crate::wlog!("[carplay-control] invalid receiver device id");
            return false;
        }
    };
    let probe = spec.mode == TaskMode::Probe;
    while permission.load(Ordering::Acquire) {
        let discovered = if spec.peers.len() == 1 {
            ops.discover(&spec.peers[0], Duration::from_secs(15), permission)
                .map(|c| (spec.peers[0].clone(), c))
        } else {
            ops.discover_any(&spec.peers, Duration::from_secs(15), permission)
        };
        match discovered {
            Ok((peer_key, controller)) if permission.load(Ordering::Acquire) => {
                let result = if probe {
                    ops.reach(&controller).map(|()| 200)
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
                        if let Ok(mut slot) = matched_peer.lock() {
                            *slot = Some(peer_key.clone());
                        }
                        if probe {
                            crate::wlog!("[carplay-control] peer {peer_key} reachability accepted");
                        } else {
                            crate::wlog!(
                                "[carplay-control] connect accepted: HTTP {status} (peer {peer_key})"
                            );
                        }
                        return true;
                    }
                    Err(error) => {
                        crate::wlog!("[carplay-control] attempt: {error}");
                        if probe {
                            return false;
                        }
                    }
                    _ => return false,
                }
            }
            Err(error) if permission.load(Ordering::Acquire) => {
                crate::wlog!("[carplay-control] discovery: {error}");
                if probe {
                    return false;
                }
            }
            _ => return false,
        }
        if !ops.pause(permission) {
            return false;
        }
    }
    false
}

#[cfg(any(test, target_os = "nto"))]
impl<O: ConnectorOps> ConnectorSlot<O> {
    pub fn new(ops: O) -> Self {
        Self {
            ops: std::sync::Arc::new(ops),
            task: None,
            pending: None,
            last_matched_peer: None,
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
                && t.spec.mode == mode
                && t.active.load(std::sync::atomic::Ordering::Acquire)
        }) {
            return;
        }
        self.reset();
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
    pub fn probe_any(&mut self, config: crate::control::Config, peers: Vec<String>, generation: u32) {
        self.request(config, peers, generation, TaskMode::Probe);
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
    /// Cancel only if the current active/pending task belongs to `generation`.
    pub fn reset_if_generation(&mut self, generation: u32) -> bool {
        if self.active_generation() == Some(generation) {
            self.reset();
            true
        } else {
            false
        }
    }
    pub fn reset(&mut self) {
        self.pending = None;
        self.last_matched_peer = None;
        if let Some(task) = &self.task {
            task.active
                .store(false, std::sync::atomic::Ordering::Release);
        }
    }
    /// Retire cancelled work before launching its successor. Never join an
    /// in-flight DNS/TCP operation on the iAP2 timer thread. Every probe that
    /// was not cancelled yields exactly one `ProbeOutcome`.
    pub fn tick(&mut self, now_ms: u64) -> Option<ProbeOutcome> {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, Ordering},
        };
        let mut outcome = None;
        if self.task.as_ref().is_some_and(|t| t.handle.is_finished()) {
            let task = self.task.take().unwrap();
            let joined = task.handle.join().is_ok();
            if task.spec.mode == TaskMode::Probe
                && !task.reported
                && task.active.load(Ordering::Acquire)
            {
                outcome = Some(if joined && task.success.load(Ordering::Acquire) {
                    self.last_matched_peer = task.matched_peer.lock().ok().and_then(|mut m| m.take());
                    ProbeOutcome::Reachable(task.spec.generation)
                } else {
                    self.last_matched_peer = None;
                    ProbeOutcome::Failed(task.spec.generation)
                });
            }
        } else if let Some(task) = self.task.as_mut() {
            if task.spec.mode == TaskMode::Probe
                && !task.reported
                && task.active.load(Ordering::Acquire)
                && now_ms >= task.deadline_ms
            {
                // Overran: withdraw permission so a late success cannot be
                // reported, and fail the attempt once.
                task.active.store(false, Ordering::Release);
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
                    if spec.mode == TaskMode::Probe {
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
            let success = Arc::new(AtomicBool::new(false));
            let complete = success.clone();
            let matched_peer = Arc::new(Mutex::new(None));
            let matched_out = matched_peer.clone();
            let worker = spec.clone();
            let ops = self.ops.clone();
            let handle = std::thread::spawn(move || {
                if run_task(&*ops, &worker, &permission, &matched_out) {
                    complete.store(true, Ordering::Release);
                }
            });
            self.task = Some(Task {
                spec,
                active,
                success,
                matched_peer,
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

#[cfg(target_os = "nto")]
fn connect_cancellable(
    controller: &Controller,
    id: u64,
    version: &str,
    permission: &std::sync::atomic::AtomicBool,
) -> io::Result<u16> {
    use std::sync::atomic::Ordering;
    let mut stream = TcpStream::connect_timeout(&controller.address, Duration::from_secs(2))?;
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
            maps_display_name: "Audi".into(),
        }
    }
    /// Tick with a frozen injected clock until the worker reports. The wall
    /// clock only bounds a broken test; it never decides an outcome.
    pub fn settle(slot: &mut ConnectorSlot<ScriptedOps>, now_ms: u64) -> ProbeOutcome {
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
}
