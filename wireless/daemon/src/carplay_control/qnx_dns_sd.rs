//! DNS-SD discovery using the `libdns_sd.so.1` already in the MHI2Q image.
//! Symbols are loaded at runtime so the daemon can still start in a QEMU
//! image without mdnsd. No DNS-SD library is copied into the mod.

use super::Controller;
use std::cell::RefCell;
use std::collections::{BTreeSet, VecDeque};
use std::ffi::{CStr, CString, c_char, c_void};
use std::io;
use std::net::{Ipv4Addr, Ipv6Addr, SocketAddr, SocketAddrV4, SocketAddrV6};
use std::sync::OnceLock;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

type Ref = *mut c_void;
type BrowseCallback = unsafe extern "C" fn(
    Ref,
    u32,
    u32,
    i32,
    *const c_char,
    *const c_char,
    *const c_char,
    *mut c_void,
);
type ResolveCallback = unsafe extern "C" fn(
    Ref,
    u32,
    u32,
    i32,
    *const c_char,
    *const c_char,
    u16,
    u16,
    *const u8,
    *mut c_void,
);
type AddressCallback =
    unsafe extern "C" fn(Ref, u32, u32, i32, *const c_char, *const c_void, u32, *mut c_void);
type BrowseFn = unsafe extern "C" fn(
    *mut Ref,
    u32,
    u32,
    *const c_char,
    *const c_char,
    BrowseCallback,
    *mut c_void,
) -> i32;
type ResolveFn = unsafe extern "C" fn(
    *mut Ref,
    u32,
    u32,
    *const c_char,
    *const c_char,
    *const c_char,
    ResolveCallback,
    *mut c_void,
) -> i32;
type GetAddrFn = unsafe extern "C" fn(
    *mut Ref,
    u32,
    u32,
    u32,
    *const c_char,
    AddressCallback,
    *mut c_void,
) -> i32;
type SockFdFn = unsafe extern "C" fn(Ref) -> i32;
type ProcessFn = unsafe extern "C" fn(Ref) -> i32;
type DeallocateFn = unsafe extern "C" fn(Ref);

unsafe extern "C" {
    fn dlopen(path: *const c_char, flags: i32) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> i32;
    fn if_nametoindex(name: *const c_char) -> u32;
    fn poll(fds: *mut PollFd, count: u32, timeout_ms: i32) -> i32;
}

#[repr(C)]
struct PollFd {
    fd: i32,
    events: i16,
    revents: i16,
}

struct DnsSd {
    browse: BrowseFn,
    resolve: ResolveFn,
    get_addr: GetAddrFn,
    sock_fd: SockFdFn,
    process: ProcessFn,
    deallocate: DeallocateFn,
}

// SAFETY: DnsSd holds only immutable function pointers resolved from the
// process-lifetime libdns_sd.so.1 library.
unsafe impl Send for DnsSd {}
unsafe impl Sync for DnsSd {}

static DNS_SD: OnceLock<Result<DnsSd, String>> = OnceLock::new();

impl DnsSd {
    fn get() -> Result<&'static Self, String> {
        DNS_SD.get_or_init(Self::open).as_ref().map_err(Clone::clone)
    }

    fn open() -> Result<Self, String> {
        // SAFETY: the literal is NUL terminated; on success the system library
        // stays mapped for process lifetime to avoid repeated dlopen/dlclose.
        let handle = unsafe { dlopen(c"libdns_sd.so.1".as_ptr(), 2) };
        if handle.is_null() {
            return Err("libdns_sd.so.1 is unavailable".into());
        }
        unsafe fn symbol<T: Copy>(handle: *mut c_void, name: &CStr) -> Result<T, String> {
            // SAFETY: symbols are resolved from the firmware's DNS-SD library
            // using their published C ABI, with function-pointer-sized values.
            let pointer = unsafe { dlsym(handle, name.as_ptr()) };
            if pointer.is_null() || std::mem::size_of::<T>() != std::mem::size_of::<*mut c_void>() {
                return Err(format!("missing DNS-SD symbol {}", name.to_string_lossy()));
            }
            Ok(unsafe { std::mem::transmute_copy(&pointer) })
        }
        let loaded = (|| unsafe {
            Ok(Self {
                browse: symbol(handle, c"DNSServiceBrowse")?,
                resolve: symbol(handle, c"DNSServiceResolve")?,
                get_addr: symbol(handle, c"DNSServiceGetAddrInfo")?,
                sock_fd: symbol(handle, c"DNSServiceRefSockFD")?,
                process: symbol(handle, c"DNSServiceProcessResult")?,
                deallocate: symbol(handle, c"DNSServiceRefDeallocate")?,
            })
        })();
        if loaded.is_err() {
            // SAFETY: no ServiceRef was created yet.
            unsafe { dlclose(handle) };
        }
        loaded
    }

    /// Wait until `ready()` returns true (`Ok(true)`) or `deadline` expires (`Ok(false)`).
    /// Returns `Err(...)` only on cancellation or fatal socket/IPC errors.
    fn wait_until(
        &self,
        reference: Ref,
        deadline: Instant,
        permission: &AtomicBool,
        ready: impl Fn() -> bool,
    ) -> Result<bool, String> {
        let fd = unsafe { (self.sock_fd)(reference) };
        if fd < 0 {
            return Err("DNS-SD returned no socket".into());
        }
        while !ready() {
            if !permission.load(Ordering::Acquire) {
                return Err("cancelled CarPlay discovery".into());
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return Ok(false);
            }
            let mut pfd = PollFd {
                fd,
                events: 1,
                revents: 0,
            };
            let timeout = remaining.as_millis().min(250) as i32;
            // SAFETY: pfd is a valid one-element pollfd array.
            let polled = unsafe { poll(&mut pfd, 1, timeout) };
            if polled < 0 {
                if io::Error::last_os_error().kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err("DNS-SD poll failed".into());
            }
            if polled > 0 {
                if pfd.revents & 1 == 0 {
                    return Err(format!("DNS-SD socket event 0x{:x}", pfd.revents));
                }
                // SAFETY: reference remains live until after this call.
                let result = unsafe { (self.process)(reference) };
                if result != 0 {
                    return Err(format!("DNS-SD processing failed: {result}"));
                }
            }
        }
        Ok(true)
    }
}

struct ServiceRef<'a> {
    value: Ref,
    dns: &'a DnsSd,
}
impl Drop for ServiceRef<'_> {
    fn drop(&mut self) {
        if !self.value.is_null() {
            // SAFETY: DNSServiceRef was created by this loaded library.
            unsafe { (self.dns.deallocate)(self.value) };
        }
    }
}

#[derive(Default)]
struct BrowseResult {
    hits: VecDeque<(String, String, String, u32)>,
    seen: BTreeSet<(String, String, String, u32)>,
    error: i32,
}

unsafe extern "C" fn browse_callback(
    _reference: Ref,
    flags: u32,
    interface: u32,
    error: i32,
    name: *const c_char,
    service_type: *const c_char,
    domain: *const c_char,
    context: *mut c_void,
) {
    if context.is_null() {
        return;
    }
    let result = unsafe { &*(context as *const RefCell<BrowseResult>) };
    let Ok(mut result) = result.try_borrow_mut() else {
        return;
    };
    result.error = error;
    if error != 0 || name.is_null() || service_type.is_null() || domain.is_null() {
        return;
    }
    let fields = unsafe {
        (
            CStr::from_ptr(name).to_str(),
            CStr::from_ptr(service_type).to_str(),
            CStr::from_ptr(domain).to_str(),
        )
    };
    if let (Ok(name), Ok(service_type), Ok(domain)) = fields {
        let item = (name.into(), service_type.into(), domain.into(), interface);
        if flags & 2 == 0 {
            result.seen.remove(&item);
            return;
        }
        crate::wlog!(
            "[carplay-control] browse hit name={name} type={service_type} domain={domain} if={interface}"
        );
        if result.seen.insert(item.clone()) {
            result.hits.push_back(item);
        }
    }
}

#[derive(Default)]
struct ResolveResult {
    done: bool,
    expected: Vec<String>,
    hit: Option<(String, String, u16, u32)>,
    error: i32,
}

unsafe extern "C" fn resolve_callback(
    _reference: Ref,
    _flags: u32,
    interface: u32,
    error: i32,
    _full_name: *const c_char,
    host: *const c_char,
    port: u16,
    txt_len: u16,
    txt: *const u8,
    context: *mut c_void,
) {
    if context.is_null() {
        return;
    }
    let result = unsafe { &*(context as *const RefCell<ResolveResult>) };
    let Ok(mut result) = result.try_borrow_mut() else {
        return;
    };
    result.error = error;
    result.done = true;
    let txt_slice = if txt.is_null() {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(txt, txt_len as usize) }
    };
    let matched = if txt.is_null() {
        None
    } else {
        super::txt_matching_peer(txt_slice, &result.expected).map(str::to_string)
    };
    let Some(matched_key) = matched else {
        let host_s = if host.is_null() {
            "<null>"
        } else {
            unsafe { CStr::from_ptr(host) }.to_str().unwrap_or("<utf8>")
        };
        crate::wlog!(
            "[carplay-control] resolve txt mismatch host={host_s} port={} if={interface} expected={:?} txt={:?}",
            u16::from_be(port),
            result.expected,
            String::from_utf8_lossy(txt_slice)
        );
        return;
    };
    if error != 0 || host.is_null() {
        return;
    }
    if let Ok(host) = unsafe { CStr::from_ptr(host) }.to_str() {
        result.hit = Some((matched_key, host.into(), u16::from_be(port), interface));
    }
}

#[derive(Default)]
struct AddressResult {
    hit: Option<SocketAddr>,
    interface: u32,
    port: u16,
    error: i32,
}

unsafe extern "C" fn address_callback(
    _reference: Ref,
    flags: u32,
    interface: u32,
    error: i32,
    _host: *const c_char,
    address: *const c_void,
    _ttl: u32,
    context: *mut c_void,
) {
    if context.is_null() {
        return;
    }
    let result = unsafe { &*(context as *const RefCell<AddressResult>) };
    let Ok(mut result) = result.try_borrow_mut() else {
        return;
    };
    result.error = error;
    if error != 0 || flags & 2 == 0 || address.is_null() || interface != result.interface {
        return;
    }
    // QNX 6.5 sockaddr begins with sa_len, sa_family. Validate sa_len before
    // reading family-specific bytes to avoid out-of-bounds reads in C callback.
    let header = unsafe { std::slice::from_raw_parts(address as *const u8, 2) };
    let sa_len = header[0] as usize;
    let sa_family = header[1];
    if sa_family == 2 && (sa_len == 0 || sa_len >= 8) {
        let bytes = unsafe { std::slice::from_raw_parts(address as *const u8, 8) };
        let ip = Ipv4Addr::new(bytes[4], bytes[5], bytes[6], bytes[7]);
        if !ip.is_link_local() && !ip.is_unspecified() {
            result.hit = Some(SocketAddr::V4(SocketAddrV4::new(ip, result.port)));
        }
    } else if sa_family == 24 && (sa_len == 0 || sa_len >= 28) {
        let bytes = unsafe { std::slice::from_raw_parts(address as *const u8, 28) };
        let mut octets = [0u8; 16];
        octets.copy_from_slice(&bytes[8..24]);
        let ip = Ipv6Addr::from(octets);
        let scope = if ip.is_unicast_link_local() {
            interface
        } else {
            u32::from_ne_bytes([bytes[24], bytes[25], bytes[26], bytes[27]])
        };
        if !ip.is_unspecified() && !ip.is_multicast() {
            result.hit = Some(SocketAddr::V6(SocketAddrV6::new(ip, result.port, 0, scope)));
        }
    }
}

pub fn discover_for(
    interface_name: &str,
    peer: &str,
    timeout: Duration,
    permission: &AtomicBool,
) -> Result<Controller, String> {
    let peers = [peer.to_string()];
    discover_for_any(interface_name, &peers, timeout, permission).map(|(_, c)| c)
}

pub fn discover_for_any(
    interface_name: &str,
    peers: &[String],
    timeout: Duration,
    permission: &AtomicBool,
) -> Result<(String, Controller), String> {
    if peers.is_empty() {
        return Err("no eligible CarPlay peers".into());
    }
    let name = CString::new(interface_name).map_err(|_| "invalid interface name")?;
    let interface = unsafe { if_nametoindex(name.as_ptr()) };
    if interface == 0 {
        return Err(format!("interface {interface_name} is unavailable"));
    }
    let dns = DnsSd::get()?;
    let deadline = Instant::now() + timeout;
    let browse_result = RefCell::new(BrowseResult::default());
    let mut reference = std::ptr::null_mut();
    let code = unsafe {
        (dns.browse)(
            &mut reference,
            0,
            interface,
            c"_carplay-ctrl._tcp".as_ptr(),
            c"local.".as_ptr(),
            browse_callback,
            &browse_result as *const _ as *mut c_void,
        )
    };
    if code != 0 {
        return Err(format!("DNSServiceBrowse failed: {code}"));
    }
    let browse = ServiceRef {
        value: reference,
        dns,
    };
    let mut deferred: VecDeque<(String, String, String, u32)> = VecDeque::new();
    loop {
        if !permission.load(Ordering::Acquire) {
            return Err("cancelled CarPlay discovery".into());
        }
        if Instant::now() >= deadline {
            return Err("CarPlay DNS-SD discovery timed out".into());
        }
        deferred.retain(|it| browse_result.borrow().seen.contains(it));
        let next_item = if let Some(hit) = browse_result.borrow_mut().hits.pop_front() {
            deferred.retain(|it| it != &hit);
            Some(hit)
        } else if !deferred.is_empty() {
            let wait_dl = deadline.min(Instant::now() + Duration::from_secs(1));
            let _ = dns.wait_until(browse.value, wait_dl, permission, || {
                let r = browse_result.borrow();
                !r.hits.is_empty() || r.error != 0
            })?;
            if browse_result.borrow().error != 0 {
                return Err("DNS-SD browse error".into());
            }
            deferred.retain(|it| browse_result.borrow().seen.contains(it));
            if let Some(hit) = browse_result.borrow_mut().hits.pop_front() {
                deferred.retain(|it| it != &hit);
                Some(hit)
            } else {
                deferred.pop_front()
            }
        } else {
            if !dns.wait_until(browse.value, deadline, permission, || {
                let r = browse_result.borrow();
                !r.hits.is_empty() || r.error != 0
            })? {
                return Err("CarPlay DNS-SD discovery timed out".into());
            }
            if browse_result.borrow().error != 0 {
                return Err("DNS-SD browse error".into());
            }
            browse_result.borrow_mut().hits.pop_front()
        };
        let Some((service, kind, domain, index)) = next_item else {
            continue;
        };
        if index != interface {
            continue;
        }
        let per_peer_deadline = deadline.min(Instant::now() + Duration::from_secs(3));
        match resolve_peer(
            dns,
            &service,
            &kind,
            &domain,
            index,
            peers,
            per_peer_deadline,
            permission,
        ) {
            Ok(Some(found)) => return Ok(found),
            Ok(None) => {}
            Err(error) => {
                if !permission.load(Ordering::Acquire) || Instant::now() >= deadline {
                    return Err(error);
                }
                crate::wlog!("[carplay-control] deferring DNS-SD service '{service}': {error}");
                let item = (service, kind, domain, index);
                if browse_result.borrow().seen.contains(&item) && !deferred.contains(&item) {
                    deferred.push_back(item);
                }
            }
        }
    }
}

fn resolve_peer(
    dns: &DnsSd,
    service: &str,
    kind: &str,
    domain: &str,
    interface: u32,
    peers: &[String],
    deadline: Instant,
    permission: &AtomicBool,
) -> Result<Option<(String, Controller)>, String> {
    let result = RefCell::new(ResolveResult {
        expected: peers.to_vec(),
        ..ResolveResult::default()
    });
    let mut reference = std::ptr::null_mut();
    let service = CString::new(service).map_err(|_| "invalid service")?;
    let kind = CString::new(kind).map_err(|_| "invalid service type")?;
    let domain = CString::new(domain).map_err(|_| "invalid domain")?;
    let code = unsafe {
        (dns.resolve)(
            &mut reference,
            0,
            interface,
            service.as_ptr(),
            kind.as_ptr(),
            domain.as_ptr(),
            resolve_callback,
            &result as *const _ as *mut c_void,
        )
    };
    if code != 0 {
        return Err(format!("DNSServiceResolve failed: {code}"));
    }
    let resolved = ServiceRef {
        value: reference,
        dns,
    };
    if !dns.wait_until(resolved.value, deadline, permission, || {
        result.borrow().done
    })? {
        return Err("CarPlay DNS-SD resolve timed out".into());
    }
    let result = result.into_inner();
    if result.error != 0 {
        return Err(format!("DNS-SD resolve error: {}", result.error));
    }
    let Some((matched_key, host, port, index)) = result.hit else {
        return Ok(None);
    };
    if index != interface || port == 0 {
        return Ok(None);
    }
    drop(resolved);
    let result = RefCell::new(AddressResult {
        interface,
        port,
        ..AddressResult::default()
    });
    let mut reference = std::ptr::null_mut();
    let hostname = CString::new(host.clone()).map_err(|_| "invalid host")?;
    // On uap0 (10.173.189.0/24), QNX 6.5 Rust TcpStream::connect_timeout fails
    // with EAFNOSUPPORT (os error 247) when mDNSResponder delivers an IPv6 AAAA
    // record ahead of the IPv4 A record. Query IPv4 only on uap0; keep
    // dual-stack for native-api-lab (ecm0 link-local IPv6).
    const K_DNS_SERVICE_PROTOCOL_IPV4: u32 = 1;
    const K_DNS_SERVICE_PROTOCOL_BOTH: u32 = 3;
    let protocol = if cfg!(feature = "native-api-lab") {
        K_DNS_SERVICE_PROTOCOL_BOTH
    } else {
        K_DNS_SERVICE_PROTOCOL_IPV4
    };
    let code = unsafe {
        (dns.get_addr)(
            &mut reference,
            0,
            interface,
            protocol,
            hostname.as_ptr(),
            address_callback,
            &result as *const _ as *mut c_void,
        )
    };
    if code != 0 {
        return Err(format!("DNSServiceGetAddrInfo failed: {code}"));
    }
    let addressed = ServiceRef {
        value: reference,
        dns,
    };
    if !dns.wait_until(addressed.value, deadline, permission, || {
        let r = result.borrow();
        r.hit.is_some() || r.error != 0
    })? {
        return Err("CarPlay DNS-SD address timed out".into());
    }
    let result = result.into_inner();
    if result.error != 0 {
        return Err(format!("DNS-SD address error: {}", result.error));
    }
    let address = result.hit.ok_or("no CarPlay address")?;
    crate::wlog!("[carplay-control] resolved peer={matched_key} addr={address} host={host}");
    Ok(Some((
        matched_key,
        Controller {
            address,
            host_name: host,
        },
    )))
}
