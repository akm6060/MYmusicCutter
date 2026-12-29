# The page calls these through the WebView bridge
-keepclassmembers class * { @android.webkit.JavascriptInterface <methods>; }
-keepattributes JavascriptInterface,*Annotation*
# C++ sound engine entry points are looked up by name
-keep class com.mymusic.cutter.FxNative { *; }
-keep class com.mymusic.cutter.PlaybackService$NotifReceiver { *; }
# film-sound decoder: found by name at run time, and its C code calls back into these classes
-keep class androidx.media3.decoder.ffmpeg.** { *; }
-keep class androidx.media3.decoder.** { native <methods>; }
# picture effects: the player looks these factories up by name
-keep class androidx.media3.effect.DefaultVideoFrameProcessor$Factory$Builder { *; }
-keep class androidx.media3.effect.DefaultVideoFrameProcessor$Factory { *; }
-keep class androidx.media3.effect.PreviewingSingleInputVideoGraph$Factory { *; }
-dontwarn org.checkerframework.**
-dontwarn com.google.errorprone.**
# FFmpeg stream copy: native entry point and the progress method it calls back
-keep class com.mymusic.cutter.FfRemux { *; }
-keep class com.mymusic.cutter.FfRemux$Progress { *; }
-keep class * implements com.mymusic.cutter.FfRemux$Progress { *; }
# AK Audio Plus engine: JNI names must stay
-keep class com.arvind.akaudioplus.Nat { *; }
-keep class com.mymusic.cutter.PlusFx { *; }
