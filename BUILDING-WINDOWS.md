# Building the core for Windows

**This is an experiment and a place to start from, not a finished app.** It builds Purplish's core as command line
programs for 64-bit Windows, which open iOS in a plain window. There is no installer, no device picker and no release.
For the phone apps see [BUILDING.md](BUILDING.md) and [BUILDING-ANDROID.md](BUILDING-ANDROID.md).

Everything below was run on one PC (Windows on an Intel Core Ultra 9 285K, GeForce RTX 5080, 96 GB of memory), with an
iPhone 6s on iOS 9.3.5. Other PCs, devices and versions may not work.

## What you need

- Windows on an x64 PC. It uses memory functions that came with Windows 10 version 1803.
- An NTFS drive for the iOS systems. The core keeps extra file details in NTFS streams.
- Plenty of memory: a running iOS 9 took 11 to 14 GB here.
- [Git for Windows](https://gitforwindows.org).
- [MSYS2](https://www.msys2.org) in `C:\msys64` (or set `PURPLISH_MSYS2`), with these packages. Run this in an MSYS2
  terminal:

  ```sh
  p=mingw-w64-clang-x86_64
  pacman -S --needed $p-clang $p-lld $p-libc++ $p-winpthreads $p-cmake $p-ninja $p-pkgconf $p-python \
      $p-boost $p-nlohmann-json $p-zlib $p-bzip2 $p-sqlite $p-curl $p-openssl $p-ffmpeg $p-sdl3 $p-angleproject
  ```

  Visual Studio's compiler does not work: the sources need clang and the GNU style headers.

## 1. Build

In PowerShell:

```powershell
git clone <address of this repo>
cd Purplish
powershell -ExecutionPolicy Bypass -File tools\windows-core.ps1
```

The script gets the submodules it needs, applies `tools/patches/dynarmic-windows-x64.patch` to
`external-sources/dynarmic`, and builds `ios-user.exe` and `purplish.exe` in `~\Developer\ios-windows-core`. Git shows
the submodule as changed afterwards. That is expected; do not commit it.

## 2. Get the guest helpers

Purplish puts small iOS programs into the guest. Only a Mac can build them (`tools/prebuild-guest.sh`). Without one,
take them out of the official Android app, version 0.8.2, from the project's releases:

```powershell
powershell -ExecutionPolicy Bypass -File tools\windows-core.ps1 -Guest Purplish-0.8.2.apk
```

This also corrects a fault in that version's 64-bit `OpenGLES.guest` (`tools/fix-guest-gl-plane.py`). Its source is
fixed here, so helpers built from this branch do not need it.

## 3. Make an iOS system and start it

Download Apple's firmware (`.ipsw`) for the device yourself. Nothing from Apple is in this repo.

```powershell
cd ~\Developer\ios-windows-core
.\run-purplish.cmd --state D:\purplish build ios9.3.5:n71ap --ipsw D:\iPhone8,1_9.3.5_13G36_Restore.ipsw
.\run-purplish.cmd --state D:\purplish boot ios9.3.5:n71ap
```

`--state` is the folder that holds the iOS systems. Run `run-purplish.cmd` with no command to see the others. Without
`--ipsw` it downloads the firmware from Apple, which was not tried here. What follows `--` after `boot` goes to `ios-user.exe`:
`boot ios9.3.5:n71ap -- --install D:\game.ipa` installs a decrypted app.

A new system starts with Apple's setup screens: on the first start, "Hello" came up after about 30 seconds. Slide to set up, then
choose not to add a passcode or an Apple ID. This was tried here up to Apple's terms and conditions; the steps after them
were not. The systems used for the games below had setup marked as done by editing their files, which nothing in this repo
does yet.

## Controls

| Input | Does |
|---|---|
| Mouse | One finger |
| Wheel | Pinch in and out |
| Alt or Ctrl + left drag | Two fingers |
| Right drag, arrow keys or the Tilt pad | Lean the device |
| Shift + right drag | Turn the device around (gyroscope) |
| C | Level the device |
| Ctrl+Left, Ctrl+Right | Rotate |
| H, P | Home, lock |
| +, -, M | Volume, mute |
| Ctrl+Q | Close |

The bar in the window has buttons for the common ones. `PURPLISH_PANEL=0` hides it.

## What has been seen working

iPhone 6s on iOS 9.3.5: Home, touch, sound, rotation, H.264 video, and installing apps. Games played:

| Game | Frames per second |
|---|---|
| Smash Hit, Bloons TD 5, Need for Speed Hot Pursuit, World of Goo | 60 |
| Plants vs. Zombies | 30 |
| Temple Run Oz, Zombieville 2, Where's My Water, Angry Birds Rio | Played, not measured |

## What is missing or wrong

- **Memory and processor use are high.** On x64, each guest thread compiles its own copy of the code it runs. The arm64
  hosts share it.
- **Not tried on Windows:** the end of Apple's setup, iOS 10.3.3, games on iOS 6.1.3, loading web pages, long play, and a game that reacts to the
  gyroscope.
- HEVC video is refused.
- Plants vs. Zombies only started after its `en.lproj` folder was copied to `en-US.lproj` by hand. Other games may need
  the same.
- Shutting down takes from 6 seconds to most of a minute.
- iOS cannot shorten a file while it has it mapped (`lx: cannot shorten a mapped file` in the log).
- A guest call that passes a bad address can crash the emulator, where Linux would return an error.
- `long` is 32 bits on Windows. Uses of it in the core have not all been checked.
- The dynarmic changes are a patch. They belong in the project's dynarmic fork.
- The programs need MSYS2's DLLs, which `run-purplish.cmd` puts on the path. Nothing packs them up yet.

## Where the code is

| Path | What it is |
|---|---|
| `native/plat/win/` | The host layer. It gives the core the Linux calls it expects (files, sockets, epoll, signals, memory) |
| `native/plat/win/lx_int.h` | The layer's own header, and the only place that includes `windows.h` |
| `native/cmake/windows.cmake` | Compiler settings and libraries |
| `native/host/display_sdl.cpp` | The window, shared with Linux |
| `native/gles/` | OpenGL ES, through ANGLE on Direct3D 11 |
| `apprt/linux/purplish.cpp` | `purplish`, shared with Linux |
| `tools/windows-core.ps1` | The build script |
| `tools/win-prof.py` | Reads the profile that `LX_PROF=<file>,<from>,<to>` (seconds) records |

Each `lx_*.cpp` file implements calls under the name `lx_<call>`, and the headers point the normal names at them.

## Tests

Each file in `native/plat/tests/` is a build target of the same name:

```powershell
powershell -ExecutionPolicy Bypass -File tools\windows-core.ps1 guest_mem_test
```

Put `C:\msys64\clang64\bin` on the path to run one. Some are known to fail on Windows: 5 checks in `events_test` need
`fork`, and there are failures in `sock_abi_test` (22), `ipsw_test` (4) and `guest_mem_test` (1) that looked like faults
of the tests and not of the core. The Windows case in `install_queue_test` has never been run. There is no Windows
version of the gate scripts yet.

## Licences

The same as the rest of Purplish: GPL-3.0-or-later ([LICENSE](LICENSE)), with `native/gles/` GPL-2.0-or-later. The build
links MSYS2's libraries. Before giving a build to others, check their terms, FFmpeg's above all, and see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
