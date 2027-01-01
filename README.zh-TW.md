# <img src="resources/icon/kicadd.svg" width="48" align="top" alt=""> KiCadD

[English](README.md) | 繁體中文

**有 AI 協同設計的 KiCad。** KiCadD 是修剪過的 KiCad，加上 MCP server，讓 Agent（Claude、Cursor 或任何
MCP 用戶端）能在你平常用的編輯器裡，和你一起畫電路圖、選零件、擺件、佈線、檢查，並準備製造檔。

- **桌面協作。** 用 KiCadD 的編輯器打開專案，Agent 的修改和你自己的一樣，按 Ctrl+Z 就能收回；改完若有重新鋪銅，
  鋪銅另算一步。Co-pilot 面板列出 Agent 做了什麼，並有暫停開關。
- **無畫面執行。** 可以在沒有螢幕的伺服器上跑，用來審查、輸出製造檔、批次修改和 CI。
  瀏覽器可以即時看到板子和電路圖。
- **69 個工具。** 涵蓋電路圖、LCSC / JLCPCB 零件、擺件、逐條佈線、檢查與模擬，以及製造輸出。

![左邊是 Agent 的 MCP 呼叫，右邊是 KiCad：先在電路圖畫感測器，再到板子上擺件、佈線](docs/images/session.gif)

*在 Windows 上實錄的一次工作：Claude Code 在開著的板子上加一顆 SHT40 感測器，從電路圖做到佈線完成，最後 ERC 和
DRC 都是 0 錯誤。實際約 96 秒，以 3 倍速播放並縮短等待。左邊依工作紀錄重新排版：每個 MCP 呼叫，和回覆的第一行。*

> **使用前：** 檔案以 KiCad nightly（10.99）格式儲存。KiCad 9 / 10 可能打不開，官方 KiCad 11.0 RC1 可以讀。
> **第一次請先用專案的副本。**

## 實際畫面

以下畫面都來自 Windows 版。這塊 4 層 RP2040 板是 Agent 用 KiCadD，照一頁文字規格從頭設計的：
零件來自 LCSC，擺件和佈線也由它完成，DRC 沒有錯誤。

**Agent 直接修改你開著的板子。** 這裡它重新擺了九顆電容，再加上一顆溫度感測器：畫電路圖子頁、同步到板子、
擺件、佈線。Co-pilot 面板會記下每次修改，按 Ctrl+Z 就能收回。勾選 *Pause agent edits* 後，它就只能讀、不能改。

![Agent 的修改即時出現在板子和 Co-pilot 面板上](docs/images/agent-edits.gif)

**畫出來的電路圖看得懂。** 這是 Agent 畫好的感測器子頁，用的是真實的 LCSC 零件，附註記和子頁接腳：

![Agent 在電路圖編輯器畫的感測器子頁](docs/images/schematic.png)

| 3D 檢視，模型隨 LCSC 零件一起取得 | 瀏覽器檢視：板子、電路圖、Agent 記錄，即時更新 |
|---|---|
| ![3D 檢視器中的板子](docs/images/board-3d.jpg) | ![瀏覽器檢視中的板子](docs/images/browser.png) |

**會量測實際的佈局。** 這是 MCU 端 3.3 V 電源的阻抗，依電容實際的擺放和走線計算（`pdn`），
並和 ngspice 的結果對照；後者用的是 Samsung 為同一批電容提供的 SPICE 模型（3.3 V 偏壓）：

![3.3 V 電源阻抗對頻率的曲線：pdn 與使用 Samsung 模型的 ngspice](docs/images/pdn.png)

第一個尖峰 `pdn` 算出 613 mΩ，Samsung 模型是 806 mΩ，主要是因為 10 µF 電容在偏壓下掉的容量比 `pdn`
估計的多。兩條線用的是同一組由板子算出的安裝電感，以及同一個假設的穩壓器（2 mΩ + 20 nH），這個尖峰會受它影響。
這是模型之間的比較，板子沒有實際量測過。用 [`ci/pdn_spice.py`](ci/pdn_spice.py) 可以重做這張圖。

**做不到時，會說明原因和可以怎麼試。** 這是這塊板子上的真實回覆（節錄）：

```text
U1.22 -> via +3V3: not routed: blocked on the way to via +3V3; the way out of U1.22 is tight at
width 0.4: try a narrower width ...; in the way: track +1V1 (F.Cu) (at 128.75,116.9)
```

## 功能

| 範圍 | 工具（部分） |
|---|---|
| 電路圖 | 用 LCSC 編號或自己的元件庫加零件、連接與畫線、階層式子頁、ERC、編號、輸出 PDF |
| 零件 | 取得 LCSC 零件（封裝、符號、3D 模型、庫存、價格）；依規格搜尋；替 BOM 配對 LCSC 編號 |
| 板子 | 從電路圖同步、自動擺件（去耦電容靠近所屬 IC、板邊接頭朝外）、net class 與 JLCPCB 規則、疊構、控制阻抗線寬、鋪銅與禁區 |
| 佈線 | `route` 和 `route_short` 用 KiCad 自己的佈線器（推擠、繞行）逐條佈線；fanout、縫合過孔、淚滴 |
| 檢查 | `audit`：去耦、ESD、電流與線寬、電壓與間距、回流路徑與平面切割、差分對 skew / 間距、等長、直流壓降、串音篩查、沿線阻抗、絲印。另有 DRC，以及和已存檔案的比較 |
| 模擬 | `simulate`（ngspice，模型來自零件資料）、`pdn`（用實際安裝電感算電源阻抗）、`reflection`（實際走線上的訊號邊緣） |
| 製造 | Gerber、鑽孔、BOM、JLCPCB 用的 CPL；組裝圖 PDF；手焊清單；3D 圖 |
| 電路圖 PDF | 沒有設計檔時，直接讀其他工具輸出的電路圖 PDF：`pdf_find`（文字與位置）、`pdf_render`（把某一區畫成圖）、`pdf_nets`（從圖重建零件、腳位和網路，並列出要核對的地方）。不需要開專案 |

**刻意不做全板自動佈線。** Agent 一次佈一條線，或把外部佈線器的結果當成一批寫入，經過檢查，也能復原
（`add_tracks`）。差分對和等長只檢查、不代畫：請在桌面編輯器用 KiCad 自己的工具調整。

Agent 拿到的是數字，不是結論。檢查會回傳量測值和總覽，只有在 Agent 給了上限時才判斷合不合格
（例如 `skew {"*USB*": 0.15}`）。回覆都盡量簡短，節省 token。

## 和另一個工具比較

兩個 Agent 依同一頁規格設計同一塊 4 層 ESP32-S3 板，各用 KiCadD 和 [Konnect](https://github.com/mixelpixx/Konnect) 做 3 次。
12 塊板都通過官方 KiCad 的 ERC 和 DRC，沒有錯誤。

| 三次的中位數 | Claude＋KiCadD | Claude＋Konnect | Gemini＋KiCadD | Gemini＋Konnect |
|---|---|---|---|---|
| 時間（分） | 10.0 | 20.2 | 8.9 | 21.4 |
| 輸出 token（千） | 68 | 102 | 52 | 112 |
| 有規格項目不符的次數 | 3 次中 0 次 | 3 次中 0 次 | 3 次中 0 次 | 3 次中 3 次 |
| 和鄰近零件對齊 | 54 % | 59 % | 58 % | 79 % |

KiCadD 比較快，Konnect 排得比較整齊。規格和評分都由我們自己做，每組只有 3 次，也沒有實際製板。比較的是 KiCadD beta.30
和 Konnect 0.26.0-rc.2（2027-01-01），這個版本沒有重測。模型、方法、全部數字和限制：**[docs/BENCHMARK.zh-TW.md](docs/BENCHMARK.zh-TW.md)**。

## 安裝

| 平台 | |
|---|---|
| Windows x64 | 從 releases 下載 `kicadd-windows-x64.zip`，解壓後執行 `bin\kicad.exe`。程式未簽章，SmartScreen 會警告一次。 |
| macOS（Apple silicon，15 以上） | `kicadd-macos-arm64.dmg`。未簽章，請先執行一次 `xattr -dr com.apple.quarantine /Applications/KiCadD.app`。 |
| Linux x86_64 | `kicadd-linux-x86_64.AppImage`（glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 或更新版本）。`chmod +x` 後執行就是 KiCad。要當 MCP server 用，請先解開一次：`./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD`（見使用指南）。 |

設定存在 KiCad nightly 的資料夾（`10.99`），不會動到已安裝的 KiCad 9 / 10。

## 接上 Agent

Claude Code（路徑換成你放的位置）：

```sh
claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio
# macOS：/Applications/KiCadD.app/Contents/MacOS/kicadd-mcp
# Linux（AppImage 解到 ~/KiCadD）：claude mcp add kicadd -- ~/KiCadD/AppRun mcp --stdio
```

Claude Desktop / Cursor：

```json
{ "mcpServers": { "kicadd": { "command": "C:\\KiCadD\\bin\\kicadd-mcp.exe", "args": ["--stdio"] } } }
```

接著安裝 skill，讓 Agent 知道這些工具怎麼搭配。把 `skills/kicadd` 複製到 `~/.claude/skills/`（Claude Code），
或上傳 `kicadd-skill.zip`（Claude Desktop）。不支援 skill 的用戶端，可以讀 MCP 資源 `kicadd://skill`。

可以這樣試：*「打開板子，跑一次 audit，告訴我最嚴重的三個問題」*，或
*「在電路圖加一個有 ESD 保護的 USB-C 接頭，只用 LCSC 零件」*。

更多說明（無畫面執行、瀏覽器檢視、Co-pilot 面板）：**[docs/GUIDE.md](docs/GUIDE.md)**
（[English](docs/GUIDE.en.md)）。

## 限制

- 10.99 檔案格式（見上）。一個 server 同時只能開一個專案。
- 不附 KiCad 標準元件庫：請用 LCSC 零件、自己的元件庫，或用 `lib_create_symbol` /
  `lib_create_footprint` 自建。
- EasyEDA 每幾分鐘大約只給 17 顆新零件，之後會拒絕連線約 2 分鐘。KiCadD 會說什麼時候再試；這段期間晶片電阻、
  電容和 LED 由 KiCadD 自己畫，沒有 3D 模型。
- LCSC 零件的封裝來自 EasyEDA，絲印線寬和畫法各家不一，同一塊板子上看起來可能不整齊，有些線條比
  製程規則的最小線寬細（`audit` 會列出數量，KiCad 11 的 DRC 會警告）。不影響銅箔與焊接；在意外觀請改用自己的封裝。
- 不能輸出 STEP / GLB / STL：沒有 OpenCASCADE，3D 模型只支援 VRML。也沒有 ODB++ / IPC-2581。
- BOM 只有 LCSC 編號，沒有廠商料號（料號在電路圖的欄位裡）。
- 這個版本移除了 Python 外掛、外掛與內容管理員，以及模擬器視窗。
- 電路圖 PDF：`pdf_nets` 從圖重建 netlist，需要你對照圖片核對，不能當成原始設計。沒有 OCR：掃描的 PDF
  只能畫成圖。字型的 Unicode 對照表有問題時（常見於中日韓文字），文字會顯示成 `�`。

## 從原始碼建置

KiCadD 是 KiCad master 加上一個 patch 和額外的原始碼：

```sh
git clone https://gitlab.com/kicad/code/kicad.git
cd kicad && git apply ../KiCadD/patches/0001-kicadd-hooks-and-api-server-wakeup.patch && cd ..
cmake -S kicad -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DKICAD_BUILD_QA_TESTS=OFF -DKICAD_BUILD_I18N=OFF -DKICAD_USE_SENTRY=OFF \
      -DKICADD_DIR=$PWD/KiCadD
ninja -C build kicad-cli pcbnew_kiface eeschema_kiface kicadd-mcp

# 無畫面：板子在記憶體裡，MCP server 接到它的 socket
KICAD_RUN_FROM_BUILD_DIR=1 build/kicad/kicad-cli api-server --socket /tmp/kd.sock board.kicad_pcb
build/kicadd-mcp --socket /tmp/kd.sock --stdio
```

測試：`python3 -I client/run_all.py`（端到端，含無畫面和桌面版）。其中幾項會用到 Python client，
需要自己的 venv 和產生的 proto：

```sh
python3 -m venv KiCadD/.venv
KiCadD/.venv/bin/pip install "protobuf>=4.21,<5" pynng
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=kicad/api/proto \
       $(cd kicad/api/proto && find . -name '*.proto' | sed 's|^\./||')
protoc --python_out=KiCadD/client/kicadd_client/_pb --proto_path=KiCadD/proto kicadd/board.proto
```

## 資料來源與授權

- **零件資料。** 封裝、符號和 3D 模型來自 JLCEDA / EasyEDA 元件庫，用 KiCad 內建的 EasyEDA 匯入器轉換。
  搜尋用的零件索引由 [jlcparts](https://github.com/yaqwsx/jlcparts)（MIT）產生。KiCadD 與 LCSC、JLCPCB、
  EasyEDA 沒有任何關係。下單前請對照 datasheet 確認封裝。
- **授權。** GPL-3.0-or-later，和 KiCad 相同。PDF 工具使用
  [PDFium](https://pdfium.googlesource.com/pdfium/)（BSD-3-Clause，部分為 Apache-2.0 等寬鬆授權），由
  [pdfium-binaries](https://github.com/bblanchon/pdfium-binaries) 建置；授權檔在
  `share/licenses/pdfium`（Windows）、`Contents/SharedSupport/licenses/pdfium`（macOS）和
  `usr/share/doc/kicadd/licenses/pdfium`（Linux AppImage）。圖表的字型取自 Liberation Sans
  （SIL Open Font License 1.1，[授權檔](resources/licenses/plot-font-OFL.txt)，也放在 `licenses` 資料夾）。
