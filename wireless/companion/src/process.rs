//! Runs a shell script and returns what it printed.

use std::ffi::{CString, c_char, c_int, c_uint};

unsafe extern "C" {
    fn mhi2q_qnx_capture(
        path: *const c_char,
        argv: *const *const c_char,
        output: *mut c_char,
        capacity: c_uint,
        incomplete: *mut c_int,
    ) -> c_int;
}

const OUTPUT_BYTES: usize = 32 * 1024;

/// The output of `/bin/sh script args...`, whatever its exit code. `None` if it did not run to the end.
pub fn run_script(script: &str, args: &[&str]) -> Option<String> {
    let mut strings = vec![c"/bin/sh".to_owned(), CString::new(script).ok()?];
    for arg in args {
        strings.push(CString::new(*arg).ok()?);
    }
    let mut argv: Vec<*const c_char> = strings.iter().map(|s| s.as_ptr()).collect();
    argv.push(std::ptr::null());
    let mut output = vec![0u8; OUTPUT_BYTES];
    let mut incomplete = 0;
    // SAFETY: argv is NULL-terminated and its strings outlive the call; the callee writes at most
    // `capacity` bytes, terminator included.
    let result = unsafe {
        mhi2q_qnx_capture(
            argv[0],
            argv.as_ptr(),
            output.as_mut_ptr().cast(),
            OUTPUT_BYTES as c_uint,
            &mut incomplete,
        )
    };
    let end = output.iter().position(|byte| *byte == 0).unwrap_or(0);
    let text = String::from_utf8_lossy(&output[..end]).into_owned();
    if incomplete != 0 || (result < 0 && text.is_empty()) {
        eprintln!("[companion] {script}: error {result}, incomplete={incomplete}");
        return None;
    }
    Some(text)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn script(name: &str, body: &str) -> String {
        let path = std::env::temp_dir().join(format!("companion-{}-{name}.sh", std::process::id()));
        std::fs::write(&path, body).unwrap();
        path.to_str().unwrap().to_owned()
    }

    #[test]
    fn returns_the_output_whatever_the_exit_code() {
        let path = script("args", "echo \"got $1 and $2\"; exit 3\n");
        assert_eq!(run_script(&path, &["a b", "$HOME"]).unwrap(), "got a b and $HOME\n");
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn a_script_killed_by_a_signal_still_gives_its_output() {
        let path = script("killed", "echo start; kill -9 $$\n");
        assert_eq!(run_script(&path, &[]).unwrap(), "start\n");
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn a_path_that_cannot_be_passed_is_not_a_result() {
        assert!(run_script("/nonexistent\0", &[]).is_none());
    }
}
