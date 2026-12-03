# 二輪隨機地圖：術語、規則與著色

> 依據：network-kernel main `5339bf02`、unity-network-example main `ca71013`（2026-12-02）。
> 高地 v2（高台、道路模組 7、峽谷每條各抽）依 main `0cc56d7b` 補上（2026-12-03），細節集中在 §2.6。
> 規則以程式碼為準。`docs/BIOME_FRAMEWORK_SPEC.md` 跟程式碼不一致的地方，集中列在 §4。

「二輪」指的是兩輪隨機：
- **第一輪：** 生成地面。由生態擲出地形和結構。
- **第二輪：** 在這張地面上擺 stamp。

兩輪都由 server 擲骰，結果寫進 recipe，client 照著 recipe 算出同一張地。

```
S0 擲骰（server）    生態 → 地形組合 → 比例 → 分界線 → 模組參數 → 結構
S1 分區              區域圖（每個 0.3 m 格點屬於哪一區）
S2 交界權重          每一區的距離 → 混合權重
S3 模組              寫入輸出欄位：level / overlay / cliff / blocked / no_stamp / riser_free
S4 compose           terrace → 疊加層 → detail + 錐形 → 寫入 stamp
S5 驗收（server）    layout → 挖岩丘 → navmesh → accept → 兩層重試 → 抵達點
```

---

## 1. 術語

### 1.1 總表

| 術語 | 定義 | 程式碼和 catalog 的名稱 |
|---|---|---|
| **生態（biome）** | 一張地圖整體的地形類型。決定可以出現哪些地形、組合的權重、每個模組的參數範圍。目前有沙漠（1）和高地（2）兩種。 | `BiomeTemplate`（`terrain_biome_roll.h`）、`biome_templates/<id>_biome_<name>.yaml`、`kBiomeDesert` / `kBiomeHighland`、C API `GAME_SERVER_TERRAIN_BIOME_*` |
| **地形（feature）** | 生態裡的子地貌，也是分區的標籤：一個格點落在哪一區，就屬於那一區的地形。biome T2 起是 catalog 資料：範本的 `features` 給 id（0–126，全 catalog 一個名字一個 id）、名字和綁的模組。出貨的是 plain 0、dunes 1、rock 2、ridge 3。 | `BiomeTemplate::features`（`terrain_biome_roll.h`）、yaml 的 `features` 和 `feature_sets[].sets[].features`、C API `GAME_SERVER_TERRAIN_FEATURE_*`（出貨的 id） |
| **模組（module）** | 生成流程裡的一個「寫高度」的步驟。讀 recipe 裡自己的參數區塊，寫入共用的輸出欄位。共 7 個（id 1–7）。 | `Module` / `ModuleInstance` / `ModuleRegistry`（`terrain_biome.h`）、`kModuleSand` … `kModuleRamp`（`terrain_biome_modules.h`）、`builtin_modules()` |
| **結構（structure）** | 有明確位置和形狀的單一物件：一座岩丘、一條峽谷、一條上高台的道路。位置由 server 擲骰時搜尋，寫進 recipe，client 不做搜尋。 | recipe 的結構區塊（`u8 type, u8 version, u16 length, payload`）；模組 5（峽谷）、6（岩丘）、7（道路）的 `ModuleStage::kStructures` |
| **分區（zoning）** | 決定每個格點屬於哪一區。預設用 1–2 條彎曲的分界線，第二條接在第一條上形成 T 字。Voronoi 保留成選項，目前沒有生態使用。 | `terrain_zoning.h`：`zone_lines`、`build_region_map`、`zone_distance`；recipe 的 `zoning_kind`（0 是分界線，1 是 Voronoi） |
| **區（zone）** | 分區的結果。**區的編號不是地形 id**：區 k 是哪一種地形，查 `feature_ids[k]`；區 k 綁了哪些模組，查 `zone_modules[k]`（T2）。區 0 是第一條線的負側，放出生用的地形（範本 `features` 排最前面的那個）。 | `BiomeFields::zone`、`GroundProgram::feature_ids[3]`、`zone_modules[3]`、`spawn_feature` |
| **輸出欄位（fields）** | 所有模組共用的逐點資料，模組之間只透過它們溝通（見 §1.3）。 | `struct BiomeFields`（`terrain_biome.h`） |
| **ground program** | recipe 裡「怎麼生成這張地面」的區塊：生態、`ground_seed`、分區的線、各模組的參數、結構清單、`program_hash`。 | `GroundProgram`（`terrain_program.h`）；`program.active()` 表示 `biome != 0` |
| **`ground_seed`** | 地面專用的種子，跟 stamp layout 的 `seed` 分開。兩層重試「換地面」時換的就是它。 | `GroundProgram::ground_seed`；每個模組的亂數是 `program_rng_seed(ground_seed, module id, salt)` |
| **`program_hash`** | 由框架版本和 (模組 id, 版本) 清單算出的 hash。client 用自己的模組清單算一次來比對；不一致就拒絕，並指出不支援哪個模組。 | `program_hash` / `check_program`（`terrain_program.h`） |
| **stamp** | 一塊預先做好的高度圖，代表一個 gameplay 功能點，例如要塞、凹地。由 layout 找位置放上去，可以帶 gameplay 內容。 | `stamp_templates/<id>_stamp_<name>.yaml` + `.hf`；`StampAsset`（`terrain_assets.h`）；`StampContentConfig`（`gameplay_config.h:708`） |
| **footprint** | stamp 高度圖本身的範圍。 | layout 以 12 m 的格子搜尋位置 |
| **ring（錐形）** | footprint 外圍的一圈斜坡，坡度 `ring_slope_degrees`（30°），把 stamp 的底座高度接回周圍地面。寬度至少 `min_ring`（4 m），最多 `max_ring`（24 m）。 | `LayoutParams::ring_slope_deg / min_ring_m / max_ring_m`；compose 的 `apply_detail_and_cones` |
| **claim** | footprint + ring，也就是 stamp 實際佔用的範圍。不同 stamp 的 claim 不能重疊，也不能跨過 cliff。 | `terrain_layout.h` 的註解 |
| **site** | stamp 上的一個點，放 gameplay 內容。每個 site 有幾個帶權重的 option，每次放 stamp 時抽一個。option 的 `entity_template` 可以是 nest、prop；如果是 level gate 的出口 template，就成為地圖的出入口。 | stamp yaml 的 `sites`；`StampSiteDefinition` / `StampSiteOptionConfig`；`place_stamp_contents`（`scene_table.cc:382`） |
| **recipe（NKTR）** | 一張地圖的完整描述：地圖大小、地面、terrace 和 detail 參數、所有 placement，以及（v2 才有的）ground program。server 產生，用 480 B 的 chunk 傳給 client，client 照著 compose。 | `TerrainRecipe`（`terrain_recipe.h`）；封包 `SCENE_RECIPE_CHUNK` |
| **NKTR v1 / v2** | v1：地面是手繪的 NKGL，用 `ground_map` 和 `ground_orientation` 指定。v2：在 placements 前面插入 ground program。`biome == 0` 時寫出來的位元組跟 v1 完全相同。**之後新增生態或模組不升 NKTR 版本**，只新增模組 id。 | D1，`claude/biome-d1-recipe-v2` 已 merge |
| **NKGM** | 灰階地面圖，每個樣本 1.2 m。目前只剩測試資料在用。 | `tests/testdata/terrain/ground_0001.nkgm`；`parse_ground_map` |
| **NKGL** | 同一張地面以 u8 的 terrace level 存在 0.3 m 格上，每列 RLE 壓縮。由 `ground_levels_from_gray` 和工具 `terrain_ground_levels` 產生。 | `gameplay_catalog/terrain_assets/ground_000{1..4}.nkgl` |
| **手繪地面（`biome = 0`）** | 不用生態，直接用一張 NKGL 當地面，每局只有 stamp 擺法、cliff 和 detail noise 會變。 | scene 1、4–7（關卡），101、102（測試）的 `terrain.ground_maps` |
| **layout** | 只在 server 跑：決定每個 stamp 放在哪裡、底座高度、ring 寬度，結果寫進 recipe 的 placements。 | `terrain_layout.h`；`LayoutReport` 有被拒絕的原因計數 |
| **accept** | 地圖生成後的驗收：reach、走不到的面積、seam。 | `AcceptRules`（`terrain_generate.h:38`） |

### 1.2 地形（4 種）和模組（7 個）為什麼不是一對一

兩者回答的是不同的問題：
- **地形回答「這一格屬於哪一區」**：它是分區的標籤，每個格點恰好一個。
- **模組回答「高度怎麼寫」**：它是一個寫入步驟。有的只在某一區作用，有的鋪滿整張地圖，有的是放在地圖上、可以跨區的物件。

| 模組（id） | 階段 | 對應的地形 | 說明 |
|---|---|---|---|
| 1 沙地基底 | 疊加層（S3d） | **不屬於任何一區**，鋪滿整張地圖 | 原型的沙地起伏在 dunes 區和 rock 區底下也有，所以 D5a 把它獨立成模組。高地也有，只是幅度小三倍（`amplitude_divisor: 3`） |
| 2 山脊 | level（S3b） | ridge | 一對一。坡度限制器保證每 `run`（3 m）最多升一層。v2 再把整個 ridge 區抬成高台：邊緣先是緩坡、再一道斷崖（§2.6.1） |
| 3 沙原台地 | level（S3b） | plain | 一對一。1–3 層台地，部分邊緣是單向的 cliff |
| 4 沙丘 | 疊加層（S3d） | dunes | 一對一。也會寫 `no_stamp`（沙丘上不放 stamp） |
| 5 峽谷 | 結構（S3c） | **不屬於任何一區** | 一條窄溝，寬 4–8 m，兩側牆面 zigzag。長度、寬度、深度、彎曲、zigzag 每條各抽（§2.6.3）。可以跨過分區邊界；只有高地有，而且離地圖中心至少 50 m |
| 6 岩丘 | 結構（S3c） | rock | rock 區只是「允許岩丘出現的範圍」，每座岩丘是一個獨立的結構。岩丘本體寫 `blocked` 和 `no_stamp`，cliff 是 100% |
| 7 道路（ramp） | 結構（S3c） | **不屬於任何一區**，但一定跨過 ridge 區的邊界 | 從低地彎上高台的路（二次貝茲曲線）。沿路的 level 線性內插，cliff 0、`riser_free` 1。只有山脊開了高台（`lift > 0`）時才擲（§2.6.2） |

所以：
- 4 個模組各自對應一種地形：2→ridge、3→plain、4→dunes、6→rock。
- 3 個模組不對應任何地形：1 是全圖都有的一層；5 和 7 是結構，不是一個區。
- 反過來看，一個格點的高度是好幾個模組疊出來的。例如 plain 上的一點：基準 level → 台地（3）→ 附近有峽谷的話被峽谷（5）覆寫 → 沙地起伏（1）。

**biome T2 起，這張對應表是資料**：範本的 `features[].modules` 把依區作用的模組（2、3、4、6）和樹冠（8）綁到特徵上，範本的 `modules` 列出全圖作用的模組（1 沙地、5 峽谷），`roll_ground_program` 是通用的迴圈（`BIOME_FRAMEWORK_SPEC.md` §7.1）。模組在 compose 時用 program 的 `zone_modules` 找自己的區，不看特徵 id。

| 生態 | 可能出現的地形 | 實際用到的模組 |
|---|---|---|
| 沙漠（1） | plain、dunes、rock | 1、3、4、6 |
| 高地（2） | plain、ridge、rock | 1、2、3、5、6、7 |
| 森林（3） | plain（森林地面）、rock | 3、6、8（T2 起沒有沙地 1） |

### 1.3 輸出欄位

| 欄位 | 型別 | 內容 | 誰會讀 | client 需要算嗎 |
|---|---|---|---|---|
| `level` | u8 | terrace 的層數，起始值是範本的 `base_level`（沙漠 3、高地 8） | compose terrace | ✅ |
| `overlay_mm` | i32 | 加在 terrace 結果上的連續高度（沙地、沙丘） | compose terrace 的最後一步 | ✅ |
| `cliff_q16` | u16 | 這一點的 riser 有多少比例變成 cliff | compose terrace | ✅ |
| `blocked` | u8 | 1 = 不產生 navmesh（岩丘本體） | navmesh bake、著色的 outcrop bit | ✅（著色會用到，見 §4 #2） |
| `no_stamp` | u8 | 1 = layout 不放 stamp | layout | ❌ |
| `riser_free` | u8 | 1 = 這裡的 riser 不會因為「相鄰台階太近」被強制變成 cliff（峽谷兩端的緩坡、高台邊緣的緩坡、道路） | compose terrace | ✅ |
| `zone` | u8 | 區的編號 | layout 的 stamp 過濾、著色 | ✅ |

---

## 2. 規則：從擲骰到 accept

### 2.1 各階段

| 階段 | 誰在跑 | 要逐位元相同嗎 | 做什麼 |
|---|---|---|---|
| **S0 擲骰** | 只有 server | 不需要。結果寫進 recipe；擲骰時可以用浮點數（例如峽谷角度、沙丘的 tan），轉成 Q16 存起來 | 抽生態 → 依地圖邊長選地形組合 → 比例 → 分界線 → 模組參數 → 結構的位置 |
| **S1 分區** | server + client | ✅ | 依 recipe 的分界線算出區域圖。client 不做搜尋 |
| **S2 交界權重** | server + client | ✅ | 每一區用 chamfer distance 算出到邊界的距離，再轉成平滑權重。距離上限是混合寬度的一半，以 tile + halo 計算，不存整張地圖 |
| **S3 模組** | server + client | ✅（純整數） | 依階段、再依 id 的固定順序執行：S3a 基準 level → S3b level 類（2 山脊、3 台地）→ S3c 結構（5 峽谷、6 岩丘、7 道路）→ S3d 疊加層（1 沙地、4 沙丘）。用 128 m 的 tile 平行計算；有 halo 的模組讀快照，切法和執行緒數不影響結果 |
| **S4 compose** | server + client | ✅，用 `heights_hash` 驗證 | terrace（逐點 cliff）→ 加上疊加層 → detail noise 和 stamp 的錐形 → 寫入 stamp。輸出 0.3 m 格上的 int16 公分高度 |
| **S5 驗收** | 只有 server | — | layout → 挖岩丘 → navmesh bake（排除 `blocked`）→ accept + content check → 兩層重試 → 抵達點 |

**疊加層加在 terrace 階段的最後，而不是 detail 階段。** layout 用 terrace 的結果判斷 cliff 和 stamp 底座的高度，疊加層必須在那之前加上，layout 才看得到。

### 2.2 catalog 鍵在哪裡

⚠️ 改任何 catalog 鍵，`bundle.bytes` 都要重 build。這是使用者的事。

**根 catalog `gameplay_catalog/gameplay_catalog.yaml`**
- `biome_template_dir: biome_templates`
- `level_gate.arrival_choice`：沒有出入口 stamp 時，抵達點怎麼選，見 §2.4。

**生態範本 `gameplay_catalog/biome_templates/<id>_biome_<name>.yaml`**（D7b）

單位：長度是公尺；擲骰時以整數公尺抽的值（間距、波長、寬度、passage）在 yaml 裡也必須是整數。比例是整數百分比，角度是整數度數。

| 鍵 | 用途 |
|---|---|
| `id`、`name`、`base_level` | 生態的編號、名稱，以及 level 欄位的起始值 |
| `modules`、`features[]{id, name, modules}` | biome T2：全圖作用的模組（`sand`、`canyon`），以及每個地形的 id、名字和綁在它的區上的模組（`plain_steps`、`dunes`、`rock`、`ridge`、`canopy`）。見 `BIOME_FRAMEWORK_SPEC.md` §7.1 |
| `feature_sets[]`：`from_edge` + `sets[]{features, weight}` | 依地圖邊長選規則（由大到小，取第一個符合的），再依權重抽一組地形（用名字引用 `features`） |
| `shares{jitter_percent, floor_percent}` | 比例規則 |
| `blend{region_percent, width, region_cap_percent}` | 交界的混合寬度 |
| `zoning{bend_percent, meander_percent, wavelength_percent, min_zone_percent}` | 分界線的彎曲、蜿蜒，以及每區最小的面積比例 |
| `sand`、`plain_steps`、`dunes`、`ridge`、`rock`、`canyon`、`roads` | 各模組參數的 `[min, max]` 範圍。T2 起區塊跟綁法一致：有綁才寫，沒綁不能寫。沙漠沒有 `ridge`、`canyon`、`roads`；高地沒有 `dunes`；森林沒有 `sand`。高地 v2 新增的鍵見 §2.6.4 |

**scene template 的 `terrain`**（例如 `8_scene_level_desert_648.yaml`）

| 鍵 | 用途 |
|---|---|
| `map_size`、`seed`（-1 = 每次開關卡都重擲） | 地圖大小和種子 |
| `biome.pick: [{type, weight}]` | 從哪些生態抽一個。`type` 是範本的 `name` |
| `stamps{density, min, max, min_share}` | 依可用面積決定 stamp 數量。和 `count` / `min_count` 只能擇一 |
| `grounds{max, stamp_retries}` | 兩層重試。只能跟 `biome` 一起用 |
| `terrace`（沙漠關卡至少 32 層；高地關卡 44 層，因為 `base_level` + 山脊層數 + 高台抬升最多到 42）、`detail` | compose 參數 |
| `layout{base_step, ring_slope_degrees, min_ring, max_ring, center_clear}` | layout 參數。`center_clear` 是地圖中心不放 stamp 的正方形半邊長 |
| `accept{min_reach, max_unreachable_area, max_seam_breaks}`、`max_retries` | 驗收門檻和重試次數 |

有 `biome` 時不能有 `ground_maps` 和 `placements`。

**stamp `gameplay_catalog/stamp_templates/<id>_stamp_<name>.yaml`**

允許的鍵：`id`、`name`、`heights`、`sites`、`per_map_limits`、`player_barriers`、`biomes`。

| 鍵 | 用途 |
|---|---|
| `heights` | 對應的 `.hf` 高度圖 |
| `sites[]{name, position, yaw_degrees \| rotation \| rotation_degrees, grounded, options[]{weight, entity_template, …}}` | site 和它的 option。三種旋轉寫法只能擇一 |
| `per_map_limits[]{entity_template, min, max}` | 整張地圖上某個 template 的數量上下限。每次嘗試都會檢查 |
| `player_barriers` | 只擋玩家的牆 |
| `biomes: {<生態名>: [<地形名>, …]}` | 這個 stamp 能放在哪些生態的哪些地形區。判斷依據是 footprint 中心所在的區。沒有這個鍵的 stamp 哪裡都能放；有這個鍵但沒列出的生態，整張地圖都不能放 |

**現況：** 出貨的 4 個 stamp（fortress ×2、l_concave、depression）**都沒有** `sites` 和 `biomes`。所以 nest 會退回放在 stamp 中心，每個 stamp 在生態地圖上哪裡都能放。

### 2.3 數字規則

| 規則 | 數字 | 來源 |
|---|---|---|
| 地形數量依地圖邊長 | ≥ 1440 m：最多 3 種；280–1440 m：2 種；< 280 m：1 種 | 範本的 `feature_sets.from_edge`（資料，不是程式碼）。目前兩個生態的值都一樣 |
| 比例 | 平均值 ±`jitter_percent`（10%），下限 `floor_percent`（20%），然後正規化 | `terrain_biome_roll.cc:232` |
| 分區面積 | 每條線用二分搜尋調整位置，讓各區面積接近擲出的比例；每區至少 `min_zone_percent`（5%）。**區 0 不必包含地圖中心** | `terrain_biome_roll.cc:298`；E4 |
| 峽谷 | 地圖 < 280 m 不放，≥ 1440 m 放 10 條，其他 3 條；每條各抽：長度為邊長的 6–13%（連續值，上限 133 m）、寬 4–8 m、深 6–8 層、zigzag 0.25–1.5 m | 高地範本的 `canyon`；§2.6.3 |
| 岩丘 | 沙漠：高 14–30 m，半徑 7–18 m，網格間距 20–30 m，passage 6–12 m（6 m 時巨人大多過不去）。高地（平頂岩丘）：半徑 12–30 m，間距 40–60 m，passage 10–20 m。兩者都是每 5 個位置空一個 | 範本的 `rock` |
| 高台和道路 | ridge 區整體抬升 8–12 層；邊緣緩坡每 3 m 升一層，接 3–5 層的斷崖。道路每 200 m 的 ridge 邊界一條，每張 2–8 條，寬 8–12 m，每 7 m 升一層 | 高地範本的 `ridge`、`roads`；§2.6.1、§2.6.2 |
| stamp 數量 | 可用面積 ÷ `density`（35,000 m²），夾在 `[min, max]`（目前是 [2, 24]）之間；放不下時退讓到 × `min_share`（0.83） | `GenerateRequest::stamp_density_m2` 等；§8.2 |
| 可用面積 | 地圖面積 − `no_stamp` − layout 判定的 cliff 格子 − `center_clear` | `usable_stamp_area_m2` |
| stamp 過濾 | 依 `biomes` 標註和 footprint 中心所在的區 | `LayoutParams::stamp_allowed` |
| 先放 stamp 再挖岩丘 | layout 在沒有岩丘的地面上擺 stamp；岩丘的 cliff ring（+3 m）碰到 stamp claim 的，從 program 移除，再用剩下的岩丘重建地面跑驗收。stamp 數量仍然依「有岩丘的地面」計算 | `carve_outcrops_for_stamps`，預設開啟 |
| accept 門檻 | reach ≥ 0.995（1 m 探針格吸附到 navmesh 最大連通區的比例）；走不到的面積 ≤ 400 m²；seam break = 0；放了的 stamp 數 ≥ 下限 | `AcceptRules`；scene 的 `accept` |
| content check | 每次嘗試都檢查 `per_map_limits`，不足就算一次被拒絕的嘗試（不再是 accepted 之後才 throw） | A，`check_stamp_contents` |
| 兩層重試 | 第一層換地面（換 `ground_seed`，重擲分區、參數、結構，但生態和地形組合不變），最多 `grounds.max`（4）張；第二層換 stamp 擺法，每張地面 retry 和 relax 各 `stamp_retries`（3）次。第一次因 reach／面積／seam 被拒絕後，先單獨檢查這張地面（不放 stamp），不過就直接換下一張 | `GenerateRequest::max_grounds / stamp_retries_per_ground` |
| fallback | 全部失敗時用 fallback recipe，它也要通過同樣的檢查 | `fallback_hash` |

### 2.4 驗收之後：抵達點

只在 server，`level_arrival.h`：

1. **有出入口 stamp：** 某個 site 的 option 是 level gate 的出口 template，而且它底下的地面連到 navmesh 最大的連通區，就用它。
2. **沒有：** 找離地圖中心最近、在最大連通區上的點，依周圍的地形決定出口的形式：
   - 半徑 12 m 內高低差 ≤ 1 m：地面出口；
   - 半徑 1.5 m 內高低差 ≤ 0.6 m：平躺的艙門；
   - 都不符合：空中艙門，懸在落點上方 4 m。
3. 出生點放在落點的地面上方 1.5 m。

### 2.5 分區方式 `zoning_kind`

recipe 的 ground program 用一個 byte 記錄分區方式（`GroundProgram::zoning`，`enum class ZoningKind`，`terrain_program.h:22`）：

| 值 | 名稱 | recipe 裡的參數（`terrain_recipe.h` 開頭的註解、`terrain_recipe.cc:94–107`） | 怎麼算區域圖 |
|---|---|---|---|
| 0 | `kLines`，分界線（預設） | `u8 count, u8[3] 0`，接著每條線 24 B：`cos_q16`、`sin_q16`、`off_mm`、`bend_q16`、`meander_mm`、`meander_wl_mm`。最多 2 條（`kMaxZoningLines`）。每條線的 salt 由 `ground_seed` 加線的序號推導（`zoning_line_seed`） | 線的兩側決定區；第二條線接在第一條上形成 T 字 |
| 1 | `kVoronoi` | 12 B：`i32 region_mm`、`i32 warp_mm`、`u16 sites`、`u16 0` | 每 `region_mm` 一格放一個站點，抖動 ±35%（站點由 `ground_seed` 推導）；站點依比例用最大餘數法分給各區、打亂順序；離中心最近的站點換成出生地形的區；格點座標先用 fbm 扭曲 `warp_mm` 再找最近站點（`terrain_zoning.cc:55–122`） |

**Voronoi 的幾個細節（以程式碼為準）：**
- `region_mm` 小於 12 m 會直接失敗（`terrain Voronoi zoning region is under 12 m`）。
- 站點數由地圖大小和 `region_mm` 算出，compose **不讀** `sites` 欄位；它只是紀錄。
- 兩種方式之後的 S2（chamfer 混合權重）相同，所以 Voronoi 頂點附近不會有裂縫（規格 §3.3 / 原型 §10.2 的教訓）。

**誰決定 `zoning_kind`：寫死在擲骰程式碼裡，catalog 選不了。**
- `roll_ground_program`（`terrain_biome_roll.cc`）只產生分界線，從不把 `zoning` 設成 `kVoronoi`；`GroundProgram` 的預設值就是 `kLines`。
- 生態範本的 `zoning` 區塊只接受分界線的鍵：`bend_percent`、`meander_percent`、`wavelength_percent`、`min_zone_percent`（`gameplay_config.cc:10653–10658`）。沒有選方式的鍵，也沒有 `region` / `warp` 之類的 Voronoi 參數。scene template 也沒有。
- `kVoronoi` 在 game_server 裡只出現在定義、recipe 讀寫、`validate` 和 `build_region_map` 的分派，以及兩個測試（`terrain_recipe_v2_test.cc`、`terrain_zoning_test.cc`）。也就是說，Voronoi 的 recipe 可以讀、可以 compose、client 也能逐位元重現，但正式流程擲不出來。

**目前出貨的生態：** 沙漠（`1_biome_desert.yaml:34`）和高地（`2_biome_highland.yaml:26`）都是分界線，參數相同：`{bend_percent: 40, meander_percent: [3, 8], wavelength_percent: [25, 50], min_zone_percent: 5}`。

**C3 決議（規格 §3.3、§12 C3；`DESERT_BIOME_PLAN.md` §10.3）：** Voronoi 保留成選項，目前沒有生態使用。原因是它在小地圖上放不下 stamp：216 m 沙漠放 12 個 stamp，Voronoi 分區 17/20 失敗（全部是 stamp 放不下；計畫書記錄「用兩層重試是 11/20」），分界線 0/20 失敗（8 張要重試）。分界線讓中心的沙原是一整塊連續區域，stamp 有地方放。

如果之後真的要讓某個生態用 Voronoi，需要：範本加選方式的鍵和 Voronoi 參數、`roll_ground_program` 加一條擲 Voronoi 的分支，並且重新量測該地圖大小的 stamp 失敗率。recipe 格式不用改。


### 2.6 高地 v2：高台、道路、峽谷（2026-12-03）

高地原本除了地表顏色外，和其他地形看不太出差別。v2 依使用者的側面剖面和俯視草圖修改：**低地 → 緩坡 → 斷崖 → 高台頂**，用幾條彎曲的道路連上去；峽谷改短、改多，牆面 zigzag。

648 m 實測：低地約 20–24 m，ridge 約 28–50 m（v1 之前 ridge 只比低地高一點）。

#### 2.6.1 山脊 v2（模組 2，版本 2）

**高度：**
- 原本 `level = base + levels · v² · w`。v2 加上 `curve`：`shape = (1 − a)·v + a·v²`（a = `curve_percent`，100 就是原本的 v²）。a 越小，ridge 區有越多地方站在高處。高地用 35%。
- 坡度限制器照舊（每 `run` 最多一層）。
- **高台抬升：** 限制器之後，ridge 區每一格依「到 ridge 區邊界的距離」`d` 加高：
  - `d` < `cliff_at`（緩坡帶，`cliff_at = (lift − escarpment_cliff) · escarpment_run`）：`level = max(ridge, base + d / escarpment_run)`，cliff 0、`riser_free` 1。
  - `d` 在 `cliff_at` ± 1.5 m：cliff 100%、`riser_free` 0，也就是那道斷崖。
  - 更裡面：`level = ridge + lift`。

**緩坡帶是取大，不是相加。** ridge 自己的坡和緩坡各自最多每 run 一層；相加會變成每 run 兩層，navmesh 走不上去。v2 開發時 seed 5 因此留下 31 塊走不到的區域，改成取大之後才通過。

**參數區塊** 20 B：原本的 12 B（`i32 wavelength_mm, u8 levels, u8 0, u16 cliff_q16, i32 run_mm`）+ `u16 curve_q16`（≥ 65535 表示 v²）、`u8 lift`、`u8 esc_cliff`、`i32 esc_run_mm`。12 B 的區塊照 v1 解讀（沒有高台）。decode 會檢查 `esc_run ≥ 格距`、`esc_cliff ≤ lift`，以及 `base + lift + levels < terrace.levels`。

#### 2.6.2 道路（模組 7，結構）

**擲骰（只有 server，在峽谷之後、岩丘之前）：**
1. 找 ridge 區的邊界：每 3 m 一個候選點，離地圖邊緣至少 40 m，不在峽谷範圍裡。外法線用 ±15 m 內非 ridge 格點的方向加總。
2. 數量 = clamp(邊界長度 ÷ `spacing`, `min`, `max`)，候選點打亂後挑，彼此至少相隔 `spacing` 的一半。
3. 每條路：起點在 ridge 區外 12 m，終點在緩坡帶寬度 + 12 m 的 ridge 區內；兩端的 level 讀地面。如果弦長 < (高 − 低) × `run`，就把兩端往外拉，直到坡度夠緩。
4. 控制點 = 弦的中點，往側邊偏移弦長的 ±`bend_percent`。所以路一定是彎的。
5. 整條路必須在地圖內、不碰峽谷。路的範圍再加 6 m 會標進峽谷遮罩，岩丘不會長在路上。

**套用（server + client）：** 每條路先算好 25 點的折線（`kRampSegments = 24`）和外框。路寬一半內的格點：`level` = 沿路依位置在低端和高端之間線性內插，cliff 0、`riser_free` 1。

**結構區塊** 32 B：`i32 x0, z0, x1, z1, x2, z2`（起點、控制點、終點，mm，從地圖角落算）、`i32 width_mm`、`u8 lo, hi`（兩端的絕對 level）、`u16 0`。

#### 2.6.3 峽谷 v2（模組 5，版本 2）

**每條各抽：** 長度、寬度、深度、彎曲、zigzag 振幅和週期，全部在每條峽谷的迴圈裡抽，同一張圖上的峽谷大小各不相同。
- 長度是連續值（mm），在 `[邊長 × lo%, min(上限, 邊長 × hi%)]` 之間均勻抽。上限壓的是範圍的頂端，不是抽完再截斷，所以不會有一堆峽谷剛好等於上限。
- 峽谷之間的間距用兩條各自的範圍（長度一半 + 較長的坡道 + 6 m）相加。

**zigzag：** 每側牆面沿峽谷方向是一個三角波，振幅 `zig_amp`、週期 `zig_period`；兩側錯開半個週期；相位再用週期 4 倍的 noise 漂移，避免看起來太規則。半寬最小 1.2 m。

**結構區塊** 48 B：原本的 40 B（中心、方向、長寬、彎曲、深度、兩端坡道的高度和長度）+ `i32 zig_amp_mm, zig_period_mm`。**沒有 zigzag 的峽谷仍然寫出 40 B**，和 v1 的位元組完全相同。峽谷模組不接受參數區塊。

#### 2.6.4 高地範本的新鍵

| 區塊 | 鍵 | 高地的值 | 說明 |
|---|---|---|---|
| `ridge` | `curve_percent` | 35 | 見 §2.6.1 |
| `ridge` | `lift` | [8, 12] 層 | 高台抬升 |
| `ridge` | `escarpment_cliff` | [3, 5] 層 | 斷崖的層數；必須 ≤ `lift` 的下限 |
| `ridge` | `escarpment_run` | 3.0 m | 緩坡帶每升一層的距離 |
| `roads` | `spacing`、`min`、`max` | 200 m、2、8 | 每多少公尺的 ridge 邊界一條路 |
| `roads` | `width` | [8.0, 12.0] m | 至少 3 m |
| `roads` | `run` | 7.0 m | 沿路每升一層的距離，至少 2 m |
| `roads` | `bend_percent` | [25, 50] | 控制點的側向偏移 |
| `canyon` | `zigzag_amplitude` | [0.25, 1.5] m | 上限不能超過最窄的峽谷寬度 |
| `canyon` | `zigzag_period` | [6.0, 12.0] m | 有 zigzag 時至少 2 m |

其他改動的值：`base_level` 12 → 8（峽谷仍要切 6–8 層）；`ridge.levels` [16, 22]；`canyon.count` / `count_large` 3 / 10、`length_percent` [6, 13]、`length_cap` 133、`width` [4.0, 8.0]；高地的兩個 scene（10、11）`terrace.levels` 32 → 44。

#### 2.6.5 相容性和驗證

- **沒有 kernel ABI 或 snapshot schema 變動。** 但模組版本改了（山脊 2、峽谷 2），又多了模組 7，`program_hash` 跟著變，client 和 server 必須用同一版 `game_server` native。沙漠的高度不變，只有 `program_hash` 變。
- catalog 有新鍵，`bundle.bytes` 要重 build（使用者的事）。
- 實測（每個 seed 最多 4 張地面）：648 m 40 張、1440 m 16 張，0 失敗；648 m 峽谷長 39–84 m（中位數 62），1440 m 87–133 m（中位數 106）。
- 量測工具 `biome_ground_measure` 新增：`CANYON_PRINT=1` 列出每條峽谷；失敗的 seed 在 `HEIGHTS_DIR` 寫出 `*_fail_{cm,zone,probe}`（只有地面、不放 stamp 時的高度、區和 reach 探針），方便找走不到的地方；也會印出第一次擲骰的時間。

---

## 3. 著色：從 game_server 到 Unity shader

### 3.1 一句話

client 在 compose 時，本來就會建出輸出欄位。game_server 把每個格點的「區 → 地形」和「是否岩丘本體」壓成 1 個 byte，透過 C API 給 C#。Unity 把它寫進 mesh 的頂點顏色（one-hot）和 `uv1.x`，shader 再依權重混合各地形的貼圖，並依坡度分類成平面、斜面和側面。

**不經過網路：** 這些 byte 是 client 從 recipe 自己算出來的。

### 3.2 game_server：逐點的 feature byte

**計算位置：** `terrain_catalog.cc:192–208`。對 accepted 的地圖：

```cpp
build_biome_fields(recipe, builtin_modules(), &fields);   // client 從 recipe 重建
feature = program.feature_ids[fields.zone[s]];            // 區 → 地形
out[s]  = feature | (fields.blocked[s] ? 0x80 : 0);       // 岩丘本體
```

**編碼**（`game_server/public/game_server_types.h:41–52`）：

| 值 | 意思 |
|---|---|
| 低 7 bit = 0–126 | catalog 的地形 id（T2）。出貨的 0 / 1 / 2 / 3 是 `PLAIN` / `DUNES` / `ROCK` / `RIDGE` |
| 低 7 bit = `0x7F` | `NONE`：沒有 ground program 的地圖（手繪地面）每一格都是這個值 |
| bit 7 = `0x80` | `SAMPLE_OUTCROP`：岩丘本體，不論它站在哪一區 |

- **區和區之間是硬邊界。** 地面在交界處有混合，但 id 沒有混合。視覺上的過渡交給 shader，見 §3.4。
- 一個格點對應一個高度樣本（0.3 m），排列方式和 `CopySceneTerrainHeights` 相同：從南邊那一列開始。

**API**（`game_server/public/game_server_api.h:194–210`），能力旗標是 `GAME_SERVER_CAPABILITY_TERRAIN_FEATURES = 0x400`，在 game_server ABI 內新增，不升版：

| 函式 | 回傳 |
|---|---|
| `GameServer_GetSceneTerrainFeatureInfo(kernel, slot, &info)` | `GameServerTerrainFeatureInfo{struct_size, u16 biome, u8 has_features, u8 reserved0}`，共 8 B。`biome` 是 `GAME_SERVER_TERRAIN_BIOME_NONE / DESERT / HIGHLAND` |
| `GameServer_CopySceneTerrainFeatures(kernel, slot, x0, z0, width, depth, out, out_count)` | 一個矩形範圍的 feature byte，`out_count` 至少要有 width × depth |

macOS 的 export 寫在 `engine/src/kernel/BUILD.bazel`，Windows 的寫在 `network_kernel_exports.def`。兩份都要列。

### 3.3 C# mirror

分支 `claude/terrain-feature-api-csharp` `0536f6bf`，已經在 `feat-unity-plugin` 裡。檔案在 `plugins/com.network-example.kernel/Runtime/Core/`：

| 檔案 | 內容 |
|---|---|
| `GameServerNative.cs` | 兩個 `extern` |
| `GameServerSceneTable.cs` | `TerrainFeaturesSupported`（檢查能力旗標）、`TryGetTerrainFeatureInfo(kernel, slot, out info)`、`CopyTerrainFeatures(kernel, slot, x0, z0, w, d, byte[])` |
| `GameServerConstants` | `TerrainFeaturePlain / Dunes / Rock / Ridge`、`TerrainFeatureMask`、`TerrainSampleOutcrop`、`CapabilityTerrainFeatures` |
| `Editor/NetworkKernelAbiSmokeRunner.cs` | 檢查 struct 大小是 8、`has_features` 的 offset 是 6、常數值，以及能力旗標 |

### 3.4 Unity：`NetworkTerrainView` 和 `Custom/TerrainBiomeFeatures`

**寫進 mesh**（`Assets/Scripts/Rendering/NetworkTerrainView.cs`）：

1. 每個 chunk 複製高度時，對同一個矩形（含 apron）呼叫 `CopyFeatures`。以下任一情況會回傳 null：沒有能力旗標、`has_features == 0`、複製失敗。這時 chunk 就沒有 feature 資料。
2. 有 feature 時，每個頂點寫兩樣東西（`BuildChunkMesh`，約 780–845 行）：
   - `mesh.colors32` = `FeatureColor(sample)` 的 **one-hot**：plain → r，dunes → g，rock → b，ridge → a；NONE 是全 0。
   - `mesh.SetUVs(1, …)`：`uv1.x` = 1 表示岩丘本體（`sample & 0x80`），否則是 0。
3. 選材質（`MaterialFor`）：mesh 有頂點顏色時，用 feature 材質（Inspector 欄位 `featureMaterial`，沒設就載入 `Resources/Terrains/TerrainBiomeFeatures`），否則用一般的地形材質。

**shader**（`Assets/Resources/Terrains/TerrainBiomeFeatures.shader`，約 280–322 行）：

1. **地形權重：** 頂點顏色在三角形上內插，所以兩區交界會在一格（0.3 m）內漸變。權重會重新正規化；全 0（NONE）時當成 plain，不會變黑。
2. **頂面顏色：** 4 種地形各自用從上往下投影的貼圖 × tint，再依權重相加：
   `top = Σ 貼圖_f × tint_f × w_f`，f ∈ {plain, dunes, rock, ridge}，各有自己的 tile 大小。
3. **依坡度分類：**
   - 法線可以用三角形本身的法線（`_NormalSource = Face`，預設，cliff 邊緣比較銳利），也可以用頂點法線。
   - 由法線算出傾角，用 `smoothstep` 得到三個權重：
     - `flatW`：傾角 < `_FlatMaxAngle`（8°）；
     - `sideW`：傾角 > `_SideMinAngle`（50°）；
     - `slopeW`：其餘。
   - 過渡寬度是 `_BlendWidth`（3°）。
   - 合成：`albedo = top·flatW + lerp(top, Slope, _SlopeStrength)·slopeW + Side·sideW`。
   - Side 用從側面投影的貼圖；`_SlopeStrength` 預設 0.35。
4. **岩丘本體：** 在上面的結果之上，依 `uv1.x` 混入 outcrop 的貼圖：頂面用 `_OutcropTop`，側面用 `_OutcropSide`，同樣用 `sideW` 決定哪個比例多。
5. **Debug View**（`_DEBUG_VIEW`）：直接顯示地形顏色，岩丘是洋紅色，側面變暗。

**目前的貼圖都是佔位用的**（`TerrainBiomeFeatures.mat`）：

| 貼圖欄位 | 用的檔案 |
|---|---|
| Plain、Dunes、Rock、Ridge、Outcrop Top | `terrain-flat.png` |
| Slope | `terrain-slope.png` |
| Side、Outcrop Side | `terrain-side.png` |

所以地形之間的差異只來自 tint 的顏色。

### 3.5 這套做法的限制，以及之後的方向

**限制：**
1. **最多 4 種地形。** RGBA 四個通道正好是 plain、dunes、rock、ridge，第 5 種沒有通道可以用。C API 的 7 bit 可以表示 127 種，瓶頸在 Unity 這一端。
2. **每種地形固定一組貼圖和 tint。** 同一種地形不能因為生態不同而換材質，例如高地的 plain 和沙漠的 plain 看起來一樣。shader 只看 feature，不看 `biome`。
3. **新增地形要同時改四個地方：** native enum、C 常數、C# 常數、shader。

**方向：** 改成「逐點的地形 index + 材質表」。
- mesh 改帶 index（例如 uv 或頂點顏色的單一通道，交界處帶上兩個 index 和一個權重），shader 用 Texture2DArray 依 index 取貼圖層。
- 「(biome, feature) → 貼圖層、tint、tile 大小」做成一張材質表（ScriptableObject 或 catalog 資料）。
- 這樣新增地形或生態時，只要加一筆表格和一層貼圖，不必改 shader。
- native 這一半（地形改成 catalog 資料、id 由 catalog 分配）在 biome T2 做完了（`claude/biome-t2-feature-catalog`）。Unity 端要做的事寫在 `BIOME_FRAMEWORK_SPEC.md` §7.2。

---

## 4. 規格和程式碼不一致的地方

| # | 規格（`docs/BIOME_FRAMEWORK_SPEC.md`） | 程式碼和 catalog 的現況 |
|---|---|---|
| 1 | §3.4 把「地形數量依地圖大小」寫成固定的表 | 現在是範本的 `feature_sets.from_edge`，屬於資料。目前兩個範本的值都跟表格相同 |
| 2 | §5.1：「`blocked` 和 `no_stamp` 只在 server 用，client 不必算」 | 著色的 outcrop bit 讀的是 `blocked`，client 現在會建出完整的欄位，包括 `blocked` |
| 3 | §5.1 只列了六份欄位 | `BiomeFields` 還有第七份 `zone`（區的編號），layout 過濾和著色都會用到 |
| 4 | §7 的正文還寫著 `{range: [a, b], cap_edge: 0.03}` 的寫法，§7 的生態定義清單也包括「每個特徵允許的 stamp 池」 | D7b 已經改成分開的欄位（例如 `height` + `height_cap_percent`）。stamp 池改成標在 stamp 的 `biomes`，範本裡沒有 |
| 5 | §7 的 D7a 說明：「新的 scene `8_scene_level_biome_648`，沙漠和高地各半」 | 已經改成 8–11 四個 scene（沙漠 / 高地 × 648 / 1440 m），每個 scene 只有一種生態，例如 8 是 `pick: [{type: desert}]` |
| 6 | §11 的表格是原始的編號（1 沙原 … 5 峽谷）。規格自己有附註說明已重新編號 | 程式碼：1 沙地、2 山脊、3 台地、4 沙丘、5 峽谷、6 岩丘；地形 plain 0、dunes 1、rock 2、ridge 3。讀表格時以附註為準 |
| 7 | §5.5：出入口是「site option 指定 `level_gate_exit`」 | 程式碼判斷的是「option 的 `entity_template` 是不是 level gate 的出口 template」（`scene_table.cc:382`），不是寫死一個名字 |
| 8 | §9 說「目前出貨的 stamp 都沒有標註」 | 一致。而且出貨的 stamp 也都沒有 `sites`，nest 會退回 stamp 中心 |
| 9 | §6 的 NKTR v2 表：「（或）Voronoi：24 B」 | 程式碼寫 12 B：`i32 region_mm, i32 warp_mm, u16 sites, u16 0`（`terrain_recipe.cc:101–105`，`terrain_recipe.h` 的註解也是 12 B）。同一張表的分界線寫「u8 數量 + 每條 24 B」，漏了數量後面 3 個 byte 的 padding |
| 10 | `DESERT_BIOME_PLAN.md` §10.3：「Voronoi 留作選項，由 catalog 選擇」 | catalog 選不了：範本的 `zoning` 區塊只接受分界線的鍵，`roll_ground_program` 只擲分界線。Voronoi 只能從手寫或測試的 recipe 進來（見 §2.5）。規格 §3.3 只說「保留」，沒說怎麼選，不算矛盾 |
| 11 | §6 的 Voronoi 欄位說明「站點數」 | `sites` 寫進 recipe 但 compose 不讀，站點數由地圖大小和 `region_mm` 算出 |
| 12 | 規格只有 6 個模組，山脊和峽谷都是版本 1 | 高地 v2 新增模組 7（道路），山脊和峽谷升到版本 2（§2.6）。規格還沒更新 |

---

## 附錄：這份整理讀過的東西

- **network-kernel（main `5339bf02`；§2.6 依 main `0cc56d7b`，內容來自實作這些改動的 session）：**
  - `docs/BIOME_FRAMEWORK_SPEC.md`
  - `game_server/src/terrain/terrain_generate.h`、`terrain_navmesh.h`（開頭的註解）、`terrain_biome.h`（`BiomeFields`）、`terrain_biome_modules.h/.cc`（id 和階段）、`terrain_biome_roll.cc`（片段）、`terrain_layout.h`
  - `game_server/src/terrain_catalog.cc:190–210`、`scene_table.cc`（片段）、`gameplay_config.cc`（stamp 和範本的解析，片段）、`gameplay_config.h:670–715`
  - `game_server/public/game_server_types.h`、`game_server_api.h`（feature API）
  - `terrain_program.h`（`ZoningKind`、`GroundProgram`）、`terrain_recipe.h`（開頭的格式註解）、`terrain_recipe.cc:92–160`、`terrain_zoning.cc:50–160`、`gameplay_config.cc:10650–10660`（範本的 `zoning` 區塊）、`docs/DESERT_BIOME_PLAN.md`（§3.2、§10.3 片段）
  - `gameplay_catalog/biome_templates/1_biome_desert.yaml`、`2_biome_highland.yaml`、`scene_templates/8_scene_level_desert_648.yaml`、`stamp_templates/1_stamp_fortress_0001.yaml`、`gameplay_catalog.yaml`（片段）
- **C#：** `git show claude/terrain-feature-api-csharp`，`GameServerSceneTable.cs`（片段）。用 grep 確認了 `GameServerNative.cs` 和 smoke runner。
- **unity-network-example（main `ca71013`，只用 `git show` 讀，沒有動 checkout）：** `NetworkTerrainView.cs`（片段）、`TerrainBiomeFeatures.shader`、`TerrainBiomeFeatures.mat`、三個貼圖的 `.meta`（對照 guid）。
