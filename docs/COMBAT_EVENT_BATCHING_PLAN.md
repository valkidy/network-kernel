# 戰鬥事件合併成每 tick 一個封包：需求計劃書

狀態：需求已立案（2026-10-11）。**P0 已完成（2026-12-11，含玩家開火，見 §9）**；**P1 以後暫緩（使用者決定，2026-12-11）**：合併最多省每個 client 總下行約 5–7%（P1）/ 9–13%（P2），等部署環境實際頻寬吃緊再重啟，屆時先定 §2 標「待確認」的項目。packet schema 現在是 35，§2、§3.1、§5 的 31 → 32 要改成以當時 `main` 為準。
前置：`main`（`fc4e964`，ABI 102、packet schema 31、snapshot schema 29）。
動機：`docs/LOCK_ON_WEAPONS_PLAN.md` §4.1 的流量比較（在 `claude/lock-on-weapons-plan`，尚未 merge）。

---

## 1. 問題

server 把每一個戰鬥事件**各自包成一個 reliable 封包**送出：

- 事件種類（`is_authoritative_combat_event`）：`FireConfirmed`、`HitConfirmed`、`DamageApplied`、`Explosion`。
- 送出點：`broadcast_combat_events`（[kernel.cc](../engine/src/kernel/src/kernel.cc)），每個 tick 在 `simulate_tick` 裡呼叫一次，處理這個 tick 產生的事件。
- 每個事件、每個收件的 session 都呼叫一次 `send_reliable_event`，送一個 `kReliableEventPacket`：封包開頭 28 B，加上事件本身 34 B，共 **62 B**，走 `kReliableEvent` channel。
- 收件人是射手本人（`acted`），加上看得到事件 entity 的 session（`relevant_entities`）。

一次命中就有 `HitConfirmed` 和 `DamageApplied` 兩個事件，所以每次命中要送 2 個 62 B 的封包給每個看得到目標的 client。**28 B 的封包開頭占了每個事件 45% 的大小。**

規格上限 4 位玩家時，每個 client 每秒收到的量（假設每一發都命中、彼此都看得到）：

| 武器 | 每個 client 收到的戰鬥事件 | 其中封包開頭 | 每個 client 的總流量（峰值） |
|---|---|---|---|
| Rifle | 120 個/秒 × 62 B ≈ 7.4 KB/s | 3.4 KB/s | 約 10.0 KB/s |
| Chain Lightning（每次鎖滿 6 個） | 104 個/秒 × 62 B ≈ 6.4 KB/s | 2.9 KB/s | 約 7.0 KB/s |
| Magic Missile（interval 3） | 120 個/秒 × 62 B ≈ 7.4 KB/s | 3.4 KB/s | 約 10.7 KB/s |

戰鬥事件約占這些武器流量的 70–90%。

---

## 2. 決策

| # | 決策 | 建議 | 替代方案 | 狀態 |
|---|---|---|---|---|
| D1 | 合併的單位：**每個 session 每個 tick 一個封包**，裝這個 tick 要給它的所有戰鬥事件 | 採用。`broadcast_combat_events` 本來就每個 tick 處理一次整段事件，在這裡分 session 收集最自然 | 跟著 snapshot 送（每 2 tick 一次）：省更多開頭，但命中回饋最多晚一個 tick，而且 reliable 和 snapshot 的 unreliable channel 不同 | 待確認 |
| D2 | 新 message type `kCombatEventBatch`，packet schema 31 → 32。開工時和 merge 時都要確認沒有和其他分支撞號（memory「Parallel branches collide on numbers」） | 採用 | 沿用 `kReliableEventPacket`，在 payload 裡加筆數：不同的格式共用一個 type，解碼要猜 | 待確認 |
| D3 | 只合併戰鬥事件。`broadcast_reliable_event`（例如玩家離開）和其他走 `send_reliable_event` 的事件維持一個事件一個封包 | 採用：那些事件很少，改了沒有好處 | 全部 reliable 事件都走 batch | 待確認 |
| D4 | P1 只合併，每筆事件維持 34 B。精簡每筆記錄的格式是 P2，另外決定要不要做 | 採用：P1 風險小、容易驗證 | 一次做完 | 待確認 |
| D5 | P2 的精簡格式（如果要做）：<br>• `tick` 和封包共用。<br>• `presentation_time_us` 大部分等於 `tick_time_us(tick)` 或 0，用旗標表示。<br>• `peer_id` 用 1 B。<br>• `net_id` 用 varint，和 agent snapshot section 的做法一樣。<br>每筆估計 34 B → 約 14–18 B | 先估再決定 | 不做 | 待確認 |
| D6 | client 端把 batch 拆成一個一個事件，交給現有的處理：`presentation_time_us != 0` 就放進 `pending_presentation_events_`，否則放進 `events_`。Unity 看到的事件和順序都不變 | 採用 | — | 待確認 |

---

## 3. 改動

### 3.1 Protocol

- `MessageType::kCombatEventBatch`。開工時查 `packet_header.h` 下一個可用的號碼：`main` 上最後一個是 32（`kInventoryContainerClosed`）。
- `CombatEventBatchPacket { server_tick u32; records: vector<KernelEvent> }`。
- 編碼：`server_tick u32`、`count u16`、`reserved u16`，之後每筆 34 B，格式和 `encode_reliable_event_packet` 的 payload 一樣（D4）。
- 一個封包最多放幾筆要定上限（例如 64），超過就拆成好幾個封包。GameNetworkingSockets 的 reliable 訊息可以分片，但封包太大會讓一次重送的代價變大。
- `kPacketSchemaVersion` 31 → 32。`dynamic_abi_smoke_test`、`kernel_api_test` 寫死了版本號，要跟著改（memory「Schema bump touch points」）。

### 3.2 Server（kernel）

- `broadcast_combat_events`：不再對每個事件呼叫 `send_reliable_event`。改成：
  - 每個 session 一個 `CombatEventBatchPacket`。
  - 收件人規則照舊：`acted` 的設 `presentation_time_us = 0`，其他的補上 tick 時間。
  - 迴圈結束後，每個非空的 batch 送一次。
- 送失敗時發 error event code 15，和現在一樣。
- listen server 本機的 session 現在有沒有收到戰鬥事件，要先確認：`broadcast_combat_events` 只跑 `peer_sessions_`。改的時候不能改變這個行為。

### 3.3 Client（kernel）

- reliable 事件的解碼點（`handle_client_reliable_event`，[kernel.cc](../engine/src/kernel/src/kernel.cc) `decode_reliable_event_packet` 那一段）前面，先試解 `CombatEventBatchPacket`。
- 解出來後逐筆照 D6 分流，順序照封包裡的順序。

### 3.4 不用改的

- C ABI：`KernelEvent` 的結構和 Unity 拿到的事件都不變，ABI 不 bump。
- Snapshot schema 不變。
- 其他 reliable 事件（D3）。

---

## 4. 預期效果

一個 session 在某個 tick 有 n 個戰鬥事件時：

| 做法 | 大小 |
|---|---|
| 現在 | n × 62 B |
| P1（只合併） | 28 + 8 + n × 34 B |
| P2（合併 + 精簡格式） | 約 28 + 8 + n × 16 B |

4 位玩家、每一發都命中時，每個 client 每秒的戰鬥事件流量：

| 武器 | 現在 | P1 | P2（估計） |
|---|---|---|---|
| Rifle | 約 7.4 KB/s | 約 4.4–5.2 KB/s | 約 2.3–3.0 KB/s |
| Chain Lightning | 約 6.4 KB/s | 約 3.7–4.6 KB/s | 約 1.9–2.7 KB/s |
| Magic Missile（interval 3） | 約 7.4 KB/s | 約 4.4–5.2 KB/s | 約 2.3–3.0 KB/s |

P1 的範圍下限是 4 個射手同一個 tick 開火（每秒 10 個封包）；上限是彼此錯開，每個 tick 都有事件（每秒 30 個封包）。

---

## 5. 版本與交付

- **Packet schema 31 → 32**：client 和 server 一定要用同一版 native library。如果到時候 `claude/lock-on-weapons-plan` 已經 merge，以那時 `main` 的版本號為準再加一。
- ABI、snapshot schema、`bundle.bytes` 都不變。
- 照規則在 `claude/*` 分支上 commit 並測好後交給使用者，不碰 `feat-unity-plugin` 和 package。

---

## 6. 實作階段

| 階段 | 內容 | 驗證 |
|---|---|---|
| P0 | 只讀不改，確認三件事：(1) listen server 本機 session 收戰鬥事件的路徑；(2) 有沒有其他地方直接送戰鬥事件、沒經過 `broadcast_combat_events`；(3) 用 `network_stats` 量現在的戰鬥事件流量當基準 | 結果寫回 §9 |
| P1 | §3.1–3.3：合併，每筆維持 34 B | protocol roundtrip；`combat_event_delivery_end_to_end_test` 照樣通過；新 e2e 檢查同一個 tick 的多個事件只收到一個封包，且順序不變 |
| P2 | （D5 決定要做才做）精簡格式 | roundtrip 加上邊界值；e2e 照樣通過 |
| P3 | 量測：用 P0 的同一個情境再量一次，結果寫進 §4 | 數字 |

---

## 7. 測試策略

- **protocol**：batch 往返後內容不變，包括 0 筆和上限筆數。超過上限要拆成好幾個封包。截斷的封包、其他種類的封包都不能被當成 batch 解出來。
- **e2e**：以 `combat_event_delivery_end_to_end_test` 為基礎，三個 client（射手、受害者、遠處的人），加上幾個檢查：
  - 同一個 tick 的 `FireConfirmed`、`HitConfirmed`、`DamageApplied` 裝在同一個封包裡。
  - 每個 client 收到的事件種類、順序、`presentation_time_us` 都和改之前一樣。
  - 遠處的 client 照樣收不到。
- 要附一個「拿掉修正就會紅」的對照（memory「Test assertions can be vacuous」）。
- **既有測試**：`main` 上本來就有紅的，比對失敗清單和失敗的位置，不看「全綠」（memory「main carries a red baseline」）。

---

## 8. 風險

| # | 風險 | 處理 |
|---|---|---|
| R1 | reliable 訊息變大，丟包重送時一次要重送一整個 tick 的事件 | 加筆數上限；P3 在模擬掉包的情況下量一次 |
| R2 | listen host、純 client 收事件的時間點改變，Unity 的命中回饋時機跟著變 | D6 保留每個事件原本的 `presentation_time_us` 和順序；e2e 檢查交付時機 |
| R3 | 和其他還沒 merge 的分支撞到 message type 或 packet schema 號碼 | 開工時和 merge 時各查一次 |
| R4 | 精簡格式（P2）的 `presentation_time_us` 不一定等於 tick 時間。爆炸這類事件可能帶不一樣的時間 | P2 用旗標區分，不符合時照原樣帶完整的 8 B |

---

## 9. P0 驗證結果

2026-12-11，在 `main`（`adfd5829`，packet schema 35）上量測；P0 只讀，沒有改任何正式程式碼。

### 9.1 listen server 的本機 session

`broadcast_combat_events` 只跑 `peer_sessions_`，而 listen host 自己的玩家沒有
`PeerSession`（`peer_sessions_` 只在 handshake 時加入）。host 直接從 `events_`
讀戰鬥事件，從來不經過網路。**合併不會影響 host**；§3.2 的疑問到此結案。

### 9.2 有沒有繞過 `broadcast_combat_events` 的送出點

沒有。`send_reliable_event` 只有兩個呼叫者：`broadcast_combat_events`，以及
`broadcast_reliable_event`；後者唯一的呼叫點送的是玩家離開時的
`EntityDestroyed`。

### 9.3 現在的流量

`//game_server:combat_event_traffic_bench`（manual，`bazel run -c opt`）。shipping
catalog，scene 100（`composed_mesh_test`）的玩家出生點；gingerbread、warrior、
mage、archer 平均混編，每隻都用 `kLockTarget` 鎖定一位玩家（和 assault wave
一樣），玩家每 tick 補滿血讓戰鬥持續。暖機 60 tick，取樣 300 tick（10 s）。
位元組是 kernel 封包大小（開頭 + payload），不含 GNS 自己的 framing。以下是
session 1 的數字（4 個 session 時，其他 session 幾乎一樣）。

**只有 AI 打玩家（玩家站著不動）：**

| agent | session | 戰鬥事件/s（fire / hit / dmg） | 戰鬥 B/s | snapshot B/s | 戰鬥占比 | 有事件的 tick，平均幾筆 | 最多一 tick | P1 B/s | P2 B/s |
|---|---|---|---|---|---|---|---|---|---|
| 8 | 1 | 7.4（3.2 / 2.1 / 2.1） | 459 | 7,273 | 5.3% | 1.8 | 9 | 403 | 270 |
| 24 | 1 | 19.4（8.4 / 5.5 / 5.5） | 1,203 | 13,847 | 6.8% | 2.5 | 11 | 940 | 591 |
| 48 | 1 | 20.0（13.4 / 3.3 / 3.3） | 1,240 | 22,475 | 4.5% | 3.8 | 19 | 871 | 511 |
| 8 | 4 | 14.3（4.1 / 5.1 / 5.1） | 887 | 10,607 | 6.9% | 2.8 | 8 | 670 | 412 |
| 24 | 4 | 33.9（11.5 / 11.2 / 11.2） | 2,102 | 18,577 | 8.7% | 2.9 | 25 | 1,567 | 956 |
| 48 | 4 | 55.3（19.9 / 17.7 / 17.7） | 3,429 | 29,402 | 8.7% | 4.0 | 25 | 2,384 | 1,389 |

**4 位玩家對 24 隻開火**（同一把武器，瞄準最近的一隻；這幾列 agent 也每 tick
補血，讓目標不會打完。打空彈匣就照玩家的方式 reload，所以射速含 reload 的空檔）：

| 玩家武器 | 戰鬥事件/s（fire / hit / dmg） | 戰鬥 B/s | snapshot B/s | 戰鬥占比 | 有事件的 tick，平均幾筆 | 最多一 tick | P1 B/s | P2 B/s |
|---|---|---|---|---|---|---|---|---|
| （不開火，對照） | 33.9（11.5 / 11.2 / 11.2） | 2,102 | 18,577 | 8.7% | 2.9 | 25 | 1,567 | 956 |
| ice_lance（rifle_fire） | 96.4（32.8 / 31.8 / 31.8） | 5,977 | 19,499 | 19.3% | 4.4 | 13 | 4,066 | 2,331 |
| shotgunning | 63.6（12.6 / 25.5 / 25.5） | 3,943 | 15,692 | 16.3% | 5.1 | 15 | 2,609 | 1,464 |
| chain_lightning | 72.2（16.0 / 28.1 / 28.1） | 4,476 | 20,066 | 15.4% | 4.4 | 28 | 3,049 | 1,749 |
| magic_missile | 112.8（38.2 / 37.3 / 37.3） | 6,994 | 20,815 | 20.8% | 4.8 | 31 | 4,685 | 2,654 |

單一玩家拿 ice_lance 對 24 隻：28.5 個/s、1,767 B/s，占 9.7%。

射速的參考：ice_lance 每位玩家約 5 發/s（每 3 tick 一發，打完 60 發 reload 2 s，
加上一次按住到上限後要重按）；shotgunning 的 `commit_interval_ticks` 是 20，實測
每位玩家約 1 發/s、每發 5 顆彈丸。

`Explosion` 一筆都沒有（和 W2 的紀錄一致：沒有任何地方產生這種事件）。

### 9.4 判讀

- **AI 戰鬥的戰鬥事件只占下行的 4.5–8.7%，snapshot 才是大頭。** 48 隻打 4 位
  玩家時每個 client 約 3.4 KB/s 戰鬥事件、29 KB/s snapshot。
- **一個 tick 裡的事件不多。** 有事件的 tick 平均只有 1.8–3.9 筆，大部分 tick
  （53–86%）完全沒有。所以合併攤掉的封包開頭有限：
  - P1（只合併）：戰鬥事件少 12–30%，最好的一列省約 1.0 KB/s，是該 client 總下行的約 3%。
  - P2（合併 + 精簡）：戰鬥事件少 41–59%，最好的一列省約 2.0 KB/s，約 6%。
- **玩家開火時，戰鬥事件到下行的 15–21%。** 4 位玩家對 24 隻開火，每個 client
  收 3.9–7.0 KB/s 戰鬥事件（magic_missile 最多），約是 snapshot 的 1/4–1/3。
  §1 估的 Rifle 7.4 KB/s 和實測同一個量級。
- **玩家開火時合併比較划算：** 一個 tick 平均 4.4–5.1 筆，P1 讓戰鬥事件少
  32–34%，約占總下行的 5–7%；P2 少 61–63%，約 9–13%。最多的一列（magic_missile）
  P1 省 2.3 KB/s、P2 省 4.3 KB/s。
- **GNS 的 Nagle 沒量。** reliable 訊息送出時沒有 `NoNagle`，同一個 tick 的幾則
  reliable 訊息很可能已經被 GNS 併進同一個 UDP datagram。上面算的是 kernel 層
  的位元組，合併省下的是我們自己 28 B 的開頭和 GNS 每則訊息的 framing；UDP/IP
  開頭的節省可能早就有了。
- **結論：** 只有 AI 打玩家時，合併省下行約 3%（P1）/ 6%（P2）；4 位玩家都在
  開火時約 5–7% / 9–13%。絕對值不大：每個 client 最多省約 2.3 / 4.3 KB/s
  （18 / 35 kbit/s）。P1 風險小、效益中等；P2 要多一個格式。要不要做，看頻寬
  是否吃緊（例如部署環境的上限），再回到 §2 決定 D1–D6。
- **量測的限制：** 玩家站著不動、彼此相距 2 m，所以每個 session 看得到全部；
  一群 24 隻；所有人每 tick 補血；地圖是 scene 100。玩家分散時，每個 session
  收到的會少一些。


---

## 10. Token / 成本限制

- 先跑 smoke test：每個階段只跑直接相關的測試，不跑全部。
- 只讀直接相關的檔案：`kernel.cc` 只讀 `broadcast_combat_events`、`send_reliable_event`、client 的 reliable 事件解碼段落。
- 不做大範圍搜尋，不做 full build。
- 範圍如果擴大（例如要改 `KernelEvent` 或 C ABI），先停下來說明。
- 每個階段完成時回報讀了哪些檔、改了哪些檔、搜尋了幾次、跑了哪些 build 和測試。
