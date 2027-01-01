<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

第一個正式版。Agent 可以從電路圖、選料、擺件、佈線、檢查，一路做到製造檔。由 GitHub Actions 自動建置。

- **自動測試：** 70 個端到端測試在 Linux 上全部通過（含桌面版）。Windows、macOS、Linux（AppImage）的 CI 各自再跑一部分無畫面測試。桌面版的自動測試只在 Linux 上跑。Windows 和 macOS 的桌面版另外手動試過 Agent 修改與復原，macOS 也試過暫停、存檔後重開。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **只能搭配內附的 KiCad：** MCP server 要用這裡附的修改版 KiCad，不能連到官方的 KiCad（9、10、11 都一樣）。下載包兩者都有，不必另外安裝。
- **沒有 Python，原本的 KiCad 外掛都不能用：** Python、外掛選單和外掛管理員（PCM）都拿掉了，InteractiveHtmlBom、Freerouting 外掛這類工具無法執行。JLCPCB 用的 Gerber、BOM、CPL 已經內建。
- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 打不開**，官方 KiCad 11 可以（以 RC1 測試）。第一次請用專案副本；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **零件來自 LCSC，不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（v0.1.0）
第一個正式版。以下是 beta.30 之後的修改。

- **修正 `refill_zones {fix_thermals}` 可能切斷別的網路的鋪銅（重要）：** 補散熱用的短線最長 2 mm，可能穿過旁邊的電源鋪銅。重新鋪銅後那塊電源就被切成兩塊，DRC 不會報錯。
  - 現在短線不會碰到別的網路的鋪銅，補的過孔也不會把別的鋪銅切開。補不了的會列出原因和是哪一塊鋪銅。
  - beta.25 到 beta.30 都有這個問題。用過 `fix_thermals` 的板子，建議看一下電源鋪銅是否完整。
- **`zones` 可以建立禁區（`keepout`）：** 例如天線下方，預設所有銅層都不准走線、打孔、鋪銅，也可以只禁其中幾項或指定層。零件和焊盤可以放。
  - 用的是 KiCad 原生的 rule area，佈線、`add_tracks`、`stitch_vias`、鋪銅和 DRC 都會遵守，官方 KiCad 也讀得到。
- **`stitch_vias` 指定座標時會遵守禁區：** 以前會直接把過孔放進去，要跑 DRC 才知道。
- **`audit` 會說有幾條絲印線比板子設定的最小線寬細：** 官方 KiCad 11 會逐條報警告，這個版本的 DRC 沒有這項檢查。
- **`set_rules` 的限制名稱打錯時，會列出可用的名稱。**
- **說明文件：** 修正階層圖紙 `ports` 的用法，它是 `sch_connect` 的參數。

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
