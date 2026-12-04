<p align="center">
  <img src="art/readme-icon.png" width="144" alt="Purplish icon">
</p>

<h1 align="center">Purplish</h1>

<p align="center">
  <b>Classic iOS, running on your iPhone.</b><br>
  <sub>iOS 6</sub>
</p>

<br>

Purplish brings back the iPhone as it used to be. It boots real iOS 6
inside an app on a modern iPhone: the lock screen, the Home screen,
the built-in apps and the App Store games of the time.

Point it at an Apple firmware file and Purplish builds the system for you on
the device. Then slide to unlock, press the Home button and use it like the
phone you remember. Install old `.ipa` apps and play them again.

Purplish uses JIT to run at full speed on most devices, with full graphics
performance for games.

Not every app works yet, but most do. Each update makes it more stable.

## Demos

<p align="center">
  <img src="demos/screen1.png" width="280" alt="Purplish screenshot 1">
  &nbsp;&nbsp;
  <img src="demos/screen2.png" width="280" alt="Purplish screenshot 2">
</p>

- [Demo 1](demos/demo1.mp4)
- [OpenGL ES demo](demos/demo-gl.mp4)

## Requirements

- iPhone or iPad on **iOS 17.4 or later**
- [StikDebug](https://github.com/StikDebug/StikDebug/), which turns on JIT so Purplish can run

So far Purplish has only been tested on an iPhone 16 Pro. It should run best
on an iPhone 15 Pro or newer. Older devices may hit problems. If yours does,
please [open an issue](https://github.com/olliemunday/Purplish/issues) so it
can be fixed.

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
| [qemu-ios](https://github.com/devos50/qemu-ios) | OpenGL ES bridge (GPL-2) |
| [PowerVR Native SDK](https://github.com/powervr-graphics/Native_SDK) | PVRTC texture decoder |
| [XNU](https://github.com/apple-oss-distributions/xnu) | Kernel reference |
| ["IPhone 1"](https://skfb.ly/pnDSq) by Sketcher, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) | iPhone 2G 3D model (adapted) |
| [Boost](https://www.boost.org) · [GLib](https://gitlab.gnome.org/GNOME/glib) · [zlib](https://zlib.net) · [bzip2](https://sourceware.org/bzip2/) | Support libraries |

Made by Ollie Munday.

<br>

<p align="center">
<sub>Purplish ships no Apple software. You supply your own firmware and apps.<br>
iPhone and iOS are trademarks of Apple Inc. Purplish is not affiliated with Apple.</sub>
</p>
