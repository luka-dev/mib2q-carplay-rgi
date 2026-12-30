//! Apple Device IE for the MHI2Q's 2.4 GHz CarPlay access point.
//! The radio configuration and custom-IE installation are separate steps.

pub const IE_MASK_REQUIRED_FRAMES: u16 = 0x12a;

const CONTROL_STOPPED: &str = "wifi control stopped:";

// A marker is acquired before spawning, and removed only after the child
// completes. A timeout, parent crash or failed cleanup keeps subsequent
// daemon generations from issuing another ioctl into an uncertain driver.
#[cfg(any(test, target_os = "nto"))]
struct ControlLease(std::path::PathBuf);

#[cfg(any(test, target_os = "nto"))]
impl ControlLease {
    fn begin(path: &std::path::Path) -> Result<Self, String> {
        use std::io::Write;
        #[cfg(unix)]
        use std::os::unix::fs::OpenOptionsExt;
        let mut options = std::fs::OpenOptions::new();
        options.write(true).create_new(true);
        #[cfg(unix)]
        options.mode(0o600);
        let mut marker = options.open(path).map_err(|error| {
            format!("{CONTROL_STOPPED} cannot acquire {}: {error}; verify HU recovery before removing a pending marker", path.display())
        })?;
        writeln!(
            marker,
            "uaputl pending, daemon pid={}; recover HU before clearing",
            std::process::id()
        )
        .map_err(|error| format!("{CONTROL_STOPPED} cannot write pending marker: {error}"))?;
        Ok(Self(path.to_owned()))
    }

    fn complete(self) -> Result<(), String> {
        std::fs::remove_file(&self.0)
            .map_err(|error| format!("{CONTROL_STOPPED} cannot release pending marker: {error}"))
    }
    // Deliberately no Drop cleanup: unwinding is not proof of ioctl completion.
}

pub const DEFAULT_MONITOR_SECONDS: &str = "0";

/// Stock /eso/telephone/start-ap.sh disables A-MPDU for TID 4..7 (WMM Video/Voice),
/// leaving iPhone AirPlay video (WMM AC_VI, TID 4/5) unaggregated over 2.4 GHz.
/// Enable A-MPDU for TID 4 and 5 while keeping stock TID 0..3 intact, and raise
/// the 802.11n Block Ack window from 16 to 32 frames.
pub const WMM_AGGRPRIOTBL_ARGS: &[&str] = &[
    "-i", "uap0", "aggrpriotbl",
    "2", "255", "0", "255", "1", "255", "3", "255",
    "4", "255", "5", "255", "255", "255", "255", "255",
];
pub const WMM_ADDBAPARA_ARGS: &[&str] = &["-i", "uap0", "addbapara", "65535", "32", "32"];

/// MU1316 uaputl `sys_cfg_tx_power [dBm]` (is_input_valid at 0x1118ac accepts
/// atoi 0..30; the driver/radio clamps readback to the unit's observed limit —
/// 15 dBm on US MU1316, 8 dBm on ER/CN units in collected logs). On units
/// that allow raising above stock 9 dBm, 15 dBm eliminates HU->phone Block/TCP
/// ACK failures. 2.4 GHz EIRP is limited to 20 dBm (ETSI), so the tune is
/// capped at 18 dBm.
pub const TX_POWER_MIN_DBM: u8 = 1;
pub const TX_POWER_MAX_DBM: u8 = 18;
pub const DEFAULT_TX_POWER_DBM: u8 = 18;

/// `CP_WIFI_TX_POWER`: unset or empty defaults to `DEFAULT_TX_POWER_DBM`
/// (firmware clamps to board calibration); `0` or `off` keep the stock power.
pub fn parse_tx_power(value: Option<&str>) -> Result<Option<u8>, String> {
    let value = match value.map(str::trim) {
        None | Some("") => return Ok(Some(DEFAULT_TX_POWER_DBM)),
        Some("0") | Some("off") => return Ok(None),
        Some(value) => value,
    };
    let dbm = value
        .parse::<u8>()
        .map_err(|_| "invalid CP_WIFI_TX_POWER")?;
    if !(TX_POWER_MIN_DBM..=TX_POWER_MAX_DBM).contains(&dbm) {
        return Err(format!(
            "CP_WIFI_TX_POWER must be off or {TX_POWER_MIN_DBM}..{TX_POWER_MAX_DBM} dBm"
        ));
    }
    Ok(Some(dbm))
}

/// uaputl prints `Tx power = %d dBm` for a query.
pub fn parse_tx_power_readback(output: &str) -> Option<i32> {
    output.lines().find_map(|line| {
        line.trim()
            .strip_prefix("Tx power = ")?
            .strip_suffix(" dBm")?
            .trim()
            .parse()
            .ok()
    })
}

/// `uaputl -i uap0 sys_cfg_bss_status` prints `BSS status = started` or `stopped`.
/// Returns `None` when the output does not carry a BSS status line (e.g. QEMU
/// fake stubs), letting callers fail-open instead of stalling.
pub fn parse_bss_started(output: &str) -> Option<bool> {
    output.lines().find_map(|line| {
        let status = line.trim().strip_prefix("BSS status = ")?.trim();
        Some(status.eq_ignore_ascii_case("started"))
    })
}

pub fn parse_monitor_seconds(value: &str) -> Result<u64, String> {
    let seconds = value
        .parse::<u64>()
        .map_err(|_| "invalid IE monitor interval")?;
    if seconds != 0 && !(5..=3600).contains(&seconds) {
        return Err("IE monitor interval must be 0 (disabled) or 5..3600 seconds".into());
    }
    Ok(seconds)
}

pub fn parse_monitor_seconds_or_default(value: Option<&str>) -> Result<u64, String> {
    parse_monitor_seconds(value.unwrap_or(DEFAULT_MONITOR_SECONDS))
}

pub fn wmm_tune_enabled(value: Option<&str>) -> bool {
    !matches!(value, Some("0"))
}

#[cfg(target_os = "nto")]
pub fn monitor_seconds_from_env() -> Result<u64, String> {
    let value = std::env::var("CP_IE_MONITOR_SECONDS").ok();
    parse_monitor_seconds_or_default(value.as_deref())
}

#[cfg(any(test, target_os = "nto"))]
#[derive(Debug, PartialEq, Eq)]
struct CustomIeSlot {
    mask: u16,
    bytes: Vec<u8>,
}

// MU1316 uaputl's sys_cfg_custom_ie query prints each slot with these
// labels; its hexdump_data routine prints two hex digits per byte.
#[cfg(any(test, target_os = "nto"))]
fn parse_custom_ie_slot(output: &str, index: u8) -> Result<CustomIeSlot, String> {
    if !output.contains("Querying custom IE successful") {
        return Err("uaputl did not confirm the custom IE query".into());
    }
    let mut lines = output.lines();
    let label = format!("Index [{index}]");
    while let Some(line) = lines.next() {
        if line.trim() != label {
            continue;
        }
        let mask_line = lines.next().ok_or("custom IE mask missing")?.trim();
        let mask_hex = mask_line
            .strip_prefix("Management Subtype Mask = 0x")
            .ok_or("custom IE mask malformed")?;
        let mask = u16::from_str_radix(mask_hex, 16).map_err(|_| "custom IE mask malformed")?;
        let buffer_line = lines.next().ok_or("custom IE length missing")?.trim();
        let length: usize = buffer_line
            .strip_prefix("IE Buffer: len=")
            .ok_or("custom IE length malformed")?
            .parse()
            .map_err(|_| "custom IE length malformed")?;
        if length > 256 {
            return Err("custom IE length out of range".into());
        }
        let mut bytes = Vec::with_capacity(length);
        while bytes.len() < length {
            let line = lines.next().ok_or("custom IE data truncated")?;
            for token in line.split_whitespace() {
                if token.len() != 2 {
                    return Err("custom IE hex byte malformed".into());
                }
                bytes.push(
                    u8::from_str_radix(token, 16).map_err(|_| "custom IE hex byte malformed")?,
                );
                if bytes.len() > length {
                    return Err("custom IE data exceeds declared length".into());
                }
            }
        }
        return Ok(CustomIeSlot { mask, bytes });
    }
    // The firmware may return only populated TLVs. An absent index in a
    // successful query is therefore an unused slot, not a query failure.
    Ok(CustomIeSlot {
        mask: 0,
        bytes: Vec::new(),
    })
}

#[cfg(any(test, target_os = "nto"))]
fn needs_install(slot: &CustomIeSlot, expected: &[u8]) -> Result<bool, String> {
    needs_install_owned(slot, expected, &[expected])
}

/// Returns `Ok(true)` if the slot is empty, carries another one of our own IE
/// variants (e.g. `InternetAccess` toggled), or has the wrong frame mask;
/// returns `Err` if a foreign IE occupies the configured slot.
#[cfg(any(test, target_os = "nto"))]
fn needs_install_owned(
    slot: &CustomIeSlot,
    expected: &[u8],
    owned_variants: &[&[u8]],
) -> Result<bool, String> {
    if slot.bytes.is_empty() {
        return Ok(true);
    }
    if slot.bytes == expected {
        return Ok(slot.mask != IE_MASK_REQUIRED_FRAMES);
    }
    if owned_variants.iter().any(|v| slot.bytes.as_slice() == *v) {
        return Ok(true);
    }
    Err("configured custom IE slot contains another entry".into())
}

pub fn parse_mac(value: &str) -> Result<[u8; 6], String> {
    let parts: Vec<_> = value.split(':').collect();
    if parts.len() != 6 || parts.iter().any(|part| part.len() != 2) {
        return Err("MAC must contain six two-digit octets".into());
    }
    let mut address = [0u8; 6];
    for (output, part) in address.iter_mut().zip(parts) {
        *output = u8::from_str_radix(part, 16).map_err(|_| "invalid MAC hex digit")?;
    }
    Ok(address)
}

/// `kAppleDeviceIEFlagBit_InternetAccess` (bit 11 = `0x0010` in the 2-byte Flags sub-IE).
pub const FLAG_INTERNET_ACCESS: u8 = 0x10;
/// Persistent mirror of `wifi_internet` on `/mnt/persist/carplay` so cold-boot
/// `uap0` IE installation advertises `0x8032` BEFORE the iPhone associates at
/// `t~12s` (Java HMI connects to push live settings over TCP :19811 around `t~28s`).
pub const WIFI_INTERNET_CACHE_PATH: &str = "/mnt/persist/carplay/wifi_internet";
/// Stock MU1316 `startup.sh` writes `3\n` to `/tmp/dhcp.opts` to strip DHCP
/// Option 3 (Router) until `connectionmanager` runs `modWLANserver.sh 1`.
pub const CAR_DHCP_OPTS_PATH: &str = "/tmp/dhcp.opts";
/// Second `dnsmasq` `dhcp-optsfile`: stock `dhcp-up` writes
/// `6,<DNS1>[,<DNS2>],10.173.189.1\n` here when `ecm1` comes up, and `ecm-down`
/// removes it. While `wifi_internet=1` and the car WAN bearer is NOT yet up,
/// we hold `3\n` here so `modWLANserver.sh 1` deleting `/tmp/dhcp.opts` ~70s
/// before `ecm0`/`ecm1` DHCP finishes cannot expose a dead Option 3 Router to
/// iOS (which would otherwise fail `CaptiveNetworkSupport` and permanently
/// demote the AP from `CarPlayAndInternet` to `CarPlayOnly`).
pub const CAR_DHCP2_OPTS_PATH: &str = "/tmp/dhcp2.opts";
/// Default PID file written by stock `/eso/bin/apps/dnsmasq`.
pub const DNSMASQ_PID_PATH: &str = "/var/run/dnsmasq.pid";
/// Sentinel payload written to `CAR_DHCP2_OPTS_PATH` while guarding Option 3.
/// Distinct from stock `dhcp-up`'s `6,<DNS1>,...,10.173.189.1\n` payload.
const WAN_DHCP_GUARD_CONTENT: &str = "3\n";
/// Created by `/etc/ppp/ip-up` and `/etc/dhcp/dhcp-up` (`ecm0` / `ppp0` / `mlan0`).
pub const CAR_PPP_CONNECTED_PATH: &str = "/tmp/ppp_connected";
/// Created by `/etc/dhcp/dhcp-up` for APN2 (`ecm1` WLAN data bearer).
pub const CAR_PPP2_CONNECTED_PATH: &str = "/tmp/ppp2_connected";
/// Present on bench/D-Link builds that route external internet via `en0`.
pub const CAR_USELOCALNET_PATH: &str = "/eso/hmi/uselocalnet";

/// In-memory live value pushed by `settings_client` over TCP :19811:
/// 0 = not yet received from Java (fall back to persistent cache), 1 = false, 2 = true.
static LIVE_WIFI_INTERNET: std::sync::atomic::AtomicU8 = std::sync::atomic::AtomicU8::new(0);
/// Tracks whether the active `uap0` Device IE currently advertises `0x8032`.
static APPLIED_INTERNET_IE: std::sync::atomic::AtomicBool =
    std::sync::atomic::AtomicBool::new(false);

/// Parse bare `0|1` (or `wifi_internet=0|1`) from the persistent cache file.
pub fn parse_wifi_internet_setting(text: &str) -> Option<bool> {
    let trimmed = text.trim();
    match trimmed {
        "1" | "true" | "on" => return Some(true),
        "0" | "false" | "off" => return Some(false),
        _ => {}
    }
    for line in text.lines() {
        if let Some(rest) = line.trim().strip_prefix("wifi_internet=") {
            return match rest.trim() {
                "1" | "true" | "on" => Some(true),
                "0" | "false" | "off" => Some(false),
                _ => None,
            };
        }
    }
    None
}

pub fn wifi_internet_cache_path() -> std::path::PathBuf {
    std::env::var_os("CP_WIFI_INTERNET_CACHE")
        .filter(|v| !v.is_empty())
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| std::path::PathBuf::from(WIFI_INTERNET_CACHE_PATH))
}

/// Persist `value` into `cache_path` only when the on-disk value differs
/// (zero flash wear on steady boots). Returns `true` iff `cache_path` now holds `value`.
pub fn persist_wifi_internet_cache(value: bool, cache_path: &std::path::Path) -> bool {
    let cached = std::fs::read_to_string(cache_path)
        .ok()
        .and_then(|s| parse_wifi_internet_setting(&s));
    if cached == Some(value) {
        return true;
    }
    if let Some(parent) = cache_path.parent()
        && std::fs::create_dir_all(parent).is_err()
    {
        return false;
    }
    let tmp = cache_path.with_extension("tmp");
    let payload = if value { "1\n" } else { "0\n" };
    std::fs::write(&tmp, payload).is_ok() && std::fs::rename(&tmp, cache_path).is_ok()
}

/// Update the live `wifi_internet` setting received from Java over TCP :19811
/// and mirror it to the persistent cache when changed.
pub fn set_wifi_internet_setting(value: bool) {
    use std::sync::atomic::{AtomicU8, Ordering};
    static LAST_SYNCED: AtomicU8 = AtomicU8::new(0);
    let tag = if value { 2 } else { 1 };
    let prev = LIVE_WIFI_INTERNET.swap(tag, Ordering::AcqRel);
    if LAST_SYNCED.load(Ordering::Relaxed) != tag
        && persist_wifi_internet_cache(value, &wifi_internet_cache_path())
    {
        LAST_SYNCED.store(tag, Ordering::Relaxed);
    }
    #[cfg(target_os = "nto")]
    if prev != tag {
        sync_wan_dhcp_guard_on_qnx();
    }
    #[cfg(not(target_os = "nto"))]
    let _ = prev;
}

pub fn current_wifi_internet_setting_with_cache(
    live_tag: u8,
    cache_path: &std::path::Path,
) -> bool {
    match live_tag {
        2 => return true,
        1 => return false,
        _ => {}
    }
    if let Ok(text) = std::fs::read_to_string(cache_path) {
        if let Some(v) = parse_wifi_internet_setting(&text) {
            return v;
        }
    }
    matches!(
        std::env::var("CP_WIFI_INTERNET").ok().as_deref(),
        Some("1" | "true" | "on")
    )
}

pub fn current_wifi_internet_setting() -> bool {
    use std::sync::atomic::Ordering;
    current_wifi_internet_setting_with_cache(
        LIVE_WIFI_INTERNET.load(Ordering::Acquire),
        &wifi_internet_cache_path(),
    )
}

/// True when `ecm1` is actually brought UP (`IFF_UP`) by `connectionmanager`.
/// ALS6 USB modems always expose both `ecm0` and `ecm1` (`if_nametoindex("ecm1") != 0`),
/// even on EU single-APN physical SIM units where `ecm1` stays `DOWN` (`flags=8802`) and
/// WLAN hotspot NAT runs over `ecm0` (`/tmp/ppp_connected`). On US dual-APN eSIM units,
/// `ecm1` goes `IFF_UP` around t~34s (~9s before `ecm0` DHCP), so checking `IFF_UP`
/// cleanly distinguishes dual-APN eSIM from single-APN SIM without extra forks.
#[cfg(target_os = "nto")]
pub fn is_ecm1_up() -> bool {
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

    unsafe extern "C" {
        fn getifaddrs(ifap: *mut *mut IfAddrs) -> i32;
        fn freeifaddrs(ifa: *mut IfAddrs);
    }

    const IFF_UP: u32 = 0x1;
    let mut head: *mut IfAddrs = std::ptr::null_mut();
    if unsafe { getifaddrs(&mut head) } != 0 || head.is_null() {
        return false;
    }
    let mut up = false;
    let mut cur = head;
    while !cur.is_null() {
        let entry = unsafe { &*cur };
        if !entry.ifa_name.is_null()
            && unsafe { CStr::from_ptr(entry.ifa_name) }.to_bytes() == b"ecm1"
            && (entry.ifa_flags & IFF_UP) != 0
        {
            up = true;
            break;
        }
        cur = entry.ifa_next;
    }
    unsafe { freeifaddrs(head) };
    up
}

#[cfg(not(target_os = "nto"))]
pub fn is_ecm1_up() -> bool {
    false
}

/// True when `path` exists and holds our pre-WAN Option-3 suppression sentinel (`"3"`).
/// Stock `dhcp-up` writes `6,<DNS1>[,<DNS2>],10.173.189.1\n` to `/tmp/dhcp2.opts`,
/// which never matches this check.
pub fn is_wan_dhcp_guard_file(path: &std::path::Path) -> bool {
    std::fs::read_to_string(path)
        .map(|s| s.trim() == "3")
        .unwrap_or(false)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WanDhcpGuardAction {
    NoChange,
    Engaged,
    Released,
}

/// Synchronize the pre-WAN DHCP Option 3 guard at `dhcp2_opts`.
///
/// - When `want_internet && !wan_bearer_ready`: create `dhcp2_opts` with `"3\n"`
///   using `O_CREAT | O_EXCL` so an existing stock `dhcp-up` DNS file (`"6,..."`)
///   is never clobbered, and SIGHUP `dnsmasq`.
/// - When `!want_internet || wan_bearer_ready`: remove `dhcp2_opts` ONLY if it
///   still contains our `"3"` sentinel, and SIGHUP `dnsmasq`.
pub fn sync_wan_dhcp_guard_at(
    want_internet: bool,
    wan_bearer_ready: bool,
    dhcp2_opts: &std::path::Path,
    sighup_dnsmasq: impl FnOnce(),
) -> WanDhcpGuardAction {
    use std::io::Write;

    if want_internet && !wan_bearer_ready {
        match std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(dhcp2_opts)
        {
            Ok(mut file) => {
                if file.write_all(WAN_DHCP_GUARD_CONTENT.as_bytes()).is_ok() {
                    drop(file);
                    sighup_dnsmasq();
                    return WanDhcpGuardAction::Engaged;
                }
                drop(file);
                let _ = std::fs::remove_file(dhcp2_opts);
            }
            Err(err) if err.kind() == std::io::ErrorKind::AlreadyExists => {}
            Err(_) => {}
        }
        return WanDhcpGuardAction::NoChange;
    }

    if is_wan_dhcp_guard_file(dhcp2_opts) && std::fs::remove_file(dhcp2_opts).is_ok() {
        sighup_dnsmasq();
        return WanDhcpGuardAction::Released;
    }
    WanDhcpGuardAction::NoChange
}

/// True when stock MHI2Q has enabled the WLAN router (`!/tmp/dhcp.opts`) and
/// brought up the actual WAN data bearer (`/tmp/ppp2_connected` on active
/// dual-APN `ecm1` cars, `/tmp/ppp_connected` or `/tmp/ppp2_connected` on
/// single-APN cars, or `/eso/hmi/uselocalnet` on bench builds).
/// Ignores our own `/tmp/dhcp2.opts` pre-WAN guard file so the guard knows when
/// to release itself.
pub fn is_wan_bearer_ready_for_dual_ecm(
    dhcp_opts: &std::path::Path,
    ppp1: &std::path::Path,
    ppp2: &std::path::Path,
    uselocalnet: &std::path::Path,
    dual_ecm: bool,
) -> bool {
    if dhcp_opts.exists() {
        return false;
    }
    if dual_ecm {
        ppp2.exists() || uselocalnet.exists()
    } else {
        ppp1.exists() || ppp2.exists() || uselocalnet.exists()
    }
}

/// True when the car has cleared the DHCP Option 3 suppression file
/// (`/tmp/dhcp.opts` removed by `modWLANserver.sh 1`), brought up the WLAN
/// NAT uplink, AND our pre-WAN Option-3 guard at `dhcp2_opts` is no longer active.
pub fn is_uplink_ready_for_dual_ecm_with_guard(
    dhcp_opts: &std::path::Path,
    dhcp2_opts: &std::path::Path,
    ppp1: &std::path::Path,
    ppp2: &std::path::Path,
    uselocalnet: &std::path::Path,
    dual_ecm: bool,
) -> bool {
    is_wan_bearer_ready_for_dual_ecm(dhcp_opts, ppp1, ppp2, uselocalnet, dual_ecm)
        && !is_wan_dhcp_guard_file(dhcp2_opts)
}

/// Stock-path uplink readiness check without an explicit `dhcp2.opts` path.
pub fn is_uplink_ready_for_dual_ecm(
    dhcp_opts: &std::path::Path,
    ppp1: &std::path::Path,
    ppp2: &std::path::Path,
    uselocalnet: &std::path::Path,
    dual_ecm: bool,
) -> bool {
    is_wan_bearer_ready_for_dual_ecm(dhcp_opts, ppp1, ppp2, uselocalnet, dual_ecm)
}

pub fn is_uplink_ready_with_paths(
    dhcp_opts: &std::path::Path,
    ppp1: &std::path::Path,
    ppp2: &std::path::Path,
    uselocalnet: &std::path::Path,
) -> bool {
    is_wan_bearer_ready_for_dual_ecm(dhcp_opts, ppp1, ppp2, uselocalnet, is_ecm1_up())
}

pub fn is_wan_bearer_ready() -> bool {
    is_wan_bearer_ready_for_dual_ecm(
        std::path::Path::new(CAR_DHCP_OPTS_PATH),
        std::path::Path::new(CAR_PPP_CONNECTED_PATH),
        std::path::Path::new(CAR_PPP2_CONNECTED_PATH),
        std::path::Path::new(CAR_USELOCALNET_PATH),
        is_ecm1_up(),
    )
}

pub fn is_uplink_ready() -> bool {
    is_uplink_ready_for_dual_ecm_with_guard(
        std::path::Path::new(CAR_DHCP_OPTS_PATH),
        std::path::Path::new(CAR_DHCP2_OPTS_PATH),
        std::path::Path::new(CAR_PPP_CONNECTED_PATH),
        std::path::Path::new(CAR_PPP2_CONNECTED_PATH),
        std::path::Path::new(CAR_USELOCALNET_PATH),
        is_ecm1_up(),
    )
}

#[cfg(target_os = "nto")]
static WAN_GUARD_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[cfg(target_os = "nto")]
fn reload_dnsmasq_on_qnx() {
    use std::ffi::{CString, c_char};

    unsafe extern "C" {
        fn mhi2q_qnx_sighup_pid(pid: i32) -> i32;
        fn mhi2q_qnx_capture(
            path: *const c_char,
            argv: *const *mut c_char,
            output: *mut c_char,
            capacity: u32,
            incomplete: *mut i32,
        ) -> i32;
    }

    if let Ok(raw) = std::fs::read_to_string(DNSMASQ_PID_PATH)
        && let Ok(pid) = raw.trim().parse::<i32>()
        && pid > 1
    {
        let exe_ok = std::fs::read(format!("/proc/{pid}/exefile"))
            .map(|bytes| String::from_utf8_lossy(&bytes).contains("dnsmasq"))
            .unwrap_or(false);
        if exe_ok && unsafe { mhi2q_qnx_sighup_pid(pid) } == 0 {
            return;
        }
    }

    // Fallback: stock modWLANserver.sh / dhcp-up reload mechanism (does NOT
    // touch ControlLease, which is strictly for SD8787 uaputl ioctls).
    let sh = CString::new("/bin/sh").unwrap();
    let flag = CString::new("-c").unwrap();
    let cmd = CString::new("PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin:$PATH slay -fs SIGHUP dnsmasq")
        .unwrap();
    let argv: [*mut c_char; 4] = [
        sh.as_ptr() as *mut c_char,
        flag.as_ptr() as *mut c_char,
        cmd.as_ptr() as *mut c_char,
        std::ptr::null_mut(),
    ];
    let mut out = [0u8; 256];
    let mut incomplete = 0;
    let rc = unsafe {
        mhi2q_qnx_capture(
            sh.as_ptr(),
            argv.as_ptr(),
            out.as_mut_ptr().cast(),
            out.len() as u32,
            &mut incomplete,
        )
    };
    if rc < 0 {
        crate::wlog!("[wifi-ie] dnsmasq SIGHUP fallback returned rc={rc} (incomplete={incomplete})");
    }
}

/// Keep `/tmp/dhcp2.opts` aligned with `wifi_internet` and real WAN readiness.
/// Safe to call from any thread at any time (serialized via `WAN_GUARD_LOCK`,
/// never runs `uaputl` ioctls).
#[cfg(target_os = "nto")]
pub fn sync_wan_dhcp_guard_on_qnx() -> WanDhcpGuardAction {
    let _guard = WAN_GUARD_LOCK
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    let want_internet = current_wifi_internet_setting();
    let wan_ready = is_wan_bearer_ready();
    let action = sync_wan_dhcp_guard_at(
        want_internet,
        wan_ready,
        std::path::Path::new(CAR_DHCP2_OPTS_PATH),
        reload_dnsmasq_on_qnx,
    );
    match action {
        WanDhcpGuardAction::Engaged => {
            crate::wlog!(
                "[wifi-ie] engaged pre-WAN DHCP Option 3 guard (/tmp/dhcp2.opts=3) until car SIM uplink is ready"
            );
        }
        WanDhcpGuardAction::Released => {
            crate::wlog!(
                "[wifi-ie] released pre-WAN DHCP Option 3 guard (wifi_internet={}, wan_ready={})",
                want_internet as u8,
                wan_ready as u8
            );
        }
        WanDhcpGuardAction::NoChange => {}
    }
    action
}

/// Remove our pre-WAN Option-3 guard on clean shutdown without touching
/// stock `dhcp-up`'s DNS options file (`6,...`).
#[cfg(target_os = "nto")]
pub fn release_wan_dhcp_guard_on_qnx() {
    let _guard = WAN_GUARD_LOCK
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    let action = sync_wan_dhcp_guard_at(
        false,
        true,
        std::path::Path::new(CAR_DHCP2_OPTS_PATH),
        reload_dnsmasq_on_qnx,
    );
    if action == WanDhcpGuardAction::Released {
        crate::wlog!("[wifi-ie] released pre-WAN DHCP Option 3 guard on shutdown");
    }
}

pub fn effective_wifi_internet_with_uplink(want_internet: bool, uplink_ready: bool) -> bool {
    want_internet && uplink_ready
}

/// Effective `InternetAccess` IE bit: requires both user setting `wifi_internet=1`
/// and an active car WAN uplink + DHCP router (`is_uplink_ready()`).
pub fn effective_wifi_internet_setting() -> bool {
    effective_wifi_internet_with_uplink(current_wifi_internet_setting(), is_uplink_ready())
}

pub fn is_internet_ie_applied() -> bool {
    APPLIED_INTERNET_IE.load(std::sync::atomic::Ordering::Acquire)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum InternetIeUpdateDecision {
    Skip,
    DeferWhileStreaming,
    Apply,
}

/// Decide whether the monitor tick should execute a `uaputl` custom-IE check/update
/// (and `sta_deauth` on `false -> true`). Never touch `uaputl` or deauth stations
/// while `media_active_now == true` so an active CarPlay session is never torn down
/// mid-stream and SD8787 never receives radio-control ioctls during live media.
pub fn decide_internet_ie_update(
    setting_changed: bool,
    periodic_due: bool,
    media_active_now: bool,
    ticks: u64,
    internet_next_retry_tick: u64,
) -> InternetIeUpdateDecision {
    if !setting_changed && !periodic_due {
        return InternetIeUpdateDecision::Skip;
    }
    if media_active_now {
        return if setting_changed {
            InternetIeUpdateDecision::DeferWhileStreaming
        } else {
            InternetIeUpdateDecision::Skip
        };
    }
    if setting_changed && !periodic_due && ticks < internet_next_retry_tick {
        return InternetIeUpdateDecision::Skip;
    }
    InternetIeUpdateDecision::Apply
}

/// Parse `MAC Address: xx:xx:xx:xx:xx:xx` lines from `uaputl -i uap0 sta_list`.
pub fn parse_sta_macs(sta_list_output: &str) -> Vec<String> {
    let mut macs = Vec::new();
    for line in sta_list_output.lines() {
        if let Some((_, raw)) = line.split_once("MAC Address:") {
            let trimmed = raw.trim();
            if parse_mac(trimmed).is_ok() {
                macs.push(trimmed.to_string());
            }
        }
    }
    macs
}

#[cfg(target_os = "nto")]
fn deauth_connected_clients_on_qnx(binary: &str) -> Result<(), String> {
    let output = match run_uaputl_command(binary, &["-i", "uap0", "sta_list"]) {
        Ok(out) => out,
        Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
        Err(error) => {
            crate::wlog!("[wifi-ie] sta_list query skipped: {error}");
            return Ok(());
        }
    };
    let macs = parse_sta_macs(&output);
    if macs.is_empty() {
        return Ok(());
    }
    let mut deauthed_any = false;
    for mac in &macs {
        match run_uaputl_command(binary, &["-i", "uap0", "sta_deauth", mac]) {
            Ok(_) => {
                deauthed_any = true;
                crate::wlog!(
                    "[wifi-ie] deauth {mac} after car WAN uplink became active so iPhone refreshes DHCP Option 3"
                );
            }
            Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
            Err(error) => crate::wlog!("[wifi-ie] sta_deauth {mac} skipped: {error}"),
        }
    }
    if deauthed_any {
        // Because the pre-WAN guard kept the prior lease routerless, iOS IPConfiguration
        // cannot reuse it via DNAv4 ARP-router detection and always runs fresh DHCP on
        // link-up. A single clean deauth + brief settle avoids kicking the iPhone a second
        // time mid-captive-probe or triggering wifid rapid-deauth backoff.
        std::thread::sleep(std::time::Duration::from_millis(500));
    }
    Ok(())
}

/// Flags: AirPlay bit 0 (`0x8000`), Wireless CarPlay bit 10 (`0x0020`),
/// 2.4 GHz bit 14 (`0x0002`), and optional `InternetAccess` bit 11 (`0x0010`).
/// The 5 GHz bit stays clear because this AP is 2.4 GHz only.
pub fn device_ie_with_internet(bt_mac: [u8; 6], device_id: [u8; 6], internet: bool) -> Vec<u8> {
    let flags_lo: u8 = 0x22 | if internet { FLAG_INTERNET_ACCESS } else { 0 };
    let mut bytes = vec![
        0xdd, 0, // vendor-specific IE + payload length
        0x00, 0xa0, 0x40, 0x00, // Apple OUI + Device IE subtype
        0x00, 0x02, 0x80, flags_lo, // Flags sub-IE
        0x06, 0x06, // Bluetooth MAC sub-IE
    ];
    bytes.extend_from_slice(&bt_mac);
    bytes.extend_from_slice(&[0x07, 0x06]); // stable Device ID sub-IE
    bytes.extend_from_slice(&device_id);
    bytes[1] = (bytes.len() - 2) as u8;
    bytes
}

/// Default Apple Device IE (`InternetAccess` clear so iOS keeps internet on cellular).
pub fn device_ie(bt_mac: [u8; 6], device_id: [u8; 6]) -> Vec<u8> {
    device_ie_with_internet(bt_mac, device_id, false)
}

pub fn uaputl_args(index: u8, ie: &[u8]) -> Result<Vec<String>, String> {
    // The firmware's own help documents indices 0..3. The unit reported
    // additional empty slots, but those should be verified before use.
    if index > 3 {
        return Err("uaputl index must be 0..3".into());
    }
    if ie.len() < 2 || ie[0] != 0xdd || ie[1] as usize != ie.len() - 2 {
        return Err("invalid vendor IE length".into());
    }
    let hex = ie
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect::<String>();
    Ok(vec![
        "-i".into(),
        "uap0".into(),
        "sys_cfg_custom_ie".into(),
        index.to_string(),
        format!("0x{IE_MASK_REQUIRED_FRAMES:x}"),
        format!("0x{hex}"),
    ])
}

#[cfg(target_os = "nto")]
pub struct WifiIeConfig {
    pub index: u8,
    pub binary: String,
}

#[cfg(target_os = "nto")]
impl WifiIeConfig {
    pub fn from_env() -> Result<Self, String> {
        let index = std::env::var("CP_IE_INDEX")
            .map_err(|_| "missing CP_IE_INDEX (must name a verified free slot)")?
            .parse::<u8>()
            .map_err(|_| "invalid CP_IE_INDEX")?;
        if index > 3 {
            return Err("uaputl index must be 0..3".into());
        }
        let binary = std::env::var("CP_UAPUTL")
            .unwrap_or_else(|_| "/mnt/app/armle/sbin/uaputl".into());
        Ok(Self { index, binary })
    }
}

#[cfg(target_os = "nto")]
fn tune_wmm_on_qnx(binary: &str) -> Result<(), String> {
    let toggle = std::env::var("CP_WIFI_WMM_TUNE").ok();
    if !wmm_tune_enabled(toggle.as_deref()) {
        return Ok(());
    }
    for (label, args) in [
        ("aggrpriotbl", WMM_AGGRPRIOTBL_ARGS),
        ("addbapara", WMM_ADDBAPARA_ARGS),
    ] {
        match run_uaputl_command(binary, args) {
            Ok(_) => crate::wlog!("[wifi-ie] WMM {label} applied"),
            Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
            Err(error) => crate::wlog!("[wifi-ie] WMM {label} skipped: {error}"),
        }
    }
    Ok(())
}

/// Host-testable cache for observed TX power readback caps (#205).
/// Requires 2 consecutive clamped readbacks at the same value before suppressing
/// redundant `uaputl sys_cfg_tx_power` writes (so a single transient ConMan
/// overwrite never latches), expires after `TX_POWER_CAP_TTL_SECS` to revalidate,
/// clears immediately if a higher value is observed, and resets on radio/BSS stop.
const TX_POWER_CAP_TTL_SECS: u64 = 600;
const TX_POWER_CAP_CONFIRM_HITS: u8 = 2;

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
struct TxPowerCapCache {
    candidate_dbm: Option<i32>,
    consecutive_hits: u8,
    confirmed_cap_dbm: Option<i32>,
    confirmed_at_s: u64,
}

impl TxPowerCapCache {
    fn invalidate(&mut self) {
        *self = Self::default();
    }

    fn should_skip_write(&mut self, before: i32, wanted: u8, now_s: u64) -> bool {
        if let Some(cap) = self.confirmed_cap_dbm {
            if before > cap {
                self.invalidate();
                return false;
            }
            if now_s.saturating_sub(self.confirmed_at_s) >= TX_POWER_CAP_TTL_SECS {
                self.confirmed_cap_dbm = None;
                self.consecutive_hits = 0;
                return false;
            }
            return before == cap && i32::from(wanted) > cap;
        }
        false
    }

    /// Record a post-write readback (`after`) for `wanted` at `now_s`.
    /// Returns true if `after` was clamped below `wanted`.
    fn record_readback(&mut self, after: i32, wanted: u8, now_s: u64) -> bool {
        if after <= 0 || after >= i32::from(wanted) {
            self.invalidate();
            return false;
        }
        if let Some(cap) = self.confirmed_cap_dbm {
            if after > cap {
                self.invalidate();
            }
        }
        if self.candidate_dbm == Some(after) {
            self.consecutive_hits = self.consecutive_hits.saturating_add(1);
        } else {
            self.candidate_dbm = Some(after);
            self.consecutive_hits = 1;
            self.confirmed_cap_dbm = None;
        }
        if self.consecutive_hits >= TX_POWER_CAP_CONFIRM_HITS {
            self.confirmed_cap_dbm = Some(after);
            self.confirmed_at_s = now_s;
        }
        true
    }
}

#[cfg(target_os = "nto")]
fn tx_power_cap_cache() -> &'static std::sync::Mutex<TxPowerCapCache> {
    static CACHE: std::sync::OnceLock<std::sync::Mutex<TxPowerCapCache>> =
        std::sync::OnceLock::new();
    CACHE.get_or_init(|| std::sync::Mutex::new(TxPowerCapCache::default()))
}

#[cfg(target_os = "nto")]
fn tx_power_now_s() -> u64 {
    static ORIGIN: std::sync::OnceLock<std::time::Instant> = std::sync::OnceLock::new();
    ORIGIN.get_or_init(std::time::Instant::now).elapsed().as_secs()
}

#[cfg(target_os = "nto")]
fn invalidate_tx_power_cap_cache() {
    if let Ok(mut guard) = tx_power_cap_cache().lock() {
        guard.invalidate();
    }
}

/// Opt-in TX power step. Any query/set/readback failure is logged and skipped;
/// only a stopped control lease propagates.
#[cfg(target_os = "nto")]
fn tune_tx_power_on_qnx(binary: &str) -> Result<(), String> {
    let wanted = match parse_tx_power(std::env::var("CP_WIFI_TX_POWER").ok().as_deref()) {
        Ok(Some(dbm)) => dbm,
        Ok(None) => return Ok(()),
        Err(error) => {
            crate::wlog!("[wifi-ie] TX power skipped: {error}");
            return Ok(());
        }
    };
    let query = |label: &str| match run_uaputl_command(binary, &["-i", "uap0", "sys_cfg_tx_power"]) {
        Ok(out) => Ok(parse_tx_power_readback(&out)),
        Err(error) if error.starts_with(CONTROL_STOPPED) => Err(error),
        Err(error) => {
            crate::wlog!("[wifi-ie] TX power {label} query failed: {error}");
            Ok(None)
        }
    };
    let Some(before) = query("current")? else {
        crate::wlog!("[wifi-ie] TX power skipped: current value unreadable");
        return Ok(());
    };
    if before == i32::from(wanted) {
        invalidate_tx_power_cap_cache();
        crate::wlog!("[wifi-ie] TX power already {wanted} dBm");
        return Ok(());
    }
    let now_s = tx_power_now_s();
    if let Ok(mut cache) = tx_power_cap_cache().lock() {
        if cache.should_skip_write(before, wanted, now_s) {
            return Ok(());
        }
    }
    let arg = wanted.to_string();
    match run_uaputl_command(binary, &["-i", "uap0", "sys_cfg_tx_power", &arg]) {
        Ok(out) if out.contains("Tx power setting successful") => {}
        Ok(out) => {
            crate::wlog!("[wifi-ie] TX power {wanted} dBm rejected: {}", out.trim());
            return Ok(());
        }
        Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
        Err(error) => {
            crate::wlog!("[wifi-ie] TX power skipped: {error}");
            return Ok(());
        }
    }
    match query("readback")? {
        Some(after) => {
            let clamped = tx_power_cap_cache()
                .lock()
                .map(|mut c| c.record_readback(after, wanted, now_s))
                .unwrap_or(after < i32::from(wanted));
            if clamped {
                crate::wlog!(
                    "[wifi-ie] TX power {before} -> {after} dBm (observed readback cap; requested {wanted} dBm)"
                );
            } else {
                crate::wlog!("[wifi-ie] TX power {before} -> {after} dBm (requested {wanted})");
            }
        }
        None => crate::wlog!("[wifi-ie] TX power set to {wanted} dBm, readback unavailable"),
    }
    Ok(())
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum BssStatus {
    Started,
    Stopped,
    /// Utility succeeded but did not emit a `BSS status = ...` line (e.g. QEMU stub).
    Unsupported,
    /// Non-fatal command error (transient driver/EIO): preserve last known state and retry.
    TransientError(String),
}

pub(crate) fn classify_bss_query(result: Result<String, String>) -> Result<BssStatus, String> {
    match result {
        Ok(out) => Ok(match parse_bss_started(&out) {
            Some(true) => BssStatus::Started,
            Some(false) => BssStatus::Stopped,
            None => BssStatus::Unsupported,
        }),
        Err(error) if error.starts_with(CONTROL_STOPPED) => Err(error),
        Err(error) => Ok(BssStatus::TransientError(error)),
    }
}

/// Back off completed but failed commands. A hung command takes the separate
/// CONTROL_STOPPED path and must never be retried on a timer.
#[cfg(any(test, target_os = "nto"))]
#[derive(Default)]
struct RadioBackoff {
    retry_tick: u64,
    delay_secs: u64,
}

#[cfg(any(test, target_os = "nto"))]
impl RadioBackoff {
    fn pending(&self) -> bool {
        self.delay_secs != 0
    }

    fn waiting(&self, ticks: u64, media_active: bool) -> bool {
        self.pending() && (media_active || ticks < self.retry_tick)
    }

    fn defer(&mut self, ticks: u64, reason: &str) {
        self.delay_secs = (self.delay_secs * 2).clamp(30, 300);
        // Monitor ticks are 500 ms. Time spent inside a command only extends the pause.
        self.retry_tick = ticks.saturating_add(self.delay_secs * 2);
        crate::wlog!(
            "[wifi-ie] {reason}; allowing reconnect, next idle BSS check in {}s",
            self.delay_secs
        );
    }
}

/// Periodic post-start `sys_cfg_bss_status` polling is strictly opt-in (`CP_BSS_MONITOR=1`):
/// Marvell SD8787 (`devnp-mrvl_wlan`) wedges `HostCmd 0x00b0` (`ETIMEDOUT` -> `io-pkt` deadlock)
/// when management ioctls are issued repeatedly during active AirPlay streaming.
pub(crate) fn bss_stop_monitor_enabled(value: Option<&str>) -> bool {
    matches!(value.map(str::trim), Some("1" | "true" | "on"))
}

/// Park `mlan0` (`ifconfig mlan0 down`) while Wireless CarPlay is streaming
/// so `wpa_supplicant` / ConMan cannot run off-channel 2.4 GHz client scans or
/// station traffic on the shared Marvell SD8787 radio while `uap0` serves CarPlay.
/// Enabled by default; opt out via `CP_PARK_MLAN0=0`.
pub fn mlan_park_enabled(value: Option<&str>) -> bool {
    !matches!(
        value.map(|v| v.trim().to_ascii_lowercase()).as_deref(),
        Some("0" | "false" | "off" | "no")
    )
}

/// RAM marker tracking whether this daemon parked `mlan0` via `ifconfig down`.
/// Survives daemon restarts/crashes and standby-exit cleanups so a subsequent
/// monitor generation always restores `mlan0` once idle, while clearing on reboot.
pub const MLAN0_PARKED_MARKER_PATH: &str = "/tmp/carplay_mlan0_parked";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MlanStatus {
    /// Interface is administratively down (`IFF_UP` absent).
    Down,
    /// Interface is administratively up (`IFF_UP` set).
    Up,
    /// Output missing `mlan0:` header or `<...>` flags (fail-closed).
    Unknown,
}

/// Classify `ifconfig mlan0` output from QNX `io-pkt` / `devnp-mrvl_wlan`.
/// Only checks the exact `UP` token in the `mlan0:` flags header; fails closed
/// to `Unknown` on missing header or error output.
pub fn parse_mlan0_ifconfig(output: &str) -> MlanStatus {
    let mut lines = output.lines();
    // Skip any leading blank or stray stderr lines ahead of the mlan0 stanza.
    let Some(header) = lines.find(|l| l.trim_start().starts_with("mlan0:")) else {
        return MlanStatus::Unknown;
    };
    let Some(rest) = header.trim_start().strip_prefix("mlan0:") else {
        return MlanStatus::Unknown;
    };
    let Some(open) = rest.find('<') else {
        return MlanStatus::Unknown;
    };
    let Some(close_rel) = rest[open + 1..].find('>') else {
        return MlanStatus::Unknown;
    };
    let flags = &rest[open + 1..open + 1 + close_rel];
    if flags.split(',').any(|tok| tok.trim() == "UP") {
        MlanStatus::Up
    } else {
        MlanStatus::Down
    }
}

/// True only when `ifconfig mlan0` error text confirms the interface itself
/// does not exist (e.g. `devnp-mrvl_wlan` detached).
pub fn is_mlan0_absent_error(output: &str) -> bool {
    let lower = output.to_ascii_lowercase();
    lower.contains("no such device")
        || lower.contains("does not exist")
        || lower.contains("enxio")
}

const MLAN_PARK_SETTLE_TICKS: u64 = 2; // 1.0 s (500 ms ticks)
const MLAN_RESTORE_SETTLE_TICKS: u64 = 12; // 6.0 s (avoids flap across brief reconnects)

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum MlanParkAction {
    None,
    ParkIfUp,
    RestoreIfDown,
}

/// Edge-triggered controller that parks `mlan0` once per wireless CarPlay
/// streaming session (only when `uap0` is steady and not in standby) and restores
/// it whenever media is idle and `uap0` is steady. Never forgets a pending park
/// across transient errors, retries restore with bounded backoff, and honors a
/// persisted `/tmp` marker across daemon restarts or standby exits.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct MlanParkController {
    enabled: bool,
    disabled_on_error: bool,
    parked_by_us: bool,
    session_handled: bool,
    recheck_after_reset: bool,
    media_up_ticks: u64,
    media_down_ticks: u64,
    restore_backoff_ticks: u64,
    restore_failures: u8,
}

impl MlanParkController {
    pub(crate) fn new(enabled: bool, persisted_parked: bool) -> Self {
        Self {
            enabled,
            disabled_on_error: false,
            parked_by_us: persisted_parked,
            session_handled: false,
            recheck_after_reset: false,
            media_up_ticks: 0,
            media_down_ticks: 0,
            restore_backoff_ticks: 0,
            restore_failures: 0,
        }
    }

    /// Called when `PassiveUapWatcher` observes a `uap0`/driver reset or
    /// standby wake that may have recreated `mlan0` in the `UP` state.
    pub(crate) fn on_uap_reset(&mut self) {
        self.session_handled = false;
        self.media_up_ticks = 0;
        if self.parked_by_us {
            self.recheck_after_reset = true;
        }
    }

    pub(crate) fn step(
        &mut self,
        media_active: bool,
        standby: bool,
        park_quiet: bool,
        restore_quiet: bool,
    ) -> MlanParkAction {
        if self.disabled_on_error {
            return MlanParkAction::None;
        }
        if standby {
            self.media_up_ticks = 0;
            self.media_down_ticks = 0;
            if !media_active {
                self.session_handled = false;
            }
            return MlanParkAction::None;
        }
        if media_active {
            self.media_down_ticks = 0;
            self.restore_backoff_ticks = 0;
            if !self.enabled
                || self.session_handled
                || (self.parked_by_us && !self.recheck_after_reset)
                || !park_quiet
            {
                self.media_up_ticks = 0;
                return MlanParkAction::None;
            }
            self.media_up_ticks = self.media_up_ticks.saturating_add(1);
            if self.media_up_ticks >= MLAN_PARK_SETTLE_TICKS {
                self.media_up_ticks = 0;
                self.session_handled = true;
                return MlanParkAction::ParkIfUp;
            }
            return MlanParkAction::None;
        }
        self.media_up_ticks = 0;
        self.session_handled = false;
        // A short idle interval during wake does not establish mlan0's state.
        // Keep the recheck until inspection completes or we restore the interface.
        // Even if `enabled` was later turned off, restore any persisted park.
        if !self.parked_by_us || !restore_quiet {
            self.media_down_ticks = 0;
            return MlanParkAction::None;
        }
        let required_ticks = if self.restore_backoff_ticks > 0 {
            self.restore_backoff_ticks
        } else {
            MLAN_RESTORE_SETTLE_TICKS
        };
        self.media_down_ticks = self.media_down_ticks.saturating_add(1);
        if self.media_down_ticks >= required_ticks {
            self.media_down_ticks = 0;
            return MlanParkAction::RestoreIfDown;
        }
        MlanParkAction::None
    }

    pub(crate) fn abort_park(&mut self) {
        self.session_handled = false;
    }

    pub(crate) fn is_parked(&self) -> bool {
        self.parked_by_us
    }

    pub(crate) fn on_park_result(&mut self, parked: bool, timed_out: bool) {
        // abort_park has no result and must leave a pending wake check armed.
        self.recheck_after_reset = false;
        if timed_out {
            self.disabled_on_error = true;
            return;
        }
        if parked {
            self.parked_by_us = true;
            self.restore_failures = 0;
            self.restore_backoff_ticks = 0;
        }
    }

    /// Record a restore attempt outcome. Uncertain failures never clear
    /// `parked_by_us`; they schedule bounded backoff (5 s -> 15 s -> 30 s).
    pub(crate) fn on_restore_result(&mut self, confirmed_done: bool, timed_out: bool) {
        if timed_out {
            self.disabled_on_error = true;
            return;
        }
        if confirmed_done {
            self.parked_by_us = false;
            self.recheck_after_reset = false;
            self.restore_failures = 0;
            self.restore_backoff_ticks = 0;
            return;
        }
        self.restore_failures = self.restore_failures.saturating_add(1);
        self.restore_backoff_ticks = match self.restore_failures {
            1 => 10, // 5 s
            2 => 30, // 15 s
            _ => 60, // 30 s cap
        };
    }

    pub(crate) fn should_restore_on_shutdown(&self, standby: bool) -> bool {
        !self.disabled_on_error && self.parked_by_us && !standby
    }
}

#[cfg(target_os = "nto")]
fn find_ifconfig_on_qnx() -> Option<&'static str> {
    for path in [
        "/usr/sbin/ifconfig",
        "/sbin/ifconfig",
        "/armle/sbin/ifconfig",
        "/proc/boot/ifconfig",
    ] {
        if std::path::Path::new(path).exists() {
            return Some(path);
        }
    }
    None
}

#[cfg(target_os = "nto")]
fn mlan0_iface_present_on_qnx() -> bool {
    unsafe extern "C" {
        fn if_nametoindex(ifname: *const std::ffi::c_char) -> u32;
    }
    // SAFETY: static NUL-terminated ASCII interface name.
    unsafe { if_nametoindex(c"mlan0".as_ptr()) != 0 }
}

#[cfg(target_os = "nto")]
fn run_ifconfig_on_qnx(ifconfig: &str, args: &[&str]) -> Result<(i32, String), String> {
    use std::ffi::{CString, c_char};

    unsafe extern "C" {
        fn mhi2q_qnx_capture(
            path: *const c_char,
            argv: *const *mut c_char,
            output: *mut c_char,
            capacity: u32,
            incomplete: *mut i32,
        ) -> i32;
    }
    let path = CString::new(ifconfig).map_err(|_| "ifconfig path contains NUL")?;
    let mut values = Vec::with_capacity(args.len() + 1);
    values.push(path.clone());
    for arg in args {
        values.push(CString::new(*arg).map_err(|_| "ifconfig argument contains NUL")?);
    }
    let mut argv = values
        .iter()
        .map(|arg| arg.as_ptr() as *mut c_char)
        .collect::<Vec<_>>();
    argv.push(std::ptr::null_mut());
    let mut output = vec![0u8; 4096];
    let lease = ControlLease::begin(std::path::Path::new("/tmp/carplay_wifi_control.pending"))?;
    let mut incomplete = 0i32;
    // SAFETY: all C strings and argv pointers stay valid across the call and
    // output is writable for its reported capacity.
    let rc = unsafe {
        mhi2q_qnx_capture(
            path.as_ptr(),
            argv.as_ptr(),
            output.as_mut_ptr().cast(),
            output.len() as u32,
            &mut incomplete,
        )
    };
    if incomplete != 0 {
        return Err(format!(
            "{CONTROL_STOPPED} ifconfig {} did not complete (errno {}); pending marker retained; HU recovery required",
            args.join(" "),
            -rc
        ));
    }
    lease.complete()?;
    let used = if rc >= 0 {
        (rc as usize).min(output.len())
    } else {
        output.iter().position(|&b| b == 0).unwrap_or(output.len())
    };
    let text = String::from_utf8_lossy(&output[..used]).into_owned();
    Ok((rc, text))
}

#[cfg(target_os = "nto")]
fn park_mlan0_if_up_on_qnx(
    ctrl: &mut MlanParkController,
    still_streaming: impl Fn() -> bool,
) -> Result<(), String> {
    let Some(ifconfig) = find_ifconfig_on_qnx() else {
        crate::wlog!("[wifi-ie] mlan0 park skipped: ifconfig binary not found");
        ctrl.on_park_result(false, false);
        return Ok(());
    };
    let (rc, out) = match run_ifconfig_on_qnx(ifconfig, &["mlan0"]) {
        Ok(res) => res,
        Err(err) if err.starts_with(CONTROL_STOPPED) => {
            ctrl.on_park_result(false, true);
            return Err(err);
        }
        Err(err) => {
            crate::wlog!("[wifi-ie] mlan0 inspect error: {err}");
            ctrl.on_park_result(false, false);
            return Ok(());
        }
    };
    if rc < 0 {
        ctrl.on_park_result(false, false);
        return Ok(());
    }
    match parse_mlan0_ifconfig(&out) {
        MlanStatus::Up => {
            if !still_streaming() {
                ctrl.abort_park();
                return Ok(());
            }
            let was_parked = ctrl.is_parked();
            if let Err(err) = std::fs::write(MLAN0_PARKED_MARKER_PATH, "1\n") {
                crate::wlog!("[wifi-ie] mlan0 park skipped: cannot write marker: {err}");
                ctrl.on_park_result(false, false);
                return Ok(());
            }
            match run_ifconfig_on_qnx(ifconfig, &["mlan0", "down"]) {
                Ok((down_rc, _)) if down_rc >= 0 => {
                    crate::wlog!("[wifi-ie] parked mlan0 (ifconfig down) during wireless CarPlay");
                    ctrl.on_park_result(true, false);
                    Ok(())
                }
                Ok((down_rc, down_out)) => {
                    if !was_parked {
                        let _ = std::fs::remove_file(MLAN0_PARKED_MARKER_PATH);
                    }
                    crate::wlog!(
                        "[wifi-ie] mlan0 park failed (errno={}): {}",
                        -down_rc,
                        down_out.trim()
                    );
                    ctrl.on_park_result(false, false);
                    Ok(())
                }
                Err(err) if err.starts_with(CONTROL_STOPPED) => {
                    // Retain the marker because an uncancelled `ifconfig down`
                    // may complete late; next recovery generation will restore.
                    ctrl.on_park_result(false, true);
                    Err(err)
                }
                Err(err) => {
                    if !was_parked {
                        let _ = std::fs::remove_file(MLAN0_PARKED_MARKER_PATH);
                    }
                    crate::wlog!("[wifi-ie] mlan0 park error: {err}");
                    ctrl.on_park_result(false, false);
                    Ok(())
                }
            }
        }
        MlanStatus::Down | MlanStatus::Unknown => {
            ctrl.on_park_result(false, false);
            Ok(())
        }
    }
}

#[cfg(target_os = "nto")]
fn restore_mlan0_if_down_on_qnx(
    ctrl: &mut MlanParkController,
    can_restore_now: impl Fn() -> bool,
) -> Result<(), String> {
    let Some(ifconfig) = find_ifconfig_on_qnx() else {
        ctrl.on_restore_result(false, false);
        return Ok(());
    };
    let (rc, out) = match run_ifconfig_on_qnx(ifconfig, &["mlan0"]) {
        Ok(res) => res,
        Err(err) if err.starts_with(CONTROL_STOPPED) => {
            ctrl.on_restore_result(false, true);
            return Err(err);
        }
        Err(err) => {
            crate::wlog!("[wifi-ie] mlan0 restore inspect error (will retry): {err}");
            ctrl.on_restore_result(false, false);
            return Ok(());
        }
    };
    if rc < 0 {
        if !mlan0_iface_present_on_qnx() || is_mlan0_absent_error(&out) {
            let _ = std::fs::remove_file(MLAN0_PARKED_MARKER_PATH);
            ctrl.on_restore_result(true, false);
        } else {
            crate::wlog!(
                "[wifi-ie] mlan0 inspect failed on restore (errno={}, will retry): {}",
                -rc,
                out.trim()
            );
            ctrl.on_restore_result(false, false);
        }
        return Ok(());
    }
    match parse_mlan0_ifconfig(&out) {
        MlanStatus::Up => {
            let _ = std::fs::remove_file(MLAN0_PARKED_MARKER_PATH);
            crate::wlog!("[wifi-ie] mlan0 already up; skipping restore");
            ctrl.on_restore_result(true, false);
            Ok(())
        }
        MlanStatus::Unknown => {
            crate::wlog!("[wifi-ie] mlan0 status unreadable on restore; will retry");
            ctrl.on_restore_result(false, false);
            Ok(())
        }
        MlanStatus::Down => {
            if !can_restore_now() {
                return Ok(());
            }
            match run_ifconfig_on_qnx(ifconfig, &["mlan0", "up"]) {
                Ok((up_rc, _)) if up_rc >= 0 => {
                    let _ = std::fs::remove_file(MLAN0_PARKED_MARKER_PATH);
                    crate::wlog!("[wifi-ie] restored mlan0 (ifconfig up) after wireless CarPlay");
                    ctrl.on_restore_result(true, false);
                    Ok(())
                }
                Ok((up_rc, up_out)) => {
                    if !mlan0_iface_present_on_qnx() || is_mlan0_absent_error(&up_out) {
                        let _ = std::fs::remove_file(MLAN0_PARKED_MARKER_PATH);
                        ctrl.on_restore_result(true, false);
                    } else {
                        crate::wlog!(
                            "[wifi-ie] mlan0 restore retry pending (errno={}): {}",
                            -up_rc,
                            up_out.trim()
                        );
                        ctrl.on_restore_result(false, false);
                    }
                    Ok(())
                }
                Err(err) if err.starts_with(CONTROL_STOPPED) => {
                    ctrl.on_restore_result(false, true);
                    Err(err)
                }
                Err(err) => {
                    crate::wlog!("[wifi-ie] mlan0 restore error (will retry): {err}");
                    ctrl.on_restore_result(false, false);
                    Ok(())
                }
            }
        }
    }
}

#[cfg(target_os = "nto")]
fn query_bss_started_on_qnx(binary: &str) -> Result<BssStatus, String> {
    classify_bss_query(run_uaputl_command(binary, &["-i", "uap0", "sys_cfg_bss_status"]))
}

#[cfg(target_os = "nto")]
pub fn install_on_qnx(bt_mac: [u8; 6], device_id: [u8; 6]) -> Result<(), String> {
    install_on_qnx_with_bss(bt_mac, device_id).map(|_| ())
}

/// Install Apple Device IE and, if the uap0 BSS is already started, apply WMM
/// and TX power tuning immediately. Returns `Ok(true)` when uap0 BSS is ready
/// (or status is unsupported, e.g. QEMU stubs), `Ok(false)` when stock ConMan
/// has not started the AP BSS yet (or status query errored transiently) so the
/// monitor defers tuning and cold-boot reconnect until `BSS status = started`.
#[cfg(target_os = "nto")]
pub fn install_on_qnx_with_bss(bt_mac: [u8; 6], device_id: [u8; 6]) -> Result<bool, String> {
    install_on_qnx_with_bss_and_internet(bt_mac, device_id).map(|(started, _)| started)
}

/// Parse `BroadcastSSID` from `/tmp/uaputl.cfg` via plain text (no radio ioctls).
pub fn parse_uaputl_cfg_broadcast_ssid(contents: &str) -> Option<u8> {
    for raw in contents.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let Some((key, val)) = line.split_once('=') else {
            continue;
        };
        if key.trim() != "BroadcastSSID" {
            continue;
        }
        let val = val
            .split('#')
            .next()
            .unwrap_or("")
            .trim()
            .trim_matches(|c| c == '"' || c == '\'')
            .trim();
        if let Ok(parsed) = val.parse::<u8>()
            && (parsed == 0 || parsed == 1)
        {
            return Some(parsed);
        }
    }
    None
}

#[cfg(target_os = "nto")]
fn warn_if_hidden_ssid_on_qnx() {
    if let Ok(contents) = std::fs::read_to_string("/tmp/uaputl.cfg")
        && parse_uaputl_cfg_broadcast_ssid(&contents) == Some(0)
    {
        crate::wlog!(
            "[wifi-ie] WARN: /tmp/uaputl.cfg has BroadcastSSID=0; enable SSID broadcast in MMI Wi-Fi settings for Wireless CarPlay"
        );
    }
}

/// Path written by stock ConMan / `start-ap.sh` before starting or restarting `uap0`.
pub const UAPUTL_CFG_PATH: &str = "/tmp/uaputl.cfg";

const SETTLE_TICKS_UAP_RESET: u64 = 4; // 2.0 s (500 ms ticks)
const SETTLE_TICKS_STANDBY_WAKE: u64 = 6; // 3.0 s (covers CN K1004 standby->wake BSS restart)

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct UapIfaceState {
    pub up: bool,
    pub ifindex: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct UapCfgStamp {
    pub len: u64,
    pub mtime_secs: u64,
    pub mtime_nanos: u32,
    pub ino: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct PassiveUapSnapshot {
    pub iface: Option<UapIfaceState>,
    pub cfg: Option<UapCfgStamp>,
    pub standby: bool,
    pub standby_wake_epoch: u32,
}

#[cfg(any(test, target_os = "nto"))]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum PassiveUapAction {
    Steady {
        cfg_updated: bool,
    },
    Pause {
        reason: &'static str,
        pause_bss: bool,
        cfg_updated: bool,
    },
    HoldPaused {
        cfg_updated: bool,
    },
    DeferWhileStreaming {
        reason: Option<&'static str>,
        cfg_updated: bool,
    },
    Settling {
        reason: Option<&'static str>,
        cfg_updated: bool,
    },
    RecoverNow {
        reason: Option<&'static str>,
        cfg_updated: bool,
    },
}

/// Zero-ioctl passive watcher for `uap0` resets that wipe Marvell SD8787 Custom IEs,
/// WMM `aggrpriotbl`/`addbapara`, and TX power (cold-boot `start-ap.sh`, BT crash ->
/// `mrvl_detach` / `devnp_mrvl_wlan` reload, and MMI standby -> wake). Never issues
/// periodic `uaputl` ioctls and defers recovery while wireless media is active.
#[cfg(any(test, target_os = "nto"))]
pub(crate) struct PassiveUapWatcher {
    ever_saw_iface: bool,
    last_iface: Option<UapIfaceState>,
    iface_down: bool,
    last_cfg: Option<UapCfgStamp>,
    was_standby: bool,
    last_wake_epoch: u32,
    reapply_pending: bool,
    settle_until_tick: u64,
    paused_logged: bool,
    deferred_logged: bool,
}

#[cfg(any(test, target_os = "nto"))]
impl PassiveUapWatcher {
    pub(crate) fn new(initial: PassiveUapSnapshot) -> Self {
        let iface_down = initial.iface.is_some_and(|i| !i.up);
        Self {
            ever_saw_iface: initial.iface.is_some(),
            last_iface: initial.iface,
            iface_down,
            last_cfg: initial.cfg,
            was_standby: initial.standby,
            last_wake_epoch: initial.standby_wake_epoch,
            reapply_pending: initial.standby || iface_down,
            settle_until_tick: 0,
            paused_logged: false,
            deferred_logged: false,
        }
    }

    pub(crate) fn observe(
        &mut self,
        snap: PassiveUapSnapshot,
        ticks: u64,
        media_active: bool,
    ) -> PassiveUapAction {
        let mut trigger_reason: Option<&'static str> = None;
        let mut trigger_settle: u64 = 0;
        let mut cfg_updated = false;

        if snap.iface.is_some() {
            self.ever_saw_iface = true;
        }
        if self.ever_saw_iface {
            let now_down = snap.iface.is_none_or(|i| !i.up);
            if now_down {
                if !self.iface_down {
                    self.iface_down = true;
                    self.reapply_pending = true;
                    self.paused_logged = false;
                }
                self.last_iface = snap.iface;
            } else if let Some(cur) = snap.iface {
                if self.iface_down {
                    self.iface_down = false;
                    self.reapply_pending = true;
                    trigger_reason = Some("uap0 interface restored");
                    trigger_settle = trigger_settle.max(SETTLE_TICKS_UAP_RESET);
                } else if self
                    .last_iface
                    .is_some_and(|prev| prev.ifindex != 0 && cur.ifindex != 0 && prev.ifindex != cur.ifindex)
                {
                    self.reapply_pending = true;
                    trigger_reason = Some("uap0 ifindex changed");
                    trigger_settle = trigger_settle.max(SETTLE_TICKS_UAP_RESET);
                }
                self.last_iface = Some(cur);
            }
        }

        if snap.cfg != self.last_cfg {
            match (self.last_cfg, snap.cfg) {
                (None, Some(_)) => {
                    cfg_updated = true;
                    self.reapply_pending = true;
                    if trigger_reason.is_none() {
                        trigger_reason = Some("/tmp/uaputl.cfg appeared");
                    }
                    trigger_settle = trigger_settle.max(SETTLE_TICKS_UAP_RESET);
                }
                (Some(_), Some(_)) => {
                    cfg_updated = true;
                    self.reapply_pending = true;
                    if trigger_reason.is_none() {
                        trigger_reason = Some("/tmp/uaputl.cfg updated");
                    }
                    trigger_settle = trigger_settle.max(SETTLE_TICKS_UAP_RESET);
                }
                (Some(_), None) | (None, None) => {}
            }
            self.last_cfg = snap.cfg;
        }

        let wake_edge = !snap.standby
            && (self.was_standby || snap.standby_wake_epoch != self.last_wake_epoch);
        if snap.standby {
            if !self.was_standby {
                self.was_standby = true;
                self.reapply_pending = true;
                self.paused_logged = false;
            }
        } else if wake_edge {
            self.was_standby = false;
            self.reapply_pending = true;
            if trigger_reason.is_none() {
                trigger_reason = Some("MMI woke from standby");
            }
            trigger_settle = trigger_settle.max(SETTLE_TICKS_STANDBY_WAKE);
        }
        self.last_wake_epoch = snap.standby_wake_epoch;

        if trigger_settle > 0 {
            let candidate = ticks.saturating_add(trigger_settle);
            if candidate > self.settle_until_tick {
                self.settle_until_tick = candidate;
            }
        }

        if self.iface_down || self.was_standby {
            if !self.paused_logged {
                self.paused_logged = true;
                self.deferred_logged = false;
                let reason = if self.was_standby {
                    "MMI power standby"
                } else {
                    "uap0 interface down/detached"
                };
                return PassiveUapAction::Pause {
                    reason,
                    pause_bss: !media_active,
                    cfg_updated,
                };
            }
            return PassiveUapAction::HoldPaused { cfg_updated };
        }

        self.paused_logged = false;
        if self.reapply_pending {
            if media_active {
                let reason = if !self.deferred_logged {
                    self.deferred_logged = true;
                    trigger_reason.or(Some("uap0 reset"))
                } else {
                    None
                };
                return PassiveUapAction::DeferWhileStreaming {
                    reason,
                    cfg_updated,
                };
            }
            self.deferred_logged = false;
            if ticks < self.settle_until_tick {
                return PassiveUapAction::Settling {
                    reason: trigger_reason,
                    cfg_updated,
                };
            }
            self.reapply_pending = false;
            self.settle_until_tick = 0;
            return PassiveUapAction::RecoverNow {
                reason: trigger_reason,
                cfg_updated,
            };
        }

        PassiveUapAction::Steady { cfg_updated }
    }
}

pub fn probe_uaputl_cfg_at(path: &std::path::Path) -> Option<UapCfgStamp> {
    let meta = std::fs::metadata(path).ok()?;
    let modified = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
        .unwrap_or_default();
    #[cfg(unix)]
    let ino = {
        use std::os::unix::fs::MetadataExt;
        meta.ino()
    };
    #[cfg(not(unix))]
    let ino = 0;
    Some(UapCfgStamp {
        len: meta.len(),
        mtime_secs: modified.as_secs(),
        mtime_nanos: modified.subsec_nanos(),
        ino,
    })
}

#[cfg(target_os = "nto")]
pub fn probe_uap0_iface() -> Option<UapIfaceState> {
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

    unsafe extern "C" {
        fn getifaddrs(ifap: *mut *mut IfAddrs) -> i32;
        fn freeifaddrs(ifa: *mut IfAddrs);
        fn if_nametoindex(ifname: *const c_char) -> u32;
    }

    const IFF_UP: u32 = 0x1;
    let mut head: *mut IfAddrs = std::ptr::null_mut();
    if unsafe { getifaddrs(&mut head) } != 0 || head.is_null() {
        return None;
    }
    let mut found = false;
    let mut up = false;
    let mut cur = head;
    while !cur.is_null() {
        let entry = unsafe { &*cur };
        if !entry.ifa_name.is_null()
            && unsafe { CStr::from_ptr(entry.ifa_name) }.to_bytes() == b"uap0"
        {
            found = true;
            if (entry.ifa_flags & IFF_UP) != 0 {
                up = true;
                break;
            }
        }
        cur = entry.ifa_next;
    }
    unsafe { freeifaddrs(head) };
    if !found {
        return None;
    }
    let ifindex = unsafe { if_nametoindex(c"uap0".as_ptr()) };
    Some(UapIfaceState { up, ifindex })
}

#[cfg(not(target_os = "nto"))]
pub fn probe_uap0_iface() -> Option<UapIfaceState> {
    None
}

pub fn capture_passive_uap_snapshot(
    standby: Option<&std::sync::atomic::AtomicBool>,
    standby_wake_epoch: Option<&std::sync::atomic::AtomicU32>,
) -> PassiveUapSnapshot {
    use std::sync::atomic::Ordering;
    PassiveUapSnapshot {
        iface: probe_uap0_iface(),
        cfg: probe_uaputl_cfg_at(std::path::Path::new(UAPUTL_CFG_PATH)),
        standby: standby.is_some_and(|flag| flag.load(Ordering::Acquire)),
        standby_wake_epoch: standby_wake_epoch.map_or(0, |epoch| epoch.load(Ordering::Acquire)),
    }
}

/// Same as `install_on_qnx_with_bss`, also returning the exact `InternetAccess`
/// flag that was installed so the monitor starts with the same applied state
/// without a TOCTOU gap if `/tmp/carplay_settings` changes mid-install.
#[cfg(target_os = "nto")]
pub fn install_on_qnx_with_bss_and_internet(
    bt_mac: [u8; 6],
    device_id: [u8; 6],
) -> Result<(bool, bool), String> {
    install_on_qnx_with_state(bt_mac, device_id, None, None).map(|(started, internet, _)| (started, internet))
}

/// Same as `install_on_qnx_with_bss_and_internet`, also capturing the passive `uap0`
/// snapshot BEFORE `ensure_on_qnx` so a cold-boot `/tmp/uaputl.cfg` rewrite or driver
/// reload racing with initial installation is caught on the monitor's first tick.
#[cfg(target_os = "nto")]
pub fn install_on_qnx_with_state(
    bt_mac: [u8; 6],
    device_id: [u8; 6],
    standby: Option<&std::sync::atomic::AtomicBool>,
    standby_wake_epoch: Option<&std::sync::atomic::AtomicU32>,
) -> Result<(bool, bool, PassiveUapSnapshot), String> {
    let initial_snapshot = capture_passive_uap_snapshot(standby, standby_wake_epoch);
    warn_if_hidden_ssid_on_qnx();
    sync_wan_dhcp_guard_on_qnx();
    let cfg = WifiIeConfig::from_env()?;
    let internet = effective_wifi_internet_setting();
    let ie_off = device_ie_with_internet(bt_mac, device_id, false);
    let ie_on = device_ie_with_internet(bt_mac, device_id, true);
    let owned: [&[u8]; 2] = [&ie_off, &ie_on];
    let ie = if internet { &ie_on } else { &ie_off };
    let args = uaputl_args(cfg.index, ie)?;
    let mut last_error = String::new();
    for _ in 0..20 {
        match ensure_on_qnx(&cfg.binary, cfg.index, ie, &owned, &args) {
            Ok(()) => {
                APPLIED_INTERNET_IE.store(internet, std::sync::atomic::Ordering::Release);
                if internet {
                    crate::wlog!("[wifi-ie] InternetAccess flag enabled (0x8032, uplink active)");
                } else if current_wifi_internet_setting() {
                    crate::wlog!(
                        "[wifi-ie] Car Wi-Fi Internet=On, waiting for car uplink before advertising 0x8032 (currently 0x8022)"
                    );
                }
                match query_bss_started_on_qnx(&cfg.binary)? {
                    BssStatus::Stopped => {
                        crate::wlog!(
                            "[wifi-ie] uap0 BSS not started yet; deferring WMM/TX power and cold-boot connect until BSS starts"
                        );
                        return Ok((false, internet, initial_snapshot));
                    }
                    BssStatus::TransientError(error) => {
                        crate::wlog!(
                            "[wifi-ie] uap0 BSS status transient error ({error}); deferring WMM/TX power until monitor confirms BSS started"
                        );
                        return Ok((false, internet, initial_snapshot));
                    }
                    BssStatus::Started | BssStatus::Unsupported => {
                        tune_wmm_on_qnx(&cfg.binary)?;
                        tune_tx_power_on_qnx(&cfg.binary)?;
                        return Ok((true, internet, initial_snapshot));
                    }
                }
            }
            Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
            Err(error) => last_error = error,
        }
        std::thread::sleep(std::time::Duration::from_millis(500));
    }
    Err(format!(
        "custom Device IE installation failed: {last_error}"
    ))
}

/// Clear only the exact Device IE this mod installed (either InternetAccess variant).
/// A different IE at the configured index belongs to someone else and is never overwritten.
#[cfg(target_os = "nto")]
pub fn remove_on_qnx(bt_mac: [u8; 6], device_id: [u8; 6]) -> Result<(), String> {
    let cfg = WifiIeConfig::from_env()?;
    let expected_off = device_ie_with_internet(bt_mac, device_id, false);
    let expected_on = device_ie_with_internet(bt_mac, device_id, true);
    let query = run_uaputl_command(&cfg.binary, &["-i", "uap0", "sys_cfg_custom_ie"])?;
    let slot = parse_custom_ie_slot(&query, cfg.index)?;
    if slot.bytes.is_empty() {
        return Ok(());
    }
    if slot.bytes != expected_off && slot.bytes != expected_on {
        return Err("configured custom IE slot contains another entry".into());
    }
    let slot_arg = cfg.index.to_string();
    let set = run_uaputl_command(
        &cfg.binary,
        &["-i", "uap0", "sys_cfg_custom_ie", &slot_arg, "0"],
    )?;
    if !set.contains("custom IE setting successful") {
        return Err("uaputl did not confirm custom IE removal".into());
    }
    let verify = run_uaputl_command(&cfg.binary, &["-i", "uap0", "sys_cfg_custom_ie"])?;
    if !parse_custom_ie_slot(&verify, cfg.index)?.bytes.is_empty() {
        return Err("custom IE remains after removal".into());
    }
    APPLIED_INTERNET_IE.store(false, std::sync::atomic::Ordering::Release);
    Ok(())
}

#[cfg(any(test, target_os = "nto"))]
fn uaputl_capture_error(args: &[&str], errno: i32, output: &[u8]) -> String {
    let error = format!("uaputl command failed (capture errno {errno})");
    if args != WMM_AGGRPRIOTBL_ARGS && args != WMM_ADDBAPARA_ARGS {
        return error;
    }
    // Capture reports EIO for any nonzero child exit or signal. The utility's
    // response can distinguish a bad argument from a rejected driver request.
    let detail = &output[..output.len().min(512)];
    let detail = detail.split(|byte| *byte == 0).next().unwrap_or_default();
    let detail = String::from_utf8_lossy(detail);
    let detail = detail.trim();
    if detail.is_empty() {
        return error;
    }
    format!("{error}: {detail:?}")
}

#[cfg(target_os = "nto")]
pub fn run_uaputl_command(binary: &str, args: &[&str]) -> Result<String, String> {
    use std::ffi::{CString, c_char};

    unsafe extern "C" {
        fn mhi2q_qnx_capture(
            path: *const c_char,
            argv: *const *mut c_char,
            output: *mut c_char,
            capacity: u32,
            incomplete: *mut i32,
        ) -> i32;
    }
    let path = CString::new(binary).map_err(|_| "uaputl path contains NUL")?;
    let mut values = Vec::with_capacity(args.len() + 1);
    values.push(path.clone());
    for arg in args {
        values.push(CString::new(*arg).map_err(|_| "uaputl argument contains NUL")?);
    }
    let mut argv = values
        .iter()
        .map(|arg| arg.as_ptr() as *mut c_char)
        .collect::<Vec<_>>();
    argv.push(std::ptr::null_mut());
    let mut output = vec![0u8; 16 * 1024];
    let lease = ControlLease::begin(std::path::Path::new("/tmp/carplay_wifi_control.pending"))?;
    let mut incomplete = 0;
    // SAFETY: all C strings and argv pointers live through this synchronous
    // call; output is writable for its full reported capacity.
    let length = unsafe {
        mhi2q_qnx_capture(
            path.as_ptr(),
            argv.as_ptr(),
            output.as_mut_ptr().cast(),
            output.len() as u32,
            &mut incomplete,
        )
    };
    if incomplete != 0 {
        return Err(format!(
            "{CONTROL_STOPPED} command did not complete (errno {}); pending marker retained; HU recovery required",
            -length
        ));
    }
    lease.complete()?;
    if length < 0 {
        return Err(uaputl_capture_error(args, -length, &output));
    }
    Ok(String::from_utf8_lossy(&output[..length as usize]).into_owned())
}

#[cfg(target_os = "nto")]
fn ensure_on_qnx(
    binary: &str,
    index: u8,
    ie: &[u8],
    owned_variants: &[&[u8]],
    args: &[String],
) -> Result<(), String> {
    let query = run_uaputl_command(binary, &["-i", "uap0", "sys_cfg_custom_ie"])?;
    let slot = parse_custom_ie_slot(&query, index)?;
    if !needs_install_owned(&slot, ie, owned_variants)? {
        return Ok(());
    }
    let refs = args.iter().map(String::as_str).collect::<Vec<_>>();
    let set = run_uaputl_command(binary, &refs)?;
    if !set.contains("custom IE setting successful") {
        return Err("uaputl did not confirm the custom IE set".into());
    }
    let verify = run_uaputl_command(binary, &["-i", "uap0", "sys_cfg_custom_ie"])?;
    let slot = parse_custom_ie_slot(&verify, index)?;
    if slot.bytes != ie || slot.mask != IE_MASK_REQUIRED_FRAMES {
        return Err("custom IE readback does not match requested value".into());
    }
    Ok(())
}

#[cfg(target_os = "nto")]
pub fn monitor_on_qnx(
    bt_mac: [u8; 6],
    device_id: [u8; 6],
    active: &std::sync::atomic::AtomicBool,
) -> Result<(), String> {
    monitor_on_qnx_with_bss(bt_mac, device_id, active, None)
}

#[cfg(target_os = "nto")]
pub fn monitor_on_qnx_with_bss(
    bt_mac: [u8; 6],
    device_id: [u8; 6],
    active: &std::sync::atomic::AtomicBool,
    bss_ready: Option<&std::sync::atomic::AtomicBool>,
) -> Result<(), String> {
    let applied = effective_wifi_internet_setting();
    monitor_on_qnx_with_bss_and_internet(bt_mac, device_id, active, bss_ready, applied)
}

/// Update `applied_flag` and `applied_internet` around a `0x8022 <-> 0x8032`
/// transition. When turning ON (`false -> true`), invoke `on_deauth` BEFORE
/// publishing `applied_flag = true` so `UplinkStartupGate` never launches a
/// cold-boot CarPlay connect concurrently with `sta_deauth` + 1.5s follow-up.
#[cfg(any(test, target_os = "nto"))]
fn apply_internet_flag_transition<F>(
    applied_flag: &std::sync::atomic::AtomicBool,
    applied_internet: &mut bool,
    wanted_internet: bool,
    on_deauth: F,
) -> Result<(), String>
where
    F: FnOnce() -> Result<(), String>,
{
    let became_enabled = wanted_internet && !*applied_internet;
    if !wanted_internet {
        applied_flag.store(false, std::sync::atomic::Ordering::Release);
    }
    if wanted_internet != *applied_internet {
        crate::wlog!(
            "[wifi-ie] InternetAccess flag updated -> {}",
            if wanted_internet { "ON (0x8032)" } else { "OFF (0x8022)" }
        );
        if became_enabled {
            on_deauth()?;
        }
        *applied_internet = wanted_internet;
    }
    if wanted_internet {
        applied_flag.store(true, std::sync::atomic::Ordering::Release);
    }
    Ok(())
}

#[cfg(target_os = "nto")]
fn record_applied_internet_flag(
    binary: &str,
    applied_internet: &mut bool,
    wanted_internet: bool,
) -> Result<(), String> {
    apply_internet_flag_transition(
        &APPLIED_INTERNET_IE,
        applied_internet,
        wanted_internet,
        || deauth_connected_clients_on_qnx(binary),
    )
}

#[cfg(target_os = "nto")]
pub fn monitor_on_qnx_with_bss_and_internet(
    bt_mac: [u8; 6],
    device_id: [u8; 6],
    active: &std::sync::atomic::AtomicBool,
    bss_ready: Option<&std::sync::atomic::AtomicBool>,
    initial_applied_internet: bool,
) -> Result<(), String> {
    let initial_snapshot = capture_passive_uap_snapshot(None, None);
    monitor_on_qnx_with_signals(
        bt_mac,
        device_id,
        active,
        bss_ready,
        initial_applied_internet,
        initial_snapshot,
        None,
        None,
        None,
    )
}

#[cfg(target_os = "nto")]
#[allow(clippy::too_many_arguments)]
pub fn monitor_on_qnx_with_signals(
    bt_mac: [u8; 6],
    device_id: [u8; 6],
    active: &std::sync::atomic::AtomicBool,
    bss_ready: Option<&std::sync::atomic::AtomicBool>,
    initial_applied_internet: bool,
    initial_snapshot: PassiveUapSnapshot,
    standby: Option<&std::sync::atomic::AtomicBool>,
    standby_wake_epoch: Option<&std::sync::atomic::AtomicU32>,
    media_active: Option<&std::sync::atomic::AtomicBool>,
) -> Result<(), String> {
    use std::sync::atomic::Ordering;
    let interval = monitor_seconds_from_env()?;
    let cfg = WifiIeConfig::from_env()?;
    let ie_off = device_ie_with_internet(bt_mac, device_id, false);
    let ie_on = device_ie_with_internet(bt_mac, device_id, true);
    let owned: [&[u8]; 2] = [&ie_off, &ie_on];
    let args_off = uaputl_args(cfg.index, &ie_off)?;
    let args_on = uaputl_args(cfg.index, &ie_on)?;
    let mut applied_internet = initial_applied_internet;
    let mut last_error = String::new();
    // Callers without an external gate still need the same recovery policy.
    let local_ready = std::sync::atomic::AtomicBool::new(true);
    let ready_flag = bss_ready.unwrap_or(&local_ready);
    const MAX_RECOVERY_ERRORS: u8 = 3;
    // Connection readiness and permission to send radio commands are independent.
    let mut backoff = RadioBackoff::default();
    let media_busy = || media_active.is_some_and(|flag| flag.load(Ordering::Acquire));
    let mut transient_bss_errors: u8 = 0;
    let mut post_bss_ie_errors: u8 = 0;
    let mut internet_retry_failures: u8 = 0;
    let mut internet_next_retry_tick: u64 = 0;
    let mut internet_deferred_logged = false;
    let poll_bss_stop = bss_stop_monitor_enabled(std::env::var("CP_BSS_MONITOR").ok().as_deref());
    let persisted_mlan_parked = std::path::Path::new(MLAN0_PARKED_MARKER_PATH).exists();
    let mut mlan_park = MlanParkController::new(
        mlan_park_enabled(std::env::var("CP_PARK_MLAN0").ok().as_deref()),
        persisted_mlan_parked,
    );
    let standby_now = || standby.is_some_and(|flag| flag.load(Ordering::Acquire));
    let mut watcher = PassiveUapWatcher::new(initial_snapshot);
    let mut ticks: u64 = 0;
    let res: Result<(), String> = (|| {
        while active.load(Ordering::Acquire) {
            std::thread::sleep(std::time::Duration::from_millis(500));
            if !active.load(Ordering::Acquire) {
                break;
            }
            ticks = ticks.wrapping_add(1);
            // Keep /tmp/dhcp2.opts pre-WAN Option-3 guard synchronized on every tick
            // regardless of BSS or media state (filesystem + dnsmasq SIGHUP only,
            // zero uaputl/SD8787 ioctls).
            if sync_wan_dhcp_guard_on_qnx() == WanDhcpGuardAction::Released
                && current_wifi_internet_setting()
            {
                // Give dnsmasq a brief window to finish reloading after SIGHUP before
                // any sta_deauth causes the iPhone to re-request DHCP.
                std::thread::sleep(std::time::Duration::from_millis(150));
                if !active.load(Ordering::Acquire) {
                    break;
                }
            }
            let media_active_now = media_busy();
            let snap = capture_passive_uap_snapshot(standby, standby_wake_epoch);
            let mut force_bss_check = false;
            let obs = watcher.observe(snap, ticks, media_active_now);
            if matches!(
                obs,
                PassiveUapAction::Pause { .. }
                    | PassiveUapAction::DeferWhileStreaming { reason: Some(_), .. }
                    | PassiveUapAction::Settling { reason: Some(_), .. }
                    | PassiveUapAction::RecoverNow { reason: Some(_), .. }
            ) {
                mlan_park.on_uap_reset();
            }
            let uap_up = snap.iface.is_some_and(|iface| iface.up);
            let steady = matches!(obs, PassiveUapAction::Steady { .. });
            let park_quiet = uap_up && ready_flag.load(Ordering::Acquire) && !backoff.pending() && steady;
            let restore_quiet = steady;
            match mlan_park.step(media_active_now, snap.standby, park_quiet, restore_quiet) {
                MlanParkAction::None => {}
                MlanParkAction::ParkIfUp => {
                    park_mlan0_if_up_on_qnx(&mut mlan_park, || {
                        active.load(Ordering::Acquire) && media_busy() && !standby_now()
                    })?;
                }
                MlanParkAction::RestoreIfDown => {
                    restore_mlan0_if_down_on_qnx(&mut mlan_park, || {
                        active.load(Ordering::Acquire) && !media_busy() && !standby_now()
                    })?;
                }
            }
            match obs {
            PassiveUapAction::Steady { cfg_updated } => {
                if cfg_updated {
                    warn_if_hidden_ssid_on_qnx();
                }
            }
            PassiveUapAction::Pause {
                reason,
                pause_bss,
                cfg_updated,
            } => {
                invalidate_tx_power_cap_cache();
                if cfg_updated {
                    warn_if_hidden_ssid_on_qnx();
                }
                if pause_bss {
                    ready_flag.store(false, Ordering::Release);
                }
                transient_bss_errors = 0;
                post_bss_ie_errors = 0;
                crate::wlog!("[wifi-ie] {reason}; pausing wireless until restored");
                continue;
            }
            PassiveUapAction::HoldPaused { cfg_updated } => {
                if cfg_updated {
                    warn_if_hidden_ssid_on_qnx();
                }
                if !media_active_now {
                    ready_flag.store(false, Ordering::Release);
                }
                continue;
            }
            PassiveUapAction::DeferWhileStreaming {
                reason,
                cfg_updated,
            } => {
                if cfg_updated {
                    warn_if_hidden_ssid_on_qnx();
                }
                if let Some(reason) = reason {
                    invalidate_tx_power_cap_cache();
                    crate::wlog!(
                        "[wifi-ie] deferring IE/WMM/TX recovery ({reason}) while wireless media is active"
                    );
                }
                continue;
            }
            PassiveUapAction::Settling {
                reason,
                cfg_updated,
            } => {
                if cfg_updated {
                    warn_if_hidden_ssid_on_qnx();
                }
                if let Some(reason) = reason {
                    invalidate_tx_power_cap_cache();
                    crate::wlog!(
                        "[wifi-ie] uap0 reset detected ({reason}); waiting for AP settle before restoring IE/WMM/TX power"
                    );
                }
                if !backoff.pending() {
                    ready_flag.store(false, Ordering::Release);
                }
                transient_bss_errors = 0;
                post_bss_ie_errors = 0;
                continue;
            }
            PassiveUapAction::RecoverNow {
                reason,
                cfg_updated,
            } => {
                if cfg_updated {
                    warn_if_hidden_ssid_on_qnx();
                }
                if let Some(reason) = reason {
                    invalidate_tx_power_cap_cache();
                    crate::wlog!(
                        "[wifi-ie] uap0 reset detected ({reason}); restoring IE/WMM/TX power"
                    );
                } else {
                    crate::wlog!("[wifi-ie] uap0 settle complete; restoring IE/WMM/TX power");
                }
                transient_bss_errors = 0;
                post_bss_ie_errors = 0;
                ready_flag.store(backoff.pending(), Ordering::Release);
                force_bss_check = true;
            }
        }
        // Keep the reconnect gate open during retries. A passive AP restart can
        // bring the next attempt forward, but never bypass the media guard.
        if !force_bss_check && backoff.waiting(ticks, media_busy()) {
            continue;
        }
        let retrying = backoff.pending();
        if retrying || !ready_flag.load(Ordering::Acquire) {
            if media_busy() {
                continue;
            }
            if retrying || force_bss_check || ticks % 2 == 0 {
                let mut status = query_bss_started_on_qnx(&cfg.binary)?;
                if status == BssStatus::Started || (!retrying && status == BssStatus::Unsupported) {
                    // Let ConMan finish start-ap.sh. A stream can start during this wait.
                    for _ in 0..2 {
                        std::thread::sleep(std::time::Duration::from_millis(500));
                        if !active.load(Ordering::Acquire) {
                            return Ok(());
                        }
                    }
                    if media_busy() {
                        continue;
                    }
                    status = query_bss_started_on_qnx(&cfg.binary)?;
                }
                // Count one outcome per attempt, including a failed settle recheck.
                match status {
                    BssStatus::Stopped | BssStatus::Unsupported if retrying => {
                        if status == BssStatus::Stopped {
                            invalidate_tx_power_cap_cache();
                        }
                        backoff.defer(ticks, "BSS start not confirmed");
                    }
                    BssStatus::Stopped => {
                        invalidate_tx_power_cap_cache();
                        transient_bss_errors = 0;
                        post_bss_ie_errors = 0;
                    }
                    BssStatus::TransientError(error) => {
                        transient_bss_errors = transient_bss_errors.saturating_add(1);
                        if error != last_error {
                            crate::wlog!("[wifi-ie] BSS status transient error: {error}");
                            last_error = error;
                        }
                        if retrying || transient_bss_errors >= MAX_RECOVERY_ERRORS {
                            backoff.defer(ticks, "BSS status failed");
                            ready_flag.store(true, Ordering::Release);
                        }
                    }
                    BssStatus::Started | BssStatus::Unsupported => {
                        transient_bss_errors = 0;
                        if media_busy() {
                            continue;
                        }
                        let wanted_internet = effective_wifi_internet_setting();
                        let (ie, args) = if wanted_internet {
                            (&ie_on, &args_on)
                        } else {
                            (&ie_off, &args_off)
                        };
                        match ensure_on_qnx(&cfg.binary, cfg.index, ie, &owned, args) {
                            Ok(()) => {
                                if media_busy() {
                                    continue;
                                }
                                record_applied_internet_flag(
                                    &cfg.binary,
                                    &mut applied_internet,
                                    wanted_internet,
                                )?;
                                last_error.clear();
                                post_bss_ie_errors = 0;
                            }
                            Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
                            Err(error) => {
                                post_bss_ie_errors = post_bss_ie_errors.saturating_add(1);
                                if error != last_error {
                                    crate::wlog!("[wifi-ie] {error}");
                                    last_error = error;
                                }
                                if !retrying && post_bss_ie_errors < MAX_RECOVERY_ERRORS {
                                    continue;
                                }
                                backoff.defer(ticks, "post-BSS IE reinstall failed");
                                ready_flag.store(true, Ordering::Release);
                                continue;
                            }
                        }
                        backoff = RadioBackoff::default();
                        if !media_busy() {
                            tune_wmm_on_qnx(&cfg.binary)?;
                        }
                        if !media_busy() {
                            tune_tx_power_on_qnx(&cfg.binary)?;
                        }
                        ready_flag.store(true, Ordering::Release);
                        crate::wlog!("[wifi-ie] uap0 BSS started; wireless ready");
                    }
                }
            }
            continue;
        }
        if poll_bss_stop && ticks % 10 == 0 && !media_busy() {
            match query_bss_started_on_qnx(&cfg.binary) {
                Ok(BssStatus::Stopped) => {
                    invalidate_tx_power_cap_cache();
                    ready_flag.store(false, Ordering::Release);
                    transient_bss_errors = 0;
                    post_bss_ie_errors = 0;
                    crate::wlog!("[wifi-ie] uap0 BSS stopped; pausing wireless reconnect until restart");
                    last_error.clear();
                    continue;
                }
                Ok(BssStatus::Started | BssStatus::Unsupported) => transient_bss_errors = 0,
                Ok(BssStatus::TransientError(error)) => {
                    transient_bss_errors = transient_bss_errors.saturating_add(1);
                    if error != last_error {
                        crate::wlog!("[wifi-ie] BSS stop poll transient error (keeping ready): {error}");
                        last_error = error;
                    }
                    if transient_bss_errors >= MAX_RECOVERY_ERRORS {
                        backoff.defer(ticks, "BSS stop poll failed");
                        continue;
                    }
                }
                Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
                Err(error) if error != last_error => {
                    crate::wlog!("[wifi-ie] {error}");
                    last_error = error;
                }
                Err(_) => {}
            }
        }
        let wanted_internet = effective_wifi_internet_setting();
        let setting_changed = wanted_internet != applied_internet;
        let periodic_due = interval > 0 && ticks % (interval * 2) == 0;
        match decide_internet_ie_update(
            setting_changed,
            periodic_due,
            media_busy(),
            ticks,
            internet_next_retry_tick,
        ) {
            InternetIeUpdateDecision::Skip => {
                if !setting_changed {
                    internet_deferred_logged = false;
                }
                continue;
            }
            InternetIeUpdateDecision::DeferWhileStreaming => {
                if !internet_deferred_logged {
                    internet_deferred_logged = true;
                    crate::wlog!(
                        "[wifi-ie] deferring InternetAccess IE/deauth update (-> {}) while wireless media is active",
                        if wanted_internet { "0x8032" } else { "0x8022" }
                    );
                }
                continue;
            }
            InternetIeUpdateDecision::Apply => {
                internet_deferred_logged = false;
            }
        }
        let (ie, args) = if wanted_internet {
            (&ie_on, &args_on)
        } else {
            (&ie_off, &args_off)
        };
        match ensure_on_qnx(&cfg.binary, cfg.index, ie, &owned, args) {
            Ok(()) => {
                if setting_changed {
                    record_applied_internet_flag(
                        &cfg.binary,
                        &mut applied_internet,
                        wanted_internet,
                    )?;
                    internet_retry_failures = 0;
                    internet_next_retry_tick = 0;
                } else {
                    APPLIED_INTERNET_IE.store(wanted_internet, Ordering::Release);
                }
                last_error.clear();
            }
            Err(error) if error.starts_with(CONTROL_STOPPED) => return Err(error),
            Err(error) => {
                if error != last_error {
                    crate::wlog!("[wifi-ie] {error}");
                    last_error = error;
                }
                if setting_changed {
                    internet_retry_failures = internet_retry_failures.saturating_add(1);
                    internet_next_retry_tick = ticks.wrapping_add(10); /* >=5s spacing */
                    if internet_retry_failures >= 3 {
                        crate::wlog!(
                            "[wifi-ie] InternetAccess update failed 3x; stopping retries to protect SD8787 radio"
                        );
                        applied_internet = wanted_internet;
                        internet_retry_failures = 0;
                        internet_next_retry_tick = 0;
                    }
                    }
                }
            }
        }
        Ok(())
    })();
    // Guarantee mlan0 restore on every non-CONTROL_STOPPED exit path (clean stop,
    // mid-settle return Ok(()), or recoverable error), while preserving the /tmp
    // marker if we cannot safely touch the driver now (standby or CONTROL_STOPPED).
    let control_stopped = matches!(&res, Err(err) if err.starts_with(CONTROL_STOPPED));
    let safe_to_restore_on_exit = !active.load(Ordering::Acquire) || !media_busy();
    if !control_stopped && safe_to_restore_on_exit && mlan_park.should_restore_on_shutdown(standby_now()) {
        let _ = restore_mlan0_if_down_on_qnx(&mut mlan_park, || !standby_now());
    }
    res
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn control_lease_survives_abandonment_and_excludes_other_generations() {
        let root = std::env::temp_dir().join(format!("mhi2q-ie-lease-{}", std::process::id()));
        std::fs::create_dir(&root).unwrap();
        let marker = root.join("pending");
        let lease = ControlLease::begin(&marker).unwrap();
        assert!(ControlLease::begin(&marker).is_err());
        lease.complete().unwrap();
        assert!(!marker.exists());
        let interrupted = ControlLease::begin(&marker).unwrap();
        drop(interrupted);
        assert!(ControlLease::begin(&marker).is_err());
        std::fs::remove_file(&marker).unwrap();
        assert!(ControlLease::begin(&root.join("missing-parent/pending")).is_err());
        assert!(!root.join("missing-parent").exists());
        std::fs::remove_dir(root).unwrap();
    }

    #[test]
    fn first_test_can_disable_periodic_radio_queries() {
        assert_eq!(parse_monitor_seconds_or_default(None).unwrap(), 0);
        assert_eq!(parse_monitor_seconds("0").unwrap(), 0);
        assert_eq!(parse_monitor_seconds("5").unwrap(), 5);
        assert_eq!(parse_monitor_seconds("3600").unwrap(), 3600);
        for invalid in ["", "-1", "1", "4", "3601", "no"] {
            assert!(parse_monitor_seconds(invalid).is_err());
        }
        assert!(wmm_tune_enabled(None));
        assert!(wmm_tune_enabled(Some("1")));
        assert!(!wmm_tune_enabled(Some("0")));
        // 3 prefix args (-i uap0 aggrpriotbl) + 16 TID AMPDU/AMSDU priority entries.
        assert_eq!(WMM_AGGRPRIOTBL_ARGS.len(), 19);
        assert_eq!(WMM_AGGRPRIOTBL_ARGS[11], "4");
        assert_eq!(WMM_AGGRPRIOTBL_ARGS[13], "5");
        assert_eq!(WMM_ADDBAPARA_ARGS, &["-i", "uap0", "addbapara", "65535", "32", "32"]);
    }

    #[test]
    fn tx_power_defaults_bounded_and_read_back() {
        for dflt in [None, Some(""), Some("   ")] {
            assert_eq!(parse_tx_power(dflt).unwrap(), Some(DEFAULT_TX_POWER_DBM));
        }
        for off in [Some("0"), Some("off"), Some(" 0 ")] {
            assert_eq!(parse_tx_power(off).unwrap(), None);
        }
        assert_eq!(parse_tx_power(Some("1")).unwrap(), Some(1));
        assert_eq!(parse_tx_power(Some("15")).unwrap(), Some(15));
        assert_eq!(parse_tx_power(Some("18")).unwrap(), Some(18));
        for invalid in ["19", "30", "-1", "15dBm", "1.5", "high", "256"] {
            assert!(parse_tx_power(Some(invalid)).is_err(), "{invalid}");
        }
        assert_eq!(parse_tx_power_readback("Tx power = 9 dBm\n"), Some(9));
        assert_eq!(parse_tx_power_readback("noise\n  Tx power = 15 dBm  \n"), Some(15));
        assert_eq!(parse_tx_power_readback("ERR:Could not get tx power!\n"), None);
        assert_eq!(parse_tx_power_readback("Tx power setting successful\n"), None);
        assert_eq!(parse_bss_started("dev_name:uap0\nBSS status = started\n"), Some(true));
        assert_eq!(parse_bss_started("dev_name:uap0\nBSS status = stopped\n"), Some(false));
        assert_eq!(parse_bss_started("  BSS status = STARTED  \n"), Some(true));
        assert_eq!(parse_bss_started("ERR: unsupported command\n"), None);
        assert_eq!(parse_bss_started(""), None);
        assert_eq!(
            classify_bss_query(Ok("dev_name:uap0\nBSS status = started\n".into())),
            Ok(BssStatus::Started)
        );
        assert_eq!(
            classify_bss_query(Ok("dev_name:uap0\nBSS status = stopped\n".into())),
            Ok(BssStatus::Stopped)
        );
        assert_eq!(
            classify_bss_query(Ok("stub ok\n".into())),
            Ok(BssStatus::Unsupported)
        );
        assert!(matches!(
            classify_bss_query(Err("uaputl command failed (capture errno 5)".into())),
            Ok(BssStatus::TransientError(_))
        ));
        assert!(classify_bss_query(Err(format!("{CONTROL_STOPPED} hung"))).is_err());
        assert!(!bss_stop_monitor_enabled(None));
        assert!(bss_stop_monitor_enabled(Some("1")));
        assert!(bss_stop_monitor_enabled(Some("true")));
        assert!(bss_stop_monitor_enabled(Some("on")));
        assert!(!bss_stop_monitor_enabled(Some("0")));
        assert!(!bss_stop_monitor_enabled(Some(" 0 ")));
    }

    #[test]
    fn radio_backoff_caps_retries_and_waits_for_idle() {
        let mut backoff = RadioBackoff::default();
        let mut now = 1;
        assert!(!backoff.pending());
        for seconds in [30, 60, 120, 240, 300, 300] {
            backoff.defer(now, "test failure");
            now += seconds * 2;
            assert!(backoff.waiting(now - 1, false));
            assert!(backoff.waiting(now, true));
            assert!(backoff.waiting(now + 1, true));
            assert!(!backoff.waiting(now, false));
            assert!(backoff.pending());
        }
    }

    #[test]
    fn wmm_capture_errors_include_bounded_child_output() {
        let output = b"dev_name:uap0\nERR: priority table failed\n\0unused";
        let error = uaputl_capture_error(WMM_AGGRPRIOTBL_ARGS, 5, output);
        assert_eq!(
            error,
            "uaputl command failed (capture errno 5): \"dev_name:uap0\\nERR: priority table failed\""
        );
        let generic = "uaputl command failed (capture errno 5)";
        assert_eq!(uaputl_capture_error(WMM_ADDBAPARA_ARGS, 5, b"\0"), generic);
        assert_eq!(
            uaputl_capture_error(&["-i", "uap0", "sys_cfg_custom_ie"], 5, output),
            generic
        );
        let mut long_output = vec![b'x'; 512];
        long_output.extend_from_slice(b"hidden");
        assert_eq!(
            uaputl_capture_error(WMM_ADDBAPARA_ARGS, 5, &long_output),
            format!("{generic}: \"{}\"", "x".repeat(512)),
        );
    }

    #[test]
    fn carplay_ie_and_marvell_frame_mask() {
        let bt = parse_mac("00:11:22:33:44:55").unwrap();
        let id = parse_mac("02:00:22:44:66:88").unwrap();
        let ie = device_ie(bt, id);
        assert_eq!(
            ie,
            [
                0xdd, 0x18, 0x00, 0xa0, 0x40, 0x00, 0x00, 0x02, 0x80, 0x22, 0x06, 0x06, 0x00, 0x11,
                0x22, 0x33, 0x44, 0x55, 0x07, 0x06, 0x02, 0x00, 0x22, 0x44, 0x66, 0x88,
            ]
        );
        let args = uaputl_args(3, &ie).unwrap();
        assert_eq!(args[4], "0x12a");
        assert_eq!(
            args[5],
            "0xdd1800a040000002802206060011223344550706020022446688"
        );
        // Association/reassociation response, probe response, beacon.
        assert_eq!(
            IE_MASK_REQUIRED_FRAMES & (2 | 8 | 32 | 256),
            2 | 8 | 32 | 256
        );
        assert_eq!(IE_MASK_REQUIRED_FRAMES & 1, 0);

        // Optional InternetAccess bit (bit 11 = 0x0010 -> 0x8032).
        let ie_inet = device_ie_with_internet(bt, id, true);
        assert_eq!(ie_inet[8], 0x80);
        assert_eq!(ie_inet[9], 0x32);
        assert_eq!(&ie_inet[10..], &ie[10..]);
        let slot_off = CustomIeSlot { mask: IE_MASK_REQUIRED_FRAMES, bytes: ie.clone() };
        let owned: [&[u8]; 2] = [&ie, &ie_inet];
        assert!(needs_install_owned(&slot_off, &ie_inet, &owned).unwrap());
        assert!(!needs_install_owned(&slot_off, &ie, &owned).unwrap());
        let foreign = CustomIeSlot { mask: IE_MASK_REQUIRED_FRAMES, bytes: vec![0xdd, 2, 1, 2] };
        assert!(needs_install_owned(&foreign, &ie_inet, &owned).is_err());

        assert_eq!(parse_wifi_internet_setting("wireless_carplay=1\nwifi_internet=0\n"), Some(false));
        assert_eq!(parse_wifi_internet_setting("wireless_carplay=1\nwifi_internet=1\n"), Some(true));
        assert_eq!(parse_wifi_internet_setting("wireless_carplay=1\n"), None);
        assert_eq!(parse_wifi_internet_setting("1\n"), Some(true));
        assert_eq!(parse_wifi_internet_setting("0\n"), Some(false));
    }

    #[test]
    fn persistent_wifi_internet_cache_eliminates_cold_boot_race() {
        let root = std::env::temp_dir().join(format!(
            "mhi2q-wifi-inet-cache-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let cache = root.join("persist/wifi_internet");

        // Neither live socket value nor cache exists -> fail-closed false.
        assert!(!current_wifi_internet_setting_with_cache(0, &cache));

        // Socket push sets wifi_internet=1 -> persists to cache.
        assert!(persist_wifi_internet_cache(true, &cache));
        assert_eq!(std::fs::read_to_string(&cache).unwrap().trim(), "1");
        assert!(current_wifi_internet_setting_with_cache(2, &cache));

        // Simulate cold boot: live_tag=0 before HMI connects, persistent cache survives.
        assert!(
            current_wifi_internet_setting_with_cache(0, &cache),
            "cold boot must read cached wifi_internet=1 before HMI pushes live settings"
        );

        // User toggles back to 0 in HMI -> live value overrides cache and updates persistent file.
        assert!(!current_wifi_internet_setting_with_cache(1, &cache));
        assert!(persist_wifi_internet_cache(false, &cache));
        assert_eq!(std::fs::read_to_string(&cache).unwrap().trim(), "0");

        // Unwritable cache path (parent is a regular file) must report false.
        let blocking_file = root.join("not-a-dir");
        std::fs::write(&blocking_file, "x").unwrap();
        let bad_cache = blocking_file.join("wifi_internet");
        assert!(!persist_wifi_internet_cache(false, &bad_cache));
        assert!(persist_wifi_internet_cache(false, &cache));

        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn reject_malformed_addresses_and_elements() {
        assert!(parse_mac("1:02:03:04:05:06").is_err());
        assert!(parse_mac("GG:02:03:04:05:06").is_err());
        assert!(uaputl_args(4, &[0xdd, 0]).is_err());
        assert!(uaputl_args(0, &[0xdd, 1]).is_err());
    }

    #[test]
    fn query_readback_and_slot_ownership() {
        let ie = device_ie([0, 1, 2, 3, 4, 5], [6, 7, 8, 9, 10, 11]);
        let hex = ie
            .chunks(16)
            .map(|line| {
                line.iter()
                    .map(|byte| format!("{byte:02x}"))
                    .collect::<Vec<_>>()
                    .join(" ")
            })
            .collect::<Vec<_>>()
            .join("\n");
        let output = format!(
            "Querying custom IE successful\nIndex [1]\nManagement Subtype Mask = 0x00\nIE Buffer: len=0\n\nIndex [2]\nManagement Subtype Mask = 0x12a\nIE Buffer: len={}\n{}\n",
            ie.len(),
            hex
        );
        let empty = parse_custom_ie_slot(&output, 1).unwrap();
        assert!(needs_install(&empty, &ie).unwrap());
        let owned = parse_custom_ie_slot(&output, 2).unwrap();
        assert_eq!(owned.bytes, ie);
        assert!(!needs_install(&owned, &ie).unwrap());
        assert!(
            needs_install(
                &CustomIeSlot {
                    mask: 0,
                    bytes: ie.clone()
                },
                &ie
            )
            .unwrap()
        );
        assert!(
            needs_install(
                &CustomIeSlot {
                    mask: 0x12a,
                    bytes: vec![0xdd, 0]
                },
                &ie
            )
            .is_err()
        );
        assert!(parse_custom_ie_slot("Index [2]\n", 2).is_err());
        assert!(
            needs_install(
                &parse_custom_ie_slot("Querying custom IE successful\n", 2).unwrap(),
                &ie
            )
            .unwrap()
        );
    }

    #[test]
    fn uplink_gate_suppresses_0x8032_until_dhcp_router_and_wan_are_ready() {
        let root = std::env::temp_dir().join(format!("mhi2q-uplink-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let dhcp_opts = root.join("dhcp.opts");
        let ppp1 = root.join("ppp_connected");
        let ppp2 = root.join("ppp2_connected");
        let uselocalnet = root.join("uselocalnet");

        // Cold boot: /tmp/dhcp.opts ("3\n") present and no ppp_connected -> not ready.
        std::fs::write(&dhcp_opts, "3\n").unwrap();
        assert!(!is_uplink_ready_with_paths(&dhcp_opts, &ppp1, &ppp2, &uselocalnet));
        assert!(!effective_wifi_internet_with_uplink(true, false));

        // ppp2_connected appears while /tmp/dhcp.opts still suppresses Option 3 -> still not ready.
        std::fs::write(&ppp2, "").unwrap();
        assert!(!is_uplink_ready_with_paths(&dhcp_opts, &ppp1, &ppp2, &uselocalnet));

        // modWLANserver.sh 1 deletes /tmp/dhcp.opts -> uplink ready.
        std::fs::remove_file(&dhcp_opts).unwrap();
        assert!(is_uplink_ready_with_paths(&dhcp_opts, &ppp1, &ppp2, &uselocalnet));
        assert!(effective_wifi_internet_with_uplink(true, true));
        assert!(!effective_wifi_internet_with_uplink(false, true));

        // Bench/en0 mode (/eso/hmi/uselocalnet without ppp*) is also supported once dhcp.opts is gone.
        std::fs::remove_file(&ppp2).unwrap();
        assert!(!is_uplink_ready_with_paths(&dhcp_opts, &ppp1, &ppp2, &uselocalnet));
        std::fs::write(&uselocalnet, "").unwrap();
        assert!(is_uplink_ready_with_paths(&dhcp_opts, &ppp1, &ppp2, &uselocalnet));

        // Dual-ECM (ecm1 present): /tmp/ppp_connected (ecm0) alone is NOT ready; requires ppp2 or uselocalnet.
        std::fs::remove_file(&uselocalnet).unwrap();
        std::fs::write(&ppp1, "").unwrap();
        assert!(is_uplink_ready_for_dual_ecm(&dhcp_opts, &ppp1, &ppp2, &uselocalnet, false));
        assert!(!is_uplink_ready_for_dual_ecm(&dhcp_opts, &ppp1, &ppp2, &uselocalnet, true));
        std::fs::write(&ppp2, "").unwrap();
        assert!(is_uplink_ready_for_dual_ecm(&dhcp_opts, &ppp1, &ppp2, &uselocalnet, true));

        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn wan_dhcp_guard_engages_protects_stock_dns_and_releases_cleanly() {
        let root = std::env::temp_dir().join(format!("mhi2q-wan-guard-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let dhcp_opts = root.join("dhcp.opts");
        let dhcp2_opts = root.join("dhcp2.opts");
        let ppp1 = root.join("ppp_connected");
        let ppp2 = root.join("ppp2_connected");
        let uselocalnet = root.join("uselocalnet");
        let mut sighups = 0usize;

        // wifi_internet=0: never touches dhcp2.opts.
        assert_eq!(
            sync_wan_dhcp_guard_at(false, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::NoChange
        );
        assert!(!dhcp2_opts.exists());
        assert_eq!(sighups, 0);

        // Cold boot with wifi_internet=1 and WAN down: engages /tmp/dhcp2.opts="3\n" + SIGHUP.
        assert_eq!(
            sync_wan_dhcp_guard_at(true, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::Engaged
        );
        assert!(is_wan_dhcp_guard_file(&dhcp2_opts));
        assert_eq!(std::fs::read_to_string(&dhcp2_opts).unwrap(), "3\n");
        assert_eq!(sighups, 1);

        // Repeated ticks while WAN is still down are a no-op (no SIGHUP spam).
        assert_eq!(
            sync_wan_dhcp_guard_at(true, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::NoChange
        );
        assert_eq!(sighups, 1);

        // Even after modWLANserver.sh 1 deletes dhcp.opts and ecm0 sets ppp_connected,
        // is_uplink_ready_for_dual_ecm_with_guard stays false until the guard is released.
        std::fs::write(&ppp1, "").unwrap();
        assert!(is_wan_bearer_ready_for_dual_ecm(
            &dhcp_opts,
            &ppp1,
            &ppp2,
            &uselocalnet,
            false
        ));
        assert!(!is_uplink_ready_for_dual_ecm_with_guard(
            &dhcp_opts,
            &dhcp2_opts,
            &ppp1,
            &ppp2,
            &uselocalnet,
            false
        ));

        // EU single-APN release: wan_bearer_ready=true removes guard + SIGHUP.
        assert_eq!(
            sync_wan_dhcp_guard_at(true, true, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::Released
        );
        assert!(!dhcp2_opts.exists());
        assert_eq!(sighups, 2);
        assert!(is_uplink_ready_for_dual_ecm_with_guard(
            &dhcp_opts,
            &dhcp2_opts,
            &ppp1,
            &ppp2,
            &uselocalnet,
            false
        ));

        // US dual-APN: stock dhcp-up overwrites dhcp2.opts with "6,<DNS1>,...,10.173.189.1\n".
        // Our guard MUST NEVER clobber or delete stock DNS options, even if WAN flickers or wifi_internet=0!
        std::fs::write(&dhcp2_opts, "6,208.67.220.220,208.67.222.222,10.173.189.1\n").unwrap();
        assert!(!is_wan_dhcp_guard_file(&dhcp2_opts));
        assert_eq!(
            sync_wan_dhcp_guard_at(true, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::NoChange
        );
        assert_eq!(
            sync_wan_dhcp_guard_at(true, true, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::NoChange
        );
        assert_eq!(
            sync_wan_dhcp_guard_at(false, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::NoChange
        );
        assert_eq!(
            std::fs::read_to_string(&dhcp2_opts).unwrap(),
            "6,208.67.220.220,208.67.222.222,10.173.189.1\n"
        );
        assert_eq!(sighups, 2);

        // Toggling wifi_internet=0 while guard is active releases guard cleanly.
        std::fs::remove_file(&dhcp2_opts).unwrap();
        assert_eq!(
            sync_wan_dhcp_guard_at(true, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::Engaged
        );
        assert_eq!(
            sync_wan_dhcp_guard_at(false, false, &dhcp2_opts, || sighups += 1),
            WanDhcpGuardAction::Released
        );
        assert!(!dhcp2_opts.exists());
        assert_eq!(sighups, 4);

        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn internet_ie_update_defers_while_wireless_media_is_active() {
        // Nothing due -> Skip.
        assert_eq!(
            decide_internet_ie_update(false, false, false, 10, 0),
            InternetIeUpdateDecision::Skip
        );
        // Active media + setting/uplink flip -> DeferWhileStreaming (never hit uaputl/sta_deauth mid-stream).
        assert_eq!(
            decide_internet_ie_update(true, false, true, 10, 0),
            InternetIeUpdateDecision::DeferWhileStreaming
        );
        assert_eq!(
            decide_internet_ie_update(true, true, true, 10, 0),
            InternetIeUpdateDecision::DeferWhileStreaming
        );
        // Active media + periodic check -> Skip silently.
        assert_eq!(
            decide_internet_ie_update(false, true, true, 10, 0),
            InternetIeUpdateDecision::Skip
        );
        // Idle + retry backoff active -> Skip until backoff elapses.
        assert_eq!(
            decide_internet_ie_update(true, false, false, 9, 10),
            InternetIeUpdateDecision::Skip
        );
        // Idle + backoff elapsed -> Apply.
        assert_eq!(
            decide_internet_ie_update(true, false, false, 10, 10),
            InternetIeUpdateDecision::Apply
        );
    }

    #[test]
    fn parses_uaputl_sta_list_mac_addresses() {
        let sample = "\
=== uaputl sta_list ===\n\
dev_name:uap0\n\
Number of STA = 2\n\n\
STA 1 information:\n\
=====================\n\
MAC Address: 52:2a:1e:c3:68:25\n\
Power mfg status: active\n\
Rssi : -44 dBm\n\
STA 2 information:\n\
MAC Address: AA:BB:CC:DD:EE:FF\n\
MAC Address: invalid\n";
        assert_eq!(
            parse_sta_macs(sample),
            vec![
                "52:2a:1e:c3:68:25".to_string(),
                "AA:BB:CC:DD:EE:FF".to_string()
            ]
        );
        assert!(parse_sta_macs("Number of STA = 0\n").is_empty());
    }

    #[test]
    fn parses_uaputl_cfg_broadcast_ssid() {
        assert_eq!(parse_uaputl_cfg_broadcast_ssid("SSID=\"Audi\"\nBroadcastSSID=0\n"), Some(0));
        assert_eq!(parse_uaputl_cfg_broadcast_ssid("BroadcastSSID = \"1\"\n"), Some(1));
        assert_eq!(parse_uaputl_cfg_broadcast_ssid("# BroadcastSSID=0\nSSID=\"Audi\"\n"), None);
        assert_eq!(parse_uaputl_cfg_broadcast_ssid("BroadcastSSID=invalid\n"), None);
    }

    #[test]
    fn internet_flag_waits_for_deauth_before_opening_uplink_gate() {
        use std::sync::atomic::{AtomicBool, Ordering};
        let flag = AtomicBool::new(false);
        let mut applied = false;
        let mut saw_flag_during_deauth = None;

        apply_internet_flag_transition(&flag, &mut applied, true, || {
            saw_flag_during_deauth = Some(flag.load(Ordering::Acquire));
            Ok(())
        })
        .unwrap();
        assert_eq!(saw_flag_during_deauth, Some(false));
        assert!(applied);
        assert!(flag.load(Ordering::Acquire));

        // Turning OFF clears APPLIED_INTERNET_IE immediately and skips deauth.
        let mut deauth_called = false;
        apply_internet_flag_transition(&flag, &mut applied, false, || {
            deauth_called = true;
            Ok(())
        })
        .unwrap();
        assert!(!deauth_called);
        assert!(!applied);
        assert!(!flag.load(Ordering::Acquire));

        // If deauth aborts (CONTROL_STOPPED), flag stays false so UplinkStartupGate does not open.
        let err = apply_internet_flag_transition(&flag, &mut applied, true, || {
            Err("control stopped".into())
        });
        assert!(err.is_err());
        assert!(!applied);
        assert!(!flag.load(Ordering::Acquire));
    }

    #[test]
    fn passive_uap_watcher_catches_detach_ifindex_cfg_standby_and_defers_while_streaming() {
        let up6 = Some(UapIfaceState { up: true, ifindex: 6 });
        let up7 = Some(UapIfaceState { up: true, ifindex: 7 });
        let down6 = Some(UapIfaceState { up: false, ifindex: 6 });
        let cfg1 = Some(UapCfgStamp { len: 120, mtime_secs: 11, mtime_nanos: 0, ino: 10 });
        let cfg2 = Some(UapCfgStamp { len: 124, mtime_secs: 377, mtime_nanos: 0, ino: 11 });

        // 1. QEMU / absent uap0 stays fail-open (never pauses or falsely triggers).
        let mut qemu = PassiveUapWatcher::new(PassiveUapSnapshot::default());
        assert_eq!(
            qemu.observe(PassiveUapSnapshot::default(), 1, false),
            PassiveUapAction::Steady { cfg_updated: false }
        );

        // 2. CN K1004 cold boot: /tmp/uaputl.cfg appears at 00:00:11 after early install.
        let initial = PassiveUapSnapshot { iface: up6, cfg: None, standby: false, standby_wake_epoch: 0 };
        let mut w = PassiveUapWatcher::new(initial);
        assert_eq!(
            w.observe(initial, 1, false),
            PassiveUapAction::Steady { cfg_updated: false }
        );
        let with_cfg1 = PassiveUapSnapshot { cfg: cfg1, ..initial };
        assert_eq!(
            w.observe(with_cfg1, 2, false),
            PassiveUapAction::Settling { reason: Some("/tmp/uaputl.cfg appeared"), cfg_updated: true }
        );
        assert_eq!(
            w.observe(with_cfg1, 5, false),
            PassiveUapAction::Settling { reason: None, cfg_updated: false }
        );
        assert_eq!(
            w.observe(with_cfg1, 6, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );
        assert_eq!(
            w.observe(with_cfg1, 7, false),
            PassiveUapAction::Steady { cfg_updated: false }
        );

        // 3. BT crash -> mrvl_detach: uap0 disappears then returns with new ifindex.
        let detached = PassiveUapSnapshot { iface: None, ..with_cfg1 };
        assert_eq!(
            w.observe(detached, 10, false),
            PassiveUapAction::Pause {
                reason: "uap0 interface down/detached",
                pause_bss: true,
                cfg_updated: false,
            }
        );
        assert_eq!(
            w.observe(detached, 11, false),
            PassiveUapAction::HoldPaused { cfg_updated: false }
        );
        let restored = PassiveUapSnapshot { iface: up7, ..with_cfg1 };
        assert_eq!(
            w.observe(restored, 12, false),
            PassiveUapAction::Settling { reason: Some("uap0 interface restored"), cfg_updated: false }
        );
        assert_eq!(
            w.observe(restored, 16, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );

        // 4. Fast detach+reattach between ticks caught via ifindex change even while UP.
        let up8 = Some(UapIfaceState { up: true, ifindex: 8 });
        let swapped = PassiveUapSnapshot { iface: up8, ..restored };
        assert_eq!(
            w.observe(swapped, 20, false),
            PassiveUapAction::Settling { reason: Some("uap0 ifindex changed"), cfg_updated: false }
        );
        assert_eq!(
            w.observe(swapped, 24, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );

        // 5. MMI standby -> wake + /tmp/uaputl.cfg rewrite extends settle and recovers once.
        let in_standby = PassiveUapSnapshot { standby: true, ..swapped };
        assert_eq!(
            w.observe(in_standby, 30, false),
            PassiveUapAction::Pause {
                reason: "MMI power standby",
                pause_bss: true,
                cfg_updated: false,
            }
        );
        let woke = PassiveUapSnapshot { standby: false, standby_wake_epoch: 1, ..swapped };
        assert_eq!(
            w.observe(woke, 35, false),
            PassiveUapAction::Settling { reason: Some("MMI woke from standby"), cfg_updated: false }
        );
        // ConMan rewrites /tmp/uaputl.cfg 4 ticks after wake -> extends settle by 4 ticks (39 -> 43).
        let woke_cfg2 = PassiveUapSnapshot { cfg: cfg2, ..woke };
        assert_eq!(
            w.observe(woke_cfg2, 39, false),
            PassiveUapAction::Settling { reason: Some("/tmp/uaputl.cfg updated"), cfg_updated: true }
        );
        assert_eq!(
            w.observe(woke_cfg2, 42, false),
            PassiveUapAction::Settling { reason: None, cfg_updated: false }
        );
        assert_eq!(
            w.observe(woke_cfg2, 43, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );

        // 6. Sub-500ms standby pulse caught via standby_wake_epoch increment.
        let pulsed = PassiveUapSnapshot { standby_wake_epoch: 2, ..woke_cfg2 };
        assert_eq!(
            w.observe(pulsed, 50, false),
            PassiveUapAction::Settling { reason: Some("MMI woke from standby"), cfg_updated: false }
        );
        assert_eq!(
            w.observe(pulsed, 56, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );

        // 7. Reset detected during active AirPlay streaming must defer until media_active=false.
        let cfg3 = Some(UapCfgStamp { len: 128, mtime_secs: 500, mtime_nanos: 0, ino: 12 });
        let during_stream = PassiveUapSnapshot { cfg: cfg3, ..pulsed };
        assert_eq!(
            w.observe(during_stream, 60, true),
            PassiveUapAction::DeferWhileStreaming {
                reason: Some("/tmp/uaputl.cfg updated"),
                cfg_updated: true,
            }
        );
        assert_eq!(
            w.observe(during_stream, 70, true),
            PassiveUapAction::DeferWhileStreaming { reason: None, cfg_updated: false }
        );
        // Once stream ends (and settle already elapsed), recover immediately without extra delay.
        assert_eq!(
            w.observe(during_stream, 71, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );

        // 8. Interface going !IFF_UP while still listed in getifaddrs also pauses and recovers.
        let downed = PassiveUapSnapshot { iface: down6, ..during_stream };
        assert_eq!(
            w.observe(downed, 80, false),
            PassiveUapAction::Pause {
                reason: "uap0 interface down/detached",
                pause_bss: true,
                cfg_updated: false,
            }
        );
        let back_up = PassiveUapSnapshot { iface: up6, ..during_stream };
        assert_eq!(
            w.observe(back_up, 82, false),
            PassiveUapAction::Settling { reason: Some("uap0 interface restored"), cfg_updated: false }
        );
        assert_eq!(
            w.observe(back_up, 86, false),
            PassiveUapAction::RecoverNow { reason: None, cfg_updated: false }
        );
    }

    #[test]
    fn probe_uaputl_cfg_tracks_creation_and_content_updates() {
        let root = std::env::temp_dir().join(format!("mhi2q-uaputl-cfg-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let cfg = root.join("uaputl.cfg");
        assert_eq!(probe_uaputl_cfg_at(&cfg), None);
        std::fs::write(&cfg, "SSID=\"Audi\"\n").unwrap();
        let s1 = probe_uaputl_cfg_at(&cfg).expect("stamp after create");
        std::fs::write(&cfg, "SSID=\"Audi_2\"\nBroadcastSSID=1\n").unwrap();
        let s2 = probe_uaputl_cfg_at(&cfg).expect("stamp after rewrite");
        assert_ne!(s1, s2);
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn tx_power_cap_cache_confirms_genuine_clamp_and_handles_transients() {
        let mut c = TxPowerCapCache::default();
        // Transient single readback (e.g. concurrent ConMan overwrite to 9 dBm) must NOT latch.
        assert!(!c.should_skip_write(9, 18, 10));
        assert!(c.record_readback(9, 18, 10));
        assert!(!c.should_skip_write(9, 18, 20), "single transient clamp must still retry");
        // Next attempt succeeds at 15 dBm: clears candidate cleanly.
        assert!(c.record_readback(15, 18, 20));
        assert!(!c.should_skip_write(15, 18, 30));

        // Two consecutive clamped readbacks at 8 dBm confirm the cap and suppress redundant writes.
        c.invalidate();
        assert!(!c.should_skip_write(8, 18, 100));
        assert!(c.record_readback(8, 18, 100));
        assert!(!c.should_skip_write(8, 18, 110));
        assert!(c.record_readback(8, 18, 110));
        assert!(c.should_skip_write(8, 18, 120), "confirmed 8 dBm cap suppresses repeat write");
        assert!(!c.should_skip_write(8, 8, 120), "matching wanted never skipped as cap");

        // Higher observed current value immediately invalidates stale cap.
        assert!(!c.should_skip_write(12, 18, 130));
        assert_eq!(c.confirmed_cap_dbm, None);

        // TTL expiry revalidates even when still at 8 dBm.
        assert!(c.record_readback(8, 18, 200));
        assert!(c.record_readback(8, 18, 210));
        assert!(c.should_skip_write(8, 18, 210 + TX_POWER_CAP_TTL_SECS - 1));
        assert!(!c.should_skip_write(8, 18, 210 + TX_POWER_CAP_TTL_SECS));

        // Radio/BSS stop invalidates cache immediately.
        assert!(c.record_readback(8, 18, 1000));
        assert!(c.record_readback(8, 18, 1010));
        assert!(c.should_skip_write(8, 18, 1020));
        c.invalidate();
        assert!(!c.should_skip_write(8, 18, 1020));
    }

    #[test]
    fn mlan0_ifconfig_parser_distinguishes_up_down_and_unknown() {
        assert!(mlan_park_enabled(None));
        assert!(mlan_park_enabled(Some("")));
        assert!(mlan_park_enabled(Some("1")));
        assert!(mlan_park_enabled(Some("true")));
        assert!(!mlan_park_enabled(Some("0")));
        assert!(!mlan_park_enabled(Some("false")));
        assert!(!mlan_park_enabled(Some("OFF")));
        assert!(!mlan_park_enabled(Some("no")));

        // Real QNX 6.5.0 output from P5092/MU1329 (#182 004.zip).
        let up = "\
mlan0: flags=8843<UP,BROADCAST,RUNNING,SIMPLEX,MULTICAST> mtu 1500
\tssid \"\"
\taddress: 74:6f:f7:d7:79:ae
\tmedia: IEEE802.11 autoselect
\tstatus: no network
\tinet6 fe80::766f:f7ff:fed7:79ae%mlan0 prefixlen 64 scopeid 0x4
";
        assert_eq!(parse_mlan0_ifconfig(up), MlanStatus::Up);

        // Any UP mlan0 (even with SSID/status/inet) is parked while CarPlay AP runs.
        let up_with_client = "\
mlan0: flags=8843<UP,BROADCAST,RUNNING,SIMPLEX,MULTICAST> mtu 1500
\tssid MyHotspot
\tstatus: active
\tinet 192.168.43.12 netmask 0xffffff00 broadcast 192.168.43.255
";
        assert_eq!(parse_mlan0_ifconfig(up_with_client), MlanStatus::Up);

        // Leading stray stderr line ahead of header is tolerated.
        let with_stderr = format!("warning: stale hint\n{up}");
        assert_eq!(parse_mlan0_ifconfig(&with_stderr), MlanStatus::Up);

        // UP token must match exactly (not substring of e.g. DUPLEX).
        let down = "\
mlan0: flags=8842<BROADCAST,DUPLEX,RUNNING,SIMPLEX,MULTICAST> mtu 1500
\tssid \"\"
\tstatus: no network
";
        assert_eq!(parse_mlan0_ifconfig(down), MlanStatus::Down);

        // Missing header/flags or error output: fail closed to Unknown.
        assert_eq!(parse_mlan0_ifconfig("mlan0: no flags here\n"), MlanStatus::Unknown);
        assert_eq!(
            parse_mlan0_ifconfig("ifconfig: SIOCGIFFLAGS mlan0: No such device\n"),
            MlanStatus::Unknown
        );
        assert!(is_mlan0_absent_error("ifconfig: SIOCGIFFLAGS mlan0: No such device\n"));
        assert!(is_mlan0_absent_error("ifconfig: mlan0: Device does not exist"));
        assert!(!is_mlan0_absent_error("ifconfig: permission denied"));
    }

    /// Drive both controllers in the order used by monitor_on_qnx_with_signals.
    /// Supply passive snapshots and assume successful BSS/IE recovery on RecoverNow.
    struct WakeMonitor {
        watcher: PassiveUapWatcher,
        park: MlanParkController,
        snap: PassiveUapSnapshot,
        tick: u64,
        ready: bool,
    }

    impl WakeMonitor {
        fn streaming() -> Self {
            let snap = PassiveUapSnapshot {
                iface: Some(UapIfaceState { up: true, ifindex: 3 }),
                ..Default::default()
            };
            let mut monitor = Self {
                watcher: PassiveUapWatcher::new(snap),
                park: MlanParkController::new(true, false),
                snap,
                tick: 0,
                ready: true,
            };
            assert_eq!(monitor.step(true).1, MlanParkAction::None);
            assert_eq!(monitor.step(true).1, MlanParkAction::ParkIfUp);
            monitor.park.on_park_result(true, false);
            monitor
        }

        fn step(&mut self, media: bool) -> (PassiveUapAction, MlanParkAction) {
            self.tick += 1;
            let obs = self.watcher.observe(self.snap, self.tick, media);
            if matches!(
                obs,
                PassiveUapAction::Pause { .. }
                    | PassiveUapAction::DeferWhileStreaming { reason: Some(_), .. }
                    | PassiveUapAction::Settling { reason: Some(_), .. }
                    | PassiveUapAction::RecoverNow { reason: Some(_), .. }
            ) {
                self.park.on_uap_reset();
            }
            let steady = matches!(obs, PassiveUapAction::Steady { .. });
            let up = self.snap.iface.is_some_and(|iface| iface.up);
            let action = self.park.step(media, self.snap.standby, up && self.ready && steady, steady);
            match obs {
                PassiveUapAction::Pause { pause_bss: true, .. }
                | PassiveUapAction::Settling { .. } => self.ready = false,
                PassiveUapAction::RecoverNow { .. } => self.ready = true,
                _ => {}
            }
            (obs, action)
        }

        fn wake(&mut self) {
            self.snap.standby = true;
            assert!(matches!(self.step(false), (PassiveUapAction::Pause { .. }, MlanParkAction::None)));
            assert!(!self.park.should_restore_on_shutdown(true));
            self.snap.standby = false;
            self.snap.standby_wake_epoch += 1;
            for _ in 0..SETTLE_TICKS_STANDBY_WAKE {
                assert!(matches!(self.step(false), (PassiveUapAction::Settling { .. }, MlanParkAction::None)));
            }
            assert!(matches!(self.step(false), (PassiveUapAction::RecoverNow { .. }, MlanParkAction::None)));
            assert!(self.park.should_restore_on_shutdown(false));
        }
    }

    #[test]
    fn mlan_wake_rechecks_once_after_short_idle_and_restores_after_long_idle() {
        let mut missed = Vec::new();
        for idle in [0, 1, 11, 12, 13] {
            for flags in ["<UP,BROADCAST>", "<BROADCAST>"] {
                let mut m = WakeMonitor::streaming();
                m.wake();
                let mut status = parse_mlan0_ifconfig(&format!("mlan0: flags=0{flags}"));
                assert_ne!(status, MlanStatus::Unknown);
                for tick in 1..=idle {
                    let (obs, action) = m.step(false);
                    assert!(matches!(obs, PassiveUapAction::Steady { .. }));
                    if tick == 12 {
                        assert_eq!(action, MlanParkAction::RestoreIfDown);
                        // Already UP or successfully restored by ifconfig.
                        status = MlanStatus::Up;
                        m.park.on_restore_result(true, false);
                    } else {
                        assert_eq!(action, MlanParkAction::None);
                    }
                }
                assert_eq!(m.park.should_restore_on_shutdown(false), idle < 12);
                assert_eq!(m.step(true).1, MlanParkAction::None);
                let action = m.step(true).1;
                eprintln!("wake: idle={idle}, flags={flags}, second active tick={action:?}");
                if action != MlanParkAction::ParkIfUp {
                    missed.push((idle, flags, action));
                    continue;
                }
                // DOWN produces a no-op result. Ownership must survive it.
                m.park.on_park_result(status == MlanStatus::Up, false);
                for _ in 0..12 {
                    assert_eq!(m.step(true).1, MlanParkAction::None);
                }
                assert!(m.park.should_restore_on_shutdown(false));
                assert!(!m.park.should_restore_on_shutdown(true));
            }
        }
        assert!(missed.is_empty(), "missing mlan0 rechecks: {missed:?}");
    }

    #[test]
    fn mlan_wake_preserves_recheck_on_stream_abort_but_not_ordinary_media_blips() {
        let mut m = WakeMonitor::streaming();
        assert_eq!(m.step(false).1, MlanParkAction::None);
        for _ in 0..4 {
            assert_eq!(m.step(true).1, MlanParkAction::None);
        }
        m.wake();
        assert_eq!(m.step(true).1, MlanParkAction::None);
        assert_eq!(m.step(true).1, MlanParkAction::ParkIfUp);
        // UP readback, then media ends before the down command is issued.
        m.park.abort_park();
        assert_eq!(m.step(false).1, MlanParkAction::None);
        assert_eq!(m.step(true).1, MlanParkAction::None);
        assert_eq!(m.step(true).1, MlanParkAction::ParkIfUp);
        m.park.on_park_result(false, true);
        assert!(m.park.is_parked());
        assert!(!m.park.should_restore_on_shutdown(false));
    }

    #[test]
    fn mlan_park_controller_parks_once_and_restores_safely_without_standby_or_flap_races() {
        // Disabled controller never parks, but still restores a persisted marker.
        let mut off = MlanParkController::new(false, false);
        for _ in 0..10 {
            assert_eq!(off.step(true, false, true, true), MlanParkAction::None);
        }
        assert!(!off.should_restore_on_shutdown(false));

        let mut off_with_marker = MlanParkController::new(false, true);
        assert!(off_with_marker.should_restore_on_shutdown(false));
        for _ in 0..(MLAN_RESTORE_SETTLE_TICKS - 1) {
            assert_eq!(off_with_marker.step(false, false, true, true), MlanParkAction::None);
        }
        assert_eq!(
            off_with_marker.step(false, false, true, true),
            MlanParkAction::RestoreIfDown
        );
        off_with_marker.on_restore_result(true, false);
        assert!(!off_with_marker.is_parked());

        let mut c = MlanParkController::new(true, false);
        // Media active without park_quiet (e.g. uap0 settling/recovering) must not park.
        for _ in 0..5 {
            assert_eq!(c.step(true, false, false, false), MlanParkAction::None);
        }

        // 2 ticks (1.0 s) of media_active + park_quiet triggers one-shot ParkIfUp.
        assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::ParkIfUp);
        // Abort (e.g. stream ended mid-check) re-arms for retry.
        c.abort_park();
        assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::ParkIfUp);
        c.on_park_result(true, false);
        assert!(c.should_restore_on_shutdown(false));
        assert!(!c.should_restore_on_shutdown(true));

        // While streaming and steady, never parks again.
        for _ in 0..5 {
            assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        }

        // Mid-stream driver reload / uap reset arms a single recheck once park_quiet returns.
        c.on_uap_reset();
        assert_eq!(c.step(true, false, false, false), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::ParkIfUp);
        c.on_park_result(true, false);

        // Brief !media_active blip (< 6 s) does not restore.
        for _ in 0..4 {
            assert_eq!(c.step(false, false, true, true), MlanParkAction::None);
        }
        assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        assert!(c.should_restore_on_shutdown(false));

        // Standby and non-steady wake suppress restore.
        for _ in 0..15 {
            assert_eq!(c.step(false, true, false, false), MlanParkAction::None);
        }
        for _ in 0..15 {
            assert_eq!(c.step(false, false, false, false), MlanParkAction::None);
        }
        // Once !media_active && !standby && restore_quiet (even if park_quiet=false
        // due to RadioBackoff) for 12 ticks (6.0 s) -> RestoreIfDown.
        for _ in 0..(MLAN_RESTORE_SETTLE_TICKS - 1) {
            assert_eq!(c.step(false, false, false, true), MlanParkAction::None);
        }
        assert_eq!(c.step(false, false, false, true), MlanParkAction::RestoreIfDown);

        // Uncertain restore failure NEVER forgets parked_by_us; retries with 5s->15s->30s backoff.
        c.on_restore_result(false, false);
        assert!(c.is_parked());
        for _ in 0..9 {
            assert_eq!(c.step(false, false, false, true), MlanParkAction::None);
        }
        assert_eq!(c.step(false, false, false, true), MlanParkAction::RestoreIfDown);
        c.on_restore_result(false, false);
        assert!(c.is_parked());
        for _ in 0..29 {
            assert_eq!(c.step(false, false, false, true), MlanParkAction::None);
        }
        assert_eq!(c.step(false, false, false, true), MlanParkAction::RestoreIfDown);
        // Confirmed restore clears parked_by_us.
        c.on_restore_result(true, false);
        assert!(!c.is_parked());
        assert!(!c.should_restore_on_shutdown(false));
        for _ in 0..15 {
            assert_eq!(c.step(false, false, true, true), MlanParkAction::None);
        }

        // Already-Down/Unknown skip (parked=false) does NOT retry inside the same session.
        assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::ParkIfUp);
        c.on_park_result(false, false);
        for _ in 0..6 {
            assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        }
        // Next session re-arms after !media_active.
        assert_eq!(c.step(false, false, true, true), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        assert_eq!(c.step(true, false, true, true), MlanParkAction::ParkIfUp);
        // Timeout disables further commands permanently while preserving parked state if set.
        c.on_park_result(false, true);
        assert_eq!(c.step(false, false, true, true), MlanParkAction::None);
        for _ in 0..15 {
            assert_eq!(c.step(true, false, true, true), MlanParkAction::None);
        }
        assert!(!c.should_restore_on_shutdown(false));

        // Restore timeout preserves parked_by_us (marker stays for next generation)
        // while disabling further attempts in this stopped generation.
        let mut t = MlanParkController::new(true, true);
        t.on_restore_result(false, true);
        assert!(t.is_parked());
        assert!(!t.should_restore_on_shutdown(false));
        for _ in 0..15 {
            assert_eq!(t.step(false, false, true, true), MlanParkAction::None);
        }
    }
}
