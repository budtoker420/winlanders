# Third-party notices

Winlanders itself is licensed under the GNU General Public License, version 2 or later ([LICENSE](LICENSE)).
It includes or is distributed with the following third-party components, under their own licences. All of
them are compatible with the GPL.

| Component | Where | Licence |
|---|---|---|
| Dear ImGui 1.93.1 | `third_party/imgui-1.93.1/`, compiled into `winlanders.exe` | MIT |
| AMD FidelityFX Super Resolution 1 (EASU + RCAS) | ported into `runtime/src/video/d3d11.cpp`, compiled into `winlanders.exe` | MIT |
| LLVM clang-cl and lld-link | `toolchain\` in release packages only, not in this repository (licence text: `third_party/llvm/LICENSE.TXT`) | Apache License 2.0 with LLVM Exceptions |

Tools used during development, not included: [decomp-toolkit](https://github.com/encounter/decomp-toolkit)
(MIT / Apache-2.0) produced the function maps in `games/*/symbols.txt`.

Hardware behaviour reimplemented from public documentation and research, notably by the
[Dolphin](https://github.com/dolphin-emu/dolphin) project (GPL-2.0-or-later), is credited in the source
comments where it applies.

---

## Dear ImGui

```
The MIT License (MIT)

Copyright (c) 2014-2026 Omar Cornut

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

## AMD FidelityFX Super Resolution 1

```
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## LLVM (release packages)

clang-cl and lld-link are part of the LLVM Project, licensed under the Apache License v2.0 with LLVM
Exceptions. The complete licence text ships next to them as `toolchain\LLVM-LICENSE.TXT` in every release
package, and is also available at <https://github.com/llvm/llvm-project/blob/main/LICENSE.TXT>.
