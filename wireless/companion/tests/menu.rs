//! The program itself against a menu that listens, with a script in place of the log collection.

use std::io::{BufRead, BufReader, Write};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::process::{Child, Command};
use std::time::Duration;

struct Companion {
    process: Child,
    menu: TcpListener,
    script: PathBuf,
}

impl Companion {
    fn start(name: &str, script: &str) -> Self {
        let menu = TcpListener::bind("127.0.0.1:0").unwrap();
        let path = std::env::temp_dir().join(format!("companion-menu-{}-{name}.sh", std::process::id()));
        std::fs::write(&path, script).unwrap();
        let process = Command::new(env!("CARGO_BIN_EXE_carplay-companion"))
            .env("CP_COMPANION_ADDR", menu.local_addr().unwrap().to_string())
            .env("CP_REPORT_SCRIPT", &path)
            .spawn()
            .unwrap();
        Self { process, menu, script: path }
    }

    fn connection(&self) -> (TcpStream, BufReader<TcpStream>) {
        let (stream, _) = self.menu.accept().unwrap();
        stream.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        let reader = BufReader::new(stream.try_clone().unwrap());
        (stream, reader)
    }
}

impl Drop for Companion {
    fn drop(&mut self) {
        let _ = self.process.kill();
        let _ = self.process.wait();
        let _ = std::fs::remove_file(&self.script);
    }
}

fn line(reader: &mut BufReader<TcpStream>) -> String {
    let mut line = String::new();
    reader.read_line(&mut line).unwrap();
    line
}

#[test]
fn one_report_at_a_time_and_the_result_of_each() {
    let companion = Companion::start("once", "sleep 0.3; echo x >> \"$0.runs\"; echo result=$1ed | sed s/reported/saved/\n");
    let runs = companion.script.with_extension("sh.runs");
    let (mut menu, mut said) = companion.connection();
    menu.write_all(b"nonsense\nreport\nreport\n").unwrap();
    assert_eq!(line(&mut said), "report=busy\n");
    assert_eq!(line(&mut said), "report=saved\n");
    menu.write_all(b"report\n").unwrap();
    assert_eq!(line(&mut said), "report=busy\n");
    assert_eq!(line(&mut said), "report=saved\n");
    assert_eq!(std::fs::read_to_string(&runs).unwrap(), "x\nx\n");
    std::fs::remove_file(runs).unwrap();
}

#[test]
fn a_menu_that_restarts_gets_the_result() {
    let companion = Companion::start("restart", "sleep 1; echo result=no_card\n");
    let (mut menu, mut said) = companion.connection();
    menu.write_all(b"report\n").unwrap();
    assert_eq!(line(&mut said), "report=busy\n");
    drop((menu, said));
    let (_menu, mut said) = companion.connection();
    let mut last = line(&mut said);
    if last == "report=busy\n" {
        last = line(&mut said);
    }
    assert_eq!(last, "report=no_card\n");
}
