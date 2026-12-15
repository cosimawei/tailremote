"""Use the packaged assets and an isolated host, without opening real desktops."""
import json, subprocess, sys, tempfile, zipfile
from pathlib import Path
from playwright.sync_api import sync_playwright

build = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as tmp, sync_playwright() as pw:
    with zipfile.ZipFile(sys.argv[2]) as z:
        z.extractall(tmp)
    browser = pw.chromium.launch(channel='chrome',headless=True)
    web = Path(tmp)/'TailRemote/Web'
    assert 'id="updateButton"' not in (web/'index.html').read_text('utf8')
    assert '/api/update/' not in (web/'app.js').read_text('utf8')
    with subprocess.Popen([str(build/'tailremote-http-test.exe'),str(web),tmp],
                          stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as host:
        try:
            port = int(host.stdout.readline())
            page = browser.new_page()
            page.set_default_timeout(4000)
            errors = []
            page.on("pageerror",lambda e: errors.append(str(e)))
            page.goto(f'http://127.0.0.1:{port}/devices')
            page.wait_for_selector('#refresh:enabled')
            assert '未连接' in page.locator('#empty').inner_text()
            data = dict(host='hub.test.ts.net',devices=[
                dict(dns='hub.test.ts.net',online=True),
                dict(dns='office.test.ts.net',online=True,ms=26,path='direct'),
                dict(dns='home.test.ts.net',online=True,here=True),
                dict(dns='desktop.test.ts.net',online=False,wake=True),
                dict(dns='outside.other.ts.net',online=True)])
            page.route('**/api/devices',lambda r:r.fulfill(json=data))
            page.route('**/api/devices/wake',lambda r:r.fulfill(status=204))
            page.click('#refresh')
            page.wait_for_selector('article')
            assert page.locator('article').count()==4
            assert page.locator('article:has-text("当前设备") a').count()==0
            assert page.locator('article:has-text("office") .primary').get_attribute('href')=='https://office.test.ts.net:7443/'
            assert page.locator('article:has-text("office") a').first.get_attribute('href')=='https://office.test.ts.net:7443/files'
            for w in [1440,390,320]:
                page.set_viewport_size({'width':w,'height':800})
                assert page.evaluate('document.documentElement.scrollWidth<=innerWidth')
            page.click('[data-filter=down]')
            assert page.locator('article').count()==1
            page.click('text=远程唤醒')
            page.wait_for_selector('text=发送唤醒请求')
            page.click('[data-filter=up]')
            page.fill('#search','office')
            assert page.locator('article').count()==1 and not errors
            print('Device directory browser checks passed')
            # 使用模拟主机状态拦截协商，避免连接真实桌面。
            status = dict(name="test",platform="windows",screenRecording=True,accessibility=True,
                          sameDevice=False,codecs=["H264"],displays=[dict(id="test",name="display",primary=True,
                          width=1920,height=1080,pixelWidth=1920,pixelHeight=1080,refreshRate=60)])
            page.route("**/api/status",lambda r:r.fulfill(json=status))
            page.route("**/api/offer",lambda r:r.fulfill(status=403,json={"error":"End of test"}))
            def viewer(r):
                r.fulfill(path=web/"index.html",content_type="text/html")
            page.route(f"http://127.0.0.1:{port}/",viewer)
            page.route("**/display/test",viewer)
            key="12345678-0000-0000-0000-123456789abc"
            for action,expected in [("/#tr-copy="+key,key),("reload",key),("/",None)]:
                with page.expect_request("**/api/offer",timeout=8000) as offer:
                    if action=="reload": page.reload()
                    else: page.goto(f'http://127.0.0.1:{port}'+action)
                assert offer.value.post_data_json.get("copyChannel")==expected
            print("Native copy pairing, reload and browser-only mode passed")
            assert "smoothStream" not in offer.value.post_data_json
            status["smoothStream"]=True
            for saved,expected in [({},True),({"smoothStream":False},False)]:
                page.evaluate("v=>localStorage.setItem('tailremote.display.test',JSON.stringify(v))",saved)
                with page.expect_request("**/api/offer",timeout=8000) as offer:
                    page.reload()
                assert offer.value.post_data_json["smoothStream"] is expected
            print("Smooth default, native override and old host compatibility passed")
            for support, ultra, fps, cap in [(True,True,15,1),(True,False,30,3),(False,True,30,3)]:
                status["ultraSaver"]=support
                page.evaluate("v=>localStorage.setItem('tailremote.display.test',JSON.stringify({dataSaver:true,ultraSaver:v}))",ultra)
                with page.expect_request("**/api/offer",timeout=8000) as offer:
                    page.reload()
                payload=offer.value.post_data_json
                assert (payload['fps'],payload['maxBitrateMbps'])==(fps,cap), (payload['fps'],payload['maxBitrateMbps'])
            print('Ultra saver, data saver and unsupported host fallback passed')
            page.set_viewport_size({'width':1366,'height':768})
            for manual,saver,expected in [(120,False,120),(90,False,90),(60,False,60),(120,True,30),(99,False,60)]:
                page.evaluate("v=>localStorage.setItem('tailremote.display.test',JSON.stringify(v))",dict(manualFps=manual,dataSaver=saver))
                with page.expect_request("**/api/offer",timeout=8000) as offer:
                    page.reload()
                assert offer.value.post_data_json['fps']==expected
            page.wait_for_selector('#connection.failed',state='attached')
            page.locator('#keyboardButton').evaluate('b=>b.click()')
            assert page.locator('#panelContent .shortcutGrid button').count()==50
            page.locator('#keyboardButton').evaluate('b=>b.click()')
            page.locator('#qualityButton').evaluate('b=>b.click()')
            assert page.locator('#panelContent select').first.locator('option').count()==4
            print('Desktop keys and manual FPS overrides passed')
            phone=browser.new_page(viewport=dict(width=390,height=844),is_mobile=True,has_touch=True)
            phone.route('**/api/status',lambda r:r.fulfill(json=status))
            phone.route('**/api/offer',lambda r:r.fulfill(status=403,json={'error':'End of test'}))
            phone.route(f'http://127.0.0.1:{port}/?compat=1',viewer)
            phone.route('**/display/test?compat=1',viewer)
            for step in range(2):
                with phone.expect_request('**/api/offer',timeout=8000) as offer:
                    if step: phone.reload()
                    else: phone.goto(f'http://127.0.0.1:{port}/?compat=1')
                req=offer.value.post_data_json
                assert (req['fps'],req['codec'],req['maxBitrateMbps'],req['audio'],req['smoothStream'])==(30,'H264',3,False,True)
                assert phone.url.endswith('?compat=1')
            print('Phone compatibility link and reload passed')
        finally:
            browser.close()
            host.communicate('stop\n',timeout=10)
