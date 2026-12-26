//! Wi-Fi iAP2-over-CarPlay tunnel server (`127.0.0.1:57344`).
//!
//! `hook/wireless/iap_channel.c` relays raw iAP2 link bytes here from AirPlay
//! DataStream type 130 (`E9459FD0-BCAD-4C45-820F-1E72447EF2F2`) and
//! `iAPSendMessage` commands, and forwards our outbound bytes back to iPhone
//! via `AirPlayReceiverSessionSendCommand("iAPSendMessage")`.
//!
//! Runs the exact same `iap2_link::LinkEngine` + `control::ControlMachine`
//! (real MFi auth + Identification + RGI/PASCD/VehicleStatus/NowPlaying/CoverArt)
//! over Wi-Fi so Bluetooth can be disabled cleanly on `disableBluetooth`!

use crate::control::{
    AuthProvider, Config, ControlMachine, CsmReader, LOCATION_INFORMATION, Phase, message_id,
};
use crate::file_transfer::Transfers;
use crate::receiver_control::{ReceiverWorker, TUNNEL_GEN_BASE};
use iap2_link::{
    CONTROL_SESSION_ID, Event, FILE_TRANSFER_SESSION_ID, LinkConfig, LinkEngine, LinkState,
};
use std::collections::VecDeque;
use std::io::{self, Read, Write};
use std::net::{TcpListener, TcpStream};

pub const TUNNEL_ADDR: &str = "127.0.0.1:57344";
/// Cap local loopback buffering for ephemeral 0xFFFB telemetry so a temporary
/// stall cannot grow `tx_buf` unbounded or overflow `iap2-link`'s TX queue.
const MAX_LOCATION_TX_BUF: usize = 16 * 1024;

struct ActiveTunnel<A: AuthProvider> {
    generation: u32,
    stream: TcpStream,
    engine: LinkEngine,
    machine: ControlMachine<A>,
    csm_reader: CsmReader,
    transfers: Transfers,
    tx_buf: VecDeque<u8>,
    authenticated: bool,
    subscribed: bool,
    location_tx_count: u64,
    location_drop_count: u64,
}

impl<A: AuthProvider> ActiveTunnel<A> {
    fn new(generation: u32, stream: TcpStream, config: Config, auth: A, now_ms: u64) -> Self {
        let _ = stream.set_nodelay(true);
        let _ = stream.set_nonblocking(true);
        // Match LIVI livi_sock.rs:328-334: Wi-Fi iAPChannel uses control_version=2,
        // max_outgoing=4, zero_ack=true, and the accessory initiates detection!
        let link_cfg = LinkConfig {
            max_outgoing: 4,
            control_version: 2,
            zero_ack: true,
            ..LinkConfig::default()
        };
        let mut engine = LinkEngine::new(link_cfg);
        engine.start(true, now_ms);
        let mut tx_buf = VecDeque::new();
        tx_buf.extend(engine.take_output());
        Self {
            generation,
            stream,
            engine,
            machine: ControlMachine::new_for_tunnel(config, auth),
            csm_reader: CsmReader::default(),
            transfers: Transfers::default(),
            tx_buf,
            authenticated: false,
            subscribed: false,
            location_tx_count: 0,
            location_drop_count: 0,
        }
    }

    fn flush_tx(&mut self) -> io::Result<()> {
        while !self.tx_buf.is_empty() {
            let (slice, _) = self.tx_buf.as_slices();
            match self.stream.write(slice) {
                Ok(0) => {
                    return Err(io::Error::new(
                        io::ErrorKind::WriteZero,
                        "iAPChannel tunnel closed during write",
                    ));
                }
                Ok(n) => {
                    self.tx_buf.drain(..n);
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }

    fn send_control(&mut self, frame: Vec<u8>, now_ms: u64) {
        if self.engine.state() != LinkState::Normal {
            return;
        }
        match message_id(&frame).ok() {
            Some(LOCATION_INFORMATION) => {
                // Drain any already-writable loopback bytes before checking backpressure.
                let flush_err = self.flush_tx().is_err();
                if flush_err
                    || self.engine.has_tx_backpressure()
                    || self.tx_buf.len().saturating_add(frame.len()) >= MAX_LOCATION_TX_BUF
                {
                    self.location_drop_count = self.location_drop_count.wrapping_add(1);
                    if self.location_drop_count == 1 || self.location_drop_count % 50 == 0 {
                        crate::wlog!(
                            "[iap-tunnel] dropping ephemeral tx=0x{:04X} under backpressure (drop #{} queued={} tx_buf={} gen={:#x})",
                            LOCATION_INFORMATION,
                            self.location_drop_count,
                            self.engine.queued_len(),
                            self.tx_buf.len(),
                            self.generation
                        );
                    }
                    return;
                }
                self.location_tx_count = self.location_tx_count.wrapping_add(1);
                if self.location_tx_count == 1 || self.location_tx_count % 100 == 0 {
                    crate::wlog!(
                        "[iap-tunnel] tx=0x{:04X} count={} len={} gen={:#x}",
                        LOCATION_INFORMATION,
                        self.location_tx_count,
                        frame.len(),
                        self.generation
                    );
                }
            }
            Some(msgid @ (0x5200 | 0x5203 | 0x10DA | 0x10DC | 0x10DD)) => {
                crate::wlog!(
                    "[iap-tunnel] tx=0x{msgid:04X} len={} gen={:#x}",
                    frame.len(),
                    self.generation
                );
            }
            _ => {}
        }
        self.engine.send(CONTROL_SESSION_ID, frame, now_ms);
        self.tx_buf.extend(self.engine.take_output());
        let _ = self.flush_tx();
    }

    /// Returns `Ok(true)` to keep alive, `Ok(false)` on clean EOF / dead link.
    fn step(&mut self, now_ms: u64, receiver: &ReceiverWorker) -> io::Result<bool> {
        let mut buf = [0u8; 4096];
        loop {
            match self.stream.read(&mut buf) {
                Ok(0) => {
                    self.engine.feed_eof();
                    return Ok(false);
                }
                Ok(n) => {
                    self.engine.feed(&buf[..n], now_ms);
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            }
        }

        self.engine.advance_time(now_ms);
        self.tx_buf.extend(self.engine.take_output());

        let mut control_chunks = Vec::new();
        let mut file_chunks = Vec::new();
        let mut dead = false;
        while let Some(ev) = self.engine.poll_event() {
            match ev {
                Event::Control(bytes) => control_chunks.push(bytes),
                Event::FileTransfer(bytes) => {
                    if self.authenticated {
                        file_chunks.push(bytes);
                    }
                }
                Event::Dead { reason } => {
                    crate::wlog!("[iap-tunnel] link dead gen={:#x}: {:?}", self.generation, reason);
                    dead = true;
                }
                _ => {}
            }
        }

        for chunk in control_chunks {
            for frame in self.csm_reader.push(&chunk).map_err(io::Error::other)? {
                if let Some(reply) = self.machine.handle(&frame).map_err(io::Error::other)? {
                    // Never emit 0x4301 CarPlayStartSession over the in-session Wi-Fi iAPChannel.
                    if message_id(&reply).map_err(io::Error::other)? != 0x4301 {
                        self.engine.send(CONTROL_SESSION_ID, reply, now_ms);
                    }
                }
                self.authenticated = self.machine.phase() == Phase::Authenticated;
            }
        }

        if let Some(identify) = self.machine.take_identification() {
            if let Err(err) = receiver.identification(self.generation, identify) {
                crate::wlog!(
                    "[iap-tunnel] identification drop gen={:#x}: {err}",
                    self.generation
                );
            }
        }
        if self.authenticated && !self.subscribed {
            self.subscribed = true;
            crate::wlog!(
                "[iap-tunnel] authenticated gen={:#x}; subscribing NowPlaying/Telephony/Power (RGD/PASCD via hook)",
                self.generation
            );
            for sub in [
                ControlMachine::<crate::control::UnavailableAuth>::metadata_subscription(),
                ControlMachine::<crate::control::UnavailableAuth>::call_state_subscription(),
                ControlMachine::<crate::control::UnavailableAuth>::communications_subscription(),
                ControlMachine::<crate::control::UnavailableAuth>::list_updates_subscription(20, 20),
                ControlMachine::<crate::control::UnavailableAuth>::power_subscription(),
            ] {
                self.engine.send(CONTROL_SESSION_ID, sub, now_ms);
            }
        }
        while let Some(frame) = self.machine.take_semantic() {
            if let Err(err) = receiver.semantic(self.generation, 1, frame) {
                crate::wlog!(
                    "[iap-tunnel] semantic control drop gen={:#x}: {err}",
                    self.generation
                );
            }
        }
        while let Some(frame) = self.machine.take_metadata() {
            let _ = receiver.now_playing(self.generation, frame);
        }
        if let Some(name) = self.machine.take_peer_name() {
            let _ = receiver.update_peer_name(name);
        }

        for file_frame in file_chunks {
            let file_id = file_frame.first().copied().unwrap_or(0);
            let file_len = file_frame.len();
            let (forward, mut replies) = self.transfers.accept(&file_frame);
            if forward {
                if let Err(err) = receiver.semantic(self.generation, 2, file_frame) {
                    crate::wlog!(
                        "[iap-tunnel] semantic file drop gen={:#x} id={file_id} len={file_len}: {err}",
                        self.generation
                    );
                    self.transfers.cancel(file_id);
                    replies.retain(|r| r[0] != file_id);
                    replies.push([file_id, 2]);
                }
            }
            for reply in replies {
                self.engine
                    .send(FILE_TRANSFER_SESSION_ID, reply.to_vec(), now_ms);
            }
        }

        self.tx_buf.extend(self.engine.take_output());
        self.flush_tx()?;

        if dead || self.engine.state() == LinkState::Dead {
            return Ok(false);
        }
        Ok(true)
    }
}

pub struct TunnelServer<A: AuthProvider> {
    next_gen: u32,
    active: Option<ActiveTunnel<A>>,
}

impl<A: AuthProvider> Default for TunnelServer<A> {
    fn default() -> Self {
        Self {
            next_gen: TUNNEL_GEN_BASE,
            active: None,
        }
    }
}

impl<A: AuthProvider> TunnelServer<A> {
    pub fn generation(&self) -> Option<u32> {
        self.active.as_ref().map(|t| t.generation)
    }

    pub fn is_authenticated(&self) -> bool {
        self.active.as_ref().is_some_and(|t| t.authenticated)
    }

    pub fn send_control(&mut self, generation: u32, frame: Vec<u8>, now_ms: u64) -> bool {
        if let Some(t) = self.active.as_mut() {
            if t.generation == generation && t.engine.state() == LinkState::Normal {
                t.send_control(frame, now_ms);
                return true;
            }
        }
        false
    }

    pub fn poll(
        &mut self,
        listener: Option<&TcpListener>,
        now_ms: u64,
        config: &Config,
        auth_factory: &mut impl FnMut() -> A,
        receiver: &ReceiverWorker,
    ) {
        if let Some(listener) = listener {
            loop {
                match listener.accept() {
                    Ok((stream, _)) => {
                        if let Some(old) = self.active.take() {
                            let _ = receiver.tunnel_closed(old.generation);
                        }
                        self.next_gen = self.next_gen.wrapping_add(1);
                        if self.next_gen < TUNNEL_GEN_BASE || self.next_gen >= 0x8000_0000 {
                            self.next_gen = TUNNEL_GEN_BASE + 1;
                        }
                        let gen_id = self.next_gen;
                        crate::wlog!("[iap-tunnel] Wi-Fi iAPChannel connected gen={gen_id:#x}");
                        self.active = Some(ActiveTunnel::new(
                            gen_id,
                            stream,
                            config.clone(),
                            auth_factory(),
                            now_ms,
                        ));
                    }
                    Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                    Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                    Err(e) => {
                        crate::wlog!("[iap-tunnel] accept error: {e}");
                        break;
                    }
                }
            }
        }

        if let Some(t) = self.active.as_mut() {
            match t.step(now_ms, receiver) {
                Ok(true) => {}
                Ok(false) => {
                    let gen_id = t.generation;
                    crate::wlog!("[iap-tunnel] Wi-Fi iAPChannel closed gen={gen_id:#x}");
                    self.active = None;
                    let _ = receiver.tunnel_closed(gen_id);
                }
                Err(e) => {
                    let gen_id = t.generation;
                    crate::wlog!("[iap-tunnel] Wi-Fi iAPChannel error gen={gen_id:#x}: {e}");
                    self.active = None;
                    let _ = receiver.tunnel_closed(gen_id);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::control::AuthProvider;
    use crate::receiver_control::{ReceiverControl, ReceiverPhase};
    use std::sync::{Arc, Mutex};
    use std::time::Duration;

    #[derive(Clone, Default)]
    struct MockAuth;
    impl AuthProvider for MockAuth {
        fn certificate(&mut self) -> Result<Vec<u8>, String> {
            Ok(vec![0x30, 0x82, 0x01, 0x00])
        }
        fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
            Ok(challenge.to_vec())
        }
    }

    #[derive(Clone, Default)]
    struct MockReceiver {
        semantic_in: Arc<Mutex<Vec<(u32, u8, Vec<u8>)>>>,
        outgoing: Arc<Mutex<VecDeque<Vec<u8>>>>,
        peer_names: Arc<Mutex<Vec<String>>>,
    }
    impl ReceiverControl for MockReceiver {
        fn semantic(&mut self, generation: u32, kind: u8, data: &[u8]) -> io::Result<()> {
            self.semantic_in
                .lock()
                .unwrap()
                .push((generation, kind, data.to_vec()));
            Ok(())
        }
        fn semantic_outgoing(&mut self, _generation: u32) -> io::Result<Option<Vec<u8>>> {
            Ok(self.outgoing.lock().unwrap().pop_front())
        }
        fn now_playing(&mut self, _generation: u32, _frame: &[u8]) -> io::Result<()> {
            Ok(())
        }
        fn update_peer_name(&mut self, name: &str) -> io::Result<Option<String>> {
            self.peer_names.lock().unwrap().push(name.to_string());
            Ok(Some("bt:01:02:03:04:05:06".into()))
        }
        fn poll(&mut self) -> io::Result<ReceiverPhase> {
            Ok(ReceiverPhase::Streaming)
        }
        fn start(&mut self, _generation: u32) -> io::Result<()> {
            Ok(())
        }
        fn stop(&mut self, _generation: u32) -> io::Result<()> {
            Ok(())
        }
    }

    fn csm(id: u16, body: &[u8]) -> Vec<u8> {
        let len = (6 + body.len()) as u16;
        let mut out = vec![0x40, 0x40];
        out.extend_from_slice(&len.to_be_bytes());
        out.extend_from_slice(&id.to_be_bytes());
        out.extend_from_slice(body);
        out
    }

    #[test]
    fn wifi_iap_tunnel_authenticates_and_exchanges_rgi_without_bt() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        listener.set_nonblocking(true).unwrap();

        let mock = MockReceiver::default();
        // Queue a 0x5200 StartRouteGuidanceUpdates from hook side.
        mock.outgoing.lock().unwrap().push_back(csm(0x5200, &[0, 6, 0, 0, 0, 16]));
        let worker = ReceiverWorker::new(mock.clone());
        let cfg = Config {
            name: "CarPlay".into(),
            manufacturer: "Audi".into(),
            model: "MHI2Q".into(),
            serial: "MHI2Q-TEST".into(),
            firmware: "1.0".into(),
            hardware: "MHI2Q".into(),
            bt_mac: [0x2C, 0xDC, 0xAD, 0x56, 0x64, 0x3E],
            ssid: "Audi_MMI_9137".into(),
            passphrase: "password123".into(),
            channel: 1,
            ip_address: "10.173.189.1".into(),
            airplay_port: 5000,
            device_id: "00:05:04:03:02:01".into(),
            pairing_id: Some("TEST-PAIR-ID".into()),
            source_version: "210.81".into(),
            vehicle_engine: iap2_csm::messages::identification::EngineType::Gas,
            language: "en".into(),
            supported_languages: vec!["en".into()],
            vehicle_display_name: "Audi".into(),
            destination_sharing: true,
            maps_display_name: "Audi".into(),
        };
        let mut server = TunnelServer::<MockAuth>::default();

        // Phone side connects through iap_channel.c loopback relay.
        let mut phone_sock = TcpStream::connect(addr).unwrap();
        phone_sock.set_nonblocking(true).unwrap();
        let mut phone_link = LinkEngine::new(LinkConfig {
            max_outgoing: 4,
            control_version: 2,
            zero_ack: true,
            ..LinkConfig::default()
        });
        phone_link.start(false, 0);

        let mut phone_csm = CsmReader::default();
        let mut sent_req_ident = false;
        let mut sent_auth_req = false;
        let mut sent_auth_ok = false;
        let mut sent_rgi_5201 = false;
        let mut phone_saw_5200 = false;
        let mut phone_saw_4157 = false;
        let mut phone_saw_4170 = false;
        let mut phone_saw_ae00 = false;

        for tick in 0..120u64 {
            let now = tick * 20;
            server.poll(Some(&listener), now, &cfg, &mut || MockAuth, &worker);
            while let Some((gen_id, frame)) = worker.try_outgoing() {
                server.send_control(gen_id, frame, now);
            }

            let mut buf = [0u8; 4096];
            while let Ok(n) = phone_sock.read(&mut buf) {
                if n == 0 {
                    break;
                }
                phone_link.feed(&buf[..n], now);
            }
            phone_link.advance_time(now);

            while let Some(ev) = phone_link.poll_event() {
                if let Event::Control(bytes) = ev {
                    for f in phone_csm.push(&bytes).unwrap() {
                        match message_id(&f).unwrap() {
                            0x1D01 => {
                                phone_link.send(CONTROL_SESSION_ID, csm(0x1D02, &[]), now);
                                if !sent_auth_req {
                                    sent_auth_req = true;
                                    phone_link.send(CONTROL_SESSION_ID, csm(0xAA00, &[]), now);
                                }
                            }
                            0xAA01 if !sent_auth_ok => {
                                sent_auth_ok = true;
                                phone_link.send(CONTROL_SESSION_ID, csm(0xAA05, &[]), now);
                                phone_link.send(
                                    CONTROL_SESSION_ID,
                                    crate::device_name::frame("Luka's iPhone\0".as_bytes()),
                                    now,
                                );
                            }
                            0x4157 => {
                                phone_saw_4157 = true;
                                phone_link.send(CONTROL_SESSION_ID, csm(0x4158, &[0, 5, 0, 0, 4]), now);
                            }
                            0x4170 => {
                                phone_saw_4170 = true;
                                phone_link.send(CONTROL_SESSION_ID, csm(0x4171, &[0, 5, 0, 0, 1]), now);
                            }
                            0xAE00 => {
                                phone_saw_ae00 = true;
                                phone_link.send(CONTROL_SESSION_ID, csm(0xAE01, &[0, 6, 0, 6, 0, 88]), now);
                            }
                            0x5200 => {
                                phone_saw_5200 = true;
                                if !sent_rgi_5201 {
                                    sent_rgi_5201 = true;
                                    phone_link.send(
                                        CONTROL_SESSION_ID,
                                        csm(0x5201, &[0, 6, 0, 0, 0, 16, 0, 5, 0, 1, 1]),
                                        now,
                                    );
                                }
                            }
                            _ => {}
                        }
                    }
                }
            }
            if phone_link.state() == LinkState::Normal && !sent_req_ident {
                sent_req_ident = true;
                phone_link.send(CONTROL_SESSION_ID, csm(0x1D00, &[]), now);
            }
            let out = phone_link.take_output();
            if !out.is_empty() {
                phone_sock.write_all(&out).unwrap();
            }
            let sem_ids: Vec<u16> = mock
                .semantic_in
                .lock()
                .unwrap()
                .iter()
                .filter(|(_, k, _)| *k == 1)
                .filter_map(|(_, _, d)| message_id(d).ok())
                .collect();
            if phone_saw_5200
                && phone_saw_4157
                && phone_saw_4170
                && phone_saw_ae00
                && !mock.peer_names.lock().unwrap().is_empty()
                && sem_ids.contains(&0x5201)
                && sem_ids.contains(&0x4158)
                && sem_ids.contains(&0x4171)
                && sem_ids.contains(&0xAE01)
            {
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
        }

        assert!(phone_saw_5200, "phone never received 0x5200 over Wi-Fi iAPChannel");
        assert!(phone_saw_4157, "phone never received 0x4157 StartCommunicationsUpdates");
        assert!(phone_saw_4170, "phone never received 0x4170 StartListUpdates");
        assert!(phone_saw_ae00, "phone never received 0xAE00 StartPowerUpdates");
        assert_eq!(
            mock.peer_names.lock().unwrap().as_slice(),
            ["Luka's iPhone"]
        );
        assert_eq!(
            worker.try_renamed_peer(),
            Some(("bt:01:02:03:04:05:06".into(), "Luka's iPhone".into()))
        );
        let received = mock.semantic_in.lock().unwrap();
        for want in [0x5201u16, 0x4158, 0x4171, 0xAE01] {
            assert!(
                received
                    .iter()
                    .any(|(g, k, d)| *g >= TUNNEL_GEN_BASE && *k == 1 && message_id(d).ok() == Some(want)),
                "hook never received {want:#06x} over Wi-Fi iAPChannel"
            );
        }
    }

    #[test]
    fn ephemeral_location_drops_under_backpressure_without_killing_tunnel_or_rgi() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        listener.set_nonblocking(true).unwrap();

        let mock = MockReceiver::default();
        let worker = ReceiverWorker::new(mock.clone());
        let cfg = Config {
            name: "CarPlay".into(),
            manufacturer: "Audi".into(),
            model: "MHI2Q".into(),
            serial: "MHI2Q-TEST".into(),
            firmware: "1.0".into(),
            hardware: "MHI2Q".into(),
            bt_mac: [0x2C, 0xDC, 0xAD, 0x56, 0x64, 0x3E],
            ssid: "Audi_MMI_9137".into(),
            passphrase: "password123".into(),
            channel: 1,
            ip_address: "10.173.189.1".into(),
            airplay_port: 5000,
            device_id: "00:05:04:03:02:01".into(),
            pairing_id: Some("TEST-PAIR-ID".into()),
            source_version: "210.81".into(),
            vehicle_engine: iap2_csm::messages::identification::EngineType::Gas,
            language: "en".into(),
            supported_languages: vec!["en".into()],
            vehicle_display_name: "Audi".into(),
            destination_sharing: true,
            maps_display_name: "Audi".into(),
        };
        let mut server = TunnelServer::<MockAuth>::default();

        // Simulate realistic iOS Wi-Fi iAPChannel LSP where ACKs are required
        // (max_outgoing=4, max_retransmissions>0, long timeout so a pause hits
        // the TX window rather than retransmission timeout).
        let mut phone_sock = TcpStream::connect(addr).unwrap();
        phone_sock.set_nonblocking(true).unwrap();
        let mut phone_link = LinkEngine::new(LinkConfig {
            max_outgoing: 4,
            control_version: 2,
            zero_ack: false,
            ack_timeout_ms: 50,
            ..LinkConfig::default()
        });
        phone_link.lsp.retransmission_timeout = 30_000;
        phone_link.lsp.max_retransmissions = 30;
        phone_link.start(false, 0);

        let mut phone_csm = CsmReader::default();
        let mut sent_req_ident = false;
        let mut sent_auth_req = false;
        let mut sent_auth_ok = false;
        let mut now = 0u64;

        // 1) Bring tunnel to Authenticated + Normal.
        for tick in 0..120u64 {
            now = tick * 20;
            server.poll(Some(&listener), now, &cfg, &mut || MockAuth, &worker);
            let mut buf = [0u8; 4096];
            while let Ok(n) = phone_sock.read(&mut buf) {
                if n == 0 {
                    break;
                }
                phone_link.feed(&buf[..n], now);
            }
            phone_link.advance_time(now);
            while let Some(ev) = phone_link.poll_event() {
                if let Event::Control(bytes) = ev {
                    for f in phone_csm.push(&bytes).unwrap() {
                        match message_id(&f).unwrap() {
                            0x1D01 => {
                                phone_link.send(CONTROL_SESSION_ID, csm(0x1D02, &[]), now);
                                if !sent_auth_req {
                                    sent_auth_req = true;
                                    phone_link.send(CONTROL_SESSION_ID, csm(0xAA00, &[]), now);
                                }
                            }
                            0xAA01 if !sent_auth_ok => {
                                sent_auth_ok = true;
                                phone_link.send(CONTROL_SESSION_ID, csm(0xAA05, &[]), now);
                            }
                            _ => {}
                        }
                    }
                }
            }
            if phone_link.state() == LinkState::Normal && !sent_req_ident {
                sent_req_ident = true;
                // Restore phone-side ACK cadence (phone_link adopted accessory's zero_ack LSP on SYN).
                phone_link.lsp.max_ack = 1;
                phone_link.lsp.ack_timeout = 50;
                phone_link.send(CONTROL_SESSION_ID, csm(0x1D00, &[]), now);
            }
            let out = phone_link.take_output();
            if !out.is_empty() {
                phone_sock.write_all(&out).unwrap();
            }
            if server.is_authenticated() && !server.active.as_ref().unwrap().engine.has_tx_backpressure() {
                break;
            }
            std::thread::sleep(Duration::from_millis(5));
        }
        assert!(server.is_authenticated(), "tunnel failed to authenticate");
        let gen_id = server.generation().unwrap();

        // 2) Freeze phone ACKs (simulate stalled Events HTTPClient): flood 350 ephemeral
        //    0xFFFB frames (> MAX_QUEUED_PACKETS=256) plus one non-ephemeral 0x5200 frame.
        //    Tunnel MUST stay alive & authenticated, dropping excess 0xFFFB while keeping 0x5200!
        for i in 0..350u32 {
            now += 10;
            let sent = server.send_control(gen_id, csm(LOCATION_INFORMATION, &i.to_be_bytes()), now);
            assert!(sent, "tunnel should consume frame while LinkState::Normal");
            if i == 100 {
                assert!(server.send_control(gen_id, csm(0x5200, &[0, 6, 0, 0, 0, 16]), now));
            }
        }
        {
            let active = server.active.as_ref().expect("tunnel died during 0xFFFB flood");
            assert_eq!(active.engine.state(), LinkState::Normal);
            assert!(active.authenticated);
            assert!(active.location_drop_count > 300, "expected >300 ephemeral drops, got {}", active.location_drop_count);
            assert_eq!(active.engine.queued_len(), 1, "only non-ephemeral 0x5200 should be queued");
        }

        // 3) Resume phone reads/ACKs: queued 0x5200 MUST arrive, fresh 0xFFFB MUST resume,
        //    and incoming 0x5201 RGI MUST still be forwarded on the SAME authenticated generation!
        let mut phone_saw_5200 = false;
        let mut phone_saw_post_recovery_loc = false;
        let mut sent_post_recovery_loc = false;
        let mut sent_rgi_after = false;
        for _ in 0..120 {
            now += 20;
            server.poll(Some(&listener), now, &cfg, &mut || MockAuth, &worker);
            if !sent_post_recovery_loc
                && !server.active.as_ref().unwrap().engine.has_tx_backpressure()
            {
                sent_post_recovery_loc = true;
                assert!(server.send_control(gen_id, csm(LOCATION_INFORMATION, b"LIVE"), now));
            }
            let mut buf = [0u8; 4096];
            while let Ok(n) = phone_sock.read(&mut buf) {
                if n == 0 {
                    break;
                }
                phone_link.feed(&buf[..n], now);
            }
            phone_link.advance_time(now);
            while let Some(ev) = phone_link.poll_event() {
                if let Event::Control(bytes) = ev {
                    for f in phone_csm.push(&bytes).unwrap() {
                        match message_id(&f).unwrap() {
                            0x5200 => {
                                phone_saw_5200 = true;
                                if !sent_rgi_after {
                                    sent_rgi_after = true;
                                    phone_link.send(
                                        CONTROL_SESSION_ID,
                                        csm(0x5201, &[0, 6, 0, 0, 0, 16, 0, 5, 0, 1, 1]),
                                        now,
                                    );
                                }
                            }
                            LOCATION_INFORMATION if f.ends_with(b"LIVE") => {
                                phone_saw_post_recovery_loc = true;
                            }
                            _ => {}
                        }
                    }
                }
            }
            let out = phone_link.take_output();
            if !out.is_empty() {
                phone_sock.write_all(&out).unwrap();
            }
            let got_rgi = mock
                .semantic_in
                .lock()
                .unwrap()
                .iter()
                .any(|(g, k, d)| *g == gen_id && *k == 1 && message_id(d).ok() == Some(0x5201));
            if phone_saw_5200 && phone_saw_post_recovery_loc && got_rgi {
                break;
            }
            std::thread::sleep(Duration::from_millis(5));
        }

        assert_eq!(server.generation(), Some(gen_id), "tunnel must stay on same generation");
        assert!(server.is_authenticated(), "tunnel must stay authenticated");
        assert!(phone_saw_5200, "queued 0x5200 was lost during backpressure");
        assert!(phone_saw_post_recovery_loc, "0xFFFB did not resume after ACKs caught up");
        assert!(
            mock.semantic_in
                .lock()
                .unwrap()
                .iter()
                .any(|(g, k, d)| *g == gen_id && *k == 1 && message_id(d).ok() == Some(0x5201)),
            "incoming 0x5201 RGI was not forwarded after recovery"
        );
    }
}
