// Headless macOS WebKit smoke test. Never contacts GitHub or an iOS device.
import AppKit
import CoreImage
import WebKit

_ = NSApplication.shared
setbuf(stdout, nil)
let arguments = CommandLine.arguments
guard arguments.count >= 2, let port = UInt16(arguments[1]), port > 1024 else { exit(64) }
let origin = "http://127.0.0.1:\(port)/"
let config = WKWebViewConfiguration()
config.websiteDataStore = .nonPersistent()
let safety = """
Object.defineProperty(navigator, "language", {value:"ru-RU"});
window.outbound = 0;
const original = window.fetch;
window.fetch = (url, opts) => {
    if (new URL(url, location).origin === location.origin) return original(url, opts);
    window.outbound++;
    if (outbound === 2) return Promise.resolve(new Response(null, {status:429}));
    const base = "https://github.com/luka-dev/mib2q-carplay-rgi/releases/download/";
    const asset = {name:"install_lab.zip", state:"uploaded", size:500,
      browser_download_url:base + "fixture/install_lab.zip"};
    const fixture = [{tag_name:"fixture", body:"<img src=x>", assets:[asset,
      {...asset,browser_download_url:"https://invalid.example/"}]},
      {tag_name:"other", draft:true, assets:[asset]}];
    return Promise.resolve(new Response(JSON.stringify(fixture)));
};
"""
config.userContentController.addUserScript(WKUserScript(source: safety, injectionTime: .atDocumentStart, forMainFrameOnly: true))
let mmi = WKWebView(frame: NSRect(x:0,y:0,width:1160,height:820), configuration:config)
let phone = WKWebView(frame: NSRect(x:0,y:0,width:390,height:844), configuration:config)

func check(_ value: Bool, _ label: String) {
    if !value { print("FAIL \(label)"); exit(1) }
    print("ok \(label)")
}

func wait(_ view: WKWebView, _ js: String, _ label: String) async -> String {
    let end = Date().addingTimeInterval(22)
    while Date() < end {
        if let result = try? await view.evaluateJavaScript(js) as? String, !result.isEmpty {
            print("ok \(label)")
            return result
        }
        try? await Task.sleep(nanoseconds: 120_000_000)
    }
    let status = try? await view.evaluateJavaScript("document.querySelector('#error')?.innerText || ''")
    print("timeout \(label) \(status as? String ?? "")")
    exit(2)
}

func tap(_ view: WKWebView, _ text: String) async {
    _ = await wait(view, """
    (() => {
        const b = [...document.querySelectorAll("button")].find(b => b.textContent.trim() === "\(text)" && !b.disabled);
        if (!b || document.querySelector('#panel[aria-busy=true]')) return "";
        b.click(); return "ok";
    })()
    """, text)
}

func snapshot(_ view: WKWebView, _ name: String) async -> NSImage {
    let image = try! await view.takeSnapshot(configuration:nil)
    if arguments.count == 3 && !name.isEmpty {
        let rep = NSBitmapImageRep(data:image.tiffRepresentation!)!
        try! rep.representation(using:.png,properties:[:])!.write(to:
            URL(fileURLWithPath:arguments[2]).appendingPathComponent(name + ".png"))
    }
    return image
}

Task { @MainActor in
    mmi.load(URLRequest(url:URL(string:origin)!))
    _ = await wait(mmi, "document.querySelector('input[value=sd1]')?.value || document.querySelector('input')?.value", "MMI loaded")
    let credits = """
    (() => {
        const a = document.querySelector('#credits a'), b = document.querySelector('#credits small');
        return a?.href === 'https://github.com/luka-dev' && a.textContent === 'luka-dev' &&
            b?.textContent.includes('wwisheess') && parseFloat(getComputedStyle(b).fontSize) <
            parseFloat(getComputedStyle(a).fontSize) ? 'ok' : '';
    })()
    """
    _ = await wait(mmi, credits, "MMI credits")
    await tap(mmi, "EN")
    _ = await wait(mmi, """
    document.documentElement.lang === 'en' && document.body.innerText.includes('Open transfer') &&
    Object.keys(messages.en).every(k => !!messages.ru[k]) ? 'ok' : ''
    """, "English and Russian dictionaries")
    await tap(mmi, "RU")
    _ = await snapshot(mmi, "home")
    await tap(mmi, "Открыть передачу")
    let link = await wait(mmi, """
    document.querySelector('.qr')?.naturalWidth ? document.querySelector('a.primary')?.href : ''
    """, "one-shot QR")
    let image = await snapshot(mmi, "")
    let detector = CIDetector(ofType:CIDetectorTypeQRCode,context:nil,options:[CIDetectorAccuracy:CIDetectorAccuracyHigh])!
    let features = detector.features(in:CIImage(data:image.tiffRepresentation!)!)
    check((features.first as? CIQRCodeFeature)?.messageString == link, "QR decodes to the exact invitation")
    guard link.hasPrefix("http://127.0.0.1:"), let target = URL(string:link) else { exit(3) }
    phone.load(URLRequest(url:target))
    await tap(phone, "Подключиться к MMI")
    let a = await wait(phone, "document.querySelector('.code')?.textContent", "phone PIN")
    let b = await wait(mmi, "document.querySelector('.code')?.textContent", "MMI PIN")
    check(a == b && a.count == 6, "PINs match")
    await tap(mmi, "Коды совпадают")
    _ = await wait(phone, "document.querySelector('.picker')?.type", "file input")
    _ = await wait(phone, credits, "phone credits")
    _ = await snapshot(phone, "phone")
    _ = await wait(phone, """
    outbound === 0 && !location.hash && document.documentElement.scrollWidth <= innerWidth ? 'ok' : ''
    """, "no external fetch, no URL secret, no overflow")
    await tap(phone, "Проверить обновления")
    _ = await wait(phone, """
    outbound === 1 && document.querySelectorAll('option').length === 1 &&
    document.querySelector('a[href$="/fixture/install_lab.zip"]') && !document.querySelector("img[src=x]") ? 'ok' : ''
    """, "manual catalog, only exact release link, inert notes")
    await tap(phone, "Проверить обновления")
    _ = await wait(phone, """
    outbound === 2 && document.querySelector('a[href="https://github.com/luka-dev/mib2q-carplay-rgi/releases"]') &&
    document.body.innerText.includes('ограничил доступ') ? 'ok' : ''
    """, "GitHub 429 fallback")
    await tap(phone, "Взять тестовый образец")
    await tap(phone, "Передать в MMI")
    _ = await wait(phone, "document.body.innerText.includes('Файл принят') ? 'ok' : ''", "XHR received")
    await tap(mmi, "Проверить пакет")
    await tap(mmi, "К установке")
    await tap(mmi, "Установить и перезапустить MMI")
    await tap(mmi, "Имитировать запуск MMI")
    _ = await wait(mmi, "document.body.innerText.includes('Обновление завершено') ? 'ok' : ''", "post-restart view")
    _ = await snapshot(mmi, "result")
    await tap(mmi, "К выбору источника")
    await tap(mmi, "С SD-карты")
    await tap(mmi, "SD2")
    _ = await wait(mmi, "document.body.innerText.includes('install_sample.zip') ? 'ok' : ''", "offline SD list")
    exit(0)
}
RunLoop.main.run()
