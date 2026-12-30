# Called from native code by name (src/main/cpp).
-keepclasseswithmembernames,includedescriptorclasses class org.purplish.app.** { native <methods>; }

# Filament's own rules: what its native code reaches by name.
-keep class com.google.android.filament.proguard.UsedBy*
-keep @com.google.android.filament.proguard.UsedBy* class * { <init>(); }
-keepclassmembers class * { @com.google.android.filament.proguard.UsedBy* *; }
