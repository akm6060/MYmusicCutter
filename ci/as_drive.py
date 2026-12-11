# Drives Audio Studio 2's page over WebView debugging.
import json, subprocess, sys, time, urllib.request
import websocket

OUT = sys.argv[1]
PKG = "com.arvind.audiostudio"
ACT = PKG + "/.MainActivity"
log = open(f"{OUT}/drive.txt", "w")
def say(*a):
    s = " ".join(str(x) for x in a); print(s); log.write(s + "\n"); log.flush()
def adb(*a, **k): return subprocess.run(["adb", *a], capture_output=True, text=True, timeout=k.get("timeout", 60)).stdout
def shot(name):
    with open(f"{OUT}/{name}.png", "wb") as f:
        f.write(subprocess.run(["adb", "exec-out", "screencap", "-p"], capture_output=True, timeout=60).stdout)
    say("shot", name)

say("sdk", adb("shell", "getprop", "ro.build.version.sdk").strip())
pid = ""
for line in adb("shell", "ps").splitlines() + adb("shell", "ps", "-A").splitlines():
    f = line.split()
    if f and f[-1] == PKG: pid = f[1]; break
shot("start")
say("pid", pid)
adb("forward", "tcp:9222", f"localabstract:webview_devtools_remote_{pid}")
pages = []
for _ in range(10):
    try: pages = json.load(urllib.request.urlopen("http://127.0.0.1:9222/json")); break
    except Exception: time.sleep(2)
say("pages", [p.get("url") for p in pages])
ws = websocket.create_connection([p for p in pages if "appassets" in p.get("url", "")][0]["webSocketDebuggerUrl"], timeout=8, suppress_origin=True)
def reconnect(why):
    global ws
    for k in range(5):
        try:
            pid2 = subprocess.run(["adb", "shell", "pidof", "com.arvind.audiostudio"], capture_output=True, text=True, timeout=20).stdout.strip()
            say("reconnect", k, why, "app pid", pid2 or "NONE (app not running)")
            if not pid2: time.sleep(3); continue
            subprocess.run(["adb", "forward", "tcp:9222", "localabstract:webview_devtools_remote_" + pid2], timeout=20)
            pg = json.load(urllib.request.urlopen("http://127.0.0.1:9222/json", timeout=10))
            ws = websocket.create_connection([q for q in pg if "appassets" in q.get("url", "")][0]["webSocketDebuggerUrl"], timeout=8, suppress_origin=True)
            return True
        except Exception as e:
            say("reconnect failed", k, e); time.sleep(3)
    return False
mid = [0]
def js(expr, _retry=2):
    mid[0] += 1
    try: ws.send(json.dumps({"id": mid[0], "method": "Runtime.evaluate", "params": {"expression": expr, "returnByValue": True}}))
    except Exception as e:
        if _retry and reconnect(e): return js(expr, _retry - 1)
        return f"NO ANSWER ({e})"
    while True:
        try: r = json.loads(ws.recv())
        except Exception as e:
            if _retry and reconnect(e): return js(expr, _retry - 1)
            return f"NO ANSWER ({e})"
        if r.get("id") == mid[0]:
            res = r.get("result", {})
            if "exceptionDetails" in res: return "EXC " + str(res["exceptionDetails"].get("exception", {}).get("description", ""))[:200]
            return res.get("result", {}).get("value")

def wait_js(expr, secs):
    t0 = time.time()
    while time.time() - t0 < secs:
        if js(expr) is True: return round(time.time() - t0, 1)
        time.sleep(1)
    return None
pos = lambda: js("document.getElementById('tCur').textContent")
state = lambda: js("document.body.classList.contains('playing')?'playing':'paused'")

say("title", js("document.title"), "| now:", js("document.getElementById('npTitle').textContent"), "| list:", js("document.querySelectorAll('.it').length"))
a = pos(); time.sleep(4); say("playing song.mp3", a, "->", pos(), state()); shot("player")
# file browser: Download folder, select both songs, add them
js("document.getElementById('btnBrowse').click();'ok'"); time.sleep(2)
say("browser perm", js("MYmusicFiles.hasPermission()"), "|", js("document.getElementById('fbTitle').textContent"))
say("roots", js("MYmusicFiles.roots()"))
js("(function(){var rows=[...document.querySelectorAll('.fr')];var d=rows.find(r=>r.textContent.indexOf('Download')>=0);if(d)d.click();return !!d})()"); time.sleep(2)
say("in folder", js("document.getElementById('fbPath').textContent"), "| rows:", js("[...document.querySelectorAll('.fr')].map(r=>r.querySelector('b').textContent).join(', ')"))
shot("browser")
js("document.getElementById('fbAll').click();'ok'"); time.sleep(0.5)
js("document.getElementById('fbAdd').click();'ok'"); time.sleep(3)
say("after add: list", js("[...document.querySelectorAll('.it .nm b')].map(b=>b.textContent).join(', ')"))
# play the aac cassette (2nd entry with that name)
js("(function(){var r=[...document.querySelectorAll('.it')].find(x=>x.textContent.indexOf('cassette')>=0);r&&r.click();return !!r})()"); time.sleep(5)
a = pos(); time.sleep(3); say("playing cassette.aac", js("document.getElementById('npTitle').textContent"), a, "->", pos(), state())
# new formats: Opus and WebM (sound only, and video with sound) from the file list
for nm in ("opustone.opus", "webmtone.webm", "clip.webm"):
    found = js("(function(){var r=[...document.querySelectorAll('.it')].find(x=>x.textContent.indexOf('%s')>=0);r&&r.click();return !!r})()" % nm.split('.')[0] + "")
    time.sleep(5); a = pos(); time.sleep(3)
    say("format", nm, "listed", found, "title", js("document.getElementById('npTitle').textContent"), "pos", a, "->", pos(), state())
js("(function(){var r=[...document.querySelectorAll('.it')].find(x=>x.textContent.indexOf('cassette')>=0);r&&r.click();return !!r})()"); time.sleep(5)
# file reader: the cassette has two tones with 4 s of silence between them (a new song at about 129 s)
js("window.__t={};var o=window.__asAna;window.__asAna=function(k,d){if(String(k).indexOf('T|')==0){__t[k]=d||'null';return}o(k,d)};'ok'")
for key,a0,b0 in (("T|mid",120000,140000),("T|start",127000,147000)):
    rc = js("AS.analyseRange(window.__autoUri(),'%s',%d,%d);'ok'" % (key,a0,b0))
    w = wait_js("!!__t['%s']" % key, 120)
    say("reader", key, rc, "in s", w, js("(function(d){return d==='null'||!d?'none':'splitAt '+d.splitAt+' songStart '+d.songStart+' secs '+Math.round(d.secs)})(__t['%s'])" % key))
# song finder: the cassette holds two songs with 4 s of silence between them (second starts at about 129 s)
js("window.__sf=null;var o2=window.__asSongs;window.__asSongs=function(k,d){if(String(k).indexOf('SF|')==0){__sf=d||'null';return}o2&&o2(k,d)};AS.scanSongs(window.__autoUri(),'SF|1');'ok'")
w = wait_js("!!window.__sf", 90)
say("song finder in s", w, js("JSON.stringify(window.__sf)"))
# seek + A-B
js("AS.seek(60000);'ok'"); time.sleep(1.5)
js("document.getElementById('btnAB').click();'ok'"); time.sleep(3)
js("document.getElementById('btnAB').click();'ok'"); time.sleep(5)
say("A-B", js("document.getElementById('btnAB').textContent"), "| pos after 5 s in a 3 s loop:", pos())
js("document.getElementById('btnAB').click();'ok'")
# sound page
js("document.getElementById('openSound').click();'ok'"); time.sleep(1.5)
say("toggles", js("[...document.querySelectorAll('.tg button')].map(b=>b.textContent).join(' | ')"))
say("band 100 Hz +8", js("(function(){var e=document.querySelector('input[data-b=\"3\"]');e.value=8;e.dispatchEvent(new Event('input',{bubbles:true}));return document.getElementById('bo3').textContent})()"))
js("document.querySelector('#modes [data-mode=\"music\"]').click();'ok'")
say("classic fx", js("[['afVs',80],['afBs',70]].forEach(function(a){var e=document.getElementById(a[0]);e.value=a[1];e.dispatchEvent(new Event('input',{bubbles:true}));e.dispatchEvent(new Event('change'))});document.getElementById('afVsO').textContent+' '+document.getElementById('afBsO').textContent+' | '+localStorage.getItem('mmClassicFx')"))
say("auto enhancer", js("document.getElementById('eqAuto').click();'ok'"))
say("first 100 s read in s", wait_js("/— (first 100 s|whole song|3 s heard)/.test(document.getElementById('eqStatus').textContent)", 90))
say("auto", js("document.getElementById('eqAuto').textContent+' | '+document.getElementById('eqStatus').textContent"))
js("document.getElementById('eqAuto').click();'ok'"); time.sleep(2)
js("document.getElementById('eqAuto').click();'ok'"); time.sleep(2)
say("auto full", js("document.getElementById('eqAuto').textContent+' | '+document.getElementById('eqStatus').textContent+' | measured: '+Object.keys(JSON.parse(localStorage.getItem('mmAutoAna_v1')||'{}')).length"))
js("document.getElementById('eqVm').click();'ok'"); time.sleep(8)
say("equal volume", js("document.getElementById('eqVm').textContent"), "| map:", js("localStorage.getItem('asVmGain_v1')"))
js("(function(){var e=document.querySelector('input[data-k=\"wowfix\"]');e.value=80;e.dispatchEvent(new Event('input',{bubbles:true}));var f=document.querySelector('input[data-k=\"deswirl\"]');f.value=60;f.dispatchEvent(new Event('input',{bubbles:true}));return 1})()")
a = pos(); time.sleep(3); say("playing with effects", a, "->", pos(), "meter", js("AS.limiterMeter()")); shot("sound")
js("document.querySelector('.ss').scrollTop=2000;'ok'"); time.sleep(0.5); shot("sound2")
js("document.getElementById('sndBack').click();'ok'"); time.sleep(1)
# repeat one + next
js("document.getElementById('btnRepeat').click();'ok'"); say("repeat", js("document.getElementById('btnRepeat').getAttribute('aria-label')"))
js("document.getElementById('btnNext').click();'ok'"); time.sleep(3); say("next ->", js("document.getElementById('npTitle').textContent"), state())
say("retune on next song, s", wait_js("/New song/.test(document.getElementById('eqStatus').textContent)", 60), js("document.getElementById('eqStatus').textContent"))
js("document.getElementById('eqReset').click();'ok'")
say("reset with enhancer on, s", wait_js("/— (first 100 s|whole song|3 s heard)/.test(document.getElementById('eqStatus').textContent)", 90), js("document.getElementById('eqStatus').textContent.slice(0,120)"))
say("themes", js("var r=[];['sea','sep','ros','mid'].forEach(function(t){asTheme(t);r.push(t+':'+getComputedStyle(document.body).backgroundColor)});r.join(' ')"))
js("asTheme('sep')"); time.sleep(1); shot("theme_sepia"); js("asTheme('mid')")
# background: home key, sound must keep going; notification present
adb("shell", "input", "keyevent", "3"); time.sleep(2); a = pos(); time.sleep(4); b = pos()
say("background", a, "->", b, "| notification:", "pkg=" + PKG in adb("shell", "dumpsys", "notification"))
adb("shell", "am", "start", "-n", ACT); time.sleep(3)
b0 = state(); adb("shell", "input", "keyevent", "85"); time.sleep(2); say("media key play/pause", b0, "->", state())
say("equal volume map later:", js("localStorage.getItem('asVmGain_v1')"), "| sound sent:", js("JSON.parse(localStorage.getItem('asSound_v1')).s.b20.join(',')"))
shot("end")
# restart keeps the playlist
adb("shell", "am", "force-stop", PKG); time.sleep(1); adb("shell", "am", "start", "-n", ACT); time.sleep(6)
say("done")
