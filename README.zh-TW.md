# OpenPal — 《仙劍奇俠傳》（1995 年 DOS 繁體中文版）原生 Linux 與 Windows 11 執行引擎

[![Made by Antigravity](https://img.shields.io/badge/Made%20by-Antigravity-4285F4?style=flat-square&logo=google&logoColor=white)](https://antigravity.google)

**Language / 語言:** [English](README.md) | 繁體中文（臺灣） | **製作工具：** [Antigravity](https://antigravity.google)（https://antigravity.google）
**遊戲攻略與圖鑑：** [快速通關攻略指南（含 9 張城鎮與迷宮向量地圖）](docs/WALKTHROUGH.zh-TW.md) | [道具、裝備與仙術全圖鑑](docs/ITEMS_AND_MAGIC.zh-TW.md)

**OpenPal**（`openpal` — Linux 版為 `pal-linux`、Windows 11 版為 `pal.exe`）是一套以無塵室（Clean-Room）方式全新開發、採開放原始碼（`GPL-2.0-or-later`）授權的原生 `x86_64` Linux 與 Windows 11 執行引擎，專為 1995 年 MS-DOS 繁體中文版《仙劍奇俠傳》（`PAL!.EXE`）打造。本專案無須透過 DOSBox，即可在輕量級多執行緒 C++20 行程中直接執行原版 16 位元 DOS 執行檔，同時結合即時 OpenGL 3.3 Core GPU 著色器（具備多執行緒 CPU／AVX2 自動備援）、預設不經放大濾鏡失真的清晰原版 Big5 繁體中文字型與數字渲染（另提供 `--hd-font`／`--scale-font` 選項）、原生 OPL2 FM 音樂與選用 General MIDI（`MIDI.MKF` + `.sf2` 音色庫）配樂加上 Sound Blaster DMA PCM 立體聲音效、獨立存檔隔離，以及啟動階段命令列（CLI）遊戲修改器／作弊功能。

## 法律聲明與自備遊戲檔案（BYOG）須知

- **不包含任何專有遊戲資產**：本儲存庫**僅**包含無塵室開發之執行引擎原始碼、建置指令稿及合成單元測試。本儲存庫與預設組態編譯產出之 `pal-linux`、`pal.exe` 二進位執行檔中，均未散佈或內嵌任何大宇資訊（Softstar Entertainment Inc.）之執行檔（`.EXE`）、封裝檔（`.MKF`）、文字／字型檔（`M.MSG`、`WORD.DAT`、`WOR16.FON`、`WOR16.ASC`）或存檔（`.RPG`）。（若您在本機自行啟用選用的 `--embed-game-dir`／`-DPAL_EMBED_GAME_DIR` 模式，將您合法擁有的原版 DOS 遊戲檔案封裝成個人單一執行檔，該編譯產出之執行檔因內含您的原版遊戲資產，僅供您個人本機使用——**嚴禁公開散佈或轉發**。）
- **非官方關聯聲明**：《仙劍奇俠傳》（*The Legend of Sword and Fairy / Chinese Paladin*）為大宇資訊股份有限公司（Softstar Entertainment Inc.）／中手遊（CMGE）之註冊商標。本專案為獨立開發之相容性與數位保存執行環境，與上述商標權人無任何隸屬、合作或背書關係。
- **自備原版遊戲檔案（Bring Your Own Game）**：若要執行預設本機建置並啟動遊戲，您必須自行準備合法擁有的 1995 年《仙劍奇俠傳》MS-DOS 繁體中文版遊戲目錄（包含 `22` 個核心資料／字型／音效檔與受支援之 DOS 執行檔如 `PAL!.EXE`，於 CMake 設定階段與執行期啟動時皆會驗證檔案大小與 SHA-256 雜湊值）。

## 核心特色

- **免 DOSBox 原生 16 位元執行架構**：
  - 採用 `libx86emu` 16 位元 x86 指令模擬，支援真實模式（Real-Mode）A20 1 MB 記憶體位址迴繞、XMS 3.0（`INT 2Fh` `4300h`／`4310h`）、零複製（Zero-Copy）`x86emu_set_page()` 4 MB LIM EMS 4.0（`INT 67h`）頁框映射，以及完整的 DOS `INT 21h`／BIOS／PIT／PIC／8042／`INT 33h` 虛擬環境，可原生解壓並執行 PKLITE 1.14 + Microsoft EXEPACK 壓縮的 `PAL!.EXE`。
  - 原生 VGA Mode 13h（`0xA0000` `320x200` 256 色線性影格緩衝區）硬體模擬，完整捕捉 6 位元 DAC 調色盤、原子化垂直同步／影格鎖存，並提供 60–144 Hz 真彩 24 位元平滑調色盤淡入淡出（預設啟用 `--smooth-fade`，可用 `--no-smooth-fade` 關閉，`--deterministic` 下自動停用）。
  - 不分大小寫的虛擬檔案系統（`INT 21h`），並**預設將遊戲存檔（`1.RPG`..`5.RPG`）完全隔離**至 `$XDG_DATA_HOME/pal/saves`（或 `~/.local/share/pal/saves`；Windows 11 為 `%LOCALAPPDATA%\PAL\saves`），確保您的原版 DOS 遊戲資料夾維持 100% 唯讀不變。
- **即時 OpenGL 3.3 Core GPU 著色器、多執行緒 CPU／AVX2 備援與不放大清晰原版 Big5 中文字型**：
  - 在具備硬體 OpenGL 3.3+ 顯示卡的 Linux 與 Windows 11 電腦上，自動以 GLSL `#version 330 core` 片段著色器（`256x1` `GL_RGBA8UI` 調色盤紋理搭配 `320x200` 索引影格緩衝區）即時執行全部 6 種像素放大演算法（`nearest`、`sharp2x`、預設的 `sharp4x` `1280x800`、`scale2x`、`xbr2x` 與 `xbr4x`）——執行檔零靜態連結 OpenGL 函式庫（執行期透過 `SDL_GL_GetProcAddress` 動態載入）；若無硬體 GPU 或偵測到軟體光柵化驅動程式（`llvmpipe`、`softpipe`、`swrast`、`lavapipe`、`SVGA3D`、`GDI Generic`、`Microsoft Basic Render Driver`、`WARP`），則自動退回多執行緒 CPU 搭配執行期 AVX2 分派之軟體放大器與 `SDL_Renderer`。
  - 經反組譯驗證的 `WOR16.FON`／`WOR16.ASC` Big5 字型、離屏選單複製與 RLE 介面數字掛鉤會以逐像素遮罩追蹤所有 `1x` 文字與數字像素，讓預設的 `--no-scale-font` 模式完整保留原版點陣中文字體（含對話、仙術選單、灰階停用項目與金錢／體力／真氣數字）銳利清晰而不受 xBR／Scale2x 濾鏡扭曲，同時背景美術仍能無縫平滑放大。若想讓 `--scale` 演算法一併放大字型可加上 `--scale-font`，或使用 `--hd-font` 啟用 `4x` EPX／反鋸齒高解析度字型疊層。
  - 預設採用經典 `4:3` CRT 畫面比例（預設 `--window-scale 4` 為 `1280x960`），遊戲中按 `F7` 可隨時在 `4:3` CRT 與 `16:10` 正方像素之間切換。
- **原生 OPL2 FM 音樂、選用 General MIDI（`MIDI.MKF`）與 Sound Blaster 2.0/Pro 立體聲音效**：
  - 取樣精確的 `44.1 kHz` 立體聲混音器，原生整合 `DBOPL` YM3812 OPL2 FM 合成器（預設 `--music opl`，完整播放 `MUS.MKF` 內 86 首 RIX 配樂，無須任何 `.sf2` 音色庫）、選用 Roland MPU-401 General MIDI 配樂引擎（透過 `--music midi` 或 `--soundfont <PATH>` 播放 `MIDI.MKF` 內 86 首多樂器編曲配樂，內建跨平台 `TinySoundFont` `.sf2` 音色庫合成器與 `CC 91` 立體聲空間殘響，Windows 11 無 `.sf2` 時可自動退回系統內建 `winmm.dll`，並於記憶體中即時修復原版 `MPU401.DRV` 遺漏滑音彎音 MSB 位元組之問題）、Sound Blaster 2.0/Pro 8 位元 DMA PCM（播放 `VOC.MKF` 內 211 組音效並觸發 IRQ 7）以及 PC Speaker，並支援 `--music-vol` 與 `--sfx-vol` 獨立音量調整。
- **流暢度、現代操控與章節書籤存檔**：
  - 無節流 CPU 突發排程搭配仙劍專用靜止迴圈讓渡（自動偵測 `PAL_Delay`、`PAL_WaitFrame` 與 `PAL_UpdateKeyState` 忙等迴圈，大幅降低待機 CPU 佔用）、不影響 OPL2／MIDI 配樂原速的獨立加速功能（按 `F4` 切換 `1x / 2x / 4x`；按住 `Tab` 啟動 `16x` 極速快轉）、SDL2 遊戲手把支援、`INT 33h` 滑鼠支援、完整保留原版仙劍快捷鍵（`A/W/S/E/R/F/Q`，並提供選用 `--wasd`）、`--skip-intro` 略過片頭，以及 `--load-save <PATH|N>`（支援數字索引 `0..999`，例如 `SAVES/0.rpg`..`SAVES/50.rpg`）將任意章節書籤 `.rpg` 直接掛載為虛擬 `1.RPG`。
- **啟動階段命令列（CLI）修改器與作弊功能（無遊戲內作弊介面）**：
  - 完整遊戲修改器功能皆僅透過啟動命令列參數與預設組合配置（`--cheat-preset story|god|rich|all`、無敵模式、無限體力／真氣、一擊必殺、起始／無限金錢、全屬性滿級 Lv99、全道具／無限道具、全仙術、不遇敵、按住 `Left Shift` 才生效的穿牆模式，以及經驗值／金錢倍率），絕不在遊戲畫面中顯示任何干擾性 HUD 或外掛選單。
- **可選純記憶體多重結局模式（`--endings`）**：
  - 預設 `--endings canonical` 完整保留 1995 年原版結局；啟用 `--endings branching` 則全程於記憶體內修補 `SSS.MKF` 與 `M.MSG`（不修改任何磁碟檔案，完整相容既有 `.RPG` 存檔），提供 5 種結局路線——**1995 年原版結局（`canonical`）**、**天上人間 大團圓結局（`golden`）**、**仙靈島歸隱 靈兒結局（`linger`）**、**紅顏如月 江湖相伴結局（`yueru`）**與**苗疆情緣 劍仙伴侶結局（`anu`）**——支援聖姑提示與終局道具判定（集齊五靈珠＋聖靈珠共 6 顆靈珠，並於背包留存**額外 36 隻傀儡蟲**（除劇情交給聖姑的 36 隻外）即可解鎖完整 5 路線）、防誤觸循環對話選單，以及可遊玩的第二階段合體水魔獸最終頭目戰（含戰敗即時重戰選項）。直接路線模式（`golden`、`linger`、`yueru`、`anu`；另支援別名 `original`／`1995`／`default`、`branch`／`all`、`reunion`／`true`、`ling`）會於終局高潮觸發並包含第二階段頭目戰。

## 相依套件

在 Debian / Ubuntu 系統上安裝原生 Linux 建置相依套件：

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake pkg-config libsdl2-dev libx86emu-dev libpng-dev
# 選用（建議安裝，以支援 Clang + LTO + PGO 發行版最佳化建置；若需 llvm-bolt，
# 請安裝與 Clang 版本相符的 bolt-<major> 與 libbolt-<major>-dev，或交由
# scripts/ensure_bolt.sh 自動免 root 下載部署）：
sudo apt-get install -y clang lld llvm
```

需求 SDL 版本為 `2.0.12` 以上；若使用早於 `2.0.18` 的 SDL 版本，則無法啟用垂直同步（VSync），影格將一律由宿主端進行時間步調控制。

若您在無 root 權限的機器上建置（且系統已具備 `libpng-dev`），可執行 `./scripts/bootstrap_deps.sh`，將 `libsdl2-dev` 與 `libx86emu` 自動下載並解壓縮至未納入版本控制的本機 `third_party/`（上游 DOSBox 的 `src/opl/dbopl.{h,cpp}` 已內建於儲存庫中；僅在移除且啟用 `deb-src` 時才會重新從 `apt-get source dosbox` 擷取）。

若要在 Debian / Ubuntu 系統上進行 **Windows 11（`pal.exe`）交叉編譯**（無須安裝 Linux 版 `libsdl2-dev`、`libx86emu-dev`、`libpng-dev` 等 `-dev` 套件，`scripts/build_static_deps.sh` 會自動為 `win64` 從原始碼編譯 `zlib`、`libpng`、`libx86emu` 與 `SDL2`）：

```bash
sudo apt-get update
# 預設 Clang + LLD LTO 交叉建置（./scripts/build_win64_static.sh --clang-lto）：
sudo apt-get install -y \
  cmake make curl python3 xz-utils ca-certificates \
  clang lld llvm \
  mingw-w64-common mingw-w64-x86-64-dev \
  gcc-mingw-w64-x86-64-posix g++-mingw-w64-x86-64-posix

# 替代方案 MinGW-w64 GCC 交叉建置（./scripts/build_win64_static.sh --gcc；無須 clang/lld/llvm）：
sudo apt-get install -y \
  cmake make curl python3 xz-utils ca-certificates \
  mingw-w64-common mingw-w64-x86-64-dev \
  gcc-mingw-w64-x86-64-posix g++-mingw-w64-x86-64-posix \
  binutils-mingw-w64-x86-64

# 選用：於 --test／ctest 期間透過 Wine 執行 pal_tests.exe：
sudo apt-get install -y wine64
```

若無 root 權限（或未於系統全域安裝 `mingw-w64` 套件），`scripts/ensure_mingw64.sh` 會自動透過 `apt-get download` 與 `dpkg-deb` 下載並解壓縮所需的 MinGW-w64 `.deb` 套件至未納入版本控制的 `third_party/mingw64/`。

## 編譯建置

### 標準建置（自備原版遊戲檔案）

將 `-DPAL_GAME_DIR` 指向您的原版 `PAL` DOS 遊戲目錄。CMake 會驗證原版檔案並建置 `pal-linux`：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPAL_WARNINGS_AS_ERRORS=ON -DPAL_GAME_DIR=/path/to/pal
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Clang + LTO + 剖析導向最佳化（PGO）+ `llvm-bolt` 建置

`pal-linux` 原生支援 Clang 連結時最佳化（`FULL` 與 `ThinLTO`）、兩階段 **LLVM IR 剖析導向最佳化（PGO）**，以及 **`llvm-bolt` 連結後二進位最佳化**（`ext-tsp` 基本區塊佈局、`cdsort` 快取導向函式重排、冷熱程式碼分離與相同程式碼摺疊）。當 Debian/Ubuntu 主機未預先安裝 `llvm-bolt` 時，`scripts/ensure_bolt.sh` 會自動免 root 下載並解壓縮對應版本的 `bolt-<major>` 與 `libbolt-<major>-dev` 至 `third_party/bolt-<major>/`：

```bash
# 單一指令完成 Clang Full-LTO + IR PGO + llvm-bolt 建置（使用暫存隔離 --save-dir
# 以真實 PAL!.EXE xBR4x、銳利 1x Big5 字型、OPL2 + General MIDI 與合成測試工作負載進行訓練）：
./scripts/build_clang_lto.sh --pgo-bolt --clean --test \
  --game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# 標準單階段 Clang Full-LTO 建置（加上 --thin 可改用 ThinLTO）：
./scripts/build_clang_lto.sh --test -DPAL_WARNINGS_AS_ERRORS=ON -DPAL_GAME_DIR=/path/to/pal

# 等效的直接 CMake 呼叫（亦可使用：cmake --preset clang-lto -DPAL_GAME_DIR=/path/to/pal）：
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPAL_USE_CLANG=ON -DPAL_ENABLE_LTO=ON -DPAL_LTO_MODE=FULL -DPAL_GAME_DIR=/path/to/pal
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 公開 CI／純引擎建置（無須遊戲檔案）

貢獻者與 CI 執行環境無須擁有原版遊戲檔案，即可在 `-Wall -Wextra -Wpedantic -Werror` 下編譯 `pal-linux` 與 `pal_tests`，並在 ASan + UBSan、ThreadSanitizer（TSan）以及 Clang `llvm-cov` 原始碼覆蓋率檢測（第一方原始碼行覆蓋率 `>= 90%`）下執行完整合成測試套件：

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DPAL_CI_NO_GAME=ON -DPAL_ENABLE_SANITIZERS=ON -DPAL_WARNINGS_AS_ERRORS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

# ThreadSanitizer
cmake -S . -B build-tsan -DPAL_CI_NO_GAME=ON -DPAL_ENABLE_TSAN=ON -DPAL_WARNINGS_AS_ERRORS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure

# Clang 原始碼級別程式碼覆蓋率報告（llvm-cov）
./scripts/run_coverage.sh --min-line-pct 90
```

### CMake 建置選項

- `-DPAL_GAME_DIR=/path/to/pal`：使用者自備之 DOS 版 `PAL` 目錄路徑（除非啟用 `PAL_CI_NO_GAME=ON` 或已指定 `PAL_EMBED_GAME_DIR`，否則將於設定階段進行驗證）。
- `-DPAL_EMBED_GAME_DIR=/path/to/pal`：選用的個人單一執行檔內嵌模式（預設為空字串 `""`）。建置時會驗證原版 DOS 檔案，透過 `zlib` 壓縮輸出至 `${CMAKE_BINARY_DIR}/generated/embedded_game_data.cpp`（絕不修改原始碼目錄），並直接封裝進 `pal-linux`／`pal.exe`。**使用此選項編譯之執行檔僅限個人本機自用，嚴禁公開散佈。**
- `-DPAL_CI_NO_GAME=ON`：在無本機遊戲檔案的情況下建置純引擎與合成測試套件（預設為 `OFF`）。
- `-DPAL_USE_CLANG=ON`：自動探索配對的 `clang` 與 `clang++`（預設為 `OFF`）。
- `-DPAL_ENABLE_LTO=ON|OFF`：啟用連結時最佳化（Clang 非 `Debug`、非 Sanitizer 且非覆蓋率組態預設為 `ON`）。
- `-DPAL_LTO_MODE=FULL|THIN`：選擇 Clang 完整 LTO（`-flto`，預設）或 ThinLTO（`-flto=thin`）。
- `-DPAL_PGO_MODE=OFF|GENERATE|USE`：選擇 Clang LLVM IR PGO 階段（搭配 `PAL_PGO_PROFILE_DIR` 與 `PAL_PGO_PROFILE_FILE`）。
- `-DPAL_BOLT_RELOCS=ON|OFF`：為 `pal-linux` 輸出 `-Wl,--emit-relocs` 重定位區段供 `llvm-bolt` 使用（預設為 `OFF`）。
- `-DPAL_ENABLE_AVX2=ON|OFF`：相容性切換開關（預設為 `OFF`）。`simd_blend.cpp` 中的 AVX2 核心在 `x86_64` 上一律編譯並於執行期透過 `__builtin_cpu_supports("avx2")` 自動分派，全域不加 `-mavx2` 以確保可於基礎 `x86_64` CPU 執行。
- `-DPAL_WARNINGS_AS_ERRORS=ON`：將編譯器警告視為錯誤（`-Werror`）。
- `-DPAL_ENABLE_SANITIZERS=ON`：啟用 AddressSanitizer + UndefinedBehaviorSanitizer（與 `PAL_ENABLE_TSAN` 互斥）。
- `-DPAL_ENABLE_TSAN=ON`：啟用 ThreadSanitizer（與 `PAL_ENABLE_SANITIZERS` 互斥）。
- `-DPAL_ENABLE_COVERAGE=ON`：啟用 Clang 原始碼級別程式碼覆蓋率檢測。
- `-DPAL_STATIC=ON`：可攜式靜態建置模式，從 `PAL_STATIC_PREFIX` 靜態連結 SDL2、libx86emu、libpng、zlib、`libstdc++` 與 `libgcc`（預設為 `OFF`）。
- `-DPAL_STATIC_PREFIX=<DIR>`：由 `scripts/build_static_deps.sh` 建立之靜態相依套件前綴目錄。

### 可攜式 Linux 靜態建置（`pal-linux`）

只需建置一次 `pal-linux`，即可直接複製到任何具備相容 glibc 版本的 `x86_64` Linux 電腦執行——目標機器無須安裝 SDL2、libx86emu、libpng、zlib 或 C++ 執行期函式庫，亦無任何 `RPATH` 或 `LD_LIBRARY_PATH`：

```bash
# Clang + Full-LTO + IR PGO（含 libx86emu.a）+ llvm-bolt 可攜式靜態建置：
./scripts/build_static.sh --clang-lto --pgo-bolt --clean --test \
  --game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# 單階段 Clang + Full-LTO 可攜式靜態建置：
./scripts/build_static.sh --clang-lto --test -DPAL_GAME_DIR=/path/to/pal   # 或加上 -DPAL_CI_NO_GAME=ON

# 系統預設編譯器（GCC）可攜式靜態建置：
./scripts/build_static.sh --test -DPAL_GAME_DIR=/path/to/pal
# => build-static/pal-linux、build-static/THIRD_PARTY_LICENSES.txt
```

`scripts/build_static_deps.sh` 會自動下載通過 SHA-256 驗證的上游套件（`SDL2 2.30.12`、`libx86emu 3.5`、`libpng 1.6.59`、`zlib 1.3.2`）並編譯為靜態 PIC 封存檔（`--clang-lto` 下為 LLVM bitcode `.a`）。`scripts/verify_static_binary.sh` 會驗證僅動態依賴 glibc 核心函式庫、無 `RPATH`／`RUNPATH` 且無主機路徑外洩。顯示、GPU 與音訊堆疊（X11、Wayland、GLX/EGL、PulseAudio、PipeWire、ALSA）皆於執行期由 SDL2 動態 `dlopen()` 載入。

重新散佈靜態執行檔時，請務必隨附 [LICENSE](LICENSE) 與 `build-static/THIRD_PARTY_LICENSES.txt`（詳見 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）。

### Windows 11 獨立可攜式靜態建置（`pal.exe`）

支援跨平台交叉編譯（或於 MSYS2 MinGW-w64 下原生建置）完全獨立的 `x86_64` Windows 11 PE32+ 執行檔（`pal.exe`），**完全不依賴任何非系統內建之外部 DLL**——將 `SDL2 2.30.12`、`libx86emu 3.5`、`libpng 1.6.59`、`zlib 1.3.2`、`libstdc++`、`libgcc` 與 `libwinpthread` 全數靜態封裝進 `.exe` 中：

```bash
# 單一指令執行 Clang + LLD Full-LTO Windows 11 靜態交叉建置並封裝可攜式 .zip：
./scripts/build_win64_static.sh --clang-lto --clean --package-zip --test \
  -DPAL_GAME_DIR=/path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# 純引擎／CI 建置（無須本機遊戲檔案；亦支援 --thin-lto 或 --gcc）：
./scripts/build_win64_static.sh --clang-lto --test -DPAL_CI_NO_GAME=ON -DPAL_WARNINGS_AS_ERRORS=ON
# => build-win64/pal.exe、build-win64/THIRD_PARTY_LICENSES.txt、build-win64/pal-win64-portable.zip
```

- **交叉建置相依套件與免 Root 自動部署 MinGW-w64 工具鏈**：請先安裝[相依套件](#相依套件)所列之 Debian/Ubuntu 交叉編譯套件（無須安裝 Linux `-dev` 套件）。若系統未安裝全域 `/usr/x86_64-w64-mingw32` sysroot，`scripts/ensure_mingw64.sh` 會自動解壓縮 Debian/Ubuntu 的 `mingw-w64-common`、`mingw-w64-x86-64-dev`、`gcc-mingw-w64-x86-64-posix` 與 `g++-mingw-w64-x86-64-posix`（使用 `--gcc` 時另含 `binutils-mingw-w64-x86-64`）套件至未納入版本控制的 `third_party/mingw64/`。若需於 `--test` 執行 `pal_tests.exe`，可另外安裝選用的 `wine64`。
- **Windows 11 子系統、應用程式資訊清單與安全性強化**：
  - `pal.exe` 連結為 `IMAGE_SUBSYSTEM_WINDOWS_GUI`（檔案總管雙擊不閃黑窗），從 `wt.exe`／PowerShell／`cmd.exe` 執行時會自動掛接回父層主控台輸出訊息。
  - 內嵌 `src/win32/pal.manifest`，宣告 `PerMonitorV2` 多螢幕高 DPI 感知與 `<activeCodePage>UTF-8</activeCodePage>`，使用 `CommandLineToArgvW` 轉換 UTF-8 命令列參數，並啟用 `HIGH_ENTROPY_VA`、`DYNAMIC_BASE`、`NX_COMPAT`、`--no-insert-timestamp` 與 `16 MB` 堆疊保留空間。
  - `scripts/verify_win64_binary.sh` 會驗證 PE32+ 標頭、`.rsrc` 資訊清單、LLVM bitcode 靜態封存檔與 COFF 匯入表，確保無任何非 Windows 系統內建 DLL。
- **Windows 11 可攜式資料夾結構**：將 `pal-win64-portable.zip` 解壓縮並與原版 `pal\` 資料夾並排放置，雙擊 `pal.exe` 即可開始遊玩：
  ```text
  pal-win64\
  ├── pal.exe                   (獨立封裝之 Windows 11 GUI 遊戲執行引擎)
  ├── pal\                      (使用者自備原版 DOS PAL 遊戲檔案；亦可用 PAL_GAME_DIR / --game-dir)
  ├── README-WINDOWS.txt
  ├── LICENSE
  ├── THIRD_PARTY_LICENSES.txt
  ├── README.md
  └── README.zh-TW.md
  ```

### 個人單一執行檔獨立封裝建置（無須外部 `pal` 資料夾）

若您希望將合法擁有的原版遊戲檔案直接封裝進單一獨立的 `pal.exe`（Windows 11）或 `pal-linux`（Linux），建置時傳入 `--embed-game-dir /path/to/pal`（或 `-DPAL_EMBED_GAME_DIR=/path/to/pal`）：

```bash
# Windows 11 單一 pal.exe 個人獨立封裝建置：
./scripts/build_win64_static.sh --clang-lto --clean --package-zip --test \
  --embed-game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON

# Linux 可攜式靜態單一執行檔個人獨立封裝建置：
./scripts/build_static.sh --clang-lto --clean --test \
  --embed-game-dir /path/to/pal -DPAL_WARNINGS_AS_ERRORS=ON
```

- 建置時 `cmake/generate_embedded_vfs.py` 會驗證原版檔案並以 `zlib` 壓縮輸出至 `${CMAKE_BINARY_DIR}/generated/embedded_game_data.cpp`（不含主機路徑字串），僅連結至 `pal.exe`／`pal-linux`（`pal_tests` 不內嵌）。
- 進度存檔（`1.RPG`..`5.RPG`）會自動持久化於 Windows 11 的 `%LOCALAPPDATA%\PAL\saves`（Linux 為 `$XDG_DATA_HOME/pal/saves` 或 `~/.local/share/pal/saves`）。
- **僅限個人本機使用**：此模式編譯產出的執行檔內含專有原版 DOS 遊戲檔案，**嚴禁散佈或轉發**。

## 執行遊戲與操作熱鍵

```bash
./build/pal-linux --game-dir /path/to/pal
```

### 遊戲操作與便利熱鍵

預設完整保留《仙劍奇俠傳》原版 DOS 鍵盤配置（戰鬥與選單快捷鍵 `A` 攻擊、`W` 投擲、`S` 狀態、`E` 裝備／使用、`R` 重複、`F` 圍攻、`Q` 逃跑）：

| 輸入方式／熱鍵 | 功能說明 |
| :--- | :--- |
| **方向鍵／數字鍵盤** | 移動與選單導覽（加上 `--wasd` 可額外將 `W/A/S/D` 對應至方向鍵） |
| **`Space`／`Enter`** | 確認／對話／調查／開啟戰鬥指令 |
| **`Esc`／`Alt`** | 取消／開啟系統選單 |
| **原版戰鬥熱鍵（`A`/`W`/`S`/`E`/`R`/`F`/`Q`）** | 完整保留原版 DOS 仙劍戰鬥與選單快捷鍵 |
| **滑鼠（`INT 33h`）** | 支援遊戲內滑鼠點擊與移動操控 |
| **SDL2 遊戲手把** | 十字鍵／左類比搖桿移動、`A`／`Start` 確認（`Space`／`Enter`）、`B` 選單／取消（`Esc`）、`X`/`Y`/`LB`/`RB` 戰鬥快捷鍵（`R`/`E`/`A`/`F`）、`Back` 切換遊戲速度 |
| **`F4`** | 循環切換遊戲速度（`1x`／`2x`／`4x`；OPL2／General MIDI 背景音樂維持 `1.0x` 原速） |
| **按住 `Tab`** | 按住期間啟動 `16x` 極速快轉（Turbo） |
| **`F5`** | 循環切換即時畫面放大演算法（`nearest` → `sharp2x` → `sharp4x` → `scale2x` → `xbr2x` → `xbr4x`） |
| **`F7`** | 切換顯示比例（`4:3` CRT ↔ `16:10` 正方像素） |
| **`F11`／`Alt+Enter`** | 切換無邊框桌面全螢幕／視窗模式 |

### 一般命令列選項（CLI Options）

所有接受參數值的旗標皆同時支援 `--flag <VALUE>` 與 `--flag=<VALUE>`：

- `--game-dir <DIR>`：指定原版 DOS `PAL` 遊戲目錄（亦可透過 `PAL_GAME_DIR` 環境變數，或將 `pal/` 置於執行檔同目錄）。
- `--save-dir <DIR>`：指定 `1.RPG`..`5.RPG` 存檔寫入目錄（預設為 Linux `$XDG_DATA_HOME/pal/saves`／`~/.local/share/pal/saves`、Windows 11 `%LOCALAPPDATA%\PAL\saves`，保持 `--game-dir` 唯讀）。
- `--load-save <PATH|N>`：將任意 `.rpg` 存檔（或輸入數字索引 `0..999` 對應 `SAVES/<N>.rpg` 章節書籤，例如 `0..50`）載入至 `--save-dir` 作為虛擬 `1.RPG`，進入標題畫面即可直接讀取「舊的回憶」。
- `--exe <NAME>`：指定要執行的 DOS 執行檔名稱（預設為 `PAL!.EXE`）。
- `--skip-intro`：略過片頭開場動畫，直接進入標題選單。
- `--scale <nearest|sharp2x|sharp4x|scale2x|xbr2x|xbr4x>`：設定初始像素放大演算法（預設為 `sharp4x`）。
- `--aspect <4:3|16:10>`：設定顯示畫面比例（預設為 `4:3` CRT）。
- `--no-scale-font`：保持 Big5 中文字型與介面數字以原版 `1x` 銳利點陣呈現而不套用像素放大濾鏡，僅放大背景與場景美術（**預設值**）。
- `--scale-font`：允許目前的 `--scale` 放大演算法一併處理字型與數字像素。
- `--hd-font`：啟用 `4x` EPX／反鋸齒 `WOR16.FON`／`WOR16.ASC` 高解析度 Big5 中文字型疊層。
- `--no-hd-font`：`--no-scale-font` 的向下相容別名。
- `--smooth-fade`／`--no-smooth-fade`：啟用（**預設值**）或停用 60–144 Hz 真彩 24 位元平滑 VGA 調色盤淡入淡出（`--deterministic` 模式下自動停用）。
- `--window-scale <1..8>`：設定初始視窗縮放倍率（預設為 `4`，對應 `1280x960` `4:3`）。
- `--speed <1|2|4>`：設定初始遊戲速度倍率（預設為 `1`）。
- `--music <opl|midi>`：選擇背景音樂引擎（預設 `opl` 以 YM3812 OPL2 FM 播放 `MUS.MKF`；`midi` 則透過 Roland MPU-401 General MIDI 播放 `MIDI.MKF`，若找不到有效 `.sf2` 音色庫——且於 Windows 11 亦無可用之互動式 `winmm.dll` MIDI 裝置時——會輸出警告並自動退回 OPL2 FM 音樂）。
- `--soundfont <PATH>`：指定 General MIDI 專用之 SoundFont 2（`.sf2`）音色庫檔案路徑（未明確指定 `--music` 時會自動啟用 `--music midi`；若明確指定的音色庫檔案不存在或格式無效則會立即報錯結束）。若使用 `--music midi` 而未傳入 `--soundfont`，OpenPal 會依序搜尋 `PAL_SOUNDFONT` 環境變數、執行檔同目錄與 `--game-dir`（`soundfont.sf2`、`default.sf2`、`gm.sf2`、`soundfonts/*.sf2`）、使用者資料目錄（Linux 為 `$XDG_DATA_HOME/pal/soundfonts` 或 `~/.local/share/pal/soundfonts`；Windows 11 為 `%LOCALAPPDATA%\PAL\soundfonts` 或 `%APPDATA%\PAL\soundfonts`）、Linux 系統預設音色庫（`/usr/share/sounds/sf2/...`、`/usr/share/soundfonts/...`），以及 Windows 11 互動模式下之系統內建 `winmm.dll`（`MIDI_MAPPER`）備援合成器。
- `--music-vol <0..100>`：設定背景音樂（OPL2 RIX 與 General MIDI）音量百分比（預設為 `100`）。
- `--sfx-vol <0..100>`：設定 Sound Blaster VOC 音效音量百分比（預設為 `100`）。
- `--endings <canonical|branching|golden|linger|yueru|anu>`：可選純記憶體多重結局模式（不分大小寫；別名：`original`／`1995`／`default` → `canonical`、`branch`／`all` → `branching`、`reunion`／`true` → `golden`、`ling` → `linger`）。預設 `canonical` 完整保留 1995 年原版結局；`branching` 啟用聖姑提示與終局道具條件判定（未集齊靈珠時可選**苗疆情緣 劍仙伴侶結局（`anu`）**或 **1995 年原版結局**；集齊五靈珠＋聖靈珠共 6 顆靈珠額外解鎖**仙靈島歸隱 靈兒結局（`linger`）**；若背包中另留存**額外 36 隻傀儡蟲**（除劇情交給聖姑的 36 隻外）則再解鎖**天上人間 大團圓結局（`golden`）**與**紅顏如月 江湖相伴結局（`yueru`）**共 5 種路線）、防誤觸循環劇情選項，以及可遊玩的第二階段合體水魔獸最終頭目戰（含戰敗即時重戰選項）；直接路線模式（`golden`、`linger`、`yueru`、`anu`）於終局擊敗拜月教主後的高潮處跳過道具判定，直接進入該路線之可遊玩第二階段頭目戰與專屬尾聲，全程僅於記憶體內套用，不修改原版磁碟檔案且相容既有 `.RPG` 存檔。
- `--wasd`：將 `W/A/S/D` 對應為方向鍵（預設關閉以保留仙劍原版戰鬥熱鍵）。
- `--fullscreen`／`--windowed`：以無邊框桌面全螢幕或視窗模式啟動（預設 `--windowed`）。
- `--no-mouse-warp`：停用 DOS `INT 33h AX=0004h` 自動吸附滑鼠游標。
- `--renderer <auto|gpu|cpu>`：選擇渲染後端（`auto` 會自動探測硬體 OpenGL 3.3 Core GPU，偵測到軟體光柵化或無 GPU 時自動退回多執行緒 CPU／AVX2 + `SDL_Renderer`）。
- `--threads <0..64>`：CPU 放大與字型合成共用的工作執行緒池數量（`0` 為自動決定）。
- `--headless-script <S>` 與 `--deterministic`：在 SDL `dummy` 視訊驅動下執行以 `;` 分隔的自動化測試腳本後結束（結尾請加 `quit`）。
- `--profile-frames <TSV>`：將逐影格模擬、放大、上傳與呈現耗時寫入 TSV 檔案。

## 啟動命令列修改器與作弊功能（僅限啟動參數）

所有遊戲修改器與作弊功能皆**嚴格於啟動時透過 CLI 參數與預設組合設定**——刻意不提供遊戲內作弊選單、作弊熱鍵或畫面 HUD 覆蓋，以保持原汁原味的遊玩介面。

### 修改器預設組合（`--cheat-preset <NAME>`）

| 預設組合 | 啟用項目 |
| :--- | :--- |
| `story` | `--cheat-god`、`--cheat-no-encounters`、`--cheat-inf-cash`（純劇情無壓力體驗） |
| `god` | `--cheat-god`、`--cheat-one-hit`、`--cheat-max-stats`、`--cheat-all-spells`（全能劍神模式） |
| `rich` | `--cheat-inf-cash`、`--cheat-all-items`、`--cheat-inf-items`（富甲天下道具全滿） |
| `all` | 一次啟用所有作弊功能（含 `god`、`inf-hp`、`inf-mp`、`one-hit`、`inf-cash`、`max-stats`、`all-items`、`inf-items`、`all-spells`、`no-encounters`、`noclip`、`--cheat-xp-mult 5`、`--cheat-gold-mult 5`） |

### 單項修改器旗標

| 旗標 | 功能說明 |
| :--- | :--- |
| `--cheat-god` | 每影格補滿全隊體力與真氣，並免疫中毒與異常狀態 |
| `--cheat-inf-hp` | 全隊體力（HP）常駐補滿至上限 |
| `--cheat-inf-mp` | 全隊真氣（MP）常駐補滿至上限 |
| `--cheat-one-hit` | 戰鬥中將敵方血量壓至 1，達成一擊必殺 |
| `--cheat-cash <N>` | 注入起始金錢（`0..9999999` 文） |
| `--cheat-inf-cash` | 金錢常駐補滿至 `9,999,999` 文 |
| `--cheat-max-stats` | 全隊等級升至 `99` 級，並將武術、靈力、防禦、身法、吉運設為最大值 |
| `--cheat-all-items` | 背包填入 `99` 個精選常用消耗品與裝備道具 |
| `--cheat-inf-items` | 已擁有之道具數量常駐保持 `>= 99` |
| `--cheat-all-spells` | 解鎖全體隊員完整仙術表 |
| `--cheat-no-encounters` | 將地圖怪物追擊距離歸零，避免遇敵進入戰鬥 |
| `--cheat-noclip` | **僅於按住 `Left Shift` 鍵期間**可無視牆壁與障礙物穿牆行走（放開即恢復正常碰撞） |
| `--cheat-xp-mult <1..100>` | 戰鬥經驗值（EXP）倍率（`1..100`） |
| `--cheat-gold-mult <1..100>` | 戰鬥／任務金錢獲得倍率（`1..100`） |

使用範例：

```bash
# 純劇情模式，並自動載入第 15 號章節書籤至存檔 1：
./build/pal-linux --game-dir /path/to/pal --load-save 15 --cheat-preset story

# 自訂修改器：無敵 + 按住 Left Shift 穿牆 + 10 倍經驗值 + 略過片頭：
./build/pal-linux --game-dir /path/to/pal --cheat-god --cheat-noclip --cheat-xp-mult 10 --skip-intro

# 多重結局模式（五靈珠 + 聖靈珠 + 背包額外 36 隻傀儡蟲有機解鎖，
# 或搭配 50 號書籤於終局高潮直接體驗大團圓結局與第二階段頭目戰）：
./build/pal-linux --game-dir /path/to/pal --endings branching
./build/pal-linux --game-dir /path/to/pal --load-save 50 --endings golden
```

## 授權條款（License）

OpenPal（`pal-linux`／`pal.exe`）採用 **GNU 通用公共授權條款第 2.0 版或更新版本（`GPL-2.0-or-later`）** 釋出；完整條款請參閱 [LICENSE](LICENSE)，第三方元件授權資訊請參閱 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)（包含源自 DOSBox 之 `DBOPL` `GPL-2.0-or-later`、`TinySoundFont` `MIT`、`libx86emu` `HPND-sell-variant`、`SDL2` `Zlib`、`libpng` `libpng-2.0`、`zlib` `Zlib`）。
