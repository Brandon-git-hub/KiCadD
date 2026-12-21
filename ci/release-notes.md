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

## 這一版（beta.24）
- **新平台：Linux x86_64（AppImage）：** `kicadd-linux-x86_64.AppImage`，需要 glibc 2.39 以上（Ubuntu 24.04、Debian 13、Fedora 40 起）。內附 ngspice、PDFium、範例專案與 skill。直接執行就是 KiCad；要接 Agent 請先 `--appimage-extract` 解開一次，再用 `AppRun mcp --stdio`（`launch_kicad` 開的 KiCad 會比 MCP 活得久，直接執行的 AppImage 結束後裡面的檔案就讀不到了）。CI 跑 smoke test 與 headless 測試，另在乾淨的 Debian 13 上跑 smoke test；Linux 桌面版只有人工試用。
- **⚠️ 不相容變更：移除 `pcb_text`。** beta.23 起它已改名為 `pcb_shapes`（參數相同），這一版拿掉舊名稱，呼叫 `pcb_text` 會得到「unknown tool」。
- **工具清單變小（41.9k → 37.8k 字）：** 少用的調校參數不再列在 tools/list，標為 advanced，例如 `audit` 的 `ir_mesh_mm`、`mouth_*`、`*_limit`，`auto_place` 的 `escape_room`、`track_room`、`group_weight`、`rotate`，`silk_tidy` 的限制，`cleanup_tracks` 的開關，`board_render` 的視角。它們照常接受與檢查，完整說明在 `tool_help` 與 TOOLS.md。每輪少花約 4k 字的 token，也留出之後加工具的空間。
- **Windows 非英文路徑：** 帳號名稱或專案路徑含中文等非英文字元時可以正常使用。之前 `launch_kicad`、預設 socket（暫存目錄在中文帳號底下）、`board_render`、`board_diff`、`project {new}` 會失敗；現在 kicadd-mcp 和 KiCad 自己的程式一樣以 UTF-8 為字碼頁。
- **simulate：**
  - ratings 寫出二極體在工作點的模擬 Vf（整段都導通時是穩態值，否則是電流峰值時的 Vf）。
  - 模型說明改寫成轉換後的 IS / N / RS，並寫明哪些是假設的值。
  - `models` 可以設定二極體的 `is`、`n`（`rs` 原本就可以），用規格書的 I–V 曲線取代假設。
  - 蕭特基的預設 N 從 1.05 改為 1.3，只有一個 Vf 點時，小電流的 Vf 比較接近規格書。
  - 暫存目錄路徑含空格（例如 `C:\Users\John Smith`），或含 ngspice 字碼頁無法表示的字元時，模擬不再失敗。
- **電源符號群組：** `sch_delete {dangling: true}` 保留含 PWR_FLAG（電源輸出腳，告訴 ERC 這條網路有驅動）的群組並列出，不再刪掉；`sch_disconnect` 只列出這次拔腳新留下的群組。
- **小修正：**
  - `board_outline` 沿用原板框的線寬（之前一律改成 0.1 mm），另有 `line_width` 可以指定。
  - `zones {outline: "board"}` 的回覆列出改過的鋪銅。
  - `project {reload}` 拒絕時，同時列出 board 和 schematic 的未存修改。
  - `lcsc_fetch` 的絲印修剪分開寫「cut back」（修短）和「removed whole」（整段移除）。
  - undo 回到存檔狀態時，`history` 說明「與存檔相同」（用 `board_diff` 比對），不再只說有未存修改。
- **發版流程：** tag 一推上去就建立 draft release，三個平台各自建好就上傳檔案和 SHA256SUMS，最後到齊的那個發布，不再互等。macOS 的 tag 建置改用快取。
- **測試：** 新增 `unicode_e2e`（專案與暫存目錄放在非英文、含空格的路徑）、`encoding_lint`。`sch_edit_e2e` 加上 PWR_FLAG 群組，`simmodel_e2e` 加上 models is / n 和 ratings 的 Vf，`shapes_e2e` 加上線寬與 `pcb_text` 已移除，`edit_e2e` 加上 undo 回到存檔與 reload 列出兩邊，`tools_e2e` 加上 tools/list 上限 38k 與 advanced 參數。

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
