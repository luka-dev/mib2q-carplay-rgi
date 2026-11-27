#[cfg(not(target_os = "nto"))]
use mhi2q_wireless_daemon::control::UnavailableAuth;
#[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
use mhi2q_wireless_daemon::mfi::{MfiChip, SharedCertCache, qnx::QnxBus};
#[cfg(not(unix))]
use mhi2q_wireless_daemon::receiver_control::LoopbackReceiverControl;
#[cfg(unix)]
use mhi2q_wireless_daemon::si_control::ConfiguredReceiverControl;
#[cfg(target_os = "nto")]
use mhi2q_wireless_daemon::wifi_ie;
use mhi2q_wireless_daemon::{
    control::Config, iap_tunnel::TUNNEL_ADDR, receiver_control::ReceiverWorker,
    serve_stream_with_tunnel_server,
};
use std::net::TcpListener;
#[cfg(target_os = "nto")]
use std::sync::{
    Arc,
    atomic::{AtomicBool, Ordering},
};
use std::time::{Duration, Instant};

fn main() -> std::io::Result<()> {
    let argument = std::env::args().nth(1);
    #[cfg(target_os = "nto")]
    if argument.as_deref() == Some("--clear-ie") {
        let bt = std::env::var("MHI2Q_CP_BT_MAC").map_err(std::io::Error::other)?;
        let device_id = std::env::var("MHI2Q_CP_DEVICE_ID").map_err(std::io::Error::other)?;
        return wifi_ie::remove_on_qnx(
            wifi_ie::parse_mac(&bt).map_err(std::io::Error::other)?,
            wifi_ie::parse_mac(&device_id).map_err(std::io::Error::other)?,
        )
        .map_err(std::io::Error::other);
    }
    if argument.as_deref() == Some("--check-config") {
        let config = Config::from_env().map_err(std::io::Error::other)?;
        #[cfg(unix)]
        let _ = ConfiguredReceiverControl::from_env(config.airplay_port)?;
        #[cfg(target_os = "nto")]
        {
            #[cfg(not(feature = "native-api-lab"))]
            QnxBus::from_env().map_err(std::io::Error::other)?;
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
    let (mfi_bus, mfi_cert_cache) = (
        QnxBus::from_env().map_err(std::io::Error::other)?,
        SharedCertCache::default(),
    );
    let receiver = ReceiverWorker::new(receiver_control);
    // Reserve the transport before advertising wireless CarPlay. If another
    // daemon owns the port, startup fails without leaving a fresh Wi-Fi IE.
    let listener = TcpListener::bind("127.0.0.1:57342")?;
    let _ = listener.set_nonblocking(true);
    eprintln!("[bridge] listening on 127.0.0.1:57342");
    let tunnel_listener = match TcpListener::bind(TUNNEL_ADDR) {
        Ok(l) => {
            let _ = l.set_nonblocking(true);
            eprintln!("[iap-tunnel] listening on {TUNNEL_ADDR}");
            Some(l)
        }
        Err(error) => {
            eprintln!("[iap-tunnel] bind {TUNNEL_ADDR} failed (continuing without Wi-Fi iAPChannel): {error}");
            None
        }
    };
    let daemon_start = Instant::now();
    let policy_path = std::path::PathBuf::from(
        std::env::var("MHI2Q_SI_POLICY_PATH")
            .unwrap_or_else(|_| "/mnt/persist/mhi2q-carplay/wireless_policy.conf".into()),
    );
    #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
    let mut tunnel = mhi2q_wireless_daemon::iap_tunnel::TunnelServer::<MfiChip<QnxBus>>::default();
    #[cfg(all(target_os = "nto", feature = "native-api-lab"))]
    let mut tunnel = mhi2q_wireless_daemon::iap_tunnel::TunnelServer::<mhi2q_wireless_daemon::native_api_mfi::NativeApiMfi>::default();
    #[cfg(not(target_os = "nto"))]
    let mut tunnel = mhi2q_wireless_daemon::iap_tunnel::TunnelServer::<UnavailableAuth>::default();
    loop {
        let mut stream = match listener.accept() {
            Ok((stream, _)) => {
                let _ = stream.set_nonblocking(false);
                stream
            }
            Err(error) if error.kind() == std::io::ErrorKind::WouldBlock => {
                // Keep Wi-Fi iAPChannel tunnel alive even while no BT graft is connected!
                let now_ms = daemon_start.elapsed().as_millis() as u64;
                #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
                let mut auth_factory = || MfiChip::with_shared_cache(mfi_bus.clone(), mfi_cert_cache.clone());
                #[cfg(all(target_os = "nto", feature = "native-api-lab"))]
                let mut auth_factory = || mhi2q_wireless_daemon::native_api_mfi::NativeApiMfi;
                #[cfg(not(target_os = "nto"))]
                let mut auth_factory = || UnavailableAuth;
                tunnel.poll(tunnel_listener.as_ref(), now_ms, &config, &mut auth_factory, &receiver);
                while let Some((key, name)) = receiver.try_renamed_peer() {
                    mhi2q_wireless_daemon::save_peer_name(&policy_path, &key, &name);
                }
                while let Some((gen_id, frame)) = receiver.try_outgoing() {
                    let _ = tunnel.send_control(gen_id, frame, now_ms);
                }
                std::thread::sleep(Duration::from_millis(20));
                continue;
            }
            Err(error) => {
                eprintln!("[bridge] accept error: {error}");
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
            eprintln!("[bridge] stream timeout setup failed: {error}");
            continue;
        }
        #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
        if !(config.ip_address == "127.0.0.1"
            && std::env::var("MHI2Q_PHONE_QEMU_FACTORY_FIXTURE").as_deref() == Ok("1"))
        {
            mhi2q_wireless_daemon::verify_wireless_ap(&config)?;
        }
        #[cfg(target_os = "nto")]
        let (ie_active, ie_monitor) = {
            let bt_mac = config.bt_mac;
            let device_id = wifi_ie::parse_mac(&config.device_id).map_err(std::io::Error::other)?;
            if let Err(error) = wifi_ie::install_on_qnx(bt_mac, device_id) {
                let _ = wifi_ie::remove_on_qnx(bt_mac, device_id);
                return Err(std::io::Error::other(error));
            }
            let active = Arc::new(AtomicBool::new(true));
            let monitor_active = Arc::clone(&active);
            let monitor = match std::thread::Builder::new()
                .name("mhi2q-wifi-ie".into())
                .spawn(move || {
                    if let Err(error) = wifi_ie::monitor_on_qnx(bt_mac, device_id, &monitor_active)
                    {
                        eprintln!("[wifi-ie] monitor stopped: {error}");
                    }
                }) {
                Ok(monitor) => monitor,
                Err(error) => {
                    let _ = wifi_ie::remove_on_qnx(bt_mac, device_id);
                    return Err(error);
                }
            };
            (active, monitor)
        };
        #[cfg(all(target_os = "nto", not(feature = "native-api-lab")))]
        let auth_factory = || MfiChip::with_shared_cache(mfi_bus.clone(), mfi_cert_cache.clone());
        #[cfg(all(target_os = "nto", feature = "native-api-lab"))]
        let auth_factory = || mhi2q_wireless_daemon::native_api_mfi::NativeApiMfi;
        #[cfg(target_os = "nto")]
        let result = serve_stream_with_tunnel_server(
            &mut stream,
            || daemon_start.elapsed().as_millis() as u64,
            &config,
            auth_factory,
            &receiver,
            tunnel_listener.as_ref(),
            &mut tunnel,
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
        #[cfg(target_os = "nto")]
        {
            ie_active.store(false, Ordering::Release);
            if ie_monitor.join().is_err() {
                eprintln!("[wifi-ie] monitor panicked");
            }
            match wifi_ie::parse_mac(&config.device_id)
                .and_then(|id| wifi_ie::remove_on_qnx(config.bt_mac, id))
            {
                Ok(()) => {}
                Err(error) => eprintln!("[wifi-ie] cleanup error: {error}"),
            }
        }
        if let Some(error) = reset_err {
            return Err(error);
        }
        if let Some(error) = peer_err {
            return Err(error);
        }
        if let Err(error) = result {
            eprintln!("[bridge] session ended: {error}");
        }
    }
}
