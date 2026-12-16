//! Disposable QEMU probe for the QNX custom-IE install and restore path.
#[cfg(target_os = "nto")]
fn main() {
    use wireless_daemon::wifi_ie;
    use std::sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
    };
    use std::time::Duration;

    let bt_mac = [0, 1, 2, 3, 4, 5];
    let ap_mac = [6, 7, 8, 9, 10, 11];
    if std::env::var_os("MHI2Q_QEMU_UAPUTL_HANG").is_some() {
        let marker = std::path::Path::new("/tmp/carplay_wifi_control.pending");
        let pending = marker.exists();
        let start = std::time::Instant::now();
        let error = wifi_ie::install_on_qnx(bt_mac, ap_mac).unwrap_err();
        assert!(error.starts_with("wifi control stopped:"), "{error}");
        assert!(marker.exists());
        assert!(start.elapsed() < Duration::from_secs(if pending { 1 } else { 5 }));
        assert!(
            wifi_ie::remove_on_qnx(bt_mac, ap_mac)
                .unwrap_err()
                .starts_with("wifi control stopped:")
        );
        eprintln!(
            "[wifi-ie-qemu] {}=ok",
            if pending {
                "quarantine across generation"
            } else {
                "timeout and no retry"
            }
        );
        return;
    }
    let read_stats = || -> (u32, u32, u32, u32, u32) {
        let raw = std::fs::read("/dev/shmem/wifi_ie_probe_state").expect("read probe state");
        assert!(raw.len() >= 20, "short probe state: {}", raw.len());
        let u = |i: usize| u32::from_ne_bytes(raw[i..i + 4].try_into().unwrap());
        (u(0), u(4), u(8), u(12), u(16))
    };
    let fmt_stats = |(queries, sets, clears, present, unavailable): (u32, u32, u32, u32, u32)| {
        format!("sets={sets} clears={clears} queries={queries} present={present} unavailable={unavailable}")
    };
    wifi_ie::install_on_qnx(bt_mac, ap_mac).expect("initial custom IE install");
    let initial_stats = read_stats();
    eprintln!("[wifi-ie-qemu] initial=ok");
    let active = Arc::new(AtomicBool::new(true));
    let monitor_active = Arc::clone(&active);
    let monitor = std::thread::spawn(move || {
        wifi_ie::monitor_on_qnx(bt_mac, ap_mac, &monitor_active).expect("custom IE monitor");
    });
    // PassiveUapWatcher must not issue periodic uaputl queries while idle.
    std::thread::sleep(Duration::from_secs(2));
    let idle_stats = read_stats();
    assert_eq!(idle_stats, initial_stats, "unexpected idle poll: {}", fmt_stats(idle_stats));
    eprintln!("[wifi-ie-qemu] idle_zero_poll=ok");
    // Writing /tmp/uaputl.cfg mimics ConMan/start-ap.sh restarting uap0; after
    // the passive watcher settles, query #(delay+3) trips fake_uaputl's reset.
    // Poll /dev/shmem/wifi_ie_probe_state directly so we never race the
    // monitor's /tmp/carplay_wifi_control.pending lease.
    std::fs::write("/tmp/uaputl.cfg", "SSID=QemuCarPlay\n").expect("write /tmp/uaputl.cfg");
    let deadline = std::time::Instant::now() + Duration::from_secs(10);
    let mut restored = read_stats();
    while std::time::Instant::now() < deadline {
        std::thread::sleep(Duration::from_millis(250));
        restored = read_stats();
        if restored.1 == 2 && restored.2 == 0 && restored.3 == 1 {
            break;
        }
    }
    eprintln!("[wifi-ie-qemu] {}", fmt_stats(restored));
    assert!(restored.1 == 2 && restored.2 == 0 && restored.3 == 1);
    eprintln!("[wifi-ie-qemu] restore=ok");
    active.store(false, Ordering::Release);
    monitor.join().expect("custom IE monitor join");
    wifi_ie::remove_on_qnx(bt_mac, ap_mac).expect("remove owned custom IE");
    let after = read_stats();
    eprintln!("[wifi-ie-qemu] after removal {}", fmt_stats(after));
    assert!(after.1 == 2 && after.2 == 1 && after.3 == 0);
    eprintln!("[wifi-ie-qemu] removal=ok");
}

#[cfg(not(target_os = "nto"))]
fn main() {
    panic!("the Wi-Fi IE QEMU probe requires QNX");
}
