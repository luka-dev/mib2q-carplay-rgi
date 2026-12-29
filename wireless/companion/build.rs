//! Compiles the daemon's child-process capture: Rust's own `Command` does not know QNX 6.5's spawn().

use std::path::Path;
use std::process::Command;

const SOURCE: &str = "../daemon/src/qnx_process.c";

fn run(command: &mut Command) {
    assert!(command.status().expect("run C toolchain").success(), "failed: {command:?}");
}

fn main() {
    println!("cargo:rerun-if-changed={SOURCE}");
    println!("cargo:rerun-if-env-changed=CC");
    println!("cargo:rerun-if-env-changed=AR");
    let qnx = std::env::var("CARGO_CFG_TARGET_OS").is_ok_and(|os| os == "nto");
    let tool = |variable: &str, name: &str| {
        std::env::var(variable).unwrap_or_else(|_| {
            if qnx { format!("arm-unknown-nto-qnx6.5.0eabi-{name}") } else { name.into() }
        })
    };
    let out = std::env::var("OUT_DIR").expect("OUT_DIR");
    let object = Path::new(&out).join("qnx_process.o");
    let archive = Path::new(&out).join("libcompanion_process.a");
    // A report is bounded by the script's own limits; this only stops one that hangs.
    run(Command::new(tool("CC", "gcc"))
        .args(["-std=c11", "-D_DEFAULT_SOURCE", "-DMHI2Q_CAPTURE_TIMEOUT_MS=600000"])
        .args(["-O2", "-fPIC", "-Wall", "-Wextra", "-Werror", "-c", SOURCE, "-o"])
        .arg(&object));
    run(Command::new(tool("AR", "ar")).arg("crs").arg(&archive).arg(&object));
    println!("cargo:rustc-link-search=native={out}");
    println!("cargo:rustc-link-lib=static=companion_process");
}
