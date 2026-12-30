import java.util.Properties

buildscript { dependencies { classpath(libs.kotlin.gradle) } }   // the Android plugin's own Kotlin, at this version
plugins {
    alias(libs.plugins.android)
    alias(libs.plugins.compose)
}

// Outputs stay out of the repository: tools/android-app.sh says where, and has put the native parts there.
val out = providers.environmentVariable("PURPLISH_APP_OUT").orNull
    ?: throw GradleException("Build with tools/android-app.sh: it sets PURPLISH_APP_OUT and stages the libraries.")
layout.buildDirectory = file("$out/gradle")

// One version for every Purplish app: the iPhone app's.
val info = providers.fileContents(layout.projectDirectory.file("../ios/Info.plist")).asText.get()
fun plist(key: String) = Regex("<key>$key</key>\\s*<string>([^<]+)</string>").find(info)!!.groupValues[1]

// The release key (BUILDING-ANDROID.md): storeFile, storePassword, keyAlias, keyPassword. Without it, the debug key.
val signingFile = providers.environmentVariable("PURPLISH_ANDROID_SIGNING").orNull?.let { file(it) }
val signing = signingFile?.let { f -> Properties().apply { f.inputStream().use { load(it) } } }

android {
    namespace = "org.purplish.app"
    compileSdk = 36
    buildToolsVersion = "36.1.0"
    defaultConfig {
        applicationId = "org.purplish.app"
        minSdk = 30
        targetSdk = 36
        versionCode = plist("CFBundleVersion").toInt()
        versionName = plist("CFBundleShortVersionString")
    }
    lint { checkReleaseBuilds = false }   // lint is a download of its own
    sourceSets.getByName("main") {   // staged by apprt/android/build.sh
        jniLibs.srcDir("$out/native/build/apk/lib")
        assets.srcDir("$out/native/build/assets")
    }
    signingConfigs.getByName("debug") {
        providers.environmentVariable("KEYSTORE").orNull?.let { storeFile = file(it) }
    }
    signing?.let { key ->
        signingConfigs.create("release") {
            storeFile = signingFile!!.absoluteFile.parentFile.resolve(key.getProperty("storeFile"))   // or an absolute path
            storePassword = key.getProperty("storePassword")
            keyAlias = key.getProperty("keyAlias")
            keyPassword = key.getProperty("keyPassword")
        }
    }
    buildTypes {
        release {
            isMinifyEnabled = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard.pro")
            signingConfig = signingConfigs.getByName(if (signing != null) "release" else "debug")
        }
    }
    buildFeatures { compose = true; aidl = true }
    packaging {
        jniLibs {
            useLegacyPackaging = true   // libcorelaunch.so opens its neighbours by path
            keepDebugSymbols += "**/*.so"   // build.sh has stripped what should be
            excludes += listOf("lib/armeabi-v7a/**", "lib/x86/**", "lib/x86_64/**")   // AndroidX has a library for each
        }
    }
    compileOptions { sourceCompatibility = JavaVersion.VERSION_17; targetCompatibility = JavaVersion.VERSION_17 }
}

dependencies {
    implementation(platform(libs.compose.bom))
    implementation(libs.compose.ui)
    implementation(libs.compose.foundation)
    implementation(libs.compose.material3)
    implementation(libs.compose.icons)
    implementation(libs.activity.compose)
    implementation(libs.lifecycle.compose)
    // Google's Filament, which draws the phone in 3D (tools/android-3d.sh). Its classes and not its .aar files: those ask
    // for compileSdk 37 whatever of them is used, and nothing used here needs it.
    implementation(files("$out/native/build/filament/filament-android.jar", "$out/native/build/filament/gltfio-android.jar"))
}
