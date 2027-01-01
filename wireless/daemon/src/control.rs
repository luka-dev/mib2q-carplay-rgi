//! iAP2 control-session bring-up. Host tests use a synthetic MFi provider;
//! QNX builds use the I2C8 adapter in `mfi`.

use iap2_csm::CsmMessage;
use iap2_csm::messages::authentication::*;
use iap2_csm::messages::car_play::*;
use iap2_csm::messages::communications::*;
use iap2_csm::messages::identification::*;
use iap2_csm::messages::power::*;
use iap2_csm::messages::wifi::*;
use std::sync::atomic::Ordering;

// The production candidate extends the original MU1316 receiver in place.
pub const AIRPLAY_SOURCE_VERSION: &str = "210.81";

fn receiver_profile(name: &str) -> Result<(&'static str, u32), String> {
    match name {
        "stock210" => Ok((AIRPLAY_SOURCE_VERSION, 5000)),
        "experimental280" => Ok(("280.33.8", 7000)),
        _ => Err("CP_RECEIVER must be stock210 or experimental280".into()),
    }
}

/// Bonjour pi and iAP2 StartSession field 4 carry an identifier, not pk.
/// 252 bytes leave room for "pi=" inside one DNS-SD TXT item.
pub fn validate_pairing_id(id: &str) -> Result<(), String> {
    if id.is_empty() || id.len() > 252 || id.bytes().any(|b| b <= 0x20 || b == 0x7f) {
        return Err(
            "invalid pairing identifier (expected 1..252 bytes without control/space)".into(),
        );
    }
    Ok(())
}

/// Bind an outgoing StartSession to the identity returned by the active
/// receiver. An optional configured ID is an assertion, never a substitute.
pub fn bind_receiver_identity(reply: &[u8], id: &str) -> Result<Vec<u8>, String> {
    validate_pairing_id(id)?;
    let mut start = CarPlayStartSession::decode(reply).map_err(|e| e.to_string())?;
    if let Some(expected) = &start.public_key
        && expected != id
    {
        return Err("receiver pairing identifier differs from CP_PAIRING_ID".into());
    }
    start.public_key = Some(id.to_owned());
    Ok(start.encode())
}

/// A flag that every clone shares.
#[derive(Debug, Clone, Default)]
pub struct SharedFlag(std::sync::Arc<std::sync::atomic::AtomicBool>);
impl SharedFlag {
    pub fn get(&self) -> bool { self.0.load(Ordering::Relaxed) }
    /// Sets it and returns what it was.
    pub fn set(&self) -> bool { self.0.swap(true, Ordering::Relaxed) }
}
impl PartialEq for SharedFlag {
    fn eq(&self, other: &Self) -> bool { self.get() == other.get() }
}
impl Eq for SharedFlag {}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Config {
    pub name: String,
    pub manufacturer: String,
    pub model: String,
    pub serial: String,
    pub firmware: String,
    pub hardware: String,
    pub bt_mac: [u8; 6],
    pub ssid: String,
    pub passphrase: String,
    pub channel: u8,
    pub ip_address: String,
    pub airplay_port: u32,
    pub device_id: String,
    pub pairing_id: Option<String>,
    pub source_version: String,
    pub vehicle_engine: EngineType,
    pub language: String,
    pub supported_languages: Vec<String>,
    pub vehicle_display_name: String,
    pub destination_sharing: bool,
    /// Leave SetNowPlayingInformation (0x5003) out of the Identification. Set when a phone
    /// rejects it; shared by every clone, so both links and later connects agree.
    pub no_position: SharedFlag,
    /// The same for the media library messages.
    pub no_library: SharedFlag,
    pub maps_display_name: String,
}

fn allow_eu_24g_channels(get: &impl Fn(&str) -> Option<String>) -> bool {
    if let Some(v) = get("CP_ALLOW_EU_CHANNELS") {
        match v.trim().to_ascii_lowercase().as_str() {
            "1" | "true" | "yes" => return true,
            "0" | "false" | "no" => return false,
            _ => {}
        }
    }
    if let Some(region) = get("CP_REGION") {
        if matches!(region.trim().to_ascii_uppercase().as_str(), "EU" | "ETSI") {
            return true;
        }
    }
    if let Some(country) = get("CP_COUNTRY") {
        let code = country.trim().to_ascii_uppercase();
        if !code.is_empty() && !matches!(code.as_str(), "US" | "CA" | "MX" | "TW") {
            return true;
        }
    }
    false
}

impl Config {
    /// Configuration is explicit so a missing AP identity cannot silently
    /// advertise a test SSID or dummy MFi identity on a real unit.
    pub fn from_env() -> Result<Self, String> {
        Self::from_lookup(&|name| std::env::var(name).ok())
    }

    fn from_lookup(get: &impl Fn(&str) -> Option<String>) -> Result<Self, String> {
        let identity = crate::factory_identity::FactoryIdentity::load(get)?;
        let read = |name: &str| {
            let value = get(name).ok_or_else(|| format!("missing {name}"))?;
            if value.trim().is_empty() {
                return Err(format!("empty {name}"));
            }
            Ok(value)
        };
        let mac = read("CP_BT_MAC")?;
        let bt_mac = crate::wifi_ie::parse_mac(&mac)
            .map_err(|_| "invalid CP_BT_MAC".to_string())?;
        let receiver = get("CP_RECEIVER").unwrap_or_else(|| "stock210".into());
        let (expected_version, expected_port) = receiver_profile(&receiver)?;
        let source_version =
            get("CP_SOURCE_VERSION").unwrap_or_else(|| expected_version.into());
        if source_version != expected_version {
            return Err(format!(
                "CP_SOURCE_VERSION must match {receiver}: {expected_version}"
            ));
        }
        let language = get("CP_LANGUAGE")
            .map(|v| v.trim().to_string())
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| "en".into());
        let supported_languages = get("CP_SUPPORTED_LANGUAGES")
            .map(|v| {
                v.split(',')
                    .map(|s| s.trim().to_string())
                    .filter(|s| !s.is_empty())
                    .collect::<Vec<_>>()
            })
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| vec![language.clone()]);
        let vehicle_display_name = get("CP_VEHICLE_DISPLAY_NAME")
            .map(|v| v.trim().to_string())
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| identity.name.clone());
        let destination_sharing = !get("IAP2_DESTINATION_SHARING").is_some_and(|v| {
            matches!(
                v.trim().to_ascii_lowercase().as_str(),
                "0" | "no" | "false" | "off"
            )
        });
        let maps_display_name = get("IAP2_MAPS_DISPLAY_NAME")
            .map(|v| v.trim().to_string())
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| vehicle_display_name.clone());
        let config = Self {
            name: identity.name,
            manufacturer: identity.manufacturer,
            model: read("CP_MODEL")?,
            serial: read("CP_SERIAL")?,
            firmware: identity.firmware,
            hardware: read("CP_HARDWARE")?,
            bt_mac,
            ssid: read("CP_SSID")?,
            passphrase: read("CP_PASSPHRASE")?,
            channel: read("CP_CHANNEL")?
                .parse()
                .map_err(|_| "invalid CP_CHANNEL".to_string())?,
            ip_address: read("CP_IP_ADDRESS")?,
            airplay_port: read("CP_AIRPLAY_PORT")?
                .parse()
                .map_err(|_| "invalid CP_AIRPLAY_PORT".to_string())?,
            device_id: read("CP_DEVICE_ID")?,
            pairing_id: get("CP_PAIRING_ID").filter(|value| !value.is_empty()),
            source_version,
            vehicle_engine: match get("IAP2_VEHICLE_ENGINE").as_deref().unwrap_or("0") {
                "0"|"gasoline"=>EngineType::Gas,"1"|"diesel"=>EngineType::Diesel,
                "2"|"electric"=>EngineType::Electric,"3"|"cng"=>EngineType::Cng,
                _=>return Err("invalid IAP2_VEHICLE_ENGINE (expected 0..3)".into()),
            },
            language,
            supported_languages,
            vehicle_display_name,
            destination_sharing,
            no_position: Default::default(),
            no_library: Default::default(),
            maps_display_name,
        };
        if config.airplay_port != expected_port {
            return Err(format!(
                "CP_AIRPLAY_PORT must match {receiver}: {expected_port}"
            ));
        }
        if get("CP_PUBLIC_KEY").is_some_and(|value| !value.is_empty()) {
            return Err("CP_PUBLIC_KEY is obsolete: use CP_PAIRING_ID to pin pi, not an Ed25519 pk".into());
        }
        if let Some(id) = &config.pairing_id {
            validate_pairing_id(id)?;
        }
        let max_channel = if allow_eu_24g_channels(get) { 13 } else { 11 };
        if !(1..=max_channel).contains(&config.channel) {
            return Err(format!(
                "CP_CHANNEL must be 1..{max_channel} (2.4 GHz only)"
            ));
        }
        if config.ssid.len() > 32 || !(8..=63).contains(&config.passphrase.len()) {
            return Err("invalid AP SSID or WPA2 passphrase length".into());
        }
        if config.airplay_port == 0 || config.airplay_port > u16::MAX as u32 {
            return Err("invalid CP_AIRPLAY_PORT".into());
        }
        config
            .ip_address
            .parse::<std::net::Ipv4Addr>()
            .map_err(|_| "invalid CP_IP_ADDRESS".to_string())?;
        crate::wifi_ie::parse_mac(&config.device_id)
            .map_err(|_| "invalid CP_DEVICE_ID".to_string())?;
        Ok(config)
    }
}

pub trait AuthProvider {
    fn certificate(&mut self) -> Result<Vec<u8>, String>;
    fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String>;
}

pub struct UnavailableAuth;
impl AuthProvider for UnavailableAuth {
    fn certificate(&mut self) -> Result<Vec<u8>, String> {
        Err("QNX MFi coprocessor adapter is not implemented".into())
    }
    fn sign(&mut self, _: &[u8]) -> Result<Vec<u8>, String> {
        Err("QNX MFi coprocessor adapter is not implemented".into())
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Phase {
    AwaitIdentification,
    AwaitAuth,
    Authenticated,
    Failed,
}

/// StartLocationInformation (phone), LocationInformation (accessory) and
/// StopLocationInformation (phone).
/// SetNowPlayingInformation: play the current track from a given position.
pub const SET_NOW_PLAYING: u16 = 0x5003;
/// Media library: ask which there are (0x4c00, answer 0x4c01), and let the Music app play on
/// (0x4c06).  Offered as the complete set, though the rest is not used: with 0x4c00, 01, 02 and 06
/// alone an iPhone rejected parameters 6 and 7 without naming a message, as it does for Now
/// Playing without its stop.  This set is accepted from an accessory on USB.
pub const START_LIBRARY_INFORMATION: u16 = 0x4c00;
pub const LIBRARY_INFORMATION: u16 = 0x4c01;
pub const PLAY_LIBRARY_CURRENT_SELECTION: u16 = 0x4c06;
pub const START_LOCATION_INFORMATION: u16 = 0xfffa;
pub const LOCATION_INFORMATION: u16 = 0xfffb;
pub const STOP_LOCATION_INFORMATION: u16 = 0xfffc;

fn is_location_message(id: u16) -> bool {
    matches!(id, START_LOCATION_INFORMATION | LOCATION_INFORMATION | STOP_LOCATION_INFORMATION)
}

fn is_library_message(id: u16) -> bool {
    (0x4c00..=0x4c09).contains(&id)
}

fn is_route_guidance_message(id: u16) -> bool {
    matches!(id, 0x5200 | 0x5201 | 0x5202 | 0x5203 | 0x5204)
}

fn is_destination_message(id: u16) -> bool {
    matches!(id, 0x10DA | 0x10DB | 0x10DC | 0x10DD)
}

/// The iAP2 link one control session runs on.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Link {
    /// Bluetooth RFCOMM: Wireless CarPlay bootstrap.
    Rfcomm,
    /// Wi-Fi iAPChannel tunnel inside the CarPlay session.
    Tunnel,
}

impl Link {
    /// iOS subscribes to location on one link only, and while CarPlay runs only
    /// the tunnel carries the receiver's GGA/RMC and PASCD; the bridge drops
    /// RFCOMM semantic traffic once the tunnel is up.
    pub fn offers_location(self) -> bool {
        self == Link::Tunnel
    }

    /// Route Guidance (0x001E, 0x5200..0x5204) and Destination Sharing
    /// (0x10DA..0x10DD, MapsDisplayName) are CarPlay-session features that run
    /// exclusively over the Wi-Fi iAPChannel tunnel; keeping them off BT RFCOMM
    /// avoids duplicate component advertisement and subscriptions across the
    /// RFCOMM->tunnel overlap window (suspected cause of cold-connect RGI silence).
    pub fn offers_carplay_navigation(self) -> bool {
        self == Link::Tunnel
    }
}

impl std::fmt::Display for Link {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            Link::Rfcomm => "rfcomm",
            Link::Tunnel => "tunnel",
        })
    }
}

pub struct ControlMachine<A: AuthProvider> {
    config: Config,
    auth: A,
    link: Link,
    phase: Phase,
    identification_complete: bool,
    authentication_complete: bool,
    handshake_seen: bool,
    resumed_authenticated: bool,
    rehandshake_reset: bool,
    pending_peer_name: Option<String>,
    wireless_available: bool,
    wireless_refused: bool,
    /// True once this link has offered wireless CarPlay (0x4300 available=true). A later
    /// available=false keeps it: the phone may send that first when its Wi-Fi goes off.
    wireless_offered: bool,
    /// True while 0x4E0D last reported wireless CarPlay unavailable.
    wireless_unavailable_seen: bool,
    /// Restore is armed: the link offered wireless CarPlay (or reported 0x4300
    /// available=false while 0x4E0D was already unavailable) and lost Wi-Fi.
    wireless_lost: bool,
    wireless_restored: bool,
    metadata: std::collections::VecDeque<Vec<u8>>,
    semantic: std::collections::VecDeque<Vec<u8>>,
    identification_published: bool,
}

impl<A: AuthProvider> ControlMachine<A> {
    pub fn new(config: Config, auth: A) -> Self {
        Self {
            config,
            auth,
            link: Link::Rfcomm,
            phase: Phase::AwaitIdentification,
            identification_complete: false,
            authentication_complete: false,
            handshake_seen: false,
            resumed_authenticated: false,
            rehandshake_reset: false,
            pending_peer_name: None,
            wireless_available: false,
            wireless_refused: false,
            wireless_offered: false,
            wireless_unavailable_seen: false,
            wireless_lost: false,
            wireless_restored: false,
            metadata: std::collections::VecDeque::new(),
            semantic: std::collections::VecDeque::new(),
            identification_published: false,
        }
    }
    /// The session on the Wi-Fi iAPChannel tunnel; the only one that offers location.
    pub fn new_for_tunnel(config: Config, auth: A) -> Self {
        Self { link: Link::Tunnel, ..Self::new(config, auth) }
    }
    pub fn phase(&self) -> Phase {
        self.phase
    }
    pub fn wireless_available(&self) -> bool {
        self.phase == Phase::Authenticated && self.wireless_available
    }
    /// Returns true once after iOS explicitly reported wireless_available=false
    /// in 0x4300 (user declined or disabled Wireless CarPlay on the phone).
    pub fn take_wireless_refused(&mut self) -> bool {
        std::mem::take(&mut self.wireless_refused)
    }
    /// Returns true once after the phone reported wireless CarPlay available again
    /// (0x4E0D) on a link where it had been lost.
    pub fn take_wireless_restored(&mut self) -> bool {
        std::mem::take(&mut self.wireless_restored)
    }
    /// Returns true once after a speculatively resumed Wi-Fi tunnel rolled back
    /// into a real Identify/Auth handshake because the phone sent 0x1D00/0xAA00/0xAA02.
    pub fn take_rehandshake_reset(&mut self) -> bool {
        std::mem::take(&mut self.rehandshake_reset)
    }
    pub fn take_metadata(&mut self) -> Option<Vec<u8>> {
        if self.phase == Phase::Authenticated {
            self.metadata.pop_front()
        } else {
            None
        }
    }
    pub fn take_semantic(&mut self) -> Option<Vec<u8>> {
        if self.phase == Phase::Authenticated {
            self.semantic.pop_front()
        } else {
            None
        }
    }
    pub fn take_identification(&mut self) -> Option<Vec<u8>> {
        if self.phase!=Phase::Authenticated || self.identification_published { return None; }
        self.identification_published=true; Some(self.identification_frame())
    }
    pub fn metadata_subscription() -> Vec<u8> {
        // Stock requests these groups as empty attribute TLVs. Include persistent_id
        // (attr 0) for coverart_hook, app_bundle_id (attr 16) for media_nav_hook and
        // SetElapsedTimeAvailable (attr 13) for seek_hook so
        // wireless tracks items and active audio apps identically to wired CarPlay.
        let mut frame = vec![0x40, 0x40, 0, 0, 0x50, 0];
        for (group, attributes) in [
            (0u16, &[0u16, 1, 4, 6, 12, 16, 18, 26][..]),
            (1, &[0u16, 1, 2, 3, 7, 13, 16][..]),
        ] {
            frame.extend_from_slice(&((4 + attributes.len() * 4) as u16).to_be_bytes());
            frame.extend_from_slice(&group.to_be_bytes());
            for attribute in attributes {
                frame.extend_from_slice(&[0, 4]);
                frame.extend_from_slice(&attribute.to_be_bytes());
            }
        }
        let length = frame.len() as u16;
        frame[2..4].copy_from_slice(&length.to_be_bytes());
        frame
    }
    pub fn call_state_subscription() -> Vec<u8> {
        StartCallStateUpdates {
            remote_id: true,
            display_name: true,
            status: true,
            direction: true,
            call_uuid: true,
            address_book_id: false,
            label: false,
            service: false,
            is_conferenced: false,
            conference_group: false,
            disconnect_reason: true,
            start_timestamp: false,
        }
        .encode()
    }
    pub fn communications_subscription() -> Vec<u8> {
        StartCommunicationsUpdates {
            signal_strength: true,
            registration_status: true,
            airplane_mode_status: true,
            carrier_name: true,
            cellular_supported: true,
        }
        .encode()
    }
    /// Exact wire-equivalent of `tel_build_start_list_updates` (0x4170) for recents + favorites.
    pub fn list_updates_subscription(recents_max: u16, favorites_max: u16) -> Vec<u8> {
        let mut frame = vec![0x40, 0x40, 0, 0, 0x41, 0x70];
        let put_tlv = |buf: &mut Vec<u8>, id: u16, value: &[u8]| {
            buf.extend_from_slice(&((4 + value.len()) as u16).to_be_bytes());
            buf.extend_from_slice(&id.to_be_bytes());
            buf.extend_from_slice(value);
        };
        let mut recent_grp = Vec::with_capacity(40);
        for prop in 0u16..=9 {
            put_tlv(&mut recent_grp, prop, &[]);
        }
        put_tlv(&mut frame, 1, &recent_grp);
        put_tlv(&mut frame, 3, &recents_max.to_be_bytes());
        put_tlv(&mut frame, 4, &[1]);
        let mut fav_grp = Vec::with_capacity(24);
        for prop in 0u16..=5 {
            put_tlv(&mut fav_grp, prop, &[]);
        }
        put_tlv(&mut frame, 6, &fav_grp);
        put_tlv(&mut frame, 8, &favorites_max.to_be_bytes());
        let length = frame.len() as u16;
        frame[2..4].copy_from_slice(&length.to_be_bytes());
        frame
    }
    pub fn power_subscription() -> Vec<u8> {
        StartPowerUpdates {
            maximum_current_drawn_from_accessory: false,
            device_battery_will_charge_if_power_is_present: false,
            accessory_power_mode: false,
            is_external_charger_connected: false,
            battery_charging_state: true,
            battery_charge_level: true,
        }
        .encode()
    }

    /// A pre-auth notification is only display text; publish it after both
    /// exchanges succeed. This machine is discarded on every link generation.
    pub fn take_peer_name(&mut self) -> Option<String> {
        if self.phase == Phase::Authenticated {
            self.pending_peer_name.take()
        } else {
            None
        }
    }

    fn update_phase(&mut self) {
        self.phase = if !self.identification_complete {
            Phase::AwaitIdentification
        } else if !self.authentication_complete {
            Phase::AwaitAuth
        } else {
            Phase::Authenticated
        };
    }

    fn can_resume_authenticated_tunnel(&self, id: u16, frame: &[u8]) -> bool {
        if self.link != Link::Tunnel
            || self.phase != Phase::AwaitIdentification
            || self.handshake_seen
        {
            return false;
        }
        match id {
            0x5001 => frame.len() <= 4096,
            0x5201 | 0x5202 | 0x5204 | 0xa100 | 0xa102
            | START_LOCATION_INFORMATION | STOP_LOCATION_INFORMATION
            | 0x4155 | 0x4158 | 0x4171 | 0xae01 | 0xad04 => frame.len() <= 8187,
            0x10db => self.config.destination_sharing && frame.len() <= 8187,
            0xad01 => frame.len() <= 8187 || split_applinks_update(frame, 8187).is_some(),
            _ => false,
        }
    }

    fn reset_resumed_handshake(&mut self, id: u16) {
        crate::wlog!(
            "[iap2] phone initiated fresh handshake rx=0x{id:04X} on resumed tunnel; resetting to real Identify/Auth"
        );
        self.resumed_authenticated = false;
        self.handshake_seen = true;
        self.identification_complete = false;
        self.authentication_complete = false;
        self.identification_published = false;
        self.semantic.clear();
        self.metadata.clear();
        self.rehandshake_reset = true;
        self.update_phase();
    }

    pub fn handle(&mut self, frame: &[u8]) -> Result<Option<Vec<u8>>, String> {
        let id = message_id(frame)?;
        if id != 0x5001 {
            crate::wlog!(
                "[iap2] rx=0x{id:04X} len={} phase={:?} link={}",
                frame.len(),
                self.phase,
                self.link
            );
        }
        if self.phase == Phase::Failed {
            return Err("iAP2 control session failed; a new link generation is required".into());
        }
        if self.resumed_authenticated && matches!(id, 0x1D00 | 0xAA00 | 0xAA02) {
            self.reset_resumed_handshake(id);
        } else if self.can_resume_authenticated_tunnel(id, frame) {
            // Wi-Fi iAPChannel rides inside an already pair-verified, encrypted
            // AirPlay session. When the local relay reconnects mid-session (e.g.
            // after link-layer reset or daemon restart), iOS resumes sending
            // post-auth control frames without re-running 0x1D00/0xAA00.
            crate::wlog!(
                "[iap2] resuming already-authenticated tunnel on rx=0x{id:04X} (skipping Identify/Auth)"
            );
            self.identification_complete = true;
            self.authentication_complete = true;
            self.resumed_authenticated = true;
            self.update_phase();
        }
        if matches!(id, 0x1D00 | 0x1D02 | 0x1D03 | 0xAA00 | 0xAA02 | 0xAA04 | 0xAA05) {
            self.handshake_seen = true;
        }
        match (self.phase, id) {
            // Not in this link's Identification: never let the receiver answer
            // it with LocationInformation the phone was not offered here.
            (_, START_LOCATION_INFORMATION | STOP_LOCATION_INFORMATION)
                if !self.link.offers_location() =>
            {
                crate::wlog!("[iap2] ignoring location 0x{id:04X}: not offered on link={}", self.link);
                Ok(None)
            }
            (_, 0x5201 | 0x5202 | 0x5204) if !self.link.offers_carplay_navigation() => {
                crate::wlog!("[iap2] ignoring route guidance 0x{id:04X}: not offered on link={}", self.link);
                Ok(None)
            }
            (_, 0x10db) if !self.config.destination_sharing || !self.link.offers_carplay_navigation() => {
                crate::wlog!(
                    "[iap2] ignoring 0x10DB: destination sharing unavailable on link={} enabled={}",
                    self.link,
                    self.config.destination_sharing
                );
                Ok(None)
            }
            (
                Phase::Authenticated,
                0x10db | LIBRARY_INFORMATION | 0x5201 | 0x5202 | 0x5204 | 0xa100 | 0xa102 | START_LOCATION_INFORMATION
                | STOP_LOCATION_INFORMATION | 0x4155 | 0x4158 | 0x4171 | 0xae01
                | 0xad01 | 0xad04,
            ) => {
                if id == 0xad01 && frame.len() > 8187 {
                    if let Some(chunks) = split_applinks_update(frame, 8187) {
                        if self.semantic.len() + chunks.len() <= 128 {
                            for chunk in chunks {
                                self.semantic.push_back(chunk);
                            }
                            return Ok(None);
                        }
                    }
                    crate::wlog!(
                        "[iap2] dropping oversized 0xAD01 (len={} queued={})",
                        frame.len(),
                        self.semantic.len()
                    );
                    return Ok(None);
                }
                if frame.len() > 8187 || self.semantic.len() == 128 {
                    crate::wlog!(
                        "[iap2] dropping semantic 0x{id:04X} (len={} queued={})",
                        frame.len(),
                        self.semantic.len()
                    );
                    return Ok(None);
                }
                self.semantic.push_back(frame.to_vec());
                Ok(None)
            }
            (Phase::Authenticated, 0x5001) => {
                // Keep native wire validation authoritative, with a bounded
                // backlog so metadata cannot starve the iAP2 timer loop.
                // Evict oldest updates so the cluster/MMI always shows the newest track.
                if frame.len() <= 4096 {
                    if self.metadata.len() >= 16 {
                        self.metadata.pop_front();
                    }
                    self.metadata.push_back(frame.to_vec());
                }
                Ok(None)
            }
            (_, 0x4E09) => {
                match crate::device_name::decode(frame) {
                    Ok(Some(name)) => self.pending_peer_name = Some(name),
                    Ok(None) => {}
                    Err(err) => crate::wlog!("[iap2] ignoring malformed 0x4E09 device name: {err}"),
                }
                Ok(None)
            }
            (Phase::AwaitIdentification, 0x1D00) => {
                let location = if self.link.offers_location() { "on" } else { "off" };
                crate::wlog!("[iap2] identification location={location} link={}", self.link);
                Ok(Some(self.identification_frame()))
            }
            (_, 0x1D02) => {
                self.identification_complete = true;
                self.update_phase();
                Ok(None)
            }
            (_, 0x1D03) => {
                // Retain the field IDs from the phone's reject message. These
                // are capability diagnostics, not accessory or phone identity.
                let mut fields = Vec::new();
                let mut offset = 6;
                while offset + 4 <= frame.len() {
                    let size = u16::from_be_bytes([frame[offset], frame[offset + 1]]) as usize;
                    if size < 4 || offset + size > frame.len() { break; }
                    fields.push(u16::from_be_bytes([frame[offset + 2], frame[offset + 3]]));
                    offset += size;
                }
                // The newest messages go first, and only the tunnel has them.
                if self.offers_library() && fields.iter().any(|f| matches!(f, 6 | 7)) {
                    self.config.no_library.set();
                    crate::wlog!("[iap2] identification rejected; again without the media library, reject={:02x?}",
                        &frame[6..frame.len().min(70)]);
                    return Ok(Some(self.identification_frame()));
                }
                // Parameter 6 is the list 0x5003 is in: ask once more without it, so a
                // phone that does not know the message still gets CarPlay.
                if fields.contains(&6) && !self.config.no_position.set() {
                    crate::wlog!("[iap2] identification rejected; again without 0x5003");
                    return Ok(Some(self.identification_frame()));
                }
                self.phase = Phase::Failed;
                self.resumed_authenticated = false;
                self.semantic.clear();
                self.metadata.clear();
                Err(format!("identification rejected by phone; fields={fields:?}"))
            }
            (_, 0xAA00) if !self.authentication_complete => {
                let cert = self.auth.certificate()?;
                Ok(Some(
                    AuthenticationCertificate { certificate: cert }.encode(),
                ))
            }
            (_, 0xAA02) if !self.authentication_complete => {
                let request = RequestAuthenticationChallengeResponse::decode(frame)
                    .map_err(|e| e.to_string())?;
                let response = self.auth.sign(&request.challenge)?;
                Ok(Some(AuthenticationResponse { response }.encode()))
            }
            (_, 0xAA05) => {
                self.authentication_complete = true;
                self.update_phase();
                Ok(None)
            }
            (_, 0xAA04) => {
                self.phase = Phase::Failed;
                self.resumed_authenticated = false;
                self.semantic.clear();
                self.metadata.clear();
                Err("MFi authentication rejected by phone".into())
            }
            (Phase::Authenticated, 0x5702) => {
                crate::wlog!("[iap2] replying 0x5703 WiFi config (ch={})", self.config.channel);
                Ok(Some(
                    AccessoryWiFiConfigurationInformation {
                        ssid: Some(self.config.ssid.clone()),
                        passphrase: Some(self.config.passphrase.clone()),
                        security_type: SecurityType::WpaWpa2,
                        channel: self.config.channel,
                    }
                    .encode(),
                ))
            }
            (Phase::Authenticated, 0x4300) => {
                let availability = CarPlayAvailability::decode(frame).map_err(|e| e.to_string())?;
                self.wireless_available = availability
                    .wireless_attributes
                    .and_then(|wireless| wireless.available)
                    == Some(true);
                crate::wlog!(
                    "[iap2] 0x4300 CarPlayAvailability wireless_available={}",
                    self.wireless_available
                );
                if !self.wireless_available {
                    self.wireless_refused = true;
                    /* Arm a one-shot restore only if the phone already reported Wi-Fi
                     * unavailable via 0x4E0D (BT redial while Wi-Fi was off). A link that
                     * never offered and refused while Wi-Fi was up/unknown stays refused
                     * across flaps. */
                    self.wireless_lost = self.wireless_unavailable_seen;
                    return Ok(None);
                }
                self.wireless_refused = false;
                self.wireless_offered = true;
                self.wireless_unavailable_seen = false;
                self.wireless_lost = false;
                Ok(Some(self.start_session()))
            }
            (Phase::Authenticated, 0x4E0D) => {
                let status = WirelessCarPlayUpdate::decode(frame)
                    .map_err(|e| e.to_string())?
                    .status;
                self.wireless_available = status == WirelessCarPlayStatus::Available;
                crate::wlog!(
                    "[iap2] 0x4E0D WirelessCarPlayUpdate status={status:?} available={}",
                    self.wireless_available
                );
                if !self.wireless_available {
                    self.wireless_unavailable_seen = true;
                    if self.wireless_offered {
                        self.wireless_lost = true;
                    }
                    return Ok(None);
                }
                self.wireless_unavailable_seen = false;
                /* Wi-Fi is back on a link that never dropped. The phone may not send
                 * another 0x4300, and it cannot join the AP without a new 0x4301, so
                 * offer the session again. Links that never offered 0x4300 (e.g. stale
                 * bonds, or a refusal as the first answer) stay idle. */
                if std::mem::take(&mut self.wireless_lost) {
                    self.wireless_restored = true;
                    return Ok(Some(self.start_session()));
                }
                Ok(None)
            }
            (_, 0x5702 | 0x4300) => {
                Err("CarPlay request before identification and MFi authentication complete".into())
            }
            _ => Ok(None),
        }
    }

    fn start_session(&self) -> Vec<u8> {
        CarPlayStartSession {
            wired_attributes: None,
            wireless_attributes: Some(CarPlayStartSessionWirelessAttributes {
                wifi_ssid: Some(self.config.ssid.clone()),
                passphrase: Some(self.config.passphrase.clone()),
                channel: Some(self.config.channel),
                ip_address: vec![self.config.ip_address.clone()],
                security_type: Some(SecurityType::WpaWpa2 as u8),
            }),
            port: Some(self.config.airplay_port),
            device_identifier: Some(self.config.device_id.clone()),
            public_key: self.config.pairing_id.clone(),
            source_version: Some(self.config.source_version.clone()),
        }
        .encode()
    }

    fn identification_frame(&self)->Vec<u8> {
        let mut frame=self.identification().encode();
        let mut off=6;
        while off+4<=frame.len() {
            let size=u16::from_be_bytes([frame[off],frame[off+1]]) as usize;
            if size<4||off+size>frame.len(){break;}
            if frame[off+2..off+4]==[0,22] {
                /* R29 LocationInformationComponent VehicleSpeedData. The
                 * vendored schema models only GPS/RMC, so extend on wire. */
                frame.splice(off+size..off+size,[0,4,0,20]);
                frame[off..off+2].copy_from_slice(&((size+4)as u16).to_be_bytes());break;
            }
            off+=size;
        }
        let length=frame.len() as u16;frame[2..4].copy_from_slice(&length.to_be_bytes());frame
    }
    fn offers_library(&self) -> bool {
        self.link == Link::Tunnel && !self.config.no_library.get()
    }

    fn identification(&self) -> IdentificationInformation {
        let offer_nav = self.link.offers_carplay_navigation();
        let offer_dest = self.config.destination_sharing && offer_nav;
        let offer_library = self.offers_library();
        let offer_position = !self.config.no_position.get();
        let ids = |values: &[u16]| {
            values.iter()
                .filter(|&&id| self.link.offers_location() || !is_location_message(id))
                .filter(|&&id| offer_nav || !is_route_guidance_message(id))
                .filter(|&&id| offer_dest || !is_destination_message(id))
                .filter(|&&id| offer_library || !is_library_message(id))
                .filter(|&&id| offer_position || id != SET_NOW_PLAYING)
                .flat_map(|id| id.to_be_bytes())
                .collect()
        };
        IdentificationInformation {
            name: self.config.name.clone(),
            model_identifier: self.config.model.clone(),
            manufacturer: self.config.manufacturer.clone(),
            serial_number: self.config.serial.clone(),
            firmware_version: self.config.firmware.clone(),
            hardware_version: self.config.hardware.clone(),
            // Native iOS 26.6.2 rejects the Identification exchange itself in
            // these capability lists (1D03 parameters 6/7 name all four IDs).
            messages_sent_by_accessory: ids(&[
                0xAA01, 0xAA03, 0x5703, 0x4301, 0x5000, 0x5002, SET_NOW_PLAYING, 0x5200, 0x5203, 0xa101,
                LOCATION_INFORMATION, 0x4154, 0x4156, 0x4157, 0x4159, 0x415B, 0x415C, 0x415D,
                0x415F, 0x4160, 0x4170, 0xAE00, 0xAE02, 0xAD00, 0xAD02, 0xAD03,
                0x10DA, 0x10DC, 0x10DD,
                START_LIBRARY_INFORMATION, 0x4C02, 0x4C03, 0x4C05, PLAY_LIBRARY_CURRENT_SELECTION,
                0x4C07, 0x4C08, 0x4C09,
            ]),
            messages_received_from_accessory: ids(&[
                0xAA00, 0xAA02, 0xAA04, 0xAA05, 0x5702, 0x4300, 0x4E09, 0x4E0D, 0x5001, 0x5201,
                0x5202, 0x5204, 0xa100, 0xa102, START_LOCATION_INFORMATION,
                STOP_LOCATION_INFORMATION, 0x4155, 0x4158, 0x4171, 0xAE01, 0xAD01, 0xAD04,
                0x10DB, LIBRARY_INFORMATION, 0x4C04,
            ]),
            power_providing_capability: PowerProvidingCapability::None,
            maximum_current_drawn_from_device: 0,
            supported_external_accessory_protocol: vec![],
            app_match_team_id: None,
            current_language: self.config.language.clone(),
            supported_language: self.config.supported_languages.clone(),
            serial_transport_component: vec![],
            usb_device_transport_component: vec![],
            usb_host_transport_component: vec![],
            bluetooth_transport_component: vec![BluetoothTransportComponent {
                id: 0,
                name: "Bluetooth".into(),
                supports_iap2_connection: true,
                bluetooth_transport_mac: self.config.bt_mac.to_vec(),
            }],
            vehicle_information_component: Some(VehicleInformationComponent {
                id:0x0f20,name:"Vehicle".into(),engine_type:self.config.vehicle_engine,
                display_name:Some(self.config.vehicle_display_name.clone()),
                maps_display_name:offer_dest.then(|| self.config.maps_display_name.clone()),
            }),
            vehicle_status_component: Some(VehicleStatusComponent {
                id:0x0f21,name:"VehicleStatus".into(),range:true,outside_temperature:true,range_warning:true,
            }),
            location_information_component: self.link.offers_location().then(|| LocationInformationComponent {
                id:0x0f22,name:"Location".into(),global_positioning_system_fix_data:true,
                recommended_minimum_specific_gps_transit_data:true,
            }),
            wireless_car_play_transport_component: Some(WirelessCarPlayTransportComponent {
                id: 1,
                name: self.config.ssid.clone(),
                supports_iap2_connection: true,
                supports_car_play: true,
            }),
            route_guidance_display_component: if offer_nav {
                vec![RouteGuidanceDisplayComponent {
                    id:16,name:"RouteGuidanceDisplayComponent".into(),
                    max_current_road_name_length:Some(256),max_destination_name_length:Some(256),
                    max_after_maneuver_road_name_length:Some(256),max_maneuver_description_length:Some(256),
                    max_guidance_maneuver_storage_capacity:Some(6),max_lane_guidance_description_length:Some(256),
                    max_lane_guidance_storage_capacity:Some(6),
                }]
            } else {
                vec![]
            },
        }
    }
}

pub fn message_id(frame: &[u8]) -> Result<u16, String> {
    if frame.len() < 6
        || frame[..2] != [0x40, 0x40]
        || u16::from_be_bytes([frame[2], frame[3]]) as usize != frame.len()
    {
        return Err("invalid iAP2 control frame".into());
    }
    Ok(u16::from_be_bytes([frame[4], frame[5]]))
}

const MAX_CSM_BUFFER: usize = 128 * 1024;

#[derive(Default)]
pub struct CsmReader {
    bytes: Vec<u8>,
}
impl CsmReader {
    pub fn push(&mut self, data: &[u8]) -> Result<Vec<Vec<u8>>, String> {
        if self.bytes.len().saturating_add(data.len()) > MAX_CSM_BUFFER {
            self.bytes.clear();
            return Err("CSM buffer overflow".into());
        }
        self.bytes.extend_from_slice(data);
        let mut frames = vec![];
        let mut offset = 0usize;
        while self.bytes.len() - offset >= 6 {
            let slice = &self.bytes[offset..];
            if slice[..2] != [0x40, 0x40] {
                self.bytes.clear();
                return Err("bad CSM marker".into());
            }
            let len = u16::from_be_bytes([slice[2], slice[3]]) as usize;
            if len < 6 {
                self.bytes.clear();
                return Err("bad CSM length".into());
            }
            if slice.len() < len {
                break;
            }
            frames.push(slice[..len].to_vec());
            offset += len;
        }
        if offset > 0 {
            self.bytes.drain(..offset);
        }
        Ok(frames)
    }
}

/// Split an oversized AppLinksUpdate (0xAD01) iAP2 frame into valid <= max_len
/// 0xAD01 frames so large unchunked catalogs fit through the 8187-byte loopback
/// semantic bridge without dropping any app entries.
fn split_applinks_update(frame: &[u8], max_len: usize) -> Option<Vec<Vec<u8>>> {
    if frame.len() < 6 || max_len < 10 || frame[0] != 0x40 || frame[1] != 0x40 {
        return None;
    }
    let declared = u16::from_be_bytes([frame[2], frame[3]]) as usize;
    if declared != frame.len() || frame[4] != 0xad || frame[5] != 0x01 {
        return None;
    }
    let mut header_tlvs: Vec<&[u8]> = Vec::new();
    let mut entry_tlvs: Vec<&[u8]> = Vec::new();
    let mut has_total_tlv = false;
    let mut off = 6usize;
    while off < frame.len() {
        if frame.len() - off < 4 {
            return None;
        }
        let tlv_len = u16::from_be_bytes([frame[off], frame[off + 1]]) as usize;
        let tlv_id = u16::from_be_bytes([frame[off + 2], frame[off + 3]]);
        if tlv_len < 4 || off + tlv_len > frame.len() {
            return None;
        }
        let slice = &frame[off..off + tlv_len];
        if tlv_id == 1 {
            entry_tlvs.push(slice);
        } else {
            if tlv_id == 2 {
                has_total_tlv = true;
            }
            header_tlvs.push(slice);
        }
        off += tlv_len;
    }
    let mut synth_total: Option<[u8; 6]> = None;
    if !has_total_tlv && !entry_tlvs.is_empty() && entry_tlvs.len() <= u16::MAX as usize {
        let n = (entry_tlvs.len() as u16).to_be_bytes();
        synth_total = Some([0x00, 0x06, 0x00, 0x02, n[0], n[1]]);
    }
    let header_bytes: usize =
        header_tlvs.iter().map(|s| s.len()).sum::<usize>() + synth_total.map_or(0, |t| t.len());
    if 6 + header_bytes > max_len {
        return None;
    }
    let build = |body: &[u8]| -> Vec<u8> {
        let total = (6 + body.len()) as u16;
        let mut out = Vec::with_capacity(6 + body.len());
        out.extend_from_slice(&[0x40, 0x40]);
        out.extend_from_slice(&total.to_be_bytes());
        out.extend_from_slice(&[0xad, 0x01]);
        out.extend_from_slice(body);
        out
    };
    let mut chunks = Vec::new();
    let mut cur = Vec::with_capacity(max_len);
    for h in header_tlvs {
        cur.extend_from_slice(h);
    }
    if let Some(t) = synth_total {
        cur.extend_from_slice(&t);
    }
    for entry in entry_tlvs {
        if 6 + entry.len() > max_len {
            return None;
        }
        if 6 + cur.len() + entry.len() > max_len {
            if !cur.is_empty() {
                chunks.push(build(&cur));
                cur.clear();
            }
        }
        cur.extend_from_slice(entry);
    }
    if !cur.is_empty() {
        chunks.push(build(&cur));
    }
    if chunks.is_empty() { None } else { Some(chunks) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn phone_name_is_generation_local_and_gated_by_both_exchanges() {
        let mut machine = ControlMachine::new(config(), TestAuth);
        machine
            .handle(&crate::device_name::frame("iPhone Луки".as_bytes()))
            .unwrap();
        assert!(machine.take_peer_name().is_none());
        authenticate(&mut machine);
        assert!(machine.take_peer_name().is_none());
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        assert_eq!(machine.take_peer_name().as_deref(), Some("iPhone Луки"));
        assert!(machine.take_peer_name().is_none());
        machine
            .handle(&crate::device_name::frame(b"Renamed iPhone\0"))
            .unwrap();
        assert_eq!(machine.take_peer_name().as_deref(), Some("Renamed iPhone"));
        let mut next = ControlMachine::new(config(), TestAuth);
        next.handle(&IdentificationAccepted {}.encode()).unwrap();
        authenticate(&mut next);
        assert!(next.take_peer_name().is_none());
        let mut failed = ControlMachine::new(config(), TestAuth);
        failed
            .handle(&crate::device_name::frame(b"Untrusted"))
            .unwrap();
        assert!(failed.handle(&[0x40, 0x40, 0, 6, 0xAA, 4]).is_err());
        assert!(failed.take_peer_name().is_none());
    }

    #[test]
    fn factory_identity_and_wireless_semantic_capabilities_are_used_on_wire() {
        let get = |key: &str| -> Option<String> {
            Some(match key {
                "CP_NAME" | "CP_MANUFACTURER" | "CP_FIRMWARE" => {
                    "obsolete override".into()
                }
                "CP_MODEL" | "CP_SERIAL" | "CP_HARDWARE" => {
                    "explicit unit value".into()
                }
                "CP_BT_MAC" | "CP_DEVICE_ID" => "02:00:00:00:00:01".into(),
                "CP_SSID" => "Wireless Test".into(),
                "CP_PASSPHRASE" => "testpassword".into(),
                "CP_CHANNEL" => "11".into(),
                "CP_IP_ADDRESS" => "127.0.0.1".into(),
                "CP_AIRPLAY_PORT" => "5000".into(),
                _ => return None,
            })
        };
        // The fixture uses a non-production basename; put it in a disposable
        // directory so this exercises the actual file loader and Config path.
        let dir = std::env::temp_dir().join(format!("mhi2q-factory-test-{}", std::process::id()));
        std::fs::create_dir(&dir).unwrap();
        let path = dir.join("dio_manager.json");
        std::fs::write(&path, include_str!("../probes/dio_manager.fixture.json")).unwrap();
        let lookup = |key: &str| {
            if key == "IPL_CONFIG_DIR_DIO_MANAGER" {
                Some(dir.to_str().unwrap().into())
            } else {
                get(key)
            }
        };
        let config = Config::from_lookup(&lookup).unwrap();
        let encoded = ControlMachine::new_for_tunnel(config, TestAuth)
            .identification()
            .encode();
        let identity = IdentificationInformation::decode(&encoded).unwrap();
        assert_eq!(identity.name, "QEMU MMI");
        assert_eq!(identity.manufacturer, "Test Manufacturer");
        assert_eq!(identity.firmware_version, "QEMU firmware");
        assert_eq!(identity.model_identifier, "explicit unit value");
        assert_eq!(identity.serial_number, "explicit unit value");
        assert_eq!(identity.hardware_version, "explicit unit value");
        assert_eq!(
            identity.messages_sent_by_accessory,
            vec![
                0xAA, 1, 0xAA, 3, 0x57, 3, 0x43, 1, 0x50, 0, 0x50, 2, 0x50, 3, 0x52, 0, 0x52, 3, 0xa1, 1,
                0xff, 0xfb, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x41, 0x59, 0x41, 0x5b, 0x41,
                0x5c, 0x41, 0x5d, 0x41, 0x5f, 0x41, 0x60, 0x41, 0x70, 0xae, 0x00, 0xae, 0x02,
                0xad, 0x00, 0xad, 0x02, 0xad, 0x03, 0x10, 0xda, 0x10, 0xdc, 0x10, 0xdd,
                0x4c, 0x00, 0x4c, 0x02, 0x4c, 0x03, 0x4c, 0x05, 0x4c, 0x06, 0x4c, 0x07, 0x4c, 0x08, 0x4c, 0x09,
            ]
        );
        assert_eq!(
            identity.messages_received_from_accessory,
            vec![
                0xAA, 0, 0xAA, 2, 0xAA, 4, 0xAA, 5, 0x57, 2, 0x43, 0, 0x4E, 0x09, 0x4E, 0x0D, 0x50,
                1, 0x52, 1, 0x52, 2, 0x52, 4, 0xa1, 0, 0xa1, 2, 0xff, 0xfa, 0xff, 0xfc, 0x41,
                0x55, 0x41, 0x58, 0x41, 0x71, 0xae, 0x01, 0xad, 0x01, 0xad, 0x04, 0x10, 0xdb,
                0x4c, 0x01, 0x4c, 0x04,
            ]
        );
        assert!(identity.usb_host_transport_component.is_empty());
        assert!(identity.usb_device_transport_component.is_empty());
        assert_eq!(
            identity.bluetooth_transport_component[0].bluetooth_transport_mac,
            [2, 0, 0, 0, 0, 1]
        );
        assert!(
            identity
                .wireless_car_play_transport_component
                .unwrap()
                .supports_car_play
        );
        std::fs::write(&path, "{}").unwrap();
        assert!(
            Config::from_lookup(&lookup)
                .unwrap_err()
                .contains("accessoryIdentification")
        );
        std::fs::write(&path, [0xFF]).unwrap();
        assert!(Config::from_lookup(&lookup).unwrap_err().contains("UTF-8"));
        std::fs::write(&path, vec![b' '; 1024 * 1024 + 1]).unwrap();
        assert!(
            Config::from_lookup(&lookup)
                .unwrap_err()
                .contains("exceeds 1 MiB")
        );
        std::fs::remove_file(&path).unwrap();
        assert!(
            Config::from_lookup(&lookup)
                .unwrap_err()
                .contains("cannot read")
        );
        std::fs::remove_dir(&dir).unwrap();
    }

    struct TestAuth;
    impl AuthProvider for TestAuth {
        fn certificate(&mut self) -> Result<Vec<u8>, String> {
            Ok(vec![1, 2, 3])
        }
        fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
            Ok(challenge.iter().rev().copied().collect())
        }
    }

    fn config() -> Config {
        Config {
            name: "Audi Test".into(),
            manufacturer: "Audi".into(),
            model: "MHI2Q".into(),
            serial: "test".into(),
            firmware: "test".into(),
            hardware: "test".into(),
            bt_mac: [1, 2, 3, 4, 5, 6],
            ssid: "Test-AP".into(),
            passphrase: "test-passphrase".into(),
            channel: 11,
            ip_address: "fe80::1".into(),
            airplay_port: 7000,
            device_id: "01:02:03:04:05:06".into(),
            pairing_id: None,
            source_version: "test".into(),
            vehicle_engine: EngineType::Gas,
            language: "en".into(),
            supported_languages: vec!["en".into()],
            vehicle_display_name: "Audi".into(),
            destination_sharing: true,
            no_position: Default::default(),
            no_library: Default::default(),
            maps_display_name: "Audi".into(),
        }
    }

    fn authenticate(machine: &mut ControlMachine<TestAuth>) {
        let cert = machine
            .handle(&RequestAuthenticationCertificate {}.encode())
            .unwrap()
            .unwrap();
        assert_eq!(
            AuthenticationCertificate::decode(&cert)
                .unwrap()
                .certificate,
            [1, 2, 3]
        );
        let answer = machine
            .handle(
                &RequestAuthenticationChallengeResponse {
                    challenge: vec![4, 5, 6],
                }
                .encode(),
            )
            .unwrap()
            .unwrap();
        assert_eq!(
            AuthenticationResponse::decode(&answer).unwrap().response,
            [6, 5, 4]
        );
        machine
            .handle(&AuthenticationSucceeded {}.encode())
            .unwrap();
    }

    #[test]
    fn authentication_first_keeps_bootstrap_gated_until_identification() {
        let mut machine = ControlMachine::new(config(), TestAuth);
        authenticate(&mut machine);
        assert_eq!(machine.phase(), Phase::AwaitIdentification);
        assert!(
            machine
                .handle(&RequestAccessoryWiFiConfigurationInformation {}.encode())
                .is_err()
        );
        let availability = CarPlayAvailability {
            wired_attributes: None,
            wireless_attributes: Some(CarPlayAvailabilityWirelessAttributes {
                available: Some(true),
                bluetooth_transport_identifier: None,
            }),
        }
        .encode();
        assert!(machine.handle(&availability).is_err());
        let ident = machine
            .handle(&StartIdentification {}.encode())
            .unwrap()
            .unwrap();
        assert!(IdentificationInformation::decode(&ident).is_ok());
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        assert_eq!(machine.phase(), Phase::Authenticated);
        assert!(machine.handle(&availability).unwrap().is_some());
        assert!(
            machine
                .handle(&RequestAccessoryWiFiConfigurationInformation {}.encode())
                .unwrap()
                .is_some()
        );
    }

    #[test]
    fn identification_can_complete_between_authentication_requests() {
        let mut machine = ControlMachine::new(config(), TestAuth);
        assert!(
            machine
                .handle(&RequestAuthenticationCertificate {}.encode())
                .unwrap()
                .is_some()
        );
        machine.handle(&StartIdentification {}.encode()).unwrap();
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        assert_eq!(machine.phase(), Phase::AwaitAuth);
        assert!(
            machine
                .handle(&RequestAccessoryWiFiConfigurationInformation {}.encode())
                .is_err()
        );
        authenticate(&mut machine);
        assert_eq!(machine.phase(), Phase::Authenticated);
        // Duplicate completion messages cannot regress a completed session.
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        machine
            .handle(&AuthenticationSucceeded {}.encode())
            .unwrap();
        assert_eq!(machine.phase(), Phase::Authenticated);
    }

    #[test]
    fn every_identification_authentication_interleaving_gates_credentials() {
        // Merge the two ordered exchanges: 2 identification messages and
        // 3 authentication messages have ten legal interleavings.
        let identification = [
            StartIdentification {}.encode(),
            IdentificationAccepted {}.encode(),
        ];
        let authentication = [
            RequestAuthenticationCertificate {}.encode(),
            RequestAuthenticationChallengeResponse {
                challenge: vec![4, 5, 6],
            }
            .encode(),
            AuthenticationSucceeded {}.encode(),
        ];
        let wifi = RequestAccessoryWiFiConfigurationInformation {}.encode();
        let carplay = CarPlayAvailability {
            wired_attributes: None,
            wireless_attributes: Some(CarPlayAvailabilityWirelessAttributes {
                available: Some(true),
                bluetooth_transport_identifier: None,
            }),
        }
        .encode();
        let mut permutations = 0;
        for first_ident in 0..5 {
            for second_ident in first_ident + 1..5 {
                let mut machine = ControlMachine::new(config(), TestAuth);
                let (mut ident_index, mut auth_index) = (0, 0);
                for step in 0..5 {
                    let frame = if step == first_ident || step == second_ident {
                        ident_index += 1;
                        &identification[ident_index - 1]
                    } else {
                        auth_index += 1;
                        &authentication[auth_index - 1]
                    };
                    let reply = machine.handle(frame).unwrap();
                    match message_id(frame).unwrap() {
                        0x1D00 => {
                            IdentificationInformation::decode(&reply.unwrap()).unwrap();
                        }
                        0xAA00 => {
                            assert_eq!(
                                AuthenticationCertificate::decode(&reply.unwrap())
                                    .unwrap()
                                    .certificate,
                                [1, 2, 3]
                            );
                        }
                        0xAA02 => {
                            assert_eq!(
                                AuthenticationResponse::decode(&reply.unwrap())
                                    .unwrap()
                                    .response,
                                [6, 5, 4]
                            );
                        }
                        _ => assert!(reply.is_none()),
                    }
                    let complete = ident_index == 2 && auth_index == 3;
                    assert_eq!(machine.handle(&wifi).is_ok(), complete);
                    assert_eq!(machine.handle(&carplay).is_ok(), complete);
                    assert_eq!(machine.phase() == Phase::Authenticated, complete);
                }
                permutations += 1;
            }
        }
        assert_eq!(permutations, 10);
    }

    #[test]
    fn either_failure_is_terminal_in_both_orders_and_new_session_resets() {
        for failure in [0xAA04u16, 0x1D03] {
            for completed in 0..4 {
                let mut machine = ControlMachine::new(config(), TestAuth);
                if completed == 1 || completed == 3 {
                    machine.handle(&IdentificationAccepted {}.encode()).unwrap();
                }
                if completed == 2 || completed == 3 {
                    authenticate(&mut machine);
                }
                let [hi, lo] = failure.to_be_bytes();
                assert!(machine.handle(&[0x40, 0x40, 0, 6, hi, lo]).is_err());
                assert_eq!(machine.phase(), Phase::Failed);
                for id in [0xAA00u16, 0xAA05, 0x1D00, 0x1D02, 0x5702, 0x4300] {
                    let [hi, lo] = id.to_be_bytes();
                    assert!(machine.handle(&[0x40, 0x40, 0, 6, hi, lo]).is_err());
                    assert_eq!(machine.phase(), Phase::Failed);
                }
                let mut next = ControlMachine::new(config(), TestAuth);
                assert_eq!(next.phase(), Phase::AwaitIdentification);
                authenticate(&mut next);
                assert_eq!(next.phase(), Phase::AwaitIdentification);
            }
        }
    }

    #[test]
    fn media_library_is_offered_on_the_tunnel_and_dropped_first() {
        let sent = |frame: &[u8]| -> Vec<u16> {
            let id = IdentificationInformation::decode(frame).unwrap();
            id.messages_sent_by_accessory.chunks_exact(2)
                .chain(id.messages_received_from_accessory.chunks_exact(2))
                .map(|id| u16::from_be_bytes([id[0], id[1]])).collect()
        };
        let library: Vec<u16> = (0x4c00..=0x4c09).collect();
        let shared = config();
        let rfcomm = ControlMachine::new(shared.clone(), TestAuth).identification_frame();
        assert!(!sent(&rfcomm).iter().any(|id| library.contains(id)));
        for field in [6u8, 7] {
            let shared = config();
            let mut machine = ControlMachine::new_for_tunnel(shared.clone(), TestAuth);
            let ids = sent(&machine.identification_frame());
            assert!(library.iter().all(|id| ids.contains(id)));
            let reject = [0x40, 0x40, 0, 10, 0x1d, 3, 0, 4, 0, field];
            let ids = sent(&machine.handle(&reject).unwrap().unwrap());
            assert!(!ids.iter().any(|id| library.contains(id)) && ids.contains(&0x5003));
            /* Later links leave it out from the start. */
            let next = ControlMachine::new_for_tunnel(shared, TestAuth).identification_frame();
            assert!(!sent(&next).iter().any(|id| library.contains(id)));
        }
    }

    #[test]
    fn now_playing_identification_includes_start_and_stop() {
        // Physical HU capture 4040000a1d0300040006 flags parameter 6.
        // The failed capability list advertised Now Playing without its stop.
        let mut machine = ControlMachine::new(config(), TestAuth);
        let reply = machine.handle(&StartIdentification {}.encode()).unwrap().unwrap();
        let identity = IdentificationInformation::decode(&reply).unwrap();
        let sent: Vec<_> = identity.messages_sent_by_accessory.chunks_exact(2)
            .map(|id| u16::from_be_bytes([id[0], id[1]])).collect();
        assert!(sent.contains(&0x5000) && sent.contains(&0x5002) && sent.contains(&0x5003));
        // The first rejection of the list is answered without 0x5003, in the same exchange.
        let reject = [0x40, 0x40, 0, 10, 0x1d, 3, 0, 4, 0, 6];
        let reply = machine.handle(&reject).unwrap().unwrap();
        let sent: Vec<_> = IdentificationInformation::decode(&reply).unwrap()
            .messages_sent_by_accessory.chunks_exact(2)
            .map(|id| u16::from_be_bytes([id[0], id[1]])).collect();
        assert!(sent.contains(&0x5000) && sent.contains(&0x5002) && !sent.contains(&0x5003));
        assert_ne!(machine.phase(), Phase::Failed);
        // Every machine made from the same configuration leaves it out from then on.
        assert!(!ControlMachine::new_for_tunnel(machine.config.clone(), TestAuth)
            .identification_frame().windows(2).any(|w| w == [0x50, 0x03]));
        assert_eq!(machine.handle(&reject).unwrap_err(),
                   "identification rejected by phone; fields=[6]");
        assert_eq!(machine.phase(), Phase::Failed);
    }

    #[test]
    fn identification_omits_ids_rejected_by_native_ios_bluetooth() {
        // Captured iOS 26.6.2 1D03: parameter 6 = 1D01;
        // parameter 7 = 1D00,1D02,1D03. These are implicit protocol messages.
        let mut machine = ControlMachine::new(config(), TestAuth);
        let reply = machine
            .handle(&StartIdentification {}.encode())
            .unwrap()
            .unwrap();
        let identity = IdentificationInformation::decode(&reply).unwrap();
        for list in [
            &identity.messages_sent_by_accessory,
            &identity.messages_received_from_accessory,
        ] {
            assert!(
                list.chunks_exact(2)
                    .all(|id| !(0x1D00..=0x1D03).contains(&u16::from_be_bytes([id[0], id[1]])))
            );
        }
        assert!(identity.bluetooth_transport_component[0].supports_iap2_connection);
        assert!(identity.usb_device_transport_component.is_empty());
        assert!(identity.usb_host_transport_component.is_empty());
    }

    #[test]
    fn bluetooth_identification_omits_location_route_guidance_and_destination() {
        let reply = ControlMachine::new(config(), TestAuth)
            .handle(&StartIdentification {}.encode()).unwrap().unwrap();
        let identity = IdentificationInformation::decode(&reply).unwrap();
        assert!(identity.location_information_component.is_none());
        assert!(identity.route_guidance_display_component.is_empty());
        assert!(
            identity
                .vehicle_information_component
                .as_ref()
                .unwrap()
                .maps_display_name
                .is_none()
        );
        for list in [
            &identity.messages_sent_by_accessory,
            &identity.messages_received_from_accessory,
        ] {
            assert!(list.chunks_exact(2).all(|bytes| {
                let id = u16::from_be_bytes([bytes[0], bytes[1]]);
                !is_location_message(id)
                    && !is_route_guidance_message(id)
                    && !is_destination_message(id)
            }));
        }
    }

    #[test]
    fn route_guidance_and_destination_reach_receiver_only_on_the_tunnel() {
        let frames: [[u8; 6]; 4] = [
            [0x40, 0x40, 0, 6, 0x52, 0x01],
            [0x40, 0x40, 0, 6, 0x52, 0x02],
            [0x40, 0x40, 0, 6, 0x52, 0x04],
            [0x40, 0x40, 0, 6, 0x10, 0xdb],
        ];
        for (mut machine, served) in [
            (ControlMachine::new(config(), TestAuth), false),
            (ControlMachine::new_for_tunnel(config(), TestAuth), true),
        ] {
            machine.handle(&IdentificationAccepted {}.encode()).unwrap();
            machine.handle(&AuthenticationSucceeded {}.encode()).unwrap();
            assert_eq!(machine.phase(), Phase::Authenticated);
            for frame in &frames {
                assert_eq!(machine.handle(frame).unwrap(), None);
            }
            let queued: Vec<_> = std::iter::from_fn(|| machine.take_semantic()).collect();
            let expected: Vec<Vec<u8>> = if served {
                frames.iter().map(|f| f.to_vec()).collect()
            } else {
                vec![]
            };
            assert_eq!(queued, expected, "link={}", machine.link);
        }
    }

    #[test]
    fn location_requests_reach_the_receiver_only_on_the_tunnel() {
        let start = [0x40, 0x40, 0, 6, 0xff, 0xfa];
        let stop = [0x40, 0x40, 0, 6, 0xff, 0xfc];
        for (mut machine, served) in [
            (ControlMachine::new(config(), TestAuth), false),
            (ControlMachine::new_for_tunnel(config(), TestAuth), true),
        ] {
            machine.handle(&IdentificationAccepted {}.encode()).unwrap();
            machine.handle(&AuthenticationSucceeded {}.encode()).unwrap();
            assert_eq!(machine.phase(), Phase::Authenticated);
            assert_eq!(machine.handle(&start).unwrap(), None);
            assert_eq!(machine.handle(&stop).unwrap(), None);
            let queued: Vec<_> = std::iter::from_fn(|| machine.take_semantic()).collect();
            let expected: Vec<Vec<u8>> =
                if served { vec![start.to_vec(), stop.to_vec()] } else { vec![] };
            assert_eq!(queued, expected, "link={}", machine.link);
        }
    }

    #[test]
    fn tunnel_identification_matches_release_bytes() {
        let reply = ControlMachine::new_for_tunnel(config(), TestAuth)
            .handle(&StartIdentification {}.encode()).unwrap().unwrap();
        let hex: String = reply.iter().map(|b| format!("{b:02x}")).collect();
        // Full reply for config(), including AppLinks, Destination Sharing IDs,
        // MapsDisplayName (sub-TLV 8), and the VehicleSpeedData splice.
        assert_eq!(hex, concat!(
            "404001f11d01000e000041756469205465737400000a00014d48493251000009",
            "0002417564690000090003746573740000090004746573740000090005746573",
            "7400004e0006aa01aa035703430150005002500352005203a101fffb41544156",
            "41574159415b415c415d415f41604170ae00ae02ad00ad02ad0310da10dc10dd4c004c024c034c054c064c074c084c090036",
            "0007aa00aa02aa04aa05570243004e094e0d5001520152025204a100a102fffa",
            "fffc415541584171ae01ad01ad0410db4c014c0400050008000006000900000007000c65",
            "6e000007000d656e0000260011000600000000000e0001426c7565746f6f7468",
            "0000040002000a0003010203040506002d0014000600000f20000c0001566568",
            "69636c6500000500020000090006417564690000090008417564690000280015",
            "000600000f210012000156656869636c65537461747573000004000300040004",
            "0004000600230016000600000f22000d00014c6f636174696f6e000004001100",
            "04001200040014001e0018000600000001000c0001546573742d415000000400",
            "02000400040056001e00060000001000220001526f75746547756964616e6365",
            "446973706c6179436f6d706f6e656e7400000600020100000600030100000600",
            "040100000600050100000600060006000600070100000600080006",
        ));
    }

    #[test]
    fn identification_omits_theme_assets_and_duplicate_transport_subparams() {
        for mut machine in [
            ControlMachine::new(config(), TestAuth),
            ControlMachine::new_for_tunnel(config(), TestAuth),
        ] {
            let reply = machine
                .handle(&StartIdentification {}.encode())
                .unwrap()
                .unwrap();
            let top = iap2_csm::split_params(&reply[6..]);
            let bt = top
                .iter()
                .find(|(id, _)| *id == 17)
                .map(|(_, body)| iap2_csm::split_params(body))
                .expect("BluetoothTransportComponent");
            let bt_ids: Vec<u16> = bt.iter().map(|(id, _)| *id).collect();
            assert_eq!(bt_ids, vec![0, 1, 2, 3]);

            let wcp = top
                .iter()
                .find(|(id, _)| *id == 24)
                .map(|(_, body)| iap2_csm::split_params(body))
                .expect("WirelessCarPlayTransportComponent");
            let wcp_ids: Vec<u16> = wcp.iter().map(|(id, _)| *id).collect();
            // Sub-param 5 (void) on tag 24 is iOS 27 SupportsThemeAssets (CarPlay Ultra).
            assert_eq!(wcp_ids, vec![0, 1, 2, 4]);
        }
    }

    #[test]
    fn identification_auth_wifi_and_carplay_start() {
        let mut machine = ControlMachine::new(config(), TestAuth);
        assert!(
            machine
                .handle(&RequestAccessoryWiFiConfigurationInformation {}.encode())
                .is_err()
        );
        let ident = machine
            .handle(&StartIdentification {}.encode())
            .unwrap()
            .unwrap();
        let decoded = IdentificationInformation::decode(&ident).unwrap();
        assert!(
            decoded
                .wireless_car_play_transport_component
                .unwrap()
                .supports_car_play
        );
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        let cert = machine
            .handle(&RequestAuthenticationCertificate {}.encode())
            .unwrap()
            .unwrap();
        assert_eq!(
            AuthenticationCertificate::decode(&cert)
                .unwrap()
                .certificate,
            [1, 2, 3]
        );
        let answer = machine
            .handle(
                &RequestAuthenticationChallengeResponse {
                    challenge: vec![4, 5, 6],
                }
                .encode(),
            )
            .unwrap()
            .unwrap();
        assert_eq!(
            AuthenticationResponse::decode(&answer).unwrap().response,
            [6, 5, 4]
        );
        machine
            .handle(&AuthenticationSucceeded {}.encode())
            .unwrap();
        assert_eq!(machine.phase(), Phase::Authenticated);
        let wifi = machine
            .handle(&RequestAccessoryWiFiConfigurationInformation {}.encode())
            .unwrap()
            .unwrap();
        let parsed = AccessoryWiFiConfigurationInformation::decode(&wifi).unwrap();
        assert_eq!(parsed.ssid.as_deref(), Some("Test-AP"));
        assert_eq!(parsed.channel, 11);
        let available = CarPlayAvailability {
            wired_attributes: None,
            wireless_attributes: Some(CarPlayAvailabilityWirelessAttributes {
                available: Some(true),
                bluetooth_transport_identifier: None,
            }),
        };
        let start = machine.handle(&available.encode()).unwrap().unwrap();
        let parsed = CarPlayStartSession::decode(&start).unwrap();
        assert_eq!(parsed.wireless_attributes.unwrap().channel, Some(11));
        assert_eq!(parsed.public_key, None);
        let id = "12345678-1234-4234-8234-123456789ABC";
        let bound = bind_receiver_identity(&start, id).unwrap();
        let parsed = CarPlayStartSession::decode(&bound).unwrap();
        assert_eq!(parsed.public_key.as_deref(), Some(id));
        assert_eq!(bind_receiver_identity(&bound, id).unwrap(), bound);
        assert!(bind_receiver_identity(&bound, "different-pi").is_err());
        assert!(bind_receiver_identity(&start, "").is_err());
        assert!(bind_receiver_identity(&start, "pi with spaces").is_err());
        assert!(bind_receiver_identity(&start, &"a".repeat(253)).is_err());
        assert!(bind_receiver_identity(&[0], id).is_err());

        for wireless in [None, Some(false)] {
            let unavailable = CarPlayAvailability {
                wired_attributes: None,
                wireless_attributes: Some(CarPlayAvailabilityWirelessAttributes {
                    available: wireless,
                    bluetooth_transport_identifier: None,
                }),
            };
            assert!(machine.handle(&unavailable.encode()).unwrap().is_none());
        }
        assert!(
            machine
                .handle(
                    &CarPlayAvailability {
                        wired_attributes: None,
                        wireless_attributes: None,
                    }
                    .encode()
                )
                .unwrap()
                .is_none()
        );
    }

    #[test]
    fn wireless_status_offers_a_session_only_after_it_was_lost() {
        let status = |available| {
            WirelessCarPlayUpdate {
                status: if available {
                    WirelessCarPlayStatus::Available
                } else {
                    WirelessCarPlayStatus::Unavailable
                },
            }
            .encode()
        };
        let offer = CarPlayAvailability {
            wired_attributes: None,
            wireless_attributes: Some(CarPlayAvailabilityWirelessAttributes {
                available: Some(true),
                bluetooth_transport_identifier: None,
            }),
        }
        .encode();
        let mut machine = ControlMachine::new(config(), TestAuth);
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        machine.handle(&AuthenticationSucceeded {}.encode()).unwrap();

        // Ordinary connection: the status alone starts nothing, 0x4300 does.
        assert!(machine.handle(&status(true)).unwrap().is_none());
        assert!(machine.handle(&offer).unwrap().is_some());
        assert!(machine.handle(&status(true)).unwrap().is_none());

        // Wi-Fi off, then on: exactly one new offer, whatever is repeated.
        assert!(machine.handle(&status(false)).unwrap().is_none());
        assert!(machine.handle(&status(false)).unwrap().is_none());
        assert!(!machine.wireless_available());
        let start = machine.handle(&status(true)).unwrap().unwrap();
        assert_eq!(message_id(&start).unwrap(), 0x4301);
        assert!(machine.wireless_available());
        assert!(machine.handle(&status(true)).unwrap().is_none());

        // A phone that does send 0x4300 first is answered once.
        assert!(machine.handle(&status(false)).unwrap().is_none());
        assert!(machine.handle(&offer).unwrap().is_some());
        assert!(machine.handle(&status(true)).unwrap().is_none());
    }

    #[test]
    fn split_csm_reassembles() {
        let frame = StartIdentification {}.encode();
        let mut reader = CsmReader::default();
        assert!(reader.push(&frame[..3]).unwrap().is_empty());
        assert_eq!(reader.push(&frame[3..]).unwrap(), vec![frame]);
    }
    #[test]
    fn metadata_waits_for_authentication_and_has_bounded_backlog() {
        let mut machine = ControlMachine::new(config(), TestAuth);
        let frame = [0x40, 0x40, 0, 6, 0x50, 1];
        machine.handle(&frame).unwrap();
        assert!(machine.take_metadata().is_none());
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        machine
            .handle(&AuthenticationSucceeded {}.encode())
            .unwrap();
        for _ in 0..100 {
            machine.handle(&frame).unwrap();
        }
        assert_eq!(machine.metadata.len(), 16);
        assert_eq!(machine.take_metadata(), Some(frame.to_vec()));
        let subscription =
            iap2_csm::messages::now_playing::StartNowPlayingUpdates::decode(&ControlMachine::<
                TestAuth,
            >::metadata_subscription(
            ))
            .unwrap();
        assert!(subscription.media_item_attributes.unwrap().title);
        assert!(ControlMachine::<TestAuth>::metadata_subscription()
            .windows(4).any(|w| w == [0, 4, 0, 13]));
        let playback = subscription.playback_attributes.unwrap();
        assert!(playback.elapsed_ms);
        assert!(playback.app_bundle_id);
    }

    #[test]
    fn telephony_and_power_subscriptions_and_large_list_updates_route_through_semantic() {
        // Matches car-verified tests/tel_hook_test.c verified_start (recents=25, favorites=0).
        let list_req = ControlMachine::<UnavailableAuth>::list_updates_subscription(25, 0);
        let expected_payload: &[u8] = &[
            0x00, 0x2c, 0x00, 0x01,
            0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x04, 0x00, 0x02,
            0x00, 0x04, 0x00, 0x03, 0x00, 0x04, 0x00, 0x04, 0x00, 0x04, 0x00, 0x05,
            0x00, 0x04, 0x00, 0x06, 0x00, 0x04, 0x00, 0x07, 0x00, 0x04, 0x00, 0x08,
            0x00, 0x04, 0x00, 0x09,
            0x00, 0x06, 0x00, 0x03, 0x00, 0x19,
            0x00, 0x05, 0x00, 0x04, 0x01,
            0x00, 0x1c, 0x00, 0x06,
            0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x04, 0x00, 0x02,
            0x00, 0x04, 0x00, 0x03, 0x00, 0x04, 0x00, 0x04, 0x00, 0x04, 0x00, 0x05,
            0x00, 0x06, 0x00, 0x08, 0x00, 0x00,
        ];
        assert_eq!(message_id(&list_req).unwrap(), 0x4170);
        assert_eq!(&list_req[6..], expected_payload);

        let comm_req = ControlMachine::<UnavailableAuth>::communications_subscription();
        assert_eq!(message_id(&comm_req).unwrap(), 0x4157);
        let decoded_comm = StartCommunicationsUpdates::decode(&comm_req).unwrap();
        assert!(decoded_comm.signal_strength && decoded_comm.carrier_name);

        let power_req = ControlMachine::<UnavailableAuth>::power_subscription();
        assert_eq!(message_id(&power_req).unwrap(), 0xAE00);
        let decoded_power = StartPowerUpdates::decode(&power_req).unwrap();
        assert!(decoded_power.battery_charging_state && decoded_power.battery_charge_level);
        assert!(!decoded_power.maximum_current_drawn_from_accessory);

        let mut machine = ControlMachine::new(config(), TestAuth);
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();
        machine.handle(&AuthenticationSucceeded {}.encode()).unwrap();

        let comm = [0x40, 0x40, 0, 6, 0x41, 0x58];
        let power = [0x40, 0x40, 0, 6, 0xAE, 0x01];
        let mut large_list = vec![0u8; 5000];
        large_list[..6].copy_from_slice(&[0x40, 0x40, (5000 >> 8) as u8, (5000 & 0xff) as u8, 0x41, 0x71]);
        machine.handle(&comm).unwrap();
        machine.handle(&power).unwrap();
        machine.handle(&large_list).unwrap();
        assert_eq!(machine.take_semantic().as_deref(), Some(&comm[..]));
        assert_eq!(machine.take_semantic().as_deref(), Some(&power[..]));
        assert_eq!(machine.take_semantic().as_deref(), Some(&large_list[..]));
    }

    #[test]
    fn eu_24g_channels_and_configurable_identity_strings() {
        let dir = std::env::temp_dir().join(format!("mhi2q-eu-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("dio_manager.json");
        std::fs::write(&path, include_str!("../probes/dio_manager.fixture.json")).unwrap();

        let base = |extra: &[(&str, &str)]| -> Result<Config, String> {
            Config::from_lookup(&|key| {
                for (k, v) in extra {
                    if *k == key {
                        return Some((*v).to_string());
                    }
                }
                match key {
                    "IPL_CONFIG_DIR_DIO_MANAGER" => Some(dir.to_str().unwrap().into()),
                    "CP_MODEL" | "CP_SERIAL" | "CP_HARDWARE" => Some("unit".into()),
                    "CP_BT_MAC" | "CP_DEVICE_ID" => Some("02:00:00:00:00:01".into()),
                    "CP_SSID" => Some("Wireless Test".into()),
                    "CP_PASSPHRASE" => Some("testpassword".into()),
                    "CP_CHANNEL" => Some("11".into()),
                    "CP_IP_ADDRESS" => Some("127.0.0.1".into()),
                    "CP_AIRPLAY_PORT" => Some("5000".into()),
                    _ => None,
                }
            })
        };

        // Default US unit: 12..13 and 5 GHz rejected.
        assert!(base(&[("CP_CHANNEL", "12")]).is_err());
        assert!(base(&[("CP_CHANNEL", "36")]).is_err());

        // EU 2.4 GHz channels 12-13 allowed when configured; 14 and 5 GHz still rejected.
        assert_eq!(base(&[("CP_CHANNEL", "12"), ("CP_ALLOW_EU_CHANNELS", "1")]).unwrap().channel, 12);
        assert_eq!(base(&[("CP_CHANNEL", "13"), ("CP_REGION", "EU")]).unwrap().channel, 13);
        assert_eq!(base(&[("CP_CHANNEL", "13"), ("CP_COUNTRY", "DE")]).unwrap().channel, 13);
        assert!(base(&[("CP_CHANNEL", "13"), ("CP_COUNTRY", "US")]).is_err());
        assert!(base(&[("CP_CHANNEL", "14"), ("CP_ALLOW_EU_CHANNELS", "1")]).is_err());
        assert!(base(&[("CP_CHANNEL", "36"), ("CP_ALLOW_EU_CHANNELS", "1")]).is_err());

        // Configurable language and vehicle display name (fallback to displayName, never manufacturer).
        let cfg_default = base(&[]).unwrap();
        assert_eq!(cfg_default.language, "en");
        assert_eq!(cfg_default.supported_languages, vec!["en"]);
        assert_eq!(cfg_default.manufacturer, "Test Manufacturer");
        assert_eq!(cfg_default.vehicle_display_name, "QEMU MMI");

        let cfg_custom = base(&[
            ("CP_LANGUAGE", "de"),
            ("CP_SUPPORTED_LANGUAGES", "de, en"),
            ("CP_VEHICLE_DISPLAY_NAME", "Porsche"),
        ])
        .unwrap();
        assert_eq!(cfg_custom.supported_languages, vec!["de", "en"]);
        let encoded = ControlMachine::new_for_tunnel(cfg_custom, TestAuth)
            .identification()
            .encode();
        let identity = IdentificationInformation::decode(&encoded).unwrap();
        assert_eq!(identity.current_language, "de");
        assert_eq!(identity.supported_language, vec!["de", "en"]);
        assert_eq!(
            identity.vehicle_information_component.as_ref().unwrap().display_name.as_deref(),
            Some("Porsche")
        );
        assert_eq!(
            identity.vehicle_information_component.unwrap().maps_display_name.as_deref(),
            Some("Porsche")
        );

        let cfg_maps = base(&[
            ("CP_VEHICLE_DISPLAY_NAME", "Audi"),
            ("IAP2_MAPS_DISPLAY_NAME", "Audi MMI"),
        ])
        .unwrap();
        assert!(cfg_maps.destination_sharing);
        let id_maps = IdentificationInformation::decode(
            &ControlMachine::new_for_tunnel(cfg_maps, TestAuth).identification().encode(),
        )
        .unwrap();
        let vic = id_maps.vehicle_information_component.unwrap();
        assert_eq!(vic.display_name.as_deref(), Some("Audi"));
        assert_eq!(vic.maps_display_name.as_deref(), Some("Audi MMI"));

        let cfg_off = base(&[("IAP2_DESTINATION_SHARING", "0")]).unwrap();
        assert!(!cfg_off.destination_sharing);
        let mut machine_off = ControlMachine::new_for_tunnel(cfg_off, TestAuth);
        let id_off = IdentificationInformation::decode(
            &machine_off.handle(&StartIdentification {}.encode()).unwrap().unwrap(),
        )
        .unwrap();
        assert!(id_off.vehicle_information_component.unwrap().maps_display_name.is_none());
        let sent_off: Vec<u16> = id_off
            .messages_sent_by_accessory
            .chunks_exact(2)
            .map(|c| u16::from_be_bytes([c[0], c[1]]))
            .collect();
        let recv_off: Vec<u16> = id_off
            .messages_received_from_accessory
            .chunks_exact(2)
            .map(|c| u16::from_be_bytes([c[0], c[1]]))
            .collect();
        assert!(!sent_off.contains(&0x10DA) && !sent_off.contains(&0x10DC) && !sent_off.contains(&0x10DD));
        assert!(!recv_off.contains(&0x10DB));
        machine_off.handle(&IdentificationAccepted {}.encode()).unwrap();
        authenticate(&mut machine_off);
        let dest_frame = [0x40, 0x40, 0, 6, 0x10, 0xdb];
        assert!(machine_off.handle(&dest_frame).unwrap().is_none());
        assert!(machine_off.take_semantic().is_none());

        let mut machine_on = ControlMachine::new_for_tunnel(config(), TestAuth);
        machine_on.handle(&IdentificationAccepted {}.encode()).unwrap();
        authenticate(&mut machine_on);
        assert!(machine_on.handle(&dest_frame).unwrap().is_none());
        assert_eq!(machine_on.take_semantic().as_deref(), Some(&dest_frame[..]));

        let _ = std::fs::remove_file(&path);
        let _ = std::fs::remove_dir(&dir);
    }

    #[test]
    fn oversized_applinks_update_is_chunked_within_semantic_bridge_limit() {
        let mut machine = ControlMachine::new_for_tunnel(config(), TestAuth);
        authenticate(&mut machine);
        machine.handle(&IdentificationAccepted {}.encode()).unwrap();

        let mut body = Vec::new();
        // param 0: state = 2
        body.extend_from_slice(&[0, 5, 0, 0, 2]);
        // param 2: total = 150
        body.extend_from_slice(&[0, 6, 0, 2, 0, 150]);
        for i in 0u16..150 {
            let mut app = Vec::new();
            // subparam 0: index
            app.extend_from_slice(&[0, 6, 0, 0]);
            app.extend_from_slice(&i.to_be_bytes());
            // subparam 1: bundle
            let bundle = format!("com.example.carplay.app.{i:03}\0");
            app.extend_from_slice(&((4 + bundle.len()) as u16).to_be_bytes());
            app.extend_from_slice(&[0, 1]);
            app.extend_from_slice(bundle.as_bytes());
            // subparam 2: display name
            let name = format!("CarPlay App Number {i:03} Long Name\0");
            app.extend_from_slice(&((4 + name.len()) as u16).to_be_bytes());
            app.extend_from_slice(&[0, 2]);
            app.extend_from_slice(name.as_bytes());
            // param 1: app entry
            body.extend_from_slice(&((4 + app.len()) as u16).to_be_bytes());
            body.extend_from_slice(&[0, 1]);
            body.extend_from_slice(&app);
        }
        let mut big = Vec::with_capacity(6 + body.len());
        big.extend_from_slice(&[0x40, 0x40]);
        big.extend_from_slice(&((6 + body.len()) as u16).to_be_bytes());
        big.extend_from_slice(&[0xad, 0x01]);
        big.extend_from_slice(&body);
        assert!(big.len() > 8187, "expected oversized 0xAD01, got {}", big.len());

        assert!(machine.handle(&big).unwrap().is_none());
        let mut chunks = Vec::new();
        while let Some(c) = machine.take_semantic() {
            chunks.push(c);
        }
        assert!(chunks.len() >= 2, "expected >=2 chunks, got {}", chunks.len());
        let mut total_entries = 0usize;
        let mut saw_state = false;
        let mut saw_total = false;
        for (idx, chunk) in chunks.iter().enumerate() {
            assert!(chunk.len() <= 8187, "chunk {idx} len {} > 8187", chunk.len());
            assert_eq!(&chunk[0..2], &[0x40, 0x40]);
            assert_eq!(u16::from_be_bytes([chunk[2], chunk[3]]) as usize, chunk.len());
            assert_eq!(&chunk[4..6], &[0xad, 0x01]);
            let mut off = 6;
            while off < chunk.len() {
                let tlen = u16::from_be_bytes([chunk[off], chunk[off + 1]]) as usize;
                let tid = u16::from_be_bytes([chunk[off + 2], chunk[off + 3]]);
                assert!(tlen >= 4 && off + tlen <= chunk.len());
                if tid == 0 { saw_state = true; }
                else if tid == 2 { saw_total = true; }
                else if tid == 1 { total_entries += 1; }
                off += tlen;
            }
        }
        assert!(saw_state && saw_total);
        assert_eq!(total_entries, 150);
    }

    #[test]
    fn oversized_applinks_update_without_total_synthesizes_param2_in_chunk0() {
        let mut body = Vec::new();
        // param 0: state = 2 (deliberately omit param 2 total)
        body.extend_from_slice(&[0, 5, 0, 0, 2]);
        for i in 0u16..150 {
            let mut app = Vec::new();
            app.extend_from_slice(&[0, 6, 0, 0]);
            app.extend_from_slice(&i.to_be_bytes());
            let bundle = format!("com.example.nototal.{i:03}\0");
            app.extend_from_slice(&((4 + bundle.len()) as u16).to_be_bytes());
            app.extend_from_slice(&[0, 1]);
            app.extend_from_slice(bundle.as_bytes());
            let name = format!("No Total App Number {i:03} Long Name\0");
            app.extend_from_slice(&((4 + name.len()) as u16).to_be_bytes());
            app.extend_from_slice(&[0, 2]);
            app.extend_from_slice(name.as_bytes());
            body.extend_from_slice(&((4 + app.len()) as u16).to_be_bytes());
            body.extend_from_slice(&[0, 1]);
            body.extend_from_slice(&app);
        }
        let mut big = Vec::with_capacity(6 + body.len());
        big.extend_from_slice(&[0x40, 0x40]);
        big.extend_from_slice(&((6 + body.len()) as u16).to_be_bytes());
        big.extend_from_slice(&[0xad, 0x01]);
        big.extend_from_slice(&body);
        assert!(big.len() > 8187);

        let chunks = split_applinks_update(&big, 8187).expect("chunks");
        assert!(chunks.len() >= 2);
        let c0 = &chunks[0];
        let mut off = 6;
        let mut synth_total = None;
        while off < c0.len() {
            let tlen = u16::from_be_bytes([c0[off], c0[off + 1]]) as usize;
            let tid = u16::from_be_bytes([c0[off + 2], c0[off + 3]]);
            if tid == 2 && tlen == 6 {
                synth_total = Some(u16::from_be_bytes([c0[off + 4], c0[off + 5]]));
            }
            off += tlen;
        }
        assert_eq!(synth_total, Some(150));
    }

    #[test]
    fn tunnel_resumes_authenticated_on_post_auth_rgi_and_publishes_identification() {
        let mut machine = ControlMachine::new_for_tunnel(config(), TestAuth);
        assert_eq!(machine.phase(), Phase::AwaitIdentification);

        // Pre-auth device name update must NOT trigger promotion by itself.
        let mut name_frame = vec![0x40, 0x40, 0, 14, 0x4E, 0x09, 0, 8, 0, 0];
        name_frame.extend_from_slice(b"Car\0");
        assert!(machine.handle(&name_frame).unwrap().is_none());
        assert_eq!(machine.phase(), Phase::AwaitIdentification);
        assert!(machine.take_peer_name().is_none());
        assert!(machine.take_identification().is_none());

        // Mid-session iOS resumes with 0x5201 RouteGuidanceUpdate without 0x1D00/0xAA00.
        let rgd = vec![0x40, 0x40, 0, 12, 0x52, 0x01, 0, 6, 0, 0, 0, 16];
        assert!(machine.handle(&rgd).unwrap().is_none());
        assert_eq!(machine.phase(), Phase::Authenticated);
        let ident = machine.take_identification().expect("resumed tunnel must publish identification");
        assert_eq!(message_id(&ident).unwrap(), 0x1D01);
        assert!(machine.take_identification().is_none(), "identification must publish once");
        assert_eq!(machine.take_semantic(), Some(rgd));
        assert_eq!(machine.take_peer_name(), Some("Car".into()));
    }

    #[test]
    fn rfcomm_and_in_progress_tunnel_handshake_never_auto_promote() {
        let rgd = vec![0x40, 0x40, 0, 12, 0x52, 0x01, 0, 6, 0, 0, 0, 16];
        let np = vec![0x40, 0x40, 0, 6, 0x50, 0x01];
        let call = vec![0x40, 0x40, 0, 6, 0x41, 0x55];

        // 1) BT RFCOMM must NEVER promote without Identify + MFi Auth.
        let mut rfcomm = ControlMachine::new(config(), TestAuth);
        for f in [&rgd, &np, &call] {
            assert!(rfcomm.handle(f).unwrap().is_none());
            assert_eq!(rfcomm.phase(), Phase::AwaitIdentification);
            assert!(rfcomm.take_identification().is_none());
            assert!(rfcomm.take_semantic().is_none());
            assert!(rfcomm.take_metadata().is_none());
        }

        // 2) Tunnel with an in-progress handshake (0xAA00 seen) must NOT bypass auth.
        let mut tunnel = ControlMachine::new_for_tunnel(config(), TestAuth);
        let cert_reply = tunnel.handle(&[0x40, 0x40, 0, 6, 0xAA, 0x00]).unwrap();
        assert!(cert_reply.is_some());
        assert_eq!(tunnel.phase(), Phase::AwaitIdentification);
        assert!(tunnel.handle(&rgd).unwrap().is_none());
        assert!(tunnel.handle(&np).unwrap().is_none());
        assert_eq!(tunnel.phase(), Phase::AwaitIdentification);
        assert!(tunnel.take_identification().is_none());
        assert!(tunnel.take_semantic().is_none());
        assert!(tunnel.take_metadata().is_none());

        // 3) Disabled destination_sharing must NOT promote on 0x10DB, nor oversized frames.
        let mut cfg_no_dest = config();
        cfg_no_dest.destination_sharing = false;
        let mut no_dest = ControlMachine::new_for_tunnel(cfg_no_dest, TestAuth);
        assert!(no_dest.handle(&[0x40, 0x40, 0, 6, 0x10, 0xDB]).unwrap().is_none());
        assert_eq!(no_dest.phase(), Phase::AwaitIdentification);

        let mut oversized_np = vec![0u8; 4097];
        oversized_np[..2].copy_from_slice(&[0x40, 0x40]);
        oversized_np[2..4].copy_from_slice(&(4097u16).to_be_bytes());
        oversized_np[4..6].copy_from_slice(&[0x50, 0x01]);
        assert!(no_dest.handle(&oversized_np).unwrap().is_none());
        assert_eq!(no_dest.phase(), Phase::AwaitIdentification);

        // 4) Bootstrap 0x5702/0x4300 before auth must still error.
        assert!(no_dest.handle(&[0x40, 0x40, 0, 6, 0x57, 0x02]).is_err());
        assert!(no_dest.handle(&[0x40, 0x40, 0, 6, 0x43, 0x00]).is_err());
    }

    #[test]
    fn resumed_tunnel_rolls_back_cleanly_if_phone_demands_real_handshake() {
        let mut machine = ControlMachine::new_for_tunnel(config(), TestAuth);
        let rgd1 = vec![0x40, 0x40, 0, 12, 0x52, 0x01, 0, 6, 0, 0, 0, 16];
        assert!(machine.handle(&rgd1).unwrap().is_none());
        assert_eq!(machine.phase(), Phase::Authenticated);
        assert!(machine.take_identification().is_some());

        // Phone now sends 0xAA00 (real MFi auth) before rgd1 was even drained:
        // must clear pending semantic/metadata, drop back to AwaitIdentification,
        // flag rehandshake_reset, and reply with certificate!
        let cert = machine
            .handle(&[0x40, 0x40, 0, 6, 0xAA, 0x00])
            .unwrap()
            .expect("0xAA00 must receive AuthenticationCertificate");
        assert_eq!(message_id(&cert).unwrap(), 0xAA01);
        assert_eq!(machine.phase(), Phase::AwaitIdentification);
        assert!(machine.take_rehandshake_reset());
        assert!(!machine.take_rehandshake_reset());
        assert!(machine.take_semantic().is_none(), "stale pre-rehandshake semantic must be cleared");

        // Stray 0x5201 during real handshake must NOT re-promote!
        assert!(machine.handle(&rgd1).unwrap().is_none());
        assert_eq!(machine.phase(), Phase::AwaitIdentification);
        assert!(machine.take_semantic().is_none());

        // Complete real handshake -> must re-publish identification and accept new 0x5201.
        let ident_reply = machine
            .handle(&[0x40, 0x40, 0, 6, 0x1D, 0x00])
            .unwrap()
            .expect("0x1D00 must receive IdentificationInformation");
        assert_eq!(message_id(&ident_reply).unwrap(), 0x1D01);
        assert!(machine.handle(&[0x40, 0x40, 0, 6, 0x1D, 0x02]).unwrap().is_none());
        assert_eq!(machine.phase(), Phase::AwaitAuth);
        assert!(machine.handle(&[0x40, 0x40, 0, 6, 0xAA, 0x05]).unwrap().is_none());
        assert_eq!(machine.phase(), Phase::Authenticated);
        assert!(machine.take_identification().is_some(), "must re-publish identification after real handshake");

        let rgd2 = vec![0x40, 0x40, 0, 12, 0x52, 0x01, 0, 6, 0, 0, 0, 17];
        assert!(machine.handle(&rgd2).unwrap().is_none());
        assert_eq!(machine.take_semantic(), Some(rgd2));
    }
}
