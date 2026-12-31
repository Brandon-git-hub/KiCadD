<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；69 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史、編輯、過孔、批次走線、去耦、散熱、平面缺口、三極體、類比開關、搜尋伺服器、Agent 常犯錯誤、擺法存檔測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；桌面版的自動測試只在 Linux 上跑，Windows、macOS 與 AppImage 的桌面版這一版沒有重測。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.30）
- **擺件改由 agent 主導，並新增 `placement` 工具：**
  - skill 改成 agent 先自己擺連接器、主要 IC、電源和敏感電路，`auto_place` 用來補小零件或打草稿。
  - `placement` 可以替目前的擺法取名保存、並排比較線長、交叉數和外框重疊，之後一步還原（可 `undo`）。會留下對不上的走線時先拒絕，並列出網路。
  - 實測 3 塊板、新舊流程各 3 次（同一個 agent、同一個佈線工具）：走線平均短 7 % 到 18 %，背面走線少 30 % 到 50 %，接通率差 −0.8 到 +3.8 點；擺件時間多約四分之一。
- **被 EasyEDA 限流時也能繼續畫電路圖：** easyeda.com 大約每抓 17 顆新零件就會拒絕連線，約 2 分鐘後恢復（實測，放慢速度也一樣）。
  - 被拒後不再連打，回覆會說幾點幾分以後再試。
  - 這段期間要用晶片電阻、陶瓷電容和單色 LED（0201 到 2512），由 KiCadD 依零件索引自己畫符號和封裝，值、廠牌、料號、LCSC 編號都填好。回覆和欄位都註明不是 EasyEDA 的資料，沒有 3D 模型。
  - `lcsc_search` 自己附帶的即時查詢改用當天的快取，也不再吃掉抓零件的額度。
- **`silk_tidy` 會處理認不出是誰的編號：** 離別的零件比離自己近，或離自己太遠（預設超過字高 2 倍）的編號，也會重擺。只在真的變清楚時才搬，沒有更好位置的列出來。`unclear=false` 只列不搬。
- **修正重新鋪銅後的未連線數：** 以前不含被切斷的鋪銅孤島，要跑 DRC 才看得到。`stitch_vias` 也會列出太小、放不下過孔的孤島和位置。
- **電源符號存進專案自己的庫：** 產生的 GND、+3V3 等符號改放在 `kicadd.kicad_sym`（`kicadd:GND`），用官方 KiCad 開啟時不再出現找不到符號庫的警告。你自己的 `power` 庫仍然優先，舊專案不會被改。
- **還沒開 KiCad 就呼叫工具，會馬上說要先 `launch_kicad`：** 以前要等連線逾時。
- **`audit` 認得更多 TVS：** SM712 這類名稱裡沒有「TVS」的保護元件，現在用零件索引的分類和系列名判斷，不再誤報沒有保護。
- **參數寫法放寬：**
  - 物件的鍵多包一層單引號或雙引號（部分模型會這樣送）時照樣讀，並提醒一次。
  - `lcsc_search` 的 `tolerance` 可以寫 `"1%"`，`route_short` 可以用 `all`，`run_drc` 可以用 `warnings`。
  - `zones` 可以在同一次改外框和設定，只占一步復原。
- **小修正：**
  - `auto_place` 把連接器貼齊板邊時，焊盤和板邊的距離會守住板子的規則，不再出現 `edge_clearance` 錯誤。
  - `auto_place` 照實際位置計算斜放零件（例如 45°）的外形和腳位，旁邊的電容會靠得更近。
  - EasyEDA 沒給類別的穩壓 IC，改用零件索引的分類判斷，`OUT` 會認成電源輸出，不必另外加 `PWR_FLAG`。
  - `batch` 會保留警告後面的清單；`silk_tidy` 的第一行就說還有幾個編號看不出是誰的、幾個壓到別的零件外框（和 DRC 的 `silk_overlap` 一致）。
  - `move_footprints` 用 `parts` 擺位後，會說有幾個編號壓到焊盤、文字或別的外框，提醒擺完跑一次 `silk_tidy`；skill 也寫進這一步。
  - `sch_part` 標出有極性電容的正極；`route` 走不過去時說明被什麼擋住；`lib_create_symbol` 可以填廠牌和料號。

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
