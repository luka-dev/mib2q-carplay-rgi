// Headless macOS WebKit, synthetic File instead of an iPhone picker.
import AppKit
import WebKit

_ = NSApplication.shared
setbuf(stdout, nil)
guard CommandLine.arguments.count == 2, let line = readLine(),
      let url = URL(string:line), url.host == "127.0.0.1",
      url.scheme == "http", let pin = readLine() else { exit(64) }
let payload = try Data(contentsOf:URL(fileURLWithPath:CommandLine.arguments[1]))
let config = WKWebViewConfiguration()
config.websiteDataStore = .nonPersistent()
let safety = """
Object.defineProperty(navigator, 'language', {value:'ru-RU'});
window.externalCalls = 0;
const original = window.fetch;
window.fetch = (url, opts) => {
    if (new URL(url, location).origin === location.origin) return original(url, opts);
    window.externalCalls++;
    throw new Error('no external fetch expected');
};
"""
config.userContentController.addUserScript(WKUserScript(source:safety,
    injectionTime:.atDocumentStart, forMainFrameOnly:true))
let view = WKWebView(frame:NSRect(x:0,y:0,width:390,height:844), configuration:config)

@MainActor func until(_ js: String, _ label: String) async {
    let end = Date().addingTimeInterval(18)
    while Date() < end {
        if let result = try? await view.evaluateJavaScript(js) as? Bool, result { return }
        try? await Task.sleep(nanoseconds:100_000_000)
    }
    print("Timeout \(label)")
    exit(2)
}

Task { @MainActor in
    view.load(URLRequest(url:url))
    await until("""
        (() => {
          const b = [...document.querySelectorAll('button')].find(x => x.textContent.trim() === 'Подключиться к MMI');
          if (!b || b.disabled) return false;
          b.click(); return true;
        })()
        """, "connect")
    await until("!location.hash && document.querySelector('.code')?.textContent === '\(pin)'", "compare")
    print("MATCH")
    await until("document.querySelector('.picker')?.type === 'file'", "picker")
    let js = """
        (() => {
          const dt = new DataTransfer();
          const bytes = Uint8Array.from(atob('\(payload.base64EncodedString())'), c => c.charCodeAt(0));
          dt.items.add(new File([bytes], 'install_sample.zip', {type:'application/zip'}));
          const input = document.querySelector('.picker');
          input.files = dt.files;
          input.dispatchEvent(new Event('change'));
          const b = [...document.querySelectorAll('button')].find(x => x.textContent.trim() === 'Передать в MMI');
          if (!b || b.disabled) return false;
          b.click(); return true;
        })()
        """
    guard try await view.evaluateJavaScript(js) as? Bool == true else { exit(3) }
    await until("externalCalls === 0 && document.body.innerText.includes('Файл принят')", "XHR")
    print("PASS native WebKit phone, no external fetch")
    exit(0)
}
RunLoop.main.run()
