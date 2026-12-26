<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；63 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史、編輯、過孔、批次走線、去耦、散熱、平面缺口、三極體、搜尋伺服器測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；桌面版在 Windows、macOS、Linux AppImage 上只有人工試用。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.26）
- **`simulate` 支援三極體（NPN / PNP）：** 用 ngspice 內建的 Gummel-Poon 模型，參數從零件索引的描述讀出（Ic、Vceo、Vce(sat)、fT、hFE），含兩顆同型的雙電晶體。
  - 模型說明分開列出索引值、你給的值、估計值和假設值。
  - 索引裡的 hFE 沒有標明是最小、典型還是最大（同樣叫 MMBT3904，有 40、100、300），所以沒有自己給 hFE 時，會另外用低、高兩個 hFE 各算一次工作點並列出來，例如 `NB_C 5.898 V [hFE 50: 8.839 V, hFE 200: 569.2 mV]`。差很多代表偏壓點取決於 hFE，不是模型壞了。
  - `models` 可以給 `hfe`、`ic`、`vceo`、`vce_sat`、`ft`、`vaf`、`is`；沒有 LCSC 編號的零件用 `kind: npn` / `pnp` 加 `hfe`。
  - 極性、Ic、hFE 缺一就不建模型，並說明缺哪個。內建電阻的數位電晶體、達靈頓、NPN 加 PNP 的組合也不建模型，請用 `subckt`。
- **`simulate` 支援 LED 和自恢復保險絲：** 參數一樣從描述讀出，索引裡 LED 約六成、保險絲約七成五讀得到。
  - LED 用描述裡的順向電壓和電流；電壓是範圍時取中間值並註明。沒有電壓的不建模型，請給 `vf`、`if`；沒有 LCSC 編號的用 `kind: led`。
  - 自恢復保險絲當成電阻，取描述裡兩個阻值中較高的一個。模型不會跳脫，但電流超過保持電流時會列在額定值檢查裡。
- **`simulate` 量不到的網路會說明原因：** `probes` 指定的網路沒有接到任何模型時，不再直接丟出 ngspice 的 `no such vector`。
- **`simulate` 的 LDO 修正兩個算錯的情況：**
  - 索引裡有 27 顆零件的 PSRR 寫成負值（例如 −72 dB），之前直接套用，1.8 V 的 LDO 會算出 13.5 V。現在取絕對值，並在模型那行寫出索引原值（`the index has -72: sign dropped`）；`models` 給負值時也一樣。
  - 輸出 2 V 以下、負載是定電流時，`op` 有時會停在幾百 mV，並誤報「到達限流」。現在會算到正確的工作點。
- **`lcsc_search` 找得到沒有分類的零件：** 索引裡約四分之一的零件沒有分類，之前用 `category` 搜尋會漏掉，例如約 9,400 顆 MOSFET。現在改看描述結尾寫的類別，只看結尾，所以描述提到 MOSFET 的閘極驅動 IC 不會混進來。這些零件沒有電氣參數，用 `where` 篩選時不會出現，回覆會寫出少了幾顆。
- **`audit` 列出成排通孔在平面上造成的缺口（`plane_slot`）：** 過孔或焊盤排得太近時，它們在平面上的間隙會連成一條縫，回流電流得繞過去。
  - 每條缺口列出長度、寬度、孔數、網路、位置、所在的層，以及跨過它的訊號；相同的孔在好幾層造成的缺口合併成一列。在 BGA 範圍內的會註明。
  - 有訊號跨過、而且 5 mm 以上的排在前面，其餘照長度排；訊號從自己的過孔或接腳旁邊出去的不算跨過，另外註明。同一排孔在不同網路的平面上（例如 GND 和 +3V3）合併成一列，各平面的長度和剩餘的銅分開寫。預設只有一行（2 mm 以上的總數、有訊號跨過的數量，以及排第一的那條），`plane_limit` 展開列表，`plane_slot {"GND": 5}` 超過 5 mm 的列為警告。以實際鋪銅量測，不下結論，也不會移動過孔。
  - 孔之間還留著細銅的一整排（例如間距 2.54 mm 的測試點，像郵票孔）：預設用一行提示 10 mm 以上、細銅 0.5 mm 以下的有幾排、最長的是哪一排；`plane_web 0.5` 把它們一起列出，並寫出剩下的銅寬和比例。夾在中間、同網路的散熱焊盤不會把一排切斷。
- **`stitch_vias` 指定座標放不下時說清楚原因：** 之前只說「would break 4 rule(s)」，現在和 `route` 一樣列出擋住的物件、實際和要求的間距，以及最近的可用位置。
- **`add_tracks` 不再重複列同一條線：** 外部佈線器把一條線分成好幾段時，同一個過孔碰到它會每段列一行。現在只列最嚴重的一行，並註明還有幾段；違規總數不變。
- **`lcsc_search` 不必先開 KiCad：** 沒有 KiCad 在執行時，會自動啟動一個只供搜尋用的背景程式（約 86 MB 記憶體，Linux 上第一次搜尋約 0.1–0.2 秒）。
  - 閒置 10 分鐘、之後開了 KiCad，或 kicadd-mcp 結束（包括被強制結束）時，它會自己關掉（Windows 上被強制結束時會留下一個記錄檔，下次搜尋時清掉）。每個 kicadd-mcp 最多一個，不開網路埠。
  - 其他工具仍然需要先開 KiCad。HTTP 模式要加 `--allow-launch` 才會啟動。
  - 兩個程式同時下載零件索引時，不會再互相覆蓋。
- **`where` 的 `psrr`、`cmrr` 比對絕對值**，寫成負值的零件不再漏掉。
- **測試：** 新增 `bjt_e2e`、`searchsrv_e2e`、`slot_e2e`，也在 Windows、macOS、Linux 的 CI 上跑；`search_e2e`、`simmodel_e2e` 加上這版修正的情況。模型抽測（`model_survey`）加入 NPN、PNP、LED、自恢復保險絲四類。

## 安裝與接上 Agent
詳細步驟見 [docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md) 的第 1–3 節。
- **Windows：** 解壓 `kicadd-windows-x64.zip`（免安裝），執行 `bin\kicad.exe`。執行檔未簽章，SmartScreen 警告時按「其他資訊 → 仍要執行」。
- **macOS：** 打開 `kicadd-macos-arm64.dmg`，把 `KiCadD.app` 拖到「Applications」，第一次開啟前執行 `xattr -dr com.apple.quarantine /Applications/KiCadD.app`。
- **Linux：** `chmod +x kicadd-linux-x86_64.AppImage` 後直接執行就是 KiCad。要接 Agent 請先解開一次：`./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD`，之後用 `~/KiCadD/AppRun`。
- **MCP：** 編輯器開著時，`kicadd-mcp --stdio` 會自己找到它。Claude Code：`claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio`（macOS：`/Applications/KiCadD.app/Contents/MacOS/kicadd-mcp`；Linux：`~/KiCadD/AppRun mcp --stdio`），路徑換成你放的位置。
- **Skill：** Claude Code 把 `share\kicadd\skills\kicadd`（macOS 在 dmg 的 `skills/kicadd`，Linux 在 `~/KiCadD/usr/share/kicadd/skills/kicadd`）複製到 `~/.claude/skills/`；Claude Desktop 在 Skills 頁面上傳 `kicadd-skill.zip`。

## 問題回報
在編輯器裡選 Help → Report Bug（開 GitHub issue），請附上版本、桌面版或 headless、Agent 呼叫的工具和參數，以及工具的回應原文。

## 版本紀錄
之前每一版的修改（alpha.3 起）：[CHANGELOG.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/CHANGELOG.md)。
