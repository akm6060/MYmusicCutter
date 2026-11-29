#!/bin/bash
# Audio Studio on the emulator: install, play a song, use the equalizer, try a video (must be refused).
OUT=/tmp/uitest; mkdir -p $OUT
PKG=com.arvind.audiostudio
python3 -m http.server 8000 --directory /tmp </dev/null >/dev/null 2>&1 &
HTTP_PID=$!
sleep 45
adb shell getprop ro.build.version.sdk > $OUT/sdk.txt
adb install -r -g app/build/outputs/apk/debug/app-debug.apk > $OUT/install.txt 2>&1
adb push /tmp/cassette.aac /sdcard/Download/cassette.aac
adb push /tmp/song.mp3 /sdcard/Download/song.mp3
adb push /tmp/t.mp4 /sdcard/Download/t.mp4
adb shell pm grant $PKG android.permission.POST_NOTIFICATIONS || true
adb logcat -G 16M || true
adb logcat -c
adb shell am start -a android.intent.action.VIEW -d http://10.0.2.2:8000/song.mp3 -t audio/mpeg -n $PKG/com.mymusic.cutter.MainActivity
sleep 15
python3 ci/as_drive.py $OUT 2>> $OUT/drive_err.txt || echo "driver failed" >> $OUT/drive.txt
adb logcat -d > $OUT/logcat.txt
grep -E "MMP|ANR|FATAL|AndroidRuntime" $OUT/logcat.txt > $OUT/logcat_short.txt || true
kill $HTTP_PID 2>/dev/null
exit 0
