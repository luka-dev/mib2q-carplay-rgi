//! Lightweight monotonic timestamp prefixing for `wireless-daemon` stderr logs.
//!
//! Formats every line as `[+SSSS.mmm] <message>` (seconds + milliseconds since
//! daemon start) with zero external dependencies and no wall-clock jump issues
//! on QNX cold boot (where RTC starts at `1970-01-01 00:00:00`).

use std::sync::OnceLock;
use std::time::Instant;

static START: OnceLock<Instant> = OnceLock::new();

pub fn init() {
    let _ = START.get_or_init(Instant::now);
}

pub fn elapsed_ms() -> u64 {
    START.get_or_init(Instant::now).elapsed().as_millis() as u64
}

pub fn format_timestamp(ms: u64) -> String {
    format!("[+{:04}.{:03}]", ms / 1000, ms % 1000)
}

#[macro_export]
macro_rules! wlog {
    ($($arg:tt)*) => {{
        let elapsed = $crate::log::elapsed_ms();
        eprintln!(
            "[+{:04}.{:03}] {}",
            elapsed / 1000,
            elapsed % 1000,
            format_args!($($arg)*)
        );
    }};
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn formats_zero_padded_monotonic_timestamps() {
        assert_eq!(format_timestamp(0), "[+0000.000]");
        assert_eq!(format_timestamp(42), "[+0000.042]");
        assert_eq!(format_timestamp(28_071), "[+0028.071]");
        assert_eq!(format_timestamp(12_345_678), "[+12345.678]");
    }
}
