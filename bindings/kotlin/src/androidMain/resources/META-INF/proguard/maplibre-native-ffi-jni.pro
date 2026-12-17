# The JNI shim registers surviving natives and looks up surviving upcalls by
# name when libmaplibre-native-ffi-jni.so loads, skipping members R8 removed.
-keepnames class org.maplibre.nativeffi.internal.c.C
-keepclassmembernames class org.maplibre.nativeffi.internal.c.C { native <methods>; }
-keepnames class org.maplibre.nativeffi.internal.c.Jni
-keepclassmembernames class org.maplibre.nativeffi.internal.c.Jni { native <methods>; }
-keepnames class org.maplibre.nativeffi.internal.memory.NativeMemory
-keepclassmembernames class org.maplibre.nativeffi.internal.memory.NativeMemory { native <methods>; }
-keep class org.maplibre.nativeffi.internal.c.Upcalls {
  public static void completion(long, long);
  public static void completionRelease(long);
  public static void releaseRoot(long);
  public static void logHandlerCallback(long, int, int, long, long);
  public static void resourceRequestCancelHandlerCallback(long, long);
  public static void runtimeEventHandlerCallback(long, long);
  public static void resourceProviderCallback(long, long, long);
  public static void wakeCallback(long);
  public static void queueLockLock(long);
  public static void queueLockUnlock(long);
  public static void cameraTransitionHandlerCallback(long, long);
}
-keepnames class org.maplibre.nativeffi.internal.c.ThreadedUpcalls
-keepclassmembernames class org.maplibre.nativeffi.internal.c.ThreadedUpcalls { public static <methods>; }
-keep class org.maplibre.android.text.LocalGlyphRasterizer { *; }
