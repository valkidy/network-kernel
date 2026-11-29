# 沙漠生態系：參數表與 recipe 欄位

狀態：設計草案（2026-11-30），尚未實作。分支 `claude/desert-biome-plan`。Q1–Q7 已決議，Q8 待 P0 原型觀察。

**相關文件和分支：**
- `RANDOM_TERRAIN_HANDOFF.md`：兩輪隨機地形的交接文件。
- `claude/biome-ground-measure` `8b723e54`：平原、盆地、山脊、沙丘四個 preset 的原型和量測。
- `claude/kernel-terrain-plan`：地形生成計畫，§5.4 有圖池和方向的決議。

---

## 0. 範圍和名詞

| 名詞 | 意思 |
|---|---|
| **生態系（biome）** | 一張地圖整體的地形類型。這份文件只定義「沙漠」。 |
| **特徵（feature）** | 生態系裡的子地貌。沙漠有三種：**沙原**、**沙丘帶**、**岩丘**。 |
| **區域（region）** | 地圖上被分配給某個特徵的一塊範圍。同一種特徵可以有好幾個區域。 |
| **terrace 層** | 現有的 NKGL level 和 compose 的 terrace 階段：整數層、riser、cliff。 |
| **連續疊加層（overlay）** | 新增的一層：在 terrace 之後直接加上毫米高度，不經過量化。 |

這份文件只處理「第一輪：地面」。第二輪的 stamp 和內容擺放沿用現有流程，只在 §5 寫出兩輪之間的介面。

---

## 1. 為什麼需要連續疊加層

原型的量測結論（`claude/biome-ground-measure`）：

1. **沙丘這類振幅跟一層高度（1.2 m）差不多的起伏，會被 terrace 量化抹平。**
   - 3 層高的沙丘量化之後只剩 2–3 種層，迎風坡變成「平台、riser、平台」。
   - riser 固定是 28°，兩側一樣，所以迎風坡和背風坡的不對稱也消失了。
2. **terrace 很適合做岩丘。** 平頂、層狀的岩壁、cliff，正是參考圖裡岩塊的樣子。

所以沙漠的地面分兩層：
- **terrace 層：** 大結構。基準高度、岩丘、地圖邊緣的岩牆。
- **連續疊加層：** 沙。沙原的微起伏、沙丘。

---

## 2. 生成流程

```
地圖決定生態系 = 沙漠（catalog 權重，server 擲骰）
  │
  ├─ 1. 選特徵組合：{沙原, 沙丘帶, 岩丘} 選兩個，或三個全選（§3.1）
  ├─ 2. 每個選中的特徵，在 catalog 的範圍內擲出實際參數（§4）
  ├─ 3. 分區：決定每個特徵佔哪些區域，並處理交界（§3.2、§3.3）
  │
  ├─ 4. 產生兩份輸出：
  │     ├─ level 圖（NKGL，0.3 m）：基準高度 + 岩丘 + 邊緣岩牆
  │     ├─ cliff 遮罩：岩丘區域強制 cliff，沙地區域不出現 cliff
  │     └─ overlay 參數：compose 時逐點算出沙原和沙丘的毫米高度
  │
  └─ 5. 現有的 compose，多一步：
        terrace（加上 cliff 遮罩）→ overlay（新）→ detail + 錐形 → 寫入 stamp
```

server 把 1–3 擲出來的**實際值**寫進 recipe（§6）。client 不重新擲骰，只照 recipe 計算。

---

## 3. 特徵組合、分區和交界

### 3.1 選特徵組合

| 組合 | 預設權重 | 樣子 |
|---|---|---|
| 沙原 + 沙丘帶 | 3 | 開闊的沙漠，沙丘帶和平坦的沙地交錯 |
| 沙原 + 岩丘 | 2 | 平坦沙原，散落岩丘（參考圖 3） |
| 沙丘帶 + 岩丘 | 2 | 沙丘海，岩丘從沙丘中拔起（參考圖 2） |
| 三者全選 | 3 | 最多變（參考圖 1） |

選定之後，每個特徵擲一個面積比例，在各自的範圍內擲出後再正規化成總和 100%：

| 特徵 | 面積比例範圍 | 說明 |
|---|---|---|
| 沙原 | 30–60% | 移動走廊和放 stamp 的主要場地 |
| 沙丘帶 | 30–60% | |
| 岩丘 | 10–25% | 上限壓低，避免切斷連通性 |

### 3.2 分區方法：扭曲邊界的加權 Voronoi

> **已被取代（2026-11-30）：** C 的預設改成明確分區（一到兩條彎曲的分界線，T 字交會，分界線位置配合比例），見 §10.3。以下的 Voronoi 做法保留作為選項。

1. 依照 `region_size` 撒出 jittered grid 的種子點。數量約等於地圖面積除以 region_size²。
2. 每個種子點依面積比例分配一個特徵。用的是整數的 largest-remainder 分配，所以結果是決定性的。
3. 每個格點屬於最近的種子點。算距離之前，先用低頻 noise 扭曲座標，讓邊界彎曲、不像幾何圖形。
4. **出生點規則：** 地圖中心 (0,0) 所在的區域一律指定成沙原。沒有選沙原的組合，就指定成沙丘帶，並把中心周圍的沙丘振幅壓成 0（等同中心平台）。
5. **通道規則：** 岩丘可以相鄰，連成一道牆來阻隔（Q1 決議：岩丘是阻隔物），但有兩個條件：
   - 每個岩丘區域都要接觸至少一個非岩丘區域；
   - 任何兩座岩丘之間，可以通行的缺口至少 `min_passage_width` 寬。
   違反時，把其中一個岩丘區域改成次多的特徵。

選擇 Voronoi 而不是 noise 門檻的理由：
- 區域數量和面積比例可以直接控制；
- 「中心是沙原」「岩丘不相鄰」這類規則容易做；
- 交界寬度可以用現有的 distance transform 算出來。

### 3.3 交界處理

每一格都知道「到最近交界的距離 d」和「交界另一側是什麼特徵」。在交界兩側各 `blend_width / 2` 的範圍內，用 smoothstep 混合：

| 交界 | 混合方式 | 理由 |
|---|---|---|
| 沙原 ↔ 沙丘帶 | 沙丘振幅從 100% 平滑降到 0；沙丘帶的平坦地面直接接上沙原 | 沙丘在邊緣「消失」進沙原，最自然 |
| 沙丘帶 ↔ 岩丘 | 沙丘振幅在岩丘外圍降到 30–50%；岩丘的底部被沙埋住（岩丘從周圍的沙面往上長） | 參考圖 2：沙堆靠在岩壁上 |
| 沙原 ↔ 岩丘 | 不混合，岩壁直接拔起（cliff） | 參考圖 1、3：岩塊從平地突然出現 |
| 任何特徵 ↔ 地圖邊緣岩牆 | 跟岩丘相同 | |

**連通性規則：** 岩丘的 cliff 不可以把區域圍死。
- 每個岩丘區域都要接觸至少一個非岩丘區域（§3.2 規則 5 保證）。
- 所有沙地（沙原、沙丘帶）必須連成一片，照常由 accept 規則的 reach 和 unreachable 檢查。

### 3.4 岩丘是阻隔物（Q1 決議，2026-11-30）

岩丘的**頂部不能用走的上去**。岩丘的作用是**阻隔**：擋住視線和移動，製造繞路和隘口。

**上去的方式只有兩種：**
- 魔毯（hover 道具）；
- 在岩頂上死亡後，在原地重生。

**怎麼做到阻隔：**

| 項目 | 規則 |
|---|---|
| 岩壁 | 岩丘範圍內所有 riser 都是 cliff（cliff 比例固定 100%），沒有坡道 |
| 高度下限 | 底部沙坡（apron）頂端以上的 cliff 段，至少要比地面敵人能跳躍的最大高度再高 1 m。目前的最大值是 gingerbread leap 的 `max_rise_meters: 10.8`（`sp_attack_templates/1_sp_attack_gingerbread_leap.yaml:24`），所以 cliff 段 ≥ 11.8 m |
| 層狀岩壁 | 每一階都是 cliff，而且 terrace 一層高 1.2 m，大於 navmesh 的 `agent_max_climb` 0.9 m（`terrain_navmesh.h:43`），所以走不上去 |
| navmesh | 整個岩丘區域的三角形，bake 時一律標成不可行走（§6.3）。AI 不會規劃路徑上去；accept 規則也不會把岩頂算成「走不到的面積」 |
| 頂部 | 維持平頂（mesa 或 butte），讓用魔毯上去的玩家站得住 |
| 牆狀岩丘 | 加一個 `elongation` 參數，讓岩丘可以長成一道牆，用來製造隘口 |
| 通道寬度 | 岩丘之間的缺口至少 `min_passage_width`，保證最大的地面單位也能通過 |

---

## 4. 參數表

**欄位說明：**
- 「範圍」是 catalog 允許的擲骰範圍，「預設」是 catalog 的預設範圍中點。
- 「縮放」標成「× 邊長」的參數，在小地圖會等比例縮小，避免 216 m 的地圖塞不下大沙丘。
- 「層」：T = terrace 層，O = 連續疊加層。

### 4.1 全域（沙漠共用）

| 參數 | 單位 | 範圍 | 預設 | 縮放 | 層 | 說明 |
|---|---|---|---|---|---|---|
| `base_level` | 層 | 2–4 | 3 | — | T | 沙地的基準層。岩丘和岩牆從這裡往上長。 |
| `terrace.levels` | 層 | 24–40 | 32 | — | T | 比現在的 19 層多，因為岩丘要高到約 30 m。 |
| `terrace.level_height` | m | 1.2 | 1.2 | — | T | 維持現值，stamp 的高度是以它為準調的。 |
| `region_size` | m | 0.15–0.35 × 邊長 | 0.22 × 邊長 | × 邊長 | — | 分區種子點的間距。648 m 約 140 m，約 21 個區域。 |
| `region_warp` | m | 0.2–0.5 × region_size | 0.35 × region_size | — | — | 邊界扭曲的強度。 |
| `blend_width` | m | 20–80 | 40 | — | O | 沙原和沙丘帶交界的混合寬度。 |
| `detail.amplitude` | m | 0.1–0.3 | 0.2 | — | O | 比現在的 0.4 m 小，沙地表面比較平滑。 |
| `spawn_pad` | m | 12 / 36 | 12 / 36 | — | O | 中心平台的整平半徑和斜坡半徑，沿用原型。 |

### 4.2 沙原

| 參數 | 單位 | 範圍 | 預設 | 縮放 | 層 | 說明 |
|---|---|---|---|---|---|---|
| `undulation_height` | m | 0.3–2.0 | 1.0 | — | O | 微起伏的總高差（參考圖 3）。 |
| `undulation_wavelength` | m | 60–200 | 120 | — | O | 微起伏的波長，2 個 octave。 |
| `mound_density` | 個/km² | 0–40 | 15 | — | O | 零星的小沙堆（圓頂），讓平地不單調。 |
| `mound_height` | m | 0.5–2.0 | 1.2 | — | O | |
| `mound_radius` | m | 6–20 | 12 | — | O | |
| `allow_stamps` | bool | — | true | — | — | 第二輪的 stamp 優先放在這裡（§5）。 |

### 4.3 沙丘帶

| 參數 | 單位 | 範圍 | 預設 | 縮放 | 層 | 說明 |
|---|---|---|---|---|---|---|
| `dune_spacing` | m | 50–200 | 100 | 上限 0.2 × 邊長 | O | 主沙丘稜線的平均間距。 |
| `dune_height` | m | 3–25 | 10 | 上限 0.03 × 邊長 | O | 主沙丘高度。216 m 的地圖上限是 6.5 m，648 m 是 19 m。 |
| `height_variation` | 0–1 | 0.2–0.6 | 0.4 | — | O | 沙丘之間的高度差異，由低頻 noise 調變。 |
| `crest_sharpness` | 0–1 | 0–1 | 0.5 | — | O | 0 是圓滑的稜線（參考圖 1），1 是銳利的稜線加上崩落面（參考圖 2）。 |
| `stoss_slope` | ° | 8–15 | 11 | — | O | 迎風坡的坡度。 |
| `lee_slope` | ° | 20–33 | 28 | — | O | 背風坡的坡度。上限 33°，低於 navmesh 的 45°（`terrain_navmesh.h:44`）和角色的 50°。 |
| `wind_dir` | 16 個方向 | 0–15 | 隨機 | — | O | 主風向。決定背風坡朝哪一側。 |
| `crest_continuity` | 0–1 | 0–1 | 0.5 | — | O | 0 是單獨的圓頂或月牙形沙丘，1 是連綿的長稜線。實作上是 Worley cell 沿風向拉長的比例。 |
| `crest_warp` | m | 0.1–0.5 × spacing | 0.3 × spacing | — | O | 稜線彎曲、分岔的程度。 |
| `secondary_scale` | 比例 | 0.2–0.4 | 0.3 | — | O | 次級沙丘的間距，相對主沙丘的比例。 |
| `secondary_height` | 比例 | 0–0.3 | 0.15 | — | O | 次級沙丘的高度比例，0 表示關閉。 |
| `interdune_flat` | 比例 | 0.2–0.4 | 0.3 | — | O | 沙丘之間平地佔的比例。剖面低於這個分位數的部分壓平，當作走廊和放 stamp 的空間。 |
| `allow_stamps` | bool | — | 只放在平地 | — | — | stamp 只能放在沙丘之間的平地。 |

**沙丘剖面的實作建議：**
1. 先用拉長的 Worley noise 得到「到最近稜線的距離」，並分出在迎風側還是背風側。
2. 用 `stoss_slope`、`lee_slope` 和 `crest_sharpness` 查一張剖面 LUT，得到高度。
3. 用 `height_variation` 調變高度，再疊上次級沙丘。
4. 最後用 `interdune_flat` 壓平低處。

全程是整數運算。坡度用 Q16 的 tan 查表。

### 4.4 岩丘

| 參數 | 單位 | 範圍 | 預設 | 縮放 | 層 | 說明 |
|---|---|---|---|---|---|---|
| `outcrops_per_region` | 個 | 1–4 | 2 | — | T | 每個岩丘區域裡有幾座岩丘。 |
| `shape` | 列舉 | mesa / butte / spire_cluster | 權重 4 / 3 / 1 | — | T | mesa 是大平頂；butte 是小而高的平頂；spire_cluster 是一群石柱。 |
| `footprint_radius` | m | 15–60 | 30 | 上限 0.08 × 邊長 | T | 岩丘底部的半徑（沿短軸），形狀由 noise 扭曲。 |
| `elongation` | 比例 | 0–0.8 | 0.3 | — | T | 長軸相對短軸多出的比例。0 是圓的，0.8 是長度約短軸 5 倍的牆。牆的方向由 `ground_seed` 決定。 |
| `height` | m | 14–30 | 18 | 上限 0.05 × 邊長 | T | 換算成層數：14–30 m 約 12–25 層。下限 = `apron_height` 上限 1.5 m + §3.4 規定的 cliff 段 11.8 m，取整數為 14 m。地圖小到高度上限低於下限時（< 280 m），岩丘不能選。 |
| `strata` | 層 | 2–5 | 3 | — | T | 岩壁上的層狀台階數。每一階都是 cliff。 |
| `top_shrink` | 比例 | 0.5–0.9 | 0.7 | — | T | 頂部面積相對底部的比例：mesa 大，butte 小。 |
| `apron_width` | m | 0–15 | 6 | — | O | 底部的沙坡（崩積坡），讓沙地平順地接上岩壁。 |
| `apron_height` | m | 0–1.5 | 1.0 | — | O | 沙坡的最高點。apron 頂端以上的 cliff 段必須 ≥ 11.8 m（§3.4）。 |
| `min_passage_width` | m | 8–20 | 10 | — | — | 兩座岩丘之間最窄的缺口，也用在 §3.2 的通道規則。巨人這類大單位需要的寬度，實作時要依最大的 agent 半徑確認。 |
| `allow_stamps` | bool | — | false | — | — | 岩丘上不放 stamp。 |

岩丘範圍內的 cliff 比例固定是 100%，不是參數（§3.4）。沙地的 cliff 比例是 0。**現在 `cliff_share` 是全圖共用的，所以 compose 要改成依區域設定（§6.3）。**

### 4.5 地圖邊緣岩牆（Q2 決議：先不做，參數保留）

| 參數 | 單位 | 範圍 | 預設 | 層 | 說明 |
|---|---|---|---|---|---|
| `edge_wall` | bool | — | false | T | 地圖邊緣是否用岩牆圍起來（參考圖 2 遠方的岩山）。 |
| `edge_wall_width` | m | 20–60 | 40 | T | |
| `edge_wall_height` | m | 15–35 | 25 | T | |

---

## 5. 跟第二輪（stamp）的介面

1. **layout 要看到完整的地面**，也就是 terrace 加上 overlay。
   - 現在 layout 用 terrace 階段的地面決定 stamp 的位置和 `base_cm`。overlay 如果在 layout 之後才加上去，stamp 會懸空或被埋住。
   - 實作時要確認 layout 取樣高度的時機（§8 Q6）。
2. **每個特徵都有 `allow_stamps`。** layout 拒絕不允許的區域，拒絕原因記為 `biome`，跟 cliff、overlap 分開統計。
3. **stamp 密度沿用量測結論：** 約每 35,000 m² 一個。
   - 但可放的面積會因為岩丘和沙丘而變少，所以下限要依實際可放的面積計算，而不是整張地圖的面積。
4. **岩丘以後也可以改用 stamp 實作**（手工製作的岩塊）。現在 stamp 庫只有 fortress、l_concave、depression 四種，沒有岩丘類的 stamp。所以這份文件先用程序生成，見 §8 Q5。

---

## 6. Recipe 欄位（NKTR v2）

### 6.1 版本策略

- NKTR 的 `version` 從 1 升到 2。v2 在 v1 的欄位之後，多一個 **ground program 區塊**。
- `biome = 0` 表示沿用 v1 的行為：用 `ground_map` 和 `ground_orientation` 讀 NKGL。
- client 讀到 v1 的 recipe 時，照舊處理。

### 6.2 新增的欄位（little-endian，接在 v1 的 placements 之前）

**標頭**

| 欄位 | 型別 | 說明 |
|---|---|---|
| `biome` | u16 | 0 = 手繪地面；1 = 沙漠 |
| `program_version` | u16 | 沙漠參數區塊的版本，從 1 開始 |
| `ground_seed` | i32 | 地面 noise 的 seed，跟 stamp layout 的 `seed` 分開 |
| `feature_mask` | u8 | bit 0 沙原，bit 1 沙丘帶，bit 2 岩丘，bit 3 邊緣岩牆 |
| `wind_dir` | u8 | 0–15 |
| 保留 | u8[2] | 0 |

**分區**

| 欄位 | 型別 | 說明 |
|---|---|---|
| `share_q16[3]` | u16 × 3 | 沙原、沙丘帶、岩丘的面積比例（Q16） |
| `region_size_mm` | i32 | |
| `region_warp_mm` | i32 | |
| `blend_width_mm` | i32 | |
| `base_level` | u8 | |
| 保留 | u8[3] | 0 |

**沙原**

| 欄位 | 型別 |
|---|---|
| `undulation_height_mm` | i32 |
| `undulation_wavelength_mm` | i32 |
| `mound_density_per_km2` | u16 |
| `mound_height_mm` | u16 |
| `mound_radius_mm` | i32 |

**沙丘帶**

| 欄位 | 型別 |
|---|---|
| `dune_spacing_mm` | i32 |
| `dune_height_mm` | i32 |
| `height_variation_q16` | u16 |
| `crest_sharpness_q16` | u16 |
| `stoss_tan_q16` | u16 |
| `lee_tan_q16` | u16 |
| `crest_continuity_q16` | u16 |
| `crest_warp_mm` | u16（最大 65 m） |
| `secondary_scale_q16` | u16 |
| `secondary_height_q16` | u16 |
| `interdune_flat_q16` | u16 |
| 保留 | u16 |

**岩丘**

| 欄位 | 型別 |
|---|---|
| `outcrops_per_region` | u8 |
| `shape_weights[3]` | u8 × 3 |
| `footprint_min_mm`、`footprint_max_mm` | i32 × 2 |
| `height_min_mm`、`height_max_mm` | i32 × 2 |
| `strata` | u8 |
| 保留 | u8[3] |
| `top_shrink_q16` | u16 |
| `elongation_q16` | u16 |
| `apron_width_mm` | i32 |
| `apron_height_mm` | i32 |
| `min_passage_mm` | i32 |

**邊緣岩牆**

| 欄位 | 型別 |
|---|---|
| `edge_wall_width_mm` | i32 |
| `edge_wall_height_mm` | i32 |

**大小：** 約 128 B。recipe 本來就分成多個 480 B 的 `SCENE_RECIPE_CHUNK` 傳送：v1 每個 placement 佔 24 B，1440 m 的 recipe 約 1.5 KB。所以新增的區塊最多只多一個 chunk。

**設計原則：**
- 寫入的是 **server 擲出來的實際值**，不是 catalog 的範圍，也不是 preset id。
  - catalog 之後改了範圍，舊的 recipe 照樣能重建同一張地圖。
- 岩丘的個別位置、大小、形狀**不寫進 recipe**，由 `ground_seed` 推導。
  - 這樣 recipe 的大小不會跟岩丘數量成正比。
- `heights_hash` 照常驗證，所以任何推導上的平台差異都會被抓到。

### 6.3 compose 需要的改動

| 改動 | 位置 | 說明 |
|---|---|---|
| ground program → NKGL | 新的 `terrain_biome.cc` | 從 recipe 產生 level 圖和區域圖。純整數運算，可以分 tile、開多執行緒。 |
| 依區域設定 cliff | `terrain_compose.cc` 決定 cliff 的地方（`cliff_share_q16` 那段） | 改成查區域圖：岩丘固定 100%，沙地為 0。 |
| navmesh 排除岩丘 | `terrain_navmesh.cc:130-131`，`rcMarkWalkableTriangles` 之後 | 落在岩丘區域的三角形，area 改成 0（不可行走）。岩頂不產生 navmesh，AI 不會規劃路徑上去，accept 的 reach 和 unreachable 檢查也不會把岩頂算進去。**client 和 server 用同一份區域圖，所以 bake 的結果一樣。** |
| overlay 階段 | `apply_detail_and_cones` 之前 | 逐點算出沙原和沙丘的毫米高度，乘上交界混合的權重。 |
| layout 取樣 | `generate_terrain` 的 layout | 見 §5.1。 |

**正規化的限制：** 原型用整張地圖的 min/max 正規化 noise，分 tile 時不能這樣做。正式版的每個 noise 都要用固定的理論範圍，例如 fBm 用權重總和當上限。

---

## 7. Catalog 新 key（⚠️ 要重 build package）

依照「catalog 格式一改，Unity client 就要等 package 重 build」的規則，這一節的 key 加進去時，要像 schema 變動一樣標出來。

```yaml
terrain:
  map_size: {x: 648.0, z: 648.0}
  seed: -1
  biome:
    desert:
      weight: 1
      feature_sets: {plain_dunes: 3, plain_rock: 2, dunes_rock: 2, all: 3}
      share: {plain: [0.30, 0.60], dunes: [0.30, 0.60], rock: [0.10, 0.25]}
      region_size: [0.15, 0.35]        # × 邊長
      blend_width: [20.0, 80.0]
      plain: {undulation_height: [0.3, 2.0], undulation_wavelength: [60.0, 200.0], ...}
      dunes: {spacing: [50.0, 200.0], height: [3.0, 25.0], lee_slope: [20.0, 33.0], ...}
      rock:  {outcrops_per_region: [1, 4], shape: {mesa: 4, butte: 3, spire_cluster: 1}, ...}
      edge_wall: {chance: 0.0, width: [20.0, 60.0], height: [15.0, 35.0]}
  terrace: {levels: 32, level_height: 1.2, ...}
```

範圍一律寫成 `[min, max]`。server 在範圍內均勻擲骰，再依 §4 的「縮放」欄位裁切。

---

## 8. 待決定的問題

| # | 問題 | 選項 | 建議 |
|---|---|---|---|
| Q1 | 岩丘的頂部要不要能上去？ | — | **已決議（2026-11-30）：不能走上去，強調阻隔性。** 只能靠魔毯，或在岩頂死亡後原地重生。頂部維持平頂。navmesh 排除岩丘區域，所以不會觸發 400 m² 的 unreachable 規則（§3.4、§6.3）。 |
| Q2 | 地圖邊緣要不要用岩牆圍起來？ | — | **已決議：先不要。** catalog 的 `edge_wall.chance` 預設為 0，recipe 的 `feature_mask` bit 3 保留不用。 |
| Q3 | 特徵組合的權重 | — | **已決議：3 / 2 / 2 / 3**（沙原 + 沙丘帶 / 沙原 + 岩丘 / 沙丘帶 + 岩丘 / 全選），即 §3.1 的預設。 |
| Q4 | 216 m 這類小地圖要不要允許沙漠？ | — | **已決議：允許。** 參數依 §4 縮放裁切，沙丘高度上限在 216 m 只剩 6.5 m。依 §4.4，地圖小於 280 m 時岩丘不能選，所以 216 m 只剩「沙原 + 沙丘帶」一種組合，權重表裡含岩丘的組合跳過。 |
| Q5 | 岩丘之後要不要改用手工 stamp？ | — | **已決議：先用程序生成。** 之後再增加特殊造型的岩丘 stamp（Level Authoring Tools 製作），跟程序生成的岩丘並存。岩丘 stamp 也要遵守 §3.4 的阻隔規則（cliff 高度、navmesh 排除）。 |
| Q6 | layout 取樣高度的時機（技術問題） | — | **已決議：照建議。** layout 必須看到 overlay 之後的高度，實作時（P4）確認並修正取樣時機。 |
| Q7 | 沙地要不要有不同的移動手感（例如減速）？ | — | **已決議：先記錄，這一輪不處理。** 之後另開議題：「討論地形對於角色移動的影響」。需要地表材質層；區域圖可以順便輸出，留給那個議題用。 |
| Q8 | 玩家站在岩頂時，AI 要怎麼反應？ | (a) 維持現狀：近戰找不到路，遠程和飛行單位照常攻擊；(b) 近戰 AI 偵測到目標不可達，就改變行為（換目標、守在底下等） | 先 (a)，在 P0 原型裡實際觀察。岩頂變成避難點是 Q1 刻意的設計，但近戰 AI 卡在岩壁底下的樣子要確認。注意：gingerbread leap 的 `max_rise_meters` 如果之後調高，§3.4 的高度下限也要跟著調。 |

---

## 9. 實作順序（2026-11-30 決議）

沙漠只是第一個生態系模組，之後會用同樣的方式擴充其他生態。所以順序是：先用沙漠**驗證框架**，再寫共通規格，最後才進入正式實作。這樣可以避免兩種風險：
- 只憑一個沒驗證過的生態就定下框架，抽象很容易切錯；
- 沙漠的細節被寫死在 recipe 和 compose 裡，加第二個生態時就得改 recipe 格式，連帶 client、server 和 package 一起升級。

| 階段 | 內容 | 跟生態的關係 | 驗證方式 |
|---|---|---|---|
| **A** | 交接文件 §4.3 和 §4.4：兩層重試（地面檢查不過就先換地面、不再重試 stamp），以及 `per_map_limits` 併進 accept（失敗算一次被拒絕的嘗試，而不是在 accept 之後 throw） | 無關，每個生態都會用到 | 單元測試；用 `random_ground_measure` 量兩層重試的效果 |
| **B** | 沙漠 P0 原型，同時驗證框架，限定在量測工具和原型分支。要回答四件事：<br>1. 疊加層、區域圖、依區域的 cliff、navmesh 排除，能不能做成每個生態都能填的通用 compose 階段；<br>2. Q6：layout 能不能看到疊加層之後的高度。這要在原型分支小幅改 `generate_terrain`，不 merge；<br>3. 兩個例子原則：用同一套框架，再拼出第二個生態（例如把山脊或盆地 preset 當成特徵模組）；<br>4. 從一開始就用純整數運算、固定範圍的正規化寫，讓程式碼可以直接搬進正式版 | 沙漠，兼作框架驗證 | 失敗分類；用固定高度範圍匯出 height map 給使用者做視覺比較；Q8 的觀察 |
| **C** | 共通的「生態系框架」規格：模組介面、通用的 recipe 容器（生態 id 加上各特徵的參數區塊，一次升版，之後新增生態不必再升版）、共用的分區和交界元件、compose 階段、重試、決定性和 golden hash | 共通 | 使用者確認 |
| **D** | 依 C 實作框架，沙漠是第一個模組。內容對應原本的：recipe 讀寫和 golden 測試、`terrain_biome.cc`（純整數、分 tile、多執行緒）、compose 改動、catalog key 和 scene template（⚠️ 要重 build package，由使用者處理）、C# mirror（放在 `claude/*-csharp`） | 框架 + 沙漠 | 既有地形測試全綠；Mac、Linux、Windows 的 golden hash；失敗率、時間、記憶體跟原型一致 |
| **E** | 下一個生態：只寫模組和參數表 | 單一生態 | 同 B 的量測 |

**其他項目：**
- **圖池加 8 種方向（交接文件 §5 第 4 項）：** 生態系模組基本上取代了它的用途，降級成備案，不做。
- **大地圖的 64 MiB 上限：** 跟這條路線無關，仍然由使用者決定。

**ABI 和 schema：**
- D 改的是 recipe 的位元組格式，不是 kernel ABI，也不是 snapshot schema。
- 但 client 和 server 必須用同一版 game_server native，因為 client 要能讀新的 recipe。
- D 會改到 catalog 格式，所以 `bundle.bytes` 要重新產生。
- A 和 B 都不改 recipe、wire 或 catalog。

---

## 10. A 和 B 的結果（2026-11-30）

### 10.1 A：兩層重試和 per_map_limits

分支 `claude/terrain-two-tier-retry` `d6d66379`，從 main 開，尚未 merge。

- `GenerateRequest::content_check`：
  - 每次通過地形檢查的嘗試都會跑一次（retry、relax、fixed、fallback 都算）；
  - `per_map_limits` 不足時，那次嘗試算被拒絕，原因記為 `limits`；
  - 對應的 `check_stamp_contents()` 是 `place_stamp_contents` 的抽選部分，只檢查、不寫入任何東西。
- `GenerateRequest::next_ground` / `max_grounds` / `stamp_retries_per_ground`：
  - 每張地面各試幾次 stamp 擺法；
  - 第一次因為 reach、unreachable 或 seam 被拒絕時，對這張地面做一次「只放地面」的檢查，不過就直接換下一張；
  - 沒有設定地面來源時，行為跟以前完全一樣。
- **量測**（216 m，50 個 seed，12 個 stamp）：

| 地面 | 單層重試 | 兩層重試（4 張地面） |
|---|---|---|
| shaped 160 m | 失敗 6 | **失敗 0** |
| raw 160 m | 失敗 5 | **失敗 0** |
| raw 96 m | 失敗 46 | 失敗 40。這類地面對 12 個 stamp 來說太陡，換哪一張都一樣 |

- 沒有 recipe、wire、ABI、snapshot schema 或 catalog 的變動。

### 10.2 B：沙漠 P0 加上框架驗證

分支 `claude/desert-p0` `5b4029f7`（PROTOTYPE，不 merge）。內容是 biome preset 和 A 的 cherry-pick，再加上原型。

**四個驗證目標：**

| # | 目標 | 結果 |
|---|---|---|
| 1 | 通用的 compose 階段 | ✅ 四個掛點：疊加層、逐點 cliff、navmesh 的 blocked 遮罩、layout 的 no_stamp 遮罩。兩種生態都只透過這四個掛點輸出 |
| 2 | Q6：layout 看得到疊加層 | ✅ 不用改 layout 的取樣時機。layout 本來就用 `build_terrace_mm` 的輸出，所以疊加層只要加在 terrace 階段的最後就好，不能放在 detail 階段 |
| 3 | 兩個例子原則 | ✅ 沙漠 {沙原, 沙丘帶, 岩丘} 和高地 {沙原, 山脊, 岩丘} 共用分區、交界混合、沙原和岩丘模組 |
| 4 | 純整數、固定範圍 | ✅ 只有擲骰時用 double 算出坡度的 tan，然後以 Q16 存下來，跟 recipe 要帶的欄位相同 |

**量測**（20 個 seed，1440 m 是 5 個）：

| 地圖 | 沙漠 | 高地 |
|---|---|---|
| 216 m，12 個 stamp | **17/20 失敗**，全部是 stamp 放不下（B 類）。用兩層重試是 11/20 | 20/20 第一次就過 |
| 216 m，2 個 stamp | 20/20 第一次就過 | 20/20 |
| 648 m，12 個 stamp | 20/20 第一次就過 | 20/20 |
| 1440 m，59 個 stamp | 5/5 第一次就過 | 5/5 |

- **A 類（地面不連通）一次都沒有出現。** 岩丘的阻隔加上 navmesh 排除、通道寬度規則，都沒有造成走不到的面積。
- **出生點都是平的**，高低差在 1 m 以內。

**C 要處理的發現：**

1. **交界混合要用各特徵的 distance transform 計算。** 原型最早用「最近兩個區域」加上「到邊界的距離」，在 Voronoi 頂點附近，第二近的區域一換，權重就跳動，地面出現裂縫。改用各特徵的 chamfer distance 之後，權重處處連續。
2. **岩丘要縮小到能完整放進區域，不能用邊界截斷。** 截斷會切出直邊的岩壁。但縮小的副作用是，小區域裡的岩丘會變得很小，所以岩丘的尺寸和區域的大小要一起設計。
3. **區域邊界的扭曲要用多個 octave、波長約等於區域大小。** 只用一個 octave、波長 2 倍區域大小時，邊界看起來還是直線。
4. **stamp 數量要依「可放的面積」計算。** 沙丘的 no_stamp 區域加上岩丘，會吃掉很多可放的面積：216 m 的沙漠放 12 個 stamp，就有 17/20 放不下。
5. **出生點的平台要同時套用在疊加層和 level 上。** 原型最早只壓平疊加層，山脊的 level 讓出生點的高低差到 1.26 m。
6. **地面生成的效能（client 也要跑）：** 單執行緒時：

| 地圖 | 時間 |
|---|---|
| 216 m | 0.2 s |
| 648 m | 1.3–2.0 s |
| 1440 m | 6.5–9.5 s |

   還沒拆解各部分的耗時。主要的成本推測在每個 0.3 m 格點上的多個 noise 計算（邊界扭曲、沙原、兩組沙丘），以及好幾次 chamfer distance。C 要定出分 tile、開多執行緒的方式，並考慮在 1.2 m 格上做分區再內插。

**沒有驗證到的：**
- **Q8（玩家站在岩頂時 AI 的反應）：** 量測工具裡沒有 AI 和玩家，要在遊戲裡實際跑才能觀察。
- **跨平台 hash：** 原型沒有比對，要等 D 的正式實作。

### 10.3 分區方式：Voronoi 對比明確分區（2026-11-30）

使用者要求「直接做明確的特徵分區」，並附了草圖：兩條彎曲的分界線，第二條的終點接在第一條上。原型 `claude/desert-p0` `76cb5585` 加了 `ZONING=lines`：

- **兩種特徵：** 一條彎曲、蜿蜒的線橫越地圖，切成兩區。
- **三種特徵：** 第二條線只畫在第一條線的一側，所以終點會落在第一條線上，形成 T 字交會。
- **比例：** 出生點的特徵（沙原，沒有沙原時用第一個特徵）佔有中心那一側。每條線用二分搜尋移動位置，直到各區面積接近擲出的比例。第一條線離中心至少 45 m。
- **岩丘改成不依賴分區方式：**
  - 在岩丘區裡用 jittered grid 撒候選點；
  - 離區域邊界至少半個 passage，岩丘之間至少一個 passage；
  - 如果整個岩丘區都放不下，就在區內離邊界最遠的地方放一座。
- **沙丘比例：** 從 0.30–0.60 調高到 0.50–0.80。

**量測**（20 個 seed，1440 m 是 5 個）：

| 地圖 | Voronoi 分區 | 明確分區 |
|---|---|---|
| 沙漠 216 m，12 個 stamp | **17/20 失敗** | **0/20 失敗**（8 個要重試） |
| 沙漠 216 m，2 個 stamp | 0/20 | 0/20 |
| 沙漠 648 m | 0/20 | 0/20 |
| 沙漠 1440 m | 0/5 | 0/5 |
| 高地 216 / 648 / 1440 m | 全部第一次就過 | 全部第一次就過 |

明確分區在小地圖的表現好很多，原因是中心的沙原是一整塊連續的區域，stamp 有地方放。

**決議（2026-11-30，使用者）：C 的預設分區方式是明確分區（分界線）。**

**C 要考慮的：**
- **分區方式做成可以替換的框架元件，預設用明確分區。** Voronoi 留作選項，由 catalog 選擇。
- **明確分區要寫進 recipe 的參數：** 每條線約 6 個值（方向、位置、彎曲、蜿蜒幅度、蜿蜒波長、seed），最多兩條。
- **用「最大的區給最高的比例」來分配會失效。** 一旦「中心是沙原」的規則把特徵換掉，比例就對不上。應該讓分界線的位置去配合比例，而不是讓比例去配合分出來的區。
- **岩丘區偏稀疏。** 長條、貼邊的岩丘區常常只放得下 1–2 座岩丘，密度規則要重新設計。
