buildscript { dependencies { classpath(libs.kotlin.gradle) } }   // the Android plugin's own Kotlin, at this version
plugins {
    alias(libs.plugins.android)
    alias(libs.plugins.compose)
}

// Outputs stay out of the repository: tools/android-app.sh says where.
providers.environmentVariable("PURPLISH_APP_OUT").orNull?.let { layout.buildDirectory = file("$it/gradle") }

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
    buildTypes {
        release {
            isMinifyEnabled = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard.pro")
            signingConfig = signingConfigs.getByName("debug")   // until there is a release key
        }
    }
    buildFeatures { compose = true; aidl = true }
    packaging { jniLibs { useLegacyPackaging = true } }   // libcorelaunch.so opens its neighbours by path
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
}
