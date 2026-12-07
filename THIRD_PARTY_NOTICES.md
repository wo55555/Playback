# Third-Party Notices

Playback uses the following third-party projects. Their licenses remain with their respective copyright holders.

| Project                                                      | Version or range          | License                                                                 |
| ------------------------------------------------------------ | ------------------------- | ----------------------------------------------------------------------- |
| [LeviLamina](https://github.com/LiteLDev/LeviLamina)         | `26.50.*`                 | LGPL-3.0 for non-closed-source portions                                 |
| [SymbolProvider](https://github.com/LiteLDev/SymbolProvider) | `1.3.0` (via LeviLamina)  | Public Domain statement in source; no standalone license file           |
| [Dear ImGui](https://github.com/ocornut/imgui)               | `1.92.7`                  | MIT                                                                     |
| [libzip](https://github.com/nih-at/libzip)                   | `1.11.4`                  | BSD-3-Clause                                                            |
| [OpenSSL](https://www.openssl.org/)                          | `1.1.1w`                  | OpenSSL and SSLeay licenses                                             |
| [stduuid](https://github.com/mariusbancila/stduuid)          | `1.2.3`                   | MIT                                                                     |
| [xxHash](https://github.com/Cyan4973/xxHash)                 | `0.8.3`                   | BSD-2-Clause                                                            |
| [FFmpeg](https://ffmpeg.org/)                                | `8.1.2`                   | GPL-3.0-or-later for the bundled `--enable-gpl --enable-version3` build |
| [x264](https://www.videolan.org/developers/x264.html)        | `0.165` (via FFmpeg)      | GPL-2.0-or-later                                                        |
| [x265](https://bitbucket.org/multicoreware/x265_git)         | `4.x` (via FFmpeg)        | GPL-2.0-or-later                                                        |
| [SVT-AV1](https://gitlab.com/AOMediaCodec/SVT-AV1)           | `4.x` (via FFmpeg)        | BSD-3-Clause-Clear and the Alliance for Open Media Patent License 1.0   |
| [libvpx](https://chromium.googlesource.com/webm/libvpx)      | `1.16.0` (via FFmpeg)     | BSD-3-Clause with the WebM additional IP rights grant                   |
| [libvpl](https://github.com/intel/libvpl)                    | `2.x` (via FFmpeg)        | MIT                                                                     |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | `13.0.19.0` (via FFmpeg) | MIT                                                                     |
| [AMF](https://github.com/GPUOpen-LibrariesAndSDKs/AMF)       | `1.5.x` headers (via FFmpeg) | MIT                                                                  |
| [zlib](https://zlib.net/)                                    | `1.3.x` (via FFmpeg)      | zlib                                                                    |

The complete Dear ImGui, FFmpeg, x264, x265, SVT-AV1, libvpx, libvpl, nv-codec-headers, AMF, and zlib license texts are distributed in `licenses/`. Other dependencies are resolved by xmake from their upstream packages; consult each linked project for its complete license text and source code. Playback packages a statically linked FFmpeg command-line executable under `tools/ffmpeg.exe`. It is built with the MSYS2 MINGW64 toolchain against MSYS2's static x264, x265, SVT-AV1, libvpx, libvpl, and zlib packages, and enables the NVENC, AMF, and Quick Sync hardware encoders, which load the GPU driver at runtime. The build recipe is in this repository's `xmake.lua`.

Playback does not redistribute `LeviLamina.dll` or LeviMC's closed-source components. The LeviLamina repository provides `COPYING` and `COPYING.LESSER` for its LGPL-3.0 portions, while `EULA.en.md` and `EULA.zh.md` cover LeviMC closed-source software such as PreLoader and PeEditor.

The SymbolProvider repository contains no `LICENSE`, `COPYING`, `NOTICE`, or `DISCLAIMER.PD` file, and its xmake-repo package recipe does not declare a license. Its sole source file states that it has no assigned copyright and is placed in the Public Domain, while referring to a `DISCLAIMER.PD` file that is not present in the repository. This notice records the upstream state and is not a substitute for legal advice.
