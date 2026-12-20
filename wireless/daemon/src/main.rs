#[cfg(not(target_os = "nto"))]
use wireless_daemon::control::UnavailableAuth;
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
use wireless_daemon::control::AuthProvider;
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
use wireless_daemon::file_mfi::FileMfi;
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
use wireless_daemon::mfi::{MfiChip, SharedCertCache, qnx::QnxBus};
#[cfg(not(unix))]
use wireless_daemon::receiver_control::LoopbackReceiverControl;
#[cfg(unix)]
use wireless_daemon::si_control::ConfiguredReceiverControl;
#[cfg(target_os = "nto")]
use wireless_daemon::{net_diag, wifi_ie};
#[cfg(not(target_os = "nto"))]
use wireless_daemon::serve_stream_with_tunnel_server;
use wireless_daemon::{
    control::Config, iap_tunnel::TUNNEL_ADDR, receiver_control::ReceiverWorker,
};
use std::net::TcpListener;
#[cfg(target_os = "nto")]
use std::sync::{
    Arc,
    atomic::{AtomicBool, Ordering},
};
use std::time::{Duration, Instant};

/// Hardware chip or imported file identity, selected once at startup from
/// `CP_MFI_CERT_FILE`/`CP_MFI_KEY_FILE`. File mode never opens the I2C bus,
/// for units without the USB hub; otherwise the chip path is unchanged.
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
enum QnxAuthSource {
    Chip(QnxBus, SharedCertCache),
    File(FileMfi),
}

#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
impl QnxAuthSource {
    fn from_env() -> Result<Self, String> {
        if FileMfi::env_configured() {
            Ok(Self::File(FileMfi::from_env()?))
        } else {
            Ok(Self::Chip(QnxBus::from_env()?, SharedCertCache::default()))
        }
    }

    fn make_auth(&self) -> QnxAuth {
        match self {
            Self::Chip(bus, cache) => QnxAuth::Chip(MfiChip::with_shared_cache(
                bus.clone(),
                cache.clone(),
            )),
            Self::File(identity) => QnxAuth::File(identity.clone()),
        }
    }
}

#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
enum QnxAuth {
    Chip(MfiChip<QnxBus>),
    File(FileMfi),
}

#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
impl AuthProvider for QnxAuth {
    fn certificate(&mut self) -> Result<Vec<u8>, String> {
        match self {
            Self::Chip(auth) => auth.certificate(),
            Self::File(auth) => auth.certificate(),
        }
    }

    fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
        match self {
            Self::Chip(auth) => auth.sign(challenge),
            Self::File(auth) => auth.sign(challenge),
        }
    }
}

#[cfg(target_os = "nto")]
struct WifiIeGuard {
    bt_mac: [u8; 6],
    device_id: [u8; 6],
    active: Arc<AtomicBool>,
    bss_ready: Arc<AtomicBool>,
    monitor: Option<std::thread::JoinHandle<()>>,
}

#[cfg(target_os = "nto")]
impl WifiIeGuard {
    fn start(
        bt_mac: [u8; 6],
        device_id: [u8; 6],
        standby: Arc<AtomicBool>,
        standby_wake_epoch: Arc<std::sync::atomic::AtomicU32>,
        media_active: Arc<AtomicBool>,
    ) -> std::io::Result<Self> {
        let (started, applied_internet, initial_snapshot) = match wifi_ie::install_on_qnx_with_state(
            bt_mac,
            device_id,
            Some(standby.as_ref()),
            Some(standby_wake_epoch.as_ref()),
        ) {
            Ok(state) => state,
            Err(error) => {
                let _ = wifi_ie::remove_on_qnx(bt_mac, device_id);
                return Err(std::io::Error::other(error));
            }
        };
        let active = Arc::new(AtomicBool::new(true));
        let bss_ready = Arc::new(AtomicBool::new(started));
        let monitor_active = Arc::clone(&active);
        let monitor_bss = Arc::clone(&bss_ready);
        let monitor = match std::thread::Builder::new()
            .name("mhi2q-wifi-ie".into())
            .spawn(move || {
                struct FailOpenOnExit<'a>(&'a AtomicBool, bool);
                impl Drop for FailOpenOnExit<'_> {
                    fn drop(&mut self) {
                        if self.1 {
                            self.0.store(true, Ordering::Release);
                        }
                    }
                }
                let mut guard = FailOpenOnExit(&monitor_bss, true);
                match wifi_ie::monitor_on_qnx_with_signals(
                    bt_mac,
                    device_id,
                    &monitor_active,
                    Some(&monitor_bss),
                    applied_internet,
                    initial_snapshot,
                    Some(standby.as_ref()),
                    Some(standby_wake_epoch.as_ref()),
                    Some(media_active.as_ref()),
                ) {
                    Ok(()) => {
                        // Clean shutdown requested via monitor_active=false.
                        guard.1 = false;
                    }
                    Err(error) => {
                        wireless_daemon::wlog!("[wifi-ie] monitor stopped: {error}");
                        // Guard fails monitor_bss open on error or panic so reconnect never freezes.
                    }
                }
            }) {
            Ok(monitor) => monitor,
            Err(error) => {
                let _ = wifi_ie::remove_on_qnx(bt_mac, device_id);
                return Err(error);
            }
        };
        if net_diag::diag_enabled(std::env::var("CP_NET_DIAG").ok().as_deref()) {
            let diag_active = Arc::clone(&active);
            if let Err(error) = std::thread::Builder::new()
                .name("mhi2q-net-diag".into())
                .spawn(move || net_diag::monitor_on_qnx(&diag_active))
            {
                wireless_daemon::wlog!("[wifi-net] net_diag thread skipped: {error}");
            }
        }
        Ok(Self {
            bt_mac,
            device_id,
            active,
            bss_ready,
            monitor: Some(monitor),
        })
    }
}

#[cfg(target_os = "nto")]
struct WanDhcpGuardCleanup;

#[cfg(target_os = "nto")]
impl Drop for WanDhcpGuardCleanup {
    fn drop(&mut self) {
        wifi_ie::release_wan_dhcp_guard_on_qnx();
    }
}

#[cfg(target_os = "nto")]
impl Drop for WifiIeGuard {
    fn drop(&mut self) {
        self.active.store(false, Ordering::Release);
        if let Some(monitor) = self.monitor.take() {
            if monitor.join().is_err() {
                wireless_daemon::wlog!("[wifi-ie] monitor panicked");
            }
        }
        wifi_ie::release_wan_dhcp_guard_on_qnx();
        match wifi_ie::remove_on_qnx(self.bt_mac, self.device_id) {
            Ok(()) => {}
            Err(error) => wireless_daemon::wlog!("[wifi-ie] cleanup error: {error}"),
        }
    }
}

fn main() -> std::io::Result<()> {
    wireless_daemon::log::init();
    let argument = std::env::args().nth(1);
    #[cfg(target_os = "nto")]
    if argument.as_deref() == Some("--clear-ie") {
        let bt = std::env::var("CP_BT_MAC").map_err(std::io::Error::other)?;
        let device_id = std::env::var("CP_DEVICE_ID").map_err(std::io::Error::other)?;
        return wifi_ie::remove_on_qnx(
            wifi_ie::parse_mac(&bt).map_err(std::io::Error::other)?,
            wifi_ie::parse_mac(&device_id).map_err(std::io::Error::other)?,
        )
        .map_err(std::io::Error::other);
    }
    if argument.as_deref() == Some("--probe-mfi") {
        #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
        {
            let bus = QnxBus::from_env().map_err(std::io::Error::other)?;
            let mut chip = MfiChip::new(bus);
            let cert = chip.certificate().map_err(std::io::Error::other)?;
            if !wireless_daemon::file_mfi::der_is_exact_sequence(&cert) {
                return Err(std::io::Error::other(
                    "hardware MFi chip returned non-DER certificate",
                ));
            }
            wireless_daemon::wlog!("[mfi-probe] hardware MFi chip present (cert {}B)", cert.len());
            return Ok(());
        }
        #[cfg(any(not(target_os = "nto"), feature = "native-api-lab"))]
        {
            return Err(std::io::Error::other(
                "hardware MFi probe is only available on QNX",
            ));
        }
    }
    if argument.as_deref() == Some("--check-mfi") {
        let identity =
            wireless_daemon::file_mfi::FileMfi::from_env().map_err(std::io::Error::other)?;
        wireless_daemon::wlog!(
            "[mfi-check] valid {} identity (cert {}B)",
            identity.key_type().as_str(),
            identity.certificate_len(),
        );
        return Ok(());
    }
    if argument.as_deref() == Some("--check-config") {
        let config = Config::from_env().map_err(std::io::Error::other)?;
        #[cfg(unix)]
        let _ = ConfiguredReceiverControl::from_env(config.airplay_port)?;
        #[cfg(target_os = "nto")]
        {
            #[cfg(not(feature = "native-api-lab"))]
            let _ = QnxAuthSource::from_env().map_err(std::io::Error::other)?;
            wifi_ie::monitor_seconds_from_env().map_err(std::io::Error::other)?;
            wifi_ie::parse_mac(&config.device_id).map_err(std::io::Error::other)?;
            wifi_ie::WifiIeConfig::from_env().map_err(std::io::Error::other)?;
        }
        #[cfg(not(target_os = "nto"))]
        let _ = config;
        return Ok(());
    }
    if argument.is_some() {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidInput,
            "unknown daemon argument",
        ));
    }
    let config = Config::from_env().map_err(std::io::Error::other)?;
    #[cfg(target_os = "nto")]
    wifi_ie::monitor_seconds_from_env().map_err(std::io::Error::other)?;
    #[cfg(unix)]
    let receiver_control = ConfiguredReceiverControl::from_env(config.airplay_port)?;
    #[cfg(not(unix))]
    let receiver_control = LoopbackReceiverControl::new(config.airplay_port)?;
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let auth_source = {
        let source = QnxAuthSource::from_env().map_err(std::io::Error::other)?;
        if let QnxAuthSource::File(identity) = &source {
            wireless_daemon::wlog!(
                "[mfi] file identity active ({}, cert {}B); I2C chip not used",
                identity.key_type().as_str(),
                identity.certificate_len(),
            );
        }
        source
    };
    let receiver = ReceiverWorker::new(receiver_control);
    // Reserve the transport before starting settings_client or advertising
    // wireless CarPlay. If another daemon owns the port, startup fails without
    // touching /tmp/dhcp2.opts or leaving a fresh Wi-Fi IE.
    let listener = TcpListener::bind("127.0.0.1:57342")?;
    let _ = listener.set_nonblocking(true);
    wireless_daemon::wlog!("[bridge] listening on 127.0.0.1:57342");
    #[cfg(target_os = "nto")]
    let _wan_dhcp_guard = {
        wifi_ie::sync_wan_dhcp_guard_on_qnx();
        WanDhcpGuardCleanup
    };
    wireless_daemon::settings_client::start(receiver.policy_sender());
    let tunnel_listener = match TcpListener::bind(TUNNEL_ADDR) {
        Ok(l) => {
            let _ = l.set_nonblocking(true);
            wireless_daemon::wlog!("[iap-tunnel] listening on {TUNNEL_ADDR}");
            Some(l)
        }
        Err(error) => {
            wireless_daemon::wlog!("[iap-tunnel] bind {TUNNEL_ADDR} failed (continuing without Wi-Fi iAPChannel): {error}");
            None
        }
    };
    let daemon_start = Instant::now();
    let policy_path = std::path::PathBuf::from(
        std::env::var("CARPLAY_SI_POLICY_PATH")
            .unwrap_or_else(|_| "/mnt/persist/carplay/wireless_policy.conf".into()),
    );
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let mut tunnel = wireless_daemon::iap_tunnel::TunnelServer::<QnxAuth>::default();
    #[cfg(all(target_os = "nto", feature = "native-api-lab"))]
    let mut tunnel = wireless_daemon::iap_tunnel::TunnelServer::<wireless_daemon::native_api_mfi::NativeApiMfi>::default();
    #[cfg(not(target_os = "nto"))]
    let mut tunnel = wireless_daemon::iap_tunnel::TunnelServer::<UnavailableAuth>::default();
    // Keep Wi-Fi IE + WMM/TX power tuning daemon-lifetime (once per process, never
    // torn down and re-applied mid-stream when btstack reconnects after iAP2 link dead).
    #[cfg(target_os = "nto")]
    let mut wifi_ie_guard: Option<WifiIeGuard> = None;
    #[cfg(target_os = "nto")]
    let mut next_pre_guard_sync_ms: u64 = 500;
    loop {
        let mut stream = match listener.accept() {
            Ok((stream, _)) => {
                let _ = stream.set_nonblocking(false);
                stream
            }
            Err(error) if error.kind() == std::io::ErrorKind::WouldBlock => {
                // Keep Wi-Fi iAPChannel tunnel alive even while no BT graft is connected!
                let now_ms = daemon_start.elapsed().as_millis() as u64;
                #[cfg(target_os = "nto")]
                if wifi_ie_guard.is_none() && now_ms >= next_pre_guard_sync_ms {
                    next_pre_guard_sync_ms = now_ms.saturating_add(500);
                    wifi_ie::sync_wan_dhcp_guard_on_qnx();
                }
                #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
                let mut auth_factory = || auth_source.make_auth();
                #[cfg(all(target_os = "nto", feature = "native-api-lab"))]
                let mut auth_factory = || wireless_daemon::native_api_mfi::NativeApiMfi;
                #[cfg(not(target_os = "nto"))]
                let mut auth_factory = || UnavailableAuth;
                tunnel.poll(tunnel_listener.as_ref(), now_ms, &config, &mut auth_factory, &receiver);
                while let Some((key, name)) = receiver.try_renamed_peer() {
                    wireless_daemon::save_peer_name(&policy_path, &key, &name);
                }
                while let Some(key) = receiver.try_forgotten_peer() {
                    wireless_daemon::wlog!("[wireless] forgetting peer while idle: {key}");
                    wireless_daemon::remove_peer_name(&policy_path, &key);
                }
                while receiver.try_wake() {}
                while let Some((gen_id, frame)) = receiver.try_outgoing() {
                    let _ = tunnel.send_control(gen_id, frame, now_ms);
                }
                std::thread::sleep(Duration::from_millis(20));
                continue;
            }
            Err(error) => {
                wireless_daemon::wlog!("[bridge] accept error: {error}");
                if error.kind() != std::io::ErrorKind::Interrupted {
                    std::thread::sleep(Duration::from_millis(50));
                }
                continue;
            }
        };
        let _ = stream.set_nodelay(true);
        if let Err(error) = stream
            .set_read_timeout(Some(Duration::from_millis(20)))
            .and_then(|()| stream.set_write_timeout(Some(Duration::from_secs(2))))
        {
            wireless_daemon::wlog!("[bridge] stream timeout setup failed: {error}");
            continue;
        }
        #[cfg(target_os = "nto")]
        if wifi_ie_guard.is_none() {
            #[cfg(not(feature = "native-api-lab"))]
            if !(config.ip_address == "127.0.0.1"
                && std::env::var("MHI2Q_PHONE_QEMU_FACTORY_FIXTURE").as_deref() == Ok("1"))
            {
                wireless_daemon::verify_wireless_ap(&config)?;
            }
            let device_id =
                wifi_ie::parse_mac(&config.device_id).map_err(std::io::Error::other)?;
            wifi_ie_guard = Some(WifiIeGuard::start(
                config.bt_mac,
                device_id,
                receiver.standby_flag(),
                receiver.standby_wake_epoch_flag(),
                receiver.media_active_flag(),
            )?);
        }
        #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
        let auth_factory = || auth_source.make_auth();
        #[cfg(all(target_os = "nto", feature = "native-api-lab"))]
        let auth_factory = || wireless_daemon::native_api_mfi::NativeApiMfi;
        #[cfg(target_os = "nto")]
        let result = wireless_daemon::serve_stream_with_tunnel_and_bss(
            &mut stream,
            || daemon_start.elapsed().as_millis() as u64,
            &config,
            auth_factory,
            &receiver,
            tunnel_listener.as_ref(),
            &mut tunnel,
            wifi_ie_guard.as_ref().map(|guard| guard.bss_ready.as_ref()),
        );
        #[cfg(not(target_os = "nto"))]
        let result = serve_stream_with_tunnel_server(
            &mut stream,
            || daemon_start.elapsed().as_millis() as u64,
            &config,
            || UnavailableAuth,
            &receiver,
            tunnel_listener.as_ref(),
            &mut tunnel,
        );
        let reset_err = receiver.reset().err();
        let peer_err = receiver.set_peer(None).err();
        if let Some(error) = reset_err {
            return Err(error);
        }
        if let Some(error) = peer_err {
            return Err(error);
        }
        if let Err(error) = result {
            wireless_daemon::wlog!("[bridge] session ended: {error}");
        }
    }
}
