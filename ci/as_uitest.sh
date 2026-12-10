#!/bin/bash
# Audio Studio 2 on the emulator: open a song, browse and add a folder's songs, A-B, sound page, background.
OUT=/tmp/uitest; mkdir -p $OUT
PKG=com.arvind.audiostudio
python3 -m http.server 8000 --directory /tmp </dev/null >/dev/null 2>&1 &
HTTP_PID=$!
sleep 45
adb shell getprop ro.build.version.sdk > $OUT/sdk.txt
adb install -r -g app/build/outputs/apk/release/app-release.apk > $OUT/install.txt 2>&1
adb push /tmp/cassette.aac /sdcard/Download/cassette.aac
adb push /tmp/song.mp3 /sdcard/Download/song.mp3
for f in opustone.opus webmtone.webm clip.webm; do adb push /tmp/$f /sdcard/Download/$f; done
adb shell pm grant $PKG android.permission.POST_NOTIFICATIONS || true
adb shell pm grant $PKG android.permission.READ_EXTERNAL_STORAGE || true
adb shell pm grant $PKG android.permission.READ_MEDIA_AUDIO || true; adb shell pm grant $PKG android.permission.READ_MEDIA_VIDEO || true
adb shell cmd notification allow_dnd $PKG || true
adb logcat -G 16M || true
adb logcat -c
( adb logcat -v time > $OUT/logcat_live.txt 2>&1 ) &
LC_PID=$!
( while true; do sleep 15; { date +%T; timeout 10 adb shell "top -b -n 1 | head -14; cat /proc/meminfo | head -4"; } >> $OUT/mon.txt 2>&1; done ) &
MON_PID=$!
adb shell am start -a android.intent.action.VIEW -d http://10.0.2.2:8000/song.mp3 -t audio/mpeg -n $PKG/.MainActivity
sleep 15
python3 ci/as_drive.py $OUT 2>> $OUT/drive_err.txt || echo "driver failed" >> $OUT/drive.txt
kill $MON_PID $LC_PID 2>/dev/null
timeout 30 adb logcat -d > $OUT/logcat.txt
grep -E "ANR|FATAL|AndroidRuntime|audiostudio" $OUT/logcat.txt | head -300 > $OUT/logcat_short.txt || true
kill $HTTP_PID 2>/dev/null
exit 0
