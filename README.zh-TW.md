<p align="center">
  <img src="resources/icon/kicadd.svg" width="84" alt="KiCadD logo" />
</p>

<h1 align="center">KiCadD</h1>

<p align="center">
  <b>內建 AI 協同設計的 KiCad。</b><br/>
  基於 KiCad 的精簡發行版，內建原生 MCP server — 讓 Claude、Antigravity 或任何 MCP client 直接在你熟悉的編輯器裡畫電路圖、選 LCSC 零件、擺件、佈線、檢查並輸出製造檔。
</p>

<p align="center">
  <a href="#為什麼用-kicadd"><b>核心優勢</b></a> ·
  <a href="#實際畫面"><b>實際畫面</b></a> ·
  <a href="#快速開始"><b>快速開始</b></a> ·
  <a href="#功能一覽"><b>功能一覽</b></a> ·
  <a href="#評測比較"><b>評測比較</b></a> ·
  <a href="docs/GUIDE.md"><b>使用指南</b></a> ·
  <a href="README.md">English</a>
</p>

<p align="center">
  <img src="docs/images/session.gif" alt="左邊是 Agent 的 MCP 呼叫，右邊是 KiCad：從電路圖新增 SHT40 感測器，再到板子上擺件與佈線" />
</p>

<p align="center">
  <sub>Windows 實錄：Claude Code 在開著的 4 層板上新增 SHT40 感測器，從電路圖做到佈線完成，最後 ERC 與 DRC 皆為 0 錯誤（3 倍速播放，已縮短等待時間）。</sub>
</p>

## 為什麼用 KiCadD

| 特色 | 說明 |
|---|---|
| **原生 stdio MCP 直連 KiCad** | `kicadd-mcp` 直接透過標準 stdio 呼叫 KiCad 自己的佈線、鋪銅與 DRC — 不用管 Python 環境、不用額外裝外掛或橋接程式。 |
| **桌面即時協作 + headless CI** | 在開著的編輯器即時看 Agent 改板（Co-pilot 面板紀錄、支援 `Ctrl+Z` 復原），也能在無畫面伺服器上跑 CI 並用瀏覽器即時檢視。 |
| **LCSC 零件一次到位** | 依規格搜尋、同時取得符號 / 封裝 / 3D 模型、選料即看庫存與價格，不裝外掛就能直接輸出 JLCPCB Gerber、BOM、CPL。 |
| **內建物理檢查，評測快約 2 倍** | 內建 `audit`、ngspice、PDN 阻抗與訊號反射分析；在與 Konnect 的對照評測中，速度約快 2 倍且 token 消耗更少（[見數據](#評測比較)）。 |

## 實際畫面

以下來自一塊由 agent 依單頁規格、用 KiCadD 從頭設計的 4 層 RP2040 板（LCSC 選件、擺件、佈線、DRC 0 錯誤）。

| 結構清楚、附真實 LCSC 零件的電路圖 | 3D 檢視（模型隨 LCSC 零件自動取得） |
|---|---|
| ![Agent 在電路圖編輯器畫的感測器子頁](docs/images/schematic.png) | ![3D 檢視器中的板子](docs/images/board-3d.jpg) |
| **瀏覽器即時檢視（板子、電路圖、Agent 紀錄）** | **PDN 電源阻抗對照 ngspice（Samsung 官方模型）** |
| ![瀏覽器檢視中的板子](docs/images/browser.png) | ![3.3 V 電源阻抗對頻率曲線](docs/images/pdn.png) |

<details>
<summary>展開看更多：桌面即時協作 GIF 與 PDN 對照說明</summary>

**桌面即時協作。** Agent 直接編輯你正在開啟的板子，每次修改都會記在 **Co-pilot 面板**，按 `Ctrl+Z` 就能像自己的操作一樣復原（重新鋪銅另算一步）；勾選 *Pause agent edits* 後，agent 就會切換成唯讀模式。

![Agent 的修改即時出現在板子和 Co-pilot 面板上](docs/images/agent-edits.gif)

**PDN 模型對照說明。** 上圖用板上的實際擺件與走線計算 MCU 端 3.3 V 電源阻抗（`pdn`），對照套用 Samsung 官方 SPICE 模型（3.3 V 偏壓）的 ngspice 模擬結果。兩條曲線共用同一組由板子算出的安裝電感與假設穩壓器（2 mΩ + 20 nH）；峰值差異（613 mΩ vs. 806 mΩ）主要來自 10 µF 電容在直流偏壓下的容值衰減比 `pdn` 估計得多。這張圖僅供模型比較，尚未經實板量測。重現腳本見 [`ci/pdn_spice.py`](ci/pdn_spice.py)。

</details>

**可執行的錯誤提示。** 佈線走不過去時，會直接回報擋路的物件與建議調整方向，而不是只回失敗：

```text
U1.22 -> via +3V3: not routed: blocked on the way to via +3V3; the way out of U1.22 is tight at
width 0.4: try a narrower width ...; in the way: track +1V1 (F.Cu) (at 128.75,116.9)
```

## 快速開始

> **用在現有專案前：** KiCadD 以 KiCad nightly（`10.99`）格式存檔，KiCad 9 / 10 打不開（KiCad 11 可以）。**請先拿專案副本測試**，完整相容性說明見 [相容性與取捨](#相容性與取捨)。

### 1. 下載安裝

| 平台 | 檔案與說明 |
|---|---|
| Windows x64 | 下載 `kicadd-windows-x64.zip`，解壓後執行 `bin\kicad.exe`（未簽章，SmartScreen 會提示一次） |
| macOS（Apple silicon，15+） | `kicadd-macos-arm64.dmg`（未簽章，首次使用請執行 `xattr -dr com.apple.quarantine /Applications/KiCadD.app`） |
| Linux x86_64 | `kicadd-linux-x86_64.AppImage`（glibc 2.39+）— GUI 直接執行即可；若要作為 MCP server，請先解開一次：`./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD` |

設定檔存在 KiCad nightly 的 `10.99` 資料夾內，不會影響電腦上已安裝的 KiCad 9 / 10。

### 2. 接上 Agent

**Claude Code**（路徑請換成你的安裝位置）：

```sh
claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio
# macOS：/Applications/KiCadD.app/Contents/MacOS/kicadd-mcp
# Linux：~/KiCadD/AppRun mcp --stdio
```

**Antigravity CLI**（各平台路徑同上）：

```sh
agy mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio
```

**Claude Desktop：**

```json
{
  "mcpServers": {
    "kicadd": {
      "command": "C:\\KiCadD\\bin\\kicadd-mcp.exe",
      "args": ["--stdio"]
    }
  }
}
```

**安裝 skill** 讓 agent 熟悉 69 個工具怎麼搭配使用：將 `skills/kicadd` 複製到 `~/.claude/skills/`（Claude Code）或 `~/.gemini/config/skills/`（Antigravity CLI），或上傳 `kicadd-skill.zip`（Claude Desktop）；其他 client 可直接讀取 MCP resource `kicadd://skill`。

### 3. 試試這兩句 Prompt

```text
在目前打開的電路圖裡新增一組帶 ESD 保護的 USB-C 接頭（限用 LCSC 零件），
同步到 PCB 後擺在板子下方邊緣並完成佈線，最後用 ERC 和 DRC 驗證。
```

或是用來健檢現有專案：

```text
打開這塊板子，跑一次 audit，告訴我最值得先修的三個問題。
```

完整操作（headless 模式、CI、瀏覽器即時檢視、Co-pilot 面板）請見 **[docs/GUIDE.md](docs/GUIDE.md)**（[English](docs/GUIDE.en.md)）。

## 功能一覽

共 69 個 MCP 工具，涵蓋完整 KiCad 設計流程。完整清單見 **[skills/kicadd/TOOLS.md](skills/kicadd/TOOLS.md)**。

| 場景 | 能力 |
|---|---|
| **電路圖與階層** | 用 LCSC 或自建元件庫放件、拉線與階層式子頁、編號、ERC、輸出 PDF |
| **LCSC / JLCPCB 選件** | 依規格搜尋、替 BOM 配對 LCSC 料號、自動抓符號 / 封裝 / 3D 模型 / 庫存與價格 |
| **板子設定與擺件** | 電路圖同步、自動擺件（去耦靠近 IC、邊緣接頭朝外）、JLCPCB 規則、疊構、控制阻抗線寬、鋪銅與禁區 |
| **逐條互動佈線** | 透過 KiCad 原生推擠 / 繞行佈線器逐條佈線（`route`、`route_short`），另支援 fanout、縫合過孔與淚滴 |
| **設計審查與稽核** | `audit` 檢查去耦、ESD、載流與線寬、間距、回流路徑、平面切割、差分對 skew、等長、壓降、串音、阻抗與絲印，搭配 DRC 與存檔 diff |
| **模擬與訊號/電源完整性** | `simulate`（ngspice）、`pdn`（依實際幾何算電源阻抗）、`reflection`（實際走線上的訊號邊緣） |
| **製造與交付** | JLCPCB 用 Gerber、鑽孔、BOM、CPL、組裝圖 PDF、手焊清單與 3D 渲染圖 |
| **讀懂外部電路圖 PDF** | 沒有原始設計檔也能分析：`pdf_find`、`pdf_render`、`pdf_nets` 從向量圖重建零件、腳位與網路供核對 |

## 架構與設計取捨

![架構圖：AI Agent 透過 MCP 連到 kicadd-mcp，由它操作桌面版或無畫面的 KiCad](docs/images/architecture.zh-TW.svg)

- **MCP 直接呼叫 KiCad，中間沒有 Python。** `kicadd-mcp` 是原生程式，Agent 用標準的 stdio 啟動它，就能直接使用 KiCad 自己的佈線、鋪銅和 DRC，修改也會馬上出現在你的畫面上。
- **刻意不做全板自動佈線。** Agent 每次只佈一條線，或把外部佈線器的結果以一批「可檢查、可復原」的動作寫入（`add_tracks`）。差分對與等長只做自動檢查，實際調整留給你用 KiCad 原生工具處理。
- **回傳量測數據，不替你下武斷結論。** 檢查工具只輸出數值與總覽；只有在 agent 明確指定門檻時（例如 `skew {"*USB*": 0.15}`）才判斷合格與否，回覆也盡量精簡以節省 token。

## 評測比較

讓 Claude Opus 5.6（Claude Code）和 Gemini 4 Neon（Antigravity CLI）依同一頁規格，各用 KiCadD 與 [Konnect](https://github.com/mixelpixx/Konnect) 設計同一塊 4 層 ESP32-S3 板（每組 3 次，共 12 塊）。12 塊板全數通過官方 KiCad 的 ERC 與 DRC（0 錯誤）。

| 3 次中位數 | Opus 5.6＋KiCadD | Opus 5.6＋Konnect | Gemini 4 Neon＋KiCadD | Gemini 4 Neon＋Konnect |
|---|---|---|---|---|
| 時間（分） | 10.0 | 20.2 | 8.9 | 21.4 |
| 輸出 token（千） | 68 | 102 | 52 | 112 |
| 有規格項目未達成的次數 | 0 / 3 | 0 / 3 | 0 / 3 | 3 / 3 |
| 和鄰近零件對齊比例 | 54 % | 59 % | 58 % | 79 % |

KiCadD 速度較快、消耗 token 較少；Konnect 的擺件排得較整齊。*測試版本為 KiCadD `beta.30` 對照 Konnect `0.26.0-rc.2`（2027-01-01，規格與評分皆由我們自行制定與執行；未在正式版重測；樣本數小且未實際製板）。* 完整數據、方法與限制見 **[docs/BENCHMARK.zh-TW.md](docs/BENCHMARK.zh-TW.md)**。

## 相容性與取捨

### 1. MCP 要搭配 KiCadD 內附的 KiCad

Agent 的功能直接做在編輯器裡，所以 MCP server 只能連到我們修改過的 KiCad（以 `10.99` 開發版為基礎）。下載包已經包含它，不必另外安裝，也可以和官方 KiCad 9 / 10 並存。

| 官方 KiCad | 打開 KiCadD 存的檔案 | 搭配 KiCadD 的 MCP |
|---|---|---|
| **KiCad 9 / 10** | 不能（檔案格式較新） | 不能 |
| **KiCad 11**（以 RC1 測試） | 可以 | 不能 |

### 2. 沒有 Python，原本的 KiCad 外掛都不能用

KiCadD 拿掉了 Python、外掛選單和外掛管理員。**靠 KiCad 外掛運作的工具都無法使用**，例如 InteractiveHtmlBom、Freerouting 外掛、Fabrication Toolkit。

- **已經內建的：** JLCPCB 用的 Gerber、BOM、CPL 可以直接輸出，不需要外掛。
- **一定要用外掛時：** 用官方 KiCad 11 打開同一份檔案，在那邊執行。

### 3. 零件來自 LCSC，不是 KiCad 標準元件庫

KiCadD 不附 KiCad 標準元件庫，零件改從 LCSC 找，選好就有真實料號，到 JLCPCB 下單時不必回頭補。

| | 官方 KiCad | KiCadD |
|---|---|---|
| **選零件** | 從標準庫挑通用符號 | 依規格搜尋，或直接輸入 LCSC 料號 |
| **符號、封裝、3D 模型** | 自己配對封裝 | 一次取得，符號已對應好封裝 |
| **料號、庫存、價格** | 自己上網查、自己填 | 選料時就看得到，料號自動帶進 BOM |

- **資料來源：** 規格、庫存和價格來自開源專案 [jlcparts](https://github.com/yaqwsx/jlcparts)，我們每天整理成搜尋索引；你搜尋零件時，超過 7 天的舊資料會自動更新。符號、封裝和 3D 模型來自 EasyEDA。下單前請對照 datasheet。
- **原有的專案和元件庫：** 可以加入自己的元件庫或用 `lib_create_symbol` / `lib_create_footprint` 自建；用了 KiCad 標準庫的舊專案照樣能開。

### 其他限制

- **單一專案：** 一個 MCP server 同時只能開一個專案。
- **EasyEDA 速率限制：** 每幾分鐘大約只能拉取 17 顆新零件，超過後會暫停約 2 分鐘。等待期間，晶片電阻、電容與 LED 會改由本地產生（無 3D 模型）。
- **EasyEDA 封裝與絲印：** 各家封裝的絲印線寬不一，官方 KiCad 11 的 DRC 可能對過細的線條提出警告，KiCadD 則由 `audit` 列出數量（不影響銅箔與焊接）；若在意外觀，請換成自己的封裝。
- **精簡建置與匯出限制：** 移除 OpenCASCADE（3D 僅支援 VRML，無 STEP / GLB / STL）、無 ODB++ / IPC-2581，也移除了模擬器視窗。BOM 輸出的是 LCSC 料號（原廠料號保留在電路圖欄位內）。
- **電路圖 PDF：** `pdf_nets` 是從向量圖重建的 netlist，僅供人工核對，不等同原始設計檔；不支援 OCR，字型 Unicode 對照表損壞時（常見於中日韓文字）會顯示為 `�`。

## 從原始碼建置

<details>
<summary>展開查看 CMake 建置與測試指令</summary>

KiCadD 是在 KiCad master 上套用一個 patch 並加入額外原始碼建置而成：

```sh
git clone https://gitlab.com/kicad/code/kicad.git
cd kicad && git apply ../KiCadD/patches/0001-kicadd-hooks-and-api-server-wakeup.patch && cd ..
cmake -S kicad -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DKICAD_BUILD_QA_TESTS=OFF -DKICAD_BUILD_I18N=OFF -DKICAD_USE_SENTRY=OFF \
      -DKICADD_DIR=$PWD/KiCadD
ninja -C build kicad-cli pcbnew_kiface eeschema_kiface kicadd-mcp

# headless 模式：板子載入記憶體，MCP server 接上 socket
KICAD_RUN_FROM_BUILD_DIR=1 build/kicad/kicad-cli api-server --socket /tmp/kd.sock board.kicad_pcb
build/kicadd-mcp --socket /tmp/kd.sock --stdio
```

端到端測試（含 headless 與桌面版）執行 `python3 -I client/run_all.py`。部分測試會用到 Python client，需另外建立 venv 並產生 proto：

```sh
python3 -m venv KiCadD/.venv
KiCadD/.venv/bin/pip install "protobuf>=4.21,<5" pynng
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=kicad/api/proto \
       $(cd kicad/api/proto && find . -name '*.proto' | sed 's|^\./||')
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=KiCadD/proto kicadd/board.proto
```

</details>

## 資料來源與授權

- **零件資料：** 封裝、符號與 3D 模型來自 JLCEDA / EasyEDA 元件庫，經由 KiCad 內建匯入器轉換；搜尋索引由 [jlcparts](https://github.com/yaqwsx/jlcparts)（MIT）產生。KiCadD 與 LCSC、JLCPCB 或 EasyEDA 無任何關聯，下單前請務必對照 datasheet 確認封裝。
- **授權：** GPL-3.0-or-later（與 KiCad 相同）。PDF 工具使用 [PDFium](https://pdfium.googlesource.com/pdfium/)（BSD-3-Clause / Apache-2.0，由 [pdfium-binaries](https://github.com/bblanchon/pdfium-binaries) 建置），圖表字型取自 Liberation Sans（[SIL OFL 1.1](resources/licenses/plot-font-OFL.txt)）。完整第三方授權檔皆隨各平台發行包放在 `licenses/` 目錄下。
