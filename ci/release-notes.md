<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；56 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；桌面版在 Windows、macOS、Linux AppImage 上只有人工試用。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.23）
- **PCB 圖形與文字：新工具 `pcb_shapes`（取代 `pcb_text`）：** 板子層級的線、弧、圓、矩形、多邊形和文字（Edge.Cuts、絲印、Fab 等）都能列出、新增、修改、依區域整塊平移、刪除，整次呼叫是一步 undo。銅層上的圖形不接受（請用 `route`、`zones`）。改到 Edge.Cuts 時，回覆會附上外框檢查：是否封閉、尺寸、新跑到框外的零件與走線。`pcb_text` 這一版還能用（參數相同，回覆提醒改名），下一版移除。
- **板框：** `board_outline` 支援任意多邊形 `polygon: [[x, y] | [x, y, r]]`，r 是該頂點的圓角（例如 Type-C 板舌），自相交或圓角太大時拒絕。
- **鋪銅跟著板框：** `board_outline` 或 `pcb_shapes` 改到板框時，外框等於舊板框（容差 0.01 mm）的鋪銅在同一步 undo 裡跟著改成新板框；自訂外框的鋪銅不動，回覆會列出。`zones_follow: false` 可以關掉。`zones {outline: "board"}` 把選中的鋪銅改成目前的板框。
- **電路圖註解：新工具 `sch_text`：** 文字、文字框、矩形分組框、圖形線、圓、弧、多邊形，可列出、新增、修改、依區域平移、刪除，每次呼叫一步 undo。不處理標籤、導線、電源符號（照舊用 `sch_connect`、`sch_wire`）。
- **沒接到零件的電源符號：** `sch_disconnect` 拔掉一支腳後，留下的「電源符號＋導線（＋標籤）」孤島會在回覆裡列出。`sch_delete {dangling: true}` 會刪掉它們，`dry_run: true` 先列出、不修改。帶有全域標籤的群組（跨頁名稱還沒接上）會保留並列出。
- **`project {reload}`：** 回覆寫出這次 reload 丟掉了幾步 board / schematic 的 undo。reload 本身還不能復原，小修改請改用 `pcb_shapes`、`sch_text` 等編輯工具，這些都保留 undo。
- **`simulate attach`：** 用 SPICE 接上區域外的電路（電源和它的內阻、線材、測試負載），`{NET}` 代表區域裡的網路，`0` 是地：`["Rs {VIN} n1 0.2", "V1 n1 0 dc 12"]`。其他節點和元件名稱不會和區域裡的撞名；相對路徑的 `.include` 從專案資料夾找；分析指令（`.tran` 等）會被拒絕。
- **立創封裝的絲印：** `lcsc_fetch`、`add_footprint lcsc=` 會把壓到焊盤阻焊開窗的絲印線段修剪到離開窗 0.05 mm，夾在腳與腳之間的短碎段一併拿掉（QFP 外框只留四個角），回覆寫出修剪了幾段。只改寫進 `lcsc.pretty` 的封裝，已經放到板上的不動。`trim_silk: false` 保留 EasyEDA 原樣。
- **小修正：**
  - `pdf_render {around: "U3"}` 沒給 `page` 時，會到每一頁找，開第一個出現的頁，其他頁列在回覆裡（之前只找第 1 頁）。
  - `sch_set_fields`、`pcb_set_fields`：值是 true / false 時，`"DNP"`、`"Exclude_From_BOM"` 等屬性名稱不分大小寫（之前會變成一個叫 DNP 的欄位）。
  - `pdf_find` 的 `/regex/` 是 ECMAScript 語法，本來就不分大小寫；開頭的 `(?i)` 現在會直接忽略，其他 inline flag 的錯誤訊息會寫明語法。
- **文件：** GUIDE「做不到」補上工具還不能處理的物件（PCB 尺寸標註、表格、參考圖片；電路圖表格、圖片、bus）和還不能復原的 reload。
- **測試：** 新增 `shapes_e2e`（板框編輯、鋪銅跟隨、多邊形板框、絲印群組）、`sch_text_e2e`。`sch_edit_e2e` 加上電源符號孤島與全域標籤保留，`lcsc_e2e` 加上絲印修剪，`sim_e2e` 加上 `attach`，`pdf_e2e` 加上跨頁 `around` 與 `(?i)`，`edit_e2e` 加上 reload 丟掉的 undo 步數。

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
