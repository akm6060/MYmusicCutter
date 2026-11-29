# The page calls these through the WebView bridge
-keepclassmembers class * { @android.webkit.JavascriptInterface <methods>; }
-keepattributes JavascriptInterface
# The C++ engine calls nothing back, but its entry points are looked up by name
-keep class com.mymusic.cutter.FxNative { native <methods>; *; }
-keep class com.arvind.audiostudio.PlaybackService$NotifReceiver { *; }
