#!/bin/bash
# Runs on the emulator: install, open a test video, drive the buttons, collect screenshots + logs.
OUT=/tmp/uitest; mkdir -p $OUT
python3 -m http.server 8000 --directory /tmp </dev/null >/dev/null 2>&1 &
HTTP_PID=$!
sleep 45
adb uninstall com.mymusic.cutter >/dev/null 2>&1; adb install -r -g app/build/outputs/apk/release/app-release.apk
adb push /tmp/t.mp4 /sdcard/Download/t.mp4
adb push /tmp/tone.opus /sdcard/Download/tone.opus
adb push /tmp/vbr3.mp3 /sdcard/Download/vbr3.mp3
adb push /tmp/clip.webm /sdcard/Download/clip.webm
adb push /tmp/cassette.aac /sdcard/Download/cassette.aac
adb push /tmp/album.mp3 /sdcard/Download/album.mp3
adb push /tmp/ytm4a.mp3 /sdcard/Download/ytm4a.mp3
adb push /tmp/ytwebm.mp3 /sdcard/Download/ytwebm.mp3
adb push /tmp/ytvideo.mkv /sdcard/Download/ytvideo.mkv
adb push /tmp/frag.m4a /sdcard/Download/frag.m4a
adb shell pm grant com.mymusic.cutter android.permission.POST_NOTIFICATIONS || true
adb logcat -G 16M || true
adb logcat -c
( adb logcat -v time > $OUT/logcat_live.txt 2>&1 ) &
LC_PID=$!
( while true; do sleep 15; { date +%T; timeout 10 adb shell "top -b -n 1 | head -14; cat /proc/meminfo | head -4"; } >> $OUT/mon.txt 2>&1; done ) &
MON_PID=$!
adb shell am start -a android.intent.action.VIEW -d file:///sdcard/Download/t.mp4 -t video/mp4 -n com.mymusic.cutter/.MainActivity
sleep 12
python3 ci/drive.py $OUT 2>> $OUT/drive_err.txt || echo "driver failed" >> $OUT/drive.txt
kill $MON_PID $LC_PID 2>/dev/null
timeout 30 adb logcat -d > $OUT/logcat.txt
grep -E "MMP|ANR|FATAL|AndroidRuntime|VideoFrameProcessor|ExoPlayerImpl" $OUT/logcat.txt > $OUT/logcat_short.txt || true
kill $HTTP_PID 2>/dev/null
exit 0
