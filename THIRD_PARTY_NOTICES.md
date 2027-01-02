# Legal notices

<!-- The apps show this file: Settings > About > Legal Notices (ui/Sources/About.swift). "##" = a group, "###" = a row with its own page.
     Bullets, paragraphs and links only. A line "Licence text: `path`" becomes a button that opens that file, so the file
     must be in legal/ (all of it is bundled) or be LICENSE or native/gles/vendor/COPYING. -->

## Purplish

### Purplish

- Licence: GPL-3.0-or-later
- Copyright (C) 2026 Ollie Munday and the Purplish contributors
- Source: https://github.com/olliemunday/Purplish

This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

The complete source of each release, with the scripts that build it, is at the address above, under the release's tag.

Purplish includes the third-party work listed here. Each part keeps its own licence.

Licence text: `LICENSE`

### Apple software and trademarks

- Not included with Purplish

Purplish contains no Apple code. The iOS system software it runs comes from Apple's own servers or from files you supply. That software belongs to Apple Inc. and is not covered by Purplish's licence. XNU's source was used as a reference only.

Apple, the Apple logo, iPhone, iPad, iPod, iPod touch, iOS, Siri, App Store and Mac are trademarks of Apple Inc. They are shown only to depict the real devices. Purplish is not affiliated with, sponsored by or endorsed by Apple Inc.

## Emulator

### qemu-ios and QEMU

- Licence: GPL-2.0-or-later (used here under GPL-3.0-or-later)
- Copyright (c) 2026 the qemu-ios contributors; derived from QEMU, copyright (c) Fabrice Bellard and the QEMU contributors
- Upstream: https://github.com/devos50/qemu-ios
- Source, with Purplish's changes: https://github.com/olliemunday/Purplish/tree/main/native/gles

The OpenGL ES renderer on the host, and the OpenGLES library that iOS loads.

Licence text: `native/gles/vendor/COPYING`

### dynarmic

- Licence: 0BSD; fmt, mcl, oaknut and robin-map: MIT
- Copyright (C) 2017 merryhime
- fmt: copyright (c) 2012 - present, Victor Zverovich and {fmt} contributors
- mcl and oaknut: copyright (c) 2022 merryhime
- robin-map: copyright (c) 2017 Thibaut Goetghebuer-Planchon
- Source, with Purplish's changes: https://github.com/olliemunday/dynarmic

The ARM recompiler (the Azahar project's fork), with the libraries it brings along.

Licence text: `legal/dynarmic.txt`

### AMD FidelityFX Super Resolution 1.0

- Licence: MIT
- Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
- Source: https://github.com/GPUOpen-Effects/FidelityFX-FSR

Sharp upscaling is a port of its EASU and RCAS shaders, to Metal and to OpenGL ES.

Licence text: `legal/AMD-FSR.txt`

### PowerVR texture decompressor

- Licence: MIT
- Copyright (c) Imagination Technologies Ltd.
- Source: https://github.com/powervr-graphics/Native_SDK

Licence text: `legal/PowerVR.txt`

### Speex

- Licence: BSD 3-clause
- Copyright 2002-2008 Xiph.org Foundation, Jean-Marc Valin and others (see the licence text)
- Source: https://github.com/xiph/speex

The audio decoder behind Siri.

Licence text: `legal/Speex.txt`

### Mbed TLS

- Licence: Apache-2.0
- Copyright The Mbed TLS Contributors
- Source: https://github.com/Mbed-TLS/mbedtls (3.6.8, unmodified)

Gives apps on old iOS versions TLS 1.2 and 1.3. On Linux and Android it is also compiled into the emulator core, and on Android a second copy, with `MBEDTLS_THREADING_C` and `MBEDTLS_THREADING_PTHREAD` added, is linked into curl.

Licence text: `legal/Apache-2.0.txt`

### Boost

- Licence: Boost Software License 1.0
- Source: https://www.boost.org

Licence text: `legal/Boost.txt`

### APT (apt7-lib)

- Licence: GPL-2.0-or-later
- Copyright 1997, 1998, 1999 Jason Gunthorpe and others; iOS port by Jay Freeman (saurik)
- Source, patches and build scripts: http://svn.telesphoreo.org/trunk/data/_apt7/ and http://svn.telesphoreo.org/trunk/data/apt7-lib/

The files of the apt7-lib 0.7.25.3-16 package, unmodified, unpacked into iOS when you jailbreak it. The other jailbreak packages are not part of Purplish: they are downloaded from their own repositories, under their own licences.

Licence text: `native/gles/vendor/COPYING`

## Linux and Android builds only

### SDL3

- Where: `external-sources/SDL`, fetched only on request
- Source: https://github.com/libsdl-org/SDL (release-3.4.22)
- Licence: zlib (`external-sources/SDL/LICENSE.txt`)
- The Linux window and sound, only in builds with `-DPURPLISH_SDL=ON`.

### Filament

- Where: `libfilament-jni.so`, `libgltfio-jni.so` and their Java classes in the Android app, which draw the device in
  3D; and the light and shaders in its `assets/3d`, made with Filament's `cmgen` and `matc`. Not in git:
  `tools/android-3d.sh`
- Source: https://github.com/google/filament (1.82.0, unmodified: `filament-android` and `gltfio-android` from Maven
  Central)
- Copyright The Android Open Source Project
- Licence: Apache-2.0 (`legal/Apache-2.0.txt`)

Compiled into these libraries by Filament's makers: Draco (Google) and Basis Universal (Binomial LLC), both Apache-2.0;
Zstandard (Meta Platforms, Inc.), BSD-3-Clause; MikkTSpace (Morten S. Mikkelsen), zlib; stb (Sean Barrett), public
domain; and meshoptimizer (Arseny Kapoulkine), cgltf (Johannes Kuhlmann) and robin-map (Thibaut Goetghebuer-Planchon),
under the MIT licence:

> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
> rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
> persons to whom the Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
> Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
> WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
> COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

### Jetpack Compose, AndroidX, Kotlin

- Where: the Android app's own code (`classes.dex`) and `META-INF`; fetched by Gradle, not in git:
  `apprt/android/build.gradle.kts`
- Source: https://github.com/androidx/androidx and https://android.googlesource.com/platform/frameworks/support
  (Compose, Material 3, Activity, Lifecycle, Core, Window and the other `androidx` libraries they need),
  https://github.com/JetBrains/kotlin (standard library 2.5.0), https://github.com/Kotlin/kotlinx.coroutines (1.9.0),
  https://github.com/Kotlin/kotlinx.serialization (1.7.3), https://github.com/JetBrains/java-annotations,
  https://github.com/google/guava (`listenablefuture`) and https://github.com/jspecify/jspecify. All unmodified apart
  from what the release build's code shrinker removes.
- Copyright The Android Open Source Project; JetBrains s.r.o. and Kotlin contributors; The Guava Authors; The JSpecify
  Authors
- Licence: Apache-2.0 (`legal/Apache-2.0.txt`)

### JSON for Modern C++

- Where: compiled into `libpurplish.so`; not in git (Homebrew's `nlohmann-json`)
- Source: https://github.com/nlohmann/json (3.12.0)
- Copyright 2013 - 2025 Niels Lohmann
- Licence: MIT, the text under "Filament" above

### LLVM libc++

- Where: linked into the Android app's native libraries, from the Android NDK. The experimental Windows build also
  compiles libc++'s `std::filesystem` sources, kept in `native/plat/win/libcxx_fs`
- Source: https://github.com/llvm/llvm-project
- Licence: Apache-2.0 with LLVM Exceptions (`legal/Apache-2.0.txt`; the exceptions lift its conditions for code that a
  compiler embeds in a program)

### FFmpeg

- Where: libavcodec, libavutil; `external-sources/ffmpeg`, not in git; Android build
- Source: https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz (9.1, unmodified), SHA-256
  `1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433`
- Licence: LGPL-2.1-or-later (`external-sources/ffmpeg/LICENSE.md`, `COPYING.LGPLv2.1`). Built without
  `--enable-gpl`, `--enable-nonfree` and `--enable-version3`.
- Shared libraries, `libavcodec.so` and `libavutil.so`, so that a user can replace them. `tools/android-deps.sh`
  builds them; a release must offer the source archive above and that script with its binaries.
- Build options: `--target-os=android --arch=aarch64 --disable-everything --disable-autodetect --disable-programs
  --disable-doc --disable-network --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale
  --disable-swresample --disable-debug --enable-shared --disable-static --enable-pic --enable-pthreads --enable-zlib
  --enable-decoder=h264,mpeg4,aac,mjpeg,png --enable-encoder=mjpeg`, plus the NDK's tool names and
  `-Wl,-z,max-page-size=16384`
- This software is based in part on the work of the Independent JPEG Group (`libavcodec/jfdctfst.c`,
  `jfdctint_template.c`, `jrevdct.c`, unchanged).

### curl

- Where: `external-sources/curl`, not in git; Android build
- Source: https://curl.se/download/curl-8.24.0.tar.xz (8.24.0, unmodified)
- Licence: curl (MIT-like; `external-sources/curl/COPYING`)
- Linked statically into the emulator, HTTP and HTTPS only, with Mbed TLS (above).

> Copyright (c) 1996 - 2026, Daniel Stenberg, <daniel@haxx.se>, and many
> contributors, see the THANKS file.
>
> All rights reserved.
>
> Permission to use, copy, modify, and distribute this software for any purpose
> with or without fee is hereby granted, provided that the above copyright
> notice and this permission notice appear in all copies.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF THIRD PARTY RIGHTS. IN
> NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
> DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
> OR OTHER DEALINGS IN THE SOFTWARE.
>
> Except as contained in this notice, the name of a copyright holder shall not
> be used in advertising or otherwise to promote the sale, use or other dealings
> in this Software without prior written authorization of the copyright holder.

### SQLite

- Where: `external-sources/sqlite`, not in git; Android build
- Source: https://sqlite.org/2026/sqlite-amalgamation-3550000.zip (3.55.0, unmodified)
- Licence: public domain
- Linked statically into the emulator.

### bzip2

- Where: `external-sources/bzip2`, not in git; Android build
- Source: https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz (1.0.8, unmodified)
- Licence: bzip2 (BSD-like; `external-sources/bzip2/LICENSE`)
- Linked statically into the emulator.

> This program, "bzip2", the associated library "libbzip2", and all
> documentation, are copyright (C) 1996-2019 Julian R Seward.  All
> rights reserved.
>
> Redistribution and use in source and binary forms, with or without
> modification, are permitted provided that the following conditions
> are met:
>
> 1. Redistributions of source code must retain the above copyright
>    notice, this list of conditions and the following disclaimer.
>
> 2. The origin of this software must not be misrepresented; you must
>    not claim that you wrote the original software.  If you use this
>    software in a product, an acknowledgment in the product
>    documentation would be appreciated but is not required.
>
> 3. Altered source versions must be plainly marked as such, and must
>    not be misrepresented as being the original software.
>
> 4. The name of the author may not be used to endorse or promote
>    products derived from this software without specific prior written
>    permission.
>
> THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS
> OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
> WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
> ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
> DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
> DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE
> GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
> INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
> WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
> NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
> SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

### Linux and Windows builds: distribution libraries

- Where: not redistributed here

Linux builds link the system's libcurl (curl licence),
FFmpeg libavcodec / libavutil (LGPL-2.1-or-later, or GPL as the distribution builds it),
SQLite (public domain), bzip2 (bzip2 licence) and nlohmann/json (MIT). The Windows build
links MSYS2's packages of the same, and its SDL3 (Zlib) and ANGLE (BSD-3-Clause). A binary release
must carry their notices and meet their terms; revisit this list before shipping one.

## JIT helper (iPhone and iPad)

### StikJIT

- Licence: Mozilla Public License 2.0
- Source, with Purplish's changes: https://github.com/olliemunday/StikJIT (branch purplish)
- Upstream: https://github.com/StikDebug/StikJIT

The built-in JIT helper. The Mac, TrollStore and jailbreak versions of Purplish do not have it.

Licence text: `legal/MPL-2.0.txt`

### idevice and its libraries

- Licence: MIT; its libraries: Apache-2.0, MIT, BSD, ISC, CDLA-Permissive-2.0
- Copyright 2026 Jackson Coxson
- Source: https://github.com/jkcoxson/idevice

Part of the JIT helper. It holds about 160 Rust libraries, listed with their licences in the first text below. Those offered under Apache-2.0 are used under it, and so is the Rust standard library (copyright The Rust Project contributors, https://www.rust-lang.org).

Licence text: `legal/idevice-crates.txt`

Licence text: `legal/Apache-2.0.txt`

## 3D models

### iPhone (2007) model

- Licence: CC BY 4.0, https://creativecommons.org/licenses/by/4.0/
- "IPhone 1" by Sketcher, https://skfb.ly/pnDSq

Changed for Purplish: re-centred and scaled, parts renamed, volume rocker split, receiver grille baked to a texture, lens simplified.

### iPad, iPhone 6 and iPhone 6s markings

- Licence: CC BY-SA 4.0, https://creativecommons.org/licenses/by-sa/4.0/
- iPad: "IPad, model A1337, without display-3854" and "-3855" by Raimond Spekking, Wikimedia Commons
- iPhone 6 and 6s: "IPhone 6s - rear view-92671.jpg" by Raimond Spekking, https://commons.wikimedia.org/wiki/File:IPhone_6s_-_rear_view-92671.jpg

The Apple logo and "iPad" wordmark on the back of the iPad model, and the "iPhone" wordmark and the 6s "S" mark on the back of the iPhone 6 and 6s models, were traced from these photos, then smoothed and scaled. Those shapes stay under CC BY-SA 4.0. The photos are not included.

### Fonts and other artwork

- Licence: SIL Open Font License 1.1 (fonts); public domain and CC0 (the rest)
- Inter: copyright (c) 2016 The Inter Project Authors
- PT Sans: copyright (c) 2010 ParaType Ltd.
- Source Sans 3: copyright 2010-2024 Adobe, with Reserved Font Name 'Source'

The small print on the backs of the models uses outlines from these fonts. No font file is included.

Logos and regulatory marks from Wikimedia Commons, public domain: Apple logo, iPhone, iPod and iPad mini wordmarks, FCC mark, WEEE bin (vector by Mateozlatar), CE mark (by MatthiasDD), alert sign (by Sarang). The logos are trademarks of their owners.

Studio lighting: "studio_small_01" by Greg Zaal, Poly Haven, CC0.

Licence text: `legal/OFL-1.1.txt`

## Online services

### Maps and places

- Map tiles: Esri, HERE, Garmin, USGS, Intermap, INCREMENT P, NRCan, Esri Japan, METI, Esri China (Hong Kong), Esri Korea, Esri (Thailand), NGCC, © OpenStreetMap contributors, and the GIS User Community
- Satellite: Esri, Vantor, Earthstar Geographics, and the GIS User Community
- Search: Photon by komoot (https://photon.komoot.io), © OpenStreetMap contributors

Powered by Esri (https://www.esri.com). OpenStreetMap data is available under the Open Database License: https://www.openstreetmap.org/copyright

### Weather

- Weather data by Open-Meteo.com (https://open-meteo.com), CC BY 4.0, https://creativecommons.org/licenses/by/4.0/
- City search: Open-Meteo, with data from GeoNames (https://www.geonames.org), CC BY 4.0
- Your city's name: BigDataCloud (https://www.bigdatacloud.com)

The data is converted to the form that the Weather app and Siri read.

### Siri and Stocks

- Wikipedia (https://en.wikipedia.org), CC BY-SA 4.0, https://creativecommons.org/licenses/by-sa/4.0/. Text is shortened; each article's page lists its authors.
- Wikidata (https://www.wikidata.org), CC0
- Dictionary: Free Dictionary API (https://dictionaryapi.dev), with text from Wiktionary, CC BY-SA 3.0, https://creativecommons.org/licenses/by-sa/3.0/
- Exchange rates: Frankfurter (https://frankfurter.dev)
- Stock prices: Yahoo Finance (https://finance.yahoo.com)

### App Store

- Apps: the Internet Archive (https://archive.org)
- Charts and app pages: the Wayback Machine (https://web.archive.org)

App names, icons, descriptions, screenshots and reviews belong to their developers and reviewers.
