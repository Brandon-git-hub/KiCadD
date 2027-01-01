# KiCadD 使用說明

KiCadD 是以 KiCad nightly（10.99）為基礎的精簡版，加上讓 Agent 透過 MCP 一起設計電路圖和 PCB 的服務。
這份文件說明怎麼使用（[English](GUIDE.en.md)）；每一版的改動寫在 release notes。

## 1. 安裝

**Windows x64（release 的 zip）**
1. 下載 `kicadd-windows-x64.zip`，解壓到任意資料夾，不需要安裝。
2. 執行 `bin\kicad.exe`（專案管理器）。
3. 執行檔沒有簽章，Windows SmartScreen 會警告，請按「其他資訊 → 仍要執行」。
4. 設定檔放在 `%APPDATA%\kicad\10.99`，和 KiCad nightly 相同，不會動到已安裝的 KiCad 9 / 10 正式版。

**macOS（Apple silicon，macOS 15 以上；release 的 dmg）**
1. 下載 `kicadd-macos-arm64.dmg` 並打開，把 `KiCadD.app` 拖到旁邊的「Applications」。它叫 `KiCadD.app`，不會蓋掉已安裝的 `KiCad.app`。
2. dmg 裡另外有 `demos/`（範例專案）和 `skills/kicadd`（Agent 的 skill，見第 3 節），需要的話一起拷出來。
3. App 沒有 Apple 簽章（只有 ad-hoc 簽章），第一次開啟會被 Gatekeeper 擋下。請在終端機執行一次：
   `xattr -dr com.apple.quarantine /Applications/KiCadD.app`（路徑換成你放的位置）。
   也可以先開一次被擋，再到「系統設定 → 隱私權與安全性」按「強制打開」。
4. 設定檔放在 `~/Library/Preferences/kicad/10.99`，和 KiCad nightly 相同，不會動到 KiCad 9 / 10 正式版。
5. `simulate` 和 `reflection` 用的 ngspice 已經包在 app 裡（`Contents/SharedSupport/ngspice`），不必另外安裝。
6. 只有 Intel Mac 的機器不支援。

**Linux x86_64（release 的 AppImage）**
1. 需要 glibc 2.39 以上：Ubuntu 24.04、Debian 13、Fedora 40 或更新的版本。
2. 只開 KiCad：`chmod +x kicadd-linux-x86_64.AppImage` 之後直接執行。
3. 要接 Agent（MCP）的話，請先解開一次：`./kicadd-linux-x86_64.AppImage --appimage-extract && mv squashfs-root ~/KiCadD`。
   原因是 `launch_kicad` 開的 KiCad 會在 MCP 結束後繼續開著，而直接執行的 AppImage 一結束，裡面的檔案就讀不到了；解開後沒有這個問題，也不需要 FUSE。
4. 解開後：`~/KiCadD/AppRun` 開 KiCad，`~/KiCadD/AppRun mcp --stdio` 是 MCP 服務，`~/KiCadD/AppRun kicad-cli ...` 是 kicad-cli。
5. ngspice 已經包在裡面；範例專案在 `~/KiCadD/usr/share/kicad/demos`，skill 在 `~/KiCadD/usr/share/kicadd/skills/kicadd`。
6. 設定檔放在 `~/.config/kicad/10.99`，和 KiCad nightly 相同，不會動到 KiCad 9 / 10 正式版。

## 2. 接上 Agent（MCP）

有兩種用法：

| 用法 | 怎麼開 | 適合 |
|---|---|---|
| **桌面協同** | 從專案管理器開專案，再開電路圖編輯器（Ctrl+E）和 PCB 編輯器（Ctrl+P）。`kicadd-mcp` 會自己找到編輯器的 API socket。 | 你和 Agent 一起改同一份設計，你可以看著它改，按 Ctrl+Z 撤回 |
| **無介面（headless）** | `bin\kicad-cli.exe api-server --socket <名稱> <板子.kicad_pcb>`（macOS：`KiCadD.app/Contents/MacOS/kicad-cli`；Linux：`~/KiCadD/AppRun kicad-cli`），再用 `kicadd-mcp --socket <名稱> --stdio`。 | 讓 Agent 自己跑：審查、出廠檔、批次修改、CI |

**Co-pilot 面板（桌面版）：** 兩個編輯器右側都有「Co-pilot」面板（View → Panels → Co-pilot 開關）。
- **紀錄：** 列出 Agent 的每次編輯和被拒絕的請求，最新的在上面。
- **狀態列：** 顯示請求次數，以及最後一次請求是多久以前。
- **暫停：** 勾「Pause agent edits」或按 Ctrl+Alt+P（View → Pause Agent Edits）。暫停期間 Agent 的編輯會立刻被拒絕，並告訴它是你暫停的；它仍然可以讀取設計。同一個 KiCad 裡的兩個編輯器共用這個開關。
- **焦點：** 點了面板之後，鍵盤焦點會回到畫布，所以 Ctrl+Z 等快捷鍵照常可用。

Claude Desktop（`%APPDATA%\Claude\claude_desktop_config.json`）：
```json
{ "mcpServers": { "kicadd": { "command": "C:\\KiCadD\\bin\\kicadd-mcp.exe", "args": ["--stdio"] } } }
```
Claude Code：`claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio`（路徑換成你解壓的位置）。Antigravity CLI：`agy mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio`（macOS、Linux 換成下面的路徑）。

macOS：Claude Desktop 的設定檔在 `~/Library/Application Support/Claude/claude_desktop_config.json`，`kicadd-mcp` 在 app 裡面：
```json
{ "mcpServers": { "kicadd": { "command": "/Applications/KiCadD.app/Contents/MacOS/kicadd-mcp", "args": ["--stdio"] } } }
```
Claude Code：`claude mcp add kicadd -- /Applications/KiCadD.app/Contents/MacOS/kicadd-mcp --stdio`。

Linux（AppImage 解開到 `~/KiCadD`）：Claude Code 用 `claude mcp add kicadd -- ~/KiCadD/AppRun mcp --stdio`；Claude Desktop 的設定是 `"command": "/home/<你>/KiCadD/AppRun", "args": ["mcp", "--stdio"]`（要寫完整路徑）。

`kicadd-mcp --http 127.0.0.1:8765` 會改用 HTTP 提供 MCP，同一個埠也有瀏覽器的 2D 檢視（`/`）。對外開放時請加 `--token`。HTTP 模式下 `launch_kicad` / `close_kicad` 預設關閉（沒開 KiCad 時的 `lcsc_search` 也是），要加 `--allow-launch` 才能用。

**MCP Resources / Prompts：** 沒安裝 skill 的客戶端也能取得操作說明。
- **Resources：** `kicadd://skill`（整份 skill），或單一章節 `kicadd://skill/{section}`；`kicadd://tool/{name}`（單一工具的完整說明）；`kicadd://board`、`kicadd://schematic`（目前設計的摘要）。
- **Prompts：** `review_design`（審查設計）、`new_board`（依規格開新板）、`prepare_fab`（下單前的檢查與出檔）。
- **Claude Code：** 可以在對話中用 `@` 引用 resource。

**瀏覽器的 2D 檢視（Web 視圖）：** 可以用手機或任何瀏覽器看 Agent 在伺服器上做什麼，也可以拖曳零件。
- **即時更新：** KiCad 有變更時主動通知，畫面立刻更新，不靠輪詢。標頭的「live」旁邊會顯示同時有幾個人在看。
- **Agent 區塊：** 列出 Agent 最近的編輯與被拒絕的請求。「Pause」可以暫停 Agent 的編輯，和桌面版 Co-pilot 面板是同一個開關。
- **網路高亮：** 在銅箔上雙擊（或游標指著按 H），整條網路會亮起、其他部分變暗，並顯示焊盤數與走線長度。選取面板列出的網路名稱也可以點。Esc 清除。
- **Schematic 分頁：** 用 KiCad 自己的繪圖畫出電路圖，可縮放、平移，從下拉選單換頁，點圖紙框可以進入子圖。
  - 點零件會在板子上選取它；點導線會高亮該網路，板子上也同步亮起。
  - Agent 改了電路圖，畫面會自動重新載入。
- **Chart 分頁：** Agent 每次執行 `simulate`、`pdn`、`reflection`，結果都會出現在這裡，不必加 `plot=true`。
  - 可以用滾輪縮放、拖曳平移、雙擊回到全範圍。
  - 游標處會讀出每條曲線的值；點圖例可以關掉某條曲線。
  - 最近 8 張圖可以從下拉選單切換。

## 3. Skill：讓 Agent 知道怎麼用這些工具

69 個工具的搭配方式寫成一份 skill，內容包括先查再改、新板設定、審查、擺件、佈線、找料、出廠流程、undo、批次和常見陷阱。

- **Claude Code：** 把 `share\kicadd\skills\kicadd`（macOS 在 dmg 的 `skills/kicadd`，Linux 在 `~/KiCadD/usr/share/kicadd/skills/kicadd`）整個資料夾複製到 `%USERPROFILE%\.claude\skills\`（macOS、Linux：`~/.claude/skills/`；所有專案都能用）或專案的 `.claude\skills\`。
- **Claude Desktop：** 在設定的 Skills 頁面上傳 release 附的 `kicadd-skill.zip`。
- **Antigravity CLI：** 把同一個資料夾複製到 `~/.gemini/config/skills/`。
- **其他 Agent：** 把 `SKILL.md` 的內容貼進它的規則檔或系統提示。

工具清單裡每個工具的說明只有一兩句，以節省 Agent 每輪的 token。完整說明（參數細節、範例、公式、限制）在 skill 的 `TOOLS.md`，Agent 也可以呼叫 `tool_help {"name": "..."}` 取得單一工具的完整說明；工具第一次出錯時會提示這件事。

## 4. 存檔格式：10.99 的限制

- KiCadD 存的 `.kicad_pcb`、`.kicad_sch` 是 **KiCad nightly（10.99）格式**，KiCad 9 / 10 打不開，官方 KiCad 11 可以（以 RC1 測試）。
- **請在專案副本上試用。** 存檔前可以先用 `board_diff` 看這次改了什麼。
- Agent 的修改在 `save_board` / `sch_save` 之前只在記憶體裡。`sch_export_pdf`、`board_render`、`sync_pcb` 用的也是記憶體裡的內容，所以不需要先存檔。
- 一個服務同時只開一個專案（板子加電路圖），換專案請用 `open_board`。目前的板子有未存檔的修改時，`open_board` 會拒絕並列出 `board_diff` 的結果。如果只是 undo 回原狀，結果會寫「the same as the saved file」，這時加 `discard=true` 不會丟掉任何東西。桌面版沒有 `open_board`，請自己在 pcbnew 開檔。

## 5. 做得到 / 做不到

**做得到**

| 類別 | 工具 |
|---|---|
| 電路圖 | `sch_add_part`（立創編號、專案的符號庫（KiCadD 不附符號庫，圖上已用過的符號取其內嵌副本）、電源符號）、`sch_connect` / `sch_disconnect`、`sch_move`、`sch_wire`、`sch_delete`（含沒有接到任何零件腳的電源符號孤島，可 dry run）、`sch_set_fields`、`sch_text`（註解文字、文字框、分組框、圖形線 / 圓 / 弧）、階層圖紙 `sch_add_sheet`、`run_erc`、`sch_netlist` |
| 電路圖文件 | `sch_annotate`（重新編號，可以 dry run、限定圖紙或零件、設定起始號、每頁一段）、`sch_export_pdf`（所有圖紙合成一份 PDF，可點擊跳頁；在 Adobe Acrobat / Reader 點零件會跳出欄位選單，瀏覽器內建的 PDF 檢視器不支援）、`sch_render`（PNG） |
| 立創零件 | `lcsc_fetch`（封裝、符號、3D 模型（VRML）、庫存、價格）、`lcsc_search`（依規格找料；不必先開 KiCad）、`lcsc_match`（批次配料號）；編輯器裡的 Place → Add LCSC Part / Symbol |
| 自建元件 | `lib_create_symbol`、`lib_create_footprint`、`lib_register` |
| 局部模擬 | `simulate`（ngspice，附在 Windows 壓縮檔裡）：圈選零件、圖紙或某顆零件周圍（區域外的電源內阻、線材、測試負載可用 `attach` 以 SPICE 接上），模型依零件索引的參數產生（R、C（MLCC 依介質、尺寸、容值與實際偏壓估 DC Bias，ESR / ESL 用典型值）、L、二極體、LED、自恢復保險絲、MOSFET、三極體、類比開關（4066、3157、405x 自動跟著控制腳，其他要指定導通的腳）、LDO、Op-Amp），或用零件自己的 Sim.* 模型；量測 op、tran（平均、漣波、階躍的過衝 / 上升 / 穩定時間）、ac（增益、峰值、−3 dB）、dc 掃描（I-V 曲線）；`plot=true` 附 PNG 圖。估算值一律標明，可逐顆覆寫或掛外部 .lib |
| 電源完整性 | `pdn`：電源軌在負載處的阻抗 Z(f)，電容的 ESR / ESL / DC Bias 加上板上實際的安裝電感（走線、過孔、平面），找反諧振尖峰並標出兩側的電容；給目標阻抗才列出超標頻段；可試加電容、改安裝電感 |
| 訊號完整性 | `reflection`：依實際佈線（每段走線的 Z0 與延遲）模擬邊緣，列出每個接收端的過衝、ringback、flight time、是否單調，並建議串聯端接電阻（Z0 − 驅動阻抗，E24）及加上後的結果 |
| 專案 | `new_project`：在伺服器上建立新專案（`.kicad_pro`、空白板子與電路圖，可指定層數、疊層、板框），不覆寫既有檔案；`open_board` 開既有專案 |
| 3D 圖 | `board_render_3d`：用 KiCad 的光線追蹤渲染目前的板子（任何一面、可傾斜、縮放），列出沒有 3D 模型的零件（這個 build 只載入 VRML） |
| 組裝圖 | `export_assembly`：組裝圖 PDF（正面一頁，背面有零件時加一頁並從背面看），Fab 層沒有圖的零件補外框、位號，三支腳以上的零件標 pin 1，DNP 畫叉 |
| 開關 KiCad | `launch_kicad`：在 kicadd-mcp 的 socket 上啟動 headless 伺服器，或桌面版（帶 `.kicad_pro` 時開專案視窗與 PCB、電路圖編輯器，板子與電路圖工具都能用；只有 `.kicad_pcb` 時單開 PCB 編輯器）；`close_kicad`：關掉它啟動的那一個，有未存檔修改就拒絕，除非 `discard=true` |
| 電路圖到 PCB | `sync_pcb`（照 UUID 對應，重新編號的零件原地改名）、`auto_place`（依連線擺放、去耦電容依電源腳一顆一腳分配、緊貼 IC 並列出距離，可設分群和擺件規則（含「C5 離 U1.17 不超過 2 mm」）；USB、RJ45、DC 插座等連接器可依板邊規則朝外伸出板框）、`placement`（替擺法取名保存、比較、一步還原） |
| PCB 編輯 | 查詢、移動、翻面、新增 / 刪除封裝、`pcb_set_fields`、`delete_tracks`、`pcb_shapes`（板子層級的圖形與文字：Edge.Cuts、絲印、Fab 的線 / 弧 / 圓 / 矩形 / 多邊形，增刪改、整區平移；改板框時，外框等於舊板框的鋪銅會跟著改）、`board_outline`（矩形 / 圓 / 帶圓角的多邊形，例如 Type-C 板舌）、`board_setup`（疊層，或 JLCPCB 的阻抗疊層）、`set_rules`（網路類別、JLCPCB 製程預設、依電流算線寬、依阻抗算線寬 / 差分間距）、`impedance`（各銅層的控制阻抗線寬）、`zones`（鋪銅，以及天線下方這類不准有銅的禁區） |
| 佈線（逐條） | `route`（一條線，可以指定經過點和換層位置）、`route_short`、`fanout`、`stitch_vias`、`teardrops`；`refill_zones` 加 `fix_thermals` 會替散熱連接不足的焊盤補短線或過孔，補不了的列出原因（不會把鋪銅改成實心連接）；`add_tracks` 寫入外部佈線器（或腳本）算好的走線和過孔：整批檢查，有違規就不寫入並列出全部，一次復原 |
| 審查與出廠 | `audit`（去耦、電源、ESD、電流對線寬、電壓對間距、絲印、測試點、參考平面：跨分割、平面缺口、成排通孔造成的缺口、回流地孔；差分對 skew / 耦合間距 / 未耦合長度與等長群組（只檢查，不繞線）；電源軌 DC 壓降（鋪銅、走線、過孔的電阻網路，最差負載、損耗分佈、最忙過孔）；平行走線串擾初篩（同層間距小於 3H 的耦合長度）；沿線阻抗剖面（每段依線寬、層與上下實際的銅算 Z0 / 差分對 Zdiff，與目標阻抗比對）；不給門檻時只回總覽，門檻由 agent 依網路萬用字元指定 mm）、`run_drc`、`board_diff`、`silk_tidy`（重擺壓到焊盤或文字的編號，以及太遠、離別的零件更近的編號）、`board_render`（`marks` 標示熱點）、`export_fab`（先跑 DRC，再輸出 Gerber、鑽孔、BOM、CPL） |
| 讀電路圖 PDF | 沒有設計檔也能讀別人的電路圖 PDF（任何 EDA 匯出的；不必開專案）：`pdf_open`（頁面、文字層、顏色各畫什麼）、`pdf_find`（找文字和它的位置）、`pdf_render`（把一塊區域畫成圖給 Agent 看）、`pdf_nets`（從圖面重建零件、腳位、網路，並列出要人工確認的地方）。這是依圖面重建，不是原始設計：有疑問先 `pdf_find` 找座標、再 `pdf_render` 放大看。掃描檔沒有文字層，只能看圖（沒有 OCR）；字型對應表壞掉的文字（常見於中文字型）會顯示成 `�` 並標註 |
| 協同 | Agent 的每次修改都是編輯器的一筆提交，可以按 Ctrl+Z 撤回（改完有重新鋪銅的要按兩次：先收回鋪銅，再收回修改）；Agent 也有自己的 `undo` / `redo` / `sch_undo` / `sch_redo`。你正在用互動工具（走線、畫線、對話框）時，Agent 的修改會被擋下。`batch` 一次跑多個工具。 |

**做不到（刻意不做或還沒做）**

| 項目 | 狀態 |
|---|---|
| 全板自動佈線、差分對 / 等長的自動佈線（meander） | **不做。** `route` 只代替重複的手動佈線。差分對和等長只做**檢查**（`audit` 的 skew、耦合間距、等長群組）。你可以照常用 KiCad 自己的差分對和等長工具手動佈線。 |
| 編輯器裡的模擬視窗 | 沒有（精簡 build 不含）；Agent 用 `simulate` 跑 ngspice（`plot=true` 回傳圖）。`simulate` 不含 PCB 寄生；電源的安裝電感在 `pdn`，走線的傳輸線效應在 `reflection` |
| STEP / GLB / STL 匯出 | 沒有 OpenCASCADE，3D 模型只讀 VRML（`.wrl`） |
| ODB++ / IPC-2581 / DXF | 未支援（組裝圖已有：`export_assembly`） |
| Python 外掛、外掛與內容管理器（PCM）、首次啟動精靈、更新檢查 | 已拿掉 |
| KiCad 官方元件庫 | 沒有附。請用立創編號、自建，或專案自己的庫。範例專案可以試（封裝已內嵌在板子裡）：Windows 在 `share\kicad\demos\`，macOS 在 dmg 的 `demos/`，Linux 在 `~/KiCadD/usr/share/kicad/demos/`（先拷到可寫的資料夾再開）。 |
| macOS Intel 版、Apple 簽章與公證 | 沒有（只有 Apple silicon，未簽章） |
| PCB 的尺寸標註、表格、參考圖片、對位標記；電路圖的表格、圖片、bus | 工具不能新增或修改（`board_transform` 搬整塊板子時會一起移動）；請在 KiCad 編輯器裡處理 |
| 可復原的 `project {reload}` | 還沒有。reload 會清掉 Agent 在 PCB 的 undo 紀錄，回覆會寫出丟掉幾步；電路圖檔案和 `.kicad_pro` 在磁碟上沒變時，電路圖不會重新載入，它的 undo 紀錄還在（桌面版兩邊都重新載入）。小修改請用 `pcb_shapes`、`sch_text` 等編輯工具，保留 undo |

## 6. 問題回報

在編輯器裡選 Help → Report Bug（開 GitHub issue）。回報時請附上：版本（release 的 tag）、桌面版或 headless、Agent 呼叫的工具和參數，以及工具的回應原文。
