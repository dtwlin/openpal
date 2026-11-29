# Third-Party Notices

OpenPal (`pal-linux`, `pal.exe`) is licensed under the GNU General Public License v2.0 or later (`GPL-2.0-or-later`). See [LICENSE](LICENSE) for full terms.

## Bundled / Linked Third-Party Components

OpenPal compiles in-tree vendored synthesizer sources (`DBOPL`, `TinySoundFont`) statically into all builds, and links external libraries dynamically by default or statically when built with `-DPAL_STATIC=ON`:

1. **DBOPL YM3812 / YMF262 FM Synthesizer (`src/opl/dbopl.h`, `src/opl/dbopl.cpp`)**
   - Upstream: DOSBox Team (DOSBox 0.74-3, https://www.dosbox.com/)
   - Copyright: Copyright (C) 2002-2019 The DOSBox Team
   - License: GNU General Public License v2.0 or later (`GPL-2.0-or-later`)

2. **libx86emu**
   - Upstream: Steffen Winterfeldt / openSUSE (https://github.com/wfeldt/libx86emu)
   - Copyright: Copyright (C) SciTech Software / David Mosberger-Tang / Egbert Eich / SUSE LINUX GmbH
   - License: HPND-sell-variant (X11/BSD-style permissive)

3. **SDL2 (Simple DirectMedia Layer)**
   - Upstream: Sam Lantinga / libsdl-org (https://www.libsdl.org/)
   - Copyright: Copyright (C) Sam Lantinga
   - License: Zlib License

4. **libpng**
   - Upstream: PNG Development Group (https://www.libpng.org/)
   - License: libpng-2.0 License

5. **zlib**
   - Upstream: Jean-loup Gailly and Mark Adler (https://zlib.net/)
   - Copyright: Copyright (C) Jean-loup Gailly and Mark Adler
   - License: Zlib License

6. **GNU Compiler Collection Runtime Libraries (`libstdc++`, `libgcc`, statically linked under `-DPAL_STATIC=ON`)**
   - Upstream: Free Software Foundation / GCC Project (https://gcc.gnu.org/)
   - License: GNU General Public License v3.0 or later with the GCC Runtime Library Exception v3.1 (`GPL-3.0-or-later WITH GCC-exception-3.1`)

7. **MinGW-w64 Runtime & `winpthreads` (`libwinpthread.a`, statically linked in Windows `-DPAL_STATIC=ON` builds)**
   - Upstream: MinGW-w64 Project (https://www.mingw-w64.org/)
   - License: Zope Public License 2.1 (`ZPL-2.1`) / MIT / BSD-3-Clause (see bundled `mingw-w64-common` and `mingw-w64-x86-64-dev` copyright notices in `THIRD_PARTY_LICENSES.txt`)

8. **TinySoundFont (`src/midi/tsf.h`, `src/midi/tsf_impl.cpp`)**
   - Upstream: Bernhard Schelling (https://github.com/schellingb/TinySoundFont, commit `a3621a19c6504885cd9583e6e26c35bc954fc8ec`)
   - Modifications: Includes OpenPal memory-safety, UBSan/C++20 compliance, and General MIDI / SoundFont 2 bank-select hardening fixes (2026).
   - Copyright: Copyright (C) 2017-2025 Bernhard Schelling; based on SFZero, Copyright (C) 2012 Steve Folta (https://github.com/stevefolta/SFZero)
   - License: MIT License (`MIT`)

   ```text
   Permission is hereby granted, free of charge, to any person obtaining a copy of this
   software and associated documentation files (the "Software"), to deal in the Software
   without restriction, including without limitation the rights to use, copy, modify, merge,
   publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
   to whom the Software is furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in all
   copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
   INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
   PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
   LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
   TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
   USE OR OTHER DEALINGS IN THE SOFTWARE.
   ```

## Clean-Room & Non-Affiliation Notice

*The Legend of Sword and Fairy / Chinese Paladin* (`仙劍奇俠傳`) is a trademark of Softstar Entertainment Inc. (`大宇資訊`). OpenPal is an independent clean-room compatibility and preservation runtime and contains zero proprietary Softstar executables, scripts, archives, fonts, music, audio, graphics, or data files. Users must supply their own legally owned copy of the original DOS game.
