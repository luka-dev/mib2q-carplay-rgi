//! Read-only runtime diagnostics for CarPlay Wi-Fi Internet sharing (`wifi_internet=1`).
//! Logs uplink/DHCP file state transitions, incremental `/tmp/dnsmasq.log` lines,
//! `pf`/`route`/`ifconfig` snapshots, and bounded WAN reachability checks to stderr
//! (`/tmp/carplay_wireless.log`) without touching `uaputl` or SD8787 radio ioctls.

use std::io::{Read, Seek, SeekFrom};
use std::path::Path;

pub const DNSMASQ_LOG_PATH: &str = "/tmp/dnsmasq.log";
pub const DNSMASQ_LEASES_PATH: &str = "/tmp/dnsmasq.leases";
pub const DHCP_RESOLV_PATH: &str = "/tmp/dhcp.resolv.conf";
pub const ECM1_RESOLV_PATH: &str = "/tmp/ecm1.resolv.conf";
const DNSMASQ_INITIAL_TAIL_BYTES: u64 = 16 * 1024;
const DNSMASQ_MAX_LINES_PER_POLL: usize = 64;

pub fn diag_enabled(value: Option<&str>) -> bool {
    matches!(
        value.map(|s| s.trim().to_ascii_lowercase()).as_deref(),
        Some("1" | "true" | "yes" | "on")
    )
}

pub fn compact_text(text: &str, max_lines: usize, max_chars: usize) -> String {
    let mut parts = Vec::new();
    for raw in text.lines() {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            continue;
        }
        parts.push(trimmed);
        if parts.len() >= max_lines {
            break;
        }
    }
    if parts.is_empty() {
        return "empty".to_string();
    }
    let mut joined = parts.join(" | ");
    if joined.chars().count() > max_chars {
        joined = joined.chars().take(max_chars).collect();
        joined.push_str("...");
    }
    joined
}

pub fn read_compact_file(path: &Path) -> String {
    match std::fs::read_to_string(path) {
        Ok(text) => compact_text(&text, 6, 220),
        Err(err) if err.kind() == std::io::ErrorKind::NotFound => "-".to_string(),
        Err(err) => format!("err({err})"),
    }
}

pub fn parse_ifconfig_inet(output: &str) -> Option<String> {
    for line in output.lines() {
        let trimmed = line.trim();
        if let Some(rest) = trimmed.strip_prefix("inet ")
            && let Some(ip) = rest.split_whitespace().next()
            && !ip.is_empty()
        {
            return Some(ip.to_string());
        }
    }
    None
}

pub fn parse_ifconfig_summary(output: &str) -> String {
    let mut parts = Vec::new();
    for line in output.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() {
            continue;
        }
        if trimmed.starts_with("flags=")
            || trimmed.starts_with("inet ")
            || trimmed.starts_with("status:")
        {
            parts.push(trimmed);
        }
    }
    if parts.is_empty() {
        compact_text(output, 4, 180)
    } else {
        parts.join("; ")
    }
}

#[derive(Debug, Default)]
pub struct DnsmasqTailer {
    offset: u64,
    partial: String,
    initialized: bool,
}

#[derive(Debug, Default)]
pub struct DnsmasqPoll {
    pub lines: Vec<String>,
    pub dhcp_activity: bool,
}

impl DnsmasqTailer {
    pub fn poll(&mut self, path: &Path) -> DnsmasqPoll {
        let mut out = DnsmasqPoll::default();
        let Ok(mut file) = std::fs::File::open(path) else {
            return out;
        };
        let Ok(meta) = file.metadata() else {
            return out;
        };
        let len = meta.len();
        if len < self.offset {
            self.offset = 0;
            self.partial.clear();
        } else if !self.initialized && len > DNSMASQ_INITIAL_TAIL_BYTES {
            self.offset = len - DNSMASQ_INITIAL_TAIL_BYTES;
        }
        self.initialized = true;
        if len == self.offset {
            return out;
        }
        if file.seek(SeekFrom::Start(self.offset)).is_err() {
            return out;
        }
        let to_read = (len - self.offset).min(32 * 1024) as usize;
        let mut buf = vec![0u8; to_read];
        let Ok(n) = file.read(&mut buf) else {
            return out;
        };
        if n == 0 {
            return out;
        }
        self.offset += n as u64;
        self.partial.push_str(&String::from_utf8_lossy(&buf[..n]));
        if let Some(last_nl) = self.partial.rfind('\n') {
            let complete = self.partial[..last_nl].to_string();
            let remainder = self.partial[last_nl + 1..].to_string();
            self.partial = remainder;
            for raw in complete.lines() {
                let line = raw.trim();
                if line.is_empty() {
                    continue;
                }
                if line.contains("DHCP")
                    || line.contains("dhcp.opts")
                    || line.contains("dhcp2.opts")
                    || line.contains("nameserver")
                {
                    out.dhcp_activity = true;
                }
                if out.lines.len() < DNSMASQ_MAX_LINES_PER_POLL {
                    out.lines.push(line.to_string());
                }
            }
        } else if self.partial.len() > 2048 {
            self.partial.clear();
        }
        out
    }
}

pub fn format_state_line(
    want: bool,
    ie_applied: bool,
    uplink: bool,
    ecm0_up: bool,
    ecm1_up: bool,
    uap0_up: bool,
    dhcp_opts: &str,
    dhcp2_opts: &str,
    ppp: &str,
    ppp2: &str,
    resolv: &str,
    ecm1_resolv: &str,
    leases: &str,
) -> String {
    format!(
        "want={want} ie={} uplink={uplink} ifaces(ecm0={},ecm1={},uap0={}) \
         dhcp_opts=[{dhcp_opts}] dhcp2_opts=[{dhcp2_opts}] \
         ppp=[{ppp}] ppp2=[{ppp2}] resolv=[{resolv}] ecm1_resolv=[{ecm1_resolv}] leases=[{leases}]",
        if ie_applied { "0x8032" } else { "0x8022" },
        if ecm0_up { 1 } else { 0 },
        if ecm1_up { 1 } else { 0 },
        if uap0_up { 1 } else { 0 },
    )
}

#[cfg(target_os = "nto")]
mod qnx {
    use super::*;
    use crate::wifi_ie;
    use std::collections::HashMap;
    use std::ffi::CStr;
    use std::io::{Read, Write};
    use std::net::{TcpStream, ToSocketAddrs};
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::time::{Duration, Instant};

    unsafe extern "C" {
        fn if_nametoindex(ifname: *const std::ffi::c_char) -> u32;
        fn mhi2q_qnx_capture(
            path: *const std::ffi::c_char,
            argv: *const *mut std::ffi::c_char,
            output: *mut std::ffi::c_char,
            capacity: u32,
            incomplete: *mut i32,
        ) -> i32;
    }

    fn iface_present(name: &CStr) -> bool {
        unsafe { if_nametoindex(name.as_ptr()) != 0 }
    }

    fn first_existing(candidates: &[&'static str]) -> Option<&'static str> {
        for &p in candidates {
            if Path::new(p).exists() {
                return Some(p);
            }
        }
        None
    }

    fn capture_raw(binary: &str, args: &[&str]) -> (i32, String) {
        let Ok(bin_c) = std::ffi::CString::new(binary) else {
            return (-22, "invalid binary path".into());
        };
        let mut c_args = Vec::with_capacity(args.len() + 1);
        c_args.push(bin_c.clone());
        for &arg in args {
            let Ok(c) = std::ffi::CString::new(arg) else {
                return (-22, "invalid arg".into());
            };
            c_args.push(c);
        }
        let mut ptrs: Vec<*mut std::ffi::c_char> =
            c_args.iter().map(|s| s.as_ptr() as *mut std::ffi::c_char).collect();
        ptrs.push(std::ptr::null_mut());
        let mut buf = vec![0u8; 4096];
        let mut incomplete = 0i32;
        let rc = unsafe {
            mhi2q_qnx_capture(
                bin_c.as_ptr(),
                ptrs.as_ptr(),
                buf.as_mut_ptr().cast(),
                buf.len() as u32,
                &mut incomplete,
            )
        };
        let nul = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
        let text = String::from_utf8_lossy(&buf[..nul]).into_owned();
        if incomplete != 0 && text.is_empty() {
            (rc, format!("incomplete rc={rc}"))
        } else {
            (rc, text)
        }
    }

    fn collect_live_state() -> String {
        format_state_line(
            wifi_ie::current_wifi_internet_setting(),
            wifi_ie::is_internet_ie_applied(),
            wifi_ie::is_uplink_ready(),
            iface_present(c"ecm0"),
            iface_present(c"ecm1"),
            iface_present(c"uap0"),
            &read_compact_file(Path::new(wifi_ie::CAR_DHCP_OPTS_PATH)),
            &read_compact_file(Path::new(wifi_ie::CAR_DHCP2_OPTS_PATH)),
            &read_compact_file(Path::new(wifi_ie::CAR_PPP_CONNECTED_PATH)),
            &read_compact_file(Path::new(wifi_ie::CAR_PPP2_CONNECTED_PATH)),
            &read_compact_file(Path::new(DHCP_RESOLV_PATH)),
            &read_compact_file(Path::new(ECM1_RESOLV_PATH)),
            &read_compact_file(Path::new(DNSMASQ_LEASES_PATH)),
        )
    }

    fn log_if_changed(last: &mut HashMap<&'static str, String>, key: &'static str, val: String) {
        if last.get(key).is_some_and(|prev| prev == &val) {
            return;
        }
        crate::wlog!("[wifi-net] {key}: {val}");
        last.insert(key, val);
    }

    fn run_kernel_snapshot(
        active: &AtomicBool,
        last: &mut HashMap<&'static str, String>,
    ) -> (Option<String>, Option<String>) {
        if !active.load(Ordering::Acquire) {
            return (None, None);
        }
        if let Some(pfctl) = first_existing(&["/armle/sbin/pfctl", "/sbin/pfctl", "/mnt/app/armle/sbin/pfctl"]) {
            let (rc, out) = capture_raw(pfctl, &["-a", "wlan_data", "-sr"]);
            log_if_changed(
                last,
                "pf_wlan_data",
                format!("rc={rc} {}", compact_text(&out, 16, 480)),
            );
            if !active.load(Ordering::Acquire) {
                return (None, None);
            }
            let (rc_nat, out_nat) = capture_raw(pfctl, &["-sn"]);
            log_if_changed(
                last,
                "pf_nat",
                format!("rc={rc_nat} {}", compact_text(&out_nat, 16, 480)),
            );
        } else {
            log_if_changed(last, "pf_wlan_data", "pfctl binary missing".into());
        }

        if !active.load(Ordering::Acquire) {
            return (None, None);
        }
        if let Some(route) = first_existing(&["/armle/sbin/route", "/sbin/route", "/mnt/app/armle/sbin/route"]) {
            let (rc, out) = capture_raw(route, &["-n", "show"]);
            log_if_changed(
                last,
                "route",
                format!("rc={rc} {}", compact_text(&out, 18, 520)),
            );
        }

        let mut ecm0_ip = None;
        let mut ecm1_ip = None;
        if active.load(Ordering::Acquire)
            && let Some(ifconfig) =
                first_existing(&["/usr/sbin/ifconfig", "/sbin/ifconfig", "/armle/sbin/ifconfig"])
        {
            let mut iface_parts = Vec::new();
            for ifname in ["uap0", "ecm0", "ecm1"] {
                if !active.load(Ordering::Acquire) {
                    return (ecm0_ip, ecm1_ip);
                }
                let (rc, out) = capture_raw(ifconfig, &[ifname]);
                if ifname == "ecm0" && rc == 0 {
                    ecm0_ip = parse_ifconfig_inet(&out);
                } else if ifname == "ecm1" && rc == 0 {
                    ecm1_ip = parse_ifconfig_inet(&out);
                }
                let summary = if rc == 0 {
                    parse_ifconfig_summary(&out)
                } else {
                    format!("rc={rc} {}", compact_text(&out, 2, 80))
                };
                iface_parts.push(format!("{ifname}=[{summary}]"));
            }
            log_if_changed(last, "ifaces", iface_parts.join(" "));
        }
        (ecm0_ip, ecm1_ip)
    }

    fn http_captive_probe() -> String {
        let addr_iter = match ("captive.apple.com", 80u16).to_socket_addrs() {
            Ok(iter) => iter,
            Err(err) => return format!("dns_err={err}"),
        };
        let addrs: Vec<_> = addr_iter.take(3).collect();
        let resolved = addrs
            .iter()
            .map(|a| a.ip().to_string())
            .collect::<Vec<_>>()
            .join(",");
        let Some(&target) = addrs.first() else {
            return "dns_empty".into();
        };
        let timeout = Duration::from_secs(2);
        let mut stream = match TcpStream::connect_timeout(&target, timeout) {
            Ok(s) => s,
            Err(err) => return format!("resolved=[{resolved}] connect_err={err}"),
        };
        let _ = stream.set_read_timeout(Some(timeout));
        let _ = stream.set_write_timeout(Some(timeout));
        if let Err(err) = stream.write_all(
            b"GET /hotspot-detect.html HTTP/1.0\r\nHost: captive.apple.com\r\nConnection: close\r\n\r\n",
        ) {
            return format!("resolved=[{resolved}] write_err={err}");
        }
        let mut buf = [0u8; 256];
        match stream.read(&mut buf) {
            Ok(n) if n > 0 => {
                let head = String::from_utf8_lossy(&buf[..n]);
                let status = head.lines().next().unwrap_or("").trim();
                format!("resolved=[{resolved}] http=[{status}] bytes={n}")
            }
            Ok(_) => format!("resolved=[{resolved}] eof"),
            Err(err) => format!("resolved=[{resolved}] read_err={err}"),
        }
    }

    fn run_wan_probes(active: &AtomicBool, ecm0_ip: Option<&str>, ecm1_ip: Option<&str>) {
        if !active.load(Ordering::Acquire) {
            return;
        }
        crate::wlog!("[wifi-net] http_captive: {}", http_captive_probe());
        if !active.load(Ordering::Acquire) {
            return;
        }
        let Some(ping) = first_existing(&["/armle/usr/bin/ping", "/usr/bin/ping", "/bin/ping"]) else {
            crate::wlog!("[wifi-net] ping_probe: ping binary missing");
            return;
        };
        let (rc_def, out_def) = capture_raw(ping, &["-c", "1", "-w", "2", "1.1.1.1"]);
        crate::wlog!(
            "[wifi-net] ping_default(1.1.1.1): rc={rc_def} {}",
            compact_text(&out_def, 4, 220)
        );
        if let Some(ip) = ecm0_ip {
            if !active.load(Ordering::Acquire) {
                return;
            }
            let (rc, out) = capture_raw(ping, &["-c", "1", "-w", "2", "-I", ip, "1.1.1.1"]);
            crate::wlog!(
                "[wifi-net] ping_src(ecm0={ip}->1.1.1.1): rc={rc} {}",
                compact_text(&out, 4, 220)
            );
        }
        if let Some(ip) = ecm1_ip {
            if !active.load(Ordering::Acquire) {
                return;
            }
            let (rc, out) = capture_raw(ping, &["-c", "1", "-w", "2", "-I", ip, "1.1.1.1"]);
            crate::wlog!(
                "[wifi-net] ping_src(ecm1={ip}->1.1.1.1): rc={rc} {}",
                compact_text(&out, 4, 220)
            );
        }
    }

    pub fn monitor(active: &AtomicBool) {
        if !diag_enabled(std::env::var("CP_NET_DIAG").ok().as_deref()) {
            return;
        }
        let mut last = HashMap::new();
        let mut tailer = DnsmasqTailer::default();
        let mut last_snapshot = Instant::now() - Duration::from_secs(60);
        let mut last_wan_probe = Instant::now() - Duration::from_secs(60);
        let mut snapshots_taken: u32 = 0;
        let mut wan_probes_taken: u32 = 0;
        let mut pending_snapshot = true;
        let mut pending_wan_at: Option<Instant> = None;
        let mut prev_ie = wifi_ie::is_internet_ie_applied();
        let mut cached_ips: (Option<String>, Option<String>) = (None, None);

        while active.load(Ordering::Acquire) {
            let state = collect_live_state();
            if last.get("state").is_none_or(|prev| prev != &state) {
                log_if_changed(&mut last, "state", state);
                pending_snapshot = true;
            }

            let cur_ie = wifi_ie::is_internet_ie_applied();
            if cur_ie != prev_ie {
                prev_ie = cur_ie;
                pending_snapshot = true;
                if cur_ie {
                    pending_wan_at = Some(Instant::now() + Duration::from_secs(5));
                }
            } else if cur_ie && wan_probes_taken == 0 && pending_wan_at.is_none() {
                pending_wan_at = Some(Instant::now() + Duration::from_secs(4));
            }

            let poll = tailer.poll(Path::new(DNSMASQ_LOG_PATH));
            for line in &poll.lines {
                crate::wlog!("[wifi-net] dnsmasq: {line}");
            }
            if poll.dhcp_activity {
                pending_snapshot = true;
                if cur_ie && pending_wan_at.is_none() {
                    pending_wan_at = Some(Instant::now() + Duration::from_secs(2));
                }
            }

            let now = Instant::now();
            if pending_snapshot
                && snapshots_taken < 10
                && now.duration_since(last_snapshot) >= Duration::from_secs(8)
            {
                pending_snapshot = false;
                last_snapshot = now;
                snapshots_taken += 1;
                cached_ips = run_kernel_snapshot(active, &mut last);
            }

            if let Some(due) = pending_wan_at
                && now >= due
                && wan_probes_taken < 4
                && now.duration_since(last_wan_probe) >= Duration::from_secs(20)
            {
                pending_wan_at = None;
                last_wan_probe = now;
                wan_probes_taken += 1;
                if cached_ips.0.is_none() && cached_ips.1.is_none() {
                    cached_ips = run_kernel_snapshot(active, &mut last);
                }
                run_wan_probes(active, cached_ips.0.as_deref(), cached_ips.1.as_deref());
            }

            for _ in 0..2 {
                std::thread::sleep(Duration::from_millis(500));
                if !active.load(Ordering::Acquire) {
                    return;
                }
            }
        }
    }
}

#[cfg(target_os = "nto")]
pub fn monitor_on_qnx(active: &std::sync::atomic::AtomicBool) {
    qnx::monitor(active);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn dnsmasq_tailer_tracks_incremental_reads_and_truncation() {
        let dir = std::env::temp_dir().join(format!("mhi2q-net-diag-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let log = dir.join("dnsmasq.log");

        std::fs::write(
            &log,
            "Jan 1 00:00:07 dnsmasq: read /tmp/dhcp.opts\nJan 1 00:00:26 DHCPACK(uap0) 10.173.189.74 iPhone\n",
        )
        .unwrap();
        let mut tailer = DnsmasqTailer::default();
        let first = tailer.poll(&log);
        assert!(first.dhcp_activity);
        assert_eq!(first.lines.len(), 2);

        let empty = tailer.poll(&log);
        assert!(!empty.dhcp_activity);
        assert!(empty.lines.is_empty());

        std::fs::write(
            &log,
            "Jan 1 00:00:07 dnsmasq: read /tmp/dhcp.opts\nJan 1 00:00:26 DHCPACK(uap0) 10.173.189.74 iPhone\nJan 1 00:00:50 read /tmp/dhcp2.opts\n",
        )
        .unwrap();
        let append = tailer.poll(&log);
        assert!(append.dhcp_activity);
        assert_eq!(append.lines, vec!["Jan 1 00:00:50 read /tmp/dhcp2.opts"]);

        // Log truncated/restarted resets cleanly to offset 0.
        std::fs::write(&log, "Jan 1 00:00:01 restarted\n").unwrap();
        let rotated = tailer.poll(&log);
        assert!(!rotated.dhcp_activity);
        assert_eq!(rotated.lines, vec!["Jan 1 00:00:01 restarted"]);

        std::fs::remove_file(&log).unwrap();
        std::fs::remove_dir(dir).unwrap();
    }

    #[test]
    fn ifconfig_and_compact_formatting() {
        let if_out = "\
ecm1: flags=8843<UP,BROADCAST,RUNNING,SIMPLEX,MULTICAST> mtu 1500
\taddress: 02:50:f3:00:00:01
\tinet 10.12.244.9 netmask 0xfffffffc broadcast 10.12.244.11
";
        assert_eq!(parse_ifconfig_inet(if_out).as_deref(), Some("10.12.244.9"));
        assert!(parse_ifconfig_summary(if_out).contains("inet 10.12.244.9"));
        assert_eq!(compact_text("\n  a \n\n b \n", 5, 100), "a | b");
        assert_eq!(compact_text("", 5, 100), "empty");
        assert!(!diag_enabled(None));
        assert!(!diag_enabled(Some("0")));
        assert!(!diag_enabled(Some("false")));
        assert!(diag_enabled(Some("1")));
        assert!(diag_enabled(Some(" true ")));
        assert!(diag_enabled(Some("on")));
    }
}
