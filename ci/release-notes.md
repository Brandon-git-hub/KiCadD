<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；66 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史、編輯、過孔、批次走線、去耦、散熱、平面缺口、三極體、類比開關、搜尋伺服器測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；Windows 桌面版這一版另外在虛擬機裡重測了重新載入、DRC、ERC、重新鋪銅和視窗切換（沒有顯示卡，用軟體繪圖）；macOS 與 Linux AppImage 的桌面版只有人工試用，這一版沒有重測。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.29）
- **修正重新載入專案後 KiCad 可能當掉（重要，桌面版）：** 專案重新載入後（`project {reload}` 或 File > Revert），滑鼠再碰到電路圖上的接腳或導線時，KiCad 有機會整個關閉。
  - 原因是電路圖編輯器還記著滑鼠先前碰過、已經釋放的物件。這是 KiCad 本身的問題，上游已在 2026-11-18 修正，這裡移植同一個修正（`7fbea471`），PCB 編輯器的同類問題也一併處理。
- **Agent 跑 DRC、ERC 或重新鋪銅時不再搶視窗：** 以前進度視窗會把該編輯器帶到最前面，蓋住你正在看的畫面。現在只有該編輯器本來就在最前面時才顯示進度視窗。
- **`simulate`、`pdn`、`reflection` 的圖表重畫：** 換成一般的無襯線字型，圖例移到圖上方，加上軸名稱和對數軸的次格線，目標值直接標在線上，`pdn` 標出最高的尖峰。
  - 給 Agent 的圖寬度不變（960 px），不多花 token。要放進文件時設環境變數 `KICADD_PLOT_SCALE=2`（1 到 4）取得高解析度的圖。
- **修正 `pdn` 低報尖銳的尖峰：** 以前每十倍頻只取 60 點，尖峰落在兩點之間時會報得太低（README 那塊板子是 584 mΩ，實際是 614 mΩ）。現在會找出每個峰和谷的正確位置。
- **文件：** README 的電源阻抗圖改成和 ngspice 對照，用的是電容原廠的 SPICE 模型。`ci/pdn_spice.py` 可以重做；原廠模型要自己下載，不附在這裡。
  首圖換成一次工作的實錄：左邊是 Agent 的 MCP 呼叫，右邊是 KiCad。
- **文件：** 限制一節註明 EasyEDA 封裝的絲印線寬和畫法不一。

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
