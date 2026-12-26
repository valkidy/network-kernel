# Boss demo 的 stamp 規格：祭壇、國王場地、入口、出口

場景 14 `level_forest_boss` 用的 stamp，給製作者（使用者）看。機制說明見
`MISSION_INTERACTION_AUTHORING.md`。2026-12-14 更新：四個 stamp 都已做好，從
LevelEditor.unity 匯出，並由 `stamps.require` 保證每張地圖都有。

## 1. 現有的 stamp

| stamp | 檔名（`game_server/gameplay_catalog/stamp_templates/`） | 邊長 | 提供 | 每張地圖 |
|---|---|---|---|---|
| 祭壇 | `5_stamp_altar_ground_0001` | 12 m | tag `altar_ground`，`hold_radius: 13` | 3–5 座 |
| 國王場地 | `6_stamp_king_arena_0001` | 48 m | tag `king_arena` | 1 |
| 關卡入口 | `7_stamp_level_entrance_0001` | 12 m | `level_gate_exit`（玩家抵達處） | 1 |
| 關卡出口 | `8_stamp_level_exit_0001` | 12 m | `level_gate_entrance`（回營地的門） | 1 |

祭壇一共 5–7 座（2026-12-26 起，數量與功能由 seed 決定），其中 0–2 座由 seed 決定改放樹冠平台，**那些不用 stamp**：stamp 是地面的高度圖，
放不到離地 24 m 的平台上。

## 2. 高度圖（全部適用）

- 必須是正方形，邊長是 12 m 的倍數，最小 12 m，取樣間距 0.3 m。
- 在 Unity 裡 y = 0 就是地面，也就是 stamp 的邊界。
- 高度是 int16，單位公分，相對 stamp 邊界。**最外一圈取樣必須全部是 0**，否則載入失敗。
- NKHF 檔，flags bit 0 = 1：

| 邊長 | 格數 | 取樣數 | 檔案大小 |
|---|---|---|---|
| 12 m | 40 | 41 × 41 | 3,386 bytes |
| 48 m | 160 | 161 × 161 | 51,866 bytes |

- 座標原點在 stamp 的角落，x、z 從 0 到邊長；中心是 (6, 6) 或 (24, 24)。
- stamp 會被轉 0/90/180/270 度，也可能鏡像，**不要假設哪一邊朝向入口**。
- 外緣 2 m 用來接周圍地面，不要放內容；site 放在這裡會被拒絕。
- 坡度 35 度以下（能走），或 60 度以上且高 1.1 m 以上（當牆）。不要做 40–55 度。
- 四邊內側 3 m 的高度盡量維持在 ±0.6 m 內，layout 用這條線判斷哪一邊是開放的。
- 樹幹會自動避開 stamp 和它的外圈。樹冠道路仍可能從上方經過。

## 3. 祭壇（12 m）

stamp 刻意做小，只放祭壇本身；守點範圍比它大，**stamp 外面的地是地圖自己的**。

| 項目 | 現況 | 原因 |
|---|---|---|
| 祭壇位置 | 正中央 (6, 6)，地面高低差 0–0.5 m | 啟動距離 3 m，獎勵法杖放在旁邊 |
| 守點範圍 | 半徑 13 m，寫在 stamp 的 `hold_radius` | 高度離守點中心超過 8 m 就不計時 |
| 周圍地形 | 200 個 seed 的高低差中位數 0.8 m，最大 1.6 m；樹幹至少離 12 m | 2026-12-14 用場景 14 的規則量的（當時三座都在地面） |
| 進出 | 四邊開放 | 進攻波生成在玩家周圍，也就是 stamp 外面 |
| 避免 | 中間凹陷、能把人推下去的高台 | 被推出守點範圍就停止計時 |

## 4. 國王場地（48 m）

目前的 stamp 整片全平，沒有掩體。改版時照這張表：

| 項目 | 需求 | 原因 |
|---|---|---|
| 國王位置 | 正中央 (24, 24) | |
| 平地 | 半徑 18 m 內高低差 0.5 m 以內 | 國王會停在離目標 14–18 m 的距離 |
| 通道 | 國王要走的地方至少 8 m 寬 | 國王的膠囊半徑 1.8 m，大型單位用半徑 3 m 的 navmesh |
| 掩體 | 可以有 3–4 塊，放在半徑 18–21 m；彼此和邊緣的間距也要 8 m | 給玩家躲遠距離攻擊，又不會卡住國王 |
| 進出 | 四邊都開放 | 玩家可能從任何方向來，方向隨地圖改變 |
| 避免 | 圍牆、場內 1.1 m 以上的台階 | 跳躍攻擊撞到陡壁會往上飛 |

## 5. YAML

由 Unity 的 `Tools > Level Editor > Export All For Kernel` 產生，**不要手改**，把匯出的檔案複製到
kernel。祭壇的內容：

```yaml
id: 5
name: altar_ground_0001
heights: 5_stamp_altar_ground_0001.hf
sites:
  - name: "altar"
    options:
      - {weight: 1, tag: altar_ground, position: {x: 6, y: 0, z: 6}, hold_radius: 13}
biomes: {forest_demo: [plain]}
```

- 祭壇和國王由 game rule 生成，stamp 只標記位置，不要寫 `entity_template`，否則會多出一座。
- `biomes` 一定要有 `forest_demo`：它只收標註過的 stamp，少了標註場景 14 會載入失敗。
- `per_map_limits` 只限制 `entity_template`，**管不到只有 tag 的 site**；數量由場景的
  `stamps.require` 決定。

## 6. 在地圖上的位置

不指定座標，由場景 14 的規則決定，任何 seed 都能用：

```yaml
stamps:
  require:
    - {id: 7, apart: 40.0}
    - {id: 8, apart: 40.0}
    - {id: 6, apart: 60.0}
    - {id: 5, count: 3, apart: 70.0, canopy: {min: 0, max: 2, tag: altar_ground, min_radius: 14.0, apart: 50.0}}
```

`apart` 是和其他必放 stamp 的中心距離，兩個之間取較大的。放不齊就重抽，不會少放。
layout 的硬限制不變：離地圖邊緣至少 12 m，外圈 4–24 m 不能互相重疊、不能壓到懸崖。

實測（2026-12-14，200 個 seed 全部成功，162 個第一次就成功，最差 9 次）：

| 樹冠上的祭壇 | 主線步行中位數 | 範圍 |
|---|---|---|
| 0 座 | 543 m | 436–754 m |
| 1 座 | 809 m | 657–996 m |
| 2 座 | 816 m | 660–967 m |

場景 14 固定用 seed 74（2026-12-26 起）：7 座祭壇，兩座在樹冠上，路線 803 m。

## 7. 改了 stamp 之後

1. 從 Unity 匯出，複製到 kernel。隱藏的場景不會匯出，會有警告。
2. 場景 1、8–13、101、103 的 `pool: [1, 2, 3, 4]` 要保留。stamp 庫是共用的，少了它，
   其他關卡會抽到這四個 stamp。
3. 高度或邊長有變時，重跑 `//game_server:level_route_report`，看成功率和步行距離，
   必要時重挑 seed。
4. 跑 `stamp_sites_test` 和 `scene_flow_startup_test`。
5. 重建 package。stamp 會改變地形庫的 hash，client 和 server 要用同一版。
