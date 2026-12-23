# Slip 狀態與 Run / Sprint / 體力 實作計劃書

狀態：**計劃已定案（Q1–Q9 於 2026-12-05 決定，見 §8）。P0–P4 和 P4b 全部實作（見 §11），都還沒 merge。**
分支：計劃書在 `claude/slip-sprint-plan`，從 `main`（8079abce，ABI 110，snapshot schema 33）開。
實作時每個階段另開 `claude/*` 分支。
最後更新：2026-12-05。

---

## 1. 目標與範圍

使用者的需求（2026-12-05 發想）：

> 1. 新增 status_effect `slip`：身上有這個 status 時，移動量超過 N 就切換成不可操控（拒絕 input，類似 bubble），往前滑行距離 M；中途遇到掉落，切換成 SlipDrop（類似 BubbleDrop）。
> 2. 對應的武器 projectile 是 slip AOE，持續 180–240 tick（6–8 秒），經過的單位都套用「移動量超過 N」的判定。
> 3. 抗性採用跟 bubble 一樣的機制。
> 4. 做 slip 之前，先把移動分成 run（4 m/s）和 sprint（6 m/s）兩層，導入體力：預設 100，sprint 每秒消耗 12.5（最多 8 秒），從零回滿 12 秒。目標是讓 run 和 sprint 在 slip 上有不同的觸發緩衝：玩家必須「走」過 slip AOE，一衝刺就馬上滑倒（Q1 更正：這裡的「走」就是 run）。之後評估所有 AI agent 能否導入速度分層。

評估的優先順序：**效能**，以及**和現有移動邏輯保持一致**。

在範圍內：
- kernel：步態（run/sprint）與體力、slip 的觸發累積量、`SlipLockout` 滑行、SlipDrop、owner snapshot 欄位、visual flag、本機玩家 prediction。
- game_server：catalog loader 新欄位、slip status、slip AOE 武器、AI controller 的 sprint。

不在範圍內：
- Unity 端的外觀與動畫（client 讀 visual flag 和 owner snapshot 自己畫）。
- **C# mirror、Unity package 的 build / stage / bump**：使用者處理。
- **merge 到 `feat-unity-plugin`**：使用者處理。

---

## 2. 現況（讀程式碼得到，未實測的已標註）

| 項目 | 現況 | 位置 |
|---|---|---|
| 玩家速度 | 單一速度 5 m/s，`velocity = 輸入 × 速度`，沒有加速過程（freeze 測試量到 20 tick 3.333 m）。 | `entity_templates/1_player.yaml:34`、`movement_solver.cc:22` |
| AI 速度 | 每個 template 一個 `move_speed_meters_per_second`（1.5–5.0）；controller 輸出的是 `move_speed` 的比例。 | `agent_chaser_controller.cc` |
| 移動程式 | 玩家和 AI 走同一套 `player_movement.cc`；優先順序：死亡 → shelter → 擊退恢復 → 擊退/leap → status 定身 → stagger → charge → 輸入。 | `player_movement.cc:795-858` |
| 速度修正 | server：`speed = base × Π multiplier + Σ additive`。 | `systems.cc:255-266` |
| Sprint 輸入 | `InputButton_Sprint = 1u << 3` 已在協定裡，**沒有任何程式碼讀它**。 | `kernel_types.h:1642` |
| 本機 prediction 的速度 | `local_player_move_speed_` 只取 template 值，**沒有套 status 的速度修正**。推論：純 client 中 freeze / slow 時本機玩家會被拉回（未實測）。 | `kernel.cc:11278`、`kernel.cc:11462` |
| 固定速度貼地移動 | `ChargeLockout`：server 驅動、貼地、固定速度，stagger 和 status 定身會中斷它。 | `player_movement.cc:805-848` |
| Bubble 破掉後的掉落 | `ImpulseLockout{free_fall}`，水平速度歸零，落地後走擊退恢復。 | `docs/WATER_BUBBLE_PLAN.md` |
| 範圍持續效果 | `area_interval` 每 K tick 對範圍內單位做一次 overlap（tornado 每 15 tick）。 | `projectile_templates/29_projectile_tornado.yaml` |
| 抗性 | `apply_status` 的 `strength` 對 target 的 `force_resistance`，抵抗住的 status 不會套上。 | `systems.cc:301` |
| Visual flag | 最後一個已用位元是 `DOWNED 0x8000`，`0x10000` 未用（實作時再核對一次，見記憶 capability-bits-not-contiguous）。 | `kernel_types.h:740` |

---

## 3. 第一部分：Run / Sprint 與體力

### 3.1 步態

**移動狀態只有 `run` 和 `sprint` 兩種（Q1）。** 之後的文件與溝通都用這兩個英文名詞；沒有 walk。

- 每個 actor 有 `run_speed` 和 `sprint_speed`（template 欄位）。玩家：run 4.0、sprint 6.0。
- 沒有寫 `sprint_speed` 的 template 只有 run，`run_speed` 沿用現在的 `move_speed_meters_per_second`，**既有 AI 行為不變**。
- `InputButton_Sprint` 按著、有移動輸入、體力夠，就是 sprint；否則是 run。
- 速度修正乘在步態速度上：`speed = gait_speed × Π multiplier + Σ additive`。中 freeze 時 sprint = 6 × 0.25 = 1.5 m/s。
- 擊退、leap、charge、定身時不算 sprint，也不扣體力。

### 3.2 體力（整數，server 與 prediction 完全一致）

catalog 用 tick 寫，和其他欄位（`duration_ticks`、`lifetime_ticks`、`interval_ticks`、`damage_interval_ticks`）一致；loader 換成整數體力單位：

```yaml
stamina:
  sprint_ticks: 240    # 滿體力 sprint 到零：8 秒 @ 30 Hz
  recover_ticks: 360   # 從零回滿：12 秒 @ 30 Hz
```

| 設計值 | 內部值 |
|---|---|
| 體力 100（UI 顯示用） | 上限 `lcm(sprint_ticks, recover_ticks)` = `lcm(240, 360)` = **720** |
| `sprint_ticks: 240` | 每 tick 扣 `720 / 240` = **3** |
| `recover_ticks: 360` | 每 tick 回 `720 / 360` = **2** |

- 為什麼寫 tick 不寫秒：
  - 系統裡的測量、測試、status 持續時間都用 tick，寫秒還要再換算一次，也容易出現 30 Hz 除不盡的值。
  - tick 是整數，lcm 一定算得出來；寫秒時，像 8.35 秒這種不是 1/30 秒整數倍的值，要先決定怎麼取整成 tick。
- loader 的檢查：兩個值都要 > 0；上限超過 `uint16`（65535）就在載入時報錯。240 / 360 這組只到 720，餘裕很大。
- server tick rate 若改變，這兩個值要跟著改，和其他 `*_ticks` 欄位一樣。
- UI 顯示 `stamina / max × 100`。
- 體力歸零後要回到 20%（144 / 720，Q2）才能再 sprint，避免在零附近一直切換。
- 停止 sprint 後立刻開始回體，不延遲（Q3）。

### 3.3 Prediction 與同步

- **先修現有的缺口**：本機 prediction 的速度改成和 server 同一個函數 `effective_speed(gait, stamina, speed_modifiers)`。修正量來自 owner 的 `StatusEffectStatePacket`（status 清單 + template 的修正值）。這一步同時修好 freeze / slow 在純 client 上的預測。
- 體力是 owner 才需要的狀態：放進 owner snapshot（`uint16 stamina` + 一個「耗盡，等待門檻」位元）。遠端玩家只需要 visual flag `SPRINTING`（用來播動畫）。
- 一次 bump：ABI 110 → 111、snapshot schema 33 → 34。依記憶 schema-bump-touch-points，三個寫死版本號的測試要一起改。

### 3.4 影響

- 很多測試假設玩家 5 m/s 或座標寫死，run 4 m/s 會讓它們變紅。實作時先列出受影響的測試，再決定是改測試還是在測試裡指定速度。
- 新 catalog 欄位：Unity client 需要重 build package（`bundle.bytes`），見記憶 catalog-format-change-needs-package。

---

## 4. 第二部分：Slip

### 4.1 觸發：累積量，不用實際位移

每個身上有 slip 的 actor，每 tick 依**自主移動**（由輸入算出的水平速度，不是實際位移）累積：

| 步態 | 累積 |
|---|---|
| sprint | 立刻觸發 |
| run | 每移動 1 m 加 1，到 `N_run` 觸發（3 m） |
| charge | 立刻觸發（Q8） |
| 擊退、被推、leap、水泡懸浮中 | 不累積 |

用自主移動的理由：
- 被擊退或推過 AOE 不應該滑倒。
- 不需要額外的物理查詢。
- client 只靠自己的輸入就能預測。

- 累積量放在 actor 的元件上（`SlipMeter`），**不放在 status instance 上**，否則 AOE 每次刷新 status 都會被重置。
- status 消失後累積量直接歸零（Q5）。
- status 剛套上的前 `slip_grace_ticks`（6，Q9）不觸發：client 晚一個 RTT 才知道自己中了 slip，這段寬限讓 prediction 不會猜錯。

### 4.2 滑行：`SlipLockout`

照 `ChargeLockout` 的模式（server 驅動、貼地、固定速度）：
- 方向：觸發當下的移動方向（不是面向）。
- 速度：觸發當下的步態速度（sprint 6、run 4）；距離到 `M` 或撞牆就結束。
- 期間拒絕輸入（同 bubble），不能發動新動作（同 `apply_block_actions`）。
- 位置在 `player_movement.cc` 的優先順序：**擊退/leap、status 定身、stagger 之後，charge 之前**。被擊退會蓋掉滑行；滑行中被定身（paralysis）或 stagger 會停在原地（實作時改的，原本寫「定身之前」）。
- 結束後站起來 `slip_recover_ticks`（15）定身，累積量歸零，避免還在 AOE 上馬上又滑倒（Q4）。

### 4.3 SlipDrop

- 滑行中離地（`ground_state` 不再是 grounded）就轉成 `ImpulseLockout{free_fall}`，落地後走現有的擊退恢復。
- **和 BubbleDrop 的差別**：BubbleDrop 水平速度歸零；SlipDrop **保留水平速度**，滑出邊緣才自然。

### 4.4 Prediction 與同步

- 本機玩家用同一套規則預測觸發和滑行（輸入、步態、status、累積量都在本機）。
- owner snapshot 加 slip 欄位（schema 35，27 B）：累積量、locked、滑行速度 xz、剩餘距離、滑行 tick 上限、恢復結束 tick、恢復長度。
- 遠端：新 visual flag `SLIPPING`（`0x20000`；`0x10000` 已給 `SPRINTING`）+ snapshot 的速度。
- compact agent record 原本只帶 16 bit 的 visual flag，`SPRINTING`、`SLIPPING` 都在 16 bit 以上。schema 35 加一個 agent record flag（`kAgentSnapshotHasHighFlags`），只有 bit 16–31 有值時才多寫 2 B（使用者選的方案）。
- SlipDrop 沿用現有 `KNOCKED_BACK` / 落地恢復的旗標。

### 4.5 Slip AOE（武器）

- 一個 `area_effect` projectile，`lifetime_ticks` 180–240，`damage_behavior: area_interval`，每 5 tick 對範圍內單位 `apply_status: slip`。
- slip status 本身很短（約 15 tick），`replace_policy: refresh` 刷新時間（保留同一個 instance，寬限只跑一次；`replace` 每次都換新 instance，寬限會一直重來）；單位離開 AOE 後 status 自然結束，不需要「在範圍內」的判定。
- 已驗證：原地的 `area_effect` 本來就能跑 `area_interval`（`sky_laser_burn` 就是），damage 0 也會觸發 `on_projectile_impact`（P3 實測）。
- **無視敵我（Q6）**：`collision_mask: damageable`，和 Ice Spike 一樣施放者自己也算在內。P3 驗證 `damageable` 在 `area_interval` 上確實包含友軍和施放者。

### 4.6 抗性

- 和 bubble 一樣：`apply_status` 寫 `strength`，對 target 的 `force_resistance`。
- 用抗性排除：
  - 懸浮單位（drone 36、airship 37）：不接觸地面。
  - 有腳的大型單位（giant 39/40 等）：身體高度靠腳步決定，滑行要讓腳跟上，成本高。

---

## 5. 第三部分：AI 速度分層

- 可行：controller 原本就輸出 `move_speed` 的比例，加一個 sprint 位元和 template 的 `sprint_speed` 即可，移動走同一套程式。
- 需要注意：
  - 一部分 controller 的時間計算直接用 `move_speed`（例如 `agent_chaser_controller.cc:425` 後退距離、`:1400` 每 tick 步長）。sprint 時要改用當下的步態速度。
  - 有腳的單位，速度和擺腿時長互相牽制（記憶 locomotion-swing-slot-starvation、locomotion-gait-parity-gap），第一版**不開放 sprint**。
  - 體力每個 agent 只多一個 `uint16`，1300 個 agent 的成本可忽略。
- 第一版只開放兩種行為使用 sprint：chaser 拉近距離、ranged 的 `turn_and_run`。
- AI 不知道 slip AOE 的存在：sprint 中的 AI 會踩進去滑倒。第一版不處理，slip 是對付 sprint 敵人的手段（Q7）。

---

## 6. 效能估計

| 項目 | 成本 |
|---|---|
| 步態與體力 | 每個 actor 每 tick O(1)，整數加減。 |
| slip 累積量 | 只對身上有 slip 的 actor 計算。 |
| 滑行 | 和 charge 同一個 character step，沒有額外物理查詢。 |
| AOE | 每 5 tick 一次 overlap，和 tornado 同級。 |
| 網路 | owner snapshot 約 16 B；遠端只多兩個 visual flag 位元。 |

---

## 7. 階段

| 階段 | 內容 | ABI / schema | package |
|---|---|---|---|
| P0 | 本機 prediction 套用速度修正；測試：純 client 中 freeze 時預測不被拉回。 | 無 | 不需要 |
| P1 | run/sprint + 體力（kernel + catalog），玩家；owner snapshot、`SPRINTING` flag。 | ABI 111、schema 34 | 需要 |
| P2 | slip status、`SlipState`（累積量 + 滑行）、SlipDrop、`SLIPPING` flag、prediction。 | ABI 112、schema 35 | 需要 |
| P3 | slip AOE 武器、抗性、catalog 內容。先驗證原地 area_effect。 | 無 | 需要（catalog） |
| P4 | AI sprint：template 欄位、chaser 與 turn_and_run。 | 無 | 需要（catalog） |

每個階段都有測試（照 `freeze_status_test` 的作法：真的打中、量位移、做一次 mutation 確認測試會失敗）。

---

## 8. 決定事項（2026-12-05）

| # | 問題 | 決定 |
|---|---|---|
| Q1 | 需求裡的「走」是什麼？ | **就是 run。** 移動狀態只有 `run` 和 `sprint`，之後用這兩個英文名詞溝通。run 有緩衝 `N_run`，sprint 立刻觸發。 |
| Q2 | 體力歸零後要回到多少才能再 sprint？ | 20%（144 / 720）。 |
| Q3 | 停止 sprint 後要不要延遲才開始回體？ | 不延遲，照 `recover_ticks: 360` 從零回滿。 |
| Q4 | 滑完站起來後，還在 AOE 上會不會馬上又滑倒？ | 站起來 15 tick 定身，累積量歸零。 |
| Q5 | 離開 AOE 後累積量直接歸零還是逐漸歸零？ | 直接歸零。 |
| Q6 | AOE 會不會影響友軍、施放者自己？ | **無視敵我**：`collision_mask: damageable`，友軍與施放者都會被套上。 |
| Q7 | AI 在 slip 上要不要避免 sprint？ | 第一版不處理，slip 是對付 sprint 敵人的手段。 |
| Q8 | charge（AI 的衝鋒）踩進 slip 算不算 sprint？ | 算，charge 中踩到就滑倒。 |
| Q9 | `N_run`、`M`、`slip_grace_ticks` 的初始值。 | `N_run` 3 m、`M` 4 m、寬限 6 tick，測過再調。 |

---

## 9. Token / cost 約束

- 每個階段先寫最小的 smoke test，再補完整測試。
- 只讀直接相關的檔案（`player_movement.cc`、`systems.cc`、`kernel.cc` 的 prediction 段落、catalog loader）。
- 不跑全部測試；只跑該階段新增和受影響的測試，以及 schema-bump 的三個測試。
- 範圍擴大（例如有腳單位要支援 slip）時先停下來說明。

---

## 10. 交付給使用者

每個階段完成時回報：
- 分支名稱和 commit。
- ABI / snapshot schema 有沒有變（client 和 server 必須用同一版）。
- package 的 `bundle.bytes` 是否需要更新。
- C# mirror 需要的新欄位與常數（使用者處理）。

---

## 11. 實作結果

| 階段 | 分支 | commit | 內容 |
|---|---|---|---|
| P0 | `claude/slip-p0-prediction-speed` | a2760487 | client 從 status 的 on_apply graph 算出速度修正，套在 prediction 上。 |
| P1 | `claude/slip-p1-sprint-stamina`（從 P0 開） | 3ad5ccd7 | run/sprint、體力、owner snapshot、`SPRINTING`。ABI 111、schema 34。 |
| P4b | `claude/slip-p4b-shipped-sprint`（從 P4 開） | 78b2a3e4 | 七個出貨單位開 sprint。只動 catalog，沒有 ABI / schema 變動，需要更新 package。 |
| P4 | `claude/slip-p4-ai-sprint`（從 P3 開） | e393d172 | AI sprint：chaser 拉近距離、turn_and_run 逃跑。沒有出貨的單位開啟。 |
| P3 | `claude/slip-p3-aoe`（從 P2 開） | a5bc8856 | Slip Flask（武器 28）、slip 水窪、抗性。只動 catalog，沒有 ABI / schema 變動。 |
| P2 | `claude/slip-p2-slip`（從 P1 開） | 26ff5350 | slip status（1009）、`apply_slip` action、`SlipState`、SlipDrop、`SLIPPING`、prediction。ABI 112、schema 35。 |

P2 的設計和計劃不同的地方：
- `SlipMeter` 和 `SlipLockout` 合成一個元件 `SlipState`（累積量、locked、滑行速度、剩餘距離、tick 上限、恢復結束 tick）。status 在就有；status 結束且沒在滑行就移除，累積量跟著歸零（Q5）。
- 滑行的 tick 上限：滑行距離換算的 tick 數再加 30；撞牆的判定是一個 tick 走不到預期距離的四分之一。
- 判定點：`slip_check` 在本 tick 的移動決定後（含 sprint 的 stamina 判定），觸發的那一 tick 就開始滑。剩餘距離用 step 實際走到的水平距離扣，最後一步可能多走最多一步（實測 run 滑 4.13 m）。
- 滑行中的 action 一律擋下（`action_block_reason` 回 `StatusBlocked`），不另外寫 `apply_block_actions`。
- 順序放在定身和 stagger 之後（§4.2 已更正）。

P2 實測（`slip_status_test`，真的用子彈打中，plane 200 m）：
- 站著不動不滑；run 在第 23 tick 觸發（3 m ÷ 0.133 m）；sprint 第 1 tick 觸發，滑行每 tick 0.200 m。
- 滑行中搖桿反向不影響，滑 4 m 後倒地 15 tick，共 45 tick（sprint 34 tick）；倒地期間開火不扣彈。
- 從 z = -98 sprint 滑出邊緣：離地後保留水平速度繼續飛出，帶 `KNOCKED_BACK`，`SLIPPING` 清掉。
- status 結束後跑 60 tick 不會滑。
- mutation：sprint 不立刻觸發、slip 欄位不限 owner，兩者都會讓測試失敗。

沒驗證的部分：
- client prediction 的滑行沒有跑真的 client 物理世界做位置比對，只測了規則抽取、owner snapshot 的接收和 adopt。要在 Unity 裡實際玩過確認不會被拉回。
- slip 寬限（6 tick）只在規則層測過，沒有端到端量測。

P3 內容（`slip_flask_test`，用出貨的 catalog，真的丟）：
- 武器 28 Slip Flask（category 3，3 發，item 3042，加進初始營地的武器清單）丟出 `slip_flask`（projectile 54，和 fire ball 一樣的拋物線），落地生成 `slip_puddle`（projectile 55）：原地 area_effect，210 tick，每 5 tick 對 3.5 m 球體內所有單位（collider 72）`apply_status: slip`，strength 1.0，施放者也算（Q6）。
- 抗性：有腳的單位（21、22、23、39、40、42、43、211）和 drone（36）加 `force_resistance: 1.0`；airship 本來就是 10。出貨的推、拉、水泡強度最小是 6，所以 1.0 只擋 slip。
- 實測：丟出後 4 tick 目標中 slip，施放者也中；水窪上 sprint 立刻滑倒；滑出水窪後 status 自己結束；站著不動的施放者 status 撐約 226 tick（210 + 15）。
- mutation：mask 改成 hostile_side、水窪壽命改 90，測試都會失敗。
- 沒驗證：抗性只檢查了 catalog 數值，沒有真的讓有腳單位踩水窪（判定和水泡共用同一段 `resisted_status`）。Unity 端需要武器 28 的圖示 / 外觀和水窪的表現。

P4 內容（`ai_sprint_test`，平地，template 數值在程式裡設）：
- AI 和玩家走同一條輸入：chaser controller 送 `InputButton_Sprint`，能不能 sprint 由 kernel 的體力決定（template 的 `movement.sprint`）。
- `ai.locomotion.sprint_beyond_meters`：追擊中、看得到目標、距離超過這個值就 sprint；後退、ledge run-up、charge、leap 中不 sprint。必須大於 `resume_distance_meters`。
- `ai.locomotion.retreat.sprint`（只限 turn_and_run）：逃跑時 sprint。
- 兩者都需要 `movement.sprint`；sentry、有腳、hover 的 template 會被拒絕。
- controller 的步長和預判在 agent 帶 `SPRINTING` 時改用 sprint 速度（§5 提到的 `move_speed` 用法）。
- alert 階段不 sprint（alert 是用走的），只有進入追擊才會。
- 實測：grunt（run 2.5、sprint 5.0）從 11 m 外以 5 m/s 追到 4 m 內才改用 run；20 tick 的體力跑完後走 8 tick（回到五分之一）再 sprint；沒設 `sprint_beyond_meters` 不會 sprint；mage 的 turn_and_run 開 sprint 時以 3.6 m/s 逃跑，不開時 1.8。
- mutation：不送按鍵、turn_and_run 不設 sprint，測試都會失敗。
- **出貨的 template 一個都沒開**：哪些單位要 sprint、數值多少是平衡決定，留給使用者。沒有新的 catalog 檔案或欄位出現在出貨內容裡，所以這一階段不需要更新 package。

P4b 內容（出貨的 template，數值是 Claude 提的建議，使用者同意套用）：

| 單位 | run | sprint | sprint / 回滿（tick） | AI |
|---|---|---|---|---|
| 26 chaser_grunt | 2.5 | 4.5 | 90 / 270 | 6 m 外 sprint |
| 35 courier_grunt | 2.5 | 4.5 | 90 / 270 | 6 m 外 sprint |
| 30 gingerbread_infantry | 3.2 | 5.0 | 90 / 270 | 6 m 外 sprint |
| 33 gingerbread_akaoni | 2.2 | 4.0 | 60 / 300 | 6 m 外 sprint |
| 34 gingerbread_aooni | 2.2 | 4.0 | 60 / 300 | 6 m 外 sprint |
| 41 gingerbread_archer | 2.0 | 3.6 | 90 / 270 | turn_and_run，觸發 10 m |
| 31 gingerbread_mage | 1.8 | 3.4 | 90 / 270 | turn_and_run，觸發 8 m |

- 每個 sprint 都低於玩家的 6.0，玩家要 sprint 才甩得掉。
- **行為變動**：archer 和 mage 從 backpedal（邊退邊射）改成 turn_and_run（轉身跑 45 tick、冷卻 150），逃跑時不再開火。
- 實測（`ai_sprint_test` 加了出貨單位）：出貨 grunt 以 4.5 m/s 追，最後一次 sprint 停在約 5.9 m；出貨 mage 以 3.4 m/s 逃 44 tick。
- 舊測試的出貨數值更新：`ai_retreat_test` 的 mage / archer pin、`hover_controller_test` 複製 grunt 時拿掉 `sprint_beyond_meters`（hover 沒有步態，會被拒絕）。
- 出貨內容第一次出現 `movement.sprint`、`sprint_beyond_meters`、`retreat.sprint`：package 的 `bundle.bytes` 要更新，否則 Unity client 讀不了 catalog。

## 12. ABI 116 修訂：fall → slide → down（Boss demo 2026-12-18 試玩第 16 項）

分支 `claude/slip-fall-slide-0d2250`（native），C# 在 `claude/slip-fall-slide-csharp`（從 `feat-unity-plugin` 切出）。

**決定（2026-12-22，使用者）**：數值放在 `apply_slip` 的欄位；線性減速到 0；起身後短暫免疫；玩家與敵人用同一組（國王的極寒大地也用同一個 `action_slip_apply`）。

- **三個階段**：滑倒那一 tick 起原地 fall `fall_ticks`（速度 0），接著沿滑倒前的移動方向滑 `slide_ticks`，再倒地 `recover_ticks`。滑行速度不再沿用原本的速度：起始 `2 × slide_distance_meters / slide 秒數`，每 tick 線性減到 0（第 k tick 用中點速度 `v0 × (T − k − 0.5) / T`，T tick 的總和剛好是 `slide_distance_meters`）。碰牆（該 tick 走不到應走的 1/4）或滑滿距離就提前結束；fall 或 slide 中離地就轉成 knockback 落下。
- **免疫**：倒地結束後 `immune_ticks` 內計量不累積、衝刺也不會滑倒。免疫存在 `SlipState`；離開 slip status 而 `SlipState` 被移除時免疫一起消失（重新進入仍有 `grace_ticks`）。
- **出貨數值**（`action_slip_apply.yaml`）：run 3 m、fall 12 ticks（0.4 s）、slide 7 m / 30 ticks（1 s，起始 14 m/s）、recover 15、immune 30、grace 6。
- **上限**：`slide_ticks` 1–300；起始速度 `2 × 距離 / slide_ticks` ≤ `KERNEL_MAX_SLIP_SLIDE_METERS_PER_TICK`（1 m/tick = 30 m/s）。
- **ABI 116**：`KernelActionDefinition` 在 `slip_recover_ticks` 後加 `slip_fall_ticks`、`slip_slide_ticks`、`slip_immune_ticks`、`reserved_slip0`（184 → 192 bytes；trigger 1564 → 1628、entity template 12296 → 12744、item template 1796 → 1860）。新 visual flag `KERNEL_VISUAL_FLAG_SLIP_FALLING`（0x40000）、`_SLIP_DOWN`（0x80000），只和 `SLIPPING` 一起出現；`SLIPPING` 單獨出現就是 slide。
- **Snapshot schema 37**：owner 的 slip 區塊加 slide 起點 tick、slide 長度、免疫長度與到期 tick、phase（27 → 40 bytes）。packet schema 不變（36）。
- **實測**（`slip_status_test`）：跑 23 tick 滑倒，fall 12 tick 位移 0、滑 7.000 m、down 15 tick，總共鎖 56 tick；衝刺滑倒的第一步 0.459 m（= 14 × 29.5/30 / 30）；起身後 25 tick 內衝刺不會滑倒。`slip_crowd_test`：單人、縱隊三人、穿過擋路的人都滑滿 7.00 m，冰塊仍在 1.40 m 擋下。
- **2026-12-24 修訂**：fall 12 → 6 ticks（0.2 s），其餘不變，總共鎖約 50 tick。踉蹌片段（`slip-forward-slide`）前傾只有 10–20 度，真正倒下在 `slip-forward-fall` 的前 0.3 s，0.4 s 看起來像站著。動畫順序是 fall 播 `slip-forward-slide`、slide 和 down 播 `slip-forward-fall`（下一條寫反了）。
- **U3（Unity 動畫）要讀的**：所有角色看 visual flags——`SLIPPING|SLIP_FALLING` 播 `slip-forward-fall`（0.4 s），`SLIPPING` 單獨播 `slip-forward-slide`（對齊 1 s），`SLIPPING|SLIP_DOWN` 是倒地。時長來自 catalog（`fall_ticks`、`slide_ticks`、`recover_ticks`），flag 是逐 tick 的，不必自己算時間。
