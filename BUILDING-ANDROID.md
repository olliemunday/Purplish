# Building Purplish for Android

This covers the Android app, and the Linux build of the core that the port is tested with. For the iPhone app see
[BUILDING.md](BUILDING.md).

The app runs on arm64 phones with Android 11 (API 30) or later. It is built on a Mac: the small iOS programs that
Purplish puts into the guest need Apple's compiler. Everything else is cross-compiled with the Android NDK.

Build output goes to `~/Developer/ios-*` folders, never into the repo. You can delete those folders at any time, and
the next build makes them again.

## What you need

- A Mac with Apple silicon, Xcode and its iOS SDK.
- [Homebrew](https://brew.sh) packages:

  ```sh
  brew install cmake ninja boost nlohmann-json ldid openjdk@21
  ```

- [Blender](https://www.blender.org) in `/Applications` (or set `BLENDER`). It converts the 3D models of the devices,
  once.
- About 8 GB for the Android tools, set up in step 2.

## 1. Get the sources

```sh
git clone --recurse-submodules https://github.com/olliemunday/Purplish.git
cd Purplish
tools/fetch-external-sources.sh
```

The script checks the submodules, then downloads the source archives of bzip2, SQLite, curl and FFmpeg into
`external-sources/archives/` and checks their SHA-256.

## 2. Set up the Android tools

The scripts look for the tools through environment variables. Pick a folder whose path has no spaces, and save this as
`env.sh` in it (change the first line):

```sh
A=$HOME/Android
export ANDROID_HOME=$A/sdk ANDROID_SDK_ROOT=$A/sdk
export ANDROID_USER_HOME=$A/user ANDROID_AVD_HOME=$A/avd
export ANDROID_NDK_HOME=$ANDROID_HOME/ndk/29.0.14206865
export GRADLE_USER_HOME=$A/gradle GRADLE=$A/gradle-9.9.4/bin/gradle
export FILAMENT=$A/filament-1.82.0
export JAVA_HOME=$(brew --prefix openjdk@21)/libexec/openjdk.jdk/Contents/Home
export PATH=$JAVA_HOME/bin:$ANDROID_HOME/cmdline-tools/latest/bin:$ANDROID_HOME/platform-tools:$ANDROID_HOME/emulator:$PATH
```

Then `source` it, here and in every new terminal, and fill the folder:

1. **Android SDK.** Unpack Google's
   [command line tools](https://developer.android.com/studio#command-line-tools-only) to
   `$ANDROID_HOME/cmdline-tools/latest`, then install the packages. `sdkmanager` shows Google's licences to accept.

   ```sh
   sdkmanager "platform-tools" "platforms;android-36" "build-tools;36.1.0" "ndk;29.0.14206865"
   ```

2. **Gradle 9.9.4.**

   ```sh
   cd "$A"
   curl -fLO https://services.gradle.org/distributions/gradle-9.9.4-bin.zip
   echo "b2e9488498a2495d12f499d55c9a16fc48b1961ef051d384e13276e333de9f9b  gradle-9.9.4-bin.zip" | shasum -a 256 -c
   unzip -q gradle-9.9.4-bin.zip
   ```

3. **Filament 1.82.0**, Google's 3D renderer, which draws the device.

   ```sh
   mkdir -p "$FILAMENT" && cd "$FILAMENT"
   M=https://repo1.maven.org/maven2/com/google/android/filament
   curl -fLO $M/filament-android/1.82.0/filament-android-1.82.0.aar
   curl -fLO $M/gltfio-android/1.82.0/gltfio-android-1.82.0.aar
   curl -fLO https://github.com/google/filament/releases/download/v1.82.0/filament-v1.82.0-mac.tgz
   shasum -a 256 -c <<'SUMS'
   37b95538688122a396d3130d21d968ddc28131b5082752c35304ba6e7972641a  filament-android-1.82.0.aar
   1ca92fce03f43b25def181c3718be194d2270fb495118222c21fbba01203b58f  gltfio-android-1.82.0.aar
   7e2b8e2994321b5d3b0bccdda72aec64851de95566cdb64409fc6288d79eaf61  filament-v1.82.0-mac.tgz
   SUMS
   ```

## 3. Build the app

From the repo:

```sh
apprt/android/release.sh --test-key --online
```

`--online` lets Gradle download the app's libraries. Leave it out after the first build. The script first lists
anything that is missing. It then runs these steps, each of which also works on its own:

1. **Libraries** (`tools/android-deps.sh`): bzip2, SQLite, curl and FFmpeg for Android. Built again only when something
   about them changed.
2. **Guest helpers** (`tools/prebuild-guest.sh`): the iOS programs that go into the guest, including its OpenGLES.
3. **Core** (`tools/android-core.sh`): `libpurplish.so`, the emulator.
4. **App** (`tools/android-app.sh`): the launchers and assets (`apprt/android/build.sh`), the 3D models and shaders
   (`tools/android-3d.sh`), then Gradle for the Kotlin and Compose UI.
5. **Check**: version, signature, 16 KB alignment, and that nothing is missing from the APK.

The result is `~/Developer/purplish-release-<version>/Purplish-<version>-testkey.apk`.

While working on the app, `tools/android-app.sh` is quicker. It builds only the core and the app, into
`~/Developer/ios-android-apk/purplish.apk`; `--debug` makes a debug build, and `--core <libpurplish.so>` uses a core
that is already built.

## 4. Install and run it

Turn on USB debugging on the phone, connect it, then:

```sh
adb install -r ~/Developer/purplish-release-<version>/Purplish-<version>-testkey.apk
```

`-r` keeps the app's data. Android refuses an update that was signed with another key. Removing the app to get past
that also deletes the iOS systems in it.

Android needs no JIT helper. On first boot, the app downloads Apple's firmware for the chosen device and builds the iOS
system from it on the phone. Nothing from Apple is in this repo or in the app.

## Release builds

A release is signed with your own key. It lives in `signing/` in the repo, which git ignores. Make it once:

```sh
mkdir -p -m 700 signing
keytool -genkeypair -keystore signing/purplish-android.jks -alias purplish -keyalg RSA -keysize 4096 \
    -validity 10000 -dname "CN=Purplish"
```

`keytool` asks for a password. The name in `-dname` can be read by everyone who has the APK. Then describe the key in
`signing/android.properties` (`storeFile` is looked up from that folder):

```
storeFile=purplish-android.jks
storePassword=...
keyAlias=purplish
keyPassword=...
```

Keep a backup of the folder in a safe place outside the repo: `git clean -x` deletes it, and git has no copy. Without
the key you cannot update the app for people who have it, and whoever else has it can sign updates in your name.

Then build:

```sh
chmod 600 signing/*
apprt/android/release.sh [out-dir]    # default out-dir: ~/Developer/purplish-release-<version>
```

This makes `Purplish-<version>.apk` in the same folder as the iPhone and Mac releases. The version and the build number
come from `apprt/ios/Info.plist`, so all apps share one. Android only accepts updates whose build number is not lower.

Settings (environment variables):

| Variable | Default | Meaning |
|---|---|---|
| `PURPLISH_ANDROID_SIGNING` | `signing/android.properties` | File that describes the release key |
| `PURPLISH_ANDROID_BUILD` | `~/Developer/ios-android-release` | The app's build output |
| `CORE_NAME` | `release` | The core is built in `~/Developer/ios-android-<name>` |
| `PURPLISH_ANDROID_DEPS` | `~/Developer/ios-android-deps` | The built libraries |
| `PURPLISH_GUEST_PREBUILT` | `~/Developer/ios-linux-guest-prebuilt` | The guest helpers |
| `MODELS` | `~/Developer/ios-android-models` | The converted 3D models |
| `JOBS` | `4` | Compile jobs |

## Tests

| Command | What it checks |
|---|---|
| `tools/android-gate.sh --api 36` | Builds the core, runs the unit tests and guest programs, then boots iOS in an Android emulator and compares pictures. About 15 minutes |
| `tools/android-app-test.sh` | The app's screens and controls in an emulator |
| `tools/linux-gate.sh` | The same core on Linux. About 5 minutes |

The first lines of each script explain its options. The Android tests need the emulator and a system image
(`sdkmanager "emulator" "system-images;android-36;default;arm64-v8a"`). The gates and the app test also need firmware
packages made from Apple's IPSW files, and the gates a baseline folder of guest programs and expected results. Those
are not in the repo; a gate names the parts it had to leave out.

## The core on Linux

`tools/linux-core.sh` builds the core as a command line program on arm64 Linux. From a Mac it builds inside an
[OrbStack](https://orbstack.dev) machine named `purplish-linux` (`PURPLISH_LINUX_VM`); inside Linux it builds in place. On Ubuntu 24.04 it needs `build-essential clang cmake
ninja-build pkg-config python3 libboost-dev nlohmann-json3-dev zlib1g-dev libbz2-dev libsqlite3-dev
libcurl4-openssl-dev libavcodec-dev libavutil-dev libasound2-dev` and the EGL and OpenGL ES headers (`libegl-dev
libgles-dev`).
Linux also takes the guest helpers from a Mac (`tools/prebuild-guest.sh`). There is no Linux app.

## Licences

Purplish is GPL-3.0-or-later ([LICENSE](LICENSE)), and so is the app as a whole: if you give the APK to others, offer
them its source too. `native/gles/` and the guest OpenGLES in it are GPL-2.0-or-later. FFmpeg is built as LGPL and
stays in separate shared libraries, so that a user can replace it. The app shows all notices in **Settings > About**
([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
