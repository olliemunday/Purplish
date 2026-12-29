buildscript { dependencies { classpath(libs.kotlin.gradle) } }   // the Android plugin's own Kotlin, at this version
plugins {
    alias(libs.plugins.android)
    alias(libs.plugins.compose)
}

// Outputs stay out of the repository: tools/android-app.sh says where, and has put the native parts there.
val out = providers.environmentVariable("PURPLISH_APP_OUT").orNull
    ?: throw GradleException("Build with tools/android-app.sh: it sets PURPLISH_APP_OUT and stages the libraries.")
layout.buildDirectory = file("$out/gradle")

android {
    namespace = "org.purplish.app"
    compileSdk = 36
    buildToolsVersion = "36.1.0"
    defaultConfig {
        applicationId = "org.purplish.app"
        minSdk = 30
        targetSdk = 36
        versionCode = 1
        versionName = "0.1"
    }
    lint { checkReleaseBuilds = false }   // lint is a download of its own
    sourceSets.getByName("main") {   // staged by apprt/android/build.sh
        jniLibs.srcDir("$out/native/build/apk/lib")
        assets.srcDir("$out/native/build/assets")
    }
    signingConfigs.getByName("debug") {
        providers.environmentVariable("KEYSTORE").orNull?.let { storeFile = file(it) }
    }
    buildTypes {
        release {
            isMinifyEnabled = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard.pro")
            signingConfig = signingConfigs.getByName("debug")   // until there is a release key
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
