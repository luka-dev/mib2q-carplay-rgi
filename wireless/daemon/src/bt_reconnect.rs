use crate::{BridgeFrame, TYPE_CONNECT_CANCEL, TYPE_CONNECT_REQUEST};
use std::path::Path;

// Give stock Bluetooth time to establish a link, then space attempts farther
// apart and wait for a wake or RFCOMM loss once the boot budget is exhausted.
const BACKOFF_MS: [u64; 6] = [0, 2_000, 4_000, 8_000, 15_000, 30_000];
// Wait briefly after a fresh MMI Bluetooth pairing/connection so stock btstack's
// post-pairing HFP/PBAP/A2DP SDP settles before we probe iAP2, then allow at most
// 3 bounded attempts (1.5s, 6.5s, 16.5s) before stopping permanently (Android-safe).
const PROBE_INITIAL_DELAY_MS: u64 = 1_500;
const PROBE_BACKOFF_MS: [u64; 3] = [0, 5_000, 10_000];
const POLICY_INTERVAL_MS: u64 = 1_000;
const REQUEST_LIFETIME_MS: u64 = 13_000;
// With several known phones, alternate between them instead of redialing only the
// phone that just left. The dwell outlasts a Bluetooth page timeout; after three quick
// rounds (however many phones there are) keep a slow, bounded patrol (~10 min) for a phone that shows up late.
const ROTATE_DWELL_MS: u64 = 10_000;
const ROTATE_PATROL_MS: u64 = 20_000;
const ROTATE_FAST_ROUNDS: usize = 3;
const ROTATE_MAX_ATTEMPTS: usize = 33;

/// Delay before `attempt` (0-based), or None once the budget is spent.
fn retry_delay(attempt: usize, phones: usize) -> Option<u64> {
    if phones < 2 {
        return BACKOFF_MS.get(attempt).copied();
    }
    if attempt >= ROTATE_MAX_ATTEMPTS {
        return None;
    }
    if attempt < ROTATE_FAST_ROUNDS.saturating_mul(phones) {
        Some(ROTATE_DWELL_MS)
    } else {
        Some(ROTATE_PATROL_MS)
    }
}

fn eligible_addresses(policy: &Path, stalled: &std::collections::BTreeSet<[u8; 6]>) -> Vec<[u8; 6]> {
    let mut out = Vec::new();
    for peer in crate::recovery::read_eligible_peers(policy) {
        if let Some(addr) = sdk_address(&peer.key)
            && !out.contains(&addr) && !stalled.contains(&addr)
        {
            out.push(addr);
        }
    }
    out
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct DeferredKnown {
    attempt: usize,
    preferred: Option<[u8; 6]>,
    prefer_exact: bool,
    manual: bool,
}

#[derive(Debug, Default)]
enum Phase {
    #[default]
    Idle,
    /// Waiting to dispatch a known-peer attempt at `due` (no dial active in graft.c).
    QueuedKnown {
        due: u64,
        attempt: usize,
        preferred: Option<[u8; 6]>,
        prefer_exact: bool,
        manual: bool,
    },
    /// Known-peer dial active in graft.c, with optional next retry at `next_due`.
    ActiveKnown {
        peer: [u8; 6],
        attempt: usize,
        request_until: u64,
        policy_due: u64,
        next_due: Option<u64>,
        manual: bool,
    },
    /// Bounded new-peer probe queued to dispatch at `due` (no dial active in graft.c).
    QueuedProbe {
        address: [u8; 6],
        due: u64,
        attempt: usize,
        deferred_known: Option<DeferredKnown>,
    },
    /// Bounded new-peer probe active in graft.c until `request_until`,
    /// with optional next retry at `next_due`.
    ActiveProbe {
        address: [u8; 6],
        attempt: usize,
        request_until: u64,
        policy_due: u64,
        next_due: Option<u64>,
        deferred_known: Option<DeferredKnown>,
    },
}

#[derive(Default)]
pub(crate) struct BtReconnect {
    supported: bool,
    phase: Phase,
    /// Set once the current automatic cycle has dispatched under a multi-peer policy (>1 phone);
    /// stays set across temporary eligibility drops to 1 phone so budget protection holds even
    /// if a peer is removed mid-rotation or during dial 33.
    rotation_active: bool,
    /// Set once a multi-peer automatic rotation exhausts ROTATE_MAX_ATTEMPTS without connecting;
    /// cleared on genuinely new events (ready, connected, arm from Idle, trigger_manual).
    rotation_exhausted: bool,
    /// Peers that already triggered an automatic wake in the current/exhausted rotation cycle.
    /// Prevents repeated periodic HFP/A2DP hints (e.g. every 15s) from restarting spent budgets
    /// while still allowing a different peer that never woke yet to dial from Idle.
    rotation_woken_peers: Vec<[u8; 6]>,
    handshake_stalled: std::collections::BTreeSet<[u8; 6]>,
}

fn cancel_frame() -> BridgeFrame {
    BridgeFrame {
        kind: TYPE_CONNECT_CANCEL,
        generation: 0,
        data: Vec::new(),
    }
}

fn request_frame(peer: [u8; 6]) -> BridgeFrame {
    BridgeFrame {
        kind: TYPE_CONNECT_REQUEST,
        generation: 0,
        data: peer.to_vec(),
    }
}

fn record_rotation_wake(woken: &mut Vec<[u8; 6]>, peer: [u8; 6]) {
    if !woken.contains(&peer) && woken.len() < 32 {
        woken.push(peer);
    }
}

impl BtReconnect {
    pub fn suppress_stalled_peer(&mut self, peer: [u8; 6]) {
        self.handshake_stalled.insert(peer);
    }

    pub fn clear_stalled_peers(&mut self) {
        self.handshake_stalled.clear();
    }

    pub fn peer_streaming(&mut self, key: &str) {
        if let Some(peer) = sdk_address(key) {
            self.handshake_stalled.remove(&peer);
        }
    }

    pub fn is_supported(&self) -> bool {
        self.supported
    }

    fn reset_rotation_cycle(&mut self) {
        self.rotation_active = false;
        self.rotation_exhausted = false;
        self.rotation_woken_peers.clear();
    }

    pub fn ready(&mut self, now: u64) {
        self.supported = true;
        self.reset_rotation_cycle();
        self.arm(now);
    }

    fn expire_if_finished(&mut self, now: u64) {
        match self.phase {
            Phase::ActiveKnown {
                peer,
                attempt,
                request_until,
                next_due,
                manual,
                ..
            } if now >= request_until => {
                self.phase = match next_due {
                    Some(due) => Phase::QueuedKnown {
                        due,
                        attempt,
                        preferred: Some(peer),
                        prefer_exact: false,
                        manual,
                    },
                    None => {
                        if !manual && (self.rotation_active || attempt >= ROTATE_MAX_ATTEMPTS) {
                            self.rotation_exhausted = true;
                        }
                        Phase::Idle
                    }
                };
            }
            Phase::ActiveProbe {
                address,
                attempt,
                request_until,
                next_due,
                deferred_known,
                ..
            } if now >= request_until => {
                self.phase = match next_due {
                    Some(due) => Phase::QueuedProbe {
                        address,
                        due,
                        attempt,
                        deferred_known,
                    },
                    None => match deferred_known {
                        Some(def) => Phase::QueuedKnown {
                            due: now,
                            attempt: def.attempt,
                            preferred: def.preferred,
                            prefer_exact: def.prefer_exact,
                            manual: def.manual,
                        },
                        None => Phase::Idle,
                    },
                };
            }
            _ => {}
        }
    }

    pub fn arm(&mut self, now: u64) {
        if !self.supported {
            return;
        }
        self.expire_if_finished(now);
        match &mut self.phase {
            Phase::Idle => {
                self.reset_rotation_cycle();
                self.phase = Phase::QueuedKnown {
                    due: now,
                    attempt: 0,
                    preferred: None,
                    prefer_exact: false,
                    manual: false,
                };
            }
            Phase::QueuedKnown {
                due,
                manual,
                ..
            } => {
                /* Protect explicit manual retries and preserve spent automatic rotation budget. */
                if !*manual {
                    *due = (*due).min(now);
                }
            }
            Phase::ActiveKnown { .. } => {
                /* Let in-flight manual and final automatic dials finish uninterrupted. */
            }
            Phase::QueuedProbe { deferred_known, .. }
            | Phase::ActiveProbe { deferred_known, .. } => {
                if deferred_known.is_none() {
                    *deferred_known = Some(DeferredKnown {
                        attempt: 0,
                        preferred: None,
                        prefer_exact: false,
                        manual: false,
                    });
                }
            }
        }
    }

    fn trigger_internal(
        &mut self,
        now: u64,
        preferred: Option<[u8; 6]>,
        manual: bool,
        multi_peer: bool,
    ) -> Option<BridgeFrame> {
        if manual {
            self.reset_rotation_cycle();
        }
        let woken = &mut self.rotation_woken_peers;
        let rotation_exhausted = self.rotation_exhausted;
        match &mut self.phase {
            Phase::Idle => {
                if !manual && multi_peer {
                    if let Some(p) = preferred {
                        if woken.contains(&p) {
                            return None;
                        }
                        record_rotation_wake(woken, p);
                    } else if rotation_exhausted {
                        return None;
                    }
                }
                self.phase = Phase::QueuedKnown {
                    due: now,
                    attempt: 0,
                    preferred,
                    prefer_exact: preferred.is_some(),
                    manual,
                };
                None
            }
            Phase::QueuedKnown {
                due,
                attempt,
                preferred: cur_pref,
                prefer_exact,
                manual: cur_manual,
            } => {
                if *cur_manual && !manual {
                    /* Pin explicit user manual selection against weaker automatic wakes. */
                    return None;
                }
                *due = (*due).min(now);
                if !manual && multi_peer {
                    /* Preserve spent rotation budget across passive wakes while prioritizing peer. */
                    if let Some(p) = preferred {
                        record_rotation_wake(woken, p);
                        *cur_pref = Some(p);
                        *prefer_exact = true;
                    }
                } else {
                    *attempt = 0;
                    *cur_manual |= manual;
                    if preferred.is_some() {
                        *cur_pref = preferred;
                        *prefer_exact = true;
                    }
                }
                None
            }
            Phase::ActiveKnown {
                peer,
                attempt,
                next_due,
                manual: cur_manual,
                ..
            } => {
                if *cur_manual && !manual {
                    /* Pin active explicit manual dial against automatic wakes. */
                    return None;
                }
                if !manual && multi_peer {
                    if let Some(p) = preferred {
                        record_rotation_wake(woken, p);
                    }
                    /* Never cancel or redial once the final rotation attempt is in flight. */
                    if next_due.is_none() || *attempt >= ROTATE_MAX_ATTEMPTS {
                        return None;
                    }
                    if preferred.is_some() && Some(*peer) != preferred {
                        self.phase = Phase::QueuedKnown {
                            due: now,
                            attempt: *attempt,
                            preferred,
                            prefer_exact: true,
                            manual: false,
                        };
                        return Some(cancel_frame());
                    }
                    return None;
                }
                if preferred.is_some() && Some(*peer) != preferred {
                    self.phase = Phase::QueuedKnown {
                        due: now,
                        attempt: 0,
                        preferred,
                        prefer_exact: true,
                        manual,
                    };
                    Some(cancel_frame())
                } else {
                    *cur_manual |= manual;
                    if preferred.is_some() || next_due.is_none() {
                        *attempt = 0;
                        *next_due = Some(now);
                    }
                    None
                }
            }
            Phase::QueuedProbe { deferred_known, .. } => {
                if manual {
                    self.phase = Phase::QueuedKnown {
                        due: now,
                        attempt: 0,
                        preferred,
                        prefer_exact: true,
                        manual: true,
                    };
                    return None;
                }
                if deferred_known.is_some_and(|d| d.manual) {
                    return None;
                }
                if multi_peer && let Some(p) = preferred {
                    record_rotation_wake(woken, p);
                }
                if preferred.is_some() {
                    let saved_attempt = if multi_peer {
                        deferred_known.map_or(0, |d| d.attempt)
                    } else {
                        0
                    };
                    if multi_peer && saved_attempt >= ROTATE_MAX_ATTEMPTS {
                        return None;
                    }
                    self.phase = Phase::QueuedKnown {
                        due: now,
                        attempt: saved_attempt,
                        preferred,
                        prefer_exact: true,
                        manual: false,
                    };
                } else if deferred_known.is_none() {
                    *deferred_known = Some(DeferredKnown {
                        attempt: 0,
                        preferred: None,
                        prefer_exact: false,
                        manual: false,
                    });
                }
                None
            }
            Phase::ActiveProbe {
                address,
                request_until,
                policy_due,
                deferred_known,
                ..
            } => {
                if manual {
                    if preferred == Some(*address) {
                        /* Promote the already-active probe for the same phone directly into
                         * active manual ownership without cancelling a healthy dial. */
                        self.phase = Phase::ActiveKnown {
                            peer: *address,
                            attempt: 1,
                            request_until: *request_until,
                            policy_due: *policy_due,
                            next_due: BACKOFF_MS
                                .get(1)
                                .map(|delay| now.saturating_add(*delay)),
                            manual: true,
                        };
                        return None;
                    }
                    self.phase = Phase::QueuedKnown {
                        due: now,
                        attempt: 0,
                        preferred,
                        prefer_exact: true,
                        manual: true,
                    };
                    return Some(cancel_frame());
                }
                if deferred_known.is_some_and(|d| d.manual) {
                    return None;
                }
                if multi_peer && let Some(p) = preferred {
                    record_rotation_wake(woken, p);
                }
                if preferred.is_some() && Some(*address) != preferred {
                    let saved_attempt = if multi_peer {
                        deferred_known.map_or(0, |d| d.attempt)
                    } else {
                        0
                    };
                    if multi_peer && saved_attempt >= ROTATE_MAX_ATTEMPTS {
                        return None;
                    }
                    self.phase = Phase::QueuedKnown {
                        due: now,
                        attempt: saved_attempt,
                        preferred,
                        prefer_exact: true,
                        manual: false,
                    };
                    Some(cancel_frame())
                } else {
                    if preferred.is_some() {
                        let saved_attempt = if multi_peer {
                            deferred_known.map_or(0, |d| d.attempt)
                        } else {
                            0
                        };
                        *deferred_known = Some(DeferredKnown {
                            attempt: saved_attempt,
                            preferred,
                            prefer_exact: true,
                            manual: false,
                        });
                    } else if deferred_known.is_none() {
                        *deferred_known = Some(DeferredKnown {
                            attempt: 0,
                            preferred: None,
                            prefer_exact: false,
                            manual: false,
                        });
                    }
                    None
                }
            }
        }
    }

    pub fn trigger(
        &mut self,
        now: u64,
        preferred: Option<[u8; 6]>,
        policy: &Path,
    ) -> Option<BridgeFrame> {
        self.trigger_after(now, 0, preferred, policy)
    }

    /// Schedule a known-peer reconnect after `delay_ms` (e.g. after daemon-initiated
    /// RFCOMM teardown so `graft.c` has time to observe RFCOMM event 4 and clear
    /// `s->active` before the next `TYPE_CONNECT_REQUEST` arrives).
    pub fn trigger_after(
        &mut self,
        now: u64,
        delay_ms: u64,
        preferred: Option<[u8; 6]>,
        policy: &Path,
    ) -> Option<BridgeFrame> {
        if !self.supported || preferred.is_some_and(|peer| self.handshake_stalled.contains(&peer)) {
            return None;
        }
        self.expire_if_finished(now);
        let due = now.saturating_add(delay_ms);
        let addresses = eligible_addresses(policy, &self.handshake_stalled);
        let multi_peer = addresses.len() > 1 || self.rotation_active || self.rotation_exhausted;
        let preferred = preferred.filter(|address| addresses.contains(address));
        self.trigger_internal(due, preferred, false, multi_peer)
    }

    /// Immediate outbound iAP2 RFCOMM reconnect requested by a manual HMI tap in
    /// Audi Smartphone Interface. Honors global `wireless=0`, yet dials the
    /// tapped/known peer even when `auto=0` or a prior fallback was just cleared.
    pub fn trigger_manual(
        &mut self,
        now: u64,
        preferred: Option<[u8; 6]>,
        policy: &Path,
    ) -> Option<BridgeFrame> {
        if !self.supported || !crate::recovery::is_wireless_enabled(policy) {
            return None;
        }
        self.expire_if_finished(now);
        let preferred = preferred
            .filter(|addr| *addr != [0; 6] && *addr != [0xFF; 6])
            .or_else(|| {
                crate::recovery::manual_connect_peers(policy, None, None)
                    .into_iter()
                    .filter_map(|p| sdk_address(&p.key))
                    .next()
            });
        if preferred.is_none() {
            return None;
        }
        self.trigger_internal(now, preferred, true, false)
    }

    /// Trigger a bounded outbound SDP+RFCOMM probe (at most 3 attempts after a short
    /// post-pairing settle delay) for a brand-new BT phone connected/paired from MMI
    /// (not yet in `wireless_policy.conf` `known=`). Stops permanently once the small
    /// retry budget is exhausted so Android phones are never disrupted continuously.
    pub fn trigger_new_peer_probe(
        &mut self,
        now: u64,
        address: [u8; 6],
        policy: &Path,
    ) -> Option<BridgeFrame> {
        if !self.supported || self.handshake_stalled.contains(&address)
            || !crate::recovery::is_wireless_enabled_and_not_denied(policy, address) {
            return None;
        }
        self.expire_if_finished(now);
        let (cancel, deferred_known) = match self.phase {
            Phase::QueuedKnown { manual: true, .. }
            | Phase::ActiveKnown { manual: true, .. }
            | Phase::QueuedProbe {
                deferred_known: Some(DeferredKnown { manual: true, .. }),
                ..
            }
            | Phase::ActiveProbe {
                deferred_known: Some(DeferredKnown { manual: true, .. }),
                ..
            } => {
                /* Do not interrupt an explicit user manual HMI tap with a passive probe. */
                return None;
            }
            Phase::QueuedProbe { address: cur, .. } | Phase::ActiveProbe { address: cur, .. }
                if cur == address =>
            {
                return None;
            }
            Phase::Idle => (None, None),
            Phase::QueuedKnown {
                attempt,
                preferred,
                prefer_exact,
                manual,
                ..
            } => (
                None,
                Some(DeferredKnown {
                    attempt,
                    preferred,
                    prefer_exact,
                    manual,
                }),
            ),
            Phase::ActiveKnown {
                peer,
                attempt,
                manual,
                ..
            } => (
                Some(cancel_frame()),
                Some(DeferredKnown {
                    attempt,
                    preferred: Some(peer),
                    prefer_exact: true,
                    manual,
                }),
            ),
            Phase::QueuedProbe { deferred_known, .. } => (None, deferred_known),
            Phase::ActiveProbe { deferred_known, .. } => (Some(cancel_frame()), deferred_known),
        };
        self.phase = Phase::QueuedProbe {
            address,
            due: now.saturating_add(PROBE_INITIAL_DELAY_MS),
            attempt: 0,
            deferred_known,
        };
        cancel
    }

    pub fn connected(&mut self) {
        self.reset_rotation_cycle();
        self.phase = Phase::Idle;
    }

    /// Purge a forgotten peer from active/queued BT reconnect probes and
    /// return a cancel frame if btstack is currently probing or reconnecting that peer.
    pub fn forget_peer(&mut self, key: &str, now: u64) -> Option<BridgeFrame> {
        let addr = sdk_address(key)?;
        self.handshake_stalled.remove(&addr);
        self.rotation_woken_peers.retain(|p| *p != addr);
        match self.phase {
            Phase::QueuedProbe {
                address,
                deferred_known,
                ..
            } if address == addr => {
                self.phase = match deferred_known {
                    Some(def) if def.manual && def.preferred == Some(addr) => Phase::Idle,
                    Some(def) => Phase::QueuedKnown {
                        due: now,
                        attempt: def.attempt,
                        preferred: def.preferred.filter(|&p| p != addr),
                        prefer_exact: def.preferred.is_some_and(|p| p != addr) && def.prefer_exact,
                        manual: def.manual,
                    },
                    None => Phase::Idle,
                };
                None
            }
            Phase::ActiveProbe {
                address,
                deferred_known,
                ..
            } if address == addr => {
                self.phase = match deferred_known {
                    Some(def) if def.manual && def.preferred == Some(addr) => Phase::Idle,
                    Some(def) => Phase::QueuedKnown {
                        due: now,
                        attempt: def.attempt,
                        preferred: def.preferred.filter(|&p| p != addr),
                        prefer_exact: def.preferred.is_some_and(|p| p != addr) && def.prefer_exact,
                        manual: def.manual,
                    },
                    None => Phase::Idle,
                };
                Some(cancel_frame())
            }
            Phase::QueuedProbe {
                ref mut deferred_known,
                ..
            }
            | Phase::ActiveProbe {
                ref mut deferred_known,
                ..
            } => {
                if let Some(def) = deferred_known.as_mut() {
                    if def.preferred == Some(addr) {
                        if def.manual {
                            *deferred_known = None;
                        } else {
                            def.preferred = None;
                            def.prefer_exact = false;
                        }
                    }
                }
                None
            }
            Phase::QueuedKnown {
                preferred,
                manual,
                ..
            } if preferred == Some(addr) => {
                if manual {
                    self.phase = Phase::Idle;
                } else if let Phase::QueuedKnown {
                    ref mut preferred,
                    ref mut prefer_exact,
                    ..
                } = self.phase
                {
                    *preferred = None;
                    *prefer_exact = false;
                }
                None
            }
            Phase::QueuedKnown { .. } => None,
            Phase::ActiveKnown {
                peer,
                attempt,
                manual,
                ..
            } if peer == addr => {
                self.phase = if manual || attempt >= ROTATE_MAX_ATTEMPTS {
                    Phase::Idle
                } else {
                    Phase::QueuedKnown {
                        due: now,
                        attempt,
                        preferred: None,
                        prefer_exact: false,
                        manual: false,
                    }
                };
                Some(cancel_frame())
            }
            Phase::Idle | Phase::ActiveKnown { .. } => None,
        }
    }

    fn dispatch_known(
        &mut self,
        now: u64,
        attempt: usize,
        preferred: Option<[u8; 6]>,
        prefer_exact: bool,
        manual: bool,
        policy: &Path,
    ) -> Option<BridgeFrame> {
        let mut phones = 1;
        let chosen = if manual {
            if !crate::recovery::is_wireless_enabled(policy) {
                None
            } else {
                preferred.or_else(|| {
                    crate::recovery::manual_connect_peers(policy, None, None)
                        .into_iter()
                        .filter_map(|peer| sdk_address(&peer.key))
                        .next()
                })
            }
        } else {
            let addresses = eligible_addresses(policy, &self.handshake_stalled);
            phones = addresses.len();
            if phones > 1 {
                self.rotation_active = true;
            }
            if (phones > 1 || self.rotation_active) && attempt >= ROTATE_MAX_ATTEMPTS {
                self.rotation_exhausted = true;
                self.phase = Phase::Idle;
                return None;
            }
            /* Exact preference dials that peer; rotation step advances to the next phone. */
            let index = preferred
                .and_then(|addr| addresses.iter().position(|peer| *peer == addr))
                .map_or(0, |i| {
                    if prefer_exact {
                        i
                    } else {
                        (i + 1) % addresses.len()
                    }
                });
            addresses.get(index).copied()
        };
        let Some(peer) = chosen else {
            self.phase = Phase::Idle;
            return None;
        };
        let next_attempt = attempt + 1;
        let delay_phones = if !manual && self.rotation_active {
            phones.max(2)
        } else {
            phones
        };
        self.phase = Phase::ActiveKnown {
            peer,
            attempt: next_attempt,
            request_until: now.saturating_add(REQUEST_LIFETIME_MS),
            policy_due: now.saturating_add(POLICY_INTERVAL_MS),
            next_due: retry_delay(next_attempt, delay_phones).map(|delay| now.saturating_add(delay)),
            manual,
        };
        Some(request_frame(peer))
    }

    pub fn tick(&mut self, now: u64, suppressed: bool, policy: &Path) -> Option<BridgeFrame> {
        self.expire_if_finished(now);
        if suppressed {
            return self.stop();
        }
        match self.phase {
            Phase::Idle => None,
            Phase::QueuedProbe {
                address,
                due,
                attempt,
                deferred_known,
            } => {
                if now < due {
                    return None;
                }
                if self.handshake_stalled.contains(&address)
                    || !crate::recovery::is_wireless_enabled_and_not_denied(policy, address) {
                    return match deferred_known {
                        Some(def) => self.dispatch_known(
                            now,
                            def.attempt,
                            def.preferred,
                            def.prefer_exact,
                            def.manual,
                            policy,
                        ),
                        None => {
                            self.phase = Phase::Idle;
                            None
                        }
                    };
                }
                let next_attempt = attempt + 1;
                self.phase = Phase::ActiveProbe {
                    address,
                    attempt: next_attempt,
                    request_until: now.saturating_add(REQUEST_LIFETIME_MS),
                    policy_due: now.saturating_add(POLICY_INTERVAL_MS),
                    next_due: PROBE_BACKOFF_MS
                        .get(next_attempt)
                        .map(|delay| now.saturating_add(*delay)),
                    deferred_known,
                };
                Some(request_frame(address))
            }
            Phase::ActiveProbe {
                address,
                attempt,
                request_until,
                policy_due,
                next_due,
                deferred_known,
            } => {
                let due = next_due.is_some_and(|d| now >= d);
                if !due && now < policy_due {
                    return None;
                }
                if self.handshake_stalled.contains(&address)
                    || !crate::recovery::is_wireless_enabled_and_not_denied(policy, address) {
                    self.phase = match deferred_known {
                        Some(def) => Phase::QueuedKnown {
                            due: now,
                            attempt: def.attempt,
                            preferred: def.preferred,
                            prefer_exact: def.prefer_exact,
                            manual: def.manual,
                        },
                        None => Phase::Idle,
                    };
                    return Some(cancel_frame());
                }
                let next_policy_due = now.saturating_add(POLICY_INTERVAL_MS);
                if !due {
                    self.phase = Phase::ActiveProbe {
                        address,
                        attempt,
                        request_until,
                        policy_due: next_policy_due,
                        next_due,
                        deferred_known,
                    };
                    return None;
                }
                let next_attempt = attempt + 1;
                self.phase = Phase::ActiveProbe {
                    address,
                    attempt: next_attempt,
                    request_until: now.saturating_add(REQUEST_LIFETIME_MS),
                    policy_due: next_policy_due,
                    next_due: PROBE_BACKOFF_MS
                        .get(next_attempt)
                        .map(|delay| now.saturating_add(*delay)),
                    deferred_known,
                };
                Some(request_frame(address))
            }
            Phase::QueuedKnown {
                due,
                attempt,
                preferred,
                prefer_exact,
                manual,
            } => {
                if now < due {
                    return None;
                }
                self.dispatch_known(now, attempt, preferred, prefer_exact, manual, policy)
            }
            Phase::ActiveKnown {
                peer,
                attempt,
                request_until,
                policy_due,
                next_due,
                manual,
            } => {
                let due = next_due.is_some_and(|d| now >= d);
                if !due && now < policy_due {
                    return None;
                }
                let mut rotating = false;
                let mut remaining_eligible = false;
                let still_eligible = if manual {
                    crate::recovery::is_wireless_enabled(policy)
                } else {
                    let addresses = eligible_addresses(policy, &self.handshake_stalled);
                    rotating = addresses.len() > 1;
                    remaining_eligible = !addresses.is_empty();
                    addresses.contains(&peer)
                };
                if !still_eligible {
                    self.phase = if !manual && remaining_eligible && attempt < ROTATE_MAX_ATTEMPTS {
                        Phase::QueuedKnown {
                            due: now,
                            attempt,
                            preferred: None,
                            prefer_exact: false,
                            manual: false,
                        }
                    } else {
                        if !manual && attempt >= ROTATE_MAX_ATTEMPTS {
                            self.rotation_exhausted = true;
                        }
                        Phase::Idle
                    };
                    return Some(cancel_frame());
                }
                let next_policy_due = now.saturating_add(POLICY_INTERVAL_MS);
                if !due {
                    self.phase = Phase::ActiveKnown {
                        peer,
                        attempt,
                        request_until,
                        policy_due: next_policy_due,
                        next_due,
                        manual,
                    };
                    return None;
                }
                if rotating {
                    /* Release this dial; the next tick requests the following phone. */
                    self.phase = Phase::QueuedKnown {
                        due: now,
                        attempt,
                        preferred: Some(peer),
                        prefer_exact: false,
                        manual,
                    };
                    return Some(cancel_frame());
                }
                if !manual && self.rotation_active && attempt >= ROTATE_MAX_ATTEMPTS {
                    self.rotation_exhausted = true;
                    self.phase = Phase::Idle;
                    return None;
                }
                let next_attempt = attempt + 1;
                let next_due = if !manual && self.rotation_active {
                    retry_delay(next_attempt, 2).map(|delay| now.saturating_add(delay))
                } else {
                    BACKOFF_MS
                        .get(next_attempt)
                        .map(|delay| now.saturating_add(*delay))
                };
                self.phase = Phase::ActiveKnown {
                    peer,
                    attempt: next_attempt,
                    request_until: now.saturating_add(REQUEST_LIFETIME_MS),
                    policy_due: next_policy_due,
                    next_due,
                    manual,
                };
                Some(request_frame(peer))
            }
        }
    }

    fn stop(&mut self) -> Option<BridgeFrame> {
        let prev = std::mem::replace(&mut self.phase, Phase::Idle);
        match prev {
            Phase::ActiveKnown { .. } | Phase::ActiveProbe { .. } => Some(cancel_frame()),
            Phase::Idle | Phase::QueuedKnown { .. } | Phase::QueuedProbe { .. } => None,
        }
    }
}

pub(crate) fn sdk_address(key: &str) -> Option<[u8; 6]> {
    crate::wifi_ie::parse_mac(key.strip_prefix("bt:")?).ok()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    #[test]
    fn boots_only_after_ready_and_sends_sdk_byte_order_with_bounded_retries() {
        let p =
            std::env::temp_dir().join(format!("mhi2q-bt-reconnect-boot-{}", std::process::id()));
        let mut f = std::fs::File::create(&p).unwrap();
        writeln!(
            f,
            "known=bt:54:D4:A9:52:E2:F8\nlast_used=bt:54:D4:A9:52:E2:F8"
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.arm(0);
        assert_eq!(retry.tick(0, false, &p), None);
        retry.ready(0);
        let mut now = 0;
        for delay in BACKOFF_MS {
            now += delay;
            let frame = retry.tick(now, false, &p).unwrap();
            assert_eq!(
                frame.encode().unwrap(),
                [4, 0, 6, 0, 0, 0, 0, 0, 0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8]
            );
        }
        assert_eq!(retry.tick(now + 60_000, false, &p), None);
        retry.arm(now + 60_001);
        assert_eq!(
            retry.tick(now + 60_001, false, &p).unwrap().kind,
            TYPE_CONNECT_REQUEST
        );
        retry.connected();
        assert_eq!(retry.tick(now + 90_000, false, &p), None);
        retry.arm(now + 90_001);
        assert_eq!(
            retry.tick(now + 90_001, false, &p).unwrap().kind,
            TYPE_CONNECT_REQUEST
        );
        std::fs::remove_file(p).unwrap();
    }

    #[test]
    fn wake_can_switch_to_another_eligible_phone() {
        let p =
            std::env::temp_dir().join(format!("mhi2q-bt-reconnect-wake-{}", std::process::id()));
        std::fs::write(
            &p,
            "last_used=bt:01:02:03:04:05:06\nknown=bt:06:05:04:03:02:01\n",
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().data, [1, 2, 3, 4, 5, 6]);
        assert_eq!(retry.trigger(1, Some([0; 6]), &p), None);
        assert_eq!(
            retry.trigger(2, Some([6, 5, 4, 3, 2, 1]), &p).unwrap().kind,
            TYPE_CONNECT_CANCEL
        );
        assert_eq!(retry.tick(2, false, &p).unwrap().data, [6, 5, 4, 3, 2, 1]);
        std::fs::remove_file(p).unwrap();
    }

    #[test]
    fn exhausted_handshake_survives_passive_wakes_and_leaves_other_peers_eligible() {
        let policy = std::env::temp_dir().join(format!("mhi2q-bt-stalled-{}", std::process::id()));
        std::fs::write(&policy, "last_used=bt:01:02:03:04:05:06\nknown=bt:06:05:04:03:02:01\n").unwrap();
        let stalled = [1, 2, 3, 4, 5, 6];
        let other = [6, 5, 4, 3, 2, 1];
        let mut retry = BtReconnect::default();
        retry.ready(0);
        retry.suppress_stalled_peer(stalled);
        retry.trigger(0, Some(stalled), &policy);
        assert_eq!(retry.tick(0, false, &policy).unwrap().data, other);
        retry.connected();
        retry.trigger(1, Some(stalled), &policy);
        retry.trigger_new_peer_probe(1, stalled, &policy);
        assert_eq!(retry.tick(2_000, false, &policy), None);
        retry.peer_streaming("bt:01:02:03:04:05:06");
        retry.trigger(2_001, Some(stalled), &policy);
        assert_eq!(retry.tick(2_001, false, &policy).unwrap().data, stalled);
        std::fs::remove_file(policy).unwrap();
    }

    #[test]
    fn wired_and_denied_cancel_pending_attempt() {
        let p =
            std::env::temp_dir().join(format!("mhi2q-bt-reconnect-policy-{}", std::process::id()));
        let known = "known=bt:01:02:03:04:05:06\n";
        std::fs::write(&p, known).unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().kind, TYPE_CONNECT_REQUEST);
        assert_eq!(retry.tick(1, true, &p).unwrap().kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(2, true, &p), None);
        retry.arm(3);
        assert_eq!(retry.tick(3, false, &p).unwrap().kind, TYPE_CONNECT_REQUEST);
        std::fs::write(&p, format!("{known}denied=bt:01:02:03:04:05:06\n")).unwrap();
        assert_eq!(
            retry.tick(1_003, false, &p).unwrap().kind,
            TYPE_CONNECT_CANCEL
        );
        retry.arm(1_004);
        assert_eq!(retry.tick(1_004, false, &p), None);
        std::fs::remove_file(p).unwrap();
    }

    /// Advance a queued new-peer probe through its settle delay and all 3 bounded
    /// attempts, returning the exact timestamp at which the final attempt expires.
    fn exhaust_probe(retry: &mut BtReconnect, trigger_at: u64, peer: [u8; 6], policy: &Path) -> u64 {
        let mut t = trigger_at + PROBE_INITIAL_DELAY_MS;
        for delay in PROBE_BACKOFF_MS {
            t += delay;
            let frame = retry.tick(t, false, policy).unwrap();
            assert_eq!(frame.kind, TYPE_CONNECT_REQUEST);
            assert_eq!(frame.data, peer);
        }
        t + REQUEST_LIFETIME_MS
    }

    #[test]
    fn new_peer_probe_is_bounded_and_respects_wireless_and_denied() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-new-probe-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&p);
        let new_phone = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01];

        let mut retry = BtReconnect::default();
        // Not ready yet -> ignored
        assert_eq!(retry.trigger_new_peer_probe(0, new_phone, &p), None);

        retry.ready(0);
        // Fresh unit (no wireless_policy.conf yet): normal tick sends nothing
        assert_eq!(retry.tick(0, false, &p), None);

        // Brand-new phone paired from MMI waits PROBE_INITIAL_DELAY_MS so stock
        // btstack post-pairing SDP settles, then runs 3 bounded attempts and stops.
        assert_eq!(retry.trigger_new_peer_probe(100, new_phone, &p), None);
        assert_eq!(retry.tick(100, false, &p), None);
        assert_eq!(retry.tick(100 + PROBE_INITIAL_DELAY_MS - 1, false, &p), None);
        // Duplicate probe while queued does not reset the settle deadline or cancel
        assert_eq!(retry.trigger_new_peer_probe(100 + 500, new_phone, &p), None);

        let mut t = 100 + PROBE_INITIAL_DELAY_MS;
        for delay in PROBE_BACKOFF_MS {
            t += delay;
            let frame = retry.tick(t, false, &p).unwrap();
            assert_eq!(frame.kind, TYPE_CONNECT_REQUEST);
            assert_eq!(frame.data, new_phone);
            // Duplicate probe while active does not cancel or restart budget
            assert_eq!(retry.trigger_new_peer_probe(t + 100, new_phone, &p), None);
        }

        // Must NOT retry after final attempt's REQUEST_LIFETIME_MS (Android / non-CarPlay safety)
        assert_eq!(retry.tick(t + 2_000, false, &p), None);
        assert_eq!(retry.tick(t + REQUEST_LIFETIME_MS, false, &p), None);
        assert_eq!(retry.tick(t + 60_000, false, &p), None);

        // Denied phone is never probed
        std::fs::write(&p, "wireless=1\ndenied=bt:AA:BB:CC:DD:EE:01\n").unwrap();
        assert_eq!(retry.trigger_new_peer_probe(100_000, new_phone, &p), None);
        assert_eq!(
            retry.tick(100_000 + PROBE_INITIAL_DELAY_MS, false, &p),
            None
        );

        // Wireless OFF disables new-peer probing
        std::fs::write(&p, "wireless=0\n").unwrap();
        assert_eq!(retry.trigger_new_peer_probe(110_000, new_phone, &p), None);
        assert_eq!(
            retry.tick(110_000 + PROBE_INITIAL_DELAY_MS, false, &p),
            None
        );

        // Cancels in-flight probe if user disables wireless mid-probe
        std::fs::write(&p, "wireless=1\n").unwrap();
        assert_eq!(retry.trigger_new_peer_probe(120_000, new_phone, &p), None);
        let first = 120_000 + PROBE_INITIAL_DELAY_MS;
        assert_eq!(
            retry.tick(first, false, &p).unwrap().kind,
            TYPE_CONNECT_REQUEST
        );
        std::fs::write(&p, "wireless=0\n").unwrap();
        assert_eq!(
            retry.tick(first + POLICY_INTERVAL_MS, false, &p).unwrap().kind,
            TYPE_CONNECT_CANCEL
        );

        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn arm_during_one_shot_is_deferred_and_trigger_resets_attempt_budget() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-defer-{}",
            std::process::id()
        ));
        let known = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06];
        let unknown = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x02];
        std::fs::write(&p, "wireless=1\nknown=bt:01:02:03:04:05:06\n").unwrap();

        let mut retry = BtReconnect::default();
        retry.ready(0);
        // Exhaust known-peer backoff budget (6 attempts)
        let mut now = 0;
        for delay in BACKOFF_MS {
            now += delay;
            assert_eq!(retry.tick(now, false, &p).unwrap().data, known);
        }
        now += REQUEST_LIFETIME_MS + 1;
        assert_eq!(retry.tick(now, false, &p), None);

        // Scenario A: bounded probe in flight + arm() arrives -> runs as soon as probe finishes
        assert_eq!(retry.trigger_new_peer_probe(now, unknown, &p), None);
        let mut tp = now + PROBE_INITIAL_DELAY_MS;
        assert_eq!(retry.tick(tp, false, &p).unwrap().data, unknown);
        retry.arm(tp + 1_000);
        assert_eq!(retry.tick(tp + 2_000, false, &p), None);
        for delay in &PROBE_BACKOFF_MS[1..] {
            tp += *delay;
            assert_eq!(retry.tick(tp, false, &p).unwrap().data, unknown);
        }
        // At final expiry, deferred arm fires immediately for known peer
        let exp_a = tp + REQUEST_LIFETIME_MS;
        assert_eq!(retry.tick(exp_a, false, &p).unwrap().data, known);

        // Scenario B: queued probe replaced by eligible trigger() gets full retry budget
        let mut t = exp_a;
        for delay in &BACKOFF_MS[1..] {
            t += *delay;
            assert_eq!(retry.tick(t, false, &p).unwrap().data, known);
        }
        t += REQUEST_LIFETIME_MS + 1;
        assert_eq!(retry.tick(t, false, &p), None);

        assert_eq!(retry.trigger_new_peer_probe(t, unknown, &p), None);
        assert_eq!(retry.trigger(t + 1, Some(known), &p), None);
        let mut t2 = t + 1;
        for delay in BACKOFF_MS {
            t2 += delay;
            assert_eq!(retry.tick(t2, false, &p).unwrap().data, known);
        }

        // Scenario C: arm() while probe is queued (before tick dispatches it)
        // must defer known-peer reconnect until after the bounded probe expires.
        let mut t3 = t2 + REQUEST_LIFETIME_MS + 1;
        assert_eq!(retry.tick(t3, false, &p), None);
        assert_eq!(retry.trigger_new_peer_probe(t3, unknown, &p), None);
        retry.arm(t3 + 10);
        let exp_c = exhaust_probe(&mut retry, t3, unknown, &p);
        assert_eq!(retry.tick(exp_c, false, &p).unwrap().data, known);

        // Scenario D: trigger_new_peer_probe after an already-exhausted known cycle's
        // request_until must NOT emit a spurious cancel or revive the exhausted cycle.
        t3 = exp_c;
        for delay in &BACKOFF_MS[1..] {
            t3 += *delay;
            assert_eq!(retry.tick(t3, false, &p).unwrap().data, known);
        }
        let at_expiry = t3 + REQUEST_LIFETIME_MS;
        assert_eq!(retry.trigger_new_peer_probe(at_expiry, unknown, &p), None);
        let exp_d = exhaust_probe(&mut retry, at_expiry, unknown, &p);
        assert_eq!(retry.tick(exp_d, false, &p), None);

        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn new_peer_probe_interrupting_known_cycle_resumes_known_after_expiry() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-resume-known-{}",
            std::process::id()
        ));
        let known = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06];
        let unknown = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x03];
        std::fs::write(&p, "wireless=1\nknown=bt:01:02:03:04:05:06\n").unwrap();

        let mut retry = BtReconnect::default();
        assert!(!retry.is_supported());
        retry.ready(0);
        assert!(retry.is_supported());

        // Start known-peer reconnect cycle
        assert_eq!(retry.tick(0, false, &p).unwrap().data, known);

        // Passenger's unknown phone connects -> cancels active known request, runs bounded probe
        let cancel = retry.trigger_new_peer_probe(500, unknown, &p).unwrap();
        assert_eq!(cancel.kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(500, false, &p), None);
        let exp1 = exhaust_probe(&mut retry, 500, unknown, &p);

        // Once bounded probe expires without connecting, known-peer cycle resumes automatically
        let resumed = retry.tick(exp1, false, &p).unwrap();
        assert_eq!(resumed.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(resumed.data, known);

        // Mid-probe policy denial cancels unknown peer AND resumes known cycle
        let cancel2 = retry.trigger_new_peer_probe(exp1 + 500, unknown, &p).unwrap();
        assert_eq!(cancel2.kind, TYPE_CONNECT_CANCEL);
        let first2 = exp1 + 500 + PROBE_INITIAL_DELAY_MS;
        assert_eq!(retry.tick(first2, false, &p).unwrap().data, unknown);
        std::fs::write(
            &p,
            "wireless=1\nknown=bt:01:02:03:04:05:06\ndenied=bt:AA:BB:CC:DD:EE:03\n",
        )
        .unwrap();
        let cancel3 = retry.tick(first2 + POLICY_INTERVAL_MS, false, &p).unwrap();
        assert_eq!(cancel3.kind, TYPE_CONNECT_CANCEL);
        let resumed2 = retry.tick(first2 + POLICY_INTERVAL_MS, false, &p).unwrap();
        assert_eq!(resumed2.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(resumed2.data, known);

        // Non-last_used preferred peer (K2) preserved across a new-peer probe when last_used (K1) is absent
        let k1 = [0x01, 0x01, 0x01, 0x01, 0x01, 0x01];
        let k2 = [0x02, 0x02, 0x02, 0x02, 0x02, 0x02];
        let u2 = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x04];
        let u3 = [0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x05];
        std::fs::write(
            &p,
            "wireless=1\nlast_used=bt:01:01:01:01:01:01\nknown=bt:02:02:02:02:02:02\n",
        )
        .unwrap();
        let mut r2 = BtReconnect::default();
        r2.ready(0);
        assert_eq!(r2.trigger(100, Some(k2), &p), None);
        assert_eq!(r2.trigger_new_peer_probe(100, u2, &p), None);
        let exp_r2 = exhaust_probe(&mut r2, 100, u2, &p);
        let resumed_k2 = r2.tick(exp_r2, false, &p).unwrap();
        assert_eq!(resumed_k2.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(resumed_k2.data, k2);
        assert_ne!(resumed_k2.data, k1);

        // Case 1: arm() right at probe expiry before tick() preserves deferred_preferred (K2)
        let mut r3 = BtReconnect::default();
        r3.ready(0);
        assert_eq!(r3.trigger(100, Some(k2), &p), None);
        assert_eq!(r3.trigger_new_peer_probe(100, u2, &p), None);
        let exp_r3 = exhaust_probe(&mut r3, 100, u2, &p);
        r3.arm(exp_r3);
        assert_eq!(r3.tick(exp_r3, false, &p).unwrap().data, k2);

        // Case 2a: unaddressed/ineligible trigger during active probe preserves deferred_preferred (K2)
        let mut r4 = BtReconnect::default();
        r4.ready(0);
        assert_eq!(r4.trigger(100, Some(k2), &p), None);
        assert_eq!(r4.trigger_new_peer_probe(100, u2, &p), None);
        let mut tr4 = 100 + PROBE_INITIAL_DELAY_MS;
        assert_eq!(r4.tick(tr4, false, &p).unwrap().data, u2);
        assert_eq!(r4.trigger(tr4 + 400, None, &p), None);
        for delay in &PROBE_BACKOFF_MS[1..] {
            tr4 += *delay;
            assert_eq!(r4.tick(tr4, false, &p).unwrap().data, u2);
        }
        assert_eq!(
            r4.tick(tr4 + REQUEST_LIFETIME_MS, false, &p).unwrap().data,
            k2
        );

        // Case 2b: known trigger matching currently-probed peer (K2) stores deferred_preferred (K2)
        let mut r5 = BtReconnect::default();
        r5.ready(0);
        assert_eq!(r5.trigger_new_peer_probe(100, k2, &p), None);
        let mut tr5 = 100 + PROBE_INITIAL_DELAY_MS;
        assert_eq!(r5.tick(tr5, false, &p).unwrap().data, k2);
        assert_eq!(r5.trigger(tr5 + 400, Some(k2), &p), None);
        for delay in &PROBE_BACKOFF_MS[1..] {
            tr5 += *delay;
            assert_eq!(r5.tick(tr5, false, &p).unwrap().data, k2);
        }
        assert_eq!(
            r5.tick(tr5 + REQUEST_LIFETIME_MS, false, &p).unwrap().data,
            k2
        );

        // Case 3: arm(), trigger(), and suppressed tick after request_until emit NO spurious cancel
        let mut r6 = BtReconnect::default();
        r6.ready(0);
        assert_eq!(r6.trigger(0, Some(k2), &p), None);
        let exp6 = exhaust_known(&mut r6, 0, k2, &p);
        r6.arm(exp6);
        let exp7 = exhaust_known(&mut r6, exp6, k1, &p);
        assert_eq!(r6.trigger(exp7, Some(k2), &p), None);
        assert_eq!(r6.tick(exp7, false, &p).unwrap().data, k2);

        // Suppressed tick at/after final probe expiry emits NO spurious cancel
        let mut r7 = BtReconnect::default();
        r7.ready(0);
        assert_eq!(r7.trigger_new_peer_probe(100, u2, &p), None);
        let exp_r7 = exhaust_probe(&mut r7, 100, u2, &p);
        assert_eq!(r7.tick(exp_r7, true, &p), None);

        // Case 4: unaddressed or ineligible trigger during queued probe
        // preserves the queued probe and deferred_preferred (K2)
        let mut r8 = BtReconnect::default();
        r8.ready(0);
        assert_eq!(r8.trigger(100, Some(k2), &p), None);
        assert_eq!(r8.trigger_new_peer_probe(100, u2, &p), None);
        assert_eq!(r8.trigger(110, None, &p), None);
        assert_eq!(r8.trigger(120, Some(u3), &p), None);
        let exp_r8 = exhaust_probe(&mut r8, 100, u2, &p);
        assert_eq!(r8.tick(exp_r8, false, &p).unwrap().data, k2);

        // Case 5: pre-dispatch policy denial of queued probe immediately falls back to deferred K2
        let mut r9 = BtReconnect::default();
        r9.ready(0);
        assert_eq!(r9.trigger(100, Some(k2), &p), None);
        assert_eq!(r9.trigger_new_peer_probe(100, u2, &p), None);
        std::fs::write(
            &p,
            "wireless=1\nlast_used=bt:01:01:01:01:01:01\nknown=bt:02:02:02:02:02:02\ndenied=bt:AA:BB:CC:DD:EE:04\n",
        )
        .unwrap();
        assert_eq!(
            r9.tick(100 + PROBE_INITIAL_DELAY_MS, false, &p).unwrap().data,
            k2
        );

        // Case 6: during the idle backoff gap after attempt #5 (now >= request_until,
        // next_due = +30s), graft.c is idle so:
        // - same-peer wake wakes immediately with a fresh 6-attempt budget (no 17s wait),
        // - suppressed tick and new-peer probe emit NO spurious cancel.
        std::fs::write(
            &p,
            "wireless=1\nlast_used=bt:01:01:01:01:01:01\nknown=bt:01:01:01:01:01:01\n",
        )
        .unwrap();
        let mut r10 = BtReconnect::default();
        r10.ready(0);
        let mut t10 = 0;
        for delay in &BACKOFF_MS[..5] {
            t10 += *delay;
            assert_eq!(r10.tick(t10, false, &p).unwrap().data, k1);
        }
        // t10 == 29_000, request_until == 42_000, next_due == 59_000
        let gap_t = t10 + REQUEST_LIFETIME_MS + 1_000;
        assert_eq!(r10.trigger(gap_t, Some(k1), &p), None);
        let mut wake_t = gap_t;
        for delay in BACKOFF_MS {
            wake_t += delay;
            assert_eq!(r10.tick(wake_t, false, &p).unwrap().data, k1);
        }

        // Same gap: suppressed tick emits NO spurious cancel; probe emits NO cancel and resumes k1
        let mut r11 = BtReconnect::default();
        r11.ready(0);
        let mut t11 = 0;
        for delay in &BACKOFF_MS[..5] {
            t11 += *delay;
            assert_eq!(r11.tick(t11, false, &p).unwrap().data, k1);
        }
        assert_eq!(r11.tick(t11 + REQUEST_LIFETIME_MS + 1_000, true, &p), None);

        let mut r12 = BtReconnect::default();
        r12.ready(0);
        let mut t12 = 0;
        for delay in &BACKOFF_MS[..5] {
            t12 += *delay;
            assert_eq!(r12.tick(t12, false, &p).unwrap().data, k1);
        }
        let p_t = t12 + REQUEST_LIFETIME_MS + 1_000;
        assert_eq!(r12.trigger_new_peer_probe(p_t, u2, &p), None);
        let exp_r12 = exhaust_probe(&mut r12, p_t, u2, &p);
        assert_eq!(r12.tick(exp_r12, false, &p).unwrap().data, k1);

        // Case 7: addressed same-peer wake during ActiveKnown (now < request_until,
        // next_due = Some(59_000), e.g. after 5.12s HCI page timeout) wakes immediately
        // with NO cancel and a fresh 6-attempt budget (no 24s stall).
        let mut r13 = BtReconnect::default();
        r13.ready(0);
        let mut t13 = 0;
        for delay in &BACKOFF_MS[..5] {
            t13 += *delay;
            assert_eq!(r13.tick(t13, false, &p).unwrap().data, k1);
        }
        // t13 == 29_000, request_until == 42_000, next_due == 59_000
        let active_wake_t = t13 + 6_000; // 35_000 < 42_000
        assert_eq!(r13.trigger(active_wake_t, Some(k1), &p), None);
        let mut wake2_t = active_wake_t;
        for delay in BACKOFF_MS {
            wake2_t += delay;
            assert_eq!(r13.tick(wake2_t, false, &p).unwrap().data, k1);
        }

        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn manual_trigger_dials_when_auto_zero_and_honors_wireless_zero() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-manual-{}",
            std::process::id()
        ));
        let k1 = [1, 2, 3, 4, 5, 6];
        let k2 = [0x11, 0x12, 0x13, 0x14, 0x15, 0x16];
        std::fs::write(
            &p,
            "wireless=1\nauto=0\nlast_used=bt:01:02:03:04:05:06\nknown=bt:11:12:13:14:15:16\n",
        )
        .unwrap();

        let mut retry = BtReconnect::default();
        retry.ready(0);
        // With auto=0, automatic arm/trigger/tick does not dial.
        assert_eq!(retry.tick(0, false, &p), None);
        assert_eq!(retry.trigger(10, Some(k1), &p), None);
        assert_eq!(retry.tick(10, false, &p), None);

        // Explicit manual HMI tap dials the tapped peer immediately despite auto=0.
        assert_eq!(retry.trigger_manual(100, Some(k2), &p), None);
        let frame = retry.tick(100, false, &p).unwrap();
        assert_eq!(frame.kind, TYPE_CONNECT_REQUEST);
        assert_eq!(frame.data, k2);

        // Disabling wireless globally cancels manual dial at the next policy interval.
        std::fs::write(
            &p,
            "wireless=0\nauto=0\nlast_used=bt:01:02:03:04:05:06\nknown=bt:11:12:13:14:15:16\n",
        )
        .unwrap();
        let cancel = retry.tick(100 + POLICY_INTERVAL_MS, false, &p).unwrap();
        assert_eq!(cancel.kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.trigger_manual(2_000, Some(k1), &p), None);

        // Exhausting a manual dial with next_due == None then calling arm() clears manual=true so auto=0 stays respected
        std::fs::write(
            &p,
            "wireless=1\nauto=0\nlast_used=bt:01:02:03:04:05:06\nknown=bt:11:12:13:14:15:16\n",
        )
        .unwrap();
        assert_eq!(retry.trigger_manual(3_000, Some(k2), &p), None);
        let mut tm = 3_000;
        for delay in BACKOFF_MS {
            tm += delay;
            assert_eq!(retry.tick(tm, false, &p).unwrap().data, k2);
        }
        // Now on attempt 6 (next_due == None, request_until == tm + REQUEST_LIFETIME_MS).
        // Passive arm() during the in-flight final manual dial must NOT cancel it, and once the
        // final dial expires, a subsequent arm() enters automatic mode and honors auto=0.
        retry.arm(tm + 1_000);
        assert_eq!(retry.tick(tm + 1_000, false, &p), None);
        retry.arm(tm + REQUEST_LIFETIME_MS);
        assert_eq!(retry.tick(tm + REQUEST_LIFETIME_MS, false, &p), None);

        let _ = std::fs::remove_file(&p);
    }

    /// Spend the whole two-phone budget from `start`; returns when the last dial expires.
    fn exhaust_known(r: &mut BtReconnect, start: u64, first: [u8; 6], p: &Path) -> u64 {
        assert_eq!(r.tick(start, false, p).unwrap().data, first);
        let (mut dials, mut last) = (1, start);
        for now in (start + 100..start + 1_200_000).step_by(100) {
            match r.tick(now, false, p) {
                Some(f) if f.kind == TYPE_CONNECT_REQUEST => {
                    dials += 1;
                    last = now;
                }
                _ => {}
            }
            if dials == ROTATE_MAX_ATTEMPTS {
                break;
            }
        }
        assert_eq!(dials, ROTATE_MAX_ATTEMPTS, "rotation budget did not reach ROTATE_MAX_ATTEMPTS");
        last + REQUEST_LIFETIME_MS
    }

    fn household_phone(i: u8) -> [u8; 6] {
        sdk_address(&format!("bt:02:00:00:00:00:{i:02X}")).unwrap()
    }

    /// Dials as (time, phone) for `n` known phones after phone 1, the last one used,
    /// dropped at t=0. `wake` is a (time, phone) Bluetooth wake signal.
    fn household_dials(n: u8, wake: Option<(u64, u8)>) -> Vec<(u64, u8)> {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-household-{}-{n}-{}",
            std::process::id(),
            wake.is_some()
        ));
        let mut policy = String::from("last_used=bt:02:00:00:00:00:01\n");
        for i in 1..=n {
            policy += &format!("known=bt:02:00:00:00:00:{i:02X}\n");
        }
        std::fs::write(&p, policy).unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.trigger(0, Some(household_phone(1)), &p), None);
        let mut dials = Vec::new();
        for now in (0..900_000).step_by(100) {
            if let Some((at, phone)) = wake
                && at == now
            {
                retry.trigger(now, Some(household_phone(phone)), &p);
            }
            if let Some(frame) = retry.tick(now, false, &p)
                && frame.kind == TYPE_CONNECT_REQUEST
            {
                let phone = (1..=n).find(|i| household_phone(*i)[..] == frame.data[..]);
                dials.push((now, phone.unwrap()));
            }
        }
        std::fs::remove_file(p).unwrap();
        dials
    }

    #[test]
    fn known_phones_take_turns_after_the_active_one_leaves() {
        for n in [2, 3, 4, 8] {
            let dials = household_dials(n, None);
            // The dropped phone keeps the first try, then every other phone gets one dwell.
            for (i, (at, phone)) in dials.iter().take(n.into()).enumerate() {
                assert_eq!(usize::from(*phone), i + 1);
                assert_eq!(at / ROTATE_DWELL_MS, i as u64);
            }
            assert!(dials.windows(2).all(|w| w[1].1 == w[0].1 % n + 1));
            assert_eq!(dials.len(), ROTATE_MAX_ATTEMPTS);
            assert!(dials.last().unwrap().0 < 620_000, "patrol must stay bounded");
        }
    }

    #[test]
    fn wake_during_rotation_dials_that_phone_first() {
        let dials = household_dials(4, Some((120_000, 3)));
        let (at, phone) = dials.iter().find(|(at, _)| *at >= 120_000).unwrap();
        assert_eq!(*phone, 3);
        assert!(*at <= 120_100);
    }

    #[test]
    fn mixed_case_duplicate_macs_do_not_starve_other_phones() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-case-dedup-{}",
            std::process::id()
        ));
        let k1 = sdk_address("bt:AA:BB:CC:DD:EE:01").unwrap();
        let k2 = sdk_address("bt:AA:BB:CC:DD:EE:02").unwrap();
        std::fs::write(
            &p,
            "last_used=bt:AA:BB:CC:DD:EE:01\nknown=bt:aa:bb:cc:dd:ee:01\nknown=bt:AA:BB:CC:DD:EE:02\n",
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().data, k1);
        assert_eq!(retry.tick(ROTATE_DWELL_MS, false, &p).unwrap().kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(ROTATE_DWELL_MS, false, &p).unwrap().data, k2);
        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn rotation_budget_hard_cap_holds_with_many_phones() {
        let dials = household_dials(12, None);
        assert_eq!(dials.len(), ROTATE_MAX_ATTEMPTS);
    }

    #[test]
    fn manual_dial_is_pinned_against_auto_wakes_and_probes_but_yields_to_new_manual() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-manual-pin-{}",
            std::process::id()
        ));
        let k1 = household_phone(1);
        let k2 = household_phone(2);
        let k3 = household_phone(3);
        std::fs::write(
            &p,
            "wireless=1\nauto=1\nlast_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\n",
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        // Queued manual A must not be overwritten by auto wake for B or new-peer probe for C.
        assert_eq!(retry.trigger_manual(0, Some(k1), &p), None);
        assert_eq!(retry.trigger(10, Some(k2), &p), None);
        assert_eq!(retry.trigger_new_peer_probe(20, k3, &p), None);
        assert_eq!(retry.tick(20, false, &p).unwrap().data, k1);
        // Active manual A must not be cancelled by auto wake for B or new-peer probe for C.
        assert_eq!(retry.trigger(1_000, Some(k2), &p), None);
        assert_eq!(retry.trigger_new_peer_probe(1_100, k3, &p), None);
        assert_eq!(retry.tick(1_100, false, &p), None);
        // Newer explicit manual tap for B immediately cancels A and dials B.
        assert_eq!(retry.trigger_manual(1_200, Some(k2), &p).unwrap().kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(1_200, false, &p).unwrap().data, k2);
        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn policy_removal_of_active_phone_requeues_remaining_eligible_phone() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-churn-{}",
            std::process::id()
        ));
        let k1 = household_phone(1);
        let k2 = household_phone(2);
        std::fs::write(
            &p,
            "last_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\n",
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().data, k1);
        // Phone 1 gets denied while phone 2 stays eligible.
        std::fs::write(
            &p,
            "last_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\ndenied=bt:02:00:00:00:00:01\n",
        )
        .unwrap();
        assert_eq!(retry.tick(POLICY_INTERVAL_MS, false, &p).unwrap().kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(POLICY_INTERVAL_MS, false, &p).unwrap().data, k2);
        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn same_peer_auto_wake_in_multi_phone_rotation_does_not_cancel_healthy_dial() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-same-wake-{}",
            std::process::id()
        ));
        let k1 = household_phone(1);
        let k2 = household_phone(2);
        std::fs::write(
            &p,
            "last_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\n",
        )
        .unwrap();
        let mut retry = BtReconnect::default();
        retry.ready(0);
        assert_eq!(retry.tick(0, false, &p).unwrap().data, k1);
        // Same-peer wake while k1 is actively dialing must NOT trigger an immediate cancel+rotate to k2.
        assert_eq!(retry.trigger(2_000, Some(k1), &p), None);
        assert_eq!(retry.tick(2_000, false, &p), None);
        // At normal dwell end it still rotates cleanly to k2.
        assert_eq!(retry.tick(ROTATE_DWELL_MS, false, &p).unwrap().kind, TYPE_CONNECT_CANCEL);
        assert_eq!(retry.tick(ROTATE_DWELL_MS, false, &p).unwrap().data, k2);
        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn passive_arm_and_probes_never_override_manual_pinning() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-manual-arm-probe-{}",
            std::process::id()
        ));
        let a = household_phone(1);
        let b = household_phone(2);
        std::fs::write(
            &p,
            "wireless=1\nauto=1\nlast_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\n",
        )
        .unwrap();

        // 1) Queued manual retry for B at t=27_000 (due 29_000, attempt 4): arm(27_000) must NOT switch to A.
        let mut r1 = BtReconnect::default();
        r1.ready(0);
        assert_eq!(r1.trigger_manual(0, Some(b), &p), None);
        let mut t = 0;
        for delay in &BACKOFF_MS[..4] {
            t += *delay;
            assert_eq!(r1.tick(t, false, &p).unwrap().data, b);
        }
        // t == 14_000, request_until == 27_000, next_due == 29_000.
        r1.arm(27_000);
        assert_eq!(r1.tick(27_000, false, &p), None);
        assert_eq!(r1.tick(29_000, false, &p).unwrap().data, b);

        // 2) ActiveProbe for A -> manual tap A promotes to active manual ownership -> auto wake B ignored.
        let mut r2 = BtReconnect::default();
        r2.ready(0);
        assert_eq!(r2.trigger_new_peer_probe(0, a, &p), None);
        assert_eq!(r2.tick(PROBE_INITIAL_DELAY_MS, false, &p).unwrap().data, a);
        assert_eq!(r2.trigger_manual(2_000, Some(a), &p), None);
        assert_eq!(r2.trigger(2_100, Some(b), &p), None);
        assert_eq!(r2.trigger(2_200, Some(a), &p), None);
        assert_eq!(r2.tick(2_200, false, &p), None);
        // Next manual retry still dials A (never replaced by B).
        assert_eq!(r2.tick(2_000 + BACKOFF_MS[1], false, &p).unwrap().data, a);

        // 3) QueuedProbe for A -> manual tap B promotes immediately to queued manual B.
        let mut r3 = BtReconnect::default();
        r3.ready(0);
        assert_eq!(r3.trigger_new_peer_probe(0, a, &p), None);
        assert_eq!(r3.trigger_manual(500, Some(b), &p), None);
        assert_eq!(r3.trigger(600, Some(a), &p), None);
        assert_eq!(r3.tick(600, false, &p).unwrap().data, b);

        let _ = std::fs::remove_file(&p);
    }

    #[test]
    fn rotation_budget_stays_capped_under_repeated_wakes_final_wake_arm_and_churn() {
        let p = std::env::temp_dir().join(format!(
            "mhi2q-bt-reconnect-bounded-wakes-{}",
            std::process::id()
        ));
        let a = household_phone(1);
        let b = household_phone(2);
        let c = household_phone(3);
        let two_phones = "last_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\n";
        std::fs::write(&p, two_phones).unwrap();

        // 1) Repeated passive 15s wakes for A across 1_200_000ms must stay <= 33 requests and end Idle.
        let mut r1 = BtReconnect::default();
        r1.ready(0);
        let mut reqs = 0usize;
        let mut last_req_at = 0u64;
        for now in (0..=1_200_000u64).step_by(100) {
            if now > 0 && now % 15_000 == 0 {
                let _ = r1.trigger(now, Some(a), &p);
            }
            if let Some(frame) = r1.tick(now, false, &p)
                && frame.kind == TYPE_CONNECT_REQUEST
            {
                reqs += 1;
                last_req_at = now;
            }
        }
        assert_eq!(reqs, ROTATE_MAX_ATTEMPTS, "repeated 15s wakes exceeded rotation cap");
        assert!(last_req_at < 600_000, "rotation did not settle Idle after exhausting budget");
        assert!(matches!(r1.phase, Phase::Idle), "must end Idle after repeated wakes");

        // 2) Same-peer wake during final attempt 33 must NOT cancel or redial.
        let mut r2 = BtReconnect::default();
        r2.ready(0);
        let mut d2 = 0usize;
        let mut final_at = 0u64;
        let mut final_peer = [0u8; 6];
        for now in (0..1_200_000u64).step_by(100) {
            if let Some(frame) = r2.tick(now, false, &p)
                && frame.kind == TYPE_CONNECT_REQUEST
            {
                d2 += 1;
                final_at = now;
                final_peer.copy_from_slice(&frame.data);
                if d2 == ROTATE_MAX_ATTEMPTS {
                    break;
                }
            }
        }
        assert_eq!(d2, ROTATE_MAX_ATTEMPTS);
        // Same-peer and other-peer wakes during attempt 33 must both leave attempt 33 undisturbed.
        let other_peer = if final_peer == a { b } else { a };
        assert_eq!(r2.trigger(final_at + 2_000, Some(final_peer), &p), None);
        assert_eq!(r2.tick(final_at + 2_000, false, &p), None);
        assert_eq!(r2.trigger(final_at + 3_000, Some(other_peer), &p), None);
        assert_eq!(r2.tick(final_at + 3_000, false, &p), None);
        assert_eq!(r2.tick(final_at + REQUEST_LIFETIME_MS, false, &p), None);
        assert!(matches!(r2.phase, Phase::Idle));

        // 3) Passive arm() during patrol gap + policy churn must preserve spent attempts <= 33.
        std::fs::write(
            &p,
            "last_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\nknown=bt:02:00:00:00:00:03\n",
        )
        .unwrap();
        let mut r3 = BtReconnect::default();
        r3.ready(0);
        let mut d3 = 0usize;
        let mut churned = false;
        for now in (0..=1_200_000u64).step_by(100) {
            if now == 105_000 {
                // During patrol gap: arm() must NOT reset attempt counter.
                r3.arm(now);
            }
            if d3 == 15 && !churned {
                churned = true;
                // Remove phone 3 mid-rotation: remaining phones stay within the same 33 budget.
                std::fs::write(&p, two_phones).unwrap();
            }
            if let Some(frame) = r3.tick(now, false, &p)
                && frame.kind == TYPE_CONNECT_REQUEST
            {
                d3 += 1;
                if churned {
                    assert_ne!(frame.data, c);
                }
            }
        }
        assert_eq!(d3, ROTATE_MAX_ATTEMPTS, "arm/churn must not exceed ROTATE_MAX_ATTEMPTS");
        assert!(matches!(r3.phase, Phase::Idle));

        // 4) Dropping to 1 eligible phone during dial 33 + waking A (and optionally restoring B)
        //    must NOT reset attempt to 0 or exceed ROTATE_MAX_ATTEMPTS.
        let one_phone = "last_used=bt:02:00:00:00:00:01\n";
        for restore_b in [false, true] {
            std::fs::write(&p, two_phones).unwrap();
            let mut r4 = BtReconnect::default();
            r4.ready(0);
            let mut d4 = 0usize;
            let mut dial33_at = 0u64;
            for now in (0..1_200_000u64).step_by(100) {
                if let Some(frame) = r4.tick(now, false, &p)
                    && frame.kind == TYPE_CONNECT_REQUEST
                {
                    d4 += 1;
                    if d4 == ROTATE_MAX_ATTEMPTS {
                        dial33_at = now;
                        break;
                    }
                }
            }
            assert_eq!(d4, ROTATE_MAX_ATTEMPTS);
            std::fs::write(&p, one_phone).unwrap();
            assert_eq!(r4.trigger(dial33_at + 2_000, Some(a), &p), None);
            if restore_b {
                std::fs::write(&p, two_phones).unwrap();
            }
            for now in ((dial33_at + 2_000)..(dial33_at + 60_000)).step_by(100) {
                if let Some(frame) = r4.tick(now, false, &p)
                    && frame.kind == TYPE_CONNECT_REQUEST
                {
                    d4 += 1;
                }
            }
            assert_eq!(
                d4, ROTATE_MAX_ATTEMPTS,
                "dropping to one phone during dial 33 (restore_b={restore_b}) exceeded cap"
            );
            assert!(matches!(r4.phase, Phase::Idle));
        }

        // 5) Forgetting a queued manual target B with auto=0 cancels the queued manual operation
        //    instead of falling back to last_used A.
        std::fs::write(
            &p,
            "wireless=1\nauto=0\nlast_used=bt:02:00:00:00:00:01\nknown=bt:02:00:00:00:00:02\n",
        )
        .unwrap();
        let mut r5 = BtReconnect::default();
        r5.ready(0);
        assert_eq!(r5.trigger_manual(0, Some(b), &p), None);
        let mut t5 = 0;
        for delay in &BACKOFF_MS[..4] {
            t5 += *delay;
            assert_eq!(r5.tick(t5, false, &p).unwrap().data, b);
        }
        // Expire dial 4 (14_000 + 13_000 = 27_000) into QueuedKnown { due: 29_000, manual: true, preferred: Some(b) }.
        assert_eq!(r5.tick(27_000, false, &p), None);
        assert_eq!(r5.forget_peer("bt:02:00:00:00:00:02", 27_000), None);
        assert_eq!(r5.tick(29_000, false, &p), None);
        assert!(matches!(r5.phase, Phase::Idle));

        let _ = std::fs::remove_file(&p);
    }
}
