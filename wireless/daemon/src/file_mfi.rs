//! File-backed MFi identity for head units without the USB-hub coprocessor.
//!
//! Loads a DER certificate (X.509 or PKCS#7) and a DER PKCS#8 private key
//! (RSA-1024 or EC P-256) from `CP_MFI_CERT_FILE`/`CP_MFI_KEY_FILE`. When
//! both variables are set the daemon never touches the I2C chip; when
//! neither is set the caller keeps the hardware path. Any load, match or
//! sign failure is fail-closed and names the cause without key material.
//!
//! Signing backends: QNX calls `qnx_filemfi.c` against factory libcrypto;
//! unix hosts shell the local OpenSSL CLI so tests exercise the same
//! operations. Other targets cannot construct this provider.

use crate::control::AuthProvider;
use std::io::Read;
use std::sync::Arc;
#[cfg(all(unix, not(target_os = "nto")))]
use std::sync::Mutex;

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
    #[cfg(all(unix, not(target_os = "nto")))]
    signer: Mutex<host::HostSigner>,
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
        let key_type = detect_key_type(key_der)?;
        #[cfg(target_os = "nto")]
        {
            nto::validate(certificate, key_der, key_type)?;
            Ok(Self {
                inner: Arc::new(FileMfiInner {
                    certificate: certificate.to_vec(),
                    key_der: key_der.to_vec(),
                    key_type,
                }),
            })
        }
        #[cfg(all(unix, not(target_os = "nto")))]
        {
            let signer = host::HostSigner::validate(key_der, certificate, key_type)?;
            Ok(Self {
                inner: Arc::new(FileMfiInner {
                    certificate: certificate.to_vec(),
                    key_der: key_der.to_vec(),
                    key_type,
                    signer: Mutex::new(signer),
                }),
            })
        }
        #[cfg(not(unix))]
        {
            let _ = (certificate, key_der, key_type);
            Err("file MFi needs QNX or a unix host".into())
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
        #[cfg(target_os = "nto")]
        {
            nto::sign_rsa(&self.inner.key_der, digest)
        }
        #[cfg(all(unix, not(target_os = "nto")))]
        {
            let signer = self
                .inner
                .signer
                .lock()
                .map_err(|_| "file MFi signer lock poisoned".to_string())?;
            signer.sign_rsa(digest)
        }
        #[cfg(not(unix))]
        {
            let _ = digest;
            Err("file MFi needs QNX or a unix host".into())
        }
    }

    fn sign_ecdsa(&mut self, digest: &[u8]) -> Result<Vec<u8>, String> {
        debug_assert_eq!(digest.len(), EC_DIGEST);
        #[cfg(target_os = "nto")]
        {
            nto::sign_ecdsa(&self.inner.key_der, digest)
        }
        #[cfg(all(unix, not(target_os = "nto")))]
        {
            let signer = self
                .inner
                .signer
                .lock()
                .map_err(|_| "file MFi signer lock poisoned".to_string())?;
            signer.sign_ecdsa(digest)
        }
        #[cfg(not(unix))]
        {
            let _ = digest;
            Err("file MFi needs QNX or a unix host".into())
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

const OID_RSA_ENCRYPTION: [u8; 9] = [0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01];
const OID_EC_PUBLIC_KEY: [u8; 7] = [0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01];
const OID_PRIME256V1: [u8; 8] = [0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07];

/// PKCS#8 algorithm dispatch: RSA by OID, EC only with explicit P-256 params.
/// The crypto backend re-parses the key, so this is dispatch, not trust.
fn detect_key_type(key_der: &[u8]) -> Result<KeyType, String> {
    let err = || "MFi private key is not PKCS#8 RSA or EC P-256".to_string();
    let (outer, consumed) = der_child(key_der, 0x30).ok_or_else(err)?;
    if consumed != key_der.len() {
        return Err(err());
    }
    let (_, used) = der_child(outer, 0x02).ok_or_else(err)?;
    let rest = &outer[used..];
    let (algorithm, _) = der_child(rest, 0x30).ok_or_else(err)?;
    let (oid, used) = der_child(algorithm, 0x06).ok_or_else(err)?;
    if oid == OID_RSA_ENCRYPTION {
        return Ok(KeyType::Rsa);
    }
    if oid != OID_EC_PUBLIC_KEY {
        return Err(err());
    }
    let (curve, _) = der_child(&algorithm[used..], 0x06).ok_or_else(err)?;
    if curve == OID_PRIME256V1 {
        Ok(KeyType::EcP256)
    } else {
        Err(err())
    }
}

#[cfg(target_os = "nto")]
mod nto {
    use super::{EC_DIGEST, EC_SIGNATURE, RSA_DIGEST, RSA_SIGNATURE, KeyType};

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

    pub fn validate(certificate: &[u8], key_der: &[u8], key_type: KeyType) -> Result<(), String> {
        // SAFETY: slices are valid for their lengths for each call; the shim
        // copies what it needs under its own lock and writes only the outputs.
        let reported = unsafe { mhi2q_filemfi_key_type(key_der.as_ptr(), key_der.len() as u32) };
        let expected = match key_type {
            KeyType::Rsa => 1,
            KeyType::EcP256 => 2,
        };
        if reported != expected {
            return Err("MFi private key rejected by crypto backend".into());
        }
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
        // A sign smoke test at load fails fast when the factory libcrypto
        // lacks the needed algorithm instead of at the first phone challenge.
        let digest = vec![0x5a; digest_len(key_type)];
        let _ = match key_type {
            KeyType::Rsa => sign_rsa(key_der, &digest)?,
            KeyType::EcP256 => sign_ecdsa(key_der, &digest)?,
        };
        Ok(())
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

#[cfg(all(unix, not(target_os = "nto")))]
mod host {
    //! Host signing through the local OpenSSL CLI. Test vehicle only: the
    //! production host binary keeps `UnavailableAuth`; QNX uses libcrypto.
    use super::{EC_DIGEST, EC_SIGNATURE, RSA_DIGEST, RSA_SIGNATURE, KeyType};
    use std::ffi::{OsStr, OsString};
    use std::fs::{self, DirBuilder, OpenOptions};
    use std::io::{Read, Write};
    use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
    use std::path::PathBuf;
    use std::process::{Command, Stdio};
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::time::{Duration, Instant};

    const MAX_OUTPUT: usize = 16 * 1024;
    const PROCESS_LIMIT: Duration = Duration::from_secs(5);
    static NEXT_DIRECTORY: AtomicU64 = AtomicU64::new(1);

    pub struct HostSigner {
        scratch: PathBuf,
        openssl: OsString,
        key_type: KeyType,
    }

    impl HostSigner {
        pub fn validate(
            key_der: &[u8],
            certificate: &[u8],
            key_type: KeyType,
        ) -> Result<Self, String> {
            Self::validate_with_openssl(key_der, certificate, key_type, OsStr::new("openssl"))
        }

        fn validate_with_openssl(
            key_der: &[u8],
            certificate: &[u8],
            key_type: KeyType,
            executable: &OsStr,
        ) -> Result<Self, String> {
            let me = Self {
                scratch: create_scratch()?,
                openssl: executable.to_owned(),
                key_type,
            };
            me.write("key.der", key_der)?;
            me.write("certificate.der", certificate)?;
            if !me.keys_match()? {
                return Err("MFi certificate and private key do not match".into());
            }
            // Sign smoke test at load, verified against the certificate key.
            let digest = vec![0x5a; me.digest_len()];
            let native = me.sign_prehashed(&digest)?;
            let wire = if key_type == KeyType::EcP256 {
                super::der_to_raw(&native)?
            } else {
                native
            };
            let expected = if key_type == KeyType::EcP256 {
                EC_SIGNATURE
            } else {
                RSA_SIGNATURE
            };
            if wire.len() != expected || !me.verify(&digest, &wire)? {
                return Err("file MFi sign smoke test failed".into());
            }
            Ok(me)
        }

        fn digest_len(&self) -> usize {
            match self.key_type {
                KeyType::Rsa => RSA_DIGEST,
                KeyType::EcP256 => EC_DIGEST,
            }
        }

        fn digest_option(&self) -> &'static str {
            match self.key_type {
                KeyType::Rsa => "digest:sha1",
                KeyType::EcP256 => "digest:sha256",
            }
        }

        pub fn sign_rsa(&self, digest: &[u8]) -> Result<Vec<u8>, String> {
            debug_assert_eq!(self.key_type, KeyType::Rsa);
            let signature = self.sign_prehashed(digest)?;
            if signature.len() != RSA_SIGNATURE {
                return Err("invalid file MFi RSA signature length".into());
            }
            Ok(signature)
        }

        pub fn sign_ecdsa(&self, digest: &[u8]) -> Result<Vec<u8>, String> {
            debug_assert_eq!(self.key_type, KeyType::EcP256);
            let der = self.sign_prehashed(digest)?;
            let raw = super::der_to_raw(&der)?;
            if raw.len() != EC_SIGNATURE {
                return Err("invalid file MFi ECDSA signature length".into());
            }
            Ok(raw)
        }

        fn sign_prehashed(&self, digest: &[u8]) -> Result<Vec<u8>, String> {
            self.write("digest.bin", digest)?;
            self.checked(&[
                "pkeyutl",
                "-sign",
                "-inkey",
                "key.der",
                "-keyform",
                "DER",
                "-in",
                "digest.bin",
                "-pkeyopt",
                self.digest_option(),
            ])
        }

        /// `signature` is wire format: raw 128-byte RSA or raw 64-byte ECDSA.
        fn verify(&self, digest: &[u8], signature: &[u8]) -> Result<bool, String> {
            self.write("digest.bin", digest)?;
            let wire: Vec<u8>;
            let proof = if self.key_type == KeyType::EcP256 {
                wire = super::raw_to_der(signature)?;
                wire.as_slice()
            } else {
                signature
            };
            self.write("signature.bin", proof)?;
            let (success, _) = self.run(&[
                "pkeyutl",
                "-verify",
                "-pubin",
                "-inkey",
                "public.pem",
                "-sigfile",
                "signature.bin",
                "-in",
                "digest.bin",
                "-pkeyopt",
                self.digest_option(),
            ])?;
            Ok(success)
        }

        /// Compare the key's public half with the certificate's. Writes the
        /// key public key to `public.pem` for later smoke verification.
        fn keys_match(&self) -> Result<bool, String> {
            let key_public = self.checked(&[
                "pkey",
                "-inform",
                "DER",
                "-in",
                "key.der",
                "-pubout",
                "-outform",
                "PEM",
            ])?;
            self.write("public.pem", &key_public)?;
            let cert_public = self.cert_public()?;
            Ok(key_public == cert_public)
        }

        /// Public key of the first certificate, from X.509 DER or PKCS#7 DER.
        fn cert_public(&self) -> Result<Vec<u8>, String> {
            let direct = self.run(&[
                "x509",
                "-inform",
                "DER",
                "-in",
                "certificate.der",
                "-pubkey",
                "-noout",
            ])?;
            if direct.0 {
                return Ok(direct.1);
            }
            self.checked(&[
                "pkcs7",
                "-inform",
                "DER",
                "-in",
                "certificate.der",
                "-print_certs",
                "-out",
                "certificates.pem",
            ])?;
            self.checked(&["x509", "-in", "certificates.pem", "-pubkey", "-noout"])
        }

        fn write(&self, name: &str, bytes: &[u8]) -> Result<(), String> {
            let mut file = OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .mode(0o600)
                .open(self.scratch.join(name))
                .map_err(|_| "cannot create file MFi input")?;
            file.write_all(bytes)
                .map_err(|_| "cannot write file MFi input".into())
        }

        fn checked(&self, args: &[&str]) -> Result<Vec<u8>, String> {
            let (success, bytes) = self.run(args)?;
            if success {
                Ok(bytes)
            } else {
                Err(format!("file MFi openssl {} failed", args[0]))
            }
        }

        fn run(&self, args: &[&str]) -> Result<(bool, Vec<u8>), String> {
            let mut child = Command::new(&self.openssl)
                .args(args)
                .current_dir(&self.scratch)
                .env("OPENSSL_CONF", "/dev/null")
                .stdin(Stdio::null())
                .stdout(Stdio::piped())
                .stderr(Stdio::null())
                .spawn()
                .map_err(|_| "cannot start file MFi openssl")?;
            let stdout = child.stdout.take().ok_or("missing openssl pipe")?;
            let reader = std::thread::Builder::new()
                .spawn(move || {
                    let mut bytes = Vec::new();
                    stdout
                        .take((MAX_OUTPUT + 1) as u64)
                        .read_to_end(&mut bytes)
                        .map(|_| bytes)
                })
                .map_err(|_| "cannot start openssl output reader")?;
            let deadline = Instant::now() + PROCESS_LIMIT;
            let status = loop {
                match child.try_wait() {
                    Ok(Some(status)) => break Ok(status.success()),
                    Ok(None) if Instant::now() < deadline => {
                        std::thread::sleep(Duration::from_millis(5))
                    }
                    _ => {
                        let _ = child.kill();
                        let _ = child.wait();
                        break Err("file MFi openssl failed or timed out".to_owned());
                    }
                }
            };
            let bytes = reader
                .join()
                .map_err(|_| "openssl output reader failed")?
                .map_err(|_| "cannot read openssl output")?;
            if bytes.len() > MAX_OUTPUT {
                return Err("openssl output exceeds bound".into());
            }
            status.map(|ok| (ok, bytes))
        }
    }

    impl Drop for HostSigner {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.scratch);
        }
    }

    fn create_scratch() -> Result<PathBuf, String> {
        for _ in 0..32 {
            let id = NEXT_DIRECTORY.fetch_add(1, Ordering::Relaxed);
            let path =
                std::env::temp_dir().join(format!("mhi2q-file-mfi-{}-{id}", std::process::id()));
            match DirBuilder::new().mode(0o700).create(&path) {
                Ok(()) => return Ok(path),
                Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(_) => return Err("cannot create private file MFi directory".into()),
            }
        }
        Err("cannot allocate file MFi directory".into())
    }
}

/// Strict P-256 ECDSA DER to raw r||s wire bytes. The host CLI backend
/// needs it; QNX converts inside the C shim. Both reject non-minimal,
/// negative and zero scalars.
#[cfg(all(unix, not(target_os = "nto")))]
pub fn der_to_raw(der: &[u8]) -> Result<Vec<u8>, String> {
    if !(8..=72).contains(&der.len()) || der[0] != 0x30 || der[1] as usize + 2 != der.len() {
        return Err("invalid file MFi ECDSA sequence".into());
    }
    let mut raw = vec![0u8; EC_SIGNATURE];
    let mut at = 2;
    for part in 0..2 {
        if at + 2 > der.len() || der[at] != 2 {
            return Err("invalid ECDSA integer tag".into());
        }
        let n = der[at + 1] as usize;
        at += 2;
        if n == 0 || n > 33 || at + n > der.len() {
            return Err("invalid ECDSA integer length".into());
        }
        let mut value = &der[at..at + n];
        at += n;
        if value[0] == 0 {
            if value.len() < 2 || value[1] & 0x80 == 0 {
                return Err("noncanonical ECDSA integer".into());
            }
            value = &value[1..];
        } else if value[0] & 0x80 != 0 {
            return Err("negative ECDSA integer".into());
        }
        if value.len() > 32 || value.iter().all(|b| *b == 0) {
            return Err("invalid ECDSA scalar".into());
        }
        raw[(part + 1) * 32 - value.len()..(part + 1) * 32].copy_from_slice(value);
    }
    if at != der.len() {
        return Err("trailing ECDSA signature bytes".into());
    }
    Ok(raw)
}

/// Strict raw r||s to DER, the inverse of [`der_to_raw`].
#[cfg(all(unix, not(target_os = "nto")))]
pub fn raw_to_der(raw: &[u8]) -> Result<Vec<u8>, String> {
    if raw.len() != EC_SIGNATURE {
        return Err("file MFi ECDSA signature must be 64 bytes".into());
    }
    let mut body = Vec::new();
    for value in [&raw[..32], &raw[32..]] {
        let start = value
            .iter()
            .position(|b| *b != 0)
            .ok_or("zero ECDSA scalar")?;
        let value = &value[start..];
        let pad = value[0] & 0x80 != 0;
        body.extend_from_slice(&[2, (value.len() + usize::from(pad)) as u8]);
        if pad {
            body.push(0);
        }
        body.extend_from_slice(value);
    }
    let mut der = vec![0x30, body.len() as u8];
    der.extend_from_slice(&body);
    Ok(der)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pkcs8_shell(algorithm: &[u8]) -> Vec<u8> {
        let mut outer = vec![0x02, 0x01, 0x00, 0x30, algorithm.len() as u8];
        outer.extend_from_slice(algorithm);
        outer.extend_from_slice(&[0x04, 0x01, 0x00]);
        let mut key = vec![0x30, outer.len() as u8];
        key.extend_from_slice(&outer);
        key
    }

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
        assert!(detect_key_type(&huge).is_err());
        let nested = [0x30, 0x06, 0x02, 0x84, 0xff, 0xff, 0xff, 0xfa];
        assert!(detect_key_type(&nested).is_err());
        // Non-canonical multi-octet length with leading zero (X.690 §10.1).
        let mut noncanon = vec![0x30, 0x82, 0x00, 0x80];
        noncanon.resize(4 + 0x80, 0);
        assert!(der_child(&noncanon, 0x30).is_none());
        // Trailing bytes after PKCS#8 outer SEQUENCE must be rejected.
        let mut rsa_trailing = pkcs8_shell(&[
            0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00,
        ]);
        rsa_trailing.push(0x00);
        assert!(detect_key_type(&rsa_trailing).is_err());
    }

    #[test]
    fn key_type_dispatch_by_oid() {
        let rsa = pkcs8_shell(&[
            0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00,
        ]);
        assert_eq!(detect_key_type(&rsa), Ok(KeyType::Rsa));
        let p256 = pkcs8_shell(&[
            0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48,
            0xce, 0x3d, 0x03, 0x01, 0x07,
        ]);
        assert_eq!(detect_key_type(&p256), Ok(KeyType::EcP256));
        let p384 = pkcs8_shell(&[
            0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01, 0x06, 0x05, 0x2b, 0x81, 0x04,
            0x00, 0x22,
        ]);
        assert!(detect_key_type(&p384).is_err());
        let bare_ec = pkcs8_shell(&[0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01]);
        assert!(detect_key_type(&bare_ec).is_err());
        assert!(detect_key_type(&[]).is_err());
        assert!(detect_key_type(&[0x30, 0x01, 0x00]).is_err());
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

    #[cfg(all(unix, not(target_os = "nto")))]
    #[test]
    fn der_raw_boundaries() {
        let mut raw = [0u8; 64];
        raw[0] = 0x80;
        raw[63] = 1;
        let raw = raw.to_vec();
        let der = raw_to_der(&raw).unwrap();
        assert_eq!(der_to_raw(&der).unwrap(), raw);
        for input in [
            vec![],
            vec![0x30, 0],
            vec![0x30, 6, 2, 1, 0x80, 2, 1, 1],
            vec![0x30, 7, 2, 2, 0, 1, 2, 1, 1],
            vec![0x30, 6, 2, 1, 0, 2, 1, 1],
        ] {
            assert!(der_to_raw(&input).is_err());
        }
        assert!(raw_to_der(&[0u8; 64]).is_err());
        assert!(raw_to_der(&[1u8; 63]).is_err());
    }
}
