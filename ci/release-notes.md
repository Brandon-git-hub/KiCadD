<!-- Release notes template for tag builds (.github/workflows/windows.yml, job release; macos.yml adds its zip and SHA-256).
     {{UPSTREAM}} is filled from patches/UPSTREAM_BASE; build info and SHA-256 are appended. -->
KiCadD 試用版：以 KiCad nightly（upstream {{UPSTREAM}}）為基礎的修剪版（Windows x64、macOS Apple silicon），加上 Agent（MCP）協同設計。

> ⚠️ Beta（pre-release）。已能走完整個設計流程，功能仍會持續加入。由 GitHub Actions 自動建置；54 個端到端測試在 Linux 上全部通過（含桌面版），Windows CI 跑 smoke test 與 headless 的出廠、貼片、電路圖文件、模擬、PDN / 反射、新專案、讀電路圖 PDF、開關 KiCad、工具、設定、undo 歷史測試；macOS CI 跑 smoke test 與同一組 headless 測試；桌面版在 Windows、macOS 上只有人工試用。

## 使用前須知
完整的使用說明（安裝、接上 Agent、skill、存檔格式、做得到 / 做不到）：[docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)（English: [docs/GUIDE.en.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.en.md)）。

- **存檔格式：** KiCadD 以 KiCad nightly（10.99）為基礎。用 KiCadD 存過的 `.kicad_pcb`、`.kicad_sch` 會寫成新格式，**KiCad 9 / 10 正式版可能打不開**。請用專案副本試用；要知道這次改了什麼，存檔前先用 `board_diff`。
- **平台：** Windows x64（`kicadd-windows-x64.zip`）與 macOS 15 以上的 Apple silicon（`kicadd-macos-arm64.dmg`，含範例專案與 skill、內附 ngspice；未簽章，第一次開啟前請照 GUIDE 解除隔離）。Linux 可以自行從原始碼編譯，沒有 Intel Mac 版。
- **不附 KiCad 官方元件庫：** 符號和封裝請用 `lcsc_fetch`、`lcsc_match` 從 LCSC 取得，或用 `lib_create_symbol`、`lib_create_footprint` 自建，也可以 `lib_register` 專案裡現有的庫。舊專案裡已經用過的符號（例如 `Device:R`），庫沒掛也能從電路圖內嵌的副本再放。
- **一次一個專案：** 一個服務同時只開一個專案（板子加電路圖），換專案請用 `project {open}`，新專案用 `project {new}`。
- **目前不支援：** 差分對與等長佈線、全板自動佈線（`route` 只代替重複的手動佈線）、電路圖自動排版、STEP 匯出與 STEP 模型（3D 只有 VRML）、ODB++ / IPC-2581 / DXF。

## 這一版（beta.22）
- **`sch_add_sheet` 加第二個實例當機：** beta.20 起，第二個實例的圖紙裡有電源符號時，替它們編號會讓服務當掉（例如 CH1 之後加 CH2）。現在先暫時把新圖紙掛進階層再編號，加圖紙仍是一個 undo。
- **`pdf_nets` 讀得更完整（依試用回報系統性改進）：**
  - **顏色：** KiCad 匯出的 PDF 先用 KiCad 的預設顏色。net class 自訂的導線顏色（線寬和導線相同、在腳端相接）也算導線；bus（兩倍線寬）和註解不算。
  - **DNP 零件：** KiCad 把 DNP 零件畫成淡化的灰色，之前整顆漏掉；現在照樣讀，零件列表標 `DNP`，摘要寫「N parts (k DNP: faded)」。
  - **電源與接地：** 沒有文字的電源符號，旁邊零件自己的腳名、value 不再擋住它的名字。名字找得到的符號，同形狀的無字符號跟著同名。電源符號的名字要在連接點的另一側，旁邊連接器的 value 不會被當成網路名。依名稱合併網路時，地和電源不會併在一起。
  - **電容直接接 GND / +3V3：** 直立電容的極板經短腳直接接電源符號、兩片粗極板分開畫的，都認得是同一顆零件、兩支腳。
  - **轉向的腳號：** op-amp 的電源腳往上 / 往下畫、腳號轉 90°（例如 8、4）會讀到，並接上 +V / GND。多單元零件沒畫位號的另一單元，裡面的腳名（IN+、OUT）不再當成網路名。
  - **位號：** 只收位號格式、離本體最近的字，並參考整份文件位號放在零件哪一側（一排電容各自的位號夾在兩顆之間也不會錯開）。位號、value、其他欄位疊成一塊時，從整塊量距離。文件裡出現多次的字（value、腳號）不當位號。多單元的 `U1A` 輸出為 `U1`。三腳雙二極體（BAV99 類）是一顆零件；符號內部的連線不再多出 `~1`、`~2` 兩支腳。
  - **value 與標籤：** 本體裡的字（腳名）、離電源符號更近的字（「+12V」）不當 value。KiCad 的位號 / value 顏色（#006464）不當導線標籤。和額定值連在一起的字（「CSTCE16M0V53-R0 16MHz」）不當網路名。直立短線端的水平標籤也讀得到。
- **「to check」少了雜訊、多了該看的：**
  - 線端在標籤、global / hierarchical 標籤外框、bus、no-connect 叉上，或是帶自己標籤的短線的另一端，不再列為「wire end on nothing」（cm5_minima 從 236 個降到 0，video 從 784 降到 6）。
  - 新增「pin(s) alone on a wire」：接了線、但那條線沒接到其他腳也沒有名字的腳，和沒接東西的腳一樣列出來給 Agent 看圖確認。
- **準確度：** 指標改成真正的 recall：原網表裡每一對同網路的腳都算，沒讀到的腳也算進分母（beta.21 只算讀到的腳，數字不能直接比）。DNP 零件不在 KiCad 匯出的網表裡，不計對錯。

| Demo | 腳對腳 precision | 真 recall | 位號讀到 |
|:---|---:|---:|---:|
| pic_programmer | 1.00 | 0.82 | 1.00 |
| complex_hierarchy | 0.90 | 0.88 | 1.00 |
| video | 0.99 | 0.87 | 0.99 |
| interf_u | 1.00 | 0.54 | 1.00 |
| cm5_minima | 0.98 | 0.63 | 0.90 |
| royalblue54L_feather | 1.00 | 0.54 | 0.79 |
| ecc83 | 1.00 | 0.90 | 0.80 |
| openair-max | 0.99 | 0.86 | 0.97 |
| multichannel | 0.95 | 0.76 | 0.89 |

- **已知限制：** net class 的導線顏色和 KiCad 腳的顏色相同時（tiny_tapeout demo 的 pwr），導線和腳分不開，這類圖仍讀不好。KiCad 隱藏的位號（例如測試點）讀不到。
- **測試：** `pdf_e2e` 改用真 recall，加上位號讀到的比例；demo 從 4 個增為 9 個（cm5_minima、royalblue54L_feather、ecc83、openair-max、multichannel），並檢查 op-amp 轉向的電源腳、電容直接接 +12V / GND、一排電容的位號、DNP、to check 不列標籤上的線端。

## 安裝與接上 Agent
詳細步驟見 [docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md) 的第 1–3 節。
- **Windows：** 解壓 `kicadd-windows-x64.zip`（免安裝），執行 `bin\kicad.exe`。執行檔未簽章，SmartScreen 警告時按「其他資訊 → 仍要執行」。
- **macOS：** 打開 `kicadd-macos-arm64.dmg`，把 `KiCadD.app` 拖到「Applications」，第一次開啟前執行 `xattr -dr com.apple.quarantine /Applications/KiCadD.app`。
- **MCP：** 編輯器開著時，`kicadd-mcp --stdio` 會自己找到它。Claude Code：`claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio`（macOS：`/Applications/KiCadD.app/Contents/MacOS/kicadd-mcp`），路徑換成你放的位置。
- **Skill：** Claude Code 把 `share\kicadd\skills\kicadd`（macOS 在 dmg 的 `skills/kicadd`）複製到 `~/.claude/skills/`；Claude Desktop 在 Skills 頁面上傳 `kicadd-skill.zip`。

## 問題回報
在編輯器裡選 Help → Report Bug（開 GitHub issue），請附上版本、桌面版或 headless、Agent 呼叫的工具和參數，以及工具的回應原文。

## 版本紀錄
之前每一版的修改（alpha.3 起）：[CHANGELOG.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/CHANGELOG.md)。
