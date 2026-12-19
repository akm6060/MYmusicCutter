# Drives the app's page over WebView debugging, taking screenshots between steps.
import json, subprocess, sys, time, urllib.request
import websocket

OUT = sys.argv[1]
log = open(f"{OUT}/drive.txt", "w")
def say(*a):
    s = " ".join(str(x) for x in a); print(s); log.write(s + "\n"); log.flush()
def adb(*a, **k): return subprocess.run(["adb", *a], capture_output=True, text=True, timeout=k.get("timeout", 60)).stdout

def wait_js(expr, secs):
    t0 = time.time()
    while time.time() - t0 < secs:
        if js(expr) is True: return round(time.time() - t0, 1)
        time.sleep(1)
    return None

def shot(name):
    with open(f"{OUT}/{name}.png", "wb") as f:
        f.write(subprocess.run(["adb", "exec-out", "screencap", "-p"], capture_output=True, timeout=60).stdout)
    say("shot", name)

pid = adb("shell", "pidof", "com.mymusic.cutter").strip()
say("pid", pid)
adb("forward", "tcp:9222", f"localabstract:webview_devtools_remote_{pid}")
pages = json.load(urllib.request.urlopen("http://127.0.0.1:9222/json"))
say("pages", [p.get("url") for p in pages])
ws = websocket.create_connection([p for p in pages if "appassets" in p.get("url", "")][0]["webSocketDebuggerUrl"], timeout=8, suppress_origin=True)
def reconnect(why):
    global ws
    for k in range(5):
        try:
            pid2 = subprocess.run(["adb", "shell", "pidof", "com.mymusic.cutter"], capture_output=True, text=True, timeout=20).stdout.strip()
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
    t0 = time.time()
    while True:
        try:
            r = json.loads(ws.recv())
        except Exception as e:
            if _retry and reconnect(e): return js(expr, _retry - 1)
            return f"NO ANSWER ({e}) after {time.time()-t0:.1f}s"
        if r.get("id") == mid[0]:
            return r.get("result", {}).get("result", {}).get("value")

STATE = "(()=>{const L=document.getElementById('videoLayer');return {cls:L.className,title:document.getElementById('videoTitle').textContent,fill:document.getElementById('videoFill').textContent,pos:document.getElementById('cutterPos').textContent,w:innerWidth,h:innerHeight}})()"
def alive(tag):
    say(tag, "page:", js(STATE))
    # is the screen thread answering? (a frozen app does not redraw / answer input)
    t0 = time.time(); out = adb("shell", "dumpsys", "activity", "activities", timeout=30); say(tag, "dumpsys took", round(time.time()-t0, 1))

time.sleep(2)
alive("start"); shot("1_portrait")
# ---- early: full file manager operations (run first, the emulator sometimes stops later)
try:
    # full file manager (All files access): rename, recycle bin, restore, copy
    adb("shell", "appops", "set", "com.mymusic.cutter", "MANAGE_EXTERNAL_STORAGE", "allow"); time.sleep(1)
    adb("push", "/tmp/vbr3.mp3", "/sdcard/Music/fm test.mp3")
    js("window.__od={};window.__opsDone0=window.__opsDone;window.__opsDone=function(j,r){window.__od[j]=r;window.__opsDone0&&window.__opsDone0(j,r)};'ok'")
    say("ops hasAll", js("MYmusicOps.hasAll()"))
    js("MYmusicOps.rename('/storage/emulated/0/Music/fm test.mp3','fm renamed.mp3',801);'ok'"); time.sleep(2)
    say("ops rename", js("JSON.stringify(window.__od[801])"), adb("shell", "ls", "/sdcard/Music/").replace("\n", " "))
    js("MYmusicOps.trash(JSON.stringify(['/storage/emulated/0/Music/fm renamed.mp3']),802);'ok'"); time.sleep(2)
    say("ops trash", js("JSON.stringify(window.__od[802])"), adb("shell", "ls", "/sdcard/Music/").replace("\n", " "))
    js("MYmusicOps.binList(803);'ok'"); time.sleep(2); bl = js("JSON.stringify(window.__od[803])"); say("ops bin", bl[:300])
    js("var it=(window.__od[803].items||[]);MYmusicOps.binAction(JSON.stringify(it.map(function(x){return x.id})),true,804);'ok'"); time.sleep(2)
    say("ops restore", js("JSON.stringify(window.__od[804])"), adb("shell", "ls", "/sdcard/Music/").replace("\n", " "))
    js("MYmusicOps.paste(JSON.stringify(['/storage/emulated/0/Music/fm renamed.mp3']),'/storage/emulated/0/Download',false,805);'ok'"); time.sleep(4)
    say("ops copy", js("JSON.stringify(window.__od[805])"), "fm renamed.mp3" in adb("shell", "ls", "/sdcard/Download/"))
    js("window.__opsDone=window.__opsDone0;'ok'")
except Exception as ex:
    say("ops test error", repr(ex))


say("click Full", js("document.getElementById('videoFull').click();'ok'")); time.sleep(4)
alive("full"); shot("2_full_fit")
say("click Fill", js("document.getElementById('videoFill').click();'ok'")); time.sleep(4)
alive("fill"); shot("3_full_fill")
say("swipe right edge")
size = adb("shell", "wm", "size").split()[-1].split("x"); W, H = int(size[0]), int(size[1])
say("screen", W, H)
long_, short_ = max(W, H), min(W, H)
adb("shell", "input", "swipe", str(long_ - 20), str(short_ * 3 // 4), str(long_ - 20), str(short_ // 4), "600"); time.sleep(1)
say("volume", adb("shell", "cmd", "media_session", "volume", "--stream", "3", "--get").strip()[-80:])
say("click Fill again (Fit)", js("document.getElementById('videoFill').click();'ok'")); time.sleep(4)
alive("fit2"); shot("4_full_fit_again")
say("click Full (exit)", js("document.getElementById('videoFull').click();'ok'")); time.sleep(4)
alive("exit"); shot("5_portrait_again")
say("play", js("document.getElementById('cxPlay').click();'ok'")); time.sleep(3)
alive("playing"); shot("6_playing")
say("Full while playing", js("document.getElementById('videoFull').click();'ok'")); time.sleep(4)
alive("full-playing"); shot("7_full_playing")
say("Fill while playing", js("document.getElementById('videoFill').click();'ok'")); time.sleep(4)
alive("fill-playing"); shot("8_fill_playing")
say("exit while playing", js("document.getElementById('videoFull').click();'ok'")); time.sleep(4)
alive("exit-playing"); shot("9_exit_playing")

for k in range(4):
    say("cycle", k, js("document.getElementById('videoFull').click();'ok'")); time.sleep(3)
    alive(f"cycle{k}-in")
    say("fill toggle", js("document.getElementById('videoFill').click();'ok'")); time.sleep(2)
    alive(f"cycle{k}-fill"); shot(f"c{k}_fill")
    say("exit", js("document.getElementById('videoFull').click();'ok'")); time.sleep(3)
    alive(f"cycle{k}-out")
say("tap on screen"); adb("shell", "input", "tap", "500", "500"); time.sleep(8)
alive("end"); shot("z_end")

# ---- network storage: a file streamed over http (like SMB/FTP file managers do)
say("open network file")
adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "http://10.0.2.2:8000/t.mp4", "-t", "video/mp4", "-n", "com.mymusic.cutter/.MainActivity")
time.sleep(6)
for k in range(3):
    say("net", k, js(STATE)); time.sleep(2)
shot("n1_network")
say("note", js("document.getElementById('cutterNote').textContent"))
# cut a part from the network file
say("mark", js("(()=>{const m=document.querySelector('video')||{};document.getElementById('markStart').click();return 'start'})()"))
time.sleep(3)
say("mark end", js("document.getElementById('markEnd').click();'end'"))
say("save", js("document.getElementById('saveParts').click();'save'"))
for k in range(10):
    time.sleep(2); n = js("document.getElementById('cutterNote').textContent"); say("note", n)
    if n and ("Saved" in n or "failed" in n): break
shot("n2_after_cut")
say("files", adb("shell", "ls", "-R", "/sdcard/Download/Media Center"))

# ---- .aac cassette: song finder and saving parts
say("open aac")
adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/cassette.aac", "-t", "audio/aac", "-n", "com.mymusic.cutter/.MainActivity")
time.sleep(8)
say("aac", js(STATE))
# new studio effects on during playback: sound must keep running
say("fx on", js("(()=>{[['tapenr',80],['bdec',50],['hfr',80],['bbe',60],['mach3',70],['viva',60],['wowfix',80],['deswirl',60],['trubass',60],['exciter',50],['xfeed',60]].forEach(function(a){var e=document.querySelector('#audioEqPage input[data-k=\"'+a[0]+'\"]');e.value=a[1];e.dispatchEvent(new Event('input',{bubbles:true}))});var b=document.getElementById('cxPlay');if(b.textContent.indexOf('▶')>=0)b.click();return b.textContent})()"))
time.sleep(2); p1 = js("document.getElementById('cutterPos').textContent"); time.sleep(3); p2 = js("document.getElementById('cutterPos').textContent")
say("fx playing", p1, "->", p2, js("document.getElementById('videoTitle').textContent"))
say("equal volume", js("document.getElementById('audioEqVm').click();document.getElementById('audioEqVm').textContent"))
say("heavy bass", js("(()=>{[0,1,2,3].forEach(function(i){var e=document.querySelector('#audioEqPage input[data-b=\"'+i+'\"]');e.value=14;e.dispatchEvent(new Event('input',{bubbles:true}))});return document.getElementById('bo3').textContent})()"))
say("classic fx", js("[['afVs',80],['afBs',70]].forEach(function(a){var e=document.getElementById(a[0]);e.value=a[1];e.dispatchEvent(new Event('input',{bubbles:true}));e.dispatchEvent(new Event('change'))});document.getElementById('afVsO').textContent+' '+document.getElementById('afBsO').textContent+' | '+localStorage.getItem('mmClassicFx')"))
for k in range(3):
    time.sleep(2); say("meter", js("MYmusicNativePlayer.limiterMeter()"), js("document.getElementById('lvFill').style.width+' '+document.getElementById('lvFill').className+' | '+document.getElementById('lvHead').textContent+' | '+document.getElementById('lvLimTx').textContent+' | preamp '+document.getElementById('eqPreampOut').textContent"), js("document.getElementById('cutterPos').textContent"))
js("document.getElementById('cxEq').click();'ok'"); time.sleep(1.5); shot("sound_page")
say("auto on", js("document.getElementById('audioEqAuto').click();'ok'"))
say("first 100 s read in s", wait_js("/— (first 100 s|whole song|3 s heard)/.test(document.getElementById('audioEqStatus').textContent)", 150))
say("auto on status", js("document.getElementById('audioEqAuto').textContent+' | '+document.getElementById('audioEqStatus').textContent"))
js("document.getElementById('audioEqAuto').click();'ok'"); time.sleep(4)
say("auto full", js("document.getElementById('audioEqAuto').click();'ok'")); time.sleep(2)
say("auto full status", js("document.getElementById('audioEqAuto').textContent+' | '+document.getElementById('audioEqStatus').textContent+' | measured: '+Object.keys(JSON.parse(localStorage.getItem('mmAutoAna_v1')||'{}')).length+' | sent: '+(function(){var a=JSON.parse(localStorage.getItem('mmCutterSound_v2')).s;return 'mode '+a.mode+' viva '+a.viva+' width '+a.width})()"))
time.sleep(3); say("full playing", js("document.getElementById('cutterPos').textContent"))
say("auto off", js("document.getElementById('audioEqAuto').click();document.getElementById('audioEqAuto').textContent"))
say("themes", js("var r=[];['sea','sep','blk','mid'].forEach(function(t){akTheme(t);r.push(t+':'+document.documentElement.className.indexOf('light')+':'+getComputedStyle(document.body).backgroundColor)});r.join(' ')"))
js("akTheme('sea')"); time.sleep(1); shot("theme_ocean"); js("akTheme('mid')")
say("resume rule", js("(function(){var k=curKey?curKey():'';return 'resumeHold='+resumeHold+' saved='+JSON.stringify(posMap[k]||null)})()"))
shot("sound_page2"); js("document.getElementById('audioEqBack').click();'ok'")
time.sleep(12); say("eq status", js("document.getElementById('audioEqStatus').textContent"), js("document.getElementById('cutterPos').textContent"))
say("songs", js("document.getElementById('findSongs').click();document.getElementById('spFind').click();'ok'"))
for k in range(30):
    time.sleep(2); st = js("document.getElementById('spStatus').textContent"); say("status", st)
    if st and ("Found" in st or "No songs" in st or "Could not" in st): break
say("close", js("document.getElementById('spClose').click();'ok'"))
say("save", js("document.getElementById('saveParts').click();'ok'"))
for k in range(20):
    time.sleep(2); n = js("document.getElementById('cutterNote').textContent"); say("note", n)
    if n and ("Saved 3" in n or "failed" in n): break
say("files", adb("shell", "ls", "-lR", "/sdcard/Download/Media Center"))
# fixed seeker: double-tap the seeker handle, then drag the strip
r = js("(()=>{const r=document.getElementById('cutterPlayhead').getBoundingClientRect();return [r.x+r.width/2,r.bottom-12,devicePixelRatio]})()")
say("playhead", r)
if isinstance(r, list):
    x, y = int(r[0]*r[2]), int(r[1]*r[2])
    subprocess.run(["adb", "shell", f"input tap {x} {y}; input tap {x} {y}"], timeout=30)
    time.sleep(1)
    say("locked", js("!document.getElementById('lockHead').hidden"))
    shot("l1_locked")
    sr = js("(()=>{const r=document.getElementById('stripScroll').getBoundingClientRect();return [r.x,r.y+r.height/3,r.width,devicePixelRatio]})()")
    if isinstance(sr, list):
        # the page starts below the status bar: add that offset (screen height - page height - navigation bar)
        ih = js("innerHeight"); scr = adb("shell", "wm", "size").split()[-1].split("x"); sh = int(scr[1])
        nav = sh - int(ih*sr[3])
        top = nav // 2
        say("offset", top, "page", ih)
        y2 = int(sr[1]*sr[3]) + top; x1 = int((sr[0]+sr[2]*0.8)*sr[3]); x2 = int((sr[0]+sr[2]*0.3)*sr[3])
        say("pos before", js("document.getElementById('cutterPos').textContent"))
        say("scroll before", js("document.getElementById('stripScroll').scrollLeft"), "swipe", x1, x2, y2)
        adb("shell", "input", "swipe", str(x1), str(y2), str(x2), str(y2), "900"); time.sleep(2)
        say("pos after drag", js("document.getElementById('cutterPos').textContent"), js("JSON.stringify(window.__mmLockStats)"), js("document.getElementById('stripScroll').scrollLeft"))
        shot("l2_dragged")

# ---- joined MP3 album: songs with cover pictures, different sample rates, silence between songs
say("open album")
adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/album.mp3", "-t", "audio/mpeg", "-n", "com.mymusic.cutter/.MainActivity")
time.sleep(8)
say("album", js(STATE))
say("songs", js("document.getElementById('findSongs').click();document.getElementById('spFind').click();'ok'"))
for k in range(40):
    time.sleep(2); st = js("document.getElementById('spStatus').textContent")
    if st and ("Found" in st or "No songs" in st or "Could not" in st): break
say("album status", st)
js("document.getElementById('spClose').click();'ok'")
say("save", js("document.getElementById('saveParts').click();'ok'"))
for k in range(30):
    time.sleep(2); n = js("document.getElementById('cutterNote').textContent")
    if n and ("Saved" in n or "failed" in n or "None" in n): break
say("album note", n)
# ---- the Android-reader fallback for MP3 cutting (forced, on the first song of the album)
js("window.__mmForceExtractor=true;'ok'")
say("save fallback", js("document.getElementById('saveParts').click();'ok'"))
for k in range(30):
    time.sleep(2); n = js("document.getElementById('cutterNote').textContent")
    if n and ("Saved" in n or "failed" in n): break
say("fallback note", n)
say("fallback files", adb("shell", "ls -l '/sdcard/Download/Media Center/'*/*album*'/'"))

# ---- downloads named ".mp3" that are really M4A (AAC) or WebM (Opus)
for name in ["ytm4a.mp3", "ytwebm.mp3"]:
    js("window.__mmForceExtractor=false;'ok'")
    adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/" + name, "-t", "audio/mpeg", "-n", "com.mymusic.cutter/.MainActivity")
    time.sleep(8)
    say(name, js(STATE))
    js("document.getElementById('findSongs').click();document.getElementById('spFind').click();'ok'")
    st = ""
    for k in range(40):
        time.sleep(2); st = js("document.getElementById('spStatus').textContent")
        if st and ("Found" in st or "No songs" in st or "Could not" in st): break
    say(name, "songs:", st)
    js("document.getElementById('spClose').click();'ok'")
    js("document.getElementById('saveParts').click();'ok'")
    n = ""
    for k in range(40):
        time.sleep(2); n = js("document.getElementById('cutterNote').textContent")
        if n and ("parts" in n or "failed" in n or "None" in n): break
    say(name, "save:", n)
say("saved files", adb("shell", "ls -lR '/sdcard/Download/Media Center/'"))
# where each saved part really starts and ends: pull the parts and measure their sound (expected: songs 0-125,
# 130-255, 260-385 s, so cuts at 127.5 and 257.5 s: every part starts and ends with about 2.5 s of silence)
try:
    import subprocess, glob, os
    pd = "/tmp/pulled_parts"; os.makedirs(pd, exist_ok=True)
    adb("pull", "/sdcard/Download/Media Center/", pd)
    for f in sorted(glob.glob(pd + "/**/*yt*", recursive=True)):
        r = subprocess.run(["ffmpeg", "-hide_banner", "-i", f, "-af", "silencedetect=n=-50dB:d=0.3", "-f", "null", "-"], capture_output=True, text=True, timeout=120).stderr
        sil = [l.split("] ")[-1] for l in r.splitlines() if "silence_" in l]
        dur = [l.strip() for l in r.splitlines() if "Duration" in l][:1]
        say("part sound", os.path.basename(f), dur, sil)
except Exception as ex:
    say("part sound error", repr(ex))

# a cut Opus part (now .opus, not .webm) must seek at once
try:
    ls = adb("shell", "ls -R '/sdcard/Download/Media Center/'")
    op = [l.strip() for l in ls.splitlines() if l.strip().endswith(".opus")]
    say("opus parts", op[:3], "| webm parts:", [l for l in ls.splitlines() if l.strip().endswith(".webm")][:3])
    if op:
        found = adb("shell", "find '/sdcard/Download/Media Center/' -name '" + op[0] + "'").strip().splitlines()[0]
        adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file://" + found.replace(" ", "%20"), "-t", "audio/ogg", "-n", "com.mymusic.cutter/.MainActivity")
        time.sleep(6)
        js("window.__pl=0;var m=document.querySelector('#videoSeek');'ok'")
        say("opus part state", js(STATE))
        js("var b=document.getElementById('videoPlay');if(b.textContent.indexOf('▶')>=0)b.click();'ok'"); time.sleep(2)
        for frac in (0.7, 0.2, 0.9):
            js("window.__sk=performance.now();window.__sd=0;var am=window.__mmActive?window.__mmActive():null;var s=document.getElementById('videoSeek');s.value=%d;s.dispatchEvent(new Event('input'));s.dispatchEvent(new Event('change'));'ok'" % int(frac * 1000))
            seq = []
            for k in range(12):
                time.sleep(0.25); seq.append(js("document.getElementById('videoCurrent').textContent"))
            say("opus seek to", frac, "of", js("document.getElementById('videoDuration').textContent"), "positions every 0.25 s:", " ".join(seq))
except Exception as ex:
    say("opus part test error", repr(ex))

# ---- A-B repeat on the cassette: marks from the song finder, loop the first song
adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/cassette.aac", "-t", "audio/aac", "-n", "com.mymusic.cutter/.MainActivity")
time.sleep(8)
js("window.__mmForceExtractor=false;document.getElementById('findSongs').click();document.getElementById('spFind').click();'ok'")
for k in range(40):
    time.sleep(2); st = js("document.getElementById('spStatus').textContent")
    if st and ("Found" in st or "No songs" in st): break
js("document.getElementById('spClose').click();'ok'")
# jump close to the end of the first song, then A-B on
say("ab on", js("(()=>{document.getElementById('abBtn').click();return document.getElementById('cutterNote').textContent})()"))
poss = []
for k in range(6):
    time.sleep(2); poss.append(js("document.getElementById('cutterPos').textContent"))
say("ab positions", poss)
say("ab off", js("(()=>{document.getElementById('abBtn').click();return document.getElementById('cutterNote').textContent})()"))

# fast playback of a 720p video: 4x / 6x / 10x, with and without the picture-effects stage
try:
    import json as _j
    adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "http://10.0.2.2:8000/fast.mp4", "-t", "video/mp4", "-n", "com.mymusic.cutter/.MainActivity")
    time.sleep(8)
    js("(()=>{var b=document.getElementById('cxPlay');if(b.textContent.indexOf('▶')>=0)b.click();return b.textContent})()"); time.sleep(3)
    js("document.getElementById('videoFull').click();'ok'"); time.sleep(4)
    say("fastplay start", js("MYmusicNativePlayer.videoStats()"))
    for nofx in (False,):
        js("MYmusicNativePlayer.setSpeed(1)"); time.sleep(3)
        js("MYmusicNativePlayer.seek(0)"); time.sleep(2)
        for sp in (1, 3, 6, 10, 20, 30):
            js("MYmusicNativePlayer.setSpeed(%d)" % sp); time.sleep(2)
            a = _j.loads(js("MYmusicNativePlayer.videoStats()") or "{}"); trail = []
            for _k in range(5): time.sleep(1); trail.append(round(_j.loads(js("MYmusicNativePlayer.videoStats()") or '{"pos":0}')["pos"] / 1000.0, 1))
            say("   positions each second", trail, "stopped:", any(trail[i] <= trail[i-1] for i in range(1, len(trail))))
            b = _j.loads(js("MYmusicNativePlayer.videoStats()") or "{}")
            if a and b:
                say("fastplay nofx=%s %sx: speed %.2fx  shown %d fps  dropped %d  skipped %d  toKey %d  state %s fx %s" % (nofx, sp, (b["pos"]-a["pos"])/5000.0, (b["rendered"]-a["rendered"])/5,
                    b["dropped"]-a["dropped"], b["skipped"]-a["skipped"], b["dropToKey"]-a["dropToKey"], b["state"], b["fx"]))
            else: say("fastplay no stats", sp)
        alive("fastplay-nofx-%s" % nofx)
    js("MYmusicNativePlayer.setSpeed(1)"); time.sleep(2)
    js("document.getElementById('videoFull').click();'ok'"); time.sleep(3)
except Exception as ex:
    say("fastplay error", repr(ex))

import subprocess
# browser speed: a folder with 3000 songs and 60 sub-folders
try:
    subprocess.run(["adb", "shell", "mkdir -p /sdcard/Download/many && cd /sdcard/Download/many && seq 1 3000 | sed 's/.*/song&.mp3/' | xargs touch && seq 1 60 | sed 's/.*/sub&/' | xargs mkdir -p && for i in $(seq 1 60); do touch sub$i/a.mp3; done"], timeout=300)
    say("made", adb("shell", "ls /sdcard/Download/many | wc -l").strip())
    js("document.getElementById('cxFolder').click();'ok'"); time.sleep(3)
    js("window.__tl=0;window.__tc=0;var o=window.__fmList,c=window.__fmCounts;window.__fmList=function(j,r){o(j,r);window.__tl=performance.now()-window.__t0};window.__fmCounts=function(j,r){c(j,r);window.__tc=performance.now()-window.__t0};window.__t0=performance.now();window.__fmGoTest('/storage/emulated/0/Download/many');'ok'")
    time.sleep(6)
    say("browser 3060 items: list shown ms", js("Math.round(window.__tl)"), "| folder counts ms", js("Math.round(window.__tc)"), "| rows", js("document.getElementById('fmList').children.length"))
    js("document.getElementById('fmClose').click();'ok'")
except Exception as ex:
    say("browser speed error", repr(ex))

# 8 song parts from a 20-minute fragmented M4A (as YouTube / DASH downloads are), timed
try:
    import subprocess
    adb("shell", "logcat", "-c")
    adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/frag.m4a", "-t", "audio/mp4", "-n", "com.mymusic.cutter/.MainActivity")
    for k in range(20):
        time.sleep(1); d = js("document.getElementById('videoDuration').textContent")
        if d and d not in ("00:00", "0:00"): break
    js("window.__mmSetMarks([[0,'s'],[149.5,'e'],[149.51,'s'],[299.5,'e'],[299.51,'s'],[449.5,'e'],[449.51,'s'],[599.5,'e'],[599.51,'s'],[749.5,'e'],[749.51,'s'],[899.5,'e'],[899.51,'s'],[1049.5,'e'],[1049.51,'s'],[1200,'e']])")
    t0 = time.time(); js("document.getElementById('saveParts').click();'ok'"); n = ""
    for k in range(300):
        time.sleep(1); n = js("document.getElementById('cutterNote').textContent")
        if n and ("Saved" in n or "failed" in n or "Could not" in n): break
    say("fragmented m4a 8 parts save s", round(time.time() - t0, 1), n, "| duration", d)
    say("frag timing", adb("shell", "logcat -d -s MMCUT:I | tail -10"))
except Exception as ex:
    say("frag error", repr(ex))

# speed of saving a long video part, compared with a plain file copy on the same phone
try:
    adb("push", "/tmp/fast.mp4", "/sdcard/Download/big.mp4")
    say("big size", adb("shell", "ls -l /sdcard/Download/big.mp4").strip())
    t0 = time.time(); adb("shell", "cp /sdcard/Download/big.mp4 /sdcard/Download/bigcopy.mp4"); say("plain copy s", round(time.time() - t0, 1)); adb("shell", "rm /sdcard/Download/bigcopy.mp4")
    adb("shell", "logcat", "-c")
    adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/big.mp4", "-t", "video/mp4", "-n", "com.mymusic.cutter/.MainActivity")
    time.sleep(8)
    for k in range(20):
        time.sleep(1); d = js("document.getElementById('videoDuration').textContent")
        if d and d not in ("00:00", "0:00"): break
    say("big duration", d, js("window.__mmSetMarks([[1,'s'],[1190,'e']])"), js("JSON.stringify(window.__mmMarks())"))
    # ◀◀ / ▶▶: taps pause and move 1 s each, play again 1 s later; hold plays at 10x with sound
    try:
        P = "(function(id,ty){var b=document.getElementById(id);b.dispatchEvent(new PointerEvent(ty,{bubbles:true,pointerId:7}));return 'ok'})"
        V = "document.getElementById('cutterPos').textContent+' '+document.getElementById('cxPlay').textContent+' '+document.getElementById('videoCurrent').textContent"
        js("document.getElementById('cxPlay').click();'ok'"); time.sleep(2)
        t0v = js(V)
        for k in range(5): js(P + "('stepFwd','pointerdown')"); js(P + "('stepFwd','pointerup')"); time.sleep(0.12)
        time.sleep(0.3); a1 = js(V); time.sleep(1.6); a2 = js(V)
        say("step taps x5", t0v, "->", a1, "-> 1 s later", a2)
        js(P + "('stepFwd','pointerdown')"); time.sleep(0.6); h1 = js(V); time.sleep(2.0); h2 = js(V); js(P + "('stepFwd','pointerup')"); time.sleep(0.5); h3 = js(V)
        say("hold fwd 2.6 s", h1, "->", h2, "-> released", h3)
        js(P + "('stepBack','pointerdown')"); time.sleep(2.4); b2 = js(V); js(P + "('stepBack','pointerup')"); time.sleep(0.5); b3 = js(V)
        say("hold back 2.4 s", b2, "-> released", b3)
        js("document.getElementById('shMute').click();'ok'"); time.sleep(0.8); shot("cx_hold_settings")
        say("hold settings box", js("(document.getElementById('shBox')||{}).innerText||'none'"))
        js("document.getElementById('shMuteIn').checked=true;document.getElementById('shMuteIn').dispatchEvent(new Event('change'));document.getElementById('shOk').click();'ok'"); time.sleep(0.5)
        say("hold button", js("document.getElementById('shMute').textContent"))
        js(P + "('stepFwd','pointerdown')"); time.sleep(2.4); m2 = js(V); js(P + "('stepFwd','pointerup')"); time.sleep(0.6); m3 = js(V)
        say("muted hold fwd 2.4 s", b3, "->", m2, "-> released", m3)
        js(P + "('stepBack','pointerdown')"); time.sleep(1.0); m4 = js(V); time.sleep(1.4); m5 = js(V); js(P + "('stepBack','pointerup')"); time.sleep(0.6); m6 = js(V)
        say("muted hold back 2.4 s", m3, "->", m4, "->", m5, "-> released", m6, js("document.getElementById('shMute').textContent"))
        js("localStorage.setItem('mmShMute','0');'ok'")
        js(P + "('stepFwd','pointerdown')"); time.sleep(0.2); shot("cx_buttons_pressed"); js(P + "('stepFwd','pointerup')")
    except Exception as e:
        say("step test error", e)
    t0 = time.time(); js("document.getElementById('saveParts').click();'ok'"); n = ""
    for k in range(240):
        time.sleep(1); n = js("document.getElementById('cutterNote').textContent")
        if n and ("Saved" in n or "failed" in n or "Could not" in n): break
    say("big video part save s", round(time.time() - t0, 1), n)
    say("cut timing", adb("shell", "logcat -d -s MMCUT:I | tail -5"))
    # 8 parts in one go (as the song search makes them), timed the same way
    adb("shell", "logcat", "-c")
    js("window.__mmSetMarks([[0,'s'],[149.5,'e'],[149.51,'s'],[299.5,'e'],[299.51,'s'],[449.5,'e'],[449.51,'s'],[599.5,'e'],[599.51,'s'],[749.5,'e'],[749.51,'s'],[899.5,'e'],[899.51,'s'],[1049.5,'e'],[1049.51,'s'],[1200,'e']])")
    t0 = time.time(); js("document.getElementById('saveParts').click();'ok'"); n = ""
    for k in range(240):
        time.sleep(1); n = js("document.getElementById('cutterNote').textContent")
        if n and ("Saved" in n or "failed" in n or "Could not" in n): break
    say("big video 8 parts save s", round(time.time() - t0, 1), n)
    say("8 parts timing", adb("shell", "logcat -d -s MMCUT:I | tail -10"))
    # the saved part must open and play in the app itself
    part = [l.strip() for l in adb("shell", "find '/sdcard/Movies' '/sdcard/Download/Media Center' -name '*big*'").splitlines() if l.strip()]
    say("big part files", part)
    if part:
        adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file://" + part[0].replace(" ", "%20"), "-t", "video/mp4", "-n", "com.mymusic.cutter/.MainActivity")
        time.sleep(8)
        say("big part opens", js("document.getElementById('videoTitle').textContent+' | '+document.getElementById('videoCurrent').textContent+' / '+document.getElementById('videoDuration').textContent"))
        r = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration:stream=codec_name", "-of", "csv=p=0", "/dev/stdin"], input=subprocess.run(["adb", "exec-out", "cat", part[0]], capture_output=True).stdout, capture_output=True, timeout=120)
        say("big part probe", r.stdout.decode()[:200], r.stderr.decode()[:200])
except Exception as ex:
    say("big save error", repr(ex))

# extras (all five on while playing), then the earphone / Bluetooth play-pause key
try:
    pos = lambda: js("document.getElementById('cutterPos').textContent")
    btn = lambda: js("(()=>{var b=document.getElementById('videoPlay');return b?b.textContent:''})()")
    say("extras on", js("(()=>{document.querySelectorAll('#eqExtras [data-x]').forEach(function(b){if(b.getAttribute('aria-pressed')!=='true')b.click()});return [...document.querySelectorAll('#eqExtras [data-x]')].map(b=>b.getAttribute('aria-pressed')).join(',')})()"), "out:", js("MYmusicNativePlayer.outputKind()"))
    a = pos(); time.sleep(4); say("extras playing", a, "->", pos(), "meter", js("MYmusicNativePlayer.limiterMeter()"))
    t0 = pos(); js("MYmusicNativePlayer.setSpeed(10)"); time.sleep(4); t1 = pos(); js("MYmusicNativePlayer.setSpeed(8)"); time.sleep(3); t2 = pos(); js("MYmusicNativePlayer.setSpeed(1)"); time.sleep(3)
    say("speed 10x/8x/1x", t0, "->", t1, "->", t2, "->", pos())
    say("extras off", js("(()=>{document.querySelectorAll('#eqExtras [data-x]').forEach(function(b){if(b.getAttribute('aria-pressed')==='true')b.click()});return 'ok'})()"))
    b0 = btn(); adb("shell", "input", "keyevent", "85"); time.sleep(2); b1 = btn(); adb("shell", "input", "keyevent", "85"); time.sleep(2)
    say("media key play/pause", b0, "->", b1, "->", btn(), "| session:", "MYmusicCutter" in adb("shell", "dumpsys", "media_session"))
    say("banner off", js("MYmusicNativePlayer.setBanner(false);'ok'")); time.sleep(1.5)
    nd = adb("shell", "dumpsys", "notification"); say("hidden channel in use:", "playback_hidden" in nd[nd.find("pkg=com.mymusic.cutter"):][:3000] if "pkg=com.mymusic.cutter" in nd else "no notif")
    say("banner on", js("MYmusicNativePlayer.setBanner(true);'ok'")); time.sleep(1.5)
    say("dnd allowed:", js("MYmusicNativePlayer.dndAllowed()"))
except Exception as ex:
    say("extras test error", repr(ex))

# fast song finder (several cores): cassette (raw AAC) and a 7.6-minute VBR MP3 without a seek table
for name, typ, expect in (("ytvideo.mkv", "video/x-matroska", "video + AC3 sound: s0 e127.5 s127.5 e257.5 s257.5 e390"), ("ytwebm.mp3", "audio/webm", "s0 e127.5 s127.5 e257.5 s257.5 e390"), ("cassette.aac", "audio/aac", "mid-silence: s0 e~127 s~127 e~256 s~256 end"), ("vbr3.mp3", "audio/mpeg", "s0 e152.5 s152.5 e307.5 s307.5 e460")):
    try:
        adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/" + name, "-t", typ, "-n", "com.mymusic.cutter/.MainActivity")
        time.sleep(8)
        t0 = time.time(); js("document.getElementById('findSongs').click();document.getElementById('spFind').click();'ok'")
        st = ""
        for k in range(360):
            time.sleep(0.5); st = js("document.getElementById('spStatus').textContent")
            if st and ("Found" in st or "No songs" in st or "Could not" in st): break
        say("fast finder", name, "in s", round(time.time() - t0, 1), st, "marks", js("JSON.stringify(window.__mmMarks())"), "| expected", expect, "| reader:", js("window.__mmFastInfo||'one part'"))
        js("document.getElementById('spClose').click();'ok'")
        if name == "ytvideo.mkv":   # video parts by stream copy
            js("document.getElementById('saveParts').click();'ok'"); t1 = time.time(); n = ""
            for k in range(90):
                time.sleep(1); n = js("document.getElementById('cutterNote').textContent")
                if n and ("parts" in n or "failed" in n or "Could not" in n): break
            say("mkv parts save in s", round(time.time() - t1, 1), n, "|", adb("shell", "logcat -d -s MMCUT:I | tail -4"))
        if name == "vbr3.mp3":   # MP3 parts: saved fast, each starting and ending in silence
            js("document.getElementById('saveParts').click();'ok'"); t1 = time.time(); n = ""
            for k in range(90):
                time.sleep(1); n = js("document.getElementById('cutterNote').textContent")
                if n and ("parts" in n or "failed" in n or "None" in n): break
            say("mp3 parts save in s", round(time.time() - t1, 1), n)
            import subprocess, glob, os
            pd = "/tmp/pulled_mp3"; os.makedirs(pd, exist_ok=True); adb("pull", "/sdcard/Download/Media Center/", pd)
            for f in sorted(glob.glob(pd + "/**/*vbr3*.mp3", recursive=True)):
                r = subprocess.run(["ffmpeg", "-hide_banner", "-i", f, "-af", "silencedetect=n=-50dB:d=0.3", "-f", "null", "-"], capture_output=True, text=True, timeout=120).stderr
                say("mp3 part sound", os.path.basename(f), [l.strip() for l in r.splitlines() if "Duration" in l][:1], [l.split("] ")[-1] for l in r.splitlines() if "silence_" in l])
    except Exception as ex:
        say("fast finder error", repr(ex))

# playlist: show-saved-parts option, long press rename box, rename + delete of the real file
try:
    say("cut list option", js("var o=document.querySelector('#mlSort option[value=\"opt-cutlist\"]');o?o.textContent:'missing'"))
    adb("push", "/tmp/vbr3.mp3", "/sdcard/Music/edit me test.mp3")
    adb("shell", "content", "call", "--method", "scan_volume", "--uri", "content://media", "--arg", "external_primary"); time.sleep(4)
    def tap_allow():
        for k in range(6):
            time.sleep(1.5); adb("shell", "uiautomator", "dump", "/sdcard/ui.xml"); x = adb("shell", "cat", "/sdcard/ui.xml")
            import re as _re
            m = _re.search(r'text="(Allow|ALLOW|Delete|DELETE|Move to trash)"[^>]*bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', x)
            if m:
                adb("shell", "input", "tap", str((int(m.group(2)) + int(m.group(4))) // 2), str((int(m.group(3)) + int(m.group(5))) // 2)); return m.group(1)
        return "no box"
    js("window.__ed=null;window.__mmEditDone0=window.__mmEditDone;window.__mmEditDone=function(j,r){window.__ed=r;window.__mmEditDone0&&window.__mmEditDone0(j,r)};MYmusicEdit.rename('file:///sdcard/Music/edit me test.mp3','renamed ok.mp3',900);'ok'")
    time.sleep(2); r1 = js("JSON.stringify(window.__ed)"); box = "" if r1 and r1 != "null" else tap_allow(); time.sleep(3)
    say("rename result", js("JSON.stringify(window.__ed)"), "| allow box:", box, "| files:", adb("shell", "ls", "/sdcard/Music/").replace("\n", " "))
    js("window.__ed=null;MYmusicEdit.delete('file:///sdcard/Music/renamed ok.mp3',901);'ok'")
    time.sleep(2); r2 = js("JSON.stringify(window.__ed)"); box = "" if r2 and r2 != "null" else tap_allow(); time.sleep(3)
    say("delete result", js("JSON.stringify(window.__ed)"), "| allow box:", box, "| files:", adb("shell", "ls", "/sdcard/Music/").replace("\n", " "))
    # hold 0.3 s on a playlist name: a text box (no extension); Enter renames the file at once
    say("hold", js("""(function(){var b=document.querySelector('#mlItems .ml-name');if(!b)return 'no rows';b.dispatchEvent(new MouseEvent('mousedown',{bubbles:true,clientX:5,clientY:5}));return 'down'})()"""))
    time.sleep(0.6)
    say("rename box", js("""(function(){document.querySelector('#mlItems .ml-name').dispatchEvent(new MouseEvent('mouseup',{bubbles:true}));var i=document.querySelector('.ml-ren');return i?i.value:'no box'})()"""))
except Exception as ex:
    say("playlist edit test error", repr(ex))

# new formats: Opus sound and WebM video opened with "Open with"
try:
    for f, t in (("tone.opus", "application/octet-stream"), ("clip.webm", "video/webm")):
        adb("shell", "am", "start", "-a", "android.intent.action.VIEW", "-d", "file:///sdcard/Download/" + f, "-t", t, "-n", "com.mymusic.cutter/.MainActivity")
        time.sleep(6); a1 = js("document.getElementById('cutterPos').textContent"); time.sleep(4)
        say("format", f, "pos", a1, "->", js("document.getElementById('cutterPos').textContent"))
except Exception as ex:
    say("format test error", repr(ex))

# notification: one slim line with our own Play/Pause and Exit buttons; Exit closes the app
try:
    import re
    def node_center(xml, rid):
        m = re.search(r'resource-id="com.mymusic.cutter:id/' + rid + r'"[^>]*bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', xml)
        if not m: return None
        a, b, c, d = map(int, m.groups()); return ((a + c) // 2, (b + d) // 2)
    def shade():
        adb("shell", "cmd", "statusbar", "expand-notifications"); time.sleep(2)
        adb("shell", "uiautomator", "dump", "/sdcard/ui.xml"); return adb("shell", "cat", "/sdcard/ui.xml")
    x = shade(); shot("notif")
    say("notif nodes", {k: node_center(x, k) for k in ("nTitle", "nToggle", "nExit")})
    say("notif default view: our row", "com.mymusic.cutter:id/nExit" in x, "| system title-only view:", 'text="cassette"' in x and "nTitle" not in x)
    if "nExit" not in x:   # try expanding / collapsing by tapping the chevron, see what each state shows
        m = re.search(r'resource-id="android:id/expand_button"[^>]*bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', x)
        if m:
            a, b, c, d = map(int, m.groups()); adb("shell", "input", "tap", str((a + c) // 2), str((b + d) // 2)); time.sleep(1.5)
            adb("shell", "uiautomator", "dump", "/sdcard/ui.xml"); x = adb("shell", "cat", "/sdcard/ui.xml"); shot("notif2")
            say("after chevron tap: our row", "com.mymusic.cutter:id/nExit" in x)
    ch = adb("shell", "dumpsys", "notification")
    i = ch.find("playback_line"); say("channel", ch[i:i + 300].replace("\n", " ") if i >= 0 else "not found")
    # lock screen: turn the screen off and on, look for the banner on the keyguard
    adb("shell", "locksettings", "set-disabled", "false")
    adb("shell", "cmd", "statusbar", "collapse"); adb("shell", "input", "keyevent", "223"); time.sleep(2); adb("shell", "input", "keyevent", "224"); time.sleep(3)
    adb("shell", "uiautomator", "dump", "/sdcard/lk.xml"); lk = adb("shell", "cat", "/sdcard/lk.xml"); shot("lockscreen")
    say("lock screen: keyguard", "keyguard" in lk.lower() or "lock" in lk.lower(), "| banner shown:", "com.mymusic.cutter:id/nTitle" in lk, "| exit shown:", "com.mymusic.cutter:id/nExit" in lk)
    adb("shell", "wm", "dismiss-keyguard"); adb("shell", "input", "keyevent", "82"); time.sleep(2)
    x = shade()
    t = node_center(x, "nToggle")
    if t:
        before = js("(()=>{var b=document.getElementById('videoPlay');return b?b.textContent:''})()")
        adb("shell", "input", "tap", str(t[0]), str(t[1])); time.sleep(2)
        say("toggle via notification", before, "->", js("(()=>{var b=document.getElementById('videoPlay');return b?b.textContent:''})()"))
        x = shade()
    e = node_center(x, "nExit")
    if e:
        adb("shell", "input", "tap", str(e[0]), str(e[1])); time.sleep(3)
        say("after Exit", "app process:", adb("shell", "pidof", "com.mymusic.cutter").strip() or "-",
            "activity on top:", "com.mymusic.cutter" in adb("shell", "dumpsys", "activity", "activities").split("mResumedActivity")[-1][:300],
            "notif left:", "pkg=com.mymusic.cutter" in adb("shell", "dumpsys", "notification"))
    else:
        say("Exit button not found in shade")
    adb("shell", "cmd", "statusbar", "collapse")
except Exception as ex:
    say("notif test error", repr(ex))
