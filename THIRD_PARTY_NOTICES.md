# Third-Party Notices

This repository contains **no game assets, ISOs, or proprietary SDK sources**
(`rwsdk/`, `dolphin/`, `bink/`). External references used during development
and builds are pinned in `sources.lock.json` and excluded from git via
`.gitignore`.

## `zcanann/bfbb` (CC0-1.0)

The native C++ build system (`tools/build_port.py`) compiles game-logic sources
from a local read-only checkout of `https://github.com/zcanann/bfbb.git` at
commit `198538632041411d4f6f3adf708166b2cbd09435` (`src/SB/Core/x/` and
`src/SB/Game/`, root license CC0-1.0), excluding bundled proprietary SDK
sources (`rwsdk/`, `dolphin/`, `bink/`).

`src/port/Core/psp/iParMgr.cpp` translates particle manager helpers from
`Core/p2/iParMgr.cpp` of that same pinned revision for scalar PSP execution.

## `TotalKommando/psp-media-toolkit` (MIT)

`tools/build_xmb_media.py` adapts the `PSMF0014` container layout and
`ICON1.PMF` muxer/inspector specification from
`TotalKommando/psp-media-toolkit`:

```text
MIT License

Copyright (c) 2026 Total Kommando

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## PSPDEV / PSPSDK (BSD-3-Clause)

PSP platform setup, GU initialization, and controller/callback lifecycle
follow the open PSPSDK documentation and samples (in particular
`src/samples/gu/cube/cube.c`). Other PSPDEV components retain their own
licenses.

```text
Copyright (c) 2005  adresd
Copyright (c) 2005  Marcus R. Brown
Copyright (c) 2005  James Forshaw
Copyright (c) 2005  John Kelley
Copyright (c) 2005  Jesper Svennevid
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.
3. The names of the authors may not be used to endorse or promote products
   derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE AUTHORS ``AS IS'' AND ANY EXPRESS OR
IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY DIRECT, INDIRECT,
INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```
