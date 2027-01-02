//! TCP settings push client (`127.0.0.1:19811`, Java `CarPlaySettingsServer`).
//!
//! Replaces `/tmp/carplay_settings` and `/tmp/carplay_hfp_active` polling:
//! Java pushes a newline-delimited key=value snapshot terminated by `"---"`
//! immediately on connect and on every MMI settings or HFP call change.
//! Each snapshot updates:
//!   1. `wifi_ie::set_wifi_internet_setting(...)` (in-memory + persistent cache)
//!   2. `SI_SET_POLICY` flags via `PolicySender` -> `ReceiverWorker` -> `libsi_adapter.so`
//!      (which updates `/mnt/persist/carplay/wireless_policy.conf` only on change
//!      and keeps `hfp_call_active` volatile in RAM).

use crate::receiver_control::PolicySender;
use crate::wifi_ie;
use std::io::{BufRead, BufReader};
use std::net::{SocketAddr, TcpStream};
use std::sync::OnceLock;
use std::time::{Duration, Instant};

pub const DEFAULT_ADDR: &str = "127.0.0.1:19811";
const RECONNECT_POLL_MS: u64 = 250;

/// Latches the moment the first settings snapshot arrives from Java
/// `CarPlaySettingsServer` (`127.0.0.1:19811`, started inside
/// `TerminalModeBapCombi.init()` after `DSISmartphoneIntegration` registers).
static HMI_SETTINGS_CONNECTED_AT: OnceLock<Instant> = OnceLock::new();

/// How long ago the first settings snapshot was applied. The bridge loop can
/// start after the settings client connects (and even before `daemon_start`),
/// so the cold-boot gate compares this monotonic `Duration` directly instead of
/// reconstructing a synthetic timestamp from `now_ms`.
#[cfg_attr(not(all(target_os = "nto", not(feature = "native-api-lab"))), allow(dead_code))]
pub fn hmi_connected_age() -> Option<Duration> {
    HMI_SETTINGS_CONNECTED_AT.get().map(Instant::elapsed)
}

pub const SI_POL_WIRELESS: u8 = 0x01;
pub const SI_POL_USB: u8 = 0x02;
pub const SI_POL_AUTO: u8 = 0x04;
pub const SI_POL_HFP_ACTIVE: u8 = 0x08;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SettingsSnapshot {
    pub wireless_carplay: bool,
    pub usb_carplay: bool,
    pub wifi_internet: bool,
    pub auto_connect: bool,
    pub hfp_active: bool,
    /// MMI power standby (absent in older Java snapshots => awake).
    pub standby: bool,
}

impl Default for SettingsSnapshot {
    fn default() -> Self {
        Self {
            wireless_carplay: true,
            usb_carplay: true,
            wifi_internet: false,
            auto_connect: true,
            hfp_active: false,
            standby: false,
        }
    }
}

impl SettingsSnapshot {
    pub fn parse(text: &str) -> Self {
        Self::parse_checked(text).unwrap_or_default()
    }

    /// Parses a settings block, returning `None` if no recognized settings key
    /// was present (so unknown/garbage lines never synthesize defaults or latch
    /// HMI readiness).
    fn parse_checked(text: &str) -> Option<Self> {
        let mut s = Self::default();
        let mut matched = false;
        for line in text.lines() {
            let line = line.trim();
            if let Some(v) = line.strip_prefix("wireless_carplay=") {
                s.wireless_carplay = v.trim() != "0";
                matched = true;
            } else if let Some(v) = line.strip_prefix("usb_carplay=") {
                s.usb_carplay = v.trim() != "0";
                matched = true;
            } else if let Some(v) = line.strip_prefix("wifi_internet=") {
                s.wifi_internet = matches!(v.trim(), "1" | "true" | "on");
                matched = true;
            } else if let Some(v) = line.strip_prefix("auto_connect=") {
                s.auto_connect = v.trim() != "0";
                matched = true;
            } else if let Some(v) = line.strip_prefix("hfp_active=") {
                s.hfp_active = matches!(v.trim(), "1" | "true" | "on");
                matched = true;
            } else if let Some(v) = line.strip_prefix("standby=") {
                s.standby = matches!(v.trim(), "1" | "true" | "on");
                matched = true;
            }
        }
        matched.then_some(s)
    }

    pub fn policy_flags(self) -> u8 {
        let mut flags = 0u8;
        if self.wireless_carplay {
            flags |= SI_POL_WIRELESS;
        }
        if self.usb_carplay {
            flags |= SI_POL_USB;
        }
        if self.auto_connect {
            flags |= SI_POL_AUTO;
        }
        if self.hfp_active {
            flags |= SI_POL_HFP_ACTIVE;
        }
        flags
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
enum SettingsEvent {
    Snapshot(SettingsSnapshot),
    ForgetPeer(String),
    Wake,
}

const MAX_BLOCK_BYTES: usize = 2048;

fn read_snapshots<R: BufRead>(reader: &mut R, mut on_event: impl FnMut(SettingsEvent)) {
    let mut block = String::new();
    let mut line = String::new();
    let mut overflowed = false;
    loop {
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) => break,
            Ok(_) => {
                if line.trim() == "---" {
                    if !overflowed && !block.is_empty() {
                        let mut settings_lines = String::new();
                        for raw in block.lines() {
                            let trimmed = raw.trim();
                            if trimmed.is_empty() {
                                continue;
                            }
                            if let Some(key) = trimmed.strip_prefix("forget_peer=") {
                                let key = key.trim();
                                if !key.is_empty() {
                                    on_event(SettingsEvent::ForgetPeer(key.to_string()));
                                }
                            } else if let Some(reason) = trimmed.strip_prefix("wake=") {
                                if !reason.trim().is_empty() {
                                    on_event(SettingsEvent::Wake);
                                }
                            } else {
                                settings_lines.push_str(trimmed);
                                settings_lines.push('\n');
                            }
                        }
                        if let Some(snap) = SettingsSnapshot::parse_checked(&settings_lines) {
                            on_event(SettingsEvent::Snapshot(snap));
                        }
                    }
                    block.clear();
                    overflowed = false;
                } else if overflowed {
                    // Discard the rest of an overlong block through the next "---" delimiter.
                } else if block.len() + line.len() <= MAX_BLOCK_BYTES {
                    block.push_str(&line);
                } else {
                    block.clear();
                    overflowed = true;
                }
            }
            Err(_) => break,
        }
    }
}

pub fn start(policy: PolicySender) {
    let addr = std::env::var("CP_SETTINGS_ADDR")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| DEFAULT_ADDR.to_string());
    let _ = std::thread::Builder::new()
        .name("settings-client".into())
        .spawn(move || {
            let mut logged_wait = false;
            loop {
                let connected = addr
                    .parse::<SocketAddr>()
                    .ok()
                    .and_then(|sa| TcpStream::connect_timeout(&sa, Duration::from_secs(2)).ok());
                let Some(stream) = connected else {
                    if !logged_wait {
                        crate::wlog!("[settings-client] waiting for Java settings server on {addr}");
                        logged_wait = true;
                    }
                    std::thread::sleep(Duration::from_millis(RECONNECT_POLL_MS));
                    continue;
                };
                let _ = stream.set_nodelay(true);
                let mut reader = BufReader::new(stream);
                let mut got_event = false;
                read_snapshots(&mut reader, |event| {
                    if !got_event {
                        got_event = true;
                        logged_wait = false;
                        crate::wlog!("[settings-client] connected to {addr}");
                    }
                    match event {
                        SettingsEvent::Snapshot(snap) => {
                            wifi_ie::set_wifi_internet_setting(snap.wifi_internet);
                            if policy.set_standby(snap.standby) {
                                crate::wlog!(
                                    "[settings-client] MMI power standby={}",
                                    u8::from(snap.standby)
                                );
                            }
                            policy.set_policy(snap.policy_flags());
                            if HMI_SETTINGS_CONNECTED_AT.set(Instant::now()).is_ok() {
                                crate::wlog!("[settings-client] first HMI settings snapshot applied");
                            }
                        }
                        SettingsEvent::ForgetPeer(key) => {
                            policy.forget_peer(key);
                        }
                        SettingsEvent::Wake => {
                            crate::wlog!("[settings-client] received wireless wake signal");
                            policy.wake();
                        }
                    }
                });
                if got_event {
                    crate::wlog!("[settings-client] disconnected from {addr}; reconnecting");
                } else if !logged_wait {
                    crate::wlog!("[settings-client] waiting for Java settings server on {addr}");
                    logged_wait = true;
                }
                std::thread::sleep(Duration::from_millis(RECONNECT_POLL_MS));
            }
        });
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;
    use std::net::TcpListener;

    #[test]
    fn parses_standby_flag_defaulting_to_awake() {
        assert!(!SettingsSnapshot::parse("wireless_carplay=1\nhfp_active=0\n").standby);
        let asleep = SettingsSnapshot::parse("wireless_carplay=1\nstandby=1\n");
        assert!(asleep.standby);
        // standby never leaks into SI policy bits.
        assert_eq!(asleep.policy_flags(), SettingsSnapshot::parse("wireless_carplay=1\n").policy_flags());
        assert!(!SettingsSnapshot::parse("standby=0\n").standby);
    }

    #[test]
    fn parses_snapshot_and_maps_policy_bits() {
        let snap = SettingsSnapshot::parse(
            "wireless_carplay=1\nusb_carplay=0\nwifi_internet=1\nauto_connect=1\nhfp_active=1\n",
        );
        assert!(snap.wireless_carplay);
        assert!(!snap.usb_carplay);
        assert!(snap.wifi_internet);
        assert!(snap.auto_connect);
        assert!(snap.hfp_active);
        assert_eq!(
            snap.policy_flags(),
            SI_POL_WIRELESS | SI_POL_AUTO | SI_POL_HFP_ACTIVE
        );
    }

    #[test]
    fn streams_multiple_snapshots_over_tcp() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let server = std::thread::spawn(move || {
            let (mut s, _) = listener.accept().unwrap();
            s.write_all(
                b"wireless_carplay=1\nusb_carplay=1\nwifi_internet=0\nauto_connect=1\nhfp_active=0\n---\n\
                  wireless_carplay=0\nusb_carplay=1\nwifi_internet=1\nauto_connect=1\nhfp_active=1\n---\n",
            )
            .unwrap();
        });
        let client = TcpStream::connect(addr).unwrap();
        let mut reader = BufReader::new(client);
        let mut seen = Vec::new();
        let mut forgotten = Vec::new();
        let mut wakes = 0usize;
        read_snapshots(&mut reader, |event| match event {
            SettingsEvent::Snapshot(snap) => seen.push(snap),
            SettingsEvent::ForgetPeer(key) => forgotten.push(key),
            SettingsEvent::Wake => wakes += 1,
        });
        server.join().unwrap();
        assert_eq!(seen.len(), 2);
        assert!(forgotten.is_empty());
        assert_eq!(wakes, 0);
        assert_eq!(
            seen[0].policy_flags(),
            SI_POL_WIRELESS | SI_POL_USB | SI_POL_AUTO
        );
        assert!(!seen[0].wifi_internet);
        assert_eq!(
            seen[1].policy_flags(),
            SI_POL_USB | SI_POL_AUTO | SI_POL_HFP_ACTIVE
        );
        assert!(seen[1].wifi_internet);
    }

    #[test]
    fn forget_peer_event_does_not_emit_default_settings_snapshot() {
        let payload = b"wireless_carplay=1\nwifi_internet=1\n---\n\
                        forget_peer=bt:aa:bb:cc:dd:ee:01\n---\n\
                        forget_peer=bt:aa:bb:cc:dd:ee:02\nwireless_carplay=0\n---\n";
        let mut reader = BufReader::new(&payload[..]);
        let mut seen = Vec::new();
        let mut forgotten = Vec::new();
        let mut wakes = 0usize;
        read_snapshots(&mut reader, |event| match event {
            SettingsEvent::Snapshot(snap) => seen.push(snap),
            SettingsEvent::ForgetPeer(key) => forgotten.push(key),
            SettingsEvent::Wake => wakes += 1,
        });
        assert_eq!(wakes, 0);
        assert_eq!(seen.len(), 2);
        assert!(seen[0].wifi_internet);
        assert!(!seen[1].wireless_carplay);
        assert_eq!(
            forgotten,
            vec![
                "bt:aa:bb:cc:dd:ee:01".to_string(),
                "bt:aa:bb:cc:dd:ee:02".to_string()
            ]
        );
    }

    #[test]
    fn wake_event_does_not_emit_default_settings_snapshot() {
        let payload = b"wireless_carplay=1\nwifi_internet=1\n---\n\
                        wake=power\n---\n\
                        wake=bt\nwireless_carplay=0\n---\n";
        let mut reader = BufReader::new(&payload[..]);
        let mut seen = Vec::new();
        let mut wakes = 0usize;
        read_snapshots(&mut reader, |event| match event {
            SettingsEvent::Snapshot(snap) => seen.push(snap),
            SettingsEvent::ForgetPeer(_) => panic!("unexpected forget"),
            SettingsEvent::Wake => wakes += 1,
        });
        assert_eq!(wakes, 2);
        assert_eq!(seen.len(), 2);
        assert!(seen[0].wireless_carplay);
        assert!(!seen[1].wireless_carplay);
    }

    #[test]
    fn ignores_unknown_only_partial_eof_and_overlong_blocks() {
        let mut payload = String::new();
        // Unknown-key-only block must not synthesize default settings.
        payload.push_str("unknown_key=1\nfoo=bar\n---\n");
        // Overlong block must be discarded completely through its "---" delimiter.
        for i in 0..100 {
            payload.push_str(&format!("pad_{i:03}=0123456789abcdef0123456789abcdef\n"));
        }
        payload.push_str("wireless_carplay=0\n---\n");
        // Subsequent valid block must still parse cleanly.
        payload.push_str("usb_carplay=0\n---\n");
        // Unterminated trailing block at EOF must be ignored.
        payload.push_str("wireless_carplay=1\n");

        let mut reader = BufReader::new(payload.as_bytes());
        let mut seen = Vec::new();
        read_snapshots(&mut reader, |event| match event {
            SettingsEvent::Snapshot(snap) => seen.push(snap),
            other => panic!("unexpected event: {other:?}"),
        });
        assert_eq!(seen.len(), 1);
        assert!(seen[0].wireless_carplay);
        assert!(!seen[0].usb_carplay);
    }

    #[test]
    fn once_lock_latches_first_snapshot_and_keeps_monotonic_age() {
        let latch: OnceLock<Instant> = OnceLock::new();
        assert!(latch.get().is_none());
        let t0 = Instant::now();
        assert!(latch.set(t0).is_ok());
        let t1 = t0 + Duration::from_secs(5);
        // Repeated snapshots must never reset the first latched instant.
        assert!(latch.set(t1).is_err());
        assert_eq!(*latch.get().unwrap(), t0);
    }
}
