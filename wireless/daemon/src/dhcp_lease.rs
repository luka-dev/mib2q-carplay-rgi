//! Remember the phone's Wi-Fi address across an MMI boot.
//!
//! Stock dnsmasq keeps its leases on /ramdisk. After a boot it silently ignores
//! a phone that asks for its previous address, and the phone waits about 4 s
//! before it starts over. When the phone opens its Wi-Fi iAP channel we copy
//! the live leases to /mnt/persist; `wireless_si_runtime.sh` puts them back
//! before dnsmasq starts, so the first request is answered at once.

use std::path::Path;

pub const LEASES_PATH: &str = "/ramdisk/dnsmasq.leases";
pub const SAVED_PATH: &str = "/mnt/persist/carplay/dnsmasq.leases";
/// The car's clock starts at 0 on every boot, so this is 2 minutes after it:
/// long enough for a cold start, and a phone that stayed home drops out soon.
const EXPIRES: &str = "120";
const MAX_SAVED: usize = 4;

fn hex_pairs(text: &str) -> Option<usize> {
    let mut count = 0;
    for part in text.split(':') {
        if part.len() != 2 || !part.bytes().all(|b| b.is_ascii_hexdigit()) {
            return None;
        }
        count += 1;
    }
    Some(count)
}

/// `(mac, ip, line with the fixed expiry)` for a well-formed IPv4 lease only:
/// dnsmasq reads the result back at boot.
fn parse(line: &str) -> Option<(String, std::net::Ipv4Addr, String)> {
    let f: Vec<&str> = line.split_ascii_whitespace().collect();
    if f.len() != 5 || f[0].parse::<u64>().is_err() || hex_pairs(f[1]) != Some(6) {
        return None;
    }
    let ip: std::net::Ipv4Addr = f[2].parse().ok()?;
    let host_ok = f[3] == "*"
        || (f[3].len() <= 63 && f[3].bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-'));
    let id_ok = f[4] == "*" || matches!(hex_pairs(f[4]), Some(n) if n <= 64);
    (host_ok && id_ok).then(|| {
        let line = format!("{EXPIRES} {} {ip} {} {}\n", f[1], f[3], f[4]);
        (f[1].to_ascii_lowercase(), ip, line)
    })
}

/// Live leases first, then saved ones for other phones and other addresses.
fn merge(live: &str, saved: &str) -> String {
    let mut kept: Vec<(String, std::net::Ipv4Addr, String)> = Vec::new();
    for lease in live.lines().chain(saved.lines()).filter_map(parse) {
        if kept.len() < MAX_SAVED && !kept.iter().any(|k| k.0 == lease.0 || k.1 == lease.1) {
            kept.push(lease);
        }
    }
    kept.into_iter().map(|k| k.2).collect()
}

/// Writes only when a phone or address is new, so normal drives never touch flash.
pub fn remember(leases: &Path, saved: &Path) -> std::io::Result<bool> {
    let live = std::fs::read_to_string(leases)?;
    if live.lines().filter_map(parse).next().is_none() {
        return Ok(false);
    }
    let old = std::fs::read_to_string(saved).unwrap_or_default();
    let new = merge(&live, &old);
    let same = |a: &str, b: &str| {
        let (mut a, mut b): (Vec<_>, Vec<_>) = (a.lines().collect(), b.lines().collect());
        a.sort_unstable();
        b.sort_unstable();
        a == b
    };
    if same(&new, &old) {
        return Ok(false);
    }
    let tmp = saved.with_extension("leases.tmp");
    std::fs::write(&tmp, &new)?;
    std::fs::rename(&tmp, saved)?;
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;

    const PHONE: &str = "187 02:00:5e:10:00:01 10.173.189.88 iPhone 01:02:00:5e:10:00:01\n";
    const SAVED: &str = "120 02:00:5e:10:00:01 10.173.189.88 iPhone 01:02:00:5e:10:00:01\n";

    #[test]
    fn remembers_once_and_merges_phones() {
        let dir = std::env::temp_dir().join(format!("mhi2q-dhcp-lease-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let (live, saved) = (dir.join("live"), dir.join("dnsmasq.leases"));
        assert!(remember(&live, &saved).is_err(), "no lease file");
        std::fs::write(&live, "").unwrap();
        assert!(!remember(&live, &saved).unwrap() && !saved.exists());
        std::fs::write(&live, PHONE).unwrap();
        assert!(remember(&live, &saved).unwrap());
        assert_eq!(std::fs::read_to_string(&saved).unwrap(), SAVED);
        // Same phone, later expiry: no flash write.
        std::fs::write(&live, PHONE.replace("187", "999")).unwrap();
        assert!(!remember(&live, &saved).unwrap());
        // Second phone is added; coming back to the first one writes nothing.
        let second = "200 aa:bb:cc:dd:ee:ff 10.173.189.20 * *\n";
        std::fs::write(&live, second).unwrap();
        assert!(remember(&live, &saved).unwrap());
        assert_eq!(std::fs::read_to_string(&saved).unwrap(),
            format!("120 aa:bb:cc:dd:ee:ff 10.173.189.20 * *\n{SAVED}"));
        std::fs::write(&live, PHONE).unwrap();
        assert!(!remember(&live, &saved).unwrap());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn drops_bad_lines_and_conflicts() {
        for bad in ["", "duid 00:01", "x 02:00:5e:10:00:01 10.0.0.1 a *", "1 02:00 10.0.0.1 a *",
            "1 02:00:5e:10:00:01 fe80::1 a *", "1 02:00:5e:10:00:01 10.0.0.1 a$b *",
            "1 02:00:5e:10:00:01 10.0.0.1 a", "1 02:00:5e:10:00:01 10.0.0.1 a zz"] {
            assert!(parse(bad).is_none(), "{bad}");
        }
        let taken = "120 aa:bb:cc:dd:ee:ff 10.173.189.88 * *\n";
        assert_eq!(merge(PHONE, taken), SAVED, "same address: the live phone wins");
        let many: String = (1..9).map(|i| format!("1 00:00:00:00:00:0{i} 10.0.0.{i} * *\n")).collect();
        assert_eq!(merge(&many, SAVED).lines().count(), MAX_SAVED);
    }
}
