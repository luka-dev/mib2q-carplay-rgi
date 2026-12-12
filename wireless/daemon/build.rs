use std::path::Path;
use std::process::Command;

fn compile_static_lib(
    output: &Path,
    compiler: &str,
    archiver: &str,
    sources: &[&str],
    lib_name: &str,
) {
    let archive = output.join(format!("lib{lib_name}.a"));
    let mut objects = Vec::new();
    for source in sources {
        let object = output.join(format!("{}.o", source.replace(['/', '.'], "_")));
        let mut command = Command::new(compiler);
        command
            .args(["-std=c11", "-D_DEFAULT_SOURCE", "-O2", "-fPIC", "-c", source, "-o"])
            .arg(&object);
        if *source == "probes/software_mfi_verify_qemu.c" || *source == "src/qnx_filemfi.c" {
            command.args(["-Wall", "-Wextra", "-Werror"]);
        }
        let compile = command.status().expect("run C compiler");
        assert!(compile.success(), "C shim compilation failed: {source}");
        objects.push(object);
        println!("cargo:rerun-if-changed={source}");
    }
    let archive_status = Command::new(archiver)
        .arg("crs")
        .arg(&archive)
        .args(&objects)
        .status()
        .expect("run archiver");
    assert!(archive_status.success(), "native archive failed: {lib_name}");
    println!("cargo:rustc-link-search=native={}", output.display());
    println!("cargo:rustc-link-lib=static={lib_name}");
}

fn main() {
    let target_os = std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    let target_family = std::env::var("CARGO_CFG_TARGET_FAMILY").unwrap_or_default();
    if std::env::var_os("CARGO_FEATURE_SOFTWARE_MFI_TEST").is_some()
        && (target_os == "nto" || target_family != "unix")
    {
        panic!("software-mfi-test is an offline host-only synthetic identity provider");
    }
    if target_family != "unix" {
        return;
    }

    let output = std::path::PathBuf::from(std::env::var_os("OUT_DIR").expect("OUT_DIR"));
    println!("cargo:rerun-if-changed=src/qnx_filemfi.h");
    println!("cargo:rerun-if-env-changed=CC");
    println!("cargo:rerun-if-env-changed=AR");

    if target_os == "nto" {
        let mut sources = vec!["src/qnx_i2c.c", "src/qnx_process.c", "src/qnx_filemfi.c"];
        if std::env::var_os("CARGO_FEATURE_QEMU_PROBE").is_some() {
            sources.push("probes/software_mfi_verify_qemu.c");
        }
        let compiler =
            std::env::var("CC").unwrap_or_else(|_| "arm-unknown-nto-qnx6.5.0eabi-gcc".into());
        let archiver =
            std::env::var("AR").unwrap_or_else(|_| "arm-unknown-nto-qnx6.5.0eabi-ar".into());
        compile_static_lib(&output, &compiler, &archiver, &sources, "mhi2q_qnx_native");
    } else {
        let compiler = std::env::var("CC").unwrap_or_else(|_| "cc".into());
        let archiver = std::env::var("AR").unwrap_or_else(|_| "ar".into());
        compile_static_lib(
            &output,
            &compiler,
            &archiver,
            &["src/qnx_filemfi.c"],
            "mhi2q_filemfi",
        );
        if target_os == "linux" {
            println!("cargo:rustc-link-lib=dylib=dl");
        }
    }
}
