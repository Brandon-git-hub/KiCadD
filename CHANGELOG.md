# KiCadD 版本紀錄

每一版 release 說明裡「這一版」的內容，最新的在上面。安裝與使用說明請看 [docs/GUIDE.md](docs/GUIDE.md)。

## v0.1.0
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

## beta.30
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

## beta.29
- **修正重新載入專案後 KiCad 可能當掉（重要，桌面版）：** 專案重新載入後（`project {reload}` 或 File > Revert），滑鼠再碰到電路圖上的接腳或導線時，KiCad 有機會整個關閉。
  - 原因是電路圖編輯器還記著滑鼠先前碰過、已經釋放的物件。這是 KiCad 本身的問題，上游已在 2026-11-18 修正，這裡移植同一個修正（`7fbea471`），PCB 編輯器的同類問題也一併處理。
- **Agent 跑 DRC、ERC 或重新鋪銅時不再搶視窗：** 以前進度視窗會把該編輯器帶到最前面，蓋住你正在看的畫面。現在只有該編輯器本來就在最前面時才顯示進度視窗。
- **`simulate`、`pdn`、`reflection` 的圖表重畫：** 換成一般的無襯線字型，圖例移到圖上方，加上軸名稱和對數軸的次格線，目標值直接標在線上，`pdn` 標出最高的尖峰。
  - 給 Agent 的圖寬度不變（960 px），不多花 token。要放進文件時設環境變數 `KICADD_PLOT_SCALE=2`（1 到 4）取得高解析度的圖。
- **修正 `pdn` 低報尖銳的尖峰：** 以前每十倍頻只取 60 點，尖峰落在兩點之間時會報得太低（README 那塊板子是 584 mΩ，實際是 614 mΩ）。現在會找出每個峰和谷的正確位置。
- **文件：** README 的電源阻抗圖改成和 ngspice 對照，用的是電容原廠的 SPICE 模型。`ci/pdn_spice.py` 可以重做；原廠模型要自己下載，不附在這裡。
  首圖換成一次工作的實錄：左邊是 Agent 的 MCP 呼叫，右邊是 KiCad。
- **文件：** 限制一節註明 EasyEDA 封裝的絲印線寬和畫法不一。

## beta.28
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
- **文件：** README 加上實際畫面，並新增[繁體中文版](README.zh-TW.md)。

## beta.27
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

## beta.26
- **`simulate` 支援三極體（NPN / PNP）：** 用 ngspice 內建的 Gummel-Poon 模型，參數從零件索引的描述讀出（Ic、Vceo、Vce(sat)、fT、hFE），含兩顆同型的雙電晶體。
  - 模型說明分開列出索引值、你給的值、估計值和假設值。
  - 索引裡的 hFE 沒有標明是最小、典型還是最大（同樣叫 MMBT3904，有 40、100、300），所以沒有自己給 hFE 時，會另外用低、高兩個 hFE 各算一次工作點並列出來，例如 `NB_C 5.898 V [hFE 50: 8.839 V, hFE 200: 569.2 mV]`。差很多代表偏壓點取決於 hFE，不是模型壞了。
  - `models` 可以給 `hfe`、`ic`、`vceo`、`vce_sat`、`ft`、`vaf`、`is`；沒有 LCSC 編號的零件用 `kind: npn` / `pnp` 加 `hfe`。
  - 極性、Ic、hFE 缺一就不建模型，並說明缺哪個。內建電阻的數位電晶體、達靈頓、NPN 加 PNP 的組合也不建模型，請用 `subckt`。
- **`simulate` 支援 LED 和自恢復保險絲：** 參數一樣從描述讀出，索引裡 LED 約六成、保險絲約七成五讀得到。
  - LED 用描述裡的順向電壓和電流；電壓是範圍時取中間值並註明。沒有電壓的不建模型，請給 `vf`、`if`；沒有 LCSC 編號的用 `kind: led`。
  - 自恢復保險絲當成電阻，取描述裡兩個阻值中較高的一個。模型不會跳脫，但電流超過保持電流時會列在額定值檢查裡。
- **`simulate` 量不到的網路會說明原因：** `probes` 指定的網路沒有接到任何模型時，不再直接丟出 ngspice 的 `no such vector`。
- **`simulate` 的 LDO 修正兩個算錯的情況：**
  - 索引裡有 27 顆零件的 PSRR 寫成負值（例如 −72 dB），之前直接套用，1.8 V 的 LDO 會算出 13.5 V。現在取絕對值，並在模型那行寫出索引原值（`the index has -72: sign dropped`）；`models` 給負值時也一樣。
  - 輸出 2 V 以下、負載是定電流時，`op` 有時會停在幾百 mV，並誤報「到達限流」。現在會算到正確的工作點。
- **`lcsc_search` 找得到沒有分類的零件：** 索引裡約四分之一的零件沒有分類，之前用 `category` 搜尋會漏掉，例如約 9,400 顆 MOSFET。現在改看描述結尾寫的類別，只看結尾，所以描述提到 MOSFET 的閘極驅動 IC 不會混進來。這些零件沒有電氣參數，用 `where` 篩選時不會出現，回覆會寫出少了幾顆。
- **`audit` 列出成排通孔在平面上造成的缺口（`plane_slot`）：** 過孔或焊盤排得太近時，它們在平面上的間隙會連成一條縫，回流電流得繞過去。
  - 每條缺口列出長度、寬度、孔數、網路、位置、所在的層，以及跨過它的訊號；相同的孔在好幾層造成的缺口合併成一列。在 BGA 範圍內的會註明。
  - 有訊號跨過、而且 5 mm 以上的排在前面，其餘照長度排；訊號從自己的過孔或接腳旁邊出去的不算跨過，另外註明。同一排孔在不同網路的平面上（例如 GND 和 +3V3）合併成一列，各平面的長度和剩餘的銅分開寫。預設只有一行（2 mm 以上的總數、有訊號跨過的數量，以及排第一的那條），`plane_limit` 展開列表，`plane_slot {"GND": 5}` 超過 5 mm 的列為警告。以實際鋪銅量測，不下結論，也不會移動過孔。
  - 孔之間還留著細銅的一整排（例如間距 2.54 mm 的測試點，像郵票孔）：預設用一行提示 10 mm 以上、細銅 0.5 mm 以下的有幾排、最長的是哪一排；`plane_web 0.5` 把它們一起列出，並寫出剩下的銅寬和比例。夾在中間、同網路的散熱焊盤不會把一排切斷。
- **`stitch_vias` 指定座標放不下時說清楚原因：** 之前只說「would break 4 rule(s)」，現在和 `route` 一樣列出擋住的物件、實際和要求的間距，以及最近的可用位置。
- **`add_tracks` 不再重複列同一條線：** 外部佈線器把一條線分成好幾段時，同一個過孔碰到它會每段列一行。現在只列最嚴重的一行，並註明還有幾段；違規總數不變。
- **`lcsc_search` 不必先開 KiCad：** 沒有 KiCad 在執行時，會自動啟動一個只供搜尋用的背景程式（約 86 MB 記憶體，Linux 上第一次搜尋約 0.1–0.2 秒）。
  - 閒置 10 分鐘、之後開了 KiCad，或 kicadd-mcp 結束（包括被強制結束）時，它會自己關掉（Windows 上被強制結束時會留下一個記錄檔，下次搜尋時清掉）。每個 kicadd-mcp 最多一個，不開網路埠。
  - 其他工具仍然需要先開 KiCad。HTTP 模式要加 `--allow-launch` 才會啟動。
  - 兩個程式同時下載零件索引時，不會再互相覆蓋。
- **`where` 的 `psrr`、`cmrr` 比對絕對值**，寫成負值的零件不再漏掉。
- **測試版看得出是哪一版：** 沒有版本標籤的建置，版本號顯示成 `0.1.0-beta.26-dev+<commit>`，之前是 `0.0.0-dev+<commit>`。
- **測試：** 新增 `bjt_e2e`、`searchsrv_e2e`、`slot_e2e`，也在 Windows、macOS、Linux 的 CI 上跑；`search_e2e`、`simmodel_e2e` 加上這版修正的情況。模型抽測（`model_survey`）加入 NPN、PNP、LED、自恢復保險絲四類。

## beta.25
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

## beta.24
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

## beta.23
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

## beta.22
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

## beta.21
- **讀電路圖 PDF（沒有原始設計檔也能查電路）：** 要照別人的板子重做、看 datasheet 的參考設計、或設計檔已經找不到時，直接讀電路圖 PDF（任何 EDA 匯出的都可以），不必開專案：
  - `pdf_open`：頁數、產生 PDF 的程式、有沒有文字層，以及每種顏色畫了什麼（猜哪個顏色是導線、腳、零件本體）。
  - `pdf_find`：找文字和它在頁面上的位置（mm）。
  - `pdf_render`：把一頁或一塊區域畫成圖，給 Agent 看。
  - `pdf_nets`：從圖面重建零件、腳位、網路。最後的「to check」列出要確認的地方：一條網路有兩個名字、只接一支腳的具名網路、沒接到東西的腳和線端、像網路名稱卻不在任何網路上的文字。`parts`、`nets` 可以只看某些零件或網路，`show: "netlist"` 一次列出全部網路，方便和板子或另一份網表比對。
- **建議用法：** 有疑問的地方先 `pdf_find` 找座標，再 `pdf_render {around, size}` 放大看圖決定，比再猜一輪可靠。結果請當成「從圖面讀出的」，不是原始設計的網表。skill 新增「A schematic PDF (no design files)」一節。
- **準確度：** 用 KiCad 自帶 demo 匯出的 PDF，和原設計的網表逐對腳比對。接出來的連線幾乎都對；沒把握的連線不猜，留在「to check」給 Agent 看圖確認，所以大張圖會少接一部分（recall 0.39–0.59）：

| Demo | 腳對腳 precision | 腳對腳 recall | 名稱正確的網路 |
|:---|---:|---:|---:|
| pic_programmer | 1.00 | 0.46 | 10 |
| complex_hierarchy | 0.88 | 0.98 | 12 |
| video | 0.99 | 0.59 | 277 |
| interf_u | 1.00 | 0.39 | 100 |

- **已知限制：**
  - 沒有文字的接地符號只能叫 `GND?` 或 `SYMBOL?n`；圖上沒畫腳號的兩腳零件寫成 `~1`、`~2`（左或上是 `~1`）。
  - 階層式設計裡同名的 local label 會跨頁接在一起，回應開頭會註明。
  - 字型的 Unicode 對應表壞掉的文字（常見於中日韓字型；KiCad 自己的 PDF 裡的「-」也是）顯示成 `�` 並標註，保留原字，不猜是什麼字。
  - 掃描的 PDF 沒有文字層，只能畫成圖看，沒有 OCR。
  - 顏色猜錯時（`pdf_open` 會列出）用 `roles {wire, pin, body}` 指定。
  - 其他 EDA（例如 OrCAD）匯出的 PDF 沒有標準答案可比，只做過抽查。
- **隨附 PDFium：** 讀 PDF 用 [PDFium](https://pdfium.googlesource.com/pdfium/)（[pdfium-binaries](https://github.com/bblanchon/pdfium-binaries) 的 chromium/8206 版）。Windows 版多了 `bin/pdfium.dll`，macOS 版在 `KiCad.app/Contents/Frameworks/libpdfium.dylib`；授權（BSD-3-Clause，含 Apache-2.0 等寬鬆授權的部分）放在 `share/licenses/pdfium`（Windows）與 `Contents/SharedSupport/licenses/pdfium`（macOS）。
- **測試：** 新增 `pdf_e2e`：執行時用 kicad-cli 匯出上面四個 demo 的 PDF，腳對腳 precision、recall 和名稱正確的網路數不能低於門檻，也測 `pdf_find`、`pdf_render`、零件與網路篩選和錯誤的輸入；Windows、macOS CI 都跑。

## beta.20
- **多實例圖紙（同一個圖紙檔用好幾次）：** `sch_add_sheet {name: "CH2", file: "channel.kicad_sch"}` 用電路圖裡已有的圖紙檔，就是多一個實例。大小和 sheet pin 照第一個實例，零件依專案的編號設定自動編位號，加圖紙是一個 undo。根電路圖、圖紙自己、或磁碟上不屬於這張電路圖的檔案會拒絕，並列出可用的圖紙檔。
- **和 KiCad 相同的共用規則：** 只有位號（和 DNP / exclude 旗標）各實例獨立；數值、封裝、接線、label、零件都共用。在共用圖紙裡 `sch_set_fields`、`sch_add_part`、`sch_connect`、`sch_move`、`sch_wire`、`sch_disconnect`、`sch_delete`、`sch_title_block` 改的是所有實例，回應會寫「all N instances」並列出各實例的位號。新增零件在每個實例都會編號（不再出現「R?」）。之前在共用圖紙裡 `sch_connect` 一律被拒，現在可以接線。
- **名稱與查詢：** 區域網路各實例不同（`/CH1/IN`、`/CH2/IN`），短名稱對到多個時會要求給完整路徑；`sch_summary` 寫出「file X: N instances」；`sheet` 參數給圖紙檔名時，只有一個實例就直接用，多個則列出實例請擇一。`simulate` 區域裡短名稱對到兩個網路時，輸出用完整路徑。刪掉一個實例會說明它帶走多少零件，圖紙檔仍留在其他實例。
- **`sch_connect` 網路名稱不能含「/」：** 之前會默默變成另一個網路（`{slash}`），現在直接拒絕。
- **headless `sync_pcb` 不再存原理圖：** 網表直接從記憶體裡的電路圖產生（含未存的修改），dry run 和正式執行都不寫 `.kicad_sch`；存檔請用 `sch_save`。
- **`audit` 差分對的 ESD 支線：** 經過過孔、接到零件其他焊盤的保護元件支線也會找到並排除，uncoupled 長度同樣不算；連接器不算保護元件。
- **其他修正：** `sch_delete {dangling: true}` 不再把 ERC 標記當成連接；`cleanup_tracks` 的 dry run 和正式執行清掉的一樣多；`silk_tidy` 新增 `max_move`（從文字目前的位置算），`max_distance: 0` 也算限制；`lcsc_search {like}` 比較運放的通道數（單／雙／四），不同的標出並排在後面。
- **測試：** 新增 `multi_e2e`（KiCad 自帶的 complex_hierarchy 與 multichannel demo）；`params_lint` 檢查每個工具讀的參數都在參數表裡。

## beta.19
- **網路類別的線寬套用到後來加的零件：** `set_rules` 指定 `PWR*` → Fat（0.6 mm）之後，再用 `add_footprint` 建立的 PWR 網路之前會用 0.25 mm 佈線（板子最小線寬），現在會用 0.6 mm（netclass 'Fat'）。
- **`route` 接到走線中段：** 終點在既有走線的中段、而路徑剛好沿著那條線走時，之前會回報 blocked，現在接受。回應裡「沿既有走線的長度」只算真正在路徑上的部分（之前會把旁邊不相干的線段也算進去）。
- **`cleanup_tracks` 處理部分重疊：** 同網路、同層、共線而部分重疊的走線，較窄（或較短）的那條會修到對方的端點為止；完全被另一條蓋住的會刪掉（`overlaps`，預設開）。`detail=true` 逐條列出清掉了什麼、在哪裡。
- **`audit` 的差分對長度不算 ESD 支線：** USB 差分線分出去接 TVS／ESD 的死路支線，不再算進長度和 skew，回應會寫「branch(es) to protection left out: D3.1 1.2 mm」。保護元件依 value、封裝、描述判斷（不是 LED 的 D* 也算）；用 `stub_parts` 自己指定，或用 `keep_stubs` 照 KiCad 網路檢視器的算法全部計入。
- **`silk_tidy`：** `max_distance`（mm）限制文字最多離零件多遠；`hide_stuck=true` 把找不到空位、仍有問題的文字隱藏並列出（預設不隱藏）。undo 會恢復。
- **`sch_delete {dangling: true}` 也刪孤立 label：** 什麼都沒接的 label（ERC 的 label_dangling）一起刪掉，回應寫「N label(s) on nothing」。
- **模擬：** op-amp 輸入超過電源軌時，寫出腳位、網路、超過多少、流進鉗位二極體的電流，並和 `models.iin_clamp`（輸入鉗位電流上限）比較，超過時標「over its rating」。
- **`lcsc_search {like}` 支援 IC：** LDO 比較輸出電壓、最大輸入電壓、輸出電流；op-amp 比較供電範圍和 rail-to-rail。索引裡沒有某項資料的零件不會被濾掉，排在後面並標 `[no data: ...]`。
- **換封裝：** dry run 換完沒有問題時會明確寫「drc: clean」和試過哪些零件。換成庫裡沒有的封裝時，零件不會再被標成 DNP。
- **skill：** 整條網路的佈線先用 `route_short {nets}`，`route` 留給需要指定路徑的連線。
- **文件：** README 改成英文的簡介首頁；新增英文版使用說明 `docs/GUIDE.en.md`，中文版 GUIDE 更新過時的項目。
- **測試：** 新增佈線邊界情境測試（T 形接點、接到走線中段、沿線、窄通道、轉角、換層過孔、鋪銅），每個情境都檢查重疊、DRC、過孔、長度、沒有刪掉既有走線、沒有銳角，以及 undo 能還原。

## beta.18
- **`route` 從走線中段出發或接到走線中段：** 之前 router 會沿著既有走線再鋪一段完全重疊的線，長度也一起算進去，所以回報成 2.6～5 倍。現在重疊的部分不再畫，回應只算新增的走線長度，並註明有接到既有走線、沿著它走了多少。
- **出廠檔的 JLCPCB 零件統計：** 改依 LCSC 料號計算，同一料號出現在 BOM 兩行（例如不同顏色、值不一樣的香蕉座）只算一種。費用只計 SMT 零件；通孔的 extended 零件另外列出，只有請 JLCPCB 代焊時才收費。
- **手焊採購清單：** `export {fab}` 另外輸出 `<板名>-hand-solder.csv`（位號、值、封裝、數量），收錄沒有 LCSC 料號的零件，以及標了 exclude_from_bom 的通孔零件（排針、香蕉座等），DNP 不收。回應會註明這個檔案。
- **`board_diff {git: "HEAD~1"}`：** 和板子在 git 某個版本的樣子比較（HEAD、HEAD~1、tag、commit 都可以）。在板子所在的 git repo 取出那個版本，再走原本的檔案比對；不是 git repo、版本不存在、檔案不在那個版本時會說明原因。git 直接執行，不經過 shell（Windows 需要 git 在 PATH 上）。
- **新工具 `cleanup_tracks`（60 → 61 個工具）：** 包裝 KiCad 的 Cleanup Tracks & Vias，一次清理是一個 undo。預設處理重複走線、共線合併、疊在一起的過孔；懸空走線（`remove_dangling`）、只接一層的過孔、焊盤內走線、跨網路線段要指定才處理（懸空會連佈線到一半的線一起刪）。`dry_run` 依類別計數，`nets` 限定網路。適合手改過、匯入或舊的板子。
- **`lcsc_search {like: "C85973"}`：** 用某顆零件的規格當搜尋條件：值、封裝、介質相同，耐壓不低於、誤差不大於原件；IC 這類沒有值的零件則用同子類別加同封裝。第一行寫明取用了哪些條件。加上 `basic_only` 就是找同規格的 basic 料，省 extended 換料費。
- **macOS：** KiCadD.app 裡內嵌的 app（電路圖、PCB 編輯器等）改用 KiCadD 自己的 bundle ID（`io.github.kicadd.*`），不會和已安裝的 KiCad 混在一起。
- **`query_net` / `query_area`：** 通孔焊盤標 `THT`（之前只是不寫層）。
- **模擬：** supply 沒有電源時的錯誤訊息，補上「由區域內零件供電（ferrite bead、電阻）時用 `{net: null}`」。
- **skill：** 新增「上電驗證表」與「減少 extended 料（JLCPCB 換料費）」兩段流程，都已在類比前端板上實際跑過。另外補上刪過孔後用 `stitch_vias {area, spacing}` 補回的方法（用和第一次相同的 spacing，過孔就會回到原位）。
- **模擬結果和額定值比對：** op / tran / dc 之後新增 `ratings` 段落，逐顆列出「實際值 / 額定值（%）」，例如 `R4 67 mW / 125 mW (54%)`。涵蓋電阻功率、電容耐壓、二極體 If / Vr、齊納 Pd、MOSFET Vds / Id、LDO Vin / Iout，以及運放輸入超出電源軌。額定值來自零件索引，也可用 `models` 覆寫。降額政策用 `derating: {"R*": 50}` 傳入；沒給時只列最高的 5 顆和超過 100% 的。查不到額定值的零件會列為「未檢查」，不會當成沒問題。
- **換封裝的 dry run 也檢查短路：** `sync_pcb {update_footprints, dry_run}` 會把新封裝放到舊封裝的位置試一次，對周圍銅箔跑同一套局部 DRC，換之前就能看到「換完 R1 會和走線短路」。板子、undo 歷史、桌面版畫面都不會改變。
- **rail pumping：** LDO 的輸出被灌入的電流推高（例如二極體鉗位到負載很輕的 3V3），而 LDO 本身已經不輸出電流時，會加一條 model check，寫明被推到幾 V、灌入多少電流、來自哪些零件。LDO 不能吸收電流，這是電路本身的問題，不是模型誤差。

## beta.17
- **換封裝更安全：** `sync_pcb {update_footprints}` 換封裝後，欄位的位置、大小、圖層照舊（之前會回到新封裝的預設），並且只對換過的零件跑 DRC。新焊盤和既有走線短路或間距不足時，回應會直接說明。dry run 不再對換封裝的零件誤報「Do not place」，也不再把換封裝算成新增。
- **檔案在外面被改過時不覆蓋：** `.kicad_pcb` 或 `.kicad_sch` 在 KiCad 讀進來之後被其他程式改過，`save_board` 和 `sch_save` 會拒絕並說明。`project {reload: true}` 改用磁碟上的版本（現在電路圖也會一起重新載入），`overwrite=true` 則保留目前開著的版本。
- **模擬：** 每個節點對地的漏電阻（ngspice `rshunt`）改為預設 1 TΩ，並寫在回應裡；pA 級的電路可以用 `rshunt` 調高或設成 `"off"`。之前固定的漏電會讓高阻抗分壓產生假的偏移。另外新增：
  - 三腳雙二極體（串聯、共陰、共陽，例如 BAV99、BAV70、BAW56）可以模擬，假設標準 SOT-23 腳位，回應會註明。
  - `models: {JP1: {short: [["1","2"]]}}`：跳線、排針加 shunt，指定的腳接在一起。
  - `lib` 可以直接放 `.subckt ... .ends` 文字，不必另外存檔。
- **不必再直接改檔：**
  - `zones`：`remove` 刪除銅區，`outline` / `rect` 改銅區外框。
  - `sch_move` 可以移動階層圖紙，接在圖紙腳上的線會跟著拉。
  - 新工具 `sch_title_block`：讀寫標題欄（標題、版本、日期、公司、註解），可套用到所有圖紙。
  - `delete_tracks {ids}`：依 id 刪除走線或 via（id 來自 `query_area` / `query_net`）。
- **`lcsc_search` 可以直接查料號：** 關鍵字是 LCSC 料號（例如 `C25804 C1525`）時，直接列出這些零件。
- **出廠檔：** BOM 會統計 JLCPCB 的 basic / preferred / extended 零件數；有 extended 零件時列出它們並估算額外費用。沒有 LCSC 料號的插件（例如排針）會提示可能是手焊，可用 `exclude_from_bom`、`exclude_from_pos` 移出 BOM 和 CPL，不再當成缺料。
- **`set_rules` 的 net class 指定：** 寫錯的 regex（`/…/`、`^…$`）會直接拒絕，不寫進專案（之前會存進去，但什麼都比不到，也沒有提示）。回應會說明指定會一直保留，用空的 netclass 刪除。
- **`audit` 的 decoupling：** 用腳名認電源腳時，也認得 AVDD、PVDD、PVIN、DVCC 這類名稱，VSYNC、VSENSE 等訊號腳不算。電源軌名稱也放寬，例如 `VOUT_3V3`、`P3V3_AUX`、`PVDD`。
- **`lcsc_fetch` 查不到零件：** 訊息改成說明是 EasyEDA 沒有這顆的 symbol / footprint，不是沒貨，並建議用 `lib_create_symbol`、`lib_create_footprint` 自己畫。
- **修正：** undo 改過外框的銅區後，銅區的網路會遺失。headless 模式換封裝可能 crash。
- **`close_kicad` 仍不會關閉使用者自己開的 KiCad。** skill 已註明不要強制結束它，請先存檔、`board_diff`，再請使用者自己關。

## beta.16
- **macOS 版：** 第一次提供 macOS（Apple silicon、macOS 15 以上）的 `kicadd-macos-arm64.dmg`。把 KiCadD.app 拖進「應用程式」即可使用；dmg 裡另附範例專案（`demos/`）和 skill（`skills/kicadd`），app 內附 ngspice，模擬和反射分析不必另外安裝。未簽章，第一次開啟前請照 GUIDE 解除隔離。
- **`lcsc_search` 不必開板子：** 只開電路圖或什麼都沒開時也能搜尋零件（之前會回「no handler」）。server 模式和桌面版都一樣。
- **export 後可以直接 `close_kicad`：** export 前會重新填銅。如果板子原本已經存檔，只是填銅變了，export 後仍算未修改：`close_kicad` 不再拒絕，桌面版標題也不會多出 `*`。回應會寫「zones refilled for the export, not saved」。有其他未存的修改時照舊拒絕。
- **`set_rules` 在 sync 前指定 net class：** 板子上還沒有網路時，回應會說明指定已保存在專案裡，`sync_pcb` 帶進網路後就生效（之前只回「0 net(s)」，看起來像沒設成）。
- **`audit` 的 decoupling 檢查：** 元件符號沒把電源腳標成 power input 時（例如 REF3025 的腳沒有型別、OPA333 的 V+ / V- 是 passive），U / IC 開頭的零件接在電源網路上、名稱像電源的腳（V…、+…，不含 OUT）也算電源腳，並註明是依腳名和網路判斷的；名稱像電源的網路（+3V3、VCC、5V…）即使沒有電源符號也算電源網路。之前這類 IC 不會被算進去。
- **測試：** 仍是 47 個端到端測試，新增的檢查加在 `search_e2e`、`launch_e2e`、`desktop_sch_e2e`、`sch_edit_e2e`、`lib_e2e` 裡。

## beta.15
目標：Agent 從零設計一塊板時，不必再「關 KiCad → 直接改檔 → 重開」。上一版在一塊類比量測板上這樣做了約 8 次（有一次漏改 transform，造成 135 個未連線）。這一版的盲測（類比前端、USB-C、螺絲端子、香蕉座、SMA、2×5 排針的兩層板）從頭到出廠檔：ERC 0、DRC 0 錯誤、未佈線 0，**直接改檔 0 次**。工具 58 → 60 個。

- **新工具：**
  - `board_transform`：整板平移或置中到圖紙（整數 mm），外框、零件、走線、鋪銅、文字一起動，undo 一次還原。
  - `pcb_text`：板上文字的列出 / 新增 / 修改 / 刪除（版本號、`${REVISION}` 等變數照原樣保留）。
- **不必再改檔：**
  - `pcb_set_fields` 可改欄位的版面（層、顯示、位置、大小、對齊、角度），`silk` 一次切換 value_only / ref_only / both / none；refs 可用 `"C*"` 這類樣式。
  - `sync_pcb update_footprints: "changed"`：library 裡改過的 footprint 會換到板上（保留位置、旋轉、文字、網路）。
  - `project {reload}`（桌面版也能用）、`project {rename}`（連同 .kicad_pro / pcb / sch / prl / dru 改名再重開）。
  - `sch_add_part` 可補放多單元零件的其他 unit；`sch_set_fields` 可改 Reference。
  - `stitch_vias {at: [x, y], net}`：在指定點放單顆 via，回應說明它落在什麼上。
- **不再靜默出錯：**
  - `lcsc=` 不會覆蓋專案裡改過的 footprint、3D 模型或符號（`lcsc.kicad_sym`），回應會說明；`refresh=true` 才取代。
  - 有銅環的 NPTH 外殼腳會編號並改為鍍通。
  - 重鋪銅後列出整片消失、面積少一半以上、整層浮接的鋪銅。
  - `board_render` 照板上的可見性畫出數值。
  - `close_kicad` 清掉這次留下的 `~*.lck`。
  - `route_short` 預設略過已經有鋪銅的網路（列出，`include_poured` 或 `skip_nets` 控制）。
  - `sch_move` 拖動時線保持水平 / 垂直（轉成 L 形），不再拉出斜線；`sch_delete dangling` 不會刪掉只靠中段 T 接著的線。
  - EasyEDA footprint 畫在 Edge.Cuts 上的板邊線（板邊型 SMA）改放到 Dwgs.User 並標「PCB Edge」，不再弄壞板框；板框無效時錯誤會點名是哪顆 footprint。
  - `pcb_set_fields` 沒改到任何東西時直說，不記 undo。
  - `sch_connect` 用腳名（`D1.A`）時不再被誤判。
- **擺放與檢查：**
  - `project new` 的板框置中在圖紙上、避開標題欄，放不下就換大一號的圖紙。
  - `silk_tidy` 量出離別的零件比離自己近的位號（讀的人會認錯），重排時避開，並讓同一排零件的位號放在同一側。
  - `auto_place` 的 region 規則可寫 `"block:名稱"`，套到整個功能區塊。SKILL 建議類比前端、高阻抗節點先手擺並固定。
  - `audit` 新增 `mouth`：每個接頭開口朝哪、前緣到板邊的距離、前方擋住的零件；`mouth_edge_mm` / `mouth_clear_mm` 才給警告。開口從 footprint 的 PCB Edge 線、courtyard、**3D 模型**（板邊型 SMA）或焊盤判斷，都判斷不出就說「opening unknown」。`auto_place` 的 edge 規則用同一套判斷轉向。
  - `lcsc_search`：沒有零件符合所有關鍵字時，列出各字單獨的筆數並放寬重查（`relaxed: dropped "socket"`）；每列標 JLC 貼片類別（BASIC / preferred / extended，live 檢查說不能貼就標 NOT-for-assembly）。
  - CPL 的 through-hole 提示也涵蓋 EasyEDA 匯入、沒標 THT 的零件。
- **SKILL：** kicad-cli 的位置與常用指令、EasyEDA 限速（約 20 次請求）、上述新工具與參數。
- **測試：** 新增 `report_e2e`、`edit_e2e`、`behave_e2e`，共 47 個。

## beta.14
根本改進：把一次次個別修正的模型與工具問題，改成有系統的檢查。工具數不變（58 個），`tools/list` 的大小不變。

- **模擬模型的情境測試（新測試 `simmodel_e2e`，66 項）：** LDO、運放、MOSFET、二極體 / Zener / 蕭特基、電容、電感、磁珠，各以固定參數跑典型情境（壓降、反向、限流、PSRR、飽和、崩潰…），測出並修正：
  - LDO：輸出高過輸入（anti-windup 上限改為 min(Vin − dropout, Vout + 限流壓降)）、反向電流、啟動時 PSRR 偏移。
  - 運放：輸出超出電源軌（積分器夾在軌內）。
  - Zener：順向壓降錯誤（崩潰改成獨立的支路，`izt` 鍵）。
  - 二極體：大電流的順向壓降（加上 `rs` 與接面電容上限）。
  - 極性電容反接時會標出 `[reverse biased: …]`。
- **模型自我檢查：** `simulate` 的回應多一段 `model check:`，列出不合物理的結果：LDO 輸出高過輸入、反向導通、0 V 輸入卻有輸出；運放超出電源軌、沒電卻在驅動；MOSFET 關閉時導通；二極體在崩潰區外反向導通；電源吸收電流，或在沒有負載元件的網路上送出遠超宣告的電流。門檻固定，寫在每一行裡。
- **沒建模的特性：** 各模型列出它不模擬的東西（例如 LDO 的過熱關斷、運放的輸入共模範圍、電感飽和），`simulate` 的說明與回應都會提到。
- **批量實測 `client/model_survey.py`：** 從零件索引每類抽樣 100 顆，跑標準情境，統計觸發 model check 的比例。release 前跑一次並和上一次比較；這一版 14 類都是 0%。
- **網路名稱一套規則：** 板子工具、電路圖工具與 `simulate` 用同一組規則找網路：完全相同 → 加或去掉開頭的 `/` → 唯一的末段名稱 → 以上三步不分大小寫。有兩個以上符合時列出候選（`X: which net, a, b?`），找不到時列出最接近的名稱。新測試 `names_e2e`。
- **工具參數只宣告一次（`mcp/params.h`）：** 58 個工具的參數各宣告一次，產生 inputSchema、執行前的檢查（tools/call 與 batch）、以及 `tool_help` / TOOLS.md 的參數說明（單位、範圍、預設值）。
  - 型別錯誤的參數以前常被靜默忽略，現在直接報錯。
  - 錯誤訊息統一為「路徑: 要求; got 實際值」，例如 `skew.*: a number in mm; got "small"`；多包一層引號的值（`"\"4n\""`）會註明。
  - SI 字串（`4k7`、`10u`、`100 nF`）在檢查時就轉成數字。
  - `simulate models` 的鍵依模型登錄檢查：任何模型都不用的鍵報錯，這顆零件用不到的鍵只提示。
- **beta.13 之後的其他修正：**
  - `launch_kicad desktop` 開專案時同時開啟電路圖與 PCB 編輯器，`sch_*` 工具可用。
  - `simulate`：子電路的 power_out 腳驅動它的電源軌；LDO 限流（`ilim`）、soft start、UVLO；運放輸入 ESD 二極體；0 Ω 電阻當跳線。
  - `reflection`：沒有輸出腳時以雙向腳為驅動端；板子沒有腳型別時從電路圖取。
- **測試：** 新增 `simmodel_e2e`、`names_e2e`，共 44 個。

## beta.13
三部分：修正盲測 S2（四層 RP2040）回報的問題；收斂工具，從 68 個減為 58 個；跑一輪審查型盲測 R1（Jetson AGX Thor，10 層、1125 個零件），並修正它發現的問題。

- **工具合併（舊名稱已移除，沒有別名）：**
  - `undo {target, redo}` 取代 undo / redo / sch_undo / sch_redo。
  - `set_rules {}` 取代 get_rules。
  - `run_drc {refs, local: true}` 取代 check_drc。
  - `board_summary` 的最後一行就是完整的未連線數，取代 flush_ratsnest。這一行不等待忙碌的編輯器。
  - `project {open}` / `project {new}` 取代 open_board / new_project。
  - `export {fab, assembly, schematic_pdf}` 一次輸出多份，取代 export_fab / export_assembly / sch_export_pdf。
  - `board_render {view: "3d"}` 取代 board_render_3d。
- **審查型盲測 R1 之後：**
  - `board_summary` 列出 via 的種類（pad / drill），以及 through via 的最大縱橫比（板厚 / 鑽孔）。
  - `export {fab}` 列出 exclude-from-BOM 的零件，並標出接線像已裝、卻不是 DNP 的零件（沒人採購，也沒人貼）。
  - logo（board-only、沒有焊盤）的 `REF**` 不再被當成重複位號。
  - `audit sections` 的標頭只計算顯示出來的區段，`diff_pair` 會一併顯示 length 的列。
  - `board_render` 寫到不存在的資料夾時，會明確說明。
- **S2 的修正：**
  - `audit impedance` 標出沒耦合（uncoupled）的線段。
  - `route to=zone` 在平面上只打一顆過孔。
  - QFN 焊盤環內的過孔位置。
  - `auto_place` 的細腳距逃線環（`escape_room`）。
  - 從細腳距焊盤起線時自動縮窄線寬。
  - EasyEDA 電源腳型別的修正，以及 `lcsc_fetch pin_types`。
  - `sch_connect partial=true`。
  - 沿板邊的排針方向。
  - `board_render` 畫出 NPTH 孔。
- **圖示：** `kicadd-mcp.exe` 有了自己的圖示：兩層走線經一顆過孔相接。
- **測試：** 新增 `escape_e2e` 和 `merge_e2e`，共 42 個。

## beta.12
通用改進：beta.10 之後整理出的第一優先 10 項，對任何板子都有用的部分。工具數不變（68 個）。

- **`query_area` 的焊盤尺寸與過孔空位：**
  - 焊盤列加上銅箔的實際尺寸（旋轉後），例如 `PAD U1.5 [VDD] F.Cu @x,y 0.3x1.5`。
  - 新參數 `via_net`：在半徑內列出這個網路可放 through via 的空位，近的先列，彼此至少隔一顆過孔。空位條件：每一層都不撞其他網路的銅、不在焊盤上、不在有散熱焊盤的 IC 本體下、在板內。過孔尺寸用該網路的 class。
- **各工具的未連線數一致：** 所有工具（move、route、route_short、fanout、stitch_vias、undo、flush_ratsnest）用同一個函式計算，也用同一種寫法：延後的大網路寫 `excl. deferred nets: GND`，已計入的大網路寫出佔多少，例如 `unconnected=111 (incl. GND 24)`。以前 87 → 111 這種跳動看起來像弄壞了東西。
- **`set_rules` 的樣式比對：**
  - 每個 assign 樣式回報配到幾個網路。
  - 只因階層路徑（`/USBUP_P`）沒配到的網路會列出，並建議 `*USB*_P` 這類寫法。沒有網路配到時也會說明。
  - `classes` / `assign` / `constraints` 給成陣列時直接拒絕。以前會被忽略，回「nothing changed」。
- **電源腳的型別：** `lcsc_fetch` 把 `VD33`、`VD18`、`VD_PLL`、`VDD_1V8`、`VCC3V3`、`VDD33_USB` 這類腳判為 power_in（FE2.1 從 2 支變成 13 支），`VD33_O` / `VDD18_O` 仍是 power_out。可能是 IC 自己內部穩壓的腳（1V8 / PLL / CORE，同名只有一支），會提示 ERC 需要時加 PWR_FLAG。
- **LCSC 資料來源：** `lcsc_fetch` / `sch_add_part` 的庫存標明來源與日期（`EasyEDA, as of ...`），並附上零件索引（`lcsc_search` 讀的 jlcparts 資料）對同一料號的說法。兩者不一致時直接說出來，並說明哪一份比較新。
- **`sch_connect`：**
  - 選 stub 位置時，避開同一次呼叫裡剛放的 stub，也避開既有導線的中段。
  - 錯誤先報根本原因：哪支腳、哪個網路、被什麼擋住、在哪裡（例如 `the stub of R2.2 (P1) made in this call, at (209.55, 203.2)`）。網路合併改成一對網路一行，不再每支腳一行「asked +5V, on +1V8」。
- **NC 腳：** `sch_part` 的 no-connect 腳顯示 `NC`，不再顯示「(unconnected)」。`sch_netlist` 也把 no_connect 型別的腳列進 no-connect。
- **`lcsc_search` 的值：** 接受頻率（`12MHz`、`32.768kHz`）和電流（保險絲 `500mA`、電感 `2A`），以型錄寫法比對描述。電流也會比對額定電流欄。封裝可以只給名稱開頭的幾個詞：`LQFP-48` 找得到 `LQFP-48(7x7)`，`SSOP-28` 找得到 `SSOP-28-150mil`。
- **`auto_place` 與既有走線：**
  - 新參數 `track_room`。焊盤和其他網路的既有走線、過孔之間，除了間距，還要多留一條走線的空間（預設：class 的線寬加間距）。同網路的走線只需保持間距。零件不再被放進塞得下、卻接不出線的通道（第五輪：1.1 mm 的通道）。設 0 則照舊。代價：在已佈好線的板子上重擺全部零件時，線長會變長（pic_programmer 1863 → 2655 mm），但不會再有接不出線的焊盤（`track_room=0` 時有 65 個）。
  - 新參數 `keepout`：`[[x0, y0, x1, y1], ...]`，或 `{"area": [...], "side": "top"}`。框內不放零件，例如保留給佈線的通道。
  - 板上有走線時，回應會列出擺完後最擠的焊盤，以及有幾個焊盤旁邊連一條線都放不下。
- **pair order 看實際佈線：** 已佈好的差分對，若 P 和 N 的走線從上方看（不分層）沒有交叉，就另列為「繞過去」，例如 U 形逃線。這種情況不再一直被當成反序。真的交叉的會附上交叉點（`routed: crosses at x,y`）。
- **盲測 S1（一般密度兩層感測板）發現並修正：**
  - **`set_rules` 立即生效：** 新設的 net class 線寬與間距會馬上用在 `route` / `route_short`，不必重開板子。以前要重開才會生效，電源線因此被佈成板子最小線寬 0.127 mm。
  - **`route` 標出線寬來源：** 例如 `width 0.5 (netclass 'Power')`、`(netclass 'Default' diff pair)`、`(board minimum track width)`。
  - **`set_rules current`：** 小電流算出的線寬不會再低於板子最小值或 Default 的線寬，提高時會說明原因。class 參數打錯時，錯誤訊息列出所有可用的鍵。
  - **LCSC 腳型別：** 同名的穩壓輸出腳（AMS1117 的 VOUT 與散熱片）只把一支判為 power_out，其餘為 passive。以前一定會有一個 ERC 錯誤。`VDD/VDDA` 這種斜線分隔的腳名，任一個名字符合電源就判為電源腳。
  - **`fanout`：** 先重鋪銅再判斷。鋪銅孤島上的焊盤（仍有 ratsnest）不算「已接上」。
  - **`route to=zone`：** 焊盤已在鋪銅裡時，給了換層的 waypoint 就經過孔接到另一層的鋪銅（用於 starved thermal），不再拒絕。終點的鋪銅取最後一次換層的那一層。
- **測試：** route_e2e 新增 via 空位與 `auto_place` 通道兩組測試；set_rules、FE2.1 腳型別、NC、晶振 / 保險絲 / 封裝搜尋、`sch_connect` 同一次呼叫的 stub 碰撞，都加進既有測試。

## beta.11
新功能：階段四全部完成，包括第 1 項（桌面 Co-pilot 面板）、第 2 項（Web 視圖）、第 3 項的剩餘部分（由 MCP 開關 KiCad）。另有階段五的 3D 圖、組裝圖、MCP Resources / Prompts。工具 64 → 68 個。

- **`board_render_3d`（3D 圖）：**
  - 用 KiCad 自己的光線追蹤器（和 `kicad-cli pcb render` 相同）渲染記憶體中的板子，含未存檔修改。不需要 OpenGL 或螢幕。
  - 參數：`side`（top / bottom / front / back / left / right）、`rot_x` / `rot_y` / `rot_z` 傾斜、`zoom`、尺寸、`quality`（basic / high）、`floor`、`perspective`；`path` 可另存 PNG。
  - 這個 build 只載入 VRML 模型（LCSC 零件轉好的 `.wrl`），沒有本體的零件會依原因列出：沒有模型、找不到檔案、STEP。
- **`export_assembly`（組裝圖 PDF）：**
  - 正面一頁；背面有零件時再加一頁，從背面看（鏡像）。每頁都有圖框和標題欄，自動縮放到頁面。
  - 內容是 KiCad 的 Fab 層（焊盤外框、位號；`values=true` 加數值）和板框。
  - Fab 層沒有圖的零件（LCSC / EasyEDA 封裝），從 courtyard 補上外框、pin 1、位號。DNP 零件畫叉；logo 等不需組裝的封裝不加東西。
- **MCP Resources / Prompts：**
  - Resources：`kicadd://skill`（skill 內建在 kicadd-mcp 裡），以及它的 21 個章節 `kicadd://skill/{section}`，可以只讀需要的那節。另有 `kicadd://tools`、`kicadd://tool/{name}`、`kicadd://board`、`kicadd://schematic`。
  - Prompts：`review_design`、`new_board {spec}`、`prepare_fab`。
  - 沒安裝 skill 的客戶端也能取得完整的操作說明。

- **Web 視圖改為主動推送：**
  - KiCad 在 API socket 旁開 `<socket>.ev`（NNG PUB），有變更時通知。kicadd-mcp 只在收到通知時才去拿變更，取代原本每 50 ms 一次的輪詢。
  - 保底輪詢降為 1 秒；連不上通知時（舊版或 tcp socket）維持 50 ms。
  - 另一個 Agent 的編輯，幾毫秒內就會出現在瀏覽器。
- **Web 視圖的協同狀態：**
  - 新的「Agent」區塊：最近的編輯、被拒的請求、計數。
  - 可以從瀏覽器暫停或恢復 Agent 的編輯，和 Co-pilot 面板是同一個開關。暫停時標頭會顯示。
  - 「live」旁邊顯示同時有幾個人在看。
  - Web 視圖用自己的連線（`kicadd-web`），它的讀取不算進 Agent 的紀錄。
- **網路高亮：**
  - 在銅箔上雙擊，或游標指著按 H，高亮整條網路；其他部分變暗，並顯示焊盤數與走線長度。
  - 選取面板的網路名稱可以點。Esc 清除。
- **Schematic 分頁：**
  - KiCad 的 SVG 繪圖，可縮放、平移、換頁，點圖紙框可進入子圖。
  - 點零件會在板子上選取它，點導線會高亮該網路，兩邊同步。
  - Agent 改電路圖時自動重新載入。
  - 新請求 `SchSheetSvg`。
- **Chart 分頁：**
  - `simulate`、`pdn`、`reflection` 的圖表一律送到 Web 視圖（不必 `plot=true`；和 PNG 是同一份資料），保留最近 8 張。
  - 多面板、log 軸、目標線、游標讀值、圖例開關、滾輪縮放、雙擊回到全範圍。
- **`pdn` 認得 `C_100n_0402`、`C_22u_25V_0805` 這類值：** 以前 Jetson 底板的每個 rail 都找不到電容。
- **測試：** 新增 `client/webui_e2e.py`，用 headless Chromium（Playwright）實際操作頁面。

- **Co-pilot 面板：** PCB 與電路圖編輯器右側新增停靠面板（View → Panels → Co-pilot）。
  - **內容：** Agent 的編輯紀錄（含 undo / redo）、被拒絕的請求（同一個拒絕在幾秒內重複時合成一列並計次），以及狀態列（編輯數、被拒數、最後一次請求多久以前、是哪一種）。
  - **暫停：** 「Pause agent edits」勾選框，或 Ctrl+Alt+P（View → Pause Agent Edits）。暫停期間 Agent 的編輯立刻被拒絕（`paused: ...`，kicadd-mcp 不會像忙碌時那樣重試 10 秒），讀取照常。
  - **Agent 看得到暫停狀態：** `board_summary` / `sch_summary` 會加一行提示。
  - **共用：** 同一個 KiCad 程序裡的兩個編輯器共用紀錄與開關（狀態放在 kicommon）。
  - **焦點：** 點面板後鍵盤焦點會回到畫布，Ctrl+Z 等快捷鍵照常作用在編輯器。
  - **啟動時隱藏：** 設 `KICADD_COPILOT=0`。

- **`launch_kicad`：** 在 kicadd-mcp 已經連的 socket 上啟動 KiCad，之後所有工具直接作用在它上面。
  - **兩種模式：** `mode: "server"`（預設）是 headless 的 `kicad-cli api-server`；`"desktop"` 給人在旁邊看、檢查、一起改：有 `.kicad_pro` 時開 KiCad 專案視窗，並自動開啟 PCB 與電路圖編輯器，板子和 `sch_*` 工具都能用；只有 `.kicad_pcb`、沒有專案檔時單開 PCB 編輯器，只提供板子工具。
  - **路徑：** `path` 可以是專案資料夾（裡面唯一的 `.kicad_pro`）、`.kicad_pro`、`.kicad_pcb` 或 `.kicad_sch`。server 模式可以不給，先開空的，再 `new_project` / `open_board`。
  - **啟動後：** 等它回應（`wait_s`），回報開了哪塊板、哪份電路圖，以及 log 檔位置。
  - **限制：** 已經有 KiCad 在回應就拒絕。只啟動 kicadd-mcp 同目錄（或 build tree）裡的 KiCadD 執行檔，不接受任意命令。
- **`close_kicad`：** 只關 `launch_kicad` 啟動的程序，其他方式開的不動（拒絕）。板子或電路圖有未存檔修改就拒絕，並列出內容（附 board_diff）；`discard=true` 才照關。
- **HTTP 模式：** 兩個工具預設關閉，啟動 kicadd-mcp 時加 `--allow-launch` 才能用。stdio 模式一律可用。
- **桌面版的 socket：** PCB 與電路圖編輯器都讀環境變數 `KICADD_API_SOCKET`（先開的那個啟動 API 伺服器），所以能在指定的 socket 上服務；`KICADD_OPEN_EDITORS` 讓專案視窗載入專案後開啟編輯器。
- **`SchSummary.modified`：** 電路圖有未存檔修改時為 true。

## beta.10
修正版：第四輪盲測留下的 4–8 項、非直線的 via 搜尋，以及第五輪盲測發現的路由器當機、`route_short` 逾時與 `route` 的兩個問題。工具數不變（64 個）。

- **LED / 二極體的極性：** `sch_set_fields` 改 LCSC 料號或封裝時，比對符號的 A / K 腳與新封裝的焊盤編號。依據是該料號自己的 EasyEDA 符號，KiCad 的 `LED_*` / `Diode_*` 庫則依慣例（pad 1 = K）。對不上就警告 `polarity reversed`。例如 C2286 的符號 pin 1 是 A，C779449 的 pad 1 是 K。
- **`route` 貼著板邊：** 板邊間距改從 Edge.Cuts 線的中心量，和 KiCad 的 DRC 與路由器一致。以前多算了線寬的一半，正好貼著間距走的線會被當成違規而丟掉（「need 0.3 have 0.28」）。
- **`route_short` 非直線的 via 搜尋：** 沿兩端直線的位置都放不下 via 時，改在兩端周圍的格點找空位（零件旁的空隙），依繞行距離由短到長試。via 搜尋每次呼叫最多 45 秒，超過後其餘連線註明「vias not tried」，避免逾時（Run 5 第一次跑時一次呼叫超過 120 秒，之後的請求全部逾時）。
- **路由器當機：** via 或 waypoint 落在路線的起點、終點或前一個點上時，KiCad 路由器會在 `VIA::PushoutForce` 當掉（Run 5 第一次跑時發生，伺服器和未存的板子一起不見）。現在這種請求直接拒絕，格點搜尋也不再挑端點焊盤上的位置。
- **`route` 的微小線段：** 路由器在 waypoint 或焊盤旁留下的 0.1–5 µm 線段（四捨五入的殘餘）現在會刪除，並把相鄰線段接到保留的點上。
- **`route` 在 waypoint 之間繞行：** 兩個 waypoint 之間繞過障礙、超出兩點圍成的方框時，回應會說繞出多遠、在哪裡。以前沒有提示，下一條線常撞上它。`strict=true` 時直接拒絕這種路線。
- **`undo` 的未連線數：** undo / redo `set_rules` 或 `board_setup` 後，回報板子實際的未連線數（以前是 0）。
- **`auto_place` 的面：** 有給 `back` 或 `back_decaps` 時就由它決定面。已在底面、但兩者都沒指到的 SMD 零件會回到頂面，不再留在原來那面。
- **`lcsc_search` 關鍵字：** `16PIN`、`16-PIN`、`16POS` 也找得到型錄寫的 `16P`。`TYPE-C` 也比對 `TYPEC` 和 `Type C`。

## beta.9
新功能：階段三（區域模擬）的剩餘項目、由 MCP 新建專案，以及精簡工具說明。工具 60 → 64 個。另外依四輪子代理盲測（從規格從頭設計 7 埠 USB hub，與真人設計 StickHub 比對）修正與補強大量工具。

**工具說明瘦身（每輪少約一半 token）**
- **精簡清單：** 工具清單（`tools/list`）裡每個工具只留一兩句說明，參數說明各一行，整份從約 6.8 萬字元降到約 3.3 萬，減少 51%。
- **完整說明：** 搬到新工具 `tool_help {name}`，以及 skill 裡的 `TOOLS.md`（由 `kicadd-mcp --tool-docs` 產生）。
- **錯誤提示：** 工具第一次出錯時，回應會提示可用 `tool_help` 查完整說明。

**新工具**
- **`pdn`：電源軌的阻抗 Z(f)。** 在負載處計算電源軌阻抗。
  - **模型：** 每顆去耦電容都用 ESR + ESL + C_eff。C_eff 依軌電壓估 MLCC DC Bias。安裝電感取自板上的實際佈局：焊盤到過孔的走線、到平面的過孔迴路、平面對裡到負載的距離。另外加上平面對的電容、穩壓器（`vrm`）和負載自己的過孔。
  - **輸出：** 列出反諧振尖峰（附兩側的電容），以及各種電容的 SRF 與安裝電感的組成。給 `target` 才列出超標的頻段。
  - **試改：** `add` 試加電容，`models` 改安裝電感或排除電容。
  - **限制：** 平面當成集總元件，沒有腔體共振。
- **`reflection`：反射與串聯端接。** 依實際佈線模擬一個網路的邊緣：每段走線是一條傳輸線，帶該層、該線寬的 Z0 與延遲。
  - **量測：** 每個接收端的過衝、ringback、flight time、穩定時間，以及是否單調。
  - **建議：** 一個串聯電阻（Z0 − 驅動阻抗，取 E24），附加上後的結果。
  - **既有串聯電阻：** 網路上已有串聯電阻時，會到另一側找驅動端。
  - **驅動端參數：** rise、rout、vdd、cin 請照資料表給，沒給就用假設值並註明。
- **`new_project`：新專案。** 在伺服器上建立 `.kicad_pro`、空白的 `.kicad_pcb` 與 `.kicad_sch`，並接著開啟。
  - **可設定：** 層數、疊層（可用 JLCPCB 的阻抗疊層）、矩形板框，最後由 KiCad 存檔。
  - **安全：** 已有任一個檔就拒絕，不覆寫。目前的板子有未存檔修改時也拒絕，除非 `discard=true`。

**盲測回饋（子代理從規格從頭設計 7 埠 USB hub，與真人設計比對後的修正）**
- **`delete_tracks`：** 同時給 `nets` 與 `region` 時，以前會忽略區域、刪掉全板該網路。現在兩者交集，回應會逐網路列出刪了什麼。
- **`board_render layers:["back"]`：** 現在就是從底面看（底面絲印、鏡像），與 `back=true` 相同；front 與 back 同時給會拒絕。
- **`query_area ref=`：** 第一行就是零件本身（位置、面、角度），再列周圍。
- **DRC 的層：** 底面零件的焊盤以前標成 F.Cu，現在標實際的層（未連線標兩端各自的層）。
- **`move_footprints` 絕對擺放：** `parts {"U1": {x, y, rotation, side}}`，多顆一次、一步 undo。
- **`auto_place`：**
  - `spacing` / `edge` 給 0 會照用（以前被當成預設值）。
  - 新增 `silk_room=false`：只保留 courtyard（與 DRC 相同），密集的雙面板放得下了。
  - 「no room」改為分面列出面積。
- **`route to:"zone"`：** 可接到該網路自己的鋪銅；同層直接接，否則在端點打過孔，不打在焊盤上，並依序試最近的點。
- **`route` 的回報：**
  - 長度比改為對端點直線；有經過點時另列對經過點路徑的比。
  - 不再留下零長度線段。
  - 「in the way」同時列出物件位置與碰到的位置。
- **LCSC 符號的腳位型別：** 依腳名保守推定：GND/VCC/VDD/VIN 為 power_in；穩壓器 / 開關的輸出與 IC 內部穩壓輸出為 power_out；連接器與其他腳為 passive。`lcsc_fetch` 會說明推定結果。
- **`lcsc_search`：** 預設 live 檢查從 3 筆降為 1 筆（與 `lcsc_fetch` 共用 EasyEDA 的頻率限制）。
- **skill：** 補上下列建議：
  - 雙面與密集板的擺件規劃。
  - 底面 IC 會使差分對順序反向。
  - 兩層板做 90 Ω 的取捨。
  - 大電路圖要分圖紙。
  - JST 類外接埠的 ESD 要自行確認。

**第二輪盲測後的修正與新增**
- **工具參數容錯：** 字串型的物件 / 布林 / 數字參數會依 schema 轉型（client 持有舊版工具清單時也能用新參數）。
- **`lcsc_match`：**
  - `pick` 會比對索引中的值與封裝，不符就不採用並說明。
  - 套用時一併改寫舊零件的 Supplier Part / Manufacturer Part，以及提到舊料號的 Description / Datasheet。
- **`sch_add_part`：** 給的值與 LCSC 料號的值不同時警告。
- **`lcsc_search`：** 多個關鍵字找不到時，指出哪個字沒有任何結果，並去掉它重找。
- **`impedance ground_gap`：** 單線共面波導接地（CPWG），用 KiCad 的 COPLANAR 計算；差分對旁鋪地不計算並說明。
- **`audit` 差分對的 pair order：** 指出 P / N 在兩顆零件間交換的差分對，例如底面 IC 鏡像造成的交叉，未佈線的也檢查。
- **`audit sections`：** 只輸出指定段落，另有 `drc`（全板 DRC 分類計數）與 `unrouted`（各網路未佈線數）。
- **`route` 帶 `[x, y]` 目標：** 優先接在 `layer` 指定層上的銅（途中有換層時不限）。
- **`route_short` 自動打過孔（預設開，`vias=false` 關）：**
  - 兩端在不同層時，途中打一個過孔。
  - 同層但一層走不通時，繞到另一層再回來（兩個過孔）。
  - 沿直線依序嘗試多個位置。
- **`auto_place` 邊緣規則：** 接線用連接器（JST SH 等，訊號腳在後、固定腳在前）依焊盤判斷開口方向。
- **`sync_pcb`：** 換封裝時回報為「changed」並註明轉向 / 位移，不再算成新增。
- **`audit` 阻抗列：** 寫明量測長度，並說明 breakout 與離開平面的部分不計。
- **LCSC：**
  - Datasheet 取該料號自己的產品頁，不再沿用共用封裝的連結。
  - 連接器也依分類判斷（如 USB-C 的參考名 USBC），腳位全為 passive。
- **`board_render nets`：** 可用萬用字元（`USB_*`）。

**第三輪盲測後的修正**
- **`sch_move` 不再默默改接網路：** 原理圖以座標重合判定連線，零件移到密集區時，腳位、stub 端點或標籤可能剛好落在別的網路上而併網。現在移動前後逐腳比對網路（全圖所有零件），只要有腳改網就拒絕並整個回滾，回應列出每支腳的變化（例如 `U6.3: (none) -> /USB5_N`）。`allow_rewire=true` 照做，但一樣列出變化。
- **`sch_add_part` 給 x / y 時：** 腳落在既有的腳、導線或標籤上會警告，並列出設到的網路。
- **`sch_wire`：** 把兩個有名字的網路接在一起時警告。
- **`sch_undo` 一次移動：** 以前 undo `sch_move` 可能弄丟搬過的標籤（移除與加回的是同一個 id），已修正。
- **`batch` 保留警告：** 預設每步只回第一行，後面的警告（例如料號與值不符）會被吃掉；現在含 `warning:` 的行一併保留。第三輪的 4.7 µF 沿用 100 nF 料號沒有警告，就是這個原因。
- **`sch_set_fields` 改 `LCSC`：** 與 `lcsc_match` 一樣，Supplier Part / Manufacturer Part 及提到舊料號的 Description / Datasheet 一併改寫（移除 LCSC 時清除）；同一次呼叫中指定的欄位不動。
- **pair order 與 USB-C：** 同一網路在一顆零件上有多個焊盤時（USB-C 的 A6 / B6、A7 / B7），改取朝向對方零件最近的焊盤判斷，不再誤報上游差分對反序。
- **擺件後自動回報 pair order：** `move_footprints`、`auto_place` 移動的零件造成差分對 P / N 反序時，回應附一行說明；沒問題時不寫。skill 補上底面連接器的例子。
- **`route_short`：**
  - 過孔不再打在有散熱焊盤的 IC 的焊盤範圍內，例如 QFN 的 pad ring 與 EPAD 之間。
  - 不存在的網路名稱改為整個請求拒絕，並列出相近的名稱（例如 `VDD18` → `/Hub/VDD18`）。
- **`sch_connect` 真正全有或全無（第四輪）：** 同一次呼叫的 stub、標籤或電源符號落在別的腳或網路上（兩個要求的網路併成一個、沒要求的空腳被接上）時，整批拒絕並回滾，列出腳位（例如 `GND -> +1V8 for 83 pin(s) not asked`）。以前只警告、照接。
- **`route_short` 過孔禁區只限有散熱焊盤的 IC（第四輪）：** QFN 類（散熱焊盤至少是其他焊盤的兩倍大）的焊盤範圍內不打；LQFP 等沒有散熱焊盤的本體下照常可打（底面 QFP 逃線需要）。`allow_under_ic=true` 連 QFN 也試。
- **pair order 標明是擺件檢查：** 比的是焊盤間的直線，不看已佈的銅，佈線後仍會列出；佈好的差分對請看 skew / uncoupled 與 DRC。
- **工具回應的 UTF-8：** 欄位截斷不再切到多位元組字元中間（例如 `10KΩ`），以前會讓 kicadd-mcp 結束。

**`simulate` 新增**
- **`plot=true`：** 回傳 PNG 圖。
  - tran：波形，另一格畫電流。
  - ac：增益與相位（log f）。
  - dc：對掃描值作圖。
  - `corners`：上下限畫成淡線。
  - 圖由 KiCadD 自己畫（KiCad 的筆畫字型），不需要系統字型。
- **`dc` 掃描：** 掃描一個電源（V）或負載（A），電源電流即 I-V 曲線。
- **讀得懂寫成料號的值：** 例如 `CC0402_100NF_16V_10%_X7R`（`pdn` 也用同一套）。

## beta.8
修正版：把 60 個工具全部跑過一輪後回報的問題，以及 beta.7 試用時發現的問題。工具數不變（60 個）。

**修正**
- **`sch_delete` 留下孤兒電源符號：** 用 `sch_connect power=[...]` 接過電源的零件，刪掉後電源符號（`#PWR…`）會留在原地，ERC 報 `pin_not_connected`。現在電源符號會跟著導線一起刪掉。
- **`sch_connect` 全有或全無：** 只要有一支腳出錯，整批都不接（以前其他腳照接，修好後重試會遇到一半已接好的狀態）。已在別的網路上的腳，錯誤訊息會寫出那個網路的名字（以前常是 `already on net ?`：同一次呼叫裡，前面接上的腳讓連線資料過期了）。同一支腳在同一次呼叫裡被指定到兩個網路，也會說明。
- **`sch_connect` 避開文字重疊：** 標籤或電源符號會往外延伸，避開其他標籤、零件本體與位號 / 值的文字；真的沒有空位時照接並警告。延伸的導線也不會再穿過其他腳的端點（以前可能把那支腳一起接進網路）。
- **`move_footprints` 的「drc: clean」：** 零件移到有鋪銅的地方、敷銅還沒重填時，局部 DRC 比的是舊的敷銅形狀。現在會寫「drc: incomplete」，並提示先 `refill_zones` 再 `run_drc`。
- **`auto_place` 不再把已放好的連接器當成新零件：** 沒給 `refs` 時，只擺還沒放上板子的零件。以前凸出板邊的連接器（例如 USB-C）會被當成新零件，回報「no room for J1」。現在焊盤都在板內的零件就算已放好。
- **`lcsc_match` 認得 EasyEDA 的尺寸寫法：** `LED-SMD_L1.6-W0.8-R-RD` 這類名稱，從長寬（mm）對應到 0603 等尺寸。
- **`lcsc=` 不再改寫共用的封裝檔：** `lcsc.pretty/R0603.kicad_mod` 這類封裝檔由同封裝的所有零件共用，以前每取一次料就改寫值與說明，造成 git 雜訊。現在共用檔只寫封裝名稱；板上零件的值與 LCSC 料號不受影響。
- **`simulate` 的 LDO PSRR：** 以前 ac 在 10 Hz 會得到 −149 dB：資料上的 PSRR 又被迴路增益再壓了一次。現在低頻就是資料的數字，`psrr_f`（假設 loop_bw / 10）以上每十倍頻差 20 dB，最差到 `psrr_hf`（假設 20 dB），兩者都標成假設值，可用 `models` 覆寫。
- **`simulate ac` 的字元波形改用對數頻率：** 以前線性分格，最後一個十倍頻以前的點全擠在第一格。
- **`audit` 的 `currents given for 2 of 1`：** 分子分母現在數同一批軌道；給了電流但沒有電源零件、被排除的軌道會另外說明。
- **工具參數說明：** `route_short`、`fanout`、`teardrops`、`delete_tracks` 的 `nets`，以及 `zones` 的 `nets` / `layers` / `ids`，以前都寫成「Reference designators」。

**新功能**
- **`kicadd-mcp --version`：** 印出版本，例如 `kicadd-mcp 0.1.0-beta.8`。MCP 的 `serverInfo.version` 以前一直停在 `0.1.0-alpha.13`，現在由 tag 帶入。

## beta.7
修正版：本地試用 beta.5、beta.6 時回報的問題。工具數不變（60 個）。

**修正**
- **`simulate` 的 Op-Amp 被排除：** 從 LCSC 轉來的符號腳名是 `INVERTING INPUT`、`NONINVERTING INPUT`，以前認不得，所以用 `lcsc=` 加進來的這類運放都無法模擬。現在也認得這種寫法，以及 `IN+`、`INA+`、`IN A+`、`OUTA`；KiCad 原生庫沒有名字的輸出腳，改依腳位型別判斷。
- **多通道配對：** 依序用 unit（A / B）、腳名的通道字尾（`INA+` / `OUTA`、`1IN-` / `1OUT`）配對。同一個 unit 裡腳名重複時，每個輸出配符號上畫在它旁邊的輸入；拿不到位置時才退回用最近的腳號。這兩種是推測出來的，模型那一行會註明，例如 `inferred pairing: OUT 1 with +6 -7; OUT 8 with +2 -3 (by place in the symbol)`。
- **`simulate` 失敗時看不到原因：** probe 指到的網路上沒有任何有模型的零件時，以前只回 `no such vector n_BUF`；現在直接說明，並附上 left out 清單。其他 ngspice 執行失敗也會附上這份清單。
- **`simulate ac` 沒算 MLCC 的 DC Bias：** ac 前的 DC 預跑以前沒取到電容電壓，每顆 MLCC 都被當成 0 V、沒有衰減。現在和 `op`、`tran` 一樣，例如 `@ 3.3 V: C_eff ≈ 2.24 µF (est. ...)`。
- **`lcsc_match` 認得 LCSC 庫的封裝名稱：** `R0603`、`C0805`、`LED0603-RD` 這類名稱（`lcsc=` 產生的封裝）以前回「not a chip package」，現在讀得出尺寸。`0603Metric` 仍視為 0201。

## beta.6
新增 1 個工具（共 60 個）。壓縮檔裡多附了 ngspice（BSD 授權，`bin\ngspice\`）。

**新功能**
- **`simulate`：局部電路的 headless 模擬（ROADMAP 階段三第 2 項）。** 圈選範圍有三種：`refs`、`sheet`，或 `around` 某顆零件 / 網路往外 `hops` 步。電源網路只帶進兩腳零件，所以 `around ["U1"]` 會拿到 LDO 和它的輸入、輸出電容，不會把整片板子拉進來。
  - **模型依零件的 LCSC 參數產生：** R、C、L（含 DCR、SRF）、二極體與 Zener、MOSFET（level 1，含 Ciss / Coss / Crss 與本體二極體）、LDO（Vout 或 FB 參考、Dropout、Iq、PSRR）、Op-Amp（GBW、Slew、Vos、Ib、軌到軌）。零件已有 `Sim.*` 模型就直接用 KiCad 的。
  - **MLCC 的 DC Bias：** 依介質、封裝體積、容值和實際偏壓估算。先由「容值 ÷ 體積」推出介電層厚度，再用電場 V/d 算剩下多少容值，所以同樣是 0402，10 µF 比 0.1 µF 掉得多。報表一律寫成例如「`10 µF MLCC X5R 0402 6.3 V @ 3.3 V: C_eff ≈ 2.24 µF (est. DC bias: 22%, ...)`」。
  - **ESR / ESL：** 用封裝與容值的典型值，標「~」與「est.」。
  - **其他估計值：** LDO 的迴路頻寬、資料裡缺的 GBW 等也會標「assumed」。
  - **覆寫：** `models` 逐顆覆寫任何參數，或掛外部 `.lib` 的 subckt。
  - **電源、負載與分析：** 電源 `sources` 可給 DC、pulse、sin、ac；沒給的電源依網路名稱猜電壓（例如 +3V3），並註明。負載 `loads` 可給電流、脈衝或電阻。分析有 `op`、`tran`、`ac`，`corners` 用公差上下限再跑兩次。
  - **量測：** 平均、漣波 p-p、min / max 與發生時間、階躍的過衝 / 10–90% 上升 / 穩定時間、−3 dB 點、電源電流與功率、電感峰值 / 有效值電流（附 Isat / Irated）、LDO 輸出電流（附 Iout），另附一行字元波形。只量測、不下判定。
  - **沒有模型的零件：** 列為 left out，它的網路在那裡斷開，並說明。
- **`lcsc_search`：** 用 `where` 篩 Isat 又勾 `basic_only` 時，結果會是空的（資料裡沒有任何 basic / preferred 電感填了 Isat）。現在會說明原因，並建議改用 Irated。
- **`lcsc_search` 依電氣參數找料（ROADMAP 階段三第 1 項）：** 零件索引加入 MOSFET、LDO、Op-Amp、電感、二極體的二階參數（Rds(on)、Vgs(th)、Qg、Ciss/Coss/Crss、Dropout、Iq、PSRR、GBW、Slew、Vos、DCR、Isat、SRF、Vf、trr、Vz… 共 38 項，附資料表上的測試條件，例如 `Rds(on) 17 mΩ @10V`）。每筆結果列出這些參數；`where` 用門檻篩選，例如 `{"rds_on": "<=20m", "vds": ">=30", "vgs_th": "1..2.5"}`。缺該參數的零件不會列入：電感的 Isat 約一半有、SRF 約四分之一有，二極體的 Cj 與 MLCC 的 ESR / DC Bias 都沒有資料（填寫率見 [docs/PARAM_COVERAGE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/PARAM_COVERAGE.md)）。需要新版零件索引：舊索引用 `where` 會提示 `update=true`。

**變更**
- **`audit plane` / `return_via` 跨層找參考平面：** 以前只看緊鄰銅層的鋪銅，現在和 `impedance`、`audit impedance` 用同一套參考平面（依鋪銅判定，跨過中間的訊號層；整板還沒有平面時仍取緊鄰銅層）。標頭會列出跨層的層，例如「Top Layer -> L4GND (across L2GND, L3)」。兩層訊號層相鄰的板子，數字會和以前不同。
- **新增提示：線下夾著局部銅皮。** 走線和主參考平面之間的訊號層，如果有局部鋪銅壓在線下（0.5 mm 以上），會報「over local copper」：總長、最長一段、是哪個網路的銅、在哪一層。高頻回流會走在那塊銅上，阻抗在那裡會跳一階（用 `audit impedance` 的 `z_nets` 看實際 Z）。這項只提示，不下判定；給了 `plane_gap` 時，被判定的網路另有一行說明。平面缺口處如果有局部銅，也會註明。

## beta.5
修正版：Windows 上從空白專案做 USB-C → AMS1117 → LED 小板，以及拿舊專案試用時發現的問題。工具數不變（59 個）。

**修正**
- **`power:PWR_FLAG` 會把電源網路短路（請更新）：** 以前產生的 PWR_FLAG 是一個腳名叫 PWR_FLAG 的電源符號，接上的 +5V、+3V3、GND 會併成同一個網路 PWR_FLAG，ERC 卻不報。現在和 KiCad 官方的定義相同（電源輸出腳、本身不成網路、位號 `#FLG01`…），可以用來消掉 `power_pin_not_driven`。`sch_connect` 的 `power` 清單寫 PWR_FLAG 會被拒絕並說明用法。**用 beta.4 以前版本放過 PWR_FLAG 的電路圖，請刪掉重放後再看 `sch_netlist`。**
- **新增檢查：標籤被電源符號蓋掉。** 標籤直接接到另一個名字的電源腳時，網路會被改成電源的名字、並和所有同名網路相連，KiCad 的 ERC 沒有這項檢查。現在 `sch_connect` 當場警告，`run_erc` 報 `kicadd_power_overrules_label`（錯誤）。以 7 個舊專案驗證沒有誤報。
- **`run_erc` 列出被忽略的檢查名稱：** 分成專案自己關掉的，和 KiCad 預設就關掉的（`single_global_label`、`four_way_junction`、`simulation_model_issue`、`footprint_filter`）；以前一律寫「ignored by the project's ERC settings: 4 check(s)」。
- **`auto_place` 不再搬動安裝孔：** `board_outline` 的 H1…、`MountingHole_*` 封裝與只有非電鍍孔的封裝，預設留在原位（`all` 也一樣），要搬請寫進 `refs`。以前角落孔的外框超出板邊一點，會被當成板外零件搬進板中。
- **`auto_place` 的 `rules` 寫錯會報錯：** 少了外層 `edge`（`{"J2": {"side": "left"}}`）、板邊規則裡打錯字，以前直接被略過；現在報錯並提示該放哪裡。
- **`sch_add_part` 找不到符號：** KiCadD 不附符號庫，舊專案的 `Device:R` 這類 lib_id 以前只回「not found」。現在電路圖已經用過的符號會從內嵌的副本放（共用同一份，不會多存）；真的找不到時，說明是庫表裡沒有這個庫、還是庫裡沒有這個符號，並列出這張圖同類零件用的符號（例如 `CM5IO:R (19)`）。工具說明不再以 `Device:R` 當範例。
- **`sync_pcb` 少報雜訊：** 新加入的封裝，原本元件庫的值與製造屬性改成電路圖的設定，不再列成「Changed R1 value from 1k to 5.1k」，也不會誤列進「被丟掉的製造屬性」。
- **`audit impedance` 的 breakout 從銅邊量：** 各網路自己的 pad 周圍 0.5 mm 不計時，改從 pad 的實際銅形往外量（以前從中心畫圓，長條 pad 窄邊外會多排除）。cm5 的 HDMI DDC 計入的長度因此多約 0.2–1.4 mm。

## beta.4
ROADMAP 階段二（版圖感知檢查）的第二到第五項，階段二至此完成。四項都併入 `audit`，工具數不變（59 個）；和 beta.3 一樣，不給門檻時每項只回一行總覽、不下判定，門檻由 Agent 依網路萬用字元指定。

**新功能：`audit` 的四項檢查**
- **`diff_pair` / `length`：差分對與等長（只檢查，不繞線）。** 長度用 KiCad 自己的長度計算（和網路檢視器相同：走線、過孔跨距、pad-to-die）。差分對每 0.1 mm 量一次到對方的間距，依層取目標，報 skew、未耦合長度、間距範圍與過孔數。門檻：`skew`（指出短的那條要補多少）、`uncoupled`、`pair_gap`、`length_match`（每個 glob 一組，列出每條要補的長度）、`max_length` / `min_length`。
- **`ir_drop`：電源軌 DC 壓降。** 每個電源軌用鋪銅（取 fill，已扣掉 antipad）、走線、過孔與通孔建立電阻網路求解，報最差負載的壓降與位置、損耗分佈（走線 / 鋪銅 / 過孔）、最忙的過孔、負載最重的走線（給了電流時附 IPC-2221 所需線寬）。來源自動猜並註明，可用 `ir_source` / `ir_loads` 覆寫；格點大小會寫在每一行。門檻：`ir_drop`（mV）、`via_current`（A），要先用 `currents` 給電流。`board_render` 新增 `marks`，可在圖上圈出熱點。
- **`crosstalk`：平行走線串擾初篩。** 同一層、兩個不同訊號網路平行（10° 以內）且邊到邊間距小於 3H 的耦合長度，依網路對加總，分層列出，附最近間距（mm 與 H 的倍數）。差分對兩條合為一個名稱，電源與地不列。門檻：`xtalk_length`（mm）、`xtalk_spacing`（H 的倍數）。只看同層；相鄰兩層都是訊號層時，標頭會提醒寬邊耦合沒有篩。
- **`impedance`：沿線阻抗剖面。** 每條訊號線逐段計算（差分對每 0.25 mm），依實際線寬、所在層，以及該處上下實際的銅：中間訊號層的局部鋪銅壓在線下時以它當該處的平面，平面有缺口時取更遠一層。差分對依實際間距算 Zdiff，算法與 `impedance` 工具相同。總覽列出差分對與單線的主 Z 範圍、偏離最多的一條及原因（換層、線寬、局部鋪銅、平面缺口）。門檻：`z_target`（Z0）、`z_diff_target`（Zdiff）、`z_tolerance`、`z_off_mm`。過孔、pad 與同層共面地沒有計入。

**變更：參考平面依鋪銅判定（`impedance`、`set_rules`、`crosstalk`、`audit impedance` 共用）**
- 以前取緊鄰的銅層當參考平面，兩層訊號層相鄰時，H 會偏小（阻抗算低、串擾漏篩）。現在某層的鋪銅佔板框 40% 以上才算平面；還沒鋪銅的層，Board Setup 標成 power / mixed，或整層沒有走線（待鋪的平面）也算。不看層名，也不只看層類型。
- 往上、往下各找最近的平面，中間跨過的訊號層銅厚會算進 H，輸出標「across In2.Cu」；內層只有一側有平面時當 embedded microstrip。`impedance` 的 note 會列出每層的覆蓋率。
- **影響：** 依舊版算出線寬的板子，如果有兩層訊號層相鄰，請重跑 `impedance` 或 `set_rules impedance`。

## beta.3
ROADMAP 階段二（版圖感知檢查）第一項。

**新功能：`audit` 的參考平面檢查（工具數不變，59 個）**
- **`plane`：跨分割、平面缺口。** 沿每條訊號線找上下相鄰銅層的鋪銅網路，量出走線從一個平面網路跨到另一個（分割）、經過灌銅的缺口，或超出平面邊緣的長度。
- **`return_via`：換層的回流過孔。** 訊號過孔換到參考平面不同的層時，量出連接兩個平面的同網路過孔（或通孔焊盤）最近多遠、過孔另一側（差分對以兩個過孔的中點為準）最近多遠、是否在 BGA 區內以及區內有幾個地孔；兩邊平面是不同網路（例如 +5V 對 GND）時，量兩網路之間最近的電容。
- **給 Agent 判斷：** 不帶門檻時只回總覽、不下判定；預設每段只有一行標頭，寫出最差的網路（約 200 token）。要逐行看用 `plane_limit`、`plane_nets`（網路萬用字元）、`pairs_only`（只看差分對，差分對合為一行）。門檻由 Agent 依網路萬用字元指定 mm：`return_via {"*PCIE*": 1.0, "*": 3}`、`plane_gap`、`two_sided`（要求兩側都有回流過孔）、`bga_return_via_mm`；完整名稱優先於萬用字元，越具體的萬用字元優先。判定依規則分組、最嚴的在前，通過的規則也有一行計數。skill 附上分級建議（嚴格 ≤1–1.5 mm、標準 ≤2 mm、寬鬆 ≤3 mm）。
- 以 cm5_minima、stickhub、pic_programmer、vme-wren、video 驗證，另跑過 jetson、coldfire 等板；vme-wren（12 層）全板 1.6 秒。

**修正**
- **`sch_add_part` 加到剛新增的圖紙：** 以前會誤報「the sheet's file is used more than once」，現在只計算實際顯示這個檔案的圖紙路徑。
- **`auto_place` 說明放不下的原因：** 以前只寫「no room for」，現在會比較零件面積和板框內可用面積（太小、太擠、或被規則 / 走線擋住），並列出任何旋轉都放不進板子的零件。
- **電路圖 PDF：** 說明點零件的欄位選單需要 Adobe Acrobat / Reader。

## beta.2
ROADMAP 階段一（交付閉環）的三項。

**新功能（工具共 59 個）**
- **`impedance`：控制阻抗線寬。** 依板子的疊層算出每個銅層的單端線寬（`z=50`）、差分線寬或間距（`z_diff=90`，指定 `gap` 或 `width`），也可以反算某個線寬的阻抗。外層當成微帶線（參考往內的下一層銅，含防焊層），內層當成帶狀線（參考上下兩層）；用的是 KiCad 自己的傳輸線計算（和 pcb_calculator 相同）。參考層還沒鋪銅時會提醒。先用 `board_setup stackup="JLC04161H-7628"` 套 JLCPCB 的阻抗疊層，例如 50 Ω 在 F.Cu 是 0.376 mm、內層 0.297 mm；下單前請用 JLCPCB 的阻抗計算器核對。
- **`set_rules` 依阻抗寫網路類別：** `{"RF": {"impedance": 50}}` 設線寬，`{"USB": {"diff_impedance": 90}}` 設差分寬度與間距（有給 `diff_pair_gap` 就算寬度，有給 `diff_pair_width` 就算間距，都沒給就用類別的 clearance 當間距）；`impedance_layer` 指定以哪一層計算（預設 F.Cu），回應會列出其他層需要的線寬。
- **`auto_place` 連接器伸出板邊：** 板邊規則（`{"J1": "left"}`）會把 USB、RJ45、DC 插座等連接器轉成開口朝外。封裝有「PCB Edge」線（KiCad 庫約四分之一的 USB / RJ / DC 封裝有）就把那條線放在板邊，沒有就依外形判斷開口、前緣齊板邊；`{"side": "left", "overhang": 1}` 讓前緣再伸出 1 mm，`"inside": true` 保持在板內。焊盤會超出板邊的伸出量不會套用；旋轉規則把開口轉離板邊會被拒絕。回應的 `edge:` 行說明每個連接器怎麼放、伸出多少、依據什麼。
- **立創零件的 3D 模型：** `lcsc_fetch`、`add_footprint lcsc=` 會一併取得 EasyEDA 的 3D 模型，轉成 VRML 存到 `<專案>/lcsc.3dshapes/<封裝>.wrl`，封裝直接引用，3D 檢視器和 `pcb render` 都看得到。位置、旋轉、高度照 EasyEDA 的擺法（以 USB-C、SOT-23、SOT-223 驗證引腳都落在焊盤上）。每個模型第一次多一個請求，之後讀快取；`model=false` 可以不取。

**修正**
- **`sync_pcb` 會說出丟掉的製造屬性：** DNP、不進 BOM / 座標檔這些屬性以電路圖為準，只設在板子上的會在同步時被蓋掉。回應現在會列出來，並附上保留它們的 `sch_set_fields` 呼叫；它的 undo 也不再回報有零件移動。

## beta.1
第一個 beta。

**新工具（共 58 個）**
- **`sch_export_pdf`：電路圖 PDF。** 所有圖紙依頁序合成一份 PDF，有圖框與標題欄，圖紙之間可以點擊跳頁；點零件會跳出欄位選單（Adobe Acrobat / Reader；瀏覽器內建的 PDF 檢視器不支援）。用的是記憶體裡的電路圖，未存檔的修改也會出現在 PDF 裡。預設存成 `<專案>/<電路圖名>.pdf`，可選黑白。
- **`sch_annotate`：重新編號。** 和編輯器的 Annotate 相同，用的是 KiCad 自己的編號程式。`R?` 會拿到第一個空號，`reset=true` 依位置全部重編。範圍可以是全部、一張圖紙（含子圖紙）或指定零件；可設排序方向、起始號、每頁 100 / 1000 一段，也可以先 `dry_run`。整個動作是一筆 `sch_undo`，桌面版也能按 Ctrl+Z。之後跑 `sync_pcb`，板子上的零件會依 UUID 原地改名，不會移動。

**修正**
- **`sch_undo` 撤銷編號：** KiCad 比較符號時不看編號，所以只改了編號的修改，`sch_undo` 會以為已經撤銷過。現在比較時也會看各圖紙上的編號。
- **`open_board` 拒絕時說明原因：** 有未存檔的修改時，訊息會附上 `board_diff` 的結果。如果只是 undo 回存檔的狀態，訊息會寫「the same as the saved file」，表示 `discard=true` 不會丟掉任何東西。
- **刪除零件不再留下空網路：** `delete_footprints`、undo 新增、redo 刪除時，如果某個網路上已經沒有其他東西，會一起移除，回應會列出這些網路；undo 會把它們放回。以前刪掉 sync 進來的 R22 之後，網路數會比原本多。
- **Windows：** alpha.13 修好了 Windows 上路徑使用反斜線造成的「document … not open」。

**說明文件：** 新增 [docs/GUIDE.md](https://github.com/Brandon-git-hub/KiCadD/blob/main/docs/GUIDE.md)，內容包括安裝、接上 Agent、skill、10.99 存檔格式，以及做得到 / 做不到的一覽表。

## alpha.13
**`open_board` 換專案**
- 以前開另一個專案的板子一定失敗（「project … is already open」），重新開同一塊板也不會從檔案重新載入。現在會先關掉目前的專案，再開新的板子；同一個資料夾有電路圖的話會一起打開，網路類別等規則也換成新專案的。Agent 的 undo 歷史從頭開始。
- 目前的板子有未存檔的修改時會拒絕，要先 `save_board`，或加 `discard=true` 放棄修改。新檔案打不開時，會把原本的板子從檔案重新打開。桌面版裡一樣不能用，要由使用者在 pcbnew 開檔。

**alpha.12 試用（stickhub）回報的修正**
- **undo / redo 會重新灌銅：** 以前 fanout、delete_tracks、route 做完會重灌鋪銅，undo 卻不會，走線還原後碰到的是另一個狀態灌出來的鋪銅。stickhub 上 fanout 再 undo 之後，完整 DRC 有 3 個 GND 對 +1V8 / +5V 的間距錯誤（`set_rules` 回報的「DRC errors 3 -> 3」就是這個）。現在 undo / redo 只要動到走線、鋪銅或板框，就會自動重灌，回應寫「all zones refilled」。
- **undo 不再對沒檢查的東西說「drc: clean」：** undo 後的 DRC 只檢查被移動的零件附近。沒有零件移動時（例如 `set_rules`、`delete_tracks` 的 undo），以前會顯示「drc: clean」，現在改寫「drc: not checked here (no part moved; run_drc checks the board)」。
- **`board_diff` 會列出零件上文字的變化：** 編號、值和其他欄位在零件上的位置、角度、顯示或隱藏、所在層，例如「C3: reference moved -0.79, +0.94 mm on the part」。以前 `silk_tidy` 移動過的編號在 diff 裡看不到。
- **旋轉零件再 undo，文字角度會回到原狀：** 文字有「保持正向」時，KiCad 旋轉零件會把文字轉正，反向轉回去並不會回到原本的角度。這個差異以前看不到，`board_diff` 會比較文字之後才發現。現在移動、旋轉和 auto_place 的 undo 會存下每個欄位和文字的位置與角度。
- **`audit` 和 `silk_tidy` 的絲印判斷一致：** `silk_tidy` 判斷「超出板框」時用的是文字外框，外框比字大（含行距），所以把 stickhub 的 C3、U2 誤判成出界；`audit` 則根本不檢查板框。現在兩邊都用實際筆劃判斷出界，`audit` 也會列出超出板框的絲印文字，同一個零件自己的文字互相重疊也算。絲印沒有問題時，`audit` 會寫「silk: clean」，不再整段省略。`silk_tidy` 每一筆移動都會附上原因，例如「(was off the board)」。

## alpha.12
**`audit` 加上板子的檢查**
- **電流：** `currents {"VCC": 1.5}`（安培）會逐層找出每個網路最細的走線，和 IPC-2221 對這個電流、這一層銅厚要求的線寬比較，並寫出最細那段在哪裡、大約能過多少電流。網路類別的線寬不夠時，附上修改的 `set_rules` 呼叫。溫升預設 10 °C，可用 `temp_rise` 調整。
- **電壓間距：** `voltages {"VPP": 13}`（伏特）會逐層量出這個網路到其他網路最近的銅（走線、過孔、焊盤、鋪銅），依兩者的電壓差和 IPC-2221B 表 6-1 的要求比較（外層用 B2 無塗層，內層用 B1）。`+12V`、`3V3` 這類網路名稱會自動讀出電壓，其他網路當作 0 V。要求不超過最小網路類別間距的組合交給 DRC。每對網路只列一行，每個網路最多列 15 個最差的。請先 `refill_zones`。
- **絲印：** 列出壓到焊盤的絲印文字、互相重疊的零件編號，以及壓到焊盤的絲印線條（依零件彙整）。
- **測試點：** 列出沒有測試點（`TP*` 或 TestPoint 封裝）的網路。
- 沒有電路圖或還沒有板子時，`audit` 只跑有的那一半。

**新工具 `silk_tidy`：整理絲印編號（共 56 個工具）**
- 壓到焊盤、壓到其他絲印文字、或超出板框的零件編號，會移到零件旁最近的空位（上下左右、四角，再一圈圈往外；大零件最後可放在零件裡面）。文字方向跟著零件，橫的零件用橫字、直的零件用直字。
- 只移動有問題的編號；`all=true` 會重新放全部指定的零件，`values=true` 連可見的值一起整理，`dry_run=true` 只列出會怎麼移。一次 undo 就能還原。
- 判斷「壓到」用的是實際筆劃，不是文字外框，所以排得很密但沒有真的重疊的編號不會被動到。`audit` 的絲印檢查也改成同樣的判斷。

**新工具 `board_diff`：和上次存檔比較**
- 列出記憶體中的板子和上次存檔（或 `file` 指定的另一個 `.kicad_pcb`，例如舊版本）差在哪裡：零件的新增、刪除、移動、旋轉、換面、改編號、值、封裝、欄位、DNP / BOM，以及哪些焊盤換了網路；網路的增減；各網路的走線段數、長度和過孔數；銅箔區；板框、層數和圖形。
- 零件依 UUID 配對；另一個檔案的 UUID 不同時，零件依編號、走線和圖形依位置配對。只讀不改。每一類預設列 20 行（`limit`）。鋪銅和網路類別不比較。

**`set_rules` 依電流設定線寬**
- `{"classes": {"Power": {"current": 2}}}` 會依板子外層銅厚和 IPC-2221 算出線寬，寫進這個網路類別；有內層時，備註會寫出內層需要多寬。

**alpha.11 試用回報的修正**
- **`sch_render frame=true` 一定出整頁：** 以前同時給了 `refs` 或 `nets` 時會放大到零件那一帶，子圖紙上看起來就像沒有圖框和標題欄。現在 `frame=true` 優先，零件和網路照樣標示，但不放大。
- **`sch_render` 指定的區域沒有內容時會說明：** `area` 裡沒有任何圖元時，回應會寫「nothing drawn in this area」，並附上頁面大小；區域整個在頁面外也會註明。
- **`board_setup` 的板厚：** 套用 JLCPCB 疊層後，第一行直接寫「1.586 mm thick (the stackup's layers added up; nominal 1.6 mm)」，不再只寫 1.59 mm。
- **`lcsc_match` 認得公制封裝名稱：** `1005`、`1608`、`2012`、`3216` 這類公制尺寸（例如 `R_1005_C`、`1608_C`）以前被當成「不是貼片封裝」，現在分別對到 0402、0603、0805、1206。單獨寫 `0603` 仍視為英制；公制的 0603（英制 0201）要寫成 `0603Metric`。
- **`fanout` 放不下過孔時的說明：** 改成寫出第一個嘗試的位置，並提示可以用 `set_rules` 改小過孔。
- **工具清單更新：** MCP 的 `serverInfo.version` 以前固定是 0.2.0，現在是發行版本加上工具清單的雜湊（例如 `0.1.0-alpha.12+t54.7d4c2e59`）。工具或參數有變，版本就不同，依版本快取工具清單的客戶端會重新抓。如果還是看到舊清單，請在客戶端重新連線這個 MCP server（Claude Code 是 `/mcp`，Claude Desktop 要重新啟動）。

## 試用建議：貼片板（stickhub）
alpha.11 的試用板 `pic_programmer` 全是插件零件，`lcsc_match` 和 `fanout` 只能用臨時加上去的零件驗證。這一版請用 `share\kicad\demos\stickhub`（USB hub，94 個零件，除了一顆以外都是貼片，已佈線，有 GND / +5V / +1V8 鋪銅）試以下流程，順序不拘。不需要存檔，最後 undo 回原狀即可。
1. **`lcsc_match`**：先 dry run。預期 31 組裡有 10 組電阻電容配到料號（0402 / 0603 / 0805，封裝名稱是公制的 `1005_C`、`1608_C`、`2012_C`），其餘是 TVS、連接器、IC、晶振和 Logo，各附原因。`apply=true` 寫入，`sch_undo` 一次還原。22uF 10V 那組配到的料號在索引裡沒有寫耐壓，請在 JLCPCB 上確認。
2. **`fanout`**：先 `delete_tracks nets=["GND"]` 拿掉 GND 的走線，再 `fanout nets=["GND"] dry_run=true`。預期 87 個焊盤中約 67 個可以打過孔接到另一面的 GND 鋪銅，其餘會寫「no room for a via」和位置。實際執行後跑 `run_drc`，再用 `undo` 退回兩步。
3. **`audit`**：試試 `currents {"+5V": 2}` 和 `voltages`，看板子那一半的結果（線寬、間距、絲印、測試點）。`+5V`、`+1V8` 這類網路會從名稱讀出電壓。
4. **`set_rules`** `classes {"Power": {"current": 2}}`，看算出的線寬；`undo`。
5. **`silk_tidy dry_run=true`**，然後實際執行，用 `board_render layers=["silk"]` 看結果；`undo`。
6. **`board_diff`**：每一步做完都可以叫一次，看它列出的變更是否和你做的一致；全部 undo 後應該是「no changes」。

這個流程在 Linux 上用 `client/smd_e2e.py` 自動跑過（離線，不查即時庫存）。

## alpha.11
**新功能：`sch_render` 電路圖出圖（共 54 個工具）**
- **出一張圖紙的 PNG 給 Agent 看：** 用 KiCad 自己的 plot（符號、導線、標籤、欄位），可以看出零件或文字重疊、導線交叉、標籤離開導線、整張圖好不好讀。上方和左邊有 mm 尺規，座標和 `sch_summary` 一致。
- **`refs`：** 框出並標示零件，圖會放大到它們那一帶，並自動切到第一顆零件所在的圖紙。
- **`nets`：** 把網路的導線、標籤和腳位畫成藍色，階層圖紙裡的也算。
- **其他參數：** `sheet` 指定圖紙（名稱或路徑），`area` 指定區域，`frame=true` 出整頁（含圖框和標題欄），`path` 另外存檔。
- **指定的零件或網路不在這張圖紙上時：** 回應會說它在哪一張。

**改名：`render_board` → `board_render`**
- 和 `board_summary` / `sch_summary` 一樣，PCB 的工具以 `board_` 開頭，電路圖的工具以 `sch_` 開頭，所以出圖工具改成 `board_render` / `sch_render` 一對。舊名稱不保留，呼叫時會回「unknown tool」。

**alpha.10 試用回報的修正**
- **認不得的參數改成報錯：** 以前打錯或猜錯的參數名稱會被忽略。例如 `zones create` 給了 `area`，結果建出一塊全板大小的銅箔區。現在所有工具遇到不認得的參數（包含 `create` 裡面的）都會回錯誤，並列出可用的參數。`zones create` 也新增了 `rect: [x0, y0, x1, y1]`。
- **`add_footprint like=` 複製出的零件不再連到電路圖：** 以前複製時連電路圖的連結也一起帶過去，`pcb_set_fields` 因此誤報「這顆來自電路圖」，`sync_pcb` 也可能把複製品當成原本那顆。現在複製品就是手動放的零件。
- **`add_footprint` 的 undo 會移除它新建的網路：** 沒有其他東西用到的網路才會移除，和 `sync_pcb` 的 undo 一樣。
- **`board_render layers=["silk"]` 不再畫銅：** 改成畫阻焊開窗（看得出焊盤位置）、絲印和板框。層名稱改用標準名稱，板子有自訂名稱時寫在括號裡，例如 `F.Cu (top_layer)`。
- **`lcsc_match` 的庫存寫清楚：** 分成「JLCPCB 組裝庫存（索引日期）」、「JLCPCB 現在能不能組裝」和「LCSC 零售庫存」三項。原本的「(121 in stock)」其實是符合條件的料號數量，現在寫成「first of 121 matching parts」。LCSC 零售缺貨但 JLCPCB 能組裝的基礎件，不再被跳過。
- **疊層板厚：** 套用 JLCPCB 疊層後，回應會說明板厚是 JLCPCB 表上各層的加總：4 層在 1.45 到 1.65 mm 之間，6 層在 1.52 到 1.59 mm 之間，標稱都是 1.6 mm。

## alpha.10
**新功能（4 個新工具，共 53 個）**
- **`export_fab` 先跑 DRC：** 鋪銅後跑完整 DRC，錯誤數（依類別）列在回應最前面。`strict=true` 時，只要 DRC 有錯、有重複編號或零件在板框外，就一個檔案都不寫並說明原因；`drc=false` 可以跳過 DRC。
- **`lcsc_match` 批次配對立創料號：** 電路圖裡還沒有 LCSC 編號的電阻、電容、電感、磁珠、LED（貼片封裝 0402、0603 等），同值同封裝的歸成一組，從本機料號索引裡選一顆（基礎件優先，再來是優選件，最後依庫存），並即時查一次今天的庫存，每組約 1 秒。先 dry run 列出結果，`apply=true` 才一次寫入（一次 `sch_undo` 就能還原）。`pick {"R1": "C25804"}` 可以為某一組指定別的料號，也可以補上沒配到的組。值裡可以寫規格，例如 `"100nF 50V X7R"`、`"10k 1%"`；LED 要在值裡寫顏色。配不到的會說明原因（插件封裝、沒有封裝、不是被動元件等）。
- **`render_board` 出圖給 Agent 看：** 用 KiCad 自己的 plot 畫出 PNG（銅、焊盤、鋪銅、絲印等），預設是正面全板。`refs` 會框出並標示零件，`nets` 用青色畫出網路；給了其中之一時，圖會放大到那一帶。也可用 `area` 指定區域，`back=true` 從背面看，`layers` 可選 `silk`、`fab`、`copper` 或指定層名。上方和左邊有 mm 尺規，飛線以白線顯示；`path` 可另外存檔。用來看絲印重疊、零件方向和擁擠程度。
- **`stitch_vias` 縫合過孔：** 依格點（預設 5 mm）在某個網路（預設 GND）的鋪銅裡打過孔，只放在兩層以上都有該網路銅的位置。過孔會避開焊盤、走線、孔、板邊、禁止區，也不放在零件的 courtyard 裡。格點放完後，還沒有過孔的銅島會各補一個。執行前後都會重新鋪銅，一次 undo 就能還原。在 pic_programmer 上（雙面 GND）打了 213 個，DRC 0 錯誤。
- **`teardrops` 淚滴：** 用 KiCad 自己的淚滴，加在過孔和插件焊盤上；`smd=true` 時也加在貼片焊盤上，`remove=true` 移除。之後移動零件或走線時會自動跟著更新，和在編輯器裡一樣。一次 undo 就能還原。
- **`board_setup stackup="JLC04161H-7628"`：** 套用 JLCPCB 的阻抗疊層：18 種 4 層、8 種 6 層，標稱 1.6 mm。每一層 prepreg / core 的厚度和介電常數都照官方頁面填入，`stackup="list"` 可列出名稱。介電常數取自 jlcpcb.com/impedance（2026-11-14）；JLCPCB 的下單頁寫的數值不同，計算控制阻抗的線寬前，請先用 JLCPCB 的阻抗計算器核對。

**alpha.9 試用回報的修正**
- **`zones` 的工具說明：** 說明現在先講怎麼新建銅箔區（附兩個例子），`create` 底下的每個參數也都列出來了。alpha.9 的說明只寫了列出和修改。
- **`pcb_set_fields` 可以改編號：** `{"R22": {"Reference": "R23"}}`。新編號不能和其他零件重複；板子上有兩顆同編號時，改的是手動放的那一顆。零件來自電路圖時會提醒：下次 `sync_pcb` 會把編號改回來，要保留就改電路圖。`sync_pcb` 的重複編號警告現在給的就是這個呼叫。
- **`board_outline` 當場提醒衝突：** 新固定孔的位置已經有孔時不再重複放（回應會說是哪一顆零件的孔）；孔壓到零件或穿過走線、挖槽切到走線、新板框把走線留在板外，都直接列在回應裡，不用等跑 DRC。挖槽上的零件也算進「不在板框內」。
- **`zones create` 處理重疊：** 新銅箔區落在另一個網路、較大的銅箔區裡面時（例如 GND 裡的一塊 +3V3），自動排在它上面一級。和另一個網路的銅箔區重疊、優先順序又相同時會警告，並附上調整優先順序的呼叫。
- **undo 後提醒重新鋪銅：** undo / redo 動到銅箔區、板框或層數時，回應會註明銅箔還是舊的，`unconnected` 要等 `refill_zones` 之後才準。
- **新網路的網路類別：** `add_footprint` 建立的新網路會立刻套用依名稱指定的網路類別。之前要重新載入板子才生效，這段期間 `route` 會用 Default 的線寬和間距，DRC 卻用指定的類別來檢查。

## alpha.9
**從空白專案開始的新板子（47 → 49 個工具）**
- **`board_outline`（新）：** 畫板框，可以是矩形、圓角矩形或圓形，原本的板框會被取代。`cutouts` 在板內挖槽或挖圓孔；`hole_inset=3.5` 在四個角各放一個 M3 固定孔（H1～H4，不進 BOM 和 CPL），`holes` 放在指定位置，也可以做成接 GND 的鍍銅孔。回應附尺寸、面積、還在板外的零件。可以 undo。
- **`board_setup`（新）：** 查看或設定層數（2、4、6…）、板厚、內外層銅厚。疊層會依 KiCad 預設的方式重新產生。要減少層數時，被移除的內層必須是空的。可以 undo。
- **`zones create`：** 新建銅箔區，例如 `{"net": "GND"}` 會依板框在 F.Cu 和 B.Cu 鋪 GND，或用 `layers: ["In1.Cu"]` 做內層的地。建好後自動鋪銅，可以 undo。
- **`set_rules preset`：** `jlcpcb_2layer`、`jlcpcb_4layer`、`jlcpcb_6layer`，一次把板子的最小線寬、間距、孔徑、環寬、銅到板邊距離、絲印字高設成 JLCPCB 不加價的標準製程，Default 網路類別也一起調到不低於這些值。數值依 JLCPCB 官方製程能力頁（2026-11 查閱），下單前請再核對。

**alpha.8 試用回報的修正**
- **`sync_pcb` 可以 undo：** 整次同步是一筆 Agent undo（新增、刪除、改值或欄位的零件、換網路的走線都會還原，同步新建、undo 後沒用到的網路也會移除），`redo` 可再做一次。
- **重複編號：** 板子上已經有一顆手動放的 R22（`add_footprint`，沒有連到電路圖），電路圖又加了 R22 時，`sync_pcb`（含 dry run）會先警告「會再加一顆 R22」。`run_drc` 和 `export_fab` 也會提醒同一個編號用在多顆零件上。
- **`export_fab` 提醒板外的零件：** 不在板框內、但仍會寫進 BOM 和 CPL 的零件，列在最前面。
- **`add_footprint lcsc=`：** 被動元件的 Value 改用規格值（`10k`），和符號端一致，不再是料號。
- **從焊盤內任一點出線：** `route from=[x, y]` 指在焊盤內、不在中心的點時，從那一點出線（兩個焊盤很近時，例如焊接跳線）。焊盤旁太擠佈不出去時，會提示改用較細的線寬或焊盤內的出線點。
- **終點在另一層的備案：** `route` 不給終點、或 `route_short` 時，最近的目標（例如另一層的走線）佈不到，會改試同一組已接上的焊盤和過孔（由近到遠）。
- **回應更清楚：** 接到走線或過孔時附上座標（`track VCC (B.Cu) @145.1,97.47`）；換層的線依序列出各層（`routed on F.Cu -> B.Cu`）；`fanout` 沒有銅箔區的網路合併成一行（`no copper zone of VCC ...; skipped R22.1, JP1.1`）。

## alpha.8
**佈線（44 → 47 個工具）**：代替手動重複的部分，不是全板自動佈線。走線的畫法和 KiCad 的互動式佈線器相同（用 KiCad 自己的推擠佈線器，繞開障礙、不推動既有走線，線寬和過孔依網路類別，遵守間距、禁止佈線區、板邊距離）；要接哪裡、在哪裡換層由 Agent 或你決定。每次呼叫是一筆 undo，你也可以在編輯器裡按 Ctrl+Z。
- **`route`**：連一條線。`from="U1.5"` 不給 `to` 時接最近的未佈線連線，或 `to="C3.1"` / 座標；`waypoints` 指定經過點，`[x, y, "B.Cu"]` 在該點打過孔換層，`via: [x, y]` 是只換一次層的簡寫。回應附長度與直線距離的比值、線段數、過孔數、最窄的間距（和什麼）；佈不通時說明走到哪裡、被哪條線或哪個焊盤擋住。
- **`route_short`**：把指定零件或網路的未佈線連線由短到長逐條佈（短的最不容易擋到別人），`max_length` 只佈短的，`dry_run` 先看哪些會失敗。整次呼叫一筆 undo。
- **`fanout`**：把 SMD 焊盤用短線加過孔接到另一層同網路的銅箔區（內層的地，或雙層板背面的地）。通孔焊盤、已經接上的焊盤直接跳過；目標層沒有這個網路的銅箔區時只警告，不打空接的過孔；過孔一定落在鋪好的銅裡；完成後自動重新鋪銅。
- 孔對孔距離、銅碰到挖孔這兩項佈線器本身不管，另外檢查，違反的那條不會畫上。

**alpha.7 試用回報的修正**
- **立創被動元件的腳位：** EasyEDA 常把電阻、電容的腳標成 input，現在一律改成 passive（已經存進專案 LCSC 庫的舊符號要加 `refresh=true` 重抓一次）。Value 改用規格值（`10k`、`100nF`），不再是料號。
- **`get_rules` 的網路數：** 新增的網路類別只設了部分數值時，Default 的網路數沒有扣掉，加總會比總數多。
- **`sync_pcb dry_run`：** warning 排在最前面、不會被截掉；不再每顆零件都列「Update X fields」（那是 KiCadD 自己清除舊 LCSC 編號造成的）；dry run 寫「board has N footprints (unchanged: dry run)」；`detail=true` 列出全部。
- **`add_footprint`：** 第一行就是新零件的編號（`C11 added @..., from copy of C10`），`batch` 裡也看得到。
- **層名稱：** 一律用 KiCad 的標準名稱（`F.Cu`、`B.Cu`），不再用板子自訂的名稱（例如 `top_layer`）。
- **`export_fab`：** 備註也列出被排除的 DNP 零件；`sch_set_fields` / `pcb_set_fields` 的說明註明找不到的編號會列出、其他零件照改。

## alpha.7
**新工具（36 → 44 個）**
- **電路圖的 Agent undo / redo**：`sch_undo` / `sch_redo` 撤銷 Agent 自己最近的電路圖修改（保留 50 步）；你之後改過的東西不動，你已經按 Ctrl+Z 撤銷的會直接說明。
- **改欄位**：`sch_set_fields`（電路圖：值、封裝、LCSC、自訂欄位、DNP、不列入 BOM 等，可一次多顆）、`pcb_set_fields`（板子上的封裝欄位與屬性）。`sch_part` 會列出自訂欄位與屬性。
- **設計規則**：`get_rules` / `set_rules`（網路類別的線寬、間距、過孔、差分對；依網路名稱指派類別；板子的最小值）。改完自動跑 DRC 回報錯誤數的變化，可 undo，存檔時寫進專案檔。
- **銅箔區**：`zones` 列出或修改銅箔區的間距、最小寬度、優先順序、焊盤連接方式（實心 / 散熱焊盤），改完自動重新鋪銅，可 undo。
- **批次**：`batch` 一次呼叫依序跑多個工具（可重複、遇錯停止），每步只回一行。

**精簡輸出**：`undo` / `redo` / `move_footprints` / `add_footprint` / `delete_*` 超過 8 顆零件時只列前 5 顆，局部 DRC 超過 10 筆時附分類統計；`auto_place` 只列前 15 個零件編號。`detail=true` 列出全部。

**建議的使用方式（skill）**：release 附上 `kicadd-skill.zip`（zip 裡也有 `share\kicadd\skills\kicadd`），教 Agent 怎麼搭配這些工具，安裝方式見下方「接上 Agent」。

**修正**
- **新做的封裝馬上能用：** `lib_create_footprint` 或 `lib_register` 加進來的封裝庫，`add_footprint` 之前要等一陣子才找得到，現在立即可用。
- **CPL 與 BOM 一致：** 「不列入 BOM」的零件（例如固定孔）不再出現在 CPL，上傳 JLCPCB 時兩份檔案對得上。
- **刪除導線：** `sch_delete wires=[[x, y]]` 刪掉經過那一點的導線；`dangling=true` 清掉所有一端懸空的線。`sch_disconnect` 會刪整條線，不再留下懸空的一段。
- **封裝檢查：** `lib_create_symbol` / `sch_add_part` 指定的封裝不存在時會提醒。
- **其他：** 立創被動元件的腳位改為 passive；`sync_pcb` dry run 不再以錯誤回傳、報告過長時註明省略幾行；「編輯器忙碌中」會說明原因；`save_board` / `sch_save` 的說明註明會升級檔案格式。

## alpha.6
- **反覆擺件 / undo 時記憶體一直增加：** 編輯器的 Ctrl+Z 歷史每一步都存一份改到的零件，而 KiCad 的復原步數上限設定（`max_undo_items`）因為一個上游的 bug 從來沒有生效，歷史會無限增加。已修正，預設保留 100 步（`%APPDATA%\kicad\10.99\pcbnew.json` 的 `system.max_undo_items`：0 = 100 步，負數 = 不限）。
- **`run_drc`：** 用 `types` / `refs` 篩選時，另外列出符合篩選的數量（上面的類別統計是全板的）。
- **`audit`：** 固定孔、光學定位點、測試點不再算成連接器（`pic_programmer` 從 10 個變成 4 個）。

## alpha.5
**修正**
- **桌面版當掉：** Agent 新增零件 → Agent `undo` → 你在編輯器按 Ctrl+Z，編輯器會當掉（Agent 的 undo 刪掉了編輯器復原紀錄還在用的零件）。已修正。
- **BOM 用錯立創編號：** 從立創抓的封裝存進專案庫時帶著零件編號，另一顆用同一封裝的零件（例如 1k 電阻用了 10k 抓來的 `R0603`）會以錯的編號進 BOM。現在庫裡的封裝不帶編號，`sync_pcb` 也會清掉舊庫留下的編號。
- **`auto_place` 比原本差就不套用：** 板上零件都已擺好時，結果不比目前好就不移動（`force=true` 仍可套用），並提醒擺完要先 `refill_zones` 再 `run_drc`。
- **你在編輯器 Ctrl+Z 撤銷 Agent 的修改後，Agent 的 `undo`** 只回一行「已在編輯器裡撤銷」，不再逐一列出零件。
- **ERC / DRC 不再對 KiCad 官方庫逐一警告**（本版沒附那些庫）：`pic_programmer` 的 ERC 從 64 個警告剩 3 個真的問題。

**新工具（26 → 36 個）**
- **電路圖**：`sch_move`（移動 / 旋轉零件，連線跟著走）、`sch_wire`（畫導線，自動加 junction）、電源符號（`sch_connect power: ["GND", "+3V3"]` 或 `sch_add_part lib_id="power:GND"`，不需要電源庫）、`run_erc`（未存檔的修改也查）。
- **審查**：`audit`：去耦電容（在板上量到 IC 腳的距離）、電源來源、對外連接器的 ESD 保護、只有一個腳位的網路。
- **製造**：`export_fab`：Gerber、鑽孔、上傳用 zip、JLCPCB 格式的 BOM 與 CPL，直接用編輯器裡的板子（未存檔也行）。
- **依規格找立創零件**：`lcsc_search`，例如 `value "100nF", package "0402", dielectric "X5R", voltage_min 16`。資料來自 jlcparts 每日更新的 JLCPCB 型錄（有庫存的約 55 萬筆），第一次使用時下載約 45 MB、每週更新；前幾筆會再即時查 LCSC 庫存。
- **PCB**：`delete_tracks`（刪全部 / 某網路 / 某區域 / 某零件的走線，可 undo）。
- **元件庫**：`lib_create_symbol`（依腳位清單產生方框符號）、`lib_create_footprint`（chip、SOT-23、SOIC/SO、QFN、QFP、排針）、`lib_register`（把磁碟上現有的庫加進專案）。

## alpha.4
- **擺件時編輯器不再卡住：** `auto_place` 改在背景執行緒運算，編輯器可以照常平移、縮放、查看。運算期間 Agent 的其他修改會等擺件完成後才套用；你在運算期間自己改了板子，擺件結果會被捨棄（不會蓋掉你的修改），結果會註明。
- **在已佈線的板子上擺件：** 走線與過孔依實際形狀（含圓弧）和各自網路類別的間距當障礙，逐個焊盤檢查，不再用整個封裝外框，能放下的零件變多。真的放不下的零件留在原位，其他零件會避開它。實測已佈線的 `pic_programmer`：線長 1753 → 1653 mm，鋪銅後 DRC 從 563 個錯誤只剩 122 個未連線（走線需要重拉）。

## alpha.3 修正（alpha.2 試用回報）
- **`auto_place` 讓編輯器「沒有回應」：** 改善線長的階段現在有時間上限（`time_limit`，預設 10 秒，`-1` 不限），時間到就停，擺放結果仍然合法，結果會註明。零件已經在板上時，重複的起點會提早結束；收斂後也不再多跑。實測已佈線的 `pic_programmer`（`all`）：16 核 14.9 → 9.5 秒，4 核在 10 秒停止，線長相同。
- **DRC 的 `lib_footprint_issues` 警告雜訊：** 本版沒有 KiCad 官方庫，來自官方庫的封裝不再逐一警告。`pic_programmer` 從 63 個警告變成 0 個。專案自己的庫仍會比對，和庫不一致時照樣回報。
- **`sch_netlist`：** 多單元零件的共用腳只列一次；`#` 開頭的虛擬符號不列出；標了不接（X）的腳另外列在 `no-connect` 一行。

## alpha 時期 release 說明的固定段落（已過時，僅存檔）

> 以下是 alpha 時期每份 release 說明附的固定段落，原樣保留。工具數量、內附 ngspice 等已經改變，現行說明以 [docs/GUIDE.md](docs/GUIDE.md) 為準。

### 安裝 / 執行
1. 下載 `kicadd-windows-x64.zip`，解壓到任意資料夾（免安裝）。
2. 執行 `bin\kicad.exe`（專案管理器）。Agent 協同請從專案管理器開專案，再開電路圖編輯器（Ctrl+E）與 PCB 編輯器（Ctrl+P）：兩個編輯器在同一個行程、同一個 API 伺服器上。
3. 執行檔未簽章，Windows SmartScreen 會警告：「其他資訊 → 仍要執行」。

### 接上 Agent（MCP）
編輯器開著時，`bin\kicadd-mcp.exe` 會自己找到它的 API socket，不需要任何設定。

Claude Desktop（`%APPDATA%\Claude\claude_desktop_config.json`）或 Cursor（`mcp.json`）：
```json
{ "mcpServers": { "kicadd": { "command": "C:\\KiCadD\\bin\\kicadd-mcp.exe", "args": ["--stdio"] } } }
```
Claude Code：`claude mcp add kicadd -- C:\KiCadD\bin\kicadd-mcp.exe --stdio`（路徑換成你解壓的位置）。

### 建議的使用方式（skill）
58 個工具怎麼搭配使用（先查再改、新板設定、審查 / 擺件 / 佈線 / 找料 / 出廠流程、undo、批次、常見陷阱）寫成一份 skill，讓 Agent 照著做：
- **Claude Code**：把 `share\kicadd\skills\kicadd` 整個資料夾複製到 `%USERPROFILE%\.claude\skills\`（所有專案）或專案的 `.claude\skills\`。
- **Claude Desktop**：在設定的 Skills 頁面上傳另外附的 `kicadd-skill.zip`。
- **其他 Agent（Cursor 等）**：把 `SKILL.md` 的內容放進它的規則檔或系統提示。

### Agent 能做的事（58 個 MCP 工具）
- **電路圖**：`sch_add_part`（符號庫、立創編號或電源符號）、`sch_connect` / `sch_disconnect`（網路名稱連接）、`sch_move`、`sch_wire`、`sch_netlist`、`sch_delete`（零件、導線、懸空線）、`sch_set_fields`、`run_erc`、`sch_render`（PNG 圖）、`sch_export_pdf`（全部圖紙一份 PDF）、`sch_annotate`（重新編號）、`sch_save`、Agent 自己的 `sch_undo` / `sch_redo`；**階層圖紙** `sch_add_sheet`，`ports` 產生圖紙腳位，父圖紙上用 `圖紙名.腳位名` 連接。
- **立創零件**：`lcsc_fetch` / `sch_add_part lcsc=` 依編號抓封裝與符號，存進專案的 LCSC 庫；回報庫存、價格、基礎件 / 擴展件。編輯器裡也有 Place → Add LCSC Part / Symbol。
- **電路圖 → PCB**：`sync_pcb`（開著電路圖編輯器時直接讀編輯器內容，不會寫入你的電路圖檔）。
- **自動擺件** `auto_place`：依連線擺放、去耦電容靠 IC 腳；選用功能：模組分群（`groups` 或 Block 欄位）、去耦電容放背面（`back_decaps`）、擺件規則（`rules`：板邊、區域、角度、距離上限）。
- **PCB 編輯**：查詢、移動、翻面、新增 / 刪除封裝、改欄位（`pcb_set_fields`）、刪除走線、DRC、鋪銅、存檔、Agent 自己的 undo / redo。
- **佈線**：`route`（一條線，可指定經過點與換層位置）、`route_short`（短連線由短到長）、`fanout`（SMD 焊盤打過孔接到另一層的銅箔區）、`stitch_vias`（縫合過孔）、`teardrops`（淚滴）。不是全板自動佈線。
- **新板設定**：`board_outline`（板框、挖槽、固定孔）、`board_setup`（層數、板厚、銅厚、疊層，或 JLCPCB 的阻抗疊層）、`set_rules preset`（JLCPCB 製程預設）、`zones create`（新建銅箔區）。
- **設計規則與銅箔區**：`get_rules` / `set_rules`（網路類別、指派、板子最小值）、`zones`（間距、優先順序、焊盤連接）。
- **批次**：`batch` 一次跑多個工具。
- **審查與製造**：`audit`（電路圖與板子：去耦、電源、ESD、電流對線寬、電壓對間距、絲印、測試點）、`board_diff`（和上次存檔比較）、`silk_tidy`（整理絲印編號）、`board_render`（PNG 圖）、`export_fab`（先跑 DRC，再輸出 Gerber / 鑽孔 / BOM / CPL）；依規格找料 `lcsc_search`、批次配料號 `lcsc_match`；自建符號與封裝 `lib_create_symbol` / `lib_create_footprint`。
- **與你協同**：Agent 的修改就是編輯器的提交，你按 Ctrl+Z 就能撤銷；你在互動工具中（走線、畫線、對話框）時，Agent 的修改會被擋下，不會干擾你。走線由你來做。
- **怎麼分工最有效**（試用心得）：了解設計、審查、擺件、局部修改用 Agent；大量欄位修改可以用 `sch_set_fields` / `batch`，或在 KiCad 關閉時直接改檔再用 `kicad-cli` 驗證；DRC / ERC / 匯出等批次工作用 `kicad-cli` 或腳本。

### 這一版拿掉了什麼
| 拿掉 | 影響 |
|---|---|
| OpenCASCADE | 不能匯出 STEP / GLB / STL / U3D；3D 模型只讀 VRML（`.wrl`） |
| ngspice | 電路圖沒有模擬器（SPICE 模型欄位與 SPICE netlist 匯出仍保留） |
| Python | 沒有 Python 外掛，也沒有「External Plugins」選單 |
| 首次啟動精靈、更新檢查、外掛與內容管理器（PCM） | 第一次啟動直接進入；不連 KiCad 的伺服器 |

其餘的電路圖、PCB、推擠走線、差分對、等長、DRC、Gerber 匯出等都是 KiCad 原本的功能。

### 注意
- **沒有附 KiCad 官方元件庫。** 零件請用立創編號（Agent 或 Place → Add LCSC Part），或用你專案自己的庫。
- **想先隨便開個板子試：** `share\kicad\demos\` 裡有 KiCad 的範例專案（例如 `pic_programmer`），封裝已內嵌在板子裡。
- 立創資料來自 JLCEDA / EasyEDA 官方庫，使用條款以其網站為準；本版不附任何轉換好的零件。
- 設定檔位置與 KiCad nightly 相同（`%APPDATA%\kicad\10.99`），不影響已安裝的正式版 KiCad 9。
- 尚未支援：全板自動佈線、差分對 / 等長的自動佈線、PCB / 組裝報價、立創零件的 3D 模型、同一圖紙檔重複使用、連接器伸出板邊的擺放。
- 問題回報：Help → Report Bug（開 GitHub issue）。

### CI 驗證（smoke test）
`kicad-cli` 啟動、`pic_programmer` DRC、`rectifier` 匯出 SPICE netlist、API server 經 `kicadd-mcp --stdio` 回應 `board_summary`。
