<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；66 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史、編輯、過孔、批次走線、去耦、散熱、平面缺口、三極體、類比開關、搜尋伺服器測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；Windows 桌面版這一版另外在虛擬機裡實際操作過主要流程（沒有顯示卡，3D 用軟體繪圖）；macOS 與 Linux AppImage 的桌面版只有人工試用，這一版沒有重測。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.28）
- **修正背面零件的 CPL 角度（重要）：** 以前背面零件直接寫 KiCad 的角度，JLCPCB 的算法不同（要用 180° 減），角度是 0° 或 180° 的背面零件會整個轉反。現在匯出時就換算好。
  - 正面零件不受影響。**用 beta.27 以前的版本匯出、背面有零件的板子，下單前請重新匯出 CPL。**
  - LCSC / EasyEDA 以外的封裝，起始角度仍可能和 JLCPCB 不同，下單前請在預覽比對第 1 腳。
- **接頭開口不再把猜測當事實：** 只能從焊盤推測的接頭（直立接頭、螢幕模組看起來也一樣），`audit` 改說「可能朝哪、請看 3D 圖和絲印」，也不再拿來算離板邊的距離；`auto_place` 的回覆同樣註明是猜的。
  - 修正背面的接頭不讀 3D 模型，同一顆在正面判得出、在背面卻是 unknown。
- **`export {fab}` 附上 `audit` 的警告：** 和 DRC 的錯誤數一起列在前面，不影響輸出。用的是預設上限，自己訂的上限請另外跑 `audit`。
- **`audit` 列出走線銳角（`track_angle`）：** 小於 90° 的轉角有幾處、在哪裡，只列事實不給警告。略過焊盤和過孔內的，以及走線太短、尖角埋在銅裡看不到的。
- **組裝圖標出第 1 腳：** 三支腳以上的零件都有圓點；以前只有 Fab 層沒有圖的零件才有。
- **`auto_place` 放不下時說出被什麼擋住：** 例如 `U7: mostly blocked by U1, J1 (fixed)`，也會說是保留區、走線、板框，或是它自己的 `edge` / `region` 規則。只整理找位置時遇到的東西，擺件結果和以前相同。
- **修正 Windows 上 Co-pilot 面板點不動（重要）：** 「Pause agent edits」勾選框和 Clear 按鈕用滑鼠點都沒有反應，只有快捷鍵 Ctrl+Alt+P 有用。
- **`audit` 不再漏掉電源腳標成 bidirectional 的 IC：** 這類符號（EasyEDA 的資料常見）的電源腳以前完全沒量去耦，也沒說。現在依腳名和網路判斷。
- **小修正：** 復原板子的修改在 Co-pilot 記錄只記一行；`sch_text` 的 `match` 可以只給一段文字，清單裡截短的文字會標「...」；`lcsc_fetch` 的說明不再重複印兩次。
- **文件：** README 加上實際畫面，並新增[繁體中文版](https://github.com/Brandon-git-hub/KiCadD/blob/main/README.zh-TW.md)。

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
