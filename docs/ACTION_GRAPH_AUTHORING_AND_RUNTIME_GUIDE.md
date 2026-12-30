# Action Graph Authoring and Runtime Guide

## 1. 文件目的

本文件定義 network-kernel 目前已實作的 Action Graph authoring 格式、runtime
契約、use cases、設計 guidelines 與整合檢查項目。適用對象包括：

- 撰寫 gameplay YAML 的內容製作者。
- 維護 catalog loader、Kernel ABI 與 simulation runtime 的工程師。
- 將 Prop、Projectile 或其他 gameplay system 接入 Trigger Event 的開發者。

Action Graph 用於描述「某個 gameplay fact 發生後，要依序提交哪些 gameplay
commands」。它不是 input mapping、condition polling 或 entity state machine。

```text
Gameplay System
→ Trigger Event
→ Captured Binding + Event Snapshot
→ Action Graph Evaluation
→ Validated Command Batch
→ Authoritative Gameplay Side Effects
```

目前實作版本日期：2026-10-13（ABI 105，action graph 重構）。

---

## 2. 核心模型

### 2.1 Action Graph Template

Action Graph Template 是可重複使用的資料驅動行為，概念上類似函式：

```text
Action Graph Template ≈ function
parameters            ≈ function arguments and defaults
actions               ≈ ordered function body
```

基本格式：

```yaml
id: action_apply_damage

parameters:
  target: null
  amount: 1

actions:
  - type: apply_damage
    target: params.target
    amount: params.amount
```

規則：

1. `id` 在 catalog 內必須唯一，且必須等於檔名（去掉 `.yaml`）、以 `action_` 開頭、
   小寫 snake_case。目錄與命名見 §2.4。
2. `parameters` 宣告 graph 的輸入；`null` 表示 binding 必須提供。
3. `actions` 是有序 list，目前必須包含 1～8 個 action。
4. Action input 必須使用 `params.<name>`，不可由 parameter 動態決定 action type。
5. 同一 parameter 若被不同 action 欄位使用，其推導型別必須相容。
6. YAML parser 接受 non-scalar default，但能否使用仍由 action schema 決定；目前
   authoring 應優先使用 scalar default，Vec3 等 context value 應從 `event.*` 綁定。

### 2.2 Trigger Binding

Entity Template 或 Projectile Template 負責將 event 綁定到 graph，並提供實際參數：

```yaml
triggers:
  on_activated:
    action_graph: action_apply_damage
    parameters:
      target: event.target
      amount: 25
```

Binding 只能決定參數值或值的來源，不能改變 graph 的 action 結構。

Binding 的值是純量，唯一的例外是 `apply_impulse` 的 `strength` 可以寫
`[水平, 垂直]`（§4.4）。下列 action 欄位除了字面值，也可以寫 `params.<name>`，由各
binding 提供數值（graph default 是持有者沒寫時的值）：

| Action | 可由 binding 提供的欄位 |
|---|---|
| `apply_impulse` | `strength`（一直都是 parameter）、`lockout_ticks`、`cancel_fall` |
| `apply_pull` | `distance`、`airtime_ticks`、`max_speed`、`strength` |
| `open_ui` | `ui_id` |
| `spawn_entity` | `placement` |
| `apply_status` | `strength`（binding 提供時 `0` = 不比較 resistance） |
| `refill_weapon_reserve` | `count`、`percent` |
| `spawn_projectile` | `lifetime_ticks`、`repeat` 的 `count`、`scatter_radius` 或 `line_spacing`、`lifetime_spread_ticks` |
| `lock_strike` | `mode`、`origin_lift`、`repeat` 的 `interval_ticks`、`count` |

Binding 提供的值會整段解析（`12abc` 不是 12）並做與字面值相同的範圍檢查，錯誤訊息
會指出 graph。只有數值不同的持有者應共用同一份 graph，各自在 binding 寫數值，不要
複製 graph。

### 2.3 Runtime Context

```text
self              = 擁有 trigger binding 的 world entity
event.subject     = 此事件主要發生的 entity
event.instigator  = 造成事件的 actor/entity
event.target      = 事件涉及的另一個 entity
event.position    = authoritative event position
event.direction   = authoritative event direction
event.subject_direction = subject 當時的行進方向（只有 projectile trigger 有）
event.subject_position  = subject 當時的位置（只有 projectile trigger 有）：area effect
                          是爆心，一般 projectile 是命中/到期點，近戰是攻擊者
params.*          = binding/default 解析後的 graph parameters
```

`self` 與 `event.subject` 常相同，但語意不同，不應在 compiler 中合併。

Status lifecycle trigger 的 runtime context 另有固定語意：`self` 是受影響的
target，`event.instigator` 是儲存的最新成功 source。Refresh、stack 或 replace
更新 source 時，後續 lifecycle event 使用該最新成功 source；source entity 即使
despawn，provenance 仍保留原本的 net id 與 owner peer。

### 2.4 目錄、命名與 ID

```text
game_server/gameplay_catalog/action_graph_templates/
├── common/                        # 可重用流程，數值由持有者的 binding 提供
│   └── action_<behavior>.yaml
└── derived/<owner_type>/          # 某個持有者自己的流程
    └── action_<owner_name>_<event>.yaml
```

- Loader 遞迴讀取整個目錄（bundle 也保留子路徑）。引用一律用全域 ID，不用路徑。
- 跨目錄重複的 ID 會被拒絕，錯誤訊息列出兩個檔案，不依載入順序覆蓋。
- 引用不存在的 graph 時，錯誤訊息會指出是哪個 projectile／entity／item／status 的
  哪個 trigger。
- Common 依行為命名，不含持有者、事件或數值（不要 `action_pull_strength_20`）；複合
  行為用 `_and_` 依執行順序連接，影響流程的條件可加語意後綴（例如 `_if_target`）。
- Derived 的 `owner_type` 是 `projectile`、`entity`、`prop`、`item`、`status_effect`
  之一；`event` 是 trigger key 去掉 `on_`（`on_projectile_impact` → `projectile_impact`）。
- 只有數值不同不構成 derived 的理由。目前唯一的 derived 是 water bubble status
  自己的 action 組合。
- `action_graph_catalog_test` 會檢查 shipped catalog 沒有兩份去掉 id／註解後完全相同的
  graph，且每份都在 `common/` 或 `derived/<owner_type>/` 底下。

### 2.5 誰負責什麼：projectile、collider 與 graph

```text
projectile
  ├─ collider_template：用什麼幾何測試
  ├─ collision_mask：與哪些對象測試
  ├─ damage／falloff／stagger：命中造成多少傷害與硬直
  └─ triggers：命中或到期後執行哪個 graph、用哪些數值
```

- Collider 只提供測試判定用的幾何，不擁有、不選擇、不呼叫 graph。
- Graph action 沒有 `collision_mask`（寫了會被拒絕）。誰被測試由持有者的
  `collision_mask` 決定；誰會被推／拉／施加 status，由 action 的 strength 與目標的
  `force_resistance` 決定。
- **命中的傷害一律是 projectile 的**：direct hit、piercing、area effect（含 falloff）、
  melee、hitscan、lock 都由傷害管線提交 projectile 的 `damage`，並帶上 projectile 的
  `stagger`（未寫 = 依傷害推算，`0` = 不造成硬直）。綁定的 impact graph 是**附加**的
  效果，不取代也不重複傷害；graph 不應再對 `event.target` 套用命中傷害。
- 不造成傷害的力場寫 `damage: 0`（area effect），不用 `damage: 1` 佔位。
- Rocket 直擊與之後生成的爆炸是兩個階段，各自的 `damage` 都會生效。

---

## 3. 已支援的 Trigger Events

Catalog compile 會依 trigger 驗證 `event.*` 欄位。未知欄位或不屬於該 event
schema 的欄位會在載入階段被拒絕。

| Trigger | 可用 event fields | 常見用途 |
|---|---|---|
| `on_activated` | `subject`, `instigator`, `target`, `position`, `direction` | 啟動機關、互動 prop |
| `on_collision` | `subject`, `target`, `position`, `direction` | 碰撞傷害、陷阱 |
| `on_health_depleted` | `subject`, `instigator`, `position` | 死亡前反應、反傷 |
| `on_destroy_entity` | `subject`, `instigator`, `position`, `direction` | 銷毀時生成 entity 或 projectile |
| `on_projectile_impact` | `subject`, `instigator`, `target`, `position`, `direction`, `subject_direction` | 命中後生成爆炸物 |
| `on_expired` | `subject`, `instigator`, `position`, `direction`, `subject_direction` | projectile 到期後生成效果 |
| `on_apply` | `subject`, `instigator`, `target` | status 建立或 stack apply |
| `on_tick` | `subject`, `instigator`, `target` | status interval tick |
| `on_expire` | `subject`, `instigator`, `target` | status natural expire 或 remove |

注意事項：

- `on_activated.event.target` 是 optional request input。若 graph 使用它，activation
  command 必須提供有效 target。
- Projectile 命中 world geometry 時，`on_projectile_impact.event.target` 可能為空；
  不需要 entity target 的 graph 應只使用 position/direction。
- Area effect projectile 對半徑內每個受影響 target 各發一次
  `on_projectile_impact`：`event.target` 是該 target，`event.direction` 是由爆心
  指向 target 的徑向單位向量。直接命中的 `event.direction` 則是彈道方向。
- `on_expired` 只有 standard projectile 會觸發。Area effect 到期時由 area effect
  system 移除，不會觸發 `on_expired`，所以在 area effect 上綁 `on_expired` 會在
  載入時報錯。要延遲 N ticks 再觸發，請用 `speed: 0` 的 marker（見
  `WEAPON_AUTHORING_GUIDE.md`）。靜止的 projectile 回報的 `event.direction` 是
  它生成時的朝向。
- `on_destroy_entity` 的 `event.direction` 是由 instigator 指向被銷毀者的方向；沒有
  instigator 時（存在時間到、被數量上限擠掉、伺服器直接移除）是正上方 (0, 1, 0)，
  永遠不是零向量，所以 `spawn_projectile` 一定能用。graph 在實體移除**之後**才執行：
  `self` 已不存在，不能當 `spawn_entity` 的 owner；沒有 instigator 時
  `event.instigator` 也是空的。
- 存在時間到（Expired）與被數量上限擠掉（CapacityEvicted）預設**不**執行
  `on_destroy_entity`。population group 寫 `cleanup_runs_on_destroy: true` 才會執行；
  此時該 group 成員的 `on_destroy_entity` 不可 `spawn_entity` 任何屬於 population
  group 的 entity（避免擠掉一個、生成一個的無限循環），載入時會被拒絕。
- `on_collision` 不提供 `event.instigator`；需要歸屬資訊的 collision 行為應由
  產生事件的 gameplay system 明確建模，而不是假設 target 是 instigator。
- Runtime binding validator 會再次執行同一套 schema 驗證，防止無效 ABI input。

---

## 4. 已支援的 Actions

### 4.1 `apply_damage`

```yaml
- type: apply_damage
  target: params.target
  amount: params.amount
```

輸入契約：

- `target`：有效 `EntityRef`，且 runtime entity 必須具有 `NetworkIdentity` 與
  `Health`。
- `amount`：1～65535 的正整數。
- damage source 自目前 graph 的 `self` 取得。

適用於 entity-backed triggers：`on_activated`、`on_collision`、
`on_health_depleted`、`on_destroy_entity`。

#### 硬直（stagger）

`apply_damage` 可另外寫 `stagger`，指定這一擊加進目標硬直值的量：

```yaml
- type: apply_damage
  target: params.target
  amount: params.amount
  stagger: 120   # 可省略；省略時 = 傷害 × 目標的 stagger.per_damage
```

- `stagger` 是 action 上的字面值，不是 parameter；只有 `apply_damage` 接受，寫在
  其他 action 上會被 loader 拒絕。必須是有限且 >= 0，`0` 表示這一擊明確不造成硬直。
- Projectile 命中的傷害與硬直不經過 graph：寫在 projectile template 的 `damage` 與
  `stagger`（§2.5）。`apply_damage` 用在 graph 自己造成的傷害，例如 prop 被啟動、
  status 的持續傷害、瓶子撞擊後傷害自己。
- Status effect 的 lifecycle graph（`on_tick` 等）沒寫 `stagger` 時一律視為 `0`，
  否則持續傷害每 tick 都會補滿硬直值。
- 目標是否會硬直由 actor template 的 `stagger:` 區塊決定；沒有這個區塊的 actor
  永遠不會硬直：

```yaml
stagger:
  threshold: 150          # 累積到此值觸發硬直（必填，> 0 才啟用）
  duration_ticks: 15      # 硬直 tick 數（必填，1～KERNEL_MAX_STAGGER_TICKS）
  per_damage: 1.0         # 未寫 stagger 的命中：每點傷害換算的硬直值
  decay_per_tick: 5.0     # 最後一次命中後、過了 decay_delay_ticks 才開始衰減
  decay_delay_ticks: 20
  immunity_ticks: 45      # 硬直結束後這段時間命中不累積，避免連續鎖死
```

觸發硬直時：進行中的 action（windup / active）立即中斷且**不進 recovery**，即使
template 沒有 `CancelBeforeFirstCommit` 也不會先打出一次；硬直期間新 action 以
`Staggered` 拒絕；角色原地站定（同時被擊退時保留擊退速度）。另外，
`apply_impulse` 的 `lockout_ticks` 期間新 action 會以 `KnockedBack` 拒絕，但進行
中的 action 照常完成。Client 端可用 `KernelEventType_Staggered` 事件與
`KERNEL_VISUAL_FLAG_STAGGERED` 播放受擊動作。

### 4.2 `spawn_entity`

```yaml
- type: spawn_entity
  entity_template: params.template
  position: params.position
  owner: params.owner
```

輸入契約：

- `entity_template` 必須解析為既有 Entity Template。
- `position` 目前必須綁定 `event.position`。
- `owner` 必須解析為有效 entity reference。
- `direction`（可省略）綁定 `event.direction`，決定生成物的 yaw。
- `placement`（可省略，字面值）：`exact`（預設）在 `position` 原地生成；`clear` 會在
  `position` 附近找空位。做法是以生成物自己的 box hit volume 往下找地面，並確認不碰到
  terrain 與 static obstacle；放不下就沿 `direction` 的反方向每次退 0.5 m，最多退 4 m。
  找不到就留在原地（盡力而為，不保證）。生成者（owner，例如還沒消失的瓶子）的碰撞盒
  不列入判斷。用途：建築 kit 撞到牆面時，建築落在牆前的地面上，而不是嵌進牆裡。
  可寫 `params.<name>` 由 binding 提供：`common/action_spawn_entity_and_damage_self`
  預設 `exact`（冰塊），建築 kit 的 binding 寫 `placement: clear`。`placement` 寫在
  `spawn_entity` 以外的 action 上會在載入時被拒絕。

適用於 entity-backed triggers。

### 4.3 `spawn_projectile`

```yaml
- type: spawn_projectile
  projectile_template: params.template
  position: params.position
  direction: params.direction
```

輸入契約：

- `projectile_template` 必須解析為既有 Projectile Template。
- `position` 與 `direction` 目前必須分別綁定 `event.position`、
  `event.direction`。
- owner、shooter、weapon、action instance 等 attribution 由 execution provenance
  自動向下傳遞，不應重複出現在 YAML parameters。

`spawn_projectile` 可以另外 author 兩個欄位。每個數字都可以寫字面值或
`params.<name>` 由 binding 提供；binding 的 `count` 可以是一個數字或 `[min, max]`：

```yaml
- type: spawn_projectile
  projectile_template: params.template
  position: params.position
  direction: params.direction
  lifetime_ticks: 10              # 取代被生成 template 的 lifetime
  repeat:
    count: [10, 15]               # 一個數字 = 固定次數；1 <= min <= max <= 32
    scatter_radius: 6.0           # 在 event.position 周圍的圓盤內均勻分布
    lifetime_spread_ticks: 60     # 每個多活的 ticks，依序分散在這個區間
```

- `line_spacing: 3.5` 取代 `scatter_radius`，改成沿 `direction` 的水平方向排成一直線：
  第一個離 event 3.5 m，之後每 3.5 m 一個，多活的 ticks 是固定等差，沒有隨機。
  每個都貼地：以前一個的地面為準，往上 5 m、往下 8 m 內找地面，找不到就略過那一個。
  通用 graph 是 `action_spawn_projectile_line`，例子見 `rolling_thunder_line`。
  spawn record 不帶方向，所以直線生成的東西不能是 `replication: derived`。
- `repeat` 會在同一個 batch 內展開成最多 32 個 command
  （`KERNEL_MAX_ACTION_REPEAT`）。它仍然只佔一個 dedup entry，也仍然是
  all-or-nothing。
- 第 i 個的到期時間落在 stagger 區間 `count` 等分中的第 i 段，所以會依序到期，
  不會擠在一起。
- 次數和 stagger 只用整數計算；所有隨機選擇都以 instigator、action instance 和
  launch salt 為 seed，同一個 event 一定產生同樣的分布。
- 每個 iteration 有自己的 launch salt，並透過 provenance 傳給它之後觸發的
  projectile。所以引信 i 到期時生成的隕石用的是 salt i，每顆隕石的仰角都不同。
- 在其他 action 上寫 `repeat` 或 `lifetime_ticks`，或是沒有 `repeat` 卻寫了
  scatter／stagger，都會在載入時報錯。
- 範例：`common/action_spawn_projectile_repeated`，`meteor_storm_barrage_marker` 的 binding 寫
  `lifetime: 10`、`count: [10, 15]`、`scatter_radius: 25.0`、`lifetime_spread: 60`。
  graph 參數叫 `lifetime_spread`，repeat 區塊的 key 叫 `lifetime_spread_ticks`。
  舊名 `stagger_lifetime_ticks` 仍然可以讀（兩個都寫會報錯）；ABI 欄位
  `repeat_stagger_lifetime_ticks` 沿用舊名。

### 4.4 `apply_impulse`

```yaml
- type: apply_impulse
  target: params.target
  strength: params.strength
  direction: params.direction
  lockout_ticks: params.lockout   # 或字面值，例如 20
```

輸入契約：

- `target`：有效 `EntityRef`。Runtime 只對兩種 target 生效：actor，或擺在世界上、
  不在 `carrying` 狀態的 prop。這是執行器的固定能力限制，套用時檢查；其他 target
  （projectile、被拿著的 prop）靜默略過，不會讓整批失敗。
- `strength`：單位一律是 **m/s 的速度增量**，不參與質量計算。有兩種形式，語意
  刻意不同：
  - **純量**（`strength: 12.0`）：正的有限 float。Runtime 執行
    `velocity += normalize(direction) * strength`，三軸等向縮放。
  - **List**（`strength: [8.0, 4.0]`）：讀作 `[水平, 垂直]`。Runtime 執行
    `velocity += {dir.x * 水平, 垂直, dir.z * 水平}`——**垂直分量是絕對帶號增量，
    不是 `direction.y` 的縮放係數**。水平必須是非負有限值，垂直必須有限，兩者
    不能同時為零；水平為 0 就是純垂直發射。
  action 那一行永遠是 `strength: params.strength`；兩種形式可以寫在 graph parameter
  的 default，也可以寫在 binding：

  ```yaml
  # common/action_apply_impulse.yaml：strength 沒有 default，由持有者提供
  parameters:
    strength: null
  # projectile binding
  parameters:
    strength: [12.0, 5.0]   # list 形式：水平 12 m/s、垂直 5 m/s
  ```

  Binding 給 list 就是 list 語意。Graph default 是 list 時，binding 若給純量會被
  **拒絕**，而不是默默改成 radial 並丟掉垂直分量。差別不是語法糖，見下方
  「為什麼垂直分量必須是絕對值」。
- `direction`：只能綁定 `event.direction`、`event.subject_direction`，或由 graph 的
  `direction` parameter 提供 vec3 default。Vec3 default 必須非零且有限，且目前只
  允許用在名為 `direction` 的 parameter 上。
- 不接受 `collision_mask`（ABI 105 移除）；見 §2.5。
- `cancel_fall`：`true`／`false`，字面值或 `params.<name>`，預設 `false`。`true` 時，正在下墜的 target
  往下的速度先歸零，再加上這次的 impulse；上升中和水平速度照舊相加。給跳躍用（Jump 法杖）。
- `lockout_ticks`：字面值或 `params.<name>`。非負整數，上限 `KERNEL_MAX_IMPULSE_LOCKOUT_TICKS`（300，30 Hz
  下的十秒）。擊退期間有多少 tick 不允許 target 自己的 movement input 重新決定
  水平速度，詳見下方 Authoring 注意。**省略或 0 等同舊行為**，既有 template 不需
  改動。時長 author 在 action 上而非 target 上，所以重型火箭可以鎖得比輕推久。
- 此 action 不接受 `position`、`amount`、`owner`、`entity_template`、
  `item_template`、`quantity` 欄位。

適用於 entity-backed 與 projectile-backed triggers。Status lifecycle trigger 不接受
`apply_impulse`。`event.direction` 只在 `on_activated`、`on_collision`、
`on_projectile_impact`、`on_expired`、`on_item_used` 可用，因此
`on_health_depleted` 與 `on_destroy_entity` 上的擊退必須改用 vec3 default。

`event.subject_direction` 與 `event.direction` 的差別，在 area effect 上最明顯：
`direction` 是徑向，一次爆炸對每個目標各是一個向量；`subject_direction` 是**該
projectile 自己的行進方向**，同一次事件的所有目標共用同一個。會移動的 area effect
（`speed` 非零）要「把捲到的東西往前帶」時用它，固定爆炸要「往外炸開」時用
`direction`。

它只在 `on_projectile_impact` 與 `on_expired` 可用——其他 trigger 的 subject 沒有
行進方向可報。而且**不會動的 projectile 不能引用它**：`speed` 為 0 的 area effect
上寫 `event.subject_direction` 會在載入期被拒，因為它只會是零向量，而零向量會讓
整個 batch 在 runtime 被拒。

Runtime 效果：

- Actor：`Velocity` 增加該速度量，同時 `MovementState` 被強制設為 airborne，並清除
  ground normal 與支撐體。若不清掉 grounded 狀態，下一 tick 的 movement solver 會
  依斜面重算垂直速度，把上拋量吃掉。
- Prop：切換為 in-flight、解除 carry、重新啟用 collider，之後由 thrown prop motion
  以**直線** motion model 前進，不套用重力。In-flight prop 只有在 collision trigger
  system 掃到 static contact 時才會落地並轉回 placed，而該 system 只處理有
  `on_collision` binding 的 prop：因此要被推動的 prop 應同時 author `on_collision`
  trigger，否則會一路直線滑行到 lifetime 結束。

`force_resistance` 由 actor 或 prop entity template authoring（預設 0），語意是
**門檻而非減量**：未超過門檻時整個 impulse 被忽略，不做任何衰減。比較用的量值：
純量形式就是 `strength` 本身（位元不變，既有 template 的判定結果不可能移動）；
list 形式取 `max(水平, |垂直|)`，所以一個推不動重型目標的水平力道，仍可能靠夠大的
垂直分量把它頂起來。

```yaml
# actor 或 prop entity template
entity_type: prop
force_resistance: 15.0   # 有效強度 <= 15.0 的 impulse 完全推不動
```

`force_resistance` 在 ABI 105 之前叫 `impulse_resistance`；舊鍵會被拒絕並提示新名稱。
`apply_impulse`、`apply_pull` 與 `apply_status` 的 `strength` 都和它比較。冰塊
（`204_prop_ice_block.yaml`）是 `15.0`：火箭爆炸 binding 的 `strength: [12.0, 5.0]`
有效強度是 `max(12, 5) = 12`，低於 15，所以推不動冰塊——這是刻意的，掩體不該被一發
火箭吹走。

Authoring 注意：

- Impulse 在 trigger 所屬 tick 的 command commit 階段套用，於**下一個** movement
  tick 才反映到位置。
- **水平擊退需要 `lockout_ticks` 才會成立。** Movement solver 每個 tick 由 input
  重新決定水平速度，而且不只玩家會被影響：repo 內每個 AI controller 都刻意每 tick
  送剛好一個 input（見 `game_server/src/agent_chaser_controller.cc` 的註解），sentry
  更會另外每 tick 無條件覆寫整個 `Velocity`。所以「沒有 input 的 AI actor 會保留
  水平速度繼續滑行」就 movement solver 單獨看雖然成立，實務上沒有任何 actor 處在
  那個狀態。`lockout_ticks > 0` 會在 target 上掛一個 server-only 的
  `ImpulseLockout`，在時效內同時擋掉兩個覆寫點：movement solver 不用 input 重建
  水平速度，`EntityStateSystem::set_velocity` 直接回 false。閘門放在 set_velocity
  這一層而不是各個 controller 裡，所以新寫的 AI controller 不必知道這條規則。
- Lockout 的解除條件是 **N ticks 或落地，取先到者**；但落地解除不會在武裝的那一
  tick 生效。apply_impulse 會把 actor 強制設為 airborne，站在地上的目標挨了純水平
  擊退後，同一個 movement step 就會重新落地——若不排除武裝當 tick，長距離平推
  剛好是 lockout 完全失效的那個 case。
- **為什麼垂直分量必須是絕對值。** Area effect 交給 apply_impulse 的
  `event.direction` 是「爆心 → 命中點」的徑向單位向量，爆心與目標同高時
  `direction.y ≈ 0`。若 list 形式的垂直數字是 `direction.y` 的縮放係數，乘上零
  還是零，一個平地爆炸無論垂直數字寫多大都做不出向上發射。改成絕對增量之後，
  `[8.0, 4.0]` 就直接讀作「水平推 8、垂直抬 4」，而 `[0.0, 10.0]` 是純發射。
  想要「垂直分量跟隨徑向的正負」時，純量形式就是現成的退路。
- **Area effect 預設打不到發射它的人**。overlap query 以 shooter 作為
  `ignored_entity_net_id`，而 spawn chain 會把 shooter 一路帶下去，所以 rocket 與
  它命中後生成的爆炸過濾的是同一個 actor。要做自推（rocket jump）必須在該 area
  effect projectile template 上 author `hit_instigator: true`；同一個 query 同時
  餵 damage 與 impact trigger，所以打開它等於連自傷一起打開。注意側別 mask 不能
  用來做這件事：`GameplaySide` 只掛在 prop 上，actor 完全不帶，所以 `hostile_side`
  之類的 mask 對 actor 不生效。
- Client prediction 只在「本地預測的 area effect projectile 擊中本地玩家」這條路徑
  上預先套用 impulse，而且該 area effect 必須 author
  `sync_mode: local_predicted_deterministic`（預設是 `server_snapshot_only`），
  若是本地玩家自己發射的，則該 template 必須 author `hit_instigator: true`——
  否則 authority 會把他過濾掉，預測就會套一個永遠不會被 snapshot 確認的位移。
  其餘情況一律等 authoritative snapshot。Client 對本地玩家預先套用 impulse 時
  也會同步起算 lockout，並用與 authority 相同的推導擋住預測用的水平 input——
  兩邊必須一致，否則預測會走開 N ticks 再被 reconciliation 硬拉回來。

目前 projectile-backed triggers 接受 `apply_damage`、`apply_health_change`、
`apply_impulse`、`apply_pull` 與 `spawn_projectile` actions。

### 4.5 `apply_pull`

把 actor **送到一個目的地**，而不是推它一下。與 `apply_impulse` 是兩種不同語意：

| | `apply_impulse` | `apply_pull` |
|---|---|---|
| 對速度做什麼 | **加上**一個速度增量 | **取代**成算出來的速度 |
| 作者寫什麼 | 速度（m/s） | 目的地與滯空時間 |
| 目標原本在跑、在飛 | 會被算進去 | 不影響 |
| 同一 tick 兩次命中 | 相加 | 後者為準 |
| 距離 | 不影響速度 | 速度依距離逐一計算 |

兩種寫法，二選一：

```yaml
# 拉向一點：落在離 anchor distance 公尺處，在目標原本那一側
- type: apply_pull
  target: params.target
  anchor: params.anchor      # binding: event.subject_position 或 event.position
  distance: 1.0              # >= 0；0 = 拉到點上
  airtime_ticks: 24          # 1 .. KERNEL_MAX_IMPULSE_LOCKOUT_TICKS
  max_speed: 12.0            # > 0，水平速度上限（m/s）

# 沿方向移動：從目標所在處沿方向的水平分量移動 distance 公尺
- type: apply_pull
  target: params.target
  direction: params.direction  # binding: event.direction 或 event.subject_direction
  distance: -3.0               # 有號、不可為 0；負值 = 往反方向（例如拉回攻擊者）
  airtime_ticks: 20
  max_speed: 12.0
```

- `anchor`／`direction` 必須綁定 event expression，不接受 vec3 default：固定的
  anchor 會是世界上的某個定點，固定的方向則沒有參考對象。
- `strength`（必填，> 0）只用來和目標的 `force_resistance` 比較（嚴格大於才拉得動），
  不影響發射速度。
- `distance`、`airtime_ticks`、`max_speed`、`strength` 可寫字面值或 `params.<name>`；
  `common/action_apply_pull` 四個都由 binding 提供。由 binding 提供的值在編譯時做與
  字面值相同的範圍檢查。
- 只作用在 actor。Prop 被推動後直線飛行、不受重力，沒有滯空時間能讓它落在目的地。
- 不接受 `collision_mask`、`lockout_ticks`：lockout 自動設為滯空時間加 2 tick，
  落地時照常解除，所以擊倒（knockdown）、擋新 action 的規則與擊退相同。
- Status lifecycle trigger 不接受 `apply_pull`。

Runtime 在 command commit 當下，依目標**當時**的位置算出目的地與速度：

- 垂直速度 = `-g × dt × (N + 0.5) / 2`，g 用目標自己的 gravity。Movement solver
  是 semi-implicit Euler，且只有「會穿入地面」的那一步才算落地；把零點放在第 N 步
  中間，落地 tick 就固定是 N，不受浮點誤差影響。`apply_pull_test` 以實際的
  movement solver 驗證：9 種起點與滯空組合都在第 N tick 落地，誤差 2 cm 內。
- 水平速度 = 水平位移 ÷ (N × dt)，超過 `max_speed` 時等比縮小，沿同一條線落得比較近。
- 拉不拉得動只看 action 的 `strength` 是否大於目標的 `force_resistance`，與目標站在
  哪裡無關。
- 同步沿用 `ActorImpulseBatch`（送的是實際速度），不需要新的封包。本地玩家被拉時
  **沒有 client 預測**，等 authoritative snapshot 修正。

範例：`common/action_apply_pull`，由 `pull_blast`（吸引手榴彈）與 `tornado` 以各自的
數值綁定。Tornado 的滯空（18 ticks）比觸發間隔（15 ticks）長，飛行中的目標會被下一次
拉到——這是預期效果。

### 4.6 `open_ui`

建築物要求開啟自己的介面。建築物是哪一種（休息帳篷、商店……）只由這個 action 的
`ui_id` 決定：建築物的 `on_activated` 綁定哪個 graph，它就是哪種建築。

```yaml
- type: open_ui
  target: params.target   # 綁定 event.instigator：啟動建築的 actor
  ui_id: 1                # 1 = 休息 UI；數值的意義由遊戲定義，kernel 不解讀
```

- 只能用在 entity 的 `on_activated` trigger。只有啟動事件有「誰在要求」。
- `ui_id` 可寫字面值或 `params.<name>`，必須非 0。
- Runtime 只發出 `KernelEventType_UiOpened`（`net_id` = 建築、`related_net_id` =
  啟動者、`peer_id` = 啟動者的 owner peer、`code` = `ui_id`），其他什麼都不做。
  要不要讓 actor 進入建築，由 game_server 收到事件後決定，再透過
  `Kernel_ServerEnqueueEntityShelter` 執行。
- 事件只存在伺服器端，不會同步給 client。

範例：`common/action_open_ui`，帳篷 binding 寫 `ui_id: 1`、初始營地 `2`、野營 `3`。

### 4.7 `lock_strike`

在事件發生的位置做一次「鎖定打擊」，規則和鎖定武器（Chain Lightning、Magic Missile）
相同：在範圍內挑最近的 M 個目標、被靜態牆擋住的跳過、丟出者自己和他控制的單位永遠
不會被鎖定。設計與決策見 `docs/LOCK_STRIKE_ACTION_PLAN.md`。

```yaml
- type: lock_strike
  collider: params.collider           # 鎖定範圍：damage purpose 的 sphere 或 cone
  projectile_template: params.template # shot：傷害、collision_mask、M、飛行時間
  mode: params.mode                   # instant | missile
  position: params.position           # 綁定 event.position
  direction: params.direction         # 綁定 event.direction；cone 必填，sphere 忽略
  origin_lift: params.origin_lift     # 起點往上抬幾公尺，0..5，預設 1.0
  repeat:
    interval_ticks: params.repeat_interval
    count: params.repeat_count
```

**範圍和 shot**
- `collider` 必須是帶 `purpose: damage` 的 sphere（各方向都算）或 cone（沿
  `direction`，用 3D 角度判斷）。
- shot 提供：
  - `damage`：每個目標的傷害
  - `collision_mask`：打哪一邊，通常是 `hostile_side`
  - `max_hit_count`：M，上限 16
  - `lifetime_ticks`：missile 模式下，飛完整個範圍要幾 tick，1..255
- shot 從來不會生成。但仍然要給它一個 collider：只載入 projectile、不載入 prop 的
  loader 看不出它是誰在用，沒有 collider 的 shot 會驗證失敗。

**模式**
- `instant`：鎖到的目標在當 tick 一起扣血。
- `missile`：對每個鎖到的目標各射一顆必中飛彈。傷害在發射時就決定，到達時才扣血；
  目標在途中死掉就取消。

**起點**：`position` 往上 `origin_lift` 公尺。頭上有地形或靜態障礙時，停在它下方
0.1 m。貼地破掉的瓶子，視線才不會被地面起伏擋住。

**repeat**
- `count` 0 或 1（`interval_ticks` 0）表示只打一次。
- 多次時：
  - `count` 2..16
  - `interval_ticks` ≥ 1
  - `interval_ticks × (count − 1)` ≤ 255
- 第一次在 graph 執行當下打，之後每隔 `interval_ticks` 從同一位置、同一方向再打一次，
  每次都重新鎖定（死掉的目標不會再被選）。
- 觸發的實體不見了也會打完，瓶子在第一次就碎了。
- 整台 server 同時最多 256 組 repeat 排程。滿了的時候，帶 repeat 的打擊會讓整個
  batch 被拒絕，包括瓶子的自我傷害，所以瓶子會留著，有空位時再觸發。

**限制**
- 只能用在 entity 自己的 trigger（`on_collision`、`on_activated`、
  `on_health_depleted`、`on_destroy_entity`、`on_enter`、`on_overlap`、`on_exit`）。
- projectile、item、status 的 trigger 都不接受。
- 瓶子的 graph 由「沒有人」（instigator 0）以丟出者的 peer 執行，所以擊殺不算在丟出者
  身上，和其他瓶子相同。

**Client 看到什麼**
- instant 打擊會變成 `Kernel_PollLockStrikeEvents` 的事件，帶
  `KERNEL_LOCK_STRIKE_FLAG_GRAPH`：
  - `commit_index` 是第幾次打擊
  - `action_instance_id` 是 shot 的 `projectile_template_id`。沒有武器可查
    （`selection.weapon_id` 為 0），VFX 就用它找 prefab
  - 弧畫到被打中的目標
  - 鎖不滿 M 個時，其餘的弧由 client 在範圍內補上
- missile 會出現在 `Kernel_GetLockMissiles`，帶 `KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN`，
  從 `origin` 發射，shooter 可能是 0，`projectile_template_id` 是 shot 的 id。
- 紀錄只送給看得到任一目標，或玩家離起點 40 m 以內的 client。

範例：
- `common/action_lock_strike`
- `common/action_lock_strike_and_damage_self`，加上瓶子 `chain_lightning_bottle`（228）
  和 `magic_missile_bottle`（229）。

Status lifecycle 目前支援的 actions 為 `apply_damage`、health change、status
apply/remove 與 speed modifier。Lifecycle safety contract 僅允許 `on_apply` 使用
damage、health change、speed modifier；`on_tick` 與 `on_expire` 不提交 speed
modifier，lifecycle callback 也不允許任意 nested status mutation。

Status replacement semantics：same-channel replace 依序執行 old `on_expire`、移除
old modifier、建立 new instance、執行 new `on_apply`。Refresh 保留 instance 與
stack count，只更新 latest source、owner peer 與 expiry。Stack 保留 instance 與
applied tick、增加 stack count；達到 max stack 時依 `refresh_on_stack` 決定是否只
更新 expiry。這些語意不由 Action Graph YAML 重新定義。

### 4.7.1 `lock_strike` 的固定目標與數量範圍（ABI 110）

- `target: event.target`：每一次 repeat 都只打這個 actor，不搜尋鎖定範圍；
  目標死亡或消失後，剩下的 repeat 不再發射。只能綁 `event.target`。
- `repeat.count: [min, max]`：每次施放用 deterministic seed 在範圍內挑一個數量
  （1 ≤ min ≤ max ≤ 16），以最大值檢查整段長度不超過 255 tick。
- `lock_strike` 現在也可以寫在投射物的 trigger 裡（`on_projectile_impact`、`on_expired`）。
  `on_expired` 的 `event.target` 只有 actor strike 的 cast 會帶，其他投射物到期時是 0，
  `lock_strike` 遇到 0 會直接略過。
- 範例：`common/action_lock_missile_volley_at_target`（Lock-on Magic Missile，12–16 發，間隔 3 tick）。

### 4.8 `possibility`（任何 action，ABI 110）

在 action 上寫 `possibility`，這個 action 只在一部分 event 執行：

```yaml
actions:
  - type: apply_status
    target: params.target
    status: params.status
    possibility: params.possibility   # 或直接寫數字，例如 30
    when: event.has_target
```

- 值是**整數百分比 1–100**。不寫等於 100，一定執行。
- 0、101、小數（例如 `0.3`）、負數都會在載入時報錯：0.3 和 30 容易搞混，所以一律拒絕。
- 不能寫在 `spawn_projectile` 和 `lock_strike` 上：client 重現 derived chain 時不擲骰。
- 擲骰是 deterministic 的：seed 由 instigator、action instance、launch salt、
  action 在 graph 裡的 index、event 的 target、status instance 和 server tick 組成
  （`engine/src/simulation/public/deterministic_random.h`）。
  所以一次爆炸會對每個被打到的 actor 各擲一次；同樣的輸入在任何平台都得到同樣的結果。
- 只在 authoritative simulation 執行（和其他 action 一樣），client 不擲骰。
- 範例：`common/action_apply_status_if_target` 的 `possibility` 參數預設 100；
  Ice Spike 的爆炸（`ice_spike_cone_blast`）用 `common/action_apply_impulse_and_status`
  同時頂起目標並綁 `possibility: 30` 附加 freeze；機率只作用在 status，頂起一定執行。

### 4.9 `apply_block_movement`（status on_apply，ABI 110）

和 `apply_block_actions` 同樣的規則：只能寫在 status 的 `on_apply`，目標只能是
status 自己的 subject，除了 `target`（和 `when`、`possibility`）以外沒有其他欄位。
status instance 存在期間：

- actor 不會自己移動：輸入和 AI 都無效，leap 和 charge 都會被拒絕，進行中的 charge 會結束。
- 推力照樣有效（擊退、水柱），重力照常。
- stagger 不會累積（plan D11）。
- 設定 `KERNEL_VISUAL_FLAG_DOWNED`（0x8000），Unity 用它播倒地動畫；
  本地玩家的預測也看這個旗標停止移動。

範例：`derived/status_effect/action_paralysis_apply`（block_actions + block_movement），
用在 status `paralysis`（1008，120 tick）；Call Lightning 的落雷以 `possibility: 25` 附加。

---

## 5. Multi-action Use Case：同時傷害自己與碰撞目標

這是 multi-action 的標準 vertical slice。Graph 定義兩個依序執行的 damage
actions：

```yaml
id: action_apply_damage_to_source_and_target

parameters:
  source: null
  target: null
  self_damage: 1
  target_damage: 1

actions:
  - type: apply_damage
    target: params.source
    amount: params.self_damage

  - type: apply_damage
    target: params.target
    amount: params.target_damage
```

Prop binding：

```yaml
id: 201
name: collision_damage
entity_type: prop

health:
  hp: 1
  max_hp: 1

physics:
  collider_template: collision_damage_prop_hitbox

triggers:
  on_collision:
    action_graph: action_apply_damage_to_source_and_target
    parameters:
      source: self
      target: event.target
      self_damage: 1
      target_damage: 25
```

執行結果：

1. Batch 先確認 prop 與 collision target 都是有效 damage target。
2. 兩個 commands 通過 preflight 後，依 YAML 順序提交。
3. Prop 受到 1 點傷害；collision target 受到 25 點傷害。
4. 同一 logical collision event 重送時不會再次套用。

參考實作：

- `game_server/gameplay_catalog/action_graph_templates/common/action_apply_damage_to_source_and_target.yaml`
- `game_server/gameplay_catalog/entity_templates/201_prop_collision_damage.yaml`

---

## 6. 其他 Use Cases

### 6.1 啟動 Prop 後傷害指定目標

```yaml
triggers:
  on_activated:
    action_graph: action_apply_damage
    parameters:
      target: event.target
      amount: 25
```

Guideline：呼叫 activation API 時必須提供 target；若此互動不保證有 target，應改用
不依賴 `event.target` 的 graph。

### 6.2 Entity 銷毀時生成另一個 Entity

```yaml
triggers:
  on_destroy_entity:
    action_graph: action_spawn_entity
    parameters:
      template: collision_damage
      position: event.position
      owner: event.instigator
```

Binding 與 event snapshot 必須在原 entity 刪除前保存。Graph 不應再提交
`destroy_self`；實際刪除仍由 Entity Lifecycle System 負責。

### 6.3 Projectile 命中後生成 Explosion Projectile

```yaml
triggers:
  on_projectile_impact:
    action_graph: action_spawn_projectile
    parameters:
      template: rocket_explosion
      position: event.position
      direction: event.direction
```

Guidelines：

- `hit_response` 負責 projectile 的 destroy/continue/bounce/attach outcome。
- Action Graph 只負責命中後的 gameplay side effects。
- 若 parent projectile 與 explosion 都有 damage，兩者都生效：直擊與爆炸是不同階段。
- Graph 只在 authoritative simulation 執行；client prediction 不得再次生成。

### 6.4 Projectile 到期後生成效果

```yaml
triggers:
  on_expired:
    action_graph: action_spawn_projectile
    parameters:
      template: lingering_area
      position: event.position
      direction: event.direction
```

`on_expired` 與 `on_projectile_impact` 是不同 gameplay facts。兩者可使用相同
action schema，但 graph ID、trigger binding 與 exactly-once key 應清楚反映各自語意。

### 6.5 爆炸命中後造成傷害與擊退

Area effect projectile 對半徑內每個 target 各發一次 `on_projectile_impact`。傷害與
falloff 寫在 projectile 上，由傷害管線依每個 target 的距離計算；graph 只負責擊退：

```yaml
# projectile_templates/8_projectile_rocket_explosion.yaml
type: area_effect
damage: 45
damage_behavior:
  type: area_interval
  damage_interval_ticks: 45
  falloff: linear
triggers:
  on_projectile_impact:
    action_graph: action_apply_impulse
    parameters:
      target: event.target
      direction: event.direction
      strength: [12.0, 5.0]   # 沿徑向推 12 m/s，另外垂直抬 5 m/s
      lockout: 40
```

`common/action_apply_impulse` 同時被 `shockwave_blast`、`grunt_slam_hit`、
`tent_collapse_blast` 以各自的數值綁定。需要硬直時寫在 projectile 上
（`shockwave_blast` 的 `stagger: 150`），不另做一份帶傷害的 graph。

此處的 `event.direction` 是爆心指向 target 的徑向向量，因此擊退方向隨相對位置改變。
「徑向推開 **並且** 往上頂」不能靠改 `direction` 做到——平地爆炸的徑向向量
`y ≈ 0`。這是 `strength` list 形式存在的理由，配合 `lockout_ticks` 才能讓水平那一半
真的留在 target 身上，見 §4.4。

Guidelines：

- 傷害走傷害管線，擊退走 graph batch；兩者時序與過去相同：傷害在管線確認時套用。
- 推不推得動 prop 由目標的 `force_resistance` 與執行器的類型限制決定，graph 不寫 mask。
- 擊退強度與傷害是各自獨立的數值，不應以 damage 反推 strength。

參考實作：

- `game_server/gameplay_catalog/action_graph_templates/common/action_apply_impulse.yaml`
- `game_server/gameplay_catalog/projectile_templates/8_projectile_rocket_explosion.yaml`

---

## 7. Command Batch 與 Exactly-once 契約

每個 Trigger Event 產生一個有序 command batch。

### 7.1 Batch Preflight

1. 解析所有 binding expressions。
2. 驗證所有 parameter/action input types。
3. 驗證 runtime targets、template references 與 finite vectors。
4. 任一 command 驗證失敗時，整批拒絕，不提交 side effect。
5. 全部通過後才依 YAML 順序 commit。

目前支援的本機 simulation commands 會在 preflight 後提交。未來新增會呼叫外部
服務或產生不可逆 side effect 的 action 時，必須先提供 transactional queue、rollback
或其他明確的 all-or-nothing 機制，不能直接插入既有 batch commit loop。

### 7.2 Deduplication Key

```text
(requester peer, request_id, trigger event type, sequence)
```

- `requester peer` 將不同 peer 的 request namespace 分離。
- `request_id` 識別外部 request 或內部 deterministic event request。
- `trigger event type` 避免同一 request 的不同 gameplay fact 互相誤判。
- `sequence` 區分同一 request/tick 內的多個 event occurrence。

World-level ledger 使用 bounded retention，且以 authoritative simulation tick 作為
唯一時間單位。`history_ms` 只在 server tick config 初始化時換算成
`ceil(server_tick_rate * history_ms / 1000)` 個 ticks，再加一個 tick 作為 boundary
allowance；client presentation 的毫秒內插不參與 ledger retention。因此
exactly-once 只保證在此合法 replay window 內。
Lookup 使用 hash index，retention 使用獨立的 commit-tick ordering。每個 simulation
tick 集中 prune 一次，且使用 wrap-safe tick distance。

Batch 必須先完成 dedup reservation 才能提交 side effects。Duplicate 的處理結果是
idempotent success/no-op：不重新執行 commands，也不回報錯誤。Capacity 滿時不驅逐
仍在 window 內的 entry；reservation 失敗時不執行 side effect。失敗 batch 取消
reservation，成功 batch 才轉為 committed entry。

### 7.3 Deterministic Ordering

Dispatcher 依下列欄位排序 queued triggers：

```text
server_tick
→ event.subject
→ sequence
→ event.type
→ event.target
→ request_id
```

同 tick 可能多次發生的事件必須配置穩定且不重複的 sequence。不得使用永遠為 0 的
sequence 代表多個不同 collision/impact occurrences。

---

## 8. Kernel ABI 與 Compiled Representation

目前 Kernel ABI version 為 105；packet schema version 為 32，snapshot schema
version 為 30。

```text
KernelActionTriggerDefinition
├─ legacy first-action mirror
├─ action_count
└─ actions[KERNEL_MAX_ACTION_GRAPH_ACTIONS]
```

- `KERNEL_MAX_ACTION_GRAPH_ACTIONS = 8`。
- `KERNEL_MAX_ACTION_REPEAT = 32`：單一 `spawn_projectile` 最多展開的數量。
  `KernelActionDefinition` 帶有 `spawn_lifetime_ticks` 和 `repeat_*` 欄位（ABI 94）。
- `action_count > 0` 時，固定 action array 是權威資料。
- Legacy scalar fields 暫時保存第一個 action 的 mirror，供過渡相容使用。
- Runtime compiler 將 ABI definitions 轉換為 `ActionGraphTemplate::actions` vector。
- Catalog hash 會包含 graph action list，action 順序改變也會改變 hash。

新增 action type 時必須同步更新：

1. YAML schema 與 loader。
2. `ActionGraphActionConfig`。
3. Kernel ABI action definition 與 ABI version。
4. Runtime compiled action variant。
5. Binding validator、evaluator 與 command executor。
6. Catalog hash。
7. C header、catalog、simulation 與 completion smoke tests。

---

## 9. Authoring Guidelines

### 9.1 應遵守

- Graph 放在 `common/` 或 `derived/<owner_type>/`，ID 依 §2.4 命名。
- Graph 描述可重用行為；持有者專屬的數值與 reference 放在 binding。只有數值不同時
  共用同一份 graph。
- 命中的傷害與硬直寫在 projectile 上，graph 只放附加效果。
- Required parameter 使用 `null`，可合理共用的數值才提供 default。
- 使用 `self`、`event.*` 表達 runtime context，不把它們當普通字串常數。
- 保持 action list 短小且具單一 gameplay 目的。
- 依 action 順序具有語意時，新增測試固定該順序。
- Projectile attribution 一律使用 execution provenance。
- 擊退方向以 gameplay 需求選擇來源：需要隨相對位置變化時綁 `event.direction`，需要
  固定方向時用 `direction` parameter 的 vec3 default。
- 生命週期 outcome 留在 Projectile/Entity Lifecycle System。

### 9.2 應避免

- 不要用 parameter 動態選擇 action type。
- 不要在 Action Graph 中處理 raw input mapping、按鍵 debounce 或 interaction range
  check。
- 不要引用 trigger schema 不提供的 `event.*` 欄位。
- 不要假設 optional `event.target` 永遠存在。
- 不要用 `apply_impulse` 表達持續性的位移或速度變化；持續效果屬於 status effect 的
  speed modifier，`apply_impulse` 只是一次性的速度增量。
- 不要讓 predicted client 與 authoritative server 各執行一次 gameplay side effect。
- 不要用多個 actions 模擬缺乏 transaction semantics 的外部工作流。
- 不要為 inventory-only item 強迫建立沒有 gameplay 必要的 ECS entity。

---

## 10. Validation 與常見錯誤

Catalog load/compile 會拒絕：

- 空白或重複的 graph/parameter ID。
- 0 個或超過 8 個 actions。
- 未支援的 action type 或 action field。
- Action 引用未宣告的 parameter。
- Binding 遺漏 required parameter。
- Binding 傳入未宣告或重複 parameter。
- Parameter type 與 action schema 不相容。
- 未知或不適用於 trigger 的 `event.*` expression。
- 無效 Entity/Projectile Template reference。
- Projectile trigger graph 使用 `apply_damage`、`apply_health_change`、
  `apply_impulse`、`apply_pull`、`spawn_projectile` 以外的 action。
- Status lifecycle graph 使用 `apply_impulse` 或 `apply_pull`。
- `apply_pull` 同時寫了 `anchor` 與 `direction` 或兩者都沒寫；缺 `airtime_ticks`／
  `max_speed`；`airtime_ticks` 為 0 或超過上限；`max_speed` 不為正；`anchor` 模式的
  `distance` 為負，或 `direction` 模式的 `distance` 缺少或為 0。
- `anchor`／`distance`／`airtime_ticks`／`max_speed` 寫在 `apply_pull` 以外的 action 上。
- `apply_pull` 缺 `strength` 或不為正。
- `open_ui` 用在 `on_activated` 以外的 trigger、缺 `ui_id` 或為 0，或帶有 `target`
  以外的欄位；`ui_id` 寫在 `open_ui` 以外的 action 上。
- `apply_pull` 的 anchor/direction 用 vec3 default，或綁定到其他 expression；
  `event.subject_position` 用在 projectile trigger 以外的 trigger。
- `apply_impulse` 的 `strength`：純量形式非有限或不為正；list 形式不是剛好兩個
  數字、水平為負、任一項非有限，或兩項同時為零。
- `apply_impulse` 的 `lockout_ticks` 超過 `KERNEL_MAX_IMPULSE_LOCKOUT_TICKS`。
- 非 `strength` parameter 使用 list default。
- 任何 graph action 寫了 `collision_mask`（ABI 105 移除）。
- Graph ID 不等於檔名、不是 `action_` 加小寫 snake_case，或跨目錄重複。
- Graph default 是 `[水平, 垂直]` 的 `strength` 被 binding 以純量覆寫。
- Binding 提供的 `lockout_ticks`、pull 數值、`ui_id`、`placement` 不是完整的合法值
  或超出範圍。
- Projectile 的 `stagger` 非有限或為負。
- Entity template 仍寫舊鍵 `impulse_resistance`。
- `apply_impulse` 的 `direction` 既不是 `event.direction`，該 parameter 也沒有 vec3
  default。
- 非 `direction` parameter 使用 vec3 default，或 vec3 default 是零向量／非有限值。
- Entity template 的 `force_resistance` 非有限或為負。
- Projectile impact/expired graph reference cycle。

Runtime protection 包含：

- Binding event type 與實際 event 不一致。
- 無效/已不存在的 damage target 或 owner。
- 非 finite position/direction。
- 非正整數或超過 `uint16` 的 damage amount。
- 未通過形式檢查的 impulse strength、非有限或零長度的 impulse direction（整批拒絕）。
- Impulse target 不是 actor，也不是擺在世界上、非攜帶中的 prop，或有效強度未超過
  `force_resistance`（套用時略過該 command，不影響同批其他 commands）。
- 非 authoritative execution 不會產生 gameplay commands。

---

Owner peer 的 status full-state 使用 reliable delivery；remote action presentation
events 是 best-effort，遺失時由後續 reliable full-state 修正 owner state。Remote
presentation dedup 不改變 authoritative status ledger 的 exactly-once contract。

## 11. 新 Use Case 整合流程

1. 確認需求代表已發生的 gameplay fact，而不是 input command 或 state transition。
2. 選擇既有 trigger；若無適合 schema，再新增 typed Trigger Event。
3. 優先重用 `common/` 的 graph 並在 binding 給數值；確實需要專屬流程才建立
   `derived/<owner_type>/` graph。
4. 在 entity/projectile template 提供 binding parameters。
5. 確認所有 `event.*` 欄位屬於該 trigger schema。
6. 確認 batch 內所有 actions 可提供一致的 transaction semantics。
7. 為 multi-action ordering、invalid expression 與 duplicate dispatch 增加測試。
8. 執行 catalog test、最小 simulation/kernel test，再執行 completion smoke。

Review checklist：

- [ ] Graph action count 在 1～8。
- [ ] Required parameters 都由 binding 提供。
- [ ] Action input types 可由 schema 唯一推導。
- [ ] Optional target 的空值行為已定義。
- [ ] Trigger event 有穩定 request ID 與 sequence。
- [ ] Duplicate dispatch 不會重複產生 side effect。
- [ ] Client prediction 不會執行 authoritative graph。
- [ ] Entity/projectile lifecycle 只有一個權威系統。
- [ ] Catalog hash 與 ABI 變更已納入測試。

---

## 12. Pending Status Semantics

- Resistance — pending
- Immunity — pending
- Dispel — pending

Pending 項目不是 authoring contract：不接受對應 YAML key、不保留 ABI 欄位、不建立
runtime 或 gameplay behavior tests。它們在未來定義前不影響目前 catalog、packet、
snapshot 或 status lifecycle semantics。

## 13. 延後項目：Item System Integration

以下項目尚未納入目前 Action Graph contract：

- `kItemUsed` / `OnItemUsedTriggerTag`。
- Inventory item trigger binding。
- `ItemInstanceRef`。
- 非 ECS item 的 `self` 語意。
- Item-used event dispatch 與 item lifecycle。

必須先由 Prop/Inventory System 決定 item 是 world entity、inventory-only instance、
template + quantity，或可在 world/inventory 間轉換的 instance。Action Graph 不應在
資料模型確定前把所有 item reference 強制收斂成 `EntityId`。

---

## 13. 相關檔案

- Authoring config：`game_server/src/gameplay_config.h`
- YAML loader/compiler：`game_server/src/gameplay_config.cc`
- Kernel ABI：`engine/src/kernel/public/kernel_types.h`
- Compiled runtime model：`engine/src/world/public/components.h`
- Evaluator/dispatcher：`engine/src/simulation/src/action_graph.cc`
- Entity command executor：`engine/src/simulation/src/systems.cc`
- Projectile command executor：`engine/src/simulation/src/projectile_system.cc`
- Exactly-once ledger：`engine/src/world/public/world.h`
- 遊戲內手測載具：`docs/ACTION_GRAPH_TEST_BOTTLES.md`
- 載入／命名／binding 契約測試：`game_server/tests/action_graph_catalog_test.cc`
- 重構計劃與決策：`docs/ACTION_GRAPH_REFACTOR_PLAN.md`
- 已知後續項目：entity hitbox 的雙重幾何來源、weapon_id 反寫 projectile template
  （另一批處理，計劃在 `claude/d4-hitbox-weapon-provenance-plan` 分支）
- 原始設計背景：`docs/plan/Trigger Event Tag 與 Action Graph 設計.md`
