# Third-party notices

Purplish is licensed under the GNU General Public License, version 3 or (at
your option) any later version. See `LICENSE`.

It includes or links the third-party components below. Each keeps its own
licence; all are compatible with GPL-3.0-or-later. Where a component's full
licence text ships in this repository, its path is given.

## GPL OpenGL ES host renderer (`native/gles/`)

- Licence: GPL-2.0-or-later (used here under GPL-3.0-or-later)
- Copyright: the qemu-ios contributors; derived from QEMU
- Licence text: `native/gles/vendor/COPYING`

This component is why the combined work is GPL. Building the core with
`-DIOS_USER_GLES=OFF` leaves it out.

## PowerVR texture decompressor (`native/gles/vendor/powervr/`)

- Licence: MIT
- Copyright (c) Imagination Technologies Ltd.
- Licence text: `native/gles/vendor/powervr/LICENSE.md`

## dynarmic (azahar fork; `external-sources/dynarmic`, not in git)

- Licence: 0BSD
- Copyright (C) 2017 merryhime

> Permission to use, copy, modify, and/or distribute this software for any
> purpose with or without fee is hereby granted.
>
> THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
> WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
> MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
> SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
> WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
> ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR
> IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

### Libraries bundled with dynarmic

| Library | Licence | Copyright |
|---|---|---|
| fmt | MIT | (c) 2012 - present, Victor Zverovich and {fmt} contributors |
| mcl | MIT | (c) 2022 merryhime |
| oaknut | MIT | (c) 2022 merryhime |
| robin-map | MIT | (c) 2017 Thibaut Goetghebuer-Planchon |

Each library's full licence text is in its directory under
`external-sources/dynarmic/externals/`. dynarmic's x86-64 backend libraries
(xbyak, Zydis, Zycore) are not built for Purplish's ARM64 hosts.

MIT licence text, which applies to each MIT entry above with its own copyright
line:

> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to
> deal in the Software without restriction, including without limitation the
> rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
> sell copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in
> all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
> FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
> IN THE SOFTWARE.

## StikJIT (`external-sources/StikJIT`, not in git; iPhone app only)

- Source: https://github.com/StikDebug/StikJIT
- Licence: Mozilla Public License 2.0 (https://www.mozilla.org/MPL/2.0/)
- Compiled into the iPhone app's built-in JIT helper (`PlugIns/PurplishJIT.appex`). Its source,
  unchanged, is available at the link above.

### idevice (bundled with StikJIT)

- Source: https://github.com/jkcoxson/idevice
- Licence: MIT
- Linked as the prebuilt `libidevice_ffi.a` that StikJIT ships.

## Speex (`external-sources/speex`, not in git)

- Source: https://github.com/xiph/speex (1.2.1)
- Licence: BSD 3-clause
- The decoder is compiled into the core when present, for the Siri stand-in (`native/net/siri.mm`).

> Copyright 2002-2008 	Xiph.org Foundation
> Copyright 2002-2008 	Jean-Marc Valin
> Copyright 2005-2007	Analog Devices Inc.
> Copyright 2005-2008	Commonwealth Scientific and Industrial Research
>                         Organisation (CSIRO)
> Copyright 1993, 2002, 2006 David Rowe
> Copyright 2003 		EpicGames
> Copyright 1992-1994	Jutta Degener, Carsten Bormann
>
> Redistribution and use in source and binary forms, with or without
> modification, are permitted provided that the following conditions
> are met:
>
> - Redistributions of source code must retain the above copyright
> notice, this list of conditions and the following disclaimer.
>
> - Redistributions in binary form must reproduce the above copyright
> notice, this list of conditions and the following disclaimer in the
> documentation and/or other materials provided with the distribution.
>
> - Neither the name of the Xiph.org Foundation nor the names of its
> contributors may be used to endorse or promote products derived from
> this software without specific prior written permission.
>
> THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
> ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
> LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
> A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR
> CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
> EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
> PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
> PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
> LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
> NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
> SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

## Mbed TLS (`external-sources/mbedtls`, not in git)

- Source: https://github.com/Mbed-TLS/mbedtls (v3.6.8)
- Licence: Apache-2.0 OR GPL-2.0-or-later; used here under Apache-2.0
  (`external-sources/mbedtls/LICENSE`)
- Compiled into the guest `tlsshim.dylib` (`apprt/ios/guest/tls/`), which gives
  iOS 4 apps TLS 1.3 and 1.2.
- On Linux and Android it is also compiled into the emulator core (`native/cmake/linux.cmake`).
- On Android a second copy, with `MBEDTLS_THREADING_C` and `MBEDTLS_THREADING_PTHREAD` added, is linked into curl
  (`tools/android-deps.sh`).

> Copyright The Mbed TLS Contributors

## Boost (headers)

- Licence: Boost Software License 1.0
- https://www.boost.org/LICENSE_1_0.txt

## zlib (system library)

- Licence: zlib
- Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler

## SDL3 (`external-sources/SDL`, fetched only on request)

- Source: https://github.com/libsdl-org/SDL (release-3.4.22)
- Licence: zlib (`external-sources/SDL/LICENSE.txt`)
- The Linux window and sound, only in builds with `-DPURPLISH_SDL=ON`.

## FFmpeg (libavcodec, libavutil; `external-sources/ffmpeg`, not in git; Android build)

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

## curl (`external-sources/curl`, not in git; Android build)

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

## SQLite (`external-sources/sqlite`, not in git; Android build)

- Source: https://sqlite.org/2026/sqlite-amalgamation-3550000.zip (3.55.0, unmodified)
- Licence: public domain
- Linked statically into the emulator.

## bzip2 (`external-sources/bzip2`, not in git; Android build)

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

## Linux build: distribution libraries (not redistributed here)

Linux builds link the system's libcurl (curl licence),
FFmpeg libavcodec / libavutil (LGPL-2.1-or-later, or GPL as the distribution builds it),
SQLite (public domain), bzip2 (bzip2 licence) and nlohmann/json (MIT). A binary release
must carry their notices and meet their terms; revisit this list before shipping one.

## Not included: Apple software

Purplish contains no Apple code. It runs iOS system software (dyld, the dyld
shared cache, frameworks, apps) that the user supplies from their own IPSW or
decrypted root filesystem. That software belongs to Apple Inc., is not
covered by this project's licence, and is not distributed with Purplish. The
XNU source was used as a reference only; no XNU (APSL-2.0) code is included.
