import org.gradle.api.file.Directory
import org.gradle.api.provider.Provider
import org.gradle.api.tasks.Exec
import org.gradle.api.tasks.Sync
import org.gradle.api.tasks.bundling.Zip
import org.maplibre.nativeffi.gradle.AndroidTarget
import org.maplibre.nativeffi.gradle.HostPlatform
import org.maplibre.nativeffi.gradle.catalogVersionInt
import org.maplibre.nativeffi.gradle.nativeInstall
import org.maplibre.nativeffi.gradle.registerLocalBuildVerification
import org.maplibre.nativeffi.gradle.requiredEnvironmentVariable

val hostPlatform = HostPlatform.current()
val androidApiLevel = catalogVersionInt("android-minSdk")
val androidNdkVersion = requiredEnvironmentVariable("MLN_FFI_ANDROID_NDK_VERSION")
val androidBackend =
  AndroidTarget.parseBackend(
    providers.gradleProperty("maplibre.android.backend").getOrElse(AndroidTarget.DEFAULT_BACKEND),
  )
val androidTargets =
  AndroidTarget.parseAbis(
    providers.gradleProperty("maplibre.android.abis").getOrElse(AndroidTarget.DEFAULT_ABIS),
  )
@Suppress("UNCHECKED_CAST")
val androidSdkDirectory =
  extensions.extraProperties["maplibreAndroidSdkDirectory"] as Provider<Directory>
val androidNdkPrebuilt = androidSdkDirectory.map {
  it.dir("ndk/$androidNdkVersion/toolchains/llvm/prebuilt/${hostPlatform.androidNdkPrebuiltTag}")
}
// Resolve the NOTICE from the SDK Gradle selected. ANDROID_HOME can point at a different SDK.
val androidNdkNotice = androidSdkDirectory.map { it.file("ndk/$androidNdkVersion/NOTICE") }
val repositoryRoot = rootProject.layout.projectDirectory.asFile

val androidSdkPackages =
  tasks.register<Exec>("androidSdkPackages") {
    group = "build setup"
    description = "Installs the pinned packages into the SDK selected by Gradle."
    workingDir(repositoryRoot)
    commandLine(
      "mise",
      "run",
      "//:android-sdk-packages",
      "--sdk-root",
      androidSdkDirectory.get().asFile.absolutePath,
    )
  }

val checkedInCHeaders = rootProject.layout.projectDirectory.dir("include")
// The JNI shim: the hand-written runtime and the declarations tools/bindgen generates.
val jniSources = layout.projectDirectory.dir("src/androidMain/jni")
// The C API library ships in the backend runtime AARs; the JNI shim is private to this
// binding and ships in this module's AAR.
val packagedAndroidRuntimeLibs = layout.buildDirectory.dir("generated/jniLibs/runtime")
@Suppress("UNCHECKED_CAST")
val packagedAndroidBindingLibs =
  extensions.extraProperties["maplibreAndroidBindingLibsDirectory"] as Provider<Directory>
val packageAndroidRuntimeLibraries =
  tasks.register("packageAndroidRuntimeLibraries") {
    group = "build"
    description = "Packages the MapLibre C library for the Android runtime AARs."
  }

val packageAndroidBindingLibraries =
  tasks.register("packageAndroidBindingLibraries") {
    group = "build"
    description = "Packages the JNI shim for the Android binding AAR."
  }

val packageAndroidNativeLibraries =
  tasks.register("packageAndroidNativeLibraries") {
    group = "build"
    description = "Packages every Android native library this repository publishes."
    dependsOn(packageAndroidRuntimeLibraries, packageAndroidBindingLibraries)
  }

// The shim is built with the NDK and links its runtime objects, so this AAR carries the
// NDK's notice.
tasks.withType<Zip>().configureEach {
  if (name == "bundleAndroidMainAar") {
    dependsOn(androidSdkPackages)
    from(androidNdkNotice) { into("META-INF/licenses/android-ndk") }
  }
}

androidTargets.forEach { target ->
  val install = nativeInstall(target.targetPlatform, androidBackend)
  val verifyLocalBuild =
    registerLocalBuildVerification("verifyAndroid${target.taskSuffix}LocalBuild", install)
  packageAndroidRuntimeLibraries.configure { dependsOn(verifyLocalBuild) }
  packageAndroidBindingLibraries.configure { dependsOn(verifyLocalBuild) }
  val installDir = install.prefix ?: return@forEach
  val targetRoot = layout.buildDirectory.dir("android-native/$androidBackend/${target.cargoTarget}")
  val runtimePackageDir = packagedAndroidRuntimeLibs.map {
    it.dir("$androidBackend/${target.cargoTarget}")
  }
  val bindingPackageDir = packagedAndroidBindingLibs.map { it.dir(target.cargoTarget) }
  val nativeLibrary = installDir.resolve("lib/libmaplibre-native-c.so")
  val jniLibrary = targetRoot.map { it.file("jni/libmaplibre-native-ffi-jni.so") }
  val ndkCompiler = androidNdkPrebuilt.map {
    it.file("bin/${target.ndkCompilerName(androidApiLevel)}${hostPlatform.androidNdkCommandSuffix}")
  }

  val androidExportsFile = rootProject.file("cmake/platform/android_exports.txt")
  val rawGeneratedJniFile = jniSources.file("mln_jni_generated.c").asFile
  val filteredGeneratedJni = targetRoot.map { it.file("generated/mln_jni_generated_slim.c") }

  val buildJni =
    tasks.register<Exec>("buildAndroidJni${target.taskSuffix}") {
      group = "build"
      description = "Builds the Android ${target.ndkAbi} JNI shim."
      dependsOn(androidSdkPackages, verifyLocalBuild)
      inputs.dir(jniSources).withPropertyName("jniSources")
      inputs.file(androidExportsFile).withPropertyName("androidExports")
      inputs.dir(checkedInCHeaders).withPropertyName("maplibreNativeCHeaders")
      inputs.file(nativeLibrary).withPropertyName("maplibreNativeCLibrary")
      inputs.file(ndkCompiler).withPropertyName("androidNdkCompiler")
      outputs.file(jniLibrary)
      doFirst {
        jniLibrary.get().asFile.parentFile.mkdirs()
        val slimOut = filteredGeneratedJni.get().asFile
        slimOut.parentFile.mkdirs()
        val exported =
          androidExportsFile.readLines().map(String::trim).filter(String::isNotEmpty).toSet()
        val raw = rawGeneratedJniFile.readText()
        val entryRegex =
          Regex("""\s*\{"(mln_[a-z0-9_]+)",\s*"[^"]+",\s*\(void\*\)mln_[a-z0-9_]+\},""")
        val filterTable = { block: String ->
          entryRegex.replace(block) { match ->
            if (match.groupValues[1] in exported) match.value else ""
          }
        }
        val methodsStart = raw.indexOf("const JNINativeMethod mln_jni_methods[]")
        val upcallsStart = raw.indexOf("static mln_jni_upcall ", methodsStart)
        var upcallsBlock = raw.substring(upcallsStart)
        if ("mln_resource_transform_request_release" !in exported) {
          upcallsBlock =
            upcallsBlock
              .replace("  &mln_jni_resourceTransformCallback_upcall,\n", "")
              .replace("  (void*)mln_jni_resourceTransformCallback,\n", "")
        }
        val filtered =
          raw.substring(0, methodsStart) +
            filterTable(raw.substring(methodsStart, upcallsStart)) +
            upcallsBlock
        slimOut.writeText(filtered)
      }
      executable(ndkCompiler.get().asFile)
      args(
        "-std=c11",
        "-Oz",
        "-flto",
        "-ffunction-sections",
        "-fdata-sections",
        "-fno-unwind-tables",
        "-fno-asynchronous-unwind-tables",
        "-shared",
        "-fPIC",
        "-fvisibility=hidden",
        "-Wall",
        "-Wno-unused-function",
        "-Werror",
        "-I${checkedInCHeaders.asFile}",
        "-I${jniSources.asFile}",
        jniSources.file("mln_jni.c").asFile,
        filteredGeneratedJni.get().asFile,
        "-L${installDir.resolve("lib")}",
        "-lmaplibre-native-c",
        "-llog",
        "-ldl",
        "-fuse-ld=lld",
        "-Wl,--no-undefined",
        "-Wl,--gc-sections",
        "-Wl,--icf=all",
        "-Wl,-s",
        // Android 15 devices may use 16 KB pages.
        "-Wl,-z,max-page-size=16384",
        "-o",
        jniLibrary.get().asFile,
      )
    }

  val packageRuntimeTarget =
    tasks.register<Sync>("packageAndroidRuntimeLibraries${target.taskSuffix}") {
      description = "Packages the Android ${target.ndkAbi} MapLibre C library."
      dependsOn(verifyLocalBuild)
      into(runtimePackageDir)
      from(nativeLibrary) { into(target.ndkAbi) }
    }

  val packageBindingTarget =
    tasks.register<Sync>("packageAndroidBindingLibraries${target.taskSuffix}") {
      description = "Packages the Android ${target.ndkAbi} JNI shim."
      dependsOn(buildJni)
      into(bindingPackageDir)
      from(jniLibrary) { into(target.ndkAbi) }
    }

  packageAndroidRuntimeLibraries.configure { dependsOn(packageRuntimeTarget) }
  packageAndroidBindingLibraries.configure { dependsOn(packageBindingTarget) }
}
