# Boss demo 的 stamp 規格：地面祭壇、國王場地

給 stamp 製作者（使用者）的規格，用在場景 14 `level_forest_boss`。機制說明見
`MISSION_INTERACTION_AUTHORING.md`。文中的實測是 2026-12-13 用兩個全平的假 stamp 做的。

## 1. 要做哪些

| stamp | 檔名（`game_server/gameplay_catalog/stamp_templates/`） | 邊長 | tag |
|---|---|---|---|
| 地面祭壇 | `5_stamp_altar_ground_0001.hf` + `.yaml` | 36 m | `altar_ground` |
| 國王場地 | `6_stamp_king_arena_0001.hf` + `.yaml` | 48 m | `king_arena` |

**樹冠上的兩座祭壇不用做 stamp。** stamp 是地面的高度圖，放不到離地 24 m 的平台上。
它們照舊用 `at: {canopy: ...}`。場景 14 裡的 `site: altar_canopy` 只是預留，沒有 stamp 會提供。

## 2. 高度圖（兩個都適用）

- 必須是正方形，邊長是 12 m 的倍數，取樣間距 0.3 m。
- 高度是 int16，單位公分，相對 stamp 邊界。**最外一圈取樣必須全部是 0**，否則載入失敗。
- NKHF 檔，flags bit 0 = 1：

| 邊長 | 格數 | 取樣數 | 檔案大小 |
|---|---|---|---|
| 36 m | 120 | 121 × 121 | 29,306 bytes |
| 48 m | 160 | 161 × 161 | 51,866 bytes |

- 座標原點在 stamp 的角落，x、z 從 0 到邊長；中心是 (18, 18) 或 (24, 24)。
- stamp 會被轉 0/90/180/270 度，也可能鏡像，**不要假設哪一邊朝向入口**。
- 外緣 2 m 用來接周圍地面，不要放內容；site 放在這裡會被拒絕。
- 坡度 35 度以下（能走），或 60 度以上且高 1.1 m 以上（當牆）。不要做 40–55 度。
- 四邊內側 3 m 的高度盡量維持在 ±0.6 m 內，layout 用這條線判斷哪一邊是開放的。
- 樹幹會自動避開 stamp 和它的外圈。樹冠道路仍可能從上方經過。

## 3. 地面祭壇（36 m）

| 項目 | 需求 | 原因 |
|---|---|---|
| 祭壇位置 | 正中央 (18, 18)，周圍半徑 4 m 全平 | 啟動距離 3 m，獎勵法杖放在旁邊 |
| 守點範圍 | 半徑 14 m 內，高低差在 ±1.5 m 內 | 守點半徑 14 m；離守點中心高度超過 3 m 就不計時 |
| 進出 | 四邊都開放，至少 3 個 4 m 以上的缺口 | 進攻波生成在玩家周圍 20–28 m，也就是 stamp 外面 |
| 掩體 | 可以有幾塊 1.1–1.5 m 的矮牆，離中心 6 m 以上 | 擋法師的投射物，但不擋住祭壇 |
| 避免 | 中間凹陷、能把人推下去的高台 | 被推出守點範圍就停止計時 |

## 4. 國王場地（48 m）

| 項目 | 需求 | 原因 |
|---|---|---|
| 國王位置 | 正中央 (24, 24) | |
| 平地 | 半徑 18 m 內高低差 0.5 m 以內 | 和現在的位置相同；國王會停在離目標 14–18 m 的距離 |
| 通道 | 國王要走的地方至少 8 m 寬 | 國王的膠囊半徑 1.8 m，大型單位用半徑 3 m 的 navmesh |
| 掩體 | 可以有 3–4 塊，放在半徑 18–21 m；彼此和邊緣的間距也要 8 m | 給玩家躲遠距離攻擊，又不會卡住國王 |
| 進出 | 四邊都開放 | 玩家可能從任何方向來，方向隨地圖改變 |
| 避免 | 圍牆、場內 1.1 m 以上的台階 | 跳躍攻擊撞到陡壁會往上飛 |

## 5. YAML

兩份都可以直接用。放大或縮小 stamp 時，`position` 要改成新的中心。
特徵名稱是 `plain`，`forest_demo` 只有這一種。

```yaml
# 5_stamp_altar_ground_0001.yaml
id: 5
name: altar_ground_0001
heights: 5_stamp_altar_ground_0001.hf
biomes: {forest_demo: [plain]}
sites:
  - name: altar
    position: {x: 18.0, y: 0.0, z: 18.0}
    options:
      - {tag: altar_ground}
```

```yaml
# 6_stamp_king_arena_0001.yaml
id: 6
name: king_arena_0001
heights: 6_stamp_king_arena_0001.hf
biomes: {forest_demo: [plain]}
sites:
  - name: king
    position: {x: 24.0, y: 0.0, z: 24.0}
    options:
      - {tag: king_arena}
```

- 祭壇和國王由 game rule 生成，stamp 只標記位置，不要寫 `entity_template`，否則會多出一座。
- `per_map_limits` 只限制 `entity_template`，**管不到只有 tag 的 site**。

## 6. 在地圖上的位置

森林的地形是擲骰產生的，**不能指定 stamp 的座標**（`placements` 不能和 `biome` 並用）。
位置由 layout 依 seed 決定，我們只能挑 seed。座標以地圖中心為原點，入口在中心附近。

挑 seed 的條件（直線距離）：

| 條件 | 目標 |
|---|---|
| 兩個 stamp 都有放上去 | 必要 |
| 入口到地面祭壇 | 40–70 m（現在 54 m） |
| 入口到國王 | 50–75 m（現在 62 m） |
| 祭壇和國王的間距 | 50 m 以上（現在 67 m） |
| 總路線 | 不比現在的 857–937 m 長 |

layout 的硬限制：stamp 離地圖邊緣至少 12 m，外圈 4–24 m 不能互相重疊、不能壓到懸崖，
地圖中心 ±16 m 保留給入口。

實測（36 m + 48 m，`stamps: {density: 35000.0, min: 2, max: 2}`）：

- seed 1–60 都能產生地圖。31 個兩者都有，11 個只有祭壇，18 個只有國王。
- 抽 stamp 時可以重複，所以無法保證兩種各一個。缺的那個會退回場景 14 寫的固定座標。
- 例：seed 56 的祭壇在 (6, -54)、國王在 (48, 0)，離入口 54 m 和 48 m，彼此 68 m。
- 這些只證明放得進去。真的 `.hf` 會改變結果，**seed 要等 stamp 做好再挑**。
- 沿用現在的設定（seed 11、`min: 0, max: 4`）不行：只抽到國王場地，離沒有 stamp 的祭壇只有 28 m。

## 7. 交給 Claude 之後的步驟

1. 放入兩個 stamp，場景 14 的 stamp 數量改成 `min: 2, max: 2`。
2. **其他關卡加上 `pool: [1, 2, 3, 4]`**：場景 1、8、9、10、11、101、103 的 `stamps:`。
   stamp 庫是共用的，`biomes` 標註擋不住抽選。不加的話，實測場景 1 的固定地圖會改變，
   沙漠（場景 8）的 9 個名額有 2 個抽到放不下的 stamp 而重擲。加了之後兩者都和原本相同。
3. 挑 seed，重量路線，確認樹冠祭壇的備用座標仍指到想要的平台。
4. 更新 `scene_flow_startup_test`（祭壇座標），並加上「祭壇和國王來自 tag」的檢查。
5. 重建 package。新 stamp 會改變地形庫的 hash，client 和 server 要用同一版。
