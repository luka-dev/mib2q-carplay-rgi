"""Run after test.cjs and pack.py. Uses a fake input without microphone access."""
from pathlib import Path
import json
import sys
import shutil
from playwright.sync_api import sync_playwright

root = Path('build/cabin-test').resolve()
with sync_playwright() as p:
    chrome = shutil.which("google-chrome-stable") or "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
    browser = p.chromium.launch(executable_path=chrome, args=[
        "--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream",
        "--use-file-for-fake-audio-capture="+str(root/'fixture.wav')])
    page = browser.new_page(viewport={"width":1200,"height":900})
    errors = []
    page.on('pageerror',lambda e:errors.append(str(e)))
    page.on('console',lambda m:print('console',m.text[:230],flush=True))
    page.set_default_timeout(8000)
    page.goto((Path(sys.argv[1]).resolve() if len(sys.argv)>1 else root/'kit/Cabin.html').as_uri())
    page.screenshot(path=str(root/'start.png'))
    page.click('summary')
    page.click('#preview')
    page.get_by_text('Остановить пробу').wait_for()
    page.click('#preview')
    page.click('summary')
    page.click('#permission')
    page.wait_for_selector("#permission:enabled")
    print(page.inner_text('#msg'),page.inner_text('#device'),errors,flush=True)
    page.select_option('#device',index=1)
    page.click('#record')
    page.wait_for_timeout(19900)
    print(page.inner_text('#msg'),page.inner_text('#timer'),errors,flush=True)
    page.click('#stop')
    with page.expect_download() as d:
        page.click('#saveC')
    d.value.save_as(root/'test-download.wav')
    assert (root/'test-download.wav').stat().st_size>48000
    page.set_input_files('#abfile',root/'fixture.cpab')
    page.click('#run')
    page.wait_for_timeout(2500)
    print('Live capture',page.inner_text('#msg'),page.inner_text('#caption'),errors,flush=True)
    assert page.is_visible('#results')
    page.click('#clear')
    page.set_input_files('#micfile',root/'fixture.wav')
    page.set_input_files('#abfile',root/'fixture.cpab')
    page.click('#run')
    page.wait_for_selector('#results',timeout=20000)
    print(page.inner_text('#headline'),page.inner_text('#caption'),flush=True)
    with page.expect_download() as d:
        page.click('#download')
    d.value.save_as(root/'test-report.json')
    r=json.loads((root/'test-report.json').read_text())
    assert r['rows'][1]['delay']==1 and r['digital']['source']==2
    page.set_input_files('#compare',root/'test-report.json')
    page.wait_for_selector("#baseline:not(:empty)")
    page.screenshot(path=str(root/'report.png'),full_page=True)
    for plot in ['impulse','phase']:
        page.select_option('#plot',plot)
        assert page.locator('#graph polyline').count()==4
    page.select_option('#mode','8')
    page.click('#run')
    page.get_by_text("На входе MMI",exact=False).wait_for()
    print(page.inner_text('#msg'),flush=True)
    assert not errors,errors
    browser.close()
