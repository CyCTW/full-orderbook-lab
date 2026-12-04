# full-orderbook-lab

比較不同 L3（market-by-order）order book 資料結構的實驗場。

## 資料來源

| 交易所 / feed | 公開樣本 | 與 HKEX OMD-C 的相似度 |
|---|---|---|
| **NYSE XDP Integrated Feed（採用）** | ✅ `ftp.nyse.com/Real Time Data Samples/NYSE XDP/` 有整小時 PCAP | 最高。OMD 平台由 NYSE Technologies 建置，封包/訊息框架同源 |
| Nasdaq TotalView-ITCH 5.0 | ✅ `emi.nasdaq.com/ITCH/`（整天，數 GB） | 中：訊息語意相近，但框架（MoldUDP64）不同 |
| HKEX OMD-C Securities FullTick | ❌ canned PCAP 僅發給直連客戶；Historical Full Book 付費 | — |

XDP 與 OMD-C 對照：

| | HKEX OMD-C (SF) | NYSE XDP Integrated |
|---|---|---|
| 封包標頭 | PktSize, MsgCount, SeqNum, SendTime | PktSize, DeliveryFlag, NumberMsgs, SeqNum, SendTime(s+ns)，16 bytes |
| 訊息標頭 | MsgSize u16, MsgType u16 | MsgSize u16, MsgType u16 |
| Add / Modify / Delete | 30 / 31 / 32 | 100 / 101 / 102 |
| 成交 | Trade (50)，不帶 OrderId；簿的變化另以 Modify/Delete 送出 | Order Execution (103)，另有 Replace (104) |
| 識別 | SecurityCode + OrderId（per security 唯一） | SymbolIndex + OrderID |
| Byte order | little-endian | little-endian |

XDP 訊息 layout 取自 [Open Markets Initiative 的 Wireshark dissector](https://github.com/Open-Markets-Initiative/wireshark-lua)
（`Nyse_NyseEquities_IntegratedFeed_Pillar_v2_5_h`），見 `include/obl/xdp/messages.hpp`。
拿到真實樣本後先跑 `obl_dump`：若 short msgs / unknown-order refs 異常，代表版本或 layout 不符。

## 架構

```
pcap (Ethernet/VLAN/SLL/raw IP, µs/ns, .gz)
  └─ xdp::process_datagram      序號追蹤 + A/B 線仲裁（gap / duplicate / 部分重疊 / reset）
       └─ Visitor (static dispatch)
            ├─ xdp::BookAdapter     → L3Book（end-to-end）
            └─ xdp::EventRecorder   → feed 中立的 book::Event（只量資料結構）
L3Book<Levels, Index>
  ├─ OrderPool   固定大小 Order 節點（32-bit index）＋每個價位的 intrusive FIFO 雙向鏈結
  ├─ Index       (symbol, order id) → pool index
  └─ Levels<Side> 每邊的價位容器
```

Feed adapter 只把線上訊息轉成 `add / modify / execute / remove / replace / clear_symbol`，
之後加 OMD-C adapter 時 book 端不需改動（key 已含 symbol，因為 OMD-C 的 OrderId 只在單一證券內唯一）。

### 目前的變體（`include/obl/book/variants.hpp`）

矩陣設計：每種 Levels 搭 open addressing（隔離價位容器的影響）、每種 Index 搭 dense array（隔離 index 的影響）。

| Levels | 說明 |
|---|---|
| `std::map` | 紅黑樹，baseline |
| `std::map(pool alloc)` | 同上，node 改由固定大小 free-list arena 配置（`node_pool.hpp`） |
| `absl::btree_map` | B-tree，每個 node 多個 key，查找碰到的 cache line 少 |
| `sorted_vector(linear)` | 連續陣列，best 在尾端，從尾端線性搜尋 |
| `sorted_vector(binary)` | 同上，二分搜尋 |
| `sorted_vector_soa(linear)` | 價格獨立成一個陣列（SoA），搜尋只掃 8 bytes/level |
| `dense_array` | 以 tick 為索引的稠密陣列，O(1) 找價位；bitmap 找下一個 best；超出視窗/非整 tick 價格進 overflow map |

| Index | 說明 |
|---|---|
| `unordered_map` | std baseline（node-based） |
| `open_addressing` | 自寫：linear probing、2 的冪容量、load ≤ 0.5、backward-shift 刪除（無 tombstone） |
| `ankerl::unordered_dense` | robin-hood + dense value array |
| `absl::flat_hash_map` | Swiss table（SIMD control bytes） |

新增變體：寫一個符合 `OrderedMapLevels` 介面的 Levels（`get_or_create / update / best / for_each / size / clear / set_tick`）
或符合 `HashMapOrderIndex` 介面的 Index，加到 `variants.hpp` 的 `for_each_variant`，測試與 benchmark 會自動涵蓋。

### Software prefetch

`obl_bench --prefetch K`：handler 一次收到一個封包（多筆訊息），可以往前看。
兩階段：第 i+2K 筆事件先 prefetch index slot，第 i+K 筆時查 index（已在 cache）再 prefetch order 節點。
只有提供 `prefetch()` 的 index 會做第一階段（open addressing、absl）。

## 建置與使用

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build                     # 含與 naive reference book 的差分測試
# sanitizer：GCC 的 UBSan 編不過 abseil，sanitizer build 請關 abseil
cmake -S . -B build-asan -DOBL_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug -DOBL_WITH_ABSEIL=OFF -DOBL_WITH_MIMALLOC=OFF

# 合成資料（XDP 格式 PCAP）
./build/obl_gen --out data/synth_5m.pcap --messages 5e6 --symbols 300

# 檢查 capture（訊息統計、序號、book 一致性）
./build/obl_dump data/synth_5m.pcap --print 20

# Benchmark：每個變體在 fork 出的子行程跑（乾淨 heap、獨立量 RSS），結束時比對全深度 + 佇列順序 checksum
./build/obl_bench data/synth_5m.pcap --repeat 3 --latency [--reserve 1000000] [--only dense] [--prefetch 4]

# 不同 malloc（同一個 binary，LD_PRELOAD）× 有無 transparent huge pages
bench/run_allocators.sh data/synth_5m.pcap --repeat 5 --prefetch 4
```

CMake 會用 FetchContent 抓 abseil（20260526.0）、ankerl::unordered_dense（v5.2.0）、mimalloc（v3.5.4，編成
`build/lib/libmimalloc.so` 給 LD_PRELOAD 用）；可用 `-DOBL_WITH_ABSEIL=OFF` 等關掉。jemalloc 用系統的 `libjemalloc2`。

真實 NYSE 樣本：下載 `ftp.nyse.com/Real Time Data Samples/NYSE XDP/NYSE_IBF/` 的檔案放到 `data/`，
`obl_dump`/`obl_bench` 可直接讀 `.pcap.gz`。A/B 線預設以 UDP port 做仲裁（`--key-by-group` 改為 group+port）；
`--port P` 只看單一 channel。pcapng 需先 `editcap -F pcap` 轉檔。

## HKEX OMD-C decoder（`include/obl/omdc/`）

依 HKEX 公開的 OMD-C Binary Interface Specifications v1.47 與 Developer's Guide v1.15 實作，
同時是之後 FPGA 版本（[`docs/omdc_sf_fpga_plan.md`](docs/omdc_sf_fpga_plan.md)）的參考模型。

| 檔案 | 內容 |
|---|---|
| `messages.hpp` | 封包標頭與訊息 layout：30/31/32/33/34、50/51、11/20/21、100/105/203、RTS 的 101/102/201/202；encoder 與 decoder 共用同一組 offset |
| `decoder.hpp` | 封包結構檢查、**訊息層級 A/B 仲裁**、heartbeat gap 偵測、Sequence Reset |
| `book_adapter.hpp` | → 任何 book 變體（`L3Book`、aggregate 簿）；證券參考資料；feed 不變量檢查 |
| `event_recorder.hpp` | → `book::Event`（給 `obl_bench`） |
| `recovery.hpp` | Refresh 頻道恢復（`SnapshotSync`）：盤中加入、gap、DR Signal 2 之後用快照重建頻道 |
| `spread_table.hpp` | 價格 ↔ tick 索引（依 SpreadTableCode 分段；表格可由檔案載入） |

仲裁語意（與 XDP 版本的差異）：

- A/B 兩線的訊息與序號相同，但**封包切法可以不同**，所以以訊息為單位仲裁：部分重疊的封包從第一則新訊息開始處理。
- 序號超前的封包**先暫存、不套用**，等另一條線補洞；超過 `--hold-us`（預設 1000 µs）才宣告 gap、回報給 visitor，
  再處理暫存的封包。缺口之後的訊息不會先套用（Modify/Delete 可能指向缺口裡的 Add）。
- Heartbeat 的 SeqNum 是上一則訊息的序號，安靜期間也能發現漏掉的尾巴。
- Sequence Reset：清該頻道的證券。規格說 reset 之後預期 `NewSeqNo`（= 1），但 reset 本身也帶序號 1，
  所以下一則是 1 還是 2 兩種都接受，並在統計中記錄實際看到的是哪一種（`data numbered NewSeqNo+1 after reset`）。

Book 對應：board lot 簿的 key 是 SecurityCode，零股簿是 SecurityCode + 100000；Modify 只帶新數量，價格取自掛單；
**數量增加視為失去排隊優先權**（`OrderBookPosition` 對證券一律為 0，feed 無法確認，需用真實資料驗證）；
Trade 不改簿；Sequence Reset 清該頻道、DR Signal 1 清全部。

Refresh 恢復（`SnapshotSync`，規格 §4.4）：refresh 頻道和即時頻道走同一個仲裁器（各自的序號），`SnapshotSync`
夾在仲裁器與 book adapter 之間。即時頻道在三種情況進入恢復：盤中才加入（第一則不是 Sequence Reset）、宣告 gap
（RTS 補洞尚未實作，所以 gap 直接走 refresh）、DR Signal 2。恢復期間即時訊息只緩衝不套用；refresh 頻道丟棄到第一個
Refresh Complete，收集到下一個 Refresh Complete，其 `LastSeqNum` 就是快照對齊的即時序號。快照**只有在不留洞時才套用**：
`LastSeqNum` 不早於任何已發生 gap 的結尾，且緩衝的第一則 ≤ `LastSeqNum + 1`；否則略過、等下一份。套用＝清掉該頻道的簿
（`on_channel_clear`）→ 快照的 Add Order 等 → 緩衝中序號 > `LastSeqNum` 的訊息依序套用 → 回到 LIVE。快照收集中
refresh 頻道出現 gap（refresh 不能重傳）則整份作廢。visitor 從 `MsgContext::source` 分得出即時／快照／緩衝來源，
`on_channel_state` 回報頻道 stale／live。

```bash
# 合成 OMD-C 資料（同一套 order flow 由 XDP 轉譯；B 線用不同的封包切法、晚 --skew-ns 到）
./build/obl_gen --format omdc --out data/omdc.pcap --messages 1e6 --ab --drop-a 0.02 --drop-b 0.02 --drop-both 0.0005
# 檢查：仲裁/gap 統計、每封包訊息數、存活委託高峰、新單距最佳價幾個 tick、feed 不變量
./build/obl_dump --format omdc data/omdc.pcap --profile 250000 [--print 50] [--spread-file tables.txt] [--hold-us 1000]
./build/obl_bench --format omdc data/omdc.pcap --repeat 3

# 加上 refresh 頻道（port 51100；每 N 則即時訊息拍一次快照，每個即時封包夾帶 K 則 refresh 訊息）
./build/obl_gen --format omdc --out data/omdc_rf.pcap --messages 2e6 --ab --drop-a 0.01 --drop-both 0.0002 \
    --refresh-every 50000 --refresh-msgs 400 --drop-refresh 0.0002
./build/obl_dump --format omdc data/omdc_rf.pcap --refresh 51100:51000   # 印出恢復統計；obl_bench 也接受 --refresh
```

上面這份有掉包的錄檔加 `--refresh` 解完，最後的簿和同一 seed 無掉包版本的 checksum（全深度＋排隊順序）完全相同，
18 個 book 變體一致；不加 `--refresh` 時 refresh 頻道會被當成即時頻道解（快照重複新增委託），`obl_dump` 會提示。

拿到真實錄檔時要看的指標（都應該是 0，否則代表 layout、語意或錄檔有問題）：unknown-order refs（錄檔若從盤中開始則例外）、
side mismatches、off-grid prices（需載入現行 spread table）、`OrderBookPosition != 0`、crossed books、short msgs、bad side。
`modify qty increases` 與 reset 後的序號慣例則是要用真實資料確認的規格疑點。

測試（`tests/test_omdc.cpp`）：依規格 offset 手寫的 bytes、封包檢查、規格 4.2 的兩線不同切法範例、暫存補洞、逾時 gap、
heartbeat gap、reset 兩種序號慣例、暫存上限；**隨機性質測試**（兩線隨機切法、各自掉包、同時掉包、時間差：每則最多處理一次、
依序、處理過的加上回報的 gap 正好涵蓋整個序列，hold 無上限時回報的缺漏正好等於兩線都沒送到的訊息）；
adapter 與直接操作 L3 book 的結果（含排隊順序）一致；XDP 原始 order flow 與轉譯成 OMD-C、經兩線掉包後重建的 book 完全相同。
Refresh 恢復：手寫情境逐步核對事件順序（盤中加入、快照太舊、緩衝 ≤ `LastSeqNum` 丟棄 / > 的依序重放、refresh gap
作廢快照、只靠 heartbeat 發現的尾端 gap、恢復中再 gap、DR Signal 2、到結尾仍未恢復）；端對端：盤中 40% 才加入、
即時頻道兩線同時掉包、再加上 refresh 頻道掉包，三種情況最後的簿都和無損版本 checksum 相同（adapter 與 event 兩條路徑）。
植入錯誤（部分重疊沒跳過、不暫存直接報 gap、忽略 heartbeat、補洞後計時器重設、reset 忽略 NewSeqNo、
零股混進整股簿、漏 side 檢查、暫存沒換成較長的封包、Delete 沒派送）都會被測試抓到；「單則 gap 不回報」會讓仲裁器卡住（測試逾時）。
恢復層的植入錯誤（允許緩衝與快照之間留一則洞、`seq == LastSeqNum` 的緩衝訊息重放、套用前不清頻道、不檢查 gap 結尾、
恢復中再 gap 不提高門檻、忽略 refresh gap、不偵測盤中加入、gap 恢復不記 gap 結尾）也都會被抓到。

## OMD-C 前端 RTL（`hw/`）

規劃文件的第 2 階段：兩個 MAC 埠（A/B 線）→ Eth/VLAN/IPv4/UDP 解析與頻道對應 → 每埠封包 FIFO →
訊息層級 A/B 仲裁（含 hold slot）→ 訊息切割 → 正規化事件。SystemVerilog，32-bit datapath、單一時脈
（目標 322 MHz，即 10GbE 線速）。

| 檔案 | 內容 |
|---|---|
| `omdc_pkg.sv` | op 碼、MsgType、各類型最小長度（與 C++ 相同）、side 位移、little-endian 欄位擷取 |
| `eth_udp_rx.sv` | 可選 VLAN、IPv4（IHL 5、不分段、UDP）、`(group, port) → (channel, line)` 表；payload 重新對齊成 32-bit word；最後一個 word 等 frame 結束才送，MAC 錯誤與截斷隨 last 一起標記 |
| `pkt_fifo.sv` | 每埠 FIFO：整個 frame 放得下才收（溢位只丟整包，仲裁器不會等不到 word）；一次看 4 個 word、可一次彈出 4 個；記錄每個 frame 的結尾，重複封包讀完標頭後一拍丟掉其餘部分 |
| `omdc_arbiter.sv` | `omdc::Arbiter` 的 RTL：heartbeat placeholder、Sequence Reset（兩種序號慣例、另一線複本去重）、late join、重複／部分重疊／hold、暫存複本升級、超過 MAXH 宣告 overflow gap、drain、hold 逾時掃描、`flush`（= `finish()`）；兩埠以 rx 時間戳較早者優先 |
| `omdc_split.sv` | 依 MsgSize 切割，每則訊息前 32 bytes 對齊到 byte 0，最後一個 byte 一到就送出（cut-through）；跳過部分重疊中已送過的訊息 |
| `omdc_decode.sv` | 正規化事件：ADD / MODIFY / DELETE / ADD_ODD / DELETE_ODD / TRADE / TRADE_CXL / SEQ_RESET / DR / REFRESH_END / OTHER / GAP / MALFORMED |
| `omdc_frontend.sv` | 頂層（含所有計數器） |

驗證（`hw/tb/tb_omdc_frontend.cpp`，Verilator C++ testbench；`ctest` 跑 `--quick`）：同一串 datagram 同時餵給
C++ `omdc::Arbiter`（reference model）與 RTL。

- **序列模式**（一次一個 frame，等 RTL 閒置）：**逐筆事件與 18 個統計計數器完全相同**。涵蓋定向情境（reset 兩種序號慣例與去重、
  heartbeat gap 與時間推進、hold／補洞／暫存複本升級、overflow、late join 與全部訊息類型、奇數長度訊息與 PktSize 之後的多餘 bytes、
  最小 frame 補齊、兩頻道交錯、end of input、malformed 標頭與解析器要丟棄的 frame）、合成 session（單線、A 掉包、B 掉包、
  兩線都掉、加 refresh 頻道）與 16 輪隨機兩線切法。
- **並行模式**（兩埠同時、線速）：frame 依擷取時間上線，受線速限制往後排；rx 時間戳＝payload 實際進 FIFO 的時間，
  model 用同一組時間戳、同一順序。兩線切法相同（真實 feed）、時間差 0 ns／300 ns／1 µs／20 µs、各自掉包：送出的訊息與 model
  完全相同，**沒有任何 frame 被拒收**；B 線隨機重切（多數 B 封包部分重疊，必須逐 word 走過）也相同。過載（大量 hold、8 倍密度）
  時 FIFO 拒收整個 frame，檢查不卡住、不重複、不亂序、每個序號不是送出就是回報為 gap，且送出的每則訊息都等於 model 的同序號訊息。
- **延遲**（閒置、依序）：frame 最後一拍 → 最後一個事件 7 拍（≈ 22 ns @ 322 MHz），與封包大小無關；前面的訊息在 frame
  還在進來時就已送出。
- **吞吐**：依序送達的封包花「word 數＋約 4 拍」，重複封包在 frame 收完後約 5 拍；暫存（亂序）的封包要寫入再重放，word 花兩次。
  每埠 FIFO 2,048 words（8 KiB）。
- **植入錯誤**（`hw/tb/mutation_check.py`，一次植入一個、重建、跑 `--quick`）：部分重疊少跳一則、暫存複本升級條件錯、
  heartbeat placeholder 被當資料重放、heartbeat gap 原因沒回報、依序封包後不 drain、hold 逾時晚 1 µs、兩埠固定優先（不看時間戳）、
  丟 frame 時多丟下一個 frame 的一個 word、切割器跳過的訊息多一則、Add Order 價格位移錯一個 byte、2-byte 結尾當成完整 word、
  VLAN 沒有位移 payload——12 種都會被抓到。

RTL 與 C++ 的刻意差異：訊息結構錯誤（MsgSize < 4、超出 PktSize、訊息數不足）時 C++ 整包丟棄，RTL 是 cut-through、
已送出的訊息收不回，所以送到出錯處為止，再對沒送出的序號送一個 `MALFORMED [first, last]` 事件（testbench 直接檢查期望事件）；
結構正確的封包兩者完全相同。FIFO 拒收的 frame 計入 `cnt_fifo_overflows`。

資源（預設 4 頻道、MAXH 7）：slot 記憶體 NCH×(MAXH+1)+1 = 33 個 2 KiB slot（約 15 個 BRAM36），FIFO 每埠約 2 個 BRAM36。
尚未做：合成與時序收斂（slot 搜尋是對全部 slot 的組合邏輯，頻道多時要改成每頻道維護最小值）、MAC/PCS 與 CDC、DMA、
頻道 kind（refresh / DR / 零股）。簿引擎與整合見下一節。

```bash
# 需要 Verilator（5.020 測過）；找不到時 CMake 自動略過（-DOBL_WITH_RTL=OFF 可關掉）
./build/tb_omdc_frontend           # 完整版；--quick 是 ctest 用的較小版本
python3 hw/tb/mutation_check.py build frontend   # 前端的植入錯誤檢查（約 2 分鐘）
```

## OMD-C 簿引擎（`include/obl/hwmodel/`、`hw/rtl/book_engine.sv`、`hw/rtl/omdc_recovery.sv`、`hw/rtl/omdc_top.sv`）

規劃文件的第 3 階段：正規化事件 → 每檔證券（整股簿＋零股簿）的前 N 檔價位快照。
**硬體不維護價位內的排隊順序**：每個價位只記「總量＋筆數」，用逐筆委託（L3）訊息組出價量書。
OMD-C 的 Modify/Delete 只帶 OrderId、不帶價格，所以一定要有委託表（OrderId → 方向、價位、剩餘量）；能省的是佇列。
（軟體端同樣取捨的效能比較見結果 10。）

**規格：`hwmodel::BookEngine`**（`include/obl/hwmodel/book_engine.hpp`）是位元精確的 C++ 模型，RTL 逐筆照它做：

| 部分 | 內容 |
|---|---|
| 證券表 | SecurityCode（17 bit）→ slot；slot → {SecurityCode、spread table、頻道} |
| 價格 ↔ tick | 每張 spread table 最多 16 段；除法用倒數乘法 `(x·⌈2³²/step⌉) >> 32`，不在格點上、超出表、tick ≥ 2^tick_bits 都是 bad price |
| 委託表 | 兩張 2^B bucket × 4 way 的 cuckoo 表＋16 格 stash；hash 用 murmur3 fmix32；插入選較空的 bucket，兩邊都滿時做最多 16 次 kick（被踢的 way 由一個不歸零的計數器決定，完全可重現），還沒地方就進 stash；刪除時 stash 裡屬於該 bucket 的最低一筆搬回來（stash 會自己排空） |
| 世代編號 | 每個 slot 一個 12 bit 世代；每筆委託記下寫入時的世代，`valid` 且世代相同才算存在。清簿＝世代 +1（O(1)，不掃表），舊委託變成空位、之後被覆寫。同一 slot 清 4,096 次才會繞回（每天開盤前重設即可） |
| 價位 | 每邊每 tick 一格 {總量 mod 2^44、筆數 mod 2^20}；價格 0 是市價單：存進委託表、不上價位 |
| 事件 | Add/Add Odd、Modify（只有整股）、Delete/Delete Odd、Sequence Reset（清該頻道所有簿）、DR（1 清全部、2 全部 stale）、gap / malformed（該頻道 stale）；重複單、未知單、bad price、表滿都把該簿標 stale |
| RECOVERY（恢復級送來） | begin：該頻道的簿標 stale（照常發佈），然後該頻道進入 quiet（不發佈）；clear：清該頻道的簿；live：解除 quiet，該頻道每本簿無條件發佈一次 |
| 發佈 | 每個事件之後，前 N 檔或 stale 旗標有變的簿各發一筆快照（slot 由小到大、整股先於零股），沒變不發；quiet 頻道不發 |

`tests/test_hwmodel.cpp`：Part A 價位表全部價格的 tick 換算、定向規則、委託表容量（負載 80% 長時間 churn 沒有拒收、stash 最高 2；
90% 開始拒收），以及對軟體 L3 簿（`MapStdBook` + `BookAdapter`）的差分測試：合成 OMD-C session（單線、A+B 且 A 掉 3%）、深度 5／10，
**71,782 與 84,058 筆快照完全相同**。世代編號：清簿後同一 OrderId 不算重複、舊委託刪不到、stash 裡的舊世代委託不佔位。

**恢復級：`hwmodel::Recovery`**（`include/obl/hwmodel/recovery.hpp`）在前端事件與簿引擎之間，規則與軟體 `SnapshotSync` 相同
（快照可用條件、作廢、門檻），差別在結構：快照**不收集**，一邊收一邊直接套用到 quiet 中的簿，不能用就用 clear 丟掉——
所以只需要緩衝即時頻道的委託事件，不必緩衝快照。最多 4 組 refresh → 即時頻道：

| 情況 | 動作 |
|---|---|
| 即時頻道 gap / malformed（live）、盤中加入（第一則非 gap 的訊息不是 Sequence Reset）、DR 2 | 送 begin；之後即時委託事件進緩衝 |
| refresh 頻道的 Refresh Complete | 收集中且可用：重放緩衝裡 seq > `LastSeqNum` 的事件，送 live（seq = 最後套用的即時序號）；否則送 clear，從這裡開始收下一份 |
| refresh 頻道的委託事件（收集中） | 改成即時頻道的事件送進簿引擎 |
| refresh gap、DR 1 | 收集中的快照作廢 |
| 恢復中再 gap | 清空緩衝、門檻提高到 gap 結尾；緩衝滿：清空、門檻提高到該則序號 |
| 恢復中 Sequence Reset | 照送（清簿），送 live |

測試的性質是**無損等價**：同一份 session 有掉包＋refresh 時，每一筆非 stale 的快照都必須等於無損版本在同一個即時序號後的簿，
最後每本簿都和無損版本相同、頻道回到 live。五個情境（無損＋refresh、真 gap、盤中加入 30%、gap＋refresh 掉包、緩衝只有 2,500）
全部成立，例如真 gap 情境恢復 16 次（15 份快照太舊被略過）、refresh 掉包情境 9 份快照作廢。

**RTL：`book_engine.sv`**。一次處理一個事件（不需要 forwarding）：

```
IDLE → SEC（證券表）→ LOOK（兩個 bucket＋stash 比對、價格段）→ DEC（決定、委託表寫回、stash 排空）
     → [INS / KICK…] → LVL → LVL2（價位 RMW、L0/L1 bitmap）→ CACHE（前 N 快取更新）→ [RF0…RF3 補位] → PUB（寫回、發佈）
```

- 每邊價位：價位梯（每 tick {量, 筆數}）＋兩層 bitmap（L0：每 64 tick 一個 word；L1：哪些 L0 word 非空）。
  清簿只清 L1（lazy clear），L1 為 0 的 L0 word 與價位梯一律視為空。
- 每本簿一份前 N 快取（{tick, 價格, 量, 筆數}，就是上次發佈的內容）：新價位直接插入；快取滿時某檔被清空，
  就從 bitmap 找下一檔補上（同一個 L0 word → 否則 L1 最近的 word → 價位梯），最多 4 拍。
- 清簿：逐簿走一遍（每本簿 2–3 拍）發快照，委託表只把 slot 的世代 +1，不掃表。
- 每個事件的拍數：訂閱的委託事件約 9 拍（加補位 4 拍、每次 kick 3 拍），未訂閱的 2 拍；合成 session 平均 **4.8 拍／事件**。

驗證（`hw/tb/tb_book_engine.cpp`）：同一組設定與事件同時餵給 RTL 與 `hwmodel`，**快照序列（每個欄位、順序）與 15 個計數器完全相同**：

- 定向：上述每一條規則（含價格表上下界、段邊界、tick 2^15、SecurityCode ≥ 2^17 的別名、忽略的 op）；
- 隨機：Part A 多段價位表與寬幅一分錢表、價格跨段且分散（bitmap 跨 word 搜尋）、極小委託表（2×8／2×16 bucket：大量 kick、stash 滿、表滿）、
  未知／重複單、方向不符、清簿與 stale；
- 合成 OMD-C session（經 `omdc::Arbiter`、單線與兩線有 gap），深度 1／3／5／10。
- RECOVERY：定向（begin 之後 quiet、clear 之後同一 OrderId 重新新增、clear 掉的委託刪不到、連續 clear、live 重複、未知 aux），
  隨機串流裡也混入三種 RECOVERY。
- 植入錯誤：插入平手的選邊、最低空 way、kick 計數、kick 上限、第二個 hash 常數、stash 排空與其順序、價格段上界、tick 範圍、
  SecurityCode 高位、Modify/Delete 用事件的方向、Modify 扣筆數、市價單上價位、補位搜尋（起點 tick、起點 word）、補位條件、
  清簿漏清 L1、清簿／標 stale 的發佈條件、清簿沒有加世代、舊世代算存在、begin 沒進 quiet、live 沒解除 quiet、
  quiet 頻道照發、live 只發非 stale 的簿——**25 種全部抓到**。

**RTL：`omdc_recovery.sv`**，與 `hwmodel::Recovery` 逐筆相同。一次處理一個輸入事件，把它引起的事件依序經一格輸出暫存器
送出後才收下一個；重放（每筆約 2 拍＋簿引擎的時間）期間所有頻道都等在 event FIFO 裡。這樣簿引擎看到的事件順序和模型完全一樣，
委託表佈局（kick 計數、bucket）也就一樣。每組一塊 2^`REC_AW` 筆的緩衝（預設 4,096）。

驗證（`hw/tb/tb_omdc_recovery.cpp`）：隨機事件流（即時頻道 0–3、refresh 頻道 4–6、未管理頻道 7；委託事件、gap、malformed、
Sequence Reset、DR、`LastSeqNum` 落在即時序號附近的 Refresh Complete，包括 `LastSeqNum + 1` 溢位）、緩衝只有 16 筆、
簿引擎端隨機 backpressure，**輸出事件序列、13 個計數器、各組 live 旗標完全相同**；四組設定各 30,000 筆（完整版 300,000）。
植入錯誤：可用條件的 +1、門檻差一、重放保留 `LastSeqNum` 那一筆、live 的 seq、緩衝早一格滿、恢復中 gap 沒清緩衝、
DR 1 沒作廢、DR 2 只處理第一組、Sequence Reset 也算盤中加入、快照委託沒改頻道、live 時套用 refresh、
恢復中 Sequence Reset 沒送 live——**12 種全部抓到**。

**整合：`omdc_top.sv`** = 前端 → event FIFO（512 筆，只收簿引擎與恢復級用得到的事件）→ 恢復級 → 簿引擎。
FIFO 滿時丟事件；從第一次丟棄起，到出現「有空位且沒有新事件」的一拍之前都繼續丟，然後排入一個等同 DR status 2 的標記
（全部簿 stale、每組 refresh 開始恢復），放在保留的頻道 2^CH_W − 1，與前後事件保持順序，所以掉過訊息之後不會有簿看起來是正確的；
有 refresh 頻道時簿會自己恢復。`cfg_pause` 讓簿引擎與恢復級暫停（軟體改表時用），事件在 FIFO 排隊。

驗證（`hw/tb/tb_omdc_top.cpp`）：MAC frame 進、快照出，對照 C++ 全鏈 `omdc::Arbiter → OmdcEventSink → hwmodel::Recovery → hwmodel::BookEngine`：

| 情境 | 結果 |
|---|---|
| 序列（一次一個 frame）：單線；A+B 各掉 3%＋0.2% 兩線同時掉（真 gap） | 快照完全相同（含時間戳） |
| 兩埠線速、B 線同切法、各掉 4%，深度 5／10 | 快照完全相同（時間戳除外）；沒有 frame 被拒、沒有事件被丟；FIFO 最高 217／512；簿引擎忙碌 22% |
| 線速中暫停簿引擎約 25 萬拍 | FIFO 滿、丟 497 筆、1 個標記；標記之前與模型相同，標記時每本簿保持原內容並轉 stale，之後沒有非 stale 的快照 |
| 序列，加 refresh 頻道：真 gap；盤中加入 30%＋refresh 掉包 | 快照與恢復計數器完全相同（含時間戳）；各恢復 3／2 次 |
| 兩埠線速，加 refresh 頻道、真 gap | 快照完全相同（時間戳除外）；完整版裡 refresh 批次緊跟即時封包的 burst 讓前端拒收 11 個 frame，都不影響結果（模型看得到這些 frame，快照仍相同） |
| 線速中暫停簿引擎，加 refresh 頻道（無其他掉包） | 標記觸發恢復；5,943 筆非 stale 快照**全部等於無損的簿**，最後每本簿都回到正確且非 stale |

植入錯誤：FIFO 過濾掉 gap、過濾掉 Refresh Complete、丟棄後沒記住（沒有標記）、標記誤用 DR status 1——4 種全部抓到。
結論：在合成資料上，簿引擎比前端快得多（前端開始拒收 frame 時簿引擎才忙 40% 左右），瓶頸在前端與線速。

尚未做：合成與時序收斂（價格段搜尋、倒數乘法、cuckoo hash 都還是單拍組合邏輯，要切 pipeline）、委託表容量放大（URAM／外部記憶體，§4.7）、
快照 DMA、RTS 補洞。恢復級的重放會擋住所有頻道：量產時 event FIFO 要放大（或放外部記憶體），或改成不阻塞的重放
（那時委託表佈局會和模型不同，驗證要改成比較簿的內容而非事件順序）。

```bash
./build/tb_book_engine      # 簿引擎 vs hwmodel；--quick 是 ctest 用的較小版本
./build/tb_omdc_recovery    # 恢復級 vs hwmodel::Recovery
./build/tb_omdc_top         # frame → 快照，整條路徑
python3 hw/tb/mutation_check.py build book   # 只跑簿引擎的植入錯誤（frontend / book / rec / top，省略 = 全部）
```

## 合成資料模型（`include/obl/sim/generator.hpp`）

- 事件比例預設 add 45% / delete 38% / modify 7% / replace 5% / execution 5%
- 新單離對手 best 的距離 ~ geometric(0.3) tick，1% 落在 200–3200 tick 外（製造深而稀疏的尾巴）
- Symbol 活躍度 Zipf 分佈；每個 symbol 有穩態掛單量目標；價格對錨點均值回歸，不會交叉
- OrderID 不連續（模擬 OMD-C）；modify 有保留/失去排隊位置兩種（PositionChange）
- 生成器自帶 shadow book，測試會驗證所有訊息都引用存在的委託

## 結果（2026-10-01，合成資料）

5M 訊息、300 symbols、結束時約 30 萬筆掛單；4 vCPU Xeon @ 2.1GHz 雲端 VM。
**同一設定重跑差 10–15%**，以下只把超出雜訊的差異當結論。完整輸出：`results/2026-10-01_alloc_sweep_synth5m.txt`
（`--repeat 5 --prefetch 4`，6 種 allocator 設定 × 11 變體，所有變體 checksum 一致）。

glibc（無 THP）的 best-of-5，ns/event：

| variant | 一般 replay | prefetch k=4 | dRSS MB |
|---|---|---|---|
| std::map + unordered_map | 350 | 315 | 47 |
| std::map + open_addressing | 175 | 130 | 64 |
| std::map(pool alloc) + open_addressing | 174 | 143 | 53 |
| absl::btree_map + open_addressing | 165 | 124 | 55 |
| sorted_vector(linear) + open_addressing | 147 | 103 | 37 |
| sorted_vector(binary) + open_addressing | 175 | 112 | 37 |
| sorted_vector_soa(linear) + open_addressing | 150 | 103 | 74 |
| dense_array + open_addressing | 144 | 104 | 132 |
| dense_array + unordered_map | 338 | 292 | 121 |
| dense_array + ankerl::unordered_dense | 197 | 138 | 124 |
| dense_array + absl::flat_hash_map | 150 | 109 | 122 |

觀察：

1. **Order index 影響最大**：`std::unordered_map` 比 open addressing / absl 慢約 2 倍；
   ankerl 慢 20–30%（value 存在獨立 dense 陣列，erase 要搬最後一筆，多一次 cache miss）。
   自寫 open addressing 與 absl Swiss table 在雜訊內打平。
2. **Software prefetch 是這輪最大的單一改善**：k=4 在所有變體都快 25–30%，因為成本主要是 order/index 的 cache miss，
   而封包內多筆訊息讓 handler 本來就能往前看。
3. **價位容器之間差距小（~15%）**：線性搜尋的 sorted vector 與 dense array 最好；B-tree 比紅黑樹好約 5–10%；
   SoA 與一般 sorted vector 在這個資料（每邊約 50–100 個價位、活動集中在 best 附近）沒有可量測差異；
   二分搜尋比線性慢，因為要找的價位幾乎都在尾端附近。
4. **Allocator 幾乎沒差**：hot path（order pool + open addressing）本來就不 malloc，只有 map node 會配置；
   glibc / jemalloc / mimalloc 的差異都在雜訊內。pool allocator 對 std::map 也沒有可量測改善。
   記憶體方面 jemalloc 的 RSS 最低（vector 類 28 MB vs glibc 37 MB）。
5. **Transparent huge pages**：glibc + THP（`GLIBC_TUNABLES=glibc.malloc.hugetlb=1`，確認有 ~500 MB 落在 huge page）
   讓多數變體快 5–10%（TLB miss 減少），接近雜訊上緣；jemalloc/mimalloc 開 THP 無一致差異。
   （mimalloc 的 dRSS 出現負值是因為它會歸還前一輪釋放的記憶體，該欄不可直接比較。）

結論：目前最佳組合是 **dense_array 或 sorted_vector(linear) + open addressing + prefetch + THP**，約 95–100 ns/event。
下一步要再往下壓，重點在減少每筆事件的 cache miss 數（order 節點與 index 合併、per-symbol 小 index 等），而不是換 allocator。

## 結果 2：減少 cache miss（32B order 節點、compact index）

方法：把前一個 commit 編成 baseline，與新版**交錯**各跑兩次（A B A B，`--repeat 5 --prefetch 4`），
降低 VM 雜訊的影響。原始輸出：`results/2026-10-01_node32_compact_ab.txt`。

| 改動 | 無 prefetch | prefetch | 結論 |
|---|---|---|---|
| Order 節點 40B → 32B、32B 對齊（不跨 cache line） | 各變體 ±10% 兩個方向都有 | 同左 | **無可量測差異** |
| `compact_fp(8B)` index（fingerprint + pool index，用 order 節點驗證 key） | dense_array：**111–122 ns** vs open addressing 133–195 ns | 100–104 ns vs 92–108 ns | 無 prefetch 時穩定快 **15–20%**；有 prefetch 時打平 |
| sorted_vector(linear) + compact | 114–120 ns | 106–116 ns | RSS 最低（26 MB） |

Prefetch 距離掃描（dense_array）：k=1 只有部分效果；k=2–16 都在 92–107 ns，k=32 開始變差。

解讀：

- Compact index 把 index 從 16 MB 縮成 8 MB（每條 cache line 8 個 slot），沒 prefetch 時 index miss 變少，所以快。
  有 prefetch 時 index miss 已被隱藏，兩者收斂到同一個 ~95–105 ns 的底。
- 一開始 compact + prefetch 反而沒變快：第二階段 prefetch 呼叫 `find()`，而 compact index 驗證 key 要讀 order 節點，
  prefetch 自己就卡在它要預取的 miss 上。加了不驗證的 `peek()` 專給 prefetch 用之後才恢復。
- 剩下的底推測來自 FIFO 雙向鏈結：刪單時要改前後鄰居節點（`prev`/`next`），那是兩條沒被 prefetch 的隨機 cache line。

測試補強：random 差分測試改成每個 symbol 各自編 order id（同一個 id 同時存在多個 symbol，符合 OMD-C 語意），
並加了 4-bit fingerprint 的變體強制碰撞。原本的測試抓不到「compact index 只比 id 不比 symbol」這個植入的 bug，補強後抓得到。

## 結果 3：FIFO 佇列結構（intrusive list vs 每價位陣列）—— 負面結果

假設：刪單要改前後鄰居節點（兩條隨機 cache line），是剩下成本的主因。
做法：`L3Book` 新增第三個模板參數 `Queues`：`ListQueues`（原本的雙向鏈結）或 `VectorQueues`
（每個價位一個 pool index 陣列，刪單只寫 tombstone，tombstone 過半時壓縮並改寫存活 order 的位置）。
`obl_bench --latency` 新增**依事件類型**的延遲（扣掉 rdtsc 本身成本）。原始輸出：`results/2026-10-01_vector_queue.txt`（跑兩次）。

| dense_array + compact_fp | ns/event | remove（mean） | add（mean） |
|---|---|---|---|
| ListQueues | 117–139 | 194–209 | 111–115 |
| VectorQueues | 174–181 | 275–319 | 122–142 |

**假設不成立**：VectorQueues 全面較慢（所有搭配都是）。原因判斷：

1. 合成資料最熱的價位約有 3,400 筆掛單，`slots[pos]` 本身就是大陣列裡的一條隨機 cache line，和碰鄰居節點差不多貴。
2. 壓縮時要改寫每個存活 order 節點的位置（存活至少一半），攤提下來每次刪單約多一次節點 miss。
3. 依類型拆解：remove ≈ add + ~90 ns，大約正好一次 miss——也就是 order 節點本身。這是查到 order 後一定要讀的，
   prefetch 正是在藏這個 miss，所以 prefetch 後的 ~95–105 ns 已接近這個資料規模下的底。

保留 `VectorQueues` 作為對照。注意：真實行情最熱價位的掛單數可能遠少於合成資料，到時候結論可能不同，要用真實樣本重測。

## 結果 4：真實資料（NYSE XDP 2019-01-22 樣本）

資料：`ftp.nyse.com/Real Time Data Samples/NYSE XDP/NYSE_IBF/` 全部 21 個小時檔（channel 89–100、A 線，約 760 檔證券），
依序串接處理：1,417 萬筆訊息，0 gap、0 malformed、0 短訊息、0 unknown-order、收盤後 book 清空。
原始輸出：`results/2026-10-01_nyse_20190122_real.txt`（`--repeat 3 --prefetch 4 --latency`）。

```bash
./build/obl_dump  data/nyse_ibf/*.gz --profile 1000000   # book 形狀、crossed/locked、新單落點分佈
./build/obl_bench data/nyse_ibf/*.gz --repeat 3 --prefetch 4 --latency
```

**真實資料抓到的 bug**：這個版本的 feed 中，所有 Replace 的 side byte、所有 Modify 的 PositionChange/side 都是 0。
原本 decoder 把非 `'S'` 一律當 Buy，被 replace 的賣單變成買單，30–50 檔證券整天 crossed。
修正：Replace 沒有 side 時沿用原委託的 side；Modify 依交易所規則判斷優先權（價格不變且數量沒增加才保留）。修正後 0 crossed。

**真實 book 的形狀**（`--profile`）：同時掛單約 3–4.6k 筆、約 320 檔有掛單、每邊平均 3.5 個價位、
最佳價位掛單數中位數 1（p99 約 10）；新單 56% 掛在 best、23% 改善 best、12% 在 1 cent 外。
事件比例 add 47.7% / delete 47.4% / modify 4.0% / execution 0.5% / replace 0.4%。

| variant | ns/event | prefetch k=4 | dRSS MB |
|---|---|---|---|
| sorted_vector(linear) + open_addressing | **48.2** | 63.1 | 5.6 |
| sorted_vector(linear) + compact_fp | **48.5** | 61.5 | 5.4 |
| sorted_vector(linear) + compact_fp + vector_queue | 50.5 | 62.2 | 6 |
| sorted_vector_soa(linear) + open_addressing | 51.1 | 64.0 | 11.7 |
| absl::btree_map + open_addressing | 54.7 | 71.4 | 5.3 |
| sorted_vector(binary) + open_addressing | 59.3 | 70.2 | 5.6 |
| std::map(pool alloc) + open_addressing | 62.2 | 76.6 | 11.4 |
| std::map + open_addressing | 65.3 | 85.8 | 11.3 |
| dense_array + compact_fp | 81.6 | 99.3 | 589 |
| std::map + unordered_map | 87.5 | 91.3 | 11.6 |
| dense_array + open_addressing | 90.0 | 93.0 | 587 |

與合成資料的結論比較：

1. **整體快 2–4 倍**：真實 book 很小（數千筆掛單），幾乎全在 cache 裡，cache miss 不再是主角。
2. **名次翻轉**：sorted_vector(linear) 最好（每邊只有 ~3.5 個價位，線性掃描幾乎一步到位）；
   **dense_array 變最差之一、RSS 590 MB**——因為用 symbol mapping 的 MPV 當 tick：價格 scale 6、MPV=100 表示 $0.0001，
   但 $1 以上實際價格格點是 $0.01（100 倍），陣列變得很稀疏、視窗不停擴張，對 cache 很不友善。這是 tick 設定問題，不是結構本身。
3. **Prefetch 反而變慢 25–30%**：資料已在 cache，prefetch 只剩額外的 index 查找成本。
4. **Index 差異縮小**：compact 與 open addressing 打平（index 很小），`std::unordered_map` 仍明顯較慢。
5. **vector_queue 與 list 打平**：最佳價位通常只有 1 筆，佇列結構幾乎無影響。

結論：**資料結構的最佳選擇取決於 book 的形狀**。合成資料（深 book、30 萬筆掛單）偏向 cache-miss 主導，
真實樣本（淺 book、數千筆）偏向指令數主導。之後的實驗以真實資料為主，合成資料要先依上面的分佈校準。

## 結果 5：熱門商品真實資料（Nasdaq TotalView-ITCH 5.0，2025-12-08）

資料：`emi.nasdaq.com/ITCH/Nasdaq ITCH/S120825-v50.txt.gz`（8.8 GB，6.5 億筆訊息，0 筆長度不符）。
取當天委託訊息最多的 20 檔：QQQ、NVDA、SPY、GOOGL、TSLA、GOOG、IWM、DIA、SOXL、SQQQ、TQQQ、NVDL、NFLX、PLTR、IVV、
SOXX、VOO、FBTC、IBIT、AMD，共 9,519 萬筆事件；replay 後 0 unknown-order、0 crossed、收盤 book 清空。
原始輸出：`results/2025-12-08_itch_top20.txt`（`--repeat 2 --prefetch 4 --latency`）。

```bash
./build/obl_itch data/itch/S120825-v50.txt.gz scan --top 25
./build/obl_itch data/itch/S120825-v50.txt.gz extract --top 20 --out data/itch/top20.ev --profile 8000000
./build/obl_bench --events data/itch/top20.ev --repeat 2 --prefetch 4 --latency
```

Book 形狀：同時約 **54 萬筆**掛單、每邊平均約 **1,900 個價位**（最多 7,400）、best 價位掛單數中位數 3–4；
新單 45% 掛在 best、17% 在 10 分錢以外（3.4% 超過 2 美元）。事件：add 36.7% / delete 35.0% / **replace 25.7%** /
execute 2.2% / cancel 0.4%。

| variant | ns/event | prefetch k=4 | p50 | p99 | p99.9 |
|---|---|---|---|---|---|
| dense_array + ankerl::unordered_dense | **125.1** | 124.1 | 87 | 565 | 1250 |
| dense_array + compact_fp(8B) | 130.5 | 141.1 | 107 | 516 | 1740 |
| dense_array + absl::flat_hash_map | 134.4 | 129.7 | 118 | 527 | 1264 |
| dense_array + open_addressing | 139.8 | **117.0** | 125 | 546 | 2856 |
| dense_array + open_addressing + vector_queue | 170.6 | 132.3 | 136 | 653 | 3209 |
| absl::btree_map + open_addressing | 193.9 | 157.8 | 207 | 713 | 3042 |
| std::map(pool alloc) + open_addressing | 214.0 | 192.7 | 218 | 976 | 3655 |
| std::map + open_addressing | 227.7 | 189.1 | 224 | 978 | 3924 |
| sorted_vector(binary) + open_addressing | 236.8 | 193.7 | 218 | 946 | 3841 |
| sorted_vector(linear) + open_addressing | 325.9 | 252.3 | 220 | 1877 | 6360 |
| dense_array + unordered_map | 379.4 | 377.1 | 228 | 1497 | 5770 |
| std::map + unordered_map | 464.4 | 459.2 | 377 | 1875 | 8948 |

觀察：

1. **名次再次翻轉**：深 book（每邊上千價位）時 **dense_array 最好**（O(1) 找價位，tick 已改成一分錢），
   在淺的 NYSE 樣本上最好的 `sorted_vector(linear)` 在這裡掉到倒數（要線性掃過大量價位；replace 平均 683 ns，
   因為新價位常離 best 很遠）。二分搜尋版本好很多（237 ns），B-tree 是樹狀結構裡最好的（194 ns）。
2. **Index**：`ankerl::unordered_dense` 在這份資料最好（合成資料上反而最慢）；compact / absl / open addressing 差距在 10% 內；
   `std::unordered_map` 仍慢約 3 倍。
3. **Prefetch 在大資料上有效**：open addressing 搭配時快 15–25%（dense_array 140 → 117 ns，全場最快），
   但對 compact（驗證 key 時仍要讀節點）、ankerl（沒有 prefetch API）幾乎無效。
4. **vector_queue 仍然較慢**（171 vs 140 ns），結論與合成資料一致。
5. 尾端延遲：dense_array 系列 p99 約 520–650 ns；std 容器 p99 約 1–1.9 µs、p99.9 達 4–9 µs。

**三份資料的總結**：沒有單一最佳結構。

| 資料 | 每邊價位 | 最佳 | 次佳 |
|---|---|---|---|
| NYSE 2019 樣本（ETF 為主、淺） | ~3.5 | sorted_vector(linear) 48 ns | sorted_vector_soa 51 ns |
| 合成資料（深、30 萬掛單） | ~80 | dense_array + compact 111–122 ns | dense_array + OA 130–145 ns |
| Nasdaq 熱門 20 檔（很深、54 萬掛單） | ~1,900 | dense_array + OA + prefetch 117 ns | dense_array + ankerl 125 ns |

B-tree 兩邊都不是第一但都不差，是最「穩」的通用選擇；若要兩種情況都最快，下一步可以做混合結構
（best 附近用小陣列/稠密視窗，遠端價位放 B-tree 或排序陣列）。
注意：NYSE 樣本的 dense_array 是在 tick 修正前測的，需用一分錢 tick 重測。

## 結果 6：最終比較與推薦方案

這一輪做的改動：

- **dense_array 改用一分錢 tick**（`--tick cent`，預設）：NYSE 樣本從 90 ns / 587 MB 變成 48 ns / 36 MB。
  先前「dense_array 有大量 overflow 配置（0.14 次/事件）」的說法是測試設定錯誤造成的（那次只載入中段的小時檔，
  缺少 symbol mapping，tick 退回 1）；正確設定下 overflow 只有 0.003–0.005 次/事件。
- **混合結構**：`ArrayLevels` 的視窗上限、遠端容器、名稱改為模板參數，並加入**重新置中**（較好的價格落在已滿的視窗外時，
  把視窗移過去）與依價格範圍搬移；新增 `hybrid(4K window+btree)`、`hybrid(1K window+btree)`。
- **Replace 原地處理**：沿用同一個 order 節點，只換 index key，重新排到該價位隊尾；價格不變時不刪除/重建價位。
- **自適應 prefetch**：`--prefetch-min-orders N`，掛單數少於 N 時不 prefetch（小 book 在 cache 裡，prefetch 只有成本）。

三份資料、18 個變體、同一版程式（`results/final_*.txt`；NYSE 與合成資料 `--repeat 3`，ITCH `--repeat 2`；
prefetch k=4、門檻 5 萬筆）。每格為「一般 / 自適應 prefetch」ns/event；最後一欄是三份資料相對各自最佳值的幾何平均（1.000 = 每份都最快）。

| variant | NYSE 2019（淺） | 合成（中） | Nasdaq 熱門 20 檔（深） | 綜合 |
|---|---|---|---|---|
| **dense_array + open_addressing** | 48.0 / 50.3 | 143.7 / **97.5** | 117.5 / **98.8** | **1.028** |
| hybrid(4K window+btree) + open_addressing | 46.7 / 51.3 | 145.8 / 100.6 | 121.7 / 103.2 | 1.045 |
| hybrid(1K window+btree) + open_addressing | 48.4 / 53.2 | 131.6 / 97.2 | 141.8 / 114.6 | 1.082 |
| dense_array + compact_fp(8B) | 52.1 / 49.9 | 122.5 / 102.8 | 109.8 / 117.2 | 1.098 |
| dense_array + absl::flat_hash_map | 52.6 / 53.0 | 157.4 / 110.5 | 112.0 / 109.4 | 1.144 |
| dense_array + ankerl::unordered_dense | **44.6** / 48.3 | 189.0 / 154.9 | 106.3 / 106.8 | 1.200 |
| absl::btree_map + open_addressing | 61.5 / 60.3 | 158.4 / 105.5 | 188.8 / 147.7 | 1.302 |
| sorted_vector(linear) + open_addressing | 48.2 / 51.1 | 156.4 / 96.5 | 286.2 / 242.5 | 1.384 |
| std::map + open_addressing | 63.6 / 66.9 | 161.3 / 122.0 | 203.4 / 177.2 | 1.479 |
| std::map + unordered_map | 89.1 / 90.3 | 370.3 / 343.2 | 417.6 / 424.0 | 3.108 |

### 推薦方案

**`dense_array`（一分錢 tick、std::map overflow）+ `open_addressing` index + intrusive FIFO list + 自適應 prefetch（k=4，掛單 ≥ 5 萬筆才啟用）**

- 三份資料綜合最佳（1.028）：淺 book 與最佳差 8% 以內（44.6 vs 48.0），中、深 book 都是第一或並列第一（97.5、98.8 ns）。
- 尾端延遲也在前段：p99 160 / 580 / 497 ns（三份資料）。
- 記憶體：NYSE 36 MB、Nasdaq 熱門 20 檔約 150 MB；需要更省時改用 `hybrid(4K window+btree)`（綜合 1.045，只慢約 2%）。
- 實作要點：tick 用實際價格格點（不要用 MPV）；index 用 open addressing 或 compact（compact 不開 prefetch 時更好）；
  排隊用 intrusive list（vector_queue 在三份資料都較慢）；`std::unordered_map` 一律避免（慢 2–3 倍）。

沒有入選的原因：

- `sorted_vector(linear)`：淺 book 很好，但深 book（每邊上千價位）慢 2.5 倍，p99 到 1.7 µs。
- B-tree / std::map：各種資料都穩定但都不是前段（綜合 1.30 / 1.48）。
- `ankerl::unordered_dense`：淺、深都很好，但在合成資料（大量隨機刪單）明顯變慢，且沒有 prefetch 介面。
- `vector_queue`：三份資料都比 intrusive list 慢。
- 換 allocator：熱路徑幾乎不配置記憶體，影響在雜訊內。

Replace 原地處理的效果：樹與排序陣列類的 replace 快 10–17%（std::map 369 → 305 ns）；dense_array 本來建立/刪除價位就是 O(1)，
在雜訊內沒有差別。

## 結果 7：爆量封包內的延遲（Nasdaq ITCH 熱門 20 檔，模擬封包）

問題：行情劇烈波動時一個封包帶 30–40 筆訊息，封包後段的訊息要等前面全部處理完，p99 被拉高。

封包重建（`obl_itch extract` 同時輸出 `.pkt`）：ITCH 樣本檔沒有 MoldUDP64 封包資訊，所以用整天的完整訊息流近似——
同一撮合時間戳的連續訊息放同一封包，上限為 MoldUDP64 payload（1,452 bytes），再只保留這 20 檔的訊息。
結果：9,376 萬個封包，99.5% 只有 1 筆；**≥20 筆的封包 11,559 個，最多 46 筆**。

`obl_burst` 逐封包重播，每筆訊息的延遲 = 從開始處理該封包到這筆訊息的結果被「發佈」（讀該檔最佳買賣價寫入輸出 ring，
可再加 `--publish-ns` 模擬下游工作）。比較四種做法（dense_array + open addressing）：

- **per-message**：處理一筆、發佈一筆
- **prefetch**：整包往前看，滾動兩階段 prefetch（index 提前 2K 筆、order 節點提前 K 筆，K=8）
- **conflate**：整包處理完，每檔受影響的股票只發佈一次
- **prefetch + conflate**：兩者一起

≥20 筆封包的**最後一筆**與**第一筆**延遲 p50（µs，三次執行的範圍；原始輸出 `results/2025-12-08_itch_top20_burst_runs2-3.txt`）：

| 做法 | 最後一筆（發佈只有寫 BBO） | 第一筆 | 最後一筆（每次發佈 +100 ns 下游） | 第一筆 |
|---|---|---|---|---|
| per-message | 6.3–7.3 | 0.13–0.17 | 10.5–11.3 | 0.30–0.32 |
| prefetch | 3.7–4.6（−35~45%） | 0.29–0.34 | 8.1–8.5（−25%） | 0.46–0.49 |
| conflate | 4.1–5.0（−30%） | = 最後一筆 | 4.4–5.3（−55%） | = 最後一筆 |
| **prefetch + conflate** | **2.7–3.6（−50~57%）** | = 最後一筆 | **3.0–4.0（−65~70%）** | = 最後一筆 |

- 所有訊息整體的 p50 幾乎不變（99.5% 的封包只有 1 筆），改善集中在爆量封包——正是 p99 的來源。
- **prefetch** 在爆量時效果比平時大：大單掃過多個深價位時，要碰的 order 和 index 多半不在 cache，整包往前預取正好讓這些 miss 重疊。
- **conflate** 的效益和下游成本成正比：下游每次 100 ns 時，40 筆省下約 39 次發佈。代價是**封包第一筆要等整包處理完**
  （0.15 µs → 3–5 µs），只看最後一筆的話是大幅改善，看第一筆則變差。
- **限制**：這些爆量封包只有約 1.15 萬個，p99 由最差的約 115 個封包決定，在這台 VM 上每次執行差到數倍（12–170 µs），
  **p99 無法在這裡可靠量測**，以上只用 p50 下結論；p99 需要在實體機（隔離核心、固定頻率）上量。

## 結果 8：五檔優先（view-first）——先發佈前五檔，再更新 L3

情境：handler 維護 L3 book，前五檔有變化時把買賣各五檔的 snapshot 傳給策略。爆量封包（30–40 筆）後段的訊息延遲高。

做法（`include/obl/book/depth_view.hpp` 的 `ViewFirstEngine`）：

1. **快速路徑（逐筆）**：只更新每檔股票快取的前 N 檔（N=10 或 32）——新增單直接用訊息裡的價格/數量；刪單/成交/改量
   要查表＋讀委託節點才知道價格，但**不動** L3 的排隊鏈結與價位容器。同一封包裡重複出現的委託透過封包內 overlay
   看到前面訊息的效果。
   - **立即補位**：快取掉到不足五檔、又可能有更深價位時，當下就把它補滿：快速路徑期間 L3 仍是「本封包開始前」的狀態，
     所以快取外的價位 = 封包前 L3 該價位 + 本封包 overlay 在該價位的變化（原本在 L3 的委託扣掉原價原量、還活著的委託
     加上現價現量；封包內出現過 ClearSymbol 則不採用封包前的 L3）。
   - 前五檔有變化就立刻發佈——**每筆訊息都立即拿到正確的前五檔，不會發出不完整的五檔，也不會跳過任何中間狀態**。
2. **延後**：整包的 L3 更新照原本流程做（快速路徑查過的資料已在 cache）。
3. 保底：若補位後仍無法確定前五檔（理論上不會發生），等 L3 更新完再從 L3 重建；測試要求這條路徑的計數為 0。

正確性（`tests/test_view.cpp`）：另一份參考 book 逐筆更新、前五檔變了就發佈；引擎發佈的 snapshot **序列必須與參考完全相同**
（內容、順序都一樣：沒有錯的、沒有漏的、沒有亂序的）。涵蓋深 book、薄 book（同封包重複委託、ClearSymbol、頻繁補位）、
6 檔快取（補位極頻繁）與手寫的「封包中 ClearSymbol 之後補位」情境，並要求保底路徑計數為 0。植入的 bug（筆數沒扣、
跳過 overlay、快取滿了沒標記、不補位、補位漏扣封包前委託、邊界價位重複計算、ClearSymbol 後誤用舊 L3 等）全部會被抓到。

> 第一版的補位是「等 L3 更新完再補」：期間該股票的訊息延後決定、中間狀態被跳過（發出的內容正確，但會漏掉中間狀態）。
> 已改為上面的立即補位。第一版的輸出保留在 `results/2025-12-08_itch_top20_viewfirst_top5_old-deferred-refill.txt`。

比較方式（`obl_burst --top5`）：所有做法都是「前五檔變了才發佈」；傳統做法每筆更新 L3 後從 L3 取前五檔比較。
Nasdaq ITCH 熱門 20 檔、模擬封包、≥20 筆的爆量封包 p50（同一次執行內比較；快取 32 檔／10 檔兩次執行，
原始輸出 `results/2025-12-08_itch_top20_viewfirst_top5_depth{32,10}.txt`）：

| 做法 | 所有訊息 | 爆量封包最後一筆 | 爆量封包第一筆 | 整包完成（含延後的 L3） |
|---|---|---|---|---|
| 逐筆更新 L3 + 發佈 | 205–212 ns | 7.0–7.5 µs | 195–202 ns | 7.0–7.5 µs |
| 整包 prefetch | 204–219 ns | 4.9–5.5 µs | 335–372 ns | 4.9–5.5 µs |
| 通知合併 | 234–235 ns | 4.3–4.5 µs | = 最後一筆 | 4.4–4.6 µs |
| prefetch + 通知合併 | 233–240 ns | 3.1–3.3 µs | = 最後一筆 | 3.3–3.4 µs |
| **五檔優先** | **82–91 ns** | **1.6–1.9 µs（−75%）** | **75–93 ns** | 5.4–6.2 µs |
| 五檔優先 + prefetch | 87–93 ns | 2.2–2.4 µs | 289–301 ns | 5.0 µs |
| 五檔優先 + 通知合併 | 85–93 ns | 1.1–1.5 µs | 0.8–1.1 µs | 5.3–5.8 µs |
| 五檔優先 + prefetch + 合併 | 90–96 ns | 1.4–1.8 µs | 1.0–1.4 µs | 4.1–4.6 µs |

補位次數：10 檔快取 106,486 次、32 檔快取 4,581 次（9,519 萬筆訊息），全部當下完成，延後決定的訊息 0 筆；
立即補位很便宜，兩種深度的 p50 沒有實質差別。

解讀：

- **策略拿到正確前五檔的時間縮短約 2.3–4.5 倍**：所有訊息 p50 從約 210 ns 到約 85 ns；爆量封包最後一筆從 7.0–7.5 µs
  到 1.6–1.9 µs，第一筆也更快（不像通知合併要等整包）。
- **總工作量沒有變少**：整包完成時間（含延後的 L3）介於逐筆與 prefetch 之間。如果爆量封包連續到達、中間沒有空檔，
  延後的 L3 工作會變成下一個封包的排隊延遲——這時搭配 prefetch 較好。
- **五檔優先 + prefetch** 的 p50 稍差（快速路徑本身已很精簡），但爆量封包 p99 在每次執行都較低（約 6–9 µs vs 18–19 µs）；
  p99 在這台 VM 不可靠，需在實體機確認。
- 需要每筆委託資訊（L3）的下游不受影響：L3 在同一個封包內就更新完成。

## 結果 9：五檔優先之下，快取深度與價位結構的影響

原始輸出：`results/cache_depth_and_levels/`（Nasdaq ITCH 熱門 20 檔、模擬封包、≥20 筆爆量封包；各為單次執行，VM 雜訊約 10–15%）。

**快取深度**（只發佈前五檔；dense_array + open addressing，五檔優先）：

| 快取檔數 | 補位次數 | 所有訊息 p50 | 爆量最後一筆 p50 | 爆量第一筆 p50 | 整包完成 p50 |
|---|---|---|---|---|---|
| 5 | 3,154,638 | 74 ns | 1.52 µs | 61 ns | 5.5 µs |
| 10 | 106,486 | 81 ns | 1.63 µs | 78 ns | 6.5 µs |
| 16 | 27,216 | 81 ns | 1.66 µs | 84 ns | 6.0 µs |
| 32 | 4,581 | 89 ns | 1.90 µs | 99 ns | 6.7 µs |

- 多存幾檔當緩衝確實讓補位大幅減少（5→10 檔少 30 倍），但**立即補位本身很便宜**（走幾個封包前的 L3 價位＋本封包 overlay），
  所以 5 檔與 10 檔的延遲在雜訊內；32 檔反而稍慢（插入/刪除要搬移的資料變多）。
- 建議 **10 檔**：延遲與 5 檔相當，補位次數少 30 倍，對補位成本較高的情況（例如價位結構走訪較慢、封包內 overlay 很大）較穩。

**價位結構**（快取 10 檔；都搭配 open addressing，只換價位容器）——傳統逐筆做法 vs 五檔優先：

| 價位結構 | 逐筆：爆量最後一筆 p50 | 五檔優先：爆量最後一筆 p50 | 五檔優先：所有訊息 p50 | 五檔優先：整包完成 p50 |
|---|---|---|---|---|
| dense_array（一維，以 tick 為索引） | 7.5 µs | 1.7 µs | 81 ns | **7.0 µs** |
| hybrid（4K 視窗 + B-tree） | 8.3 µs | 2.2 µs | 75 ns | 10.0 µs |
| absl::btree_map | 8.3 µs | 1.7 µs | 85 ns | 10.1 µs |
| std::map | 8.9 µs | 1.6 µs | 81 ns | 7.5 µs |
| sorted_vector（二分搜尋） | 10.2 µs | 1.7 µs | 84 ns | 11.6 µs |
| sorted_vector（線性） | 40.1 µs | 1.7 µs | 86 ns | 41.0 µs |

- **五檔優先之下，策略拿到五檔的延遲幾乎與價位結構無關**（最後一筆 1.6–2.2 µs、所有訊息 75–86 ns）：價位容器只在延後的
  L3 更新與補位時使用，不在發佈路徑上。
- 價位結構影響的是**整包完成時間**（吞吐、連續爆量時的排隊）：一維稠密陣列最好（7.0 µs），線性搜尋的排序陣列在深 book 很差（41 µs）。
- 傳統逐筆做法則每筆都受價位結構影響（7.5–40 µs）。

## 結果 10：只記價位總量（不維護價位內訂單佇列）vs 完整 L3

問題：如果某些服務只需要價位總量／筆數（MBP），不需要排隊位置，能快多少？
不管哪種，Delete/Execute 都只帶 order id，所以 id → 訂單（價格、方向、剩餘量）的查詢表一定要有；能省的只有「價位內的佇列」。

三種版本（皆為 dense_array 價位、cent tick）：

| 版本 | 省下什麼 |
|---|---|
| 完整 L3（list） | 基準：32B 節點 + 雙向鏈結 FIFO |
| `+ aggregate(no queue)` | 同一個 32B 節點，但刪單不再寫前後鄰居節點（少 2 條隨機 cache line 寫入） |
| `inline_table(aggregate)` | 訂單資料直接存在 hash table 槽（32B 槽），**查一次就拿到訂單**，沒有節點池 |

正確性：差分測試對參考簿比對每個價位（價、總量、筆數）與每張訂單（方向、價、量）；
三個刻意植入的錯誤（部分成交總量少扣、replace 不換方向、ClearSymbol 不清單）都被抓到。view-first 引擎也以兩種 aggregate 簿跑過逐則發佈比對。

吞吐與逐筆延遲（`obl_bench --prefetch 4 --latency`，原始輸出 `results/aggregate_vs_l3/`）：

| ns/event（best） | NYSE 2019（小簿） | ITCH 熱門 20 檔（大簿、高周轉） |
|---|---|---|
| 完整 L3 + open_addressing | 55.2（p50 55） | 115.7（p50 120） |
| 完整 L3 + compact_fp | 52.8（p50 51） | 109.0（p50 85） |
| aggregate + open_addressing | 48.3（p50 49） | 113.9（p50 108） |
| aggregate + compact_fp | 47.8（p50 49） | **104.1（p50 75）** |
| inline_table(aggregate) | **47.8 / 有 prefetch 49.6**（p50 48） | 124.6 / 有 prefetch 102.3（p50 127） |

爆量封包（ITCH 熱門 20 檔、模擬封包、≥20 筆；兩次執行，`itch_top20_burst_*`）：

| p50 / p99（ns） | 完整 L3 | aggregate | inline_table |
|---|---|---|---|
| view-first：最後一筆 p50 | 1650 / 1626 | 1598 / 1603 | 1661 / 1729 |
| per-message + prefetch：最後一筆 p50 | 6502 / 5153 | 5142 / 4774 | **4595 / 4367** |
| per-message + prefetch：整包完成 p99 | 42480 / 31776 | 37203 / 33235 | **10474 / 10865** |
| view-first + prefetch：整包完成 p50 / p99 | 4708, 32541 / 4554, 28665 | 4451, 35540 / 4308, 27232 | **3985, 11064 / 4048, 11517** |

結論：

- **只拿掉佇列，差距只有 2–13%**：NYSE 55→48 ns（−13%），ITCH 109→104 ns（−5%）。
  大部分成本在 id 查詢與價位更新，FIFO 鏈結只占刪單時多寫的兩個鄰居節點。
- **view-first 的五檔延遲完全不受影響**：快速路徑本來就不碰佇列。
- **真正的差別在「不需要穩定節點」之後可以把訂單內嵌在查詢表**：每則訊息只有一次隨機存取，
  prefetch 一條就夠，所以爆量封包的**整包完成 p99 從 ~30–40 µs 降到 ~11 µs**（兩次執行一致）。
  但在大簿、高周轉、無 prefetch 的逐筆重播反而慢 7–8%：節點池的 free list 會重用剛釋放、還在 cache 的節點，
  index 槽也只有 16B；內嵌表把每張單用 hash 打散在兩倍大的表裡。
- 對架構的意義：五檔策略並不因為 L3 維護佇列而變慢（view-first 已把它們隔開）；
  若要另做「只出價位」的服務，值得的是 inline table + prefetch（顧尾端與整包完成時間），不是單純拿掉鏈結。

## 下一步

- [x] 取得真實 NYSE XDP 樣本驗證 layout 與分佈（結果 4）
- [x] dense_array 改用一分錢 tick（`--tick cent`，預設）
- [x] 熱門商品真實資料：Nasdaq ITCH 熱門 20 檔（結果 5）
- [x] NYSE 樣本用一分錢 tick 重測 dense_array（結果 6）
- [x] 混合價位結構：稠密視窗 + B-tree，含重新置中（結果 6）
- [x] Replace 原地處理、自適應 prefetch（結果 6）
- [ ] 在實體機（固定頻率、隔離核心、perf）重測，確認 5% 等級的差異與爆量封包的 p99
- [ ] 用真實 OMD-C 錄檔（含真實封包切割與硬體時間戳）重跑 `obl_burst`
- [x] 五檔優先（view-first）：先發佈前五檔、延後 L3 更新（結果 8）
- [ ] 依真實分佈校準產生器（價位數、best 掛單數、新單落點、事件比例）
- [x] B-tree / SoA / pool-alloc levels、ankerl / absl index、prefetch、allocator × THP
- [x] 減少 cache miss：order 節點 32 bytes、compact fingerprint index、prefetch 用的 `peek()`
- [x] 每種事件類型分開量測（rdtsc，`--latency`）
- [x] 每價位陣列佇列（`VectorQueues`）：比雙向鏈結慢，見結果 3
- [ ] 讓合成資料的價位深度更接近真實（目前最熱價位 ~3,400 筆掛單，偏多）；或用真實樣本校準分佈
- [ ] 在較安靜的機器（isolcpus / 固定頻率）重跑，降低雜訊
- [ ] 量測拆解：perf counters（cache miss / branch miss）per event type
- [x] OMD-C SF decoder + adapter（30/31/32/33/34/50…，訊息層級 A/B 仲裁）
- [ ] 用真實 OMD-C 錄檔跑 `obl_dump --format omdc`，回答規劃文件 §9 的 R1/R2/R4/R6
- [x] OMD-C refresh 頻道（快照＋即時封包緩衝，依 Refresh Complete 的 LastSeqNum 對齊）
- [ ] OMD-C RTS client（小缺口補洞，省下 refresh；每日 1,000 次請求預算）
- [ ] OMD-C SF 硬體（FPGA）解行情：規劃見 [`docs/omdc_sf_fpga_plan.md`](docs/omdc_sf_fpga_plan.md)
  - [x] 第 2 階段前端 RTL（MAC → UDP → A/B 仲裁 → 切割 → 正規化事件），與 C++ 仲裁器逐筆一致（`hw/`）
  - [x] 位元精確 hwmodel（只記價位總量＋筆數、cuckoo 委託表＋stash），與軟體 L3 簿逐筆一致
  - [x] 第 3 階段簿引擎 RTL，與 hwmodel 逐筆一致；前端＋簿引擎整合（frame → 快照）
  - [x] 硬體 refresh 恢復（恢復級 RTL，與模型逐筆一致；掉包後的簿與無損版本相同）、清簿世代編號
  - [ ] 委託表放大、RTS 補洞
  - [ ] 合成／時序收斂、MAC/PCS、DMA
