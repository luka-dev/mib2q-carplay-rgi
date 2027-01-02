//! "Save a bug report": the log collection script of the M.I.B. package, run on the unit.

use crate::process::run_script;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Report {
    Busy,
    Saved,
    NoCard,
    Failed,
}

impl Report {
    /// The word the menu knows it by (CompanionServer.java).
    pub fn word(self) -> &'static str {
        match self {
            Report::Busy => "busy",
            Report::Saved => "saved",
            Report::NoCard => "no_card",
            Report::Failed => "failed",
        }
    }
}

/// Collects the logs on the SD card. Takes up to a few minutes.
pub fn save(script: &str) -> Report {
    let Some(output) = run_script(script, &["report"]) else { return Report::Failed };
    eprint!("{output}");
    result(&output)
}

fn result(output: &str) -> Report {
    match output.lines().rev().find_map(|line| line.strip_prefix("result=")) {
        Some("saved") => Report::Saved,
        Some("no_card") => Report::NoCard,
        _ => Report::Failed,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_the_result_line() {
        assert_eq!(result("DONE: /fs/sda0/carplay_logs/001\nresult=saved\n"), Report::Saved);
        assert_eq!(result("result=no_card\n"), Report::NoCard);
        assert_eq!(result("FAILED mkdir\n"), Report::Failed);
        assert_eq!(result(""), Report::Failed);
    }
}
