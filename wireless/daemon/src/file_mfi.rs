//! File-backed MFi identity for head units without the USB-hub coprocessor.
//!
//! Loads a DER certificate (X.509 or PKCS#7) and a DER PKCS#8 private key
//! (RSA-1024 or EC P-256) from `CP_MFI_CERT_FILE`/`CP_MFI_KEY_FILE`. When
//! both variables are set the daemon never touches the I2C chip; when
//! neither is set the caller keeps the hardware path. Any load, match or
//! sign failure is fail-closed and names the cause without key material.
//!
//! All Unix targets (QNX production and Linux/macOS host tests) share the
//! single `qnx_filemfi.c` shim, which resolves `libcrypto` via `dlopen`.

use crate::control::AuthProvider;
use std::io::Read;
use std::sync::Arc;

pub const CERT_ENV: &str = "CP_MFI_CERT_FILE";
pub const KEY_ENV: &str = "CP_MFI_KEY_FILE";
const MAX_CERTIFICATE: usize = 1280;
const MAX_KEY: usize = 2048;
const RSA_DIGEST: usize = 20;
const RSA_SIGNATURE: usize = 128;
const EC_DIGEST: usize = 32;
const EC_SIGNATURE: usize = 64;

fn wipe_bytes(bytes: &mut [u8]) {
    for byte in bytes.iter_mut() {
        // SAFETY: `byte` is a valid mutable reference to an initialized u8.
        unsafe { std::ptr::write_volatile(byte, 0) };
    }
    std::sync::atomic::compiler_fence(std::sync::atomic::Ordering::SeqCst);
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum KeyType {
    Rsa,
    EcP256,
}

impl KeyType {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Rsa => "rsa",
            Self::EcP256 => "ec-p256",
        }
    }
}

struct FileMfiInner {
    certificate: Vec<u8>,
    key_der: Vec<u8>,
    key_type: KeyType,
}

impl Drop for FileMfiInner {
    fn drop(&mut self) {
        wipe_bytes(&mut self.key_der);
    }
}

#[derive(Clone)]
pub struct FileMfi {
    inner: Arc<FileMfiInner>,
}

impl std::fmt::Debug for FileMfi {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("FileMfi")
            .field("key_type", &self.inner.key_type)
            .field("certificate_len", &self.inner.certificate.len())
            .field("key_len", &self.inner.key_der.len())
            .finish()
    }
}

impl FileMfi {
    /// True when either file variable is set; `from_env` then requires both.
    pub fn env_configured() -> bool {
        Self::env_present(CERT_ENV) || Self::env_present(KEY_ENV)
    }

    fn env_present(name: &str) -> bool {
        std::env::var(name).is_ok_and(|value| !value.is_empty())
    }

    pub fn from_env() -> Result<Self, String> {
        Self::from_lookup(&|name| std::env::var(name).ok())
    }

    fn from_lookup(get: &impl Fn(&str) -> Option<String>) -> Result<Self, String> {
        let cert = get(CERT_ENV).filter(|value| !value.is_empty());
        let key = get(KEY_ENV).filter(|value| !value.is_empty());
        match (cert, key) {
            (Some(cert), Some(key)) => Self::from_files(&cert, &key),
            (None, None) => Err("file MFi not configured".into()),
            _ => Err(format!("{CERT_ENV} and {KEY_ENV} must be set together")),
        }
    }

    pub fn from_files(cert_path: &str, key_path: &str) -> Result<Self, String> {
        let certificate = read_bounded(cert_path, MAX_CERTIFICATE, "certificate")?;
        let mut key_der = read_bounded(key_path, MAX_KEY, "private key")?;
        let result = Self::from_bytes(&certificate, &key_der);
        wipe_bytes(&mut key_der);
        result
    }

    pub fn from_bytes(certificate: &[u8], key_der: &[u8]) -> Result<Self, String> {
        if certificate.is_empty() || certificate.len() > MAX_CERTIFICATE {
            return Err("invalid MFi certificate size".into());
        }
        if key_der.is_empty() || key_der.len() > MAX_KEY {
            return Err("invalid MFi private key size".into());
        }
        if !der_is_exact_sequence(certificate) {
            return Err("MFi certificate is not exact DER".into());
        }
        #[cfg(unix)]
        {
            let key_type = native::validate_and_type(certificate, key_der)?;
            Ok(Self {
                inner: Arc::new(FileMfiInner {
                    certificate: certificate.to_vec(),
                    key_der: key_der.to_vec(),
                    key_type,
                }),
            })
        }
        #[cfg(not(unix))]
        {
            let _ = (certificate, key_der);
            Err("file MFi requires a Unix target".into())
        }
    }

    pub fn key_type(&self) -> KeyType {
        self.inner.key_type
    }

    pub fn certificate_len(&self) -> usize {
        self.inner.certificate.len()
    }

    fn sign_rsa(&mut self, digest: &[u8]) -> Result<Vec<u8>, String> {
        debug_assert_eq!(digest.len(), RSA_DIGEST);
        #[cfg(unix)]
        {
            native::sign_rsa(&self.inner.key_der, digest)
        }
        #[cfg(not(unix))]
        {
            let _ = digest;
            Err("file MFi requires a Unix target".into())
        }
    }

    fn sign_ecdsa(&mut self, digest: &[u8]) -> Result<Vec<u8>, String> {
        debug_assert_eq!(digest.len(), EC_DIGEST);
        #[cfg(unix)]
        {
            native::sign_ecdsa(&self.inner.key_der, digest)
        }
        #[cfg(not(unix))]
        {
            let _ = digest;
            Err("file MFi requires a Unix target".into())
        }
    }
}

impl AuthProvider for FileMfi {
    fn certificate(&mut self) -> Result<Vec<u8>, String> {
        Ok(self.inner.certificate.clone())
    }

    fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
        match (self.inner.key_type, challenge.len()) {
            (KeyType::Rsa, RSA_DIGEST) => self.sign_rsa(challenge),
            (KeyType::EcP256, EC_DIGEST) => self.sign_ecdsa(challenge),
            _ => Err(format!(
                "file MFi {} rejects {}-byte challenge",
                self.inner.key_type.as_str(),
                challenge.len()
            )),
        }
    }
}

fn read_bounded(path: &str, cap: usize, kind: &str) -> Result<Vec<u8>, String> {
    let file =
        std::fs::File::open(path).map_err(|e| format!("cannot read MFi {kind} {path}: {e}"))?;
    let meta = file
        .metadata()
        .map_err(|e| format!("cannot stat MFi {kind} {path}: {e}"))?;
    if !meta.is_file() || meta.len() == 0 || meta.len() > cap as u64 {
        return Err(format!("invalid MFi {kind} size in {path}"));
    }
    let mut bytes = Vec::with_capacity(meta.len() as usize);
    file.take((cap + 1) as u64)
        .read_to_end(&mut bytes)
        .map_err(|e| format!("cannot read MFi {kind} {path}: {e}"))?;
    if bytes.is_empty() || bytes.len() > cap {
        wipe_bytes(&mut bytes);
        return Err(format!("invalid MFi {kind} size in {path}"));
    }
    Ok(bytes)
}

/// The outer tag must be one SEQUENCE whose length covers the file exactly.
pub fn der_is_exact_sequence(bytes: &[u8]) -> bool {
    match der_child(bytes, 0x30) {
        Some((body, consumed)) => consumed == bytes.len() && !body.is_empty(),
        None => false,
    }
}

/// Parse one TLV at the front of `bytes`; returns body and total consumed.
fn der_child(bytes: &[u8], tag: u8) -> Option<(&[u8], usize)> {
    if bytes.first() != Some(&tag) || bytes.len() < 2 {
        return None;
    }
    let (length, header) = der_length(&bytes[1..])?;
    // A 4-octet length can wrap a 32-bit usize on the QNX target.
    let total = (1 + header).checked_add(length)?;
    if bytes.len() < total {
        return None;
    }
    Some((&bytes[1 + header..total], total))
}

fn der_length(bytes: &[u8]) -> Option<(usize, usize)> {
    let first = *bytes.first()?;
    if first & 0x80 == 0 {
        return Some((first as usize, 1));
    }
    let octets = (first & 0x7f) as usize;
    if octets == 0 || octets > 4 || bytes.len() < 1 + octets {
        return None;
    }
    // X.690 §10.1: long-form DER lengths must use the fewest octets.
    if bytes[1] == 0 {
        return None;
    }
    let mut length = 0usize;
    for byte in &bytes[1..1 + octets] {
        length = (length << 8) | *byte as usize;
    }
    if length < 128 {
        return None;
    }
    Some((length, 1 + octets))
}

#[cfg(unix)]
mod native {
    use super::{EC_DIGEST, EC_SIGNATURE, KeyType, RSA_DIGEST, RSA_SIGNATURE};

    unsafe extern "C" {
        fn mhi2q_filemfi_key_type(key: *const u8, key_len: u32) -> i32;
        fn mhi2q_filemfi_match(
            cert: *const u8,
            cert_len: u32,
            key: *const u8,
            key_len: u32,
        ) -> i32;
        fn mhi2q_filemfi_sign_rsa(
            key: *const u8,
            key_len: u32,
            digest: *const u8,
            sig: *mut u8,
            sig_len: *mut u32,
        ) -> i32;
        fn mhi2q_filemfi_sign_ecdsa_raw(
            key: *const u8,
            key_len: u32,
            digest: *const u8,
            sig: *mut u8,
        ) -> i32;
    }

    pub fn validate_and_type(certificate: &[u8], key_der: &[u8]) -> Result<KeyType, String> {
        // SAFETY: slices are valid for their lengths for each call; the shim
        // copies what it needs under its own lock and writes only the outputs.
        let key_type = match unsafe { mhi2q_filemfi_key_type(key_der.as_ptr(), key_der.len() as u32) }
        {
            1 => KeyType::Rsa,
            2 => KeyType::EcP256,
            _ => return Err("MFi private key is not PKCS#8 RSA-1024 or EC P-256".into()),
        };
        let matched = unsafe {
            mhi2q_filemfi_match(
                certificate.as_ptr(),
                certificate.len() as u32,
                key_der.as_ptr(),
                key_der.len() as u32,
            )
        };
        if matched != 1 {
            return Err("MFi certificate and private key do not match".into());
        }
        // A sign smoke test at load fails fast when libcrypto lacks the needed
        // algorithm instead of at the first phone challenge.
        let digest = vec![0x5a; digest_len(key_type)];
        let _ = match key_type {
            KeyType::Rsa => sign_rsa(key_der, &digest)?,
            KeyType::EcP256 => sign_ecdsa(key_der, &digest)?,
        };
        Ok(key_type)
    }

    fn digest_len(key_type: KeyType) -> usize {
        match key_type {
            KeyType::Rsa => RSA_DIGEST,
            KeyType::EcP256 => EC_DIGEST,
        }
    }

    pub fn sign_rsa(key_der: &[u8], digest: &[u8]) -> Result<Vec<u8>, String> {
        let mut sig = vec![0u8; RSA_SIGNATURE];
        let mut sig_len = 0u32;
        // SAFETY: digest and key are valid reads; sig has RSA_SIGNATURE bytes.
        let rc = unsafe {
            mhi2q_filemfi_sign_rsa(
                key_der.as_ptr(),
                key_der.len() as u32,
                digest.as_ptr(),
                sig.as_mut_ptr(),
                &mut sig_len,
            )
        };
        if rc != 0 || sig_len as usize != RSA_SIGNATURE {
            return Err("file MFi RSA sign failed".into());
        }
        Ok(sig)
    }

    pub fn sign_ecdsa(key_der: &[u8], digest: &[u8]) -> Result<Vec<u8>, String> {
        let mut sig = vec![0u8; EC_SIGNATURE];
        // SAFETY: digest and key are valid reads; sig has EC_SIGNATURE bytes.
        let rc = unsafe {
            mhi2q_filemfi_sign_ecdsa_raw(
                key_der.as_ptr(),
                key_der.len() as u32,
                digest.as_ptr(),
                sig.as_mut_ptr(),
            )
        };
        if rc != 0 {
            return Err("file MFi ECDSA sign failed".into());
        }
        Ok(sig)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn der_exact_sequence() {
        assert!(der_is_exact_sequence(&[0x30, 0x03, 0x02, 0x01, 0x00]));
        assert!(!der_is_exact_sequence(&[0x30, 0x03, 0x02, 0x01, 0x00, 0x00]));
        assert!(!der_is_exact_sequence(&[0x31, 0x03, 0x02, 0x01, 0x00]));
        assert!(!der_is_exact_sequence(&[0x30, 0x05, 0x02, 0x01, 0x00]));
        assert!(!der_is_exact_sequence(&[]));
    }

    #[test]
    fn der_rejects_lengths_past_input() {
        // Maximal 4-octet lengths must fail cleanly, never wrap or panic.
        let huge = [0x30, 0x84, 0xff, 0xff, 0xff, 0xff, 0x02, 0x01, 0x00];
        assert!(der_child(&huge, 0x30).is_none());
        assert!(!der_is_exact_sequence(&huge));
        // Non-canonical multi-octet length with leading zero (X.690 §10.1).
        let mut noncanon = vec![0x30, 0x82, 0x00, 0x80];
        noncanon.resize(4 + 0x80, 0);
        assert!(der_child(&noncanon, 0x30).is_none());
    }

    #[test]
    fn lookup_requires_both_files() {
        let none = |_: &str| None;
        assert!(FileMfi::from_lookup(&none).is_err());
        let cert_only = |name: &str| (name == CERT_ENV).then(|| "/tmp/c".to_string());
        assert!(FileMfi::from_lookup(&cert_only).is_err());
        let key_only = |name: &str| (name == KEY_ENV).then(|| "/tmp/k".to_string());
        assert!(FileMfi::from_lookup(&key_only).is_err());
    }
}
