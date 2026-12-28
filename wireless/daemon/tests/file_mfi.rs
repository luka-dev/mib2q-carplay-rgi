#![cfg(all(unix, not(target_os = "nto")))]
//! File-backed MFi provider against the pinned DiPlay-shaped fixture and
//! freshly generated RSA material. Independent openssl CLI verification.
use iap2_csm::CsmMessage;
use iap2_csm::messages::authentication::*;
use iap2_csm::messages::identification::*;
use std::path::PathBuf;
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use wireless_daemon::control::{AuthProvider, Config, ControlMachine, Phase};
use wireless_daemon::file_mfi::{FileMfi, KeyType};

fn raw_to_der(raw: &[u8]) -> Result<Vec<u8>, String> {
    if raw.len() != 64 {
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

const KEY_SHA256: &str = "bd50eda2d8dd95a8464440f1aebca7068dcab46a2461ecaf826c7f98f5621a75";
const CERT_SHA256: &str = "634a93dd6c4338080524025411752597ecb828591839cd062a8292fd7e9e844e";
static NEXT_DIR: AtomicU64 = AtomicU64::new(1);

fn fixture_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../../tests/carplay_lab/fixtures/diplay_mfi")
}

fn fixture_bytes(name: &str) -> Vec<u8> {
    std::fs::read(fixture_dir().join(name)).unwrap()
}

fn openssl(args: &[&str], cwd: &std::path::Path) -> Vec<u8> {
    let output = Command::new("openssl")
        .args(args)
        .current_dir(cwd)
        .env("OPENSSL_CONF", "/dev/null")
        .stdin(Stdio::null())
        .output()
        .unwrap();
    assert!(output.status.success(), "openssl {args:?} failed");
    output.stdout
}

fn sha256_hex(path: &std::path::Path) -> String {
    let output = Command::new("openssl")
        .args(["dgst", "-sha256"])
        .arg(path)
        .env("OPENSSL_CONF", "/dev/null")
        .stdin(Stdio::null())
        .output()
        .unwrap();
    assert!(output.status.success());
    let text = String::from_utf8(output.stdout).unwrap();
    text.rsplit('=').next().unwrap().trim().to_string()
}

fn temp_dir() -> PathBuf {
    let id = NEXT_DIR.fetch_add(1, Ordering::Relaxed);
    let path = std::env::temp_dir().join(format!("file-mfi-test-{}-{id}", std::process::id()));
    std::fs::create_dir_all(&path).unwrap();
    path
}

fn write(path: &std::path::Path, bytes: &[u8]) {
    std::fs::write(path, bytes).unwrap();
}

/// OpenSSL 3.0 writes "-outform DER" keys as PKCS#1 or SEC1; ask for PKCS#8 explicitly.
fn pem_to_pkcs8(dir: &std::path::Path, pem: &str, der: &str) {
    openssl(&["pkcs8", "-topk8", "-nocrypt", "-in", pem, "-outform", "DER", "-out", der], dir);
}

fn gen_key(dir: &std::path::Path, algorithm: &str, option: &str, name: &str) {
    let pem = format!("{name}.pem");
    openssl(&["genpkey", "-algorithm", algorithm, "-pkeyopt", option, "-out", &pem], dir);
    pem_to_pkcs8(dir, &pem, name);
}

/// Fresh RSA-1024 key (DER PKCS#8) plus self-signed certificate (DER X.509).
fn gen_rsa_pair(dir: &std::path::Path) -> (PathBuf, PathBuf) {
    openssl(
        &["genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:1024", "-out", "rsa.pem"],
        dir,
    );
    openssl(
        &[
            "req", "-new", "-x509", "-key", "rsa.pem", "-subj", "/CN=file-mfi-test", "-days",
            "1", "-sha256", "-outform", "DER", "-out", "rsa_cert.der",
        ],
        dir,
    );
    pem_to_pkcs8(dir, "rsa.pem", "rsa_key.der");
    (dir.join("rsa_cert.der"), dir.join("rsa_key.der"))
}

fn gen_ec_key(dir: &std::path::Path, name: &str) -> PathBuf {
    gen_key(dir, "EC", "ec_paramgen_curve:P-256", name);
    dir.join(name)
}

fn verify_rsa(dir: &std::path::Path, key_der: &std::path::Path, digest: &[u8], sig: &[u8]) -> bool {
    write(&dir.join("digest.bin"), digest);
    write(&dir.join("sig.bin"), sig);
    openssl(&["pkey", "-inform", "DER", "-in", key_der.to_str().unwrap(), "-pubout", "-out", "pub.pem"], dir);
    let output = Command::new("openssl")
        .args([
            "pkeyutl", "-verify", "-pubin", "-inkey", "pub.pem", "-sigfile", "sig.bin", "-in",
            "digest.bin", "-pkeyopt", "digest:sha1",
        ])
        .current_dir(dir)
        .env("OPENSSL_CONF", "/dev/null")
        .stdin(Stdio::null())
        .output()
        .unwrap();
    output.status.success()
}

fn verify_ecdsa(
    dir: &std::path::Path,
    key_der: &std::path::Path,
    digest: &[u8],
    raw: &[u8],
) -> bool {
    write(&dir.join("digest.bin"), digest);
    write(&dir.join("sig.der"), &raw_to_der(raw).unwrap());
    openssl(&["pkey", "-inform", "DER", "-in", key_der.to_str().unwrap(), "-pubout", "-out", "pub.pem"], dir);
    let output = Command::new("openssl")
        .args([
            "pkeyutl", "-verify", "-pubin", "-inkey", "pub.pem", "-sigfile", "sig.der", "-in",
            "digest.bin", "-pkeyopt", "digest:sha256",
        ])
        .current_dir(dir)
        .env("OPENSSL_CONF", "/dev/null")
        .stdin(Stdio::null())
        .output()
        .unwrap();
    output.status.success()
}

fn config() -> Config {
    Config {
        name: "FILE_MFI_TEST".into(),
        manufacturer: "Test".into(),
        model: "Test".into(),
        serial: "FILE_MFI_TEST_SERIAL".into(),
        firmware: "test".into(),
        hardware: "test".into(),
        bt_mac: [1, 2, 3, 4, 5, 6],
        ssid: "TEST_ONLY_AP".into(),
        passphrase: "file-mfi-test-password".into(),
        channel: 6,
        ip_address: "127.0.0.1".into(),
        airplay_port: 5000,
        device_id: "01:02:03:04:05:06".into(),
        pairing_id: Some("TEST_ONLY_PI".into()),
        source_version: "210.81".into(),
        vehicle_engine: EngineType::Gas,
        language: "en".into(),
        supported_languages: vec!["en".into()],
        vehicle_display_name: "Audi".into(),
        destination_sharing: true,
        maps_display_name: "Audi".into(),
    }
}

#[test]
fn loads_pinned_fixture_and_signs() {
    let dir = fixture_dir();
    assert_eq!(sha256_hex(&dir.join("identity.pk8")), KEY_SHA256);
    assert_eq!(sha256_hex(&dir.join("certificate.p7b")), CERT_SHA256);
    let key_path = dir.join("identity.pk8");
    let cert_bytes = fixture_bytes("certificate.p7b");
    let mut provider = FileMfi::from_files(
        dir.join("certificate.p7b").to_str().unwrap(),
        key_path.to_str().unwrap(),
    )
    .unwrap();
    assert_eq!(provider.key_type(), KeyType::EcP256);
    assert_eq!(provider.certificate().unwrap(), cert_bytes);
    assert_eq!(
        format!("{:?}", provider),
        "FileMfi { key_type: EcP256, certificate_len: 607, key_len: 67 }"
    );
    let work = temp_dir();
    for digest in [vec![0x42; 32], vec![0x00; 32], (0u8..32).collect::<Vec<_>>()] {
        let signature = provider.sign(&digest).unwrap();
        assert_eq!(signature.len(), 64);
        assert!(verify_ecdsa(&work, &key_path, &digest, &signature));
        let mut changed = signature.clone();
        changed[0] ^= 1;
        if changed != signature {
            assert!(!verify_ecdsa(&work, &key_path, &digest, &changed));
        }
    }
    for size in [0, 1, 20, 31, 33, 64] {
        assert!(provider.sign(&vec![0; size]).is_err());
    }
    let mut clone = provider.clone();
    let signature = clone.sign(&[7; 32]).unwrap();
    assert!(verify_ecdsa(&work, &key_path, &[7; 32], &signature));
    std::fs::remove_dir_all(&work).unwrap();
}

#[test]
fn rejects_mismatched_and_broken_pairs() {
    let dir = fixture_dir();
    let cert = dir.join("certificate.p7b").to_str().unwrap().to_string();
    let work = temp_dir();
    let other = gen_ec_key(&work, "other.der");
    let other = other.to_str().unwrap().to_string();
    let error = FileMfi::from_files(&cert, &other).unwrap_err();
    assert!(error.contains("do not match"), "{error}");
    let (rsa_cert, rsa_key) = gen_rsa_pair(&work);
    let rsa_cert = rsa_cert.to_str().unwrap().to_string();
    let rsa_key = rsa_key.to_str().unwrap().to_string();
    let error = FileMfi::from_files(&cert, &rsa_key).unwrap_err();
    assert!(error.contains("do not match"), "{error}");
    let key = dir.join("identity.pk8").to_str().unwrap().to_string();
    let error = FileMfi::from_files(&rsa_cert, &key).unwrap_err();
    assert!(error.contains("do not match"), "{error}");
    gen_key(&work, "RSA", "rsa_keygen_bits:2048", "rsa2048.der");
    assert!(FileMfi::from_files(&rsa_cert, work.join("rsa2048.der").to_str().unwrap()).is_err());
    gen_key(&work, "EC", "ec_paramgen_curve:P-384", "p384.der");
    assert!(FileMfi::from_files(&cert, work.join("p384.der").to_str().unwrap()).is_err());
    assert!(FileMfi::from_files("/no/such/cert.der", &key).is_err());
    assert!(FileMfi::from_files(&cert, "/no/such/key.der").is_err());
    let mut truncated = fixture_bytes("certificate.p7b");
    truncated.truncate(100);
    assert!(FileMfi::from_bytes(&truncated, &fixture_bytes("identity.pk8")).is_err());
    let mut broken = fixture_bytes("identity.pk8");
    broken.truncate(10);
    assert!(FileMfi::from_bytes(&fixture_bytes("certificate.p7b"), &broken).is_err());
    assert!(FileMfi::from_bytes(&[], &[]).is_err());
    std::fs::remove_dir_all(&work).unwrap();
}

#[test]
fn rsa_files_roundtrip() {
    let work = temp_dir();
    let (cert, key) = gen_rsa_pair(&work);
    let mut provider = FileMfi::from_files(cert.to_str().unwrap(), key.to_str().unwrap()).unwrap();
    assert_eq!(provider.key_type(), KeyType::Rsa);
    let digest: Vec<u8> = (0u8..20).collect();
    let signature = provider.sign(&digest).unwrap();
    assert_eq!(signature.len(), 128);
    assert!(verify_rsa(&work, &key, &digest, &signature));
    assert!(provider.sign(&[0; 32]).is_err());
    std::fs::remove_dir_all(&work).unwrap();
}

#[test]
fn control_machine_authenticates_with_file_identity() {
    let dir = fixture_dir();
    let key_path = dir.join("identity.pk8");
    let provider = FileMfi::from_files(
        dir.join("certificate.p7b").to_str().unwrap(),
        key_path.to_str().unwrap(),
    )
    .unwrap();
    let certificate = fixture_bytes("certificate.p7b");
    let mut machine = ControlMachine::new(config(), provider);
    let cert_frame = machine.handle(&RequestAuthenticationCertificate {}.encode()).unwrap().unwrap();
    assert_eq!(AuthenticationCertificate::decode(&cert_frame).unwrap().certificate, certificate);
    let digest = vec![0x42; 32];
    let answer = machine
        .handle(&RequestAuthenticationChallengeResponse { challenge: digest.clone() }.encode())
        .unwrap()
        .unwrap();
    let signature = AuthenticationResponse::decode(&answer).unwrap().response;
    assert_eq!(signature.len(), 64);
    let work = temp_dir();
    assert!(verify_ecdsa(&work, &key_path, &digest, &signature));
    machine.handle(&AuthenticationSucceeded {}.encode()).unwrap();
    machine.handle(&StartIdentification {}.encode()).unwrap();
    machine.handle(&IdentificationAccepted {}.encode()).unwrap();
    assert_eq!(machine.phase(), Phase::Authenticated);
    std::fs::remove_dir_all(&work).unwrap();
}

#[test]
fn cli_check_mfi_validates_and_rejects_pairs() {
    let bin = env!("CARGO_BIN_EXE_wireless-daemon");
    let dir = fixture_dir();
    let cert = dir.join("certificate.p7b");
    let key = dir.join("identity.pk8");
    let ok = Command::new(bin)
        .arg("--check-mfi")
        .env("CP_MFI_CERT_FILE", &cert)
        .env("CP_MFI_KEY_FILE", &key)
        .output()
        .unwrap();
    assert!(ok.status.success(), "stderr: {}", String::from_utf8_lossy(&ok.stderr));
    let stderr = String::from_utf8_lossy(&ok.stderr);
    assert!(stderr.contains("valid ec-p256 identity"), "{stderr}");

    let work = temp_dir();
    let (rsa_cert, rsa_key) = gen_rsa_pair(&work);
    let ok_rsa = Command::new(bin)
        .arg("--check-mfi")
        .env("CP_MFI_CERT_FILE", &rsa_cert)
        .env("CP_MFI_KEY_FILE", &rsa_key)
        .output()
        .unwrap();
    assert!(ok_rsa.status.success());

    let mismatch = Command::new(bin)
        .arg("--check-mfi")
        .env("CP_MFI_CERT_FILE", &cert)
        .env("CP_MFI_KEY_FILE", &rsa_key)
        .output()
        .unwrap();
    assert!(!mismatch.status.success());

    let partial = Command::new(bin)
        .arg("--check-mfi")
        .env("CP_MFI_CERT_FILE", &cert)
        .env_remove("CP_MFI_KEY_FILE")
        .output()
        .unwrap();
    assert!(!partial.status.success());
    std::fs::remove_dir_all(&work).unwrap();
}
