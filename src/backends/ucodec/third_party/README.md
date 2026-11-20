# Vendored audio codec headers

These headers are copied unmodified from the upstream projects so that the
player can build without their development packages. The corresponding shared
libraries are **not** linked: `src/backends/ucodec/media/audiodecoder.cpp`
loads them at runtime with `QLibrary`, so they remain optional runtime
dependencies.

| Directory / file | Upstream project | License |
| --- | --- | --- |
| `faad.h`, `neaacdec.h` | faad2 (AAC decoder) | GPL-2.0-or-later / BSD-like (see project) |
| `mpg123.h`, `fmt123.h` | mpg123 | LGPL-2.1-or-later |
| `FLAC/` | libFLAC | BSD-3-Clause |
| `ogg/` | libogg | BSD-3-Clause |
| `vorbis/` | libvorbis | BSD-3-Clause |
| `a52dec/a52.h` | liba52 (a52dec) | GPL-2.0-or-later |

Only the public decoder APIs used by the audio backend are included. If you
update a header, keep it in sync with the library sonames probed at runtime
(see `AudioDecoder::open` in `audiodecoder.cpp`).
