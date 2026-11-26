//! Passive, zero-TX watcher for client presence on the local `uap0` AP.
//!
//! Never sends radio frames and never invokes `uaputl` ioctls. Watches:
//! 1. Standard QNX/host DHCP lease files (mtime/size changes), and
//! 2. On QNX (`target_os = "nto"`), read-only `getifaddrs()` RX packet count
//!    deltas on `uap0` (catches IPv6-only / cached-lease phones immediately).

use std::path::PathBuf;
use std::time::UNIX_EPOCH;

pub const POLL_INTERVAL_MS: u64 = 3_000;

#[cfg(target_os = "nto")]
const RX_PACKET_DELTA_THRESHOLD: u64 = 25;
#[cfg(target_os = "nto")]
const RX_TRIGGER_COOLDOWN_MS: u64 = 30_000;

const DEFAULT_LEASE_PATHS: &[&str] = &[
    "/ramdisk/dnsmasq.leases",
    "/var/state/dhcp/dhcpd.leases",
    "/var/db/dhcpd.leases",
    "/var/dhcpd.leases",
    "/tmp/dhcpd.leases",
    "/dev/shmem/dhcpd.leases",
    "/tmp/carplay_bt_wake",
];

#[derive(Debug, Default, PartialEq, Eq, Clone)]
struct FileStamp {
    present: bool,
    len: u64,
    mtime_secs: u64,
    mtime_nanos: u32,
}

fn read_stamp(path: &PathBuf) -> FileStamp {
    let Ok(meta) = std::fs::metadata(path) else {
        return FileStamp::default();
    };
    let (mtime_secs, mtime_nanos) = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map_or((0, 0), |d| (d.as_secs(), d.subsec_nanos()));
    FileStamp {
        present: true,
        len: meta.len(),
        mtime_secs,
        mtime_nanos,
    }
}

#[cfg(target_os = "nto")]
fn read_interface_rx_packets(iface_name: &str) -> Option<u64> {
    use std::ffi::{CStr, c_char, c_void};

    #[repr(C)]
    struct IfAddrs {
        ifa_next: *mut IfAddrs,
        ifa_name: *mut c_char,
        ifa_flags: u32,
        ifa_addr: *mut c_void,
        ifa_netmask: *mut c_void,
        ifa_dstaddr: *mut c_void,
        ifa_data: *mut c_void,
    }

    // QNX 6.5 <net/if.h> `struct if_data` (verified against QNX 6.5 sysroot).
    #[repr(C)]
    struct QnxIfData {
        ifi_type: u8,
        ifi_addrlen: u8,
        ifi_hdrlen: u8,
        ifi_link_state: i32,
        ifi_mtu: u64,
        ifi_metric: u64,
        ifi_baudrate: u64,
        ifi_ipackets: u64,
    }

    const AF_LINK: u8 = 18;
    unsafe extern "C" {
        fn getifaddrs(ifap: *mut *mut IfAddrs) -> i32;
        fn freeifaddrs(ifa: *mut IfAddrs);
    }

    let mut head: *mut IfAddrs = std::ptr::null_mut();
    if unsafe { getifaddrs(&mut head) } != 0 || head.is_null() {
        return None;
    }
    let mut found = None;
    let mut cur = head;
    while !cur.is_null() {
        let entry = unsafe { &*cur };
        if !entry.ifa_name.is_null() && !entry.ifa_addr.is_null() && !entry.ifa_data.is_null() {
            if let Ok(name) = unsafe { CStr::from_ptr(entry.ifa_name) }.to_str() {
                if name == iface_name {
                    let sa = unsafe { std::slice::from_raw_parts(entry.ifa_addr as *const u8, 2) };
                    if sa[1] == AF_LINK {
                        let data = unsafe { std::ptr::read_unaligned(entry.ifa_data as *const QnxIfData) };
                        found = Some(data.ifi_ipackets);
                        break;
                    }
                }
            }
        }
        cur = entry.ifa_next;
    }
    unsafe { freeifaddrs(head) };
    found
}

pub struct UapWatcher {
    lease_paths: Vec<PathBuf>,
    stamps: Vec<FileStamp>,
    #[cfg(target_os = "nto")]
    iface_name: String,
    #[cfg(target_os = "nto")]
    last_rx_packets: Option<u64>,
    #[cfg(target_os = "nto")]
    rx_cooldown_until: u64,
    next_poll_ms: u64,
    initialized: bool,
}

impl UapWatcher {
    pub fn from_env() -> Self {
        let lease_paths = match std::env::var("MHI2Q_CP_DHCP_LEASES") {
            Ok(p) if !p.is_empty() => vec![PathBuf::from(p)],
            _ => DEFAULT_LEASE_PATHS.iter().map(PathBuf::from).collect(),
        };
        Self::with_paths(lease_paths)
    }

    pub fn with_paths(lease_paths: Vec<PathBuf>) -> Self {
        let stamps = vec![FileStamp::default(); lease_paths.len()];
        Self {
            lease_paths,
            stamps,
            #[cfg(target_os = "nto")]
            iface_name: if cfg!(feature = "native-api-lab") {
                "ecm0".into()
            } else {
                "uap0".into()
            },
            #[cfg(target_os = "nto")]
            last_rx_packets: None,
            #[cfg(target_os = "nto")]
            rx_cooldown_until: 0,
            next_poll_ms: 0,
            initialized: false,
        }
    }

    /// Silently advance baseline while wireless CarPlay is actively streaming
    /// so its own Wi-Fi packets never trigger DNS-SD multicast probes during
    /// playback or immediately after session teardown.
    pub fn refresh_baseline(&mut self, now_ms: u64) {
        let _ = self.poll(now_ms);
    }

    /// Poll at most once every `POLL_INTERVAL_MS`. Returns `true` when new
    /// client activity is observed on the local AP since the previous baseline.
    /// The first call only records a baseline and never fires spuriously.
    pub fn poll(&mut self, now_ms: u64) -> bool {
        if self.initialized && now_ms < self.next_poll_ms {
            return false;
        }
        self.next_poll_ms = now_ms.saturating_add(POLL_INTERVAL_MS);

        let mut changed = false;
        for (idx, path) in self.lease_paths.iter().enumerate() {
            let stamp = read_stamp(path);
            if self.initialized && stamp.present && stamp != self.stamps[idx] {
                changed = true;
            }
            self.stamps[idx] = stamp;
        }

        #[cfg(target_os = "nto")]
        {
            if let Some(rx) = read_interface_rx_packets(&self.iface_name) {
                if self.initialized && now_ms >= self.rx_cooldown_until {
                    if let Some(prev) = self.last_rx_packets {
                        if rx.saturating_sub(prev) >= RX_PACKET_DELTA_THRESHOLD {
                            changed = true;
                            self.rx_cooldown_until = now_ms.saturating_add(RX_TRIGGER_COOLDOWN_MS);
                        }
                    }
                }
                self.last_rx_packets = Some(rx);
            }
        }

        if !self.initialized {
            self.initialized = true;
            return false;
        }
        changed
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn watcher_records_baseline_then_detects_lease_update() {
        let path = std::env::temp_dir().join(format!("mhi2q-uap-watch-{}.leases", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let mut w = UapWatcher::with_paths(vec![path.clone()]);
        assert!(!w.poll(0));
        assert!(!w.poll(1_000));
        assert!(!w.poll(3_000));

        // Phone joins AP and receives DHCP lease.
        std::fs::write(&path, "lease 172.16.222.10 { hardware ethernet aa:bb:cc:dd:ee:ff; }\n")
            .unwrap();
        // Throttled until next poll window.
        assert!(!w.poll(5_999));
        assert!(w.poll(6_000));
        // Unchanged lease file stays quiet.
        assert!(!w.poll(9_000));
        // Second phone joins AP -> file grows -> triggers again.
        std::fs::write(
            &path,
            "lease 172.16.222.10 { hardware ethernet aa:bb:cc:dd:ee:ff; }\nlease 172.16.222.11 { hardware ethernet 11:22:33:44:55:66; }\n",
        )
        .unwrap();
        assert!(w.poll(12_000));
        let _ = std::fs::remove_file(&path);
    }
}
