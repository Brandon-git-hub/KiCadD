<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；60 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史、編輯、過孔、批次走線、去耦、散熱測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；桌面版在 Windows、macOS、Linux AppImage 上只有人工試用。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.25）
- **過孔放不下時說清楚原因：** `route`、`route_short`、`fanout`、`query_area` 找不到過孔位置時，會列出所有擋住的物件（名稱、網路、層、實際間距和要求間距），並附上 3 mm 內最近的可用位置，照著填就能放。`batch` 裡失敗的步驟會附上這些細節（最多 12 行），不再只剩第一行。
- **新工具 `add_tracks`：** 把外部佈線器或腳本算好的走線、弧線、過孔整批寫進板子，一次 undo。
  - 內容可以直接寫在參數裡（最多 500 個物件），或給一個 JSON 檔的路徑（最多 20,000 個）。
  - 寫入前整批檢查：和板子的間距、短路、孔對孔、板邊、keepout、線寬和孔徑下限，以及這批彼此之間。有任何違規就整批不寫入，並列出全部；超過 200 條時完整清單寫成檔案。`force: true` 照樣寫入，仍列出違規。
  - `replace: true` 在同一步裡換掉這批網路的舊走線；檢查沒過時舊走線原封不動，鎖定的走線和沒列到的網路不動。
  - 這不是自動佈線器：KiCadD 只檢查和寫入。
- **`auto_place` 的去耦電容：** 每顆電容分配到自己的電源腳，IC 擺好後立刻擺它的電容；之前同一條電源的電容都被拉向同一支腳。回覆列出每顆電容到腳的距離。`near` 規則可以指定腳位，例如 `{"refs": ["C5", "U1.17"], "max": 2}`；做不到時說明原因。
  - 示範板上，IC 每條電源到最近電容的平均距離：CM5 底板 14.7 → 2.9 mm、Feather 10.5 → 7.2 mm、ColdFire 開發板 17.9 → 約 6 mm。
  - 代價：ColdFire 開發板和 pic_programmer 的估計總線長增加 7–10%，其他示範板持平或略減。
- **`refill_zones` 加 `fix_thermals: true`：** 散熱連接不足（DRC 的 `starved_thermal`）的焊盤自動補一小段跨過間隙的走線；放不下時改在旁邊加過孔，接到其他層的同網路鋪銅。新增的走線都符合規則，全部是一步 undo。修不了的會列出原因。不會把鋪銅改成實心連接，要不要改由你決定。
- **`project {reload}` 保留電路圖的 undo（headless）：** 電路圖檔案和 `.kicad_pro` 在磁碟上沒變時，只重新載入板子，電路圖的 undo 紀錄和未存修改都還在。板子的 undo 紀錄仍然會清掉，回覆會寫出丟掉幾步。桌面版照舊兩邊都重新載入。
- **小修正：**
  - 過孔整個落在矩形焊盤裡時，局部檢查會漏報短路。
  - 佈線訊息的座標改為精確到 0.001 mm，之前大座標會被四捨五入。
  - `auto_place` 的 `near` 規則裡，第二個名稱打錯時會拒絕，之前會直接忽略。
  - 要求零件回到正面時，`auto_place` 不再因為舊擺法線長較短就保留原樣。
- **測試：** 新增 `via_e2e`、`tracks_e2e`、`decap_e2e`、`thermal_e2e`，`edit_e2e` 加上只重新載入板子。這五個現在也在 Windows、macOS、Linux 的 CI 上跑。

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
