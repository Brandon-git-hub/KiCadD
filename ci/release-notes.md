<!-- Release notes template for tag builds (.github/workflows/release.yml makes the draft from it; each platform
     adds its file, ci/release_publish.sh). {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info is
     appended, and the SHA-256 table when the last platform publishes. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon、Linux x86_64），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；64 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史、編輯、過孔、批次走線、去耦、散熱、平面缺口、三極體、類比開關、搜尋伺服器測試；macOS 與 Linux（AppImage）CI 跑 smoke test 與同一組 headless 測試，AppImage 另在乾淨的 Debian 13 上跑 smoke test；桌面版在 Windows、macOS、Linux AppImage 上只有人工試用。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離），以及 Linux x86_64（`kicadd-linux-x86_64.AppImage`，glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 起；內附 ngspice、範例專案與 skill）。沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.27）
- **`simulate` 支援類比開關，含 CH446Q 這類矩陣開關：** 在 `models` 指定導通的腳就能模擬，不必自己寫 `subckt`，例如 `models {"U3": {"on": [["Y0", "X3"], ["Y5", "X3"]]}}`。
  - `on` 是導通的腳位對，寫名稱或編號都可以，沒列到的腳就是斷開，`[]` 表示全部斷開。腳位寫錯時整次拒絕，並列出相近的名稱。
  - 導通電阻和電容從零件索引的描述讀出（索引裡八成有電阻、五成有電容），也可以用 `ron`、`con` 指定。描述沒寫測試條件時會註明。電容兩端各半是假設，另外列一行。
  - 沒給 `on` 時不建模型，也不會當成全部斷開；回覆會附上可以直接照抄的寫法，用的是這顆零件自己的腳位名稱。
  - 導通的腳超過電源腳的電壓 0.3 V 以上時，用 `model check` 提醒實際零件會箝位。模型沒有關斷時的漏電和饋通電容，不能拿來看隔離度。
  - 沒有 LCSC 編號的零件用 `kind: switch` 加 `ron`。
- **常見的類比開關會自己跟著控制腳切換：** 4066、1G66 / 2G66、3157、4051 / 4052 / 4053 不必給 `on`，`tran` 裡用脈波推控制腳就會切換。
  - 用型號認家族、用腳位名稱認腳位，TI、Nexperia、onsemi 的不同命名都對照過原廠真值表。名稱對不上時不猜，說明原因並退回 `on` 的寫法。
  - 回覆會列出哪幾個開關導通；`tran` 列出開頭、結尾和切換次數。
  - 控制腳以電源的一半當高低電位分界（假設）。停在 30% 到 70% 之間時用 `model check` 提醒。
  - 控制腳或電源在這次模擬的範圍內沒有東西驅動時（例如 MCU 沒圈進來），不當成高或低，不建模型並說明要給哪個 `sources`。
- **修正超過 60 秒的呼叫會重複執行：** 傳輸層預設 60 秒沒收到回覆就重送同一個請求，KiCad 會把同一件事再做一次（例如在密集的板子上跑 `route_short`）。現在一個請求只送一次。
- **`auto_place` 擺出來的板子比較好布線，而且更快：** 改善擺件時除了線長，也把連線互相交叉的數量算進去（每個交叉當成 6 mm 線長），去耦電容仍然只管靠近自己的電源腳。
  - 在四塊示範板上用 `route_short` 全板試布，接通的比例：固定連接器時從 74% 升到 77%，不給規則時從 71% 升到約 73%，人工擺件是 81%。平均線長沒有變長。
  - 挑選擺法時先看 `rules` 的 `near` 守住幾條，再比線長和交叉數；以前只比總分。
  - 找放得下的位置時先查剛才擋路的零件，結果相同，零件多的板子時間約減半，所以預設的 10 秒內能改善得更多。
  - 同一次量測也發現：先把連接器放好並固定，幫助最大；加大 `spacing` 或 `escape_room` 在密集的板子上反而更難布線。skill 已照這個結果更新。
- **測試：** 新增 `switch_e2e`，也在 Windows、macOS、Linux 的 CI 上跑；`bjt_e2e` 加上指定導通腳位的類比開關；模型抽測（`model_survey`）加入類比開關一類；`autoplace_bench` 加 `--route`，量擺好的板子有多少連線接得通。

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
