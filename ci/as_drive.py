# Drives Audio Studio's page over WebView debugging.
import json, subprocess, sys, time, urllib.request
import websocket

OUT = sys.argv[1]
PKG = "com.arvind.audiostudio"
log = open(f"{OUT}/drive.txt", "w")
def say(*a):
    s = " ".join(str(x) for x in a); print(s); log.write(s + "\n"); log.flush()
def adb(*a, **k): return subprocess.run(["adb", *a], capture_output=True, text=True, timeout=k.get("timeout", 60)).stdout
def shot(name):
    with open(f"{OUT}/{name}.png", "wb") as f:
        f.write(subprocess.run(["adb", "exec-out", "screencap", "-p"], capture_output=True, timeout=60).stdout)
    say("shot", name)

say("sdk", adb("shell", "getprop", "ro.build.version.sdk").strip(), "| launcher label:", adb("shell", "cmd", "package", "resolve-activity", "--brief", PKG).strip()[-120:])
pid = adb("shell", "pidof", PKG).strip()
if not pid:   # Android 6 has no pidof
    for line in adb("shell", "ps").splitlines():
        if line.strip().endswith(PKG): pid = line.split()[1]
say("pid", pid)
adb("forward", "tcp:9222", f"localabstract:webview_devtools_remote_{pid}")
pages = []
for _ in range(10):
    try: pages = json.load(urllib.request.urlopen("http://127.0.0.1:9222/json")); break
    except Exception as e: time.sleep(2)
say("pages", [p.get("url") for p in pages])
ws = websocket.create_connection([p for p in pages if "appassets" in p.get("url", "")][0]["webSocketDebuggerUrl"], timeout=8, suppress_origin=True)
mid = [0]
def js(expr):
    mid[0] += 1
    ws.send(json.dumps({"id": mid[0], "method": "Runtime.evaluate", "params": {"expression": expr, "returnByValue": True}}))
    t0 = time.time()
    while True:
        try: r = json.loads(ws.recv())
        except Exception as e: return f"NO ANSWER ({e})"
        if r.get("id") == mid[0]: return r.get("result", {}).get("result", {}).get("value")
pos = lambda: js("document.getElementById('cutterPos').textContent")
btn = lambda: js("document.getElementById('cxPlay').textContent")

say("title", js("document.title"), "| visible cut buttons:", js("[...document.querySelectorAll('#markStart,#saveParts,#mlJoin')].filter(e=>e.offsetParent!==null).length"))
a = pos(); time.sleep(4); say("playing song.mp3", a, "->", pos(), btn()); shot("player")
js("document.getElementById('cxEq').click();'ok'"); time.sleep(2)
say("eq", js("[...document.querySelectorAll('.audio-eq-toggles button')].map(b=>b.textContent).join(' | ')"))
say("bass 12 dB", js("(()=>{var e=document.getElementById('eqBass');e.value=12;e.dispatchEvent(new Event('input',{bubbles:true}));return 'ok'})()"))
say("auto enhancer", js("document.getElementById('audioEqAuto').click();'ok'")); time.sleep(6)
say("auto status", js("document.getElementById('audioEqAuto').textContent+' | '+document.getElementById('audioEqStatus').textContent"))
a = pos(); time.sleep(4); say("playing with effects", a, "->", pos(), "meter", js("MYmusicNativePlayer.limiterMeter()")); shot("equalizer")
js("document.getElementById('audioEqBack').click();'ok'"); time.sleep(1)
# a second audio file (aac) and a video that must be refused
adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/cassette.aac", "-t", "audio/aac", "-n", f"{PKG}/com.mymusic.cutter.MainActivity"); time.sleep(8)
a = pos(); time.sleep(3); say("playing cassette.aac", js("document.getElementById('videoTitle').textContent"), a, "->", pos())
js("window.__mymusicOpenShared([{uri:'file:///sdcard/Download/t.mp4',orig:'file:///sdcard/Download/t.mp4',name:'t.mp4',type:'video/mp4',size:1}]);'ok'"); time.sleep(3)
say("video refused:", js("document.getElementById('cutterNote').textContent"), "| list:", js("[...document.querySelectorAll('.ml-item')].length"))
# background: home key, sound must keep going; notification present
adb("shell", "input", "keyevent", "3"); time.sleep(2); a = pos(); time.sleep(4); b = pos()
say("background", a, "->", b, "| notification:", "pkg=" + PKG in adb("shell", "dumpsys", "notification"))
adb("shell", "am", "start", "-n", f"{PKG}/com.mymusic.cutter.MainActivity"); time.sleep(3)
b0 = btn(); adb("shell", "input", "keyevent", "85"); time.sleep(2); say("media key play/pause", b0, "->", btn())
shot("end")
