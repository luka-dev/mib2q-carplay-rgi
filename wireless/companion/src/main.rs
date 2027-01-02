//! carplay-companion: does for the CarPlay menu what the HMI's Java cannot do itself.
//!
//! The menu (`CompanionServer.java`, 127.0.0.1:19812) is the only one that gives it work, one word
//! per line. It has no other input, and waits on that socket when there is nothing to do.
//!
//!   from the menu   `report`        save the logs on the SD card
//!   to the menu     `report=WORD`   busy, saved, no_card or failed

mod process;
mod report;

use report::Report;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::TcpStream;
use std::sync::{Arc, Mutex};
use std::time::Duration;

const MENU: &str = "127.0.0.1:19812";
const REPORT_SCRIPT: &str = "/mnt/app/root/hooks/carplay_report.sh";
const RECONNECT: Duration = Duration::from_secs(1);
const LINE_BYTES: u64 = 256;

struct Companion {
    report_script: String,
    menu: Mutex<Link>,
}

#[derive(Default)]
struct Link {
    stream: Option<TcpStream>,
    report: Option<Report>,
}

impl Companion {
    /// Remembers the state of the report and tells the menu, now or when it comes back.
    fn tell(&self, report: Report) {
        let mut link = self.menu.lock().unwrap();
        link.report = Some(report);
        link.send();
    }

    fn save_report(self: &Arc<Self>) {
        if self.menu.lock().unwrap().report == Some(Report::Busy) {
            return;
        }
        self.tell(Report::Busy);
        let companion = Arc::clone(self);
        let started = std::thread::Builder::new()
            .name("report".into())
            .spawn(move || companion.tell(report::save(&companion.report_script)));
        if started.is_err() {
            self.tell(Report::Failed);
        }
    }

    /// Follows one connection to the menu until it closes.
    fn serve(self: &Arc<Self>, stream: TcpStream) -> std::io::Result<()> {
        stream.set_nodelay(true)?;
        {
            let mut link = self.menu.lock().unwrap();
            link.stream = Some(stream.try_clone()?);
            link.send();
        }
        let mut reader = BufReader::new(stream);
        let mut line = String::new();
        while reader.by_ref().take(LINE_BYTES).read_line(&mut line)? > 0 {
            match line.trim() {
                "report" => self.save_report(),
                other => eprintln!("[companion] unknown request {other:?}"),
            }
            line.clear();
        }
        Ok(())
    }
}

impl Link {
    fn send(&mut self) {
        let (Some(stream), Some(report)) = (self.stream.as_mut(), self.report) else { return };
        if stream.write_all(format!("report={}\n", report.word()).as_bytes()).is_err() {
            self.stream = None;
        } else if report != Report::Busy {
            self.report = None; // said once
        }
    }
}

fn setting(name: &str, default: &str) -> String {
    std::env::var(name).unwrap_or_else(|_| default.into())
}

fn main() {
    let address = setting("CP_COMPANION_ADDR", MENU);
    let companion = Arc::new(Companion {
        report_script: setting("CP_REPORT_SCRIPT", REPORT_SCRIPT),
        menu: Mutex::default(),
    });
    eprintln!("[companion] waiting for the menu on {address}");
    loop {
        if let Ok(stream) = TcpStream::connect(&address) {
            let end = companion.serve(stream);
            companion.menu.lock().unwrap().stream = None;
            eprintln!("[companion] menu gone: {end:?}");
        }
        std::thread::sleep(RECONNECT);
    }
}
