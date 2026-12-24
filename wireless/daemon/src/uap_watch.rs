//! Passive, zero-TX watcher for client presence on the local `uap0` AP.
//!
//! Never sends radio frames and never invokes `uaputl` ioctls. Watches:
//! 1. Standard QNX/host DHCP lease files (mtime/size changes), and
//! 2. On QNX (`target_os = "nto"`), read-only `getifaddrs()` RX packet count
//!    deltas on `uap0` (catches IPv6-only / cached-lease phones immediately).

use std::path::PathBuf;
use std::time::UNIX_EPOCH;

pub const POLL_INTERVAL_MS: u64 = 3_000;
/// Fast poll interval for RAM `/tmp/carplay_bt_wake` and `/tmp/carplay_bt_probe`
/// signal files (cheap `stat` on tmpfs; keeps `UapWatcher` RX-packet window at 3s).
pub const BT_SIGNAL_POLL_INTERVAL_MS: u64 = 500;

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
];

#[derive(Debug, Default, PartialEq, Eq, Clone)]
struct FileStamp {
    present: bool,
    len: u64,
    mtime_secs: u64,
    mtime_nanos: u32,
}

fn read_stamp(path: &std::path::Path) -> FileStamp {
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

pub(crate) struct BtWakeWatcher {
    path: PathBuf,
    stamp: FileStamp,
    last_content: Option<String>,
    next_poll_ms: u64,
}

impl BtWakeWatcher {
    pub fn new(path: PathBuf) -> Self {
        let stamp = read_stamp(&path);
        let last_content = if stamp.present {
            std::fs::read_to_string(&path).ok()
        } else {
            None
        };
        Self {
            stamp,
            last_content,
            path,
            next_poll_ms: 0,
        }
    }

    pub fn poll(&mut self, now_ms: u64) -> Option<BtWake> {
        if now_ms < self.next_poll_ms {
            return None;
        }
        self.next_poll_ms = now_ms.saturating_add(BT_SIGNAL_POLL_INTERVAL_MS);
        let stamp = read_stamp(&self.path);
        let content = if stamp.present {
            std::fs::read_to_string(&self.path).ok()
        } else {
            None
        };
        let wake = stamp.present
            && (self.stamp != stamp || content.as_deref() != self.last_content.as_deref());
        self.stamp = stamp;
        self.last_content = content;
        if !wake {
            return None;
        }

        // Java writes the conventional DSIBluetooth address followed by time and seq.
        let peer = self.last_content.as_deref().and_then(|text| {
            let mut address = crate::wifi_ie::parse_mac(text.split_whitespace().next()?).ok()?;
            address.reverse();
            Some(address)
        });
        Some(BtWake { peer })
    }
}

pub(crate) struct BtWake {
    pub peer: Option<[u8; 6]>,
}

#[cfg(target_os = "nto")]
#[repr(C)]
struct IfAddrs {
    ifa_next: *mut IfAddrs,
    ifa_name: *mut std::ffi::c_char,
    ifa_flags: u32,
    ifa_addr: *mut std::ffi::c_void,
    ifa_netmask: *mut std::ffi::c_void,
    ifa_dstaddr: *mut std::ffi::c_void,
    ifa_data: *mut std::ffi::c_void,
}

#[cfg(target_os = "nto")]
unsafe extern "C" {
    fn getifaddrs(ifap: *mut *mut IfAddrs) -> i32;
    fn freeifaddrs(ifa: *mut IfAddrs);
}

// Verify that the advertised identity belongs to the configured, running AP.
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
pub fn verify_wireless_ap(config: &crate::control::Config) -> std::io::Result<()> {
    use std::ffi::CStr;
    use std::io::{Error, ErrorKind};

    let bt = std::fs::read_to_string("/tmp/carplay_bdaddr")?;
    let bt = crate::wifi_ie::parse_mac(bt.trim_end()).map_err(Error::other)?;
    let device_id = crate::wifi_ie::parse_mac(&config.device_id).map_err(Error::other)?;
    // Marvell SD8787 combo Wi-Fi/BT shares the same MAC for uap0 and HCI Read_BD_ADDR
    // (verified live on MU1316: 2C:DC:AD:56:64:3E), so bt == device_id is valid.
    if bt != config.bt_mac || bt == [0; 6] || bt == [0xff; 6] {
        return Err(Error::new(ErrorKind::InvalidData, "Bluetooth identity differs from the controller; waiting for autoconf refresh"));
    }
    let expected_ip = config.ip_address.parse::<std::net::Ipv4Addr>().map_err(Error::other)?.octets();
    let mut head = std::ptr::null_mut();
    if unsafe { getifaddrs(&mut head) } != 0 {
        return Err(Error::last_os_error());
    }
    let mut mac_matches = false;
    let mut ip_matches = false;
    let mut cur = head;
    while !cur.is_null() {
        let entry = unsafe { &*cur };
        if entry.ifa_flags & 0x41 == 0x41 && !entry.ifa_name.is_null() &&
            !entry.ifa_addr.is_null() &&
            unsafe { CStr::from_ptr(entry.ifa_name) }.to_bytes() == b"uap0"
        {
            // QNX sockaddr begins with sa_len and sa_family. AF_INET stores
            // the network-order address at +4. AF_LINK uses sockaddr_dl.
            let sa = entry.ifa_addr.cast::<u8>();
            let len = usize::from(unsafe { *sa });
            if len >= 8 {
                let bytes = unsafe { std::slice::from_raw_parts(sa, len) };
                match bytes[1] {
                    2 => ip_matches |= bytes[4..8] == expected_ip,
                    18 if bytes[6] == 6 => {
                        let mac = 8 + usize::from(bytes[5]);
                        mac_matches |= bytes.get(mac..mac + 6) == Some(device_id.as_slice());
                    }
                    _ => {}
                }
            }
        }
        cur = entry.ifa_next;
    }
    if !head.is_null() {
        unsafe { freeifaddrs(head) };
    }
    if mac_matches && ip_matches {
        Ok(())
    } else {
        Err(Error::new(ErrorKind::AddrNotAvailable, "uap0 address or Device ID differs from the wireless configuration"))
    }
}

#[cfg(target_os = "nto")]
fn read_interface_rx_packets(iface_name: &str) -> Option<u64> {
    use std::ffi::CStr;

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
    needs_rebaseline: bool,
}

impl UapWatcher {
    pub fn from_env() -> Self {
        let lease_paths = match std::env::var("CP_DHCP_LEASES") {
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
            needs_rebaseline: false,
        }
    }

    /// Mark the baseline stale while RFCOMM/wired/wireless CarPlay is active so
    /// the next idle `poll()` captures a fresh post-session snapshot without
    /// arming an RX cooldown or firing on the ended session's own packets.
    pub fn refresh_baseline(&mut self, _now_ms: u64) {
        self.needs_rebaseline = true;
    }

    /// Poll at most once every `POLL_INTERVAL_MS`. Returns `true` when new
    /// client activity is observed on the local AP since the previous baseline.
    /// The first call (or first call after `refresh_baseline()`) only records a
    /// baseline and never fires spuriously.
    pub fn poll(&mut self, now_ms: u64) -> bool {
        if self.needs_rebaseline {
            self.needs_rebaseline = false;
            self.next_poll_ms = now_ms.saturating_add(POLL_INTERVAL_MS);
            for (idx, path) in self.lease_paths.iter().enumerate() {
                self.stamps[idx] = read_stamp(path);
            }
            #[cfg(target_os = "nto")]
            {
                self.last_rx_packets = read_interface_rx_packets(&self.iface_name);
            }
            self.initialized = true;
            return false;
        }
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
    fn bt_wake_ignores_stale_file_and_reverses_live_dsi_address_once() {
        let path = std::env::temp_dir().join(format!("mhi2q-bt-wake-{}", std::process::id()));
        std::fs::write(&path, "00:01:02:03:04:05 1\n").unwrap();
        let mut watcher = BtWakeWatcher::new(path.clone());
        assert!(watcher.poll(0).is_none());

        std::fs::write(&path, "F8:E2:52:A9:D4:54 1234\n").unwrap();
        assert!(watcher.poll(BT_SIGNAL_POLL_INTERVAL_MS - 1).is_none());
        assert_eq!(watcher.poll(BT_SIGNAL_POLL_INTERVAL_MS).unwrap().peer,
                   Some([0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8]));
        assert!(watcher.poll(2 * BT_SIGNAL_POLL_INTERVAL_MS).is_none());

        // Same-length rewrite with unchanged stamp (simulates QNX 1s RAMFS mtime granularity)
        let saved_stamp = watcher.stamp.clone();
        std::fs::write(&path, "11:22:33:44:55:66 1235\n").unwrap();
        watcher.stamp = read_stamp(&path);
        assert_eq!(watcher.stamp.len, saved_stamp.len);
        assert_eq!(
            watcher.poll(3 * BT_SIGNAL_POLL_INTERVAL_MS).unwrap().peer,
            Some([0x66, 0x55, 0x44, 0x33, 0x22, 0x11])
        );

        std::fs::remove_file(path).unwrap();
        assert!(watcher.poll(4 * BT_SIGNAL_POLL_INTERVAL_MS).is_none());
    }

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
        // Activity during an active session (refresh_baseline) must be absorbed
        // silently on the first post-session poll without triggering or suppressing
        // a genuine subsequent arrival.
        w.refresh_baseline(13_000);
        std::fs::write(
            &path,
            "lease 172.16.222.10 { hardware ethernet aa:bb:cc:dd:ee:ff; }\nlease 172.16.222.11 { hardware ethernet 11:22:33:44:55:66; }\nlease 172.16.222.12 { hardware ethernet 22:33:44:55:66:77; }\n",
        )
        .unwrap();
        assert!(!w.poll(13_100));
        std::fs::write(
            &path,
            "lease 172.16.222.10 { hardware ethernet aa:bb:cc:dd:ee:ff; }\nlease 172.16.222.11 { hardware ethernet 11:22:33:44:55:66; }\nlease 172.16.222.12 { hardware ethernet 22:33:44:55:66:77; }\nlease 172.16.222.13 { hardware ethernet 33:44:55:66:77:88; }\n",
        )
        .unwrap();
        assert!(w.poll(16_100));
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn default_uap_watcher_excludes_bt_wake_file() {
        assert!(
            !DEFAULT_LEASE_PATHS.contains(&"/tmp/carplay_bt_wake"),
            "UapWatcher must not double-watch /tmp/carplay_bt_wake (handled solely by BtWakeWatcher)"
        );
    }
}
