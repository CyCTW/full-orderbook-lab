# HKEX OMD-C Securities FullTick（SF）硬體解行情規劃

> 狀態：規劃草案（2026-12-03）。協定細節依 **OMD-C Binary Interface Specifications v1.47** 與
> **OMD-C Developer's Guide v1.15**（HKEX 官網公開文件）；標 **〔待確認〕** 的項目需要真實錄檔或 HKEX 回覆才能定案。
> 本文的效能數字都是**設計目標**，不是量測結果。

## 0. 摘要

- **做什麼**：在 FPGA 上收 OMD-C SF 的 A/B 兩線 multicast，做訊息層級的線路仲裁、解析 Add/Modify/Delete Order，
  在硬體內維護**每檔證券的價位簿（MBP）與委託查詢表**，直接輸出前 5／10 檔快照給策略（PCIe DMA 或板上邏輯）；
  完整 L3（排隊順序）由主機軟體用硬體送出的正規化事件流維護。
- **為什麼這樣切**：
  1. SF 的 `OrderBookPosition` 對證券**一律為 0**，排隊位置要自己推，硬體做 FIFO 鏈結成本高、收益低；
  2. 本 repo 結果 10 顯示「拿掉佇列只差 2–13%，真正的收益在委託內嵌查詢表＋一次隨機存取」，正好是硬體擅長的形式；
  3. 結果 8／9 的 view-first（前 K 檔快取＋立即補位、從不發出不完整的五檔）可以直接變成硬體架構：
     **前 K 檔放晶片內、完整價位梯放外部記憶體**，關鍵路徑只碰晶片內資料。
- **港股特有的簡化**：價格是 Int32（3 位小數），價位依 Spread Table 分段，整個價格範圍只有約一萬個 tick
  （以舊版 Part A 估算），所以每檔證券可以用**完全 tick 索引、不需視窗與 overflow 的價位梯**；SecurityCode 是 1–99999，
  可直接用 17-bit 位址查表，不需 hash。
- **吞吐不是瓶頸**：10GbE 下最短訊息（Delete，20 B）的理論上限約 6,250 萬則/秒，管線每拍處理一則、時脈 ≥250 MHz 即有餘裕。
  設計重點在**延遲**與**同一委託／同一證券連續事件的資料相依（hazard）**。
- **開發路徑**：先在本 repo 補 OMD-C C++ decoder 與「位元精確的硬體模型」當 golden model，再寫 RTL；
  每一階段都用差分測試比對輸出序列（沿用 `tests/test_view.cpp` 的「發佈序列必須完全相同」標準）。

## 1. 目標、範圍與預設假設

### 1.1 目標

| 項目 | 目標 |
|---|---|
| 輸入 | OMD-C SF 即時頻道（A/B 線）、對應的 Refresh 頻道、DR 頻道；可選：零股（odd lot）免費附送頻道 |
| 輸出 1 | 每檔訂閱證券的前 N 檔（N = 5 或 10）買賣價、總量、筆數；前 N 檔有變化才發佈 |
| 輸出 2 | 正規化事件流（每則 Add/Modify/Delete/Trade…一筆固定寬度記錄），給主機做 L3、錄檔、稽核 |
| 輸出 3 | 成交（Trade 50 / Trade Cancel 51）、證券狀態、交易時段、gap/stale 狀態 |
| 延遲目標 | 訊息最後一個 byte 進入 MAC 之後 → 晶片內快照就緒：**≤ 50 ns**（約 16 拍 @ 322 MHz）〔目標，待實測〕 |
| 正確性 | 輸出的前 N 檔序列與軟體參考模型逐則完全相同；任何無法保證正確的狀態都必須標記 stale，不可靜默輸出錯誤資料 |

### 1.2 非目標（第一版不做）

- 硬體內維護完整排隊順序（L3 queue）——交給軟體，第 6 階段再評估。
- 硬體內解析參考資料頻道（Security Definition 等，訊息大、低頻）——由軟體解析後下載到硬體表格。
- 硬體內 TCP（Retransmission Server）——由軟體負責，硬體提供「注入」路徑重播補回的封包。
- 下單／tick-to-trade——保留介面（板上 AXI-Stream 輸出），不在本計畫內。

### 1.3 需要使用者確認的假設（目前採用的預設值）

| # | 問題 | 預設 |
|---|---|---|
| A1 | 目標板卡 | 有 URAM 的 AMD UltraScale+ 等級 FPGA NIC，附 HBM 或 DDR4（見 §5.4） |
| A2 | 要維護多少檔證券 | 硬體 slot 4,096 檔（可涵蓋主板活躍證券＋部分權證/牛熊證）；其餘證券只轉送事件不建簿 |
| A3 | 輸出給誰 | 主機策略程式（PCIe DMA）；板上策略介面保留 |
| A4 | 是否另有 SP 行情 | 若有，用 SP 的 Aggregate Order Book Update (53) 做線上交叉驗證（§7.5） |
| A5 | 能否取得 HKEX 測試環境錄檔 | 第 0 階段必須取得；沒有的話以合成資料＋ITCH 爆量形狀轉 OMD-C 格式代替（§7.2） |

## 2. 影響硬體設計的協定重點

以下都已對照 v1.47 原文；「影響」欄是對硬體的設計結論。

| 協定事實（出處） | 影響 |
|---|---|
| 封包標頭 16 B：`PktSize u16, MsgCount u8, Filler, SeqNum u32, SendTime u64`（§3.3）；全部 little-endian（§3.1） | 標頭固定，位在 UDP payload 起點；可在 header 到齊後 1–2 拍內完成仲裁判斷 |
| 封包最大 1500 B（含網路標頭），訊息不跨封包、彼此緊接沒有 padding（§3.2） | 訊息起點不對齊匯流排寬度 → 需要 byte 重新對齊器；每封包最多約 70 則（1442/20） |
| 每則訊息開頭 `MsgSize u16, MsgType u16`（Table 1） | 未知類型用 MsgSize 跳過（向前相容）；依類型檢查最小長度 |
| Heartbeat：`MsgCount = 0`，**SeqNum = 該頻道上一則訊息的序號**（§3.4.1），無活動時約每 2 秒一次（§2.2.2） | 安靜期間也能偵測 gap：heartbeat SeqNum ≥ 下一個預期序號 → 漏了尾巴 |
| Sequence Reset (100)：開盤前第一則、序號 1、`NewSeqNo` 永遠為 1；收到要清除該頻道所有證券的快取並走 refresh（§3.4.2） | 每頻道狀態機需要「清頻道」動作；要知道每檔證券屬於哪個頻道 |
| DR Signal (105) 在專用頻道：`DRStatus=1` 清除全部、`=2` 從 refresh 重建（§3.4.3） | 全域清除＋全部頻道進入重建 |
| A/B 兩線**序號與訊息順序相同，但封包切法可以不同**（例：A 是 SN 10/MC 3，B 是 SN 9/MC 4），必須以**訊息**為單位仲裁、先到先處理（§4.2；Dev Guide §5.2.2） | 仲裁要支援「封包部分重疊」：跳過前 `E − SN` 則；不可假設 A 比 B 快 |
| 元件 failover 時只影響單線；恢復後該線可能來自備援站，**兩線時間差變大**（Dev Guide §10.7） | gap 宣告前的等待時間（hold time）要可設定 |
| Add Order (30)：`SecurityCode u32, OrderId u64, Price i32(3 位小數), Quantity u32, Side u16(0 Bid/1 Offer), OrderType char('1' Market/'2' Limit), Filler, OrderBookPosition i32`，32 B | 正規化事件的主要來源 |
| **證券的 `OrderBookPosition` 一律為 0**（§3.9.1、§3.9.2） | 交易所不給排隊位置；硬體不做 FIFO，L3 排隊由軟體依到達順序推 |
| Modify Order (31)：**只能改數量**；帶 Side，28 B | 不需處理改價；價位不變，只更新總量（數量增加是否失去優先權只影響 L3，見 §9） |
| Delete Order (32)：`SecurityCode, OrderId, Side`，20 B；**不帶價格與數量** | 一定要有 OrderId → (價格, 數量) 查詢表 |
| **OrderId 只在單一證券內唯一**、不連續（§3.9.1） | 查詢表的 key = (SecurityCode, OrderId)，81 bits |
| Market order 的 Price 永遠為 0（Dev Guide §9） | 價格 0 不可進 tick 梯；另設 market-order 桶 |
| Trade (50)：`SecurityCode, TradeID, Price, Quantity, TrdType, TradeTime`，**不帶 OrderId** | 成交不直接改簿；簿的變化以 Modify/Delete 送出〔待用錄檔確認無例外〕；Trade 只轉送 |
| **競價時段（POS、CAS）不提供完整訂單簿**（§3.9） | 進出競價時簿的行為要用錄檔確認〔待確認〕；硬體需輸出時段狀態與「簿有效」旗標 |
| 每檔證券有 board lot 簿與 odd lot 簿（§5）；零股訊息 33/34 走免費附送頻道，Delete Odd Lot 帶 BrokerID | 零股簿要與整股簿分開（key 加 1 bit 或分表） |
| SecurityCode 1–99999（§3.7.2） | 17-bit 直接定址的證券表 |
| Security Definition：`SpreadTableCode`（01 Part A、03 Part B、04 Inline Warrant、05 Part D、06 Part E）、`LotSize` 等 | 價格 → tick 索引用分段表，依 SpreadTableCode 選表；表內容由軟體依交易所規則第二附表載入 |
| Aggregate Order Book Update (53) 的 `AggregateQuantity` 是 8 B（SS/SP） | 價位總量用 ≥ 48 bits（低價股單一價位可超過 2³² 股） |
| Trading Session Status (20) 可能在另一個頻道、與訂單資料不同步（§2.4、§3.8.1） | 不能用時段訊息當作簿事件的同步點 |
| RTS：只保留每頻道最後 **50,000** 則、單次最多 **10,000** 則、**全部頻道合計每天 1,000 次**請求、同時只能一個 session（§4.3） | 補洞策略要節省請求；大洞直接走 refresh |
| Refresh：每個即時頻道有對應 refresh 頻道，定期送整個市場狀態（含所有非空簿的 Add Order），以 Refresh Complete (203) 的 `LastSeqNum` 對齊；refresh 頻道**不能重傳**（§4.4） | 硬體可以直接吃 refresh 頻道（同一格式）；重建期間即時封包要先緩衝 |

## 3. 系統架構

```
            Line A ─┐                                                    ┌─► 前 N 檔快照 ─► PCIe DMA ring（主機策略）
  10GbE MAC/PCS ×2  │  ┌──────────┐  ┌────────────┐  ┌──────────────┐   │                └► 板上 AXIS（保留）
            Line B ─┼─►│ Eth/IP/  │─►│ OMD 封包標頭 │─►│ A/B 訊息層級 │   │
 Refresh/DR 頻道 ───┘  │ UDP 解析 │  │ + 頻道對應   │  │ 仲裁＋hold   │   │
 主機注入（RTS 補洞）──►│ 頻道過濾 │  └────────────┘  └──────┬───────┘   │
                      └──────────┘                         ▼           │
                                         ┌───────────────────────────┐ │
                                         │ 訊息切割＋byte 重新對齊      │ │
                                         │（每拍一則，對齊到 bit 0）    │ │
                                         └─────────────┬─────────────┘ │
                                                       ▼               │
                                         ┌───────────────────────────┐ │
                                         │ 訊息解碼 → 正規化事件         │─┼─► 正規化事件流 ─► DMA（L3／錄檔）
                                         └─────────────┬─────────────┘ │
                                                       ▼               │
                     ┌──────────────────┐  ┌───────────────────────┐   │
                     │ 證券表 (17-bit)   │◄─┤ 價格→tick 換算         │   │
                     │ slot/spread/訂閱  │  │ （分段表，依 spread code）│   │
                     └──────────────────┘  └───────────┬───────────┘   │
                                                       ▼               │
                                         ┌───────────────────────────┐ │
                                         │ 委託表（URAM，bucketed hash） │ │
                                         │ key=(sec, odd, OrderId)    │ │
                                         └─────────────┬─────────────┘ │
                                                       ▼               │
          ┌───────────────────────┐      ┌───────────────────────────┐ │
          │ 完整價位梯（HBM/DDR）    │◄────►│ 價位簿引擎                 │─┘
          │ tick 索引、寫穿、背景補位 │      │ 前 K 檔快取（URAM）＋熱 context │
          └───────────────────────┘      └───────────────────────────┘
                     ▲
  控制面（PCIe AXI-Lite）：頻道表、證券表、spread 表、hold time、計數器、狀態機控制
```

### 3.1 硬體／軟體分工

| 硬體（FPGA） | 主機軟體 |
|---|---|
| MAC → UDP、頻道過濾、A/B 仲裁、gap 偵測 | 解析參考資料頻道（Security Definition 等），下載證券表與 spread 表 |
| 訊息解碼、正規化事件 | RTS TCP client：補洞請求、把補回的封包經注入路徑送回硬體 |
| 委託表、價位簿、前 N 檔快照發佈 | Refresh 協調（或交給硬體自動模式，§6.3）、監控、告警 |
| 即時封包緩衝（gap/refresh 期間） | 由正規化事件流維護 L3（重用本 repo 的 `L3Book`） |
| 硬體時間戳（每封包 SFD） | 錄檔（原始封包鏡像）、延遲分析 |

## 4. 模組設計

### 4.1 MAC / PCS

- 10GBASE-R，選低延遲收發器模式與 cut-through MAC；32-bit @ 322.266 MHz 或 64-bit @ 161 MHz。
  建議 **32-bit @ 322 MHz 的資料路徑**直接延伸到訊息切割之前，降低每拍處理的 byte 數與重新對齊的 mux 寬度。
- 每個埠在 SFD 打硬體時間戳（PTP 同步的計數器），隨封包一路帶到輸出。
- **FCS 策略（重要決策）**：FCS 在 frame 尾端，1,500 B 的封包要約 1.2 µs 後才知道對錯。
  - 方案 A：等 FCS 通過才提交——每封包第一則最多多 1.2 µs，不可接受。
  - **方案 B（建議）**：投機提交；FCS 或 IPv4 header checksum 錯誤時，該頻道立即標記 stale、進入恢復（§6）。
    共置機房光纖的 FCS 錯誤極少，代價是罕見事件時多一次 refresh。計數器必須上報。
  - 方案 C：先發佈、FCS 通過才提交到簿——需要撤銷機制，複雜度高，不建議。

### 4.2 Eth/VLAN/IPv4/UDP 解析與頻道對應

- 支援可選 VLAN tag；IPv4 無 option 的快速路徑（IHL ≠ 5 時走慢路徑或丟棄並計數）。
- `(目的 multicast IP, UDP port)` → `(channel_id, line, kind)` 的 CAM/小型 hash 表（數十到上百個 entry）；
  `kind` ∈ {realtime, refresh, DR, odd-lot}。不在表內的封包直接丟棄。
- UDP checksum：OMD 是否填寫〔待確認〕；若有，與 FCS 同樣採投機處理。

### 4.3 OMD 封包標頭與 A/B 仲裁

每個頻道一筆狀態（BRAM）：`next_seq`（下一個預期序號）、`state`（INIT/LIVE/HOLD/RECOVER/REFRESH）、`hold_deadline`。

封包標頭到齊（UDP payload 前 16 B）時，令 `E = next_seq`、`L = SN + MC`：

| 情況 | 動作 |
|---|---|
| `MC = 0`（heartbeat） | 若 `SN ≥ E` → 漏了 `E..SN`，進入 HOLD／gap 流程；否則忽略 |
| `L ≤ E` | 整包重複，丟棄 |
| `SN ≤ E < L` | 處理，跳過前 `E − SN` 則（部分重疊）；`next_seq ← L` |
| `SN > E` | 未來的封包：存入該頻道的 hold buffer，啟動 hold 計時器，等另一條線補上 `E..SN−1` |
| 第一則是 Sequence Reset | 清頻道；依規格忽略 reset 本身的序號，`next_seq ← NewSeqNo`（= 1）。reset 本身也帶序號 1，緊接的訊息編號是 1 還是 2 規格沒有寫清楚〔待用錄檔確認〕 |

- **在標頭時就「認領」序號範圍**（更新 `next_seq`），而不是等整包處理完，避免兩線同時到達時重複處理。
- 兩條線合併成一條處理管線時以**封包為單位**排程：被選中的封包整包串流完才換另一線；輸家緩衝在小 FIFO（≤ 1,500 B），
  而輸家多半是重複資料，不影響延遲。
- **hold 時間**：預設數十 µs，可設定；failover 後兩線時間差變大時由軟體調高。hold 期滿仍未補上 → 宣告 gap（§6.2）。
- 本 repo 的 `xdp::SequenceTracker` 已實作重複／部分重疊／reset，但遇到 gap 是直接跳過（benchmark 用途）；
  OMD-C 的 C++ 版本要改成 hold → recover 的完整語意，並作為硬體的參考模型。

### 4.4 訊息切割與重新對齊

- 從 OMD 標頭之後開始，依 `MsgSize` 逐則切割；用 barrel shifter 把每則訊息對齊到 bit 0，輸出一個 32 B 寬（256 bits，
  涵蓋 30/31/32/33/34/50/51 的全部內容）的「訊息字」與 `valid/type/size`。超過 32 B 的訊息（參考資料、News 等）
  不需要完整解碼，只轉送原始 bytes 給主機或丟棄。
- **cut-through**：訊息最後一個 byte 到達後下一拍就送出，不等封包結束。
- 處理 `skip` 計數（部分重疊時跳過前幾則）、`MsgCount` 與 `PktSize` 一致性檢查：
  若訊息超出封包邊界或數量不符 → 封包標記 malformed，頻道進入恢復。

### 4.5 訊息解碼與正規化事件

依 MsgType 查欄位位移表，產生固定寬度的正規化事件（約 288–320 bits）：

| 欄位 | bits | 說明 |
|---|---|---|
| op | 4 | ADD / MOD / DEL / ADD_ODD / DEL_ODD / TRADE / TRADE_CXL / SEC_STATUS / CLEAR_CHANNEL / CLEAR_ALL / REFRESH_BEGIN / REFRESH_END / GAP … |
| channel, line, kind | 8+1+2 | |
| seq | 32 | 該則訊息的序號（SN + 封包內索引） |
| last_in_pkt | 1 | 給「整包合併發佈」模式用 |
| sec_code / slot | 17 / 12 | slot 由 §4.6 填入；未訂閱 = 無效 |
| order_id | 64 | |
| price | 32 | 原始 Int32（3 位小數） |
| tick | 14 | §4.6 換算 |
| qty | 32 | |
| side, ord_type | 1 + 2 | |
| rx_ts | 64 | 封包 SFD 時間戳 |

這個事件流本身就是第一個可交付成果（第 2 階段）：主機軟體可以直接用它維護 L3，延遲已比軟體解封包低。

### 4.6 證券表與價格 → tick 換算

- **證券表**：2¹⁷ entries 直接定址（BRAM/URAM），每 entry：`subscribed, slot(12), spread_code(3), channel(8), lot_size, status(suspended / session / book_valid)`。
  由軟體依 Security Definition 寫入；盤中 Security Definition 更新（例如 FreeText）不影響硬體欄位，但仍由軟體比對。
- **價格 → tick**：每個 spread code 一張分段表（最多約 16 段）：`lo[b], step[b], base[b]`；
  `tick = base[b] + (price − lo[b]) / step[b]`。用 16 個比較器平行找段，step 是 {1,2,5}×10ᵏ（以 0.001 為單位），
  除法用常數倒數乘法或小 ROM，2 拍完成；同時檢查是否落在格點上（不在格點 → 錯誤計數並標記）。
- 分段表內容**一律由軟體依交易所規則第二附表現行版本載入**，不寫死在 RTL——HKEX 近年有調整最低價位，
  規則變更只需改表。以舊版 Part A 估算整個價格範圍約 10,300 個 tick（14 bits 足夠），換表後要重新確認上限。
- Price = 0（market order）不換算，事件帶 `market` 旗標，進 §4.8 的 market-order 桶。

### 4.7 委託表（Order Store）

**記錄格式（144 bits = 2 個 URAM 寬度）**：

| 欄位 | bits |
|---|---|
| valid | 1 |
| sec_code | 17 |
| odd_lot | 1 |
| order_id | 64 |
| side | 1 |
| tick（或 market 旗標） | 14 |
| qty | 32 |
| 保留（日後 L3 鏈結／fingerprint） | 14 |

- **結構**：2-choice、每 bucket 4-way 的 cuckoo hash（兩個 bucket 平行讀，各 576 bits）；
  插入時兩個 bucket 都滿 → 放進小型 stash CAM（16–64 entries），由背景引擎做 cuckoo 搬移，不擋關鍵路徑。
  stash 使用率是重要監控指標；滿了就是容量規劃失敗，必須告警（並標記受影響證券 stale）。
- **hash**：對 (sec_code, odd_lot, order_id) 做 CRC32 或 multiply-shift；OrderId 的位元分佈要用錄檔分析〔待確認〕，
  若有可利用的結構（例如低位遞增），可考慮部分直接定址。
- **容量**：`表大小 = 同時存活委託數 ÷ 負載率`。例：100 萬筆存活委託、負載率 0.8、144 bits/筆
  → 180 Mb ≈ 22.5 MB ≈ 625 個 URAM。同時存活委託數是第 0 階段最重要的量測（全市場 vs 只訂閱的證券差很多）。
  若晶片內放不下：只存訂閱證券的委託（其餘證券只轉送事件），或改放 QDR-IV/HBM（延遲變長，需要 prefetch 式管線）。
- **hazard**：同一委託在連續幾拍出現（例如同封包內 Add 後立刻 Delete，或部分成交連續 Modify）時，
  讀到的是還沒寫回的舊值。解法：管線內「在途 key」比對＋forwarding（等同本 repo view-first 的封包內 overlay），
  深度 = 讀到寫回的拍數（約 3–4）。

### 4.8 價位簿引擎

**資料**（每個 slot、每邊）：

1. **前 K 檔快取**（URAM，K = 10–16）：每檔 `tick(14) + 總量(48) + 筆數(16)`，約 80 bits；
   K = 10 時每邊 800 bits、兩邊 1,600 bits。4,096 個 slot 正好是 URAM 的 4K 深度，約 24 個 URAM 寬度並排即可一拍讀出整檔。
   另存 `valid_count` 與 `complete` 旗標（快取是否等於該邊全部價位）。
2. **完整價位梯**（HBM/DDR）：tick 直接索引，每檔 64 bits（總量 48 + 筆數 16）；
   4,096 slot × 2 邊 × ~10.3K tick × 8 B ≈ 675 MB。**所有事件都寫穿到價位梯**（RMW 由背景引擎做，不在關鍵路徑）。
   搭配分層 bitmap（64 叉，3 層）找下一個非空價位；最上層放晶片內。
3. **market-order 桶**：每邊總量／筆數（只在競價前後可能出現）。

**每則事件的處理**：

| 事件 | 委託表 | 價位簿 |
|---|---|---|
| ADD | 插入 (key → side, tick, qty) | 該 tick 總量 += qty、筆數 += 1；若比快取最差價好或快取未滿 → 插入快取（排序陣列插入，K 個比較器平行） |
| MOD | 讀出舊 qty，寫入新 qty | 該 tick 總量 += (新 − 舊) |
| DEL | 讀出並刪除 | 該 tick 總量 −= qty、筆數 −= 1；筆數歸 0 → 從快取移除該檔 |
| 其他 | — | 轉送 |

**熱 context**：爆量時通常是同一檔證券連續多則（大單掃多個價位）。引擎內保留「目前證券」兩邊的快取在暫存器，
下一則同證券就直接在暫存器上更新（1 拍），換證券時才寫回／載入（可與前一則重疊）。這同時解決同證券連續事件的 hazard。

**補位（沿用結果 8 的保證）**：快取刪掉一檔且 `complete = 0` 時發出補位請求，從價位梯讀「快取最差價之後的下一個非空價位」。

- 只要 `valid_count ≥ N`，前 N 檔仍然正確，照常發佈——補位在背景完成。
- `valid_count < N` 且價位梯還有更深價位時，**這一則的快照要等補位完成才發佈**（或帶 `incomplete` 旗標，由設定決定），
  絕不發出錯誤的前 N 檔。結果 9 的資料（Nasdaq 熱門 20 檔）顯示 K = 10、只發 5 檔時，補位約每 900 則一次；
  若 K 取 16，需要「等補位」的情況會更少。實際頻率要用 HKEX 錄檔重估。
- 價位梯讀取要看得到還在背景引擎裡、尚未寫入的更新（read-after-write）：補位讀取與 RMW 走同一個引擎、共用在途位址 CAM。

### 4.9 發佈

- 模式（可設定，對應結果 7／8 的比較）：
  - **逐則**：前 N 檔有變化就發佈（預設）。
  - **整包合併**：同封包內同一證券只在最後一則發佈（`last_in_pkt` 或該證券在封包內最後出現）。
- 快照記錄：64 B 標頭（slot、sec_code、seq、旗標 {complete, stale, auction, incomplete}、rx_ts、tx_ts、觸發事件 op）
  ＋ N 檔 × 兩邊 × (price i32、總量 48、筆數 16)。N = 5 共 192 B（3 條 cache line），N = 10 共 320 B。
- **PCIe DMA**：寫入主機記憶體的 ring，主機輪詢；每條 cache line 都帶序號，主機以**最後一條 line 的序號**判斷整筆寫完。
  PCIe 往返的延遲通常比整個解碼管線大一個數量級，延遲敏感的策略最終應該放到板上（保留的 AXIS 介面）。
- 成交與狀態事件走同一 ring（不同 type）或獨立 ring。

### 4.10 控制面與監控

- AXI-Lite（PCIe BAR）：頻道表、證券表、spread 表、hold time、發佈模式、N/K、狀態機控制（清頻道、進入 refresh、注入）。
- 計數器（每頻道）：封包、訊息、各類型、重複、部分重疊、gap 次數／缺漏訊息數、hold 逾時、FCS/checksum 錯誤、malformed、
  unknown order（Modify/Delete 找不到委託）、duplicate add、off-grid price、stash 使用率高水位、補位次數、等補位次數。
- **unknown order 必須為 0**：非 0 代表漏訊息或規格理解錯誤（本 repo 在 NYSE 樣本上就是靠這個抓到 Replace side 的問題）。

## 5. 資源與延遲估算

### 5.1 延遲預算（目標，322 MHz，一拍 3.1 ns）

| 階段 | 拍數 | 備註 |
|---|---|---|
| PCS/MAC RX | 依 IP 而定（約 20–50 ns） | 低延遲收發器模式；需實測 |
| 網路標頭（42 B）＋OMD 標頭（16 B）的序列化 | 約 46 ns 線上時間 | 物理限制，第一則訊息之前必經 |
| 仲裁判斷 | 1–2 | 與第一則訊息的接收重疊 |
| 切割＋重新對齊 | 2 | |
| 解碼＋證券表＋tick 換算 | 2–3 | 證券表與 hash 計算平行 |
| 委託表讀取／比對 | 3–4 | URAM 有級聯時延遲增加，floorplan 要注意 |
| 價位簿更新＋前 N 比較 | 3–4 | 熱 context 命中時較短 |
| 快照格式化 | 1–2 | |
| **合計（訊息最後 byte → 快照就緒）** | **約 12–17 拍 ≈ 40–55 ns** | |

### 5.2 晶片內記憶體（4,096 slot 範例）

| 表 | 大小 | 估計 URAM（288 Kb/個） |
|---|---|---|
| 證券表 2¹⁷ × 64 bits | 8 Mb | 約 29（或用 BRAM） |
| 前 K 檔快取（K=10）4,096 × 1,600 bits | 6.6 Mb | 約 24 |
| 委託表（100 萬筆存活、負載 0.8） | 180 Mb | 約 625 |
| 頻道狀態、hold buffer、stash、在途 CAM | 小 | BRAM／暫存器 |

委託表是主要變數；第 0 階段量到同時存活委託數之後再決定板卡（§5.4）。

### 5.3 外部記憶體

- 完整價位梯約 675 MB（4,096 slot），HBM 或 DDR4 都放得下；存取只在背景 RMW 與補位，延遲（約 100–300 ns）不在關鍵路徑。
- gap／refresh 期間的即時封包緩衝：每頻道環形緩衝，大小依各頻道實際速率決定〔待量測〕。

### 5.4 板卡選擇準則

| 準則 | 為什麼 |
|---|---|
| URAM 總量 ≥ 委託表需求 × 1.3 | 委託表放晶片內才能維持每拍一則與低延遲 |
| 低延遲收發器（例如 AMD 的 GTF 類）與 cut-through MAC IP | PCS/MAC 往往是單一最大延遲項 |
| HBM 或 DDR4 | 價位梯與封包緩衝 |
| ≥ 2 個 10GbE 埠（A/B 線分開）＋ 1 個鏡像／測試埠 | 仲裁與硬體在環測試 |
| PCIe Gen3 x8 以上、支援低延遲 DMA 的 shell | 主機輸出 |

候選：AMD Alveo 超低延遲系列（UL 系列）、帶 HBM 的 Alveo（U55C 類，記憶體大但收發器延遲較高）、Intel Agilex 7 系列 NIC；
第 0 階段依委託表容量與延遲需求決定。

## 6. 恢復與例外處理

### 6.1 每頻道狀態機

```
         Sequence Reset / 開機
  INIT ───────────────────────► LIVE ◄──────────────────────┐
   │                             │  SN > E                   │ 補上（另一線或 RTS 注入）
   │ 晚加入（沒看到 reset）        ▼                           │
   │                           HOLD ──hold 逾時──► RECOVER ───┘
   │                                                 │ 缺口 > 10,000 則 / 超出 50,000 則窗口 /
   │                                                 │ 當日請求額度不足 / RTS 失敗
   └──────────────────────────────────────────────► REFRESH ──Refresh Complete──► LIVE
```

- HOLD：其他頻道照常；該頻道後續封包進 hold buffer（不處理），該頻道所有證券的快照仍有效（只是延遲）。
- RECOVER：該頻道證券標記 **stale** 並發出狀態事件；後續封包繼續緩衝到外部記憶體；軟體向 RTS 請求 `E..SN−1`，
  補回的封包經**注入路徑**送進同一條解析管線（標記 kind = retrans，仲裁照常），補齊後依序排放緩衝的封包。
- 序號在缺口之後的訊息**不可先套用**：Modify/Delete 可能指向缺口中的 Add，提前套用會讓簿錯掉。

### 6.2 RTS 請求預算

全部頻道合計每天只有 1,000 次、每次最多 10,000 則：軟體需合併相鄰缺口、預留額度給收盤前；
額度低於門檻時，小缺口也改走 refresh。這些規則放在軟體，硬體只負責回報缺口範圍與注入。

### 6.3 Refresh（可交給硬體自動做）

依 §4.4 的流程，refresh 頻道與即時頻道格式相同，可以全部在硬體完成：

1. 即時封包照收，存入外部緩衝（不套用）。
2. 加入 refresh 頻道，丟棄直到第一個 Refresh Complete。
3. 清除該頻道所有證券的簿（委託表需要依頻道刪除：背景掃描，或用「世代編號」讓舊記錄失效——建議世代編號，O(1) 清除）。
4. 套用 refresh 內容（Add Order 等）直到下一個 Refresh Complete，記下 `LastSeqNum`。
5. 排放緩衝的即時封包：丟棄 `seq ≤ LastSeqNum`，其餘依序套用；回到 LIVE，清除 stale。

注意：refresh 中同一價位 Add Order 的順序是否就是排隊優先順序〔待確認〕——只影響軟體的 L3，不影響 MBP。

軟體參考模型（`include/obl/omdc/recovery.hpp` 的 `SnapshotSync`）補上了規格沒寫明、硬體也要照做的兩個判斷：

- **快照可用條件**：`LastSeqNum ≥ 最近一次 gap 的結尾`，且緩衝的第一則序號 ≤ `LastSeqNum + 1`。前者擋住只靠 heartbeat
  發現、後面沒有任何緩衝訊息的尾端 gap；後者擋住盤中加入時快照比緩衝起點還舊。不符合就略過，等下一份。
- **作廢**：收集中 refresh 頻道出現 gap → 整份作廢，從下一個 Refresh Complete 重新收集；恢復中即時頻道再出現 gap →
  清空緩衝、門檻提高到新 gap 的結尾。

硬體版本的狀態機與這兩條規則一致，用同一組測試情境（`tests/test_omdc.cpp` 的 recovery 測試）產生向量。

**實作（2026-12-04）**：`hwmodel::Recovery`（位元精確模型）＋`hw/rtl/omdc_recovery.sv`，放在 event FIFO 與簿引擎之間。
與上面 1–5 步的差異：快照**不收集也不緩衝**，第 3 步的清簿（RECOVERY clear）之後，refresh 頻道的 Add Order 直接改成即時頻道的事件
送進簿引擎，套用到 quiet（不發佈）的簿；快照不能用（太舊、作廢）就再 clear 一次、從這個 Refresh Complete 開始收下一份。
所以只有即時頻道的委託事件要緩衝（每組 2^REC_AW 筆）。清簿用世代編號（slot 世代 +1），O(1)。回到 LIVE 時每本簿無條件發佈一次。
重放是阻塞的：期間其他頻道的事件在 event FIFO 排隊（量產要放大 FIFO 或改外部記憶體）。驗證用「無損等價」：有掉包的 session
恢復後，每一筆非 stale 快照都等於無損版本在同一序號後的簿。

### 6.4 其他例外

| 情況 | 處理 |
|---|---|
| Sequence Reset | 清該頻道所有證券（世代編號 +1），`next_seq = NewSeqNo`；若已開盤則走 refresh |
| DR Signal 1 / 2 | 1：全部清除、全部頻道停止套用；2：全部頻道 refresh |
| Security Status 停牌／復牌 | 狀態寫入證券表並發佈；不清簿〔待確認停牌期間是否會送大量 Delete〕 |
| 進出 POS / CAS（不提供完整訂單簿） | 依錄檔觀察結果實作（例如進入時清簿、連續競價開始時重建）；簿無效期間快照帶 `auction` 旗標 |
| 找不到委託（unknown order） | 計數、該證券標記 stale，等 refresh |
| 委託表 stash 滿 | 告警、該證券標記 stale；屬容量規劃錯誤 |

## 7. 驗證策略

### 7.1 Golden model（先寫在本 repo）

1. **OMD-C C++ decoder**（`include/obl/omdc/`）：依 v1.47 的 packed layout、完整 hold/recover 語意的仲裁、heartbeat gap 偵測。
2. **接到現有 book**：`BookAdapter` → `L3Book` / aggregate 簿（`agg_book.hpp`），確認語意（unknown order = 0、無 crossed book）。
3. **位元精確的硬體模型**（`include/obl/hwmodel/`）：固定容量的 cuckoo 表＋stash、前 K 檔快取＋tick 價位梯＋補位、
   發佈模式、stale 規則、輸出記錄格式完全照 RTL 定義。它要與 `L3Book` 做差分測試，也是 RTL 的 golden model。
   在 C++ 階段就能回答：stash 會不會滿、補位多常要「等」、K 該取多少。

### 7.2 測試資料

| 資料 | 用途 |
|---|---|
| HKEX 測試環境／客戶錄檔（第 0 階段必須取得） | 真實分佈與例外情況（競價、停牌、failover 演練） |
| 合成 OMD-C PCAP（擴充 `obl_gen`，加 `--format omdc`） | 大量隨機、可控的例外（gap、重複、部分重疊、reset、malformed） |
| **ITCH 熱門 20 檔的爆量封包轉成 OMD-C 格式**（重用 `obl_itch extract` 的 `.ev/.pkt`） | 在沒有 HKEX 資料前，用真實爆量形狀壓測管線與 hazard |
| 手寫定向測試 | 跨匯流排字的訊息、MsgCount 上限、tick 分段邊界、同委託連續操作、快取耗盡補位、stash 溢位 |

### 7.3 RTL 驗證

- Verilator＋C++ testbench（原本規劃 cocotb）：testbench 直接 `#include` 本 repo 的 C++ 參考模型，同一串 datagram
  同時餵給模型與 RTL，**逐筆比對**輸出事件；快照序列要求與參考完全相同（內容、順序、沒有多也沒有漏）——同
  `tests/test_view.cpp` 的標準。不需要 Python／cocotb 環境，跑得快（前端完整版約 4 秒），並由 `ctest` 涵蓋。
  第 2 階段前端已依此完成（`hw/tb/tb_omdc_frontend.cpp`）：序列模式下事件與統計計數器和 `omdc::Arbiter` 完全相同；
  並行模式下兩埠同時線速輸入，訊息完全相同。
- Constrained random（封包切法、A/B 時間差、丟包率）＋功能覆蓋率（每種仲裁情況、每種 hazard 距離、每個 tick 分段）。
- 形式驗證（SymbiYosys）：仲裁器（每個序號恰好處理一次、不亂序）、委託表（插入後一定查得到、刪除後查不到）。
- 植入錯誤檢查測試本身（本 repo 的慣例）：例如 forwarding 漏掉一拍、部分重疊少跳一則、補位漏看在途寫入，測試都必須抓到。
  植入錯誤腳本 `hw/tb/mutation_check.py`：前端 12 種、簿引擎 20 種、整合 3 種，全部抓到。
- 簿引擎（`hw/tb/tb_book_engine.cpp`）與 `hwmodel` 逐筆比對快照與計數器；整條路徑（`hw/tb/tb_omdc_top.cpp`）從 MAC frame
  比對到快照，含線速與 event FIFO 溢位。

### 7.4 硬體在環

- 用第二張卡或 FPGA 封包重播器，以原始時間間隔或線速重播錄檔到 A/B 兩埠（可人為製造丟包、延遲差）；
  主機收 DMA 輸出，與 hwmodel 逐筆比對；整天錄檔的 soak test。
- 延遲：光纖分光或鏡像埠＋硬體時間戳，量「訊息最後 byte 上線 → 快照寫出」的分佈（p50/p99/p99.9），特別看爆量封包。

### 7.5 上線後的交叉驗證（若有 SP）

SP 的 Aggregate Order Book Update (53) 是交易所算好的 10 個 tick 深度的價位簿（只更新最佳價 9 個價差內）。
把硬體算出的 MBP 截到相同範圍，與 53 持續比對，任何不一致即告警——這是生產環境中唯一的獨立對照。

## 8. 開發階段與里程碑

人力假設：FPGA 工程師 1–2 人、軟體 1 人。時間為粗估，第 0 階段後重估。

| 階段 | 內容 | 交付／退出條件 | 粗估 |
|---|---|---|---|
| **0. 規格與資料** | 取得 HKEX 錄檔與 Connectivity Guide（頻道、IP/port、各頻道速率）；在本 repo 寫 OMD-C decoder＋`obl_dump` 支援；量測：同時存活委託數、每邊價位數、新單距最佳價 tick 分佈、每封包訊息數與爆量、OrderId 位元分佈、POS/CAS 前後與停牌時的訊息行為 | 量測報告；板卡選定；§9 的待確認項目有答案 | 3–4 週 |
| **1. Golden model** | `hwmodel`（固定容量表、快取＋價位梯、發佈、stale）；合成 OMD-C 產生器；ITCH 爆量轉 OMD-C；定義 RTL 介面與記錄格式 | hwmodel 與 `L3Book` 差分測試通過；K、表容量、hold time 定案 | 3–4 週 |
| **2. 前端 RTL** | MAC→UDP→OMD 標頭→仲裁（含 hold）→切割→解碼→正規化事件 DMA | 模擬與 hwmodel 逐筆一致；硬體在環整天重播 0 差異；前端延遲實測 | 6–8 週 |
| **3. 簿引擎 RTL** | 證券表、tick 換算、委託表（cuckoo＋stash＋forwarding）、前 K 快取＋熱 context、價位梯 RMW＋補位、快照發佈 | 快照序列與 hwmodel 完全相同；爆量封包延遲實測；資源／時序收斂 | 8–10 週 |
| **4. 恢復與控制面** | 頻道狀態機、外部緩衝、注入路徑、硬體自動 refresh、世代編號清除、軟體 RTS client、監控 | 故障注入（丟包、單線中斷、FCS 錯誤、reset、DR）全部自動恢復且期間正確標記 stale | 4–6 週 |
| **5. 上線前驗證** | HKEX 測試環境連線、readiness test／演練情境、長時間 soak、延遲特性報告、（若有 SP）53 交叉驗證 | 連續數個交易日 0 差異、0 unknown order | 4 週 |
| 6.（選做） | 硬體 L3 排隊、板上策略介面、零股簿 | 依需求 | — |

## 9. 風險與待確認事項

| # | 項目 | 影響 | 如何確認 |
|---|---|---|---|
| R1 | 同時存活委託數、各頻道尖峰速率 | 委託表容量、板卡、緩衝大小 | 第 0 階段錄檔量測；Connectivity Guide |
| R2 | 成交後的簿變化是否一定以 Modify/Delete 送出（Trade 50 不帶 OrderId） | 若否，簿會錯 | 錄檔：每筆 Trade 前後是否都有對應的 Modify/Delete，unknown order 是否為 0 |
| R3 | Modify 增加數量時的排隊優先權（OrderBookPosition 為 0，只能推論） | 只影響軟體 L3 | 錄檔＋交易規則 |
| R4 | POS/CAS「不提供完整訂單簿」時，進出競價的實際訊息行為 | 開盤／收盤前後的簿正確性 | 錄檔 9:00–9:30、16:00–16:10 |
| R5 | Spread table 現行版本（近年有調整）與各 code 的分段 | tick 換算 | 交易所規則第二附表；表由軟體載入，不寫死 |
| R6 | 新單距最佳價的 tick 分佈 | K 的選擇、補位頻率 | 錄檔（`obl_dump --profile` 的 OMD-C 版） |
| R7 | FCS 投機提交的風險 | 罕見錯誤時多一次 refresh | 計數器監控；必要時改方案 C |
| R8 | URAM 級聯與時序收斂（大表、322 MHz） | 延遲與頻率 | 第 1 階段做 floorplan 試合成 |
| R9 | 規格改版（新訊息類型、欄位） | 解碼 | MsgSize 跳過未知類型；追蹤 HKEX 規格版本 |
| R10 | 沒有公開樣本 | 驗證進度 | 合成＋ITCH 轉換先行；HKEX 測試環境 |

## 10. 與本 repo 的銜接

| 新增 | 內容 | 重用 |
|---|---|---|
| `include/obl/omdc/messages.hpp` | v1.47 訊息 layout（30/31/32/33/34/50/51/100/105/203/11/20/21） | `xdp/messages.hpp` 的寫法 |
| `include/obl/omdc/decoder.hpp` | 封包解碼、訊息層級仲裁（hold/recover）、heartbeat gap 偵測 | `xdp::SequenceTracker` 的部分重疊邏輯 |
| `include/obl/omdc/spread_table.hpp` | 價格 ↔ tick（分段表，與 RTL 共用同一份表格檔） | `--tick` 機制 |
| `include/obl/omdc/book_adapter.hpp` | → `L3Book`、aggregate 簿、`EventRecorder` | 全部 book 變體與 benchmark 自動涵蓋 |
| `include/obl/hwmodel/` | 位元精確硬體模型 | `ViewFirstEngine` 的補位與發佈保證 |
| `tools/gen.cpp`、`tools/itch.cpp` | `--format omdc`；ITCH 爆量轉 OMD-C PCAP | 現有產生器與 `.pkt` 重建 |
| `hw/rtl/`、`hw/tb/` | SystemVerilog RTL、Verilator C++ testbench（直接連結 C++ 參考模型，不另存向量） | `omdc::Arbiter`、`tools/omdc_synth.hpp` |

建議的第一步：**第 0 階段的 C++ OMD-C decoder＋`obl_dump` 支援**。它不依賴板卡決策，
一拿到錄檔就能回答 R1、R2、R4、R6，這些答案決定後面所有的容量與架構選擇。

**進度（2026-12-03）**：`include/obl/omdc/`（messages / decoder / book_adapter / event_recorder / spread_table）、
`obl_gen --format omdc`、`obl_dump --format omdc`、`obl_bench --format omdc` 與 `tests/test_omdc.cpp` 已完成，
仲裁器實作了 §4.3 的 hold → gap 語意與 heartbeat gap 偵測。Refresh 恢復（§6.3）已完成：`recovery.hpp` 的
`SnapshotSync`，`obl_gen --refresh-every` 產生 refresh 頻道，`obl_dump`／`obl_bench` 以 `--refresh R:T` 啟用；
有掉包＋恢復的簿與無損版本 checksum 相同。尚未做：RTS client（§6.2）。
`obl_dump --format omdc` 已輸出 R1（存活委託高峰）、R6（新單距最佳價 tick 分佈）、每封包訊息數，以及 R2/R3
的檢查指標（unknown order、modify 數量增加次數），等真實錄檔。

**第 2 階段前端 RTL（2026-12-03）**：`hw/rtl/` 完成 MAC 介面 → Eth/VLAN/IPv4/UDP → 每埠 FIFO → 訊息層級 A/B 仲裁
（§4.3 的全部情況，加上 heartbeat placeholder、暫存複本升級、overflow、Sequence Reset 去重）→ 切割（§4.4）→
正規化事件（§4.5 的子集：尚無 kind、slot、tick）。與 §4.3 原構想的差異：

- 仲裁器在讀完標頭（兩拍讀 6 個 word）後決定，不在標頭到齊前「認領」序號：兩埠共用一個仲裁器、一次處理一個封包，
  兩線同時到達時以 rx 時間戳較早者優先，所以不會重複處理。
- 輸家（重複封包）不是緩衝在 1,500 B 的小 FIFO：每埠 FIFO 2,048 words（8 KiB），frame 收完後一拍整個丟掉；
  兩線同時線速、同樣切法的爆量可以完全吸收（暫存再重放的封包 word 要花兩次，FIFO 的深度是為了它）。
- 序號超前的封包存在 hold slot（每頻道最多 MAXH 個，2 KiB 一個），補洞後從 slot 記憶體重放。
- cut-through 之下訊息結構錯誤無法整包丟棄：已送出的照送，其餘回報 `MALFORMED [first, last]`，由下游當成 gap 處理。

延遲（閒置）：frame 最後一拍 → 最後一個事件 7 拍（≈ 22 ns），不含 MAC/PCS。尚未做：合成／時序收斂、MAC/PCS 與 CDC、DMA。

**第 1 階段 hwmodel 與第 3 階段簿引擎 RTL（2026-12-04）**：`include/obl/hwmodel/book_engine.hpp` 是位元精確規格
（README「OMD-C 簿引擎」一節有完整規則），與軟體 L3 簿差分測試逐筆相同；`hw/rtl/book_engine.sv` 與它逐筆相同
（快照序列與 15 個計數器，20 種植入錯誤全部抓到）；`hw/rtl/omdc_top.sv` 把前端、event FIFO 與簿引擎串起來，
frame → 快照與 C++ 全鏈相同。與 §4.7–4.9 原構想的差異：

- **不維護價位內佇列**：每 tick 只記總量與筆數（§1.2 本來就把 L3 佇列排除在硬體外）；委託表照舊必要。
- 委託表是兩張 4-way cuckoo 表＋16 格 stash，**沒有 forwarding**：簿引擎一次處理一個事件（訂閱的委託事件約 9 拍，
  合成 session 平均 4.8 拍），同一委託或同一簿的連續事件自然看到前一個的寫入。被踢的 way 由全域計數器決定，模型可完全重現；
  刪除時把 stash 中屬於空出 bucket 的委託搬回，負載 80% 下 stash 最高 2 格。
- 價位梯＋兩層 bitmap（L0 每 64 tick、L1 每個 L0 word），清簿只清 L1（lazy）；前 N 快取就是上次發佈的內容，
  補位最多 4 拍。
- 清簿用世代編號（每 slot 12 bit，委託記下寫入時的世代；清簿＝世代 +1，不掃表）。
- event FIFO 滿時丟事件並排入「全部 stale」標記（等同 DR status 2），保持順序；合成資料線速下 FIFO 最高 217／512。
- 每筆事件的 latency 目前約 9 拍，高於 §5.1 的預算；切 pipeline、時序收斂時再處理（瓶頸目前在前端）。

**第 4 階段（部分）：硬體 refresh 恢復與世代編號（2026-12-04）**：`hw/rtl/omdc_recovery.sv`（§6.3，最多 4 組 refresh →
即時頻道）與 `hwmodel::Recovery` 逐筆相同（隨機事件流、緩衝 16 筆、隨機 backpressure；輸出事件、13 個計數器、live 旗標，
12 種植入錯誤全部抓到）。簿引擎加上世代編號與 RECOVERY 事件（begin／clear／live、quiet 頻道），仍與 hwmodel 逐筆相同（25 種植入錯誤）。
`omdc_top.sv` 的 event FIFO 改收 Refresh Complete，「全部 stale」標記放在保留頻道，也會觸發每組恢復；整條路徑加上 refresh 頻道
（真 gap、盤中加入、refresh 掉包、線速、過載）與 C++ 全鏈相同，過載後的簿經 refresh 回到與無損版本相同。

尚未做：委託表放大（URAM／外部記憶體）、RTS 補洞（§6.2）、合成／時序收斂、快照 DMA、重放期間不阻塞其他頻道。
