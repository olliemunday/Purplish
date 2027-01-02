<p align="center">
  <img src="art/readme-icon.png" width="144" alt="Purplish icon">
</p>

<h1 align="center">Purplish</h1>

<p align="center">
  <b>Classic iOS on your iPhone, Android phone or Mac.</b><br>
  <sub>iPhone OS 1 to iOS 10</sub>
</p>

<br>

Purplish brings back the iPhone as it used to be. It boots real iOS inside an
app on a modern iPhone, an Android phone or a Mac, from the very first iPhone OS 1.0 to iOS 10, as an
old iPhone, iPod touch or iPad: the lock
screen, the Home screen, the built-in apps and the App Store games of the time.

Point it at an Apple firmware file and Purplish builds the system for you on
the device. Then slide to unlock, press the Home button and use it like the
phone you remember. Install old `.ipa` apps and play them again.

Purplish uses JIT to run at full speed on most devices, with full graphics
performance for games.

Not every app works yet, but most do. Each update makes it more stable.

<table align="center">
  <tr>
    <td align="center"><img src="demos/picker-iphone.png" width="240" alt="Device picker with the original iPhone"><br><sub>Pick a phone</sub></td>
    <td align="center"><img src="demos/picker-iphone5.png" width="240" alt="Device picker with the iPhone 5"><br><sub>iPhone 5, iOS 6.1.3</sub></td>
    <td align="center"><img src="demos/home-iphoneos2.png" width="240" alt="iPhone OS 2.0 Home screen on the 3D iPhone 3G"><br><sub>iPhone 3G, iPhone OS 2.0 in 3D</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="demos/home-ios6.png" width="240" alt="iOS 6 Home screen on the iPhone 5"><br><sub>iOS 6 Home screen</sub></td>
    <td align="center"><img src="demos/siri.png" width="240" alt="Siri answering a question on iOS 6"><br><sub>Siri</sub></td>
    <td align="center"><img src="demos/weather.png" width="240" alt="Weather app showing a live London forecast"><br><sub>Weather</sub></td>
  </tr>
</table>

## Devices and iOS versions

Pick a device in the carousel, then its iOS version. Each device has its own 3D
model, in its original colours.

### Stable

| Device | iOS versions |
| --- | --- |
| iPhone 3GS | 6.1.3, 6.1.6 |
| iPhone 4 | 6.1.3 |
| iPhone 4S | 6.1.3 |
| iPhone 5 | 6.1.3, 6.1.4 |

### Beta

These boot to the Home screen, but expect more broken apps than in the stable
list. Some are early bring-up.

**iPhone**

| Device | iOS versions |
| --- | --- |
| iPhone (2007) | 1.0, 3.0 |
| iPhone 3G | 2.0, 2.2.1, 3.0 |
| iPhone 3GS | 3.0, 3.1.3, 4.3.5, 5.1.1 |
| iPhone 4 | 4.0, 4.2.1, 4.3.3, 4.3.5, 5.0, 5.1.1, 7.1.2 |
| iPhone 4S | 5.0, 5.1.1 |
| iPhone 5 | 7.1.2, 9.3.5, 10.3.3 |
| iPhone 5s | 7.0.1, 7.1.2, 8.0 (64-bit) |
| iPhone 6 | 8.0 (64-bit) |
| iPhone 6s | 9.3.5, 10.3.3 (64-bit) |

**iPod touch**

| Device | iOS versions |
| --- | --- |
| iPod touch (2007) | 1.1, 3.1.3 |
| iPod touch 2G | 2.2.1, 3.1.3, 4.2.1 |
| iPod touch 4G | 6.1.6 |
| iPod touch 5G | 6.1.3 |

**iPad**

| Device | iOS versions |
| --- | --- |
| iPad (1st generation) | 3.2 |
| iPad mini | 6.1.3 |

## What works

- **Apps from the App Store era.** Install `.ipa` files on any version from
  iPhone OS 2 on. Apps that need a newer iOS than the one running are refused
  with a message instead of crashing.
- **Siri** on the iPhone 5 (iOS 6) and iPhone 4S (iOS 5.1.1). Hold the Home
  button and ask out loud: your phone's speech recognition hears you, and
  Purplish answers in place of Apple's old Siri servers, including share
  prices and how the markets are doing.
- **Weather, Stocks and Maps** work again on iOS 6, with live forecasts, quotes,
  map tiles and search from free public sources.
- **Your location and heading.** Your phone's GPS and compass feed the guest, so
  Maps and the Compass app follow you.
- **Camera** on iOS 6: preview, photos into the Camera Roll, front and back.
  Video recording is not supported yet.
- **Microphone** for Voice Memos, Voice Control and Siri.
- **Motion**: the accelerometer and gyroscope come from your phone.
- **Touch ID** on the iPhone 5s: enrol a finger, unlock and set a passcode.
- **Old movies and music** play on iPhone OS 1 to 3, including the video
  decoder and AAC audio.
- **Secure websites** work on old Safari: Purplish brings an up-to-date list of
  trusted certificates.
- **Jailbreak tools**: file owners and permissions, `setuid` programs and `#!`
  scripts behave as on a jailbroken phone, so tools like Terminal run.
- **Faster start-up**: system code is compiled once and shared between apps.

## Demos

- [Demo 1](demos/demo1.mp4)
- [OpenGL ES demo](demos/demo-gl.mp4)

## Requirements

### iPhone and iPad

- iPhone or iPad on **iOS 17.4 or later**, or **iOS 16** with the TrollStore release or, on a rootless
  jailbreak (palera1n, Dopamine), the `.deb` installed with Sileo
- JIT, which Purplish needs to run. Use one of:
  - the built-in JIT helper: choose your pairing file in **Settings > JIT**
    (needs LocalDevVPN on)
  - [StikDebug](https://github.com/StikDebug/StikDebug/)
  - a jailbreak, TrollStore or LiveContainer that already gives JIT

So far Purplish has been tested on an iPhone 16 Pro (iOS 27). The TrollStore
release is fully tested on an iPhone 8 Plus (iOS 16.7.16, jailbroken with
palera1n), where performance is reasonable. It should run best
on an iPhone 15 Pro or newer. Older devices may hit problems. If yours does,
please [open an issue](https://github.com/olliemunday/Purplish/issues) so it
can be fixed.

### Android (beta)

- Android 11 or later on a 64-bit ARM phone
- No JIT setup. Open `Purplish-<version>.apk` from the
  [releases page](https://github.com/olliemunday/Purplish/releases) on the phone and
  allow the install when Android asks

The Android app has everything the iPhone app has except AR View. Siri needs a
speech recognition service on the phone. It is new and has been tested on one
phone so far, a Pixel 8a.

### Mac

- macOS 14 or later on Apple silicon

## Building

To build the iPhone app yourself, see [BUILDING.md](BUILDING.md). In short:

```sh
git clone --recurse-submodules https://github.com/olliemunday/Purplish.git
cd Purplish
apprt/ios/build.sh install
```

To build the Android app, see [BUILDING-ANDROID.md](BUILDING-ANDROID.md).

There is an unfinished, experimental build of the core for Windows, for developers: see
[BUILDING-WINDOWS.md](BUILDING-WINDOWS.md).

## App not working?

[Open an issue](https://github.com/olliemunday/Purplish/issues) and tell us
which app is broken. Please include:

- the app's name and version (the exact `.ipa` you used)
- your Purplish version
- your device model and iOS version
- the Purplish log from the boot that went wrong

With the exact versions we can test the same app and fix it.

### Getting the log

1. If Purplish crashed or closed, open it again. Do this right away: each
   launch keeps only the last run's log.
2. Tap the gear button (or **⋯ > Settings** while iOS is running).
3. Tap **Share Log** and save or send the file, then attach it to the issue.

The log holds this session and the run before it, so a crash is still in it
after you reopen the app.

<br>

## Credits

Purplish stands on the work of these projects:

| Project | Used for |
| --- | --- |
| [dynarmic](https://github.com/azahar-emu/dynarmic) by MerryMage, Azahar fork | ARM CPU recompiler |
| [StikJIT](https://github.com/StikDebug/StikJIT) ([MPL-2.0](https://www.mozilla.org/MPL/2.0/)) | Built-in JIT helper |
| [Speex](https://github.com/xiph/speex) | Siri audio decoder |
| [Open-Meteo](https://open-meteo.com) · [Yahoo Finance](https://finance.yahoo.com) · [Esri](https://www.arcgis.com) · [Photon](https://photon.komoot.io) / [OpenStreetMap](https://www.openstreetmap.org/copyright) | Weather, Stocks, map tiles and search |
| [qemu-ios](https://github.com/devos50/qemu-ios) | OpenGL ES bridge (GPL-2) |
| [PowerVR Native SDK](https://github.com/powervr-graphics/Native_SDK) | PVRTC texture decoder |
| [XNU](https://github.com/apple-oss-distributions/xnu) | Kernel reference |
| ["IPhone 1"](https://skfb.ly/pnDSq) by Sketcher, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) | iPhone 2G 3D model (adapted) |
| [Boost](https://www.boost.org) · [GLib](https://gitlab.gnome.org/GNOME/glib) · [zlib](https://zlib.net) · [bzip2](https://sourceware.org/bzip2/) | Support libraries |

The App Store's catalog uses this data:

| Source | Used for |
| --- | --- |
| [Internet Archive](https://archive.org) | The app files, from its community collections of iOS apps |
| [Wayback Machine](https://web.archive.org) | Apple's App Store charts from late 2012, and app pages from the time (descriptions, screenshots, ratings, reviews) |
| [AppArchiveIcons](https://github.com/olliemunday/AppArchiveIcons) | App icons |
| [iTunes Search API](https://performance-partners.apple.com/search-api) | Matching apps to their App Store ids |

App names, descriptions, screenshots and reviews belong to their developers and reviewers.

Made by Ollie Munday.

<br>

<p align="center">
<sub>Purplish ships no Apple software. You supply your own firmware and apps.<br>
iPhone and iOS are trademarks of Apple Inc. Purplish is not affiliated with Apple.</sub>
</p>
