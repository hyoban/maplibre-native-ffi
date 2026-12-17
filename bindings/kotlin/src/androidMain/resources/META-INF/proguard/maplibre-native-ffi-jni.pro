# The JNI shim registers surviving natives and looks up surviving upcalls by
# name when libmaplibre-native-ffi-jni.so loads, skipping members R8 removed.
-keepnames class org.maplibre.nativeffi.internal.c.C
-keepclassmembernames class org.maplibre.nativeffi.internal.c.C { native <methods>; }
-keepnames class org.maplibre.nativeffi.internal.c.Jni
-keepclassmembernames class org.maplibre.nativeffi.internal.c.Jni { native <methods>; }
-keepnames class org.maplibre.nativeffi.internal.memory.NativeMemory
-keepclassmembernames class org.maplibre.nativeffi.internal.memory.NativeMemory { native <methods>; }
-keepnames class org.maplibre.nativeffi.internal.c.Upcalls
-keepclassmembernames class org.maplibre.nativeffi.internal.c.Upcalls { public static <methods>; }
-keepnames class org.maplibre.nativeffi.internal.c.ThreadedUpcalls
-keepclassmembernames class org.maplibre.nativeffi.internal.c.ThreadedUpcalls { public static <methods>; }
-keep class org.maplibre.android.text.LocalGlyphRasterizer { *; }
