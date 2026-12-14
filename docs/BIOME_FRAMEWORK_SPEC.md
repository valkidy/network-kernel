# 生態系框架規格（C）

狀態：定案（2026-11-30）。§12 的 C1–C7 使用者全部依建議接受。分支 `claude/desert-biome-plan`。

**依據：**
- `docs/DESERT_BIOME_PLAN.md`：§1–§9 是沙漠的設計，§10 是 A 和 B 的量測與決議。
- 原型：`claude/desert-p0` `dc8b6624`（PROTOTYPE，不 merge）。
- A（兩層重試和 per_map_limits）：`claude/terrain-two-tier-retry` `d6d66379`。

**這份規格定義：** 所有生態共用的部分，也就是生成流程、模組介面、recipe 格式、catalog 格式、決定性、效能和重試規則。沙漠和高地只是第一批模組。之後新增生態時，只要寫模組和參數表（§11），不必再改 recipe 的版本。

---

## 0. 名詞

| 名詞 | 意思 |
|---|---|
| **生態（biome）** | 一張地圖的地形類型，例如沙漠、高地。決定可以用哪些特徵、權重和參數範圍。 |
| **特徵（feature）** | 生態裡的子地貌，例如沙原、沙丘帶、岩丘、山脊。每張地圖會選 1–3 種。 |
| **模組（module）** | 實作一種特徵或結構的程式。它讀 recipe 裡自己的參數，把結果寫進共用的輸出欄位。 |
| **結構（structure）** | 有明確位置和形狀的單一物件，例如一座岩丘、一條峽谷。由 server 擲出位置，寫進 recipe。 |
| **分區（zoning）** | 決定每個格點屬於哪個特徵，結果是一張區域圖。 |
| **輸出欄位（fields）** | 模組共同寫入的六份逐點資料：level、疊加層 mm、cliff 比例、blocked、no_stamp、riser_free。 |
| **ground program** | recipe 裡描述「怎麼生成地面」的區塊。它取代了 v1 用 `ground_map` 指定手繪地面的方式。 |

---

## 1. 設計原則

1. **server 擲骰，client 照做。**
   - 所有隨機決定（生態、特徵組合、比例、分界線、模組參數、結構的位置）都在 server 端擲出，然後寫進 recipe。
   - client 不擲骰，也不查 catalog 的範圍，只照 recipe 算出同一張地。
2. **結果用 hash 驗證。**
   - `heights_hash` 照舊驗證，client 和 server 算出的地面必須逐位元相同。
   - `library_hash` 照舊涵蓋 stamp 和手繪地面。
   - 新增 `program_hash`，涵蓋框架版本和 client 支援的模組清單（§5.4）。
3. **純整數。**
   - client 端只有整數運算。三角函數只在 server 擲骰時用，結果以 Q16 存進 recipe（例如 tan、cos、sin）。
   - 正規化一律用固定的理論範圍，不用整張地圖的最低和最高值，否則就不能分 tile 計算。
4. **亂數要用 hash 初始化。**
   - 每個模組、每個用途的亂數，初始值都是 `hash(ground_seed, module_id, salt)`。
   - 不可以用 `seed × 常數`：原型就因為這樣，seed k 等於 seed 1 往後挪幾步（§10.6）。
5. **可以分 tile 計算。**
   - 每一步要嘛是逐點獨立的；要嘛是有明確影響半徑的全域運算（distance transform、坡度限制器），可以用 tile 加 halo 的方式平行處理。
   - 需要搜尋整張地圖的動作（例如結構放在哪裡）只在 server 端做，結果寫進 recipe。
6. **加新生態不必升版。** recipe 的模組區塊是「id + 版本 + 長度 + 內容」的可擴充格式。新模組只要註冊新的 id。
7. **stamp 不合就做新的 stamp。** 不改生成規則去遷就舊的 stamp（§10.7）。

---

## 2. 生成流程

```
S0 擲骰（只在 server）
   生態 → 特徵組合（依地圖大小）→ 比例 → 分區參數 → 各模組參數 → 結構的位置
   → 寫進 recipe 的 ground program
       │
S1 分區 ─────────── 區域圖（每個 0.3 m 格點一個特徵 id）
S2 特徵權重 ─────── 每個特徵一份 distance transform → 交界混合權重
S3 模組，固定順序 ── 寫入六份輸出欄位
   S3a 基準 level
   S3b level 類模組（山脊加坡度限制器、沙原台地）
   S3c 結構類模組（峽谷、岩丘），會覆寫前面的結果
   S3d 疊加層類模組（沙原起伏、沙丘）
   （原本的 S3e 出生點平台已移除，見 §5.5）
       │
S4 compose
   terrace（逐點 cliff 比例）→ 加上疊加層 → detail + 錐形 → 寫入 stamp
       │
S5 只在 server
   layout（看得到疊加層；no_stamp 視同 cliff）
   → navmesh bake（排除 blocked）→ accept 檢查 + content_check → 兩層重試
   → 決定關卡的抵達點（§5.5）
```

**各階段在哪裡跑：**

| 階段 | server | client | 說明 |
|---|---|---|---|
| S0 | ✅ | — | 結果寫進 recipe |
| S1–S4 | ✅ | ✅ | 必須逐位元相同 |
| S5 | ✅ | — | layout 的結果（stamp 的位置）寫進 recipe 的 placements，跟 v1 一樣 |

**疊加層加在 terrace 階段的最後，不是 detail 階段。** 因為 layout 用 `build_terrace_mm` 的結果判斷 cliff 和 stamp 的底座高度，疊加層要在那之前加上，layout 才看得到（§10.2，Q6）。

---

## 3. 分區

### 3.1 介面

```
zone(recipe.zoning, nx, nz) -> region[nx*nz]   // 每個格點一個特徵 id（0 到 feature_count-1）
```

### 3.2 預設：分界線分區（§10.3 決議）

- 1 個特徵：整張地圖同一區。
- 2 個特徵：一條分界線。
- 3 個特徵：兩條分界線。第二條只在第一條的一側有效，所以會接在第一條上，形成 T 字。
- 每條線：方向（cos、sin，Q16）、位置、彎曲、蜿蜒幅度、蜿蜒波長、seed salt，共 6 個值。
- **server 擲骰時的規則：**
  - 區 0 是第一條線的負側，放出生點的特徵（有沙原就是沙原）。**區 0 不必包含地圖中心**（E4，§5.5）。
  - 每條線的位置用二分搜尋在整張地圖範圍內調整，讓各區面積接近擲出的比例。
  - 每區至少佔 5%。
  - 實測（E4，72 次擲骰）：每區都在擲出比例的 ±0.2% 內；28 張地圖的中心不在區 0。
  - 舊規則「第一條線離中心至少 45 m」已移除：它讓區 0 在 324–648 m 的兩區地圖至少佔 57–64%，三區地圖至少一半，違反平均分配。
- **client 只照 recipe 裡的線算出區域圖，不做搜尋。**

### 3.3 選項：Voronoi 分區

保留給要「很多小塊交錯」的生態。量測顯示它在小地圖上很容易放不下 stamp：216 m 的沙漠放 12 個 stamp 時 17/20 失敗（§10.3）。

### 3.4 比例

- 平均分配：每個特徵的比例是平均值加減 10%，下限 20%（§10.4）。
- 特徵數量依地圖大小（§10.5）：

| 地圖邊長 | 特徵數量 |
|---|---|
| ≥ 1440 m | 最多三種 |
| 280–1440 m | 兩種 |
| < 280 m | 一種 |

---

## 4. 特徵權重和交界混合

> **D3 已實作**，見 `game_server/src/terrain/terrain_zoning.h`。
> - 區域圖存的是**區的索引**（0 到 feature_count−1），不是特徵 id。每一區是什麼特徵，由 `feature_ids` 決定。
> - 距離由模組在 `apply` 時，依自己的 tile 呼叫 `zone_distance` 計算，halo 用 `zone_distance_halo(cap)`，不另外存一份整張地圖的距離。整張存下來的話，1440 m 的地圖要約 280 MB。
> - 分界線的 noise seed 由 `zoning_line_seed(ground_seed, k)` 推導，不寫進 recipe。

- 每個特徵算兩份 chamfer distance：
  - 區內的點到區外的距離；
  - 區外的點到區內的距離。
- 上限是半個混合寬度。
- 權重 `w`：在該特徵區內，從邊界的 0.5 平滑升到 1；在區外，從 0.5 平滑降到 0。這樣權重處處連續。
- **不能用「最近兩個區」的寫法。** 原型在 Voronoi 頂點附近會出現裂縫，因為第二近的區一換，權重就跳動（§10.2）。
- **硬邊界：** 有些特徵必須在另一種特徵的邊界前歸零，例如沙丘遇到岩丘。這時再乘上到那個特徵的距離權重。
- **分 tile：** chamfer 的影響半徑是混合寬度的一半（≤ 40 m），所以 tile 加 40 m 的 halo 就能獨立計算。

---

## 5. 模組

### 5.1 共用的輸出欄位（取代原型的 `BiomeField`）

| 欄位 | 型別 | 內容 | 誰會讀 |
|---|---|---|---|
| `level` | u8 | terrace 的層數 | compose terrace |
| `overlay_mm` | i32 | 加在 terrace 結果上的連續高度 | compose terrace 的最後一步 |
| `cliff_q16` | u16 | 這個點的 riser 變成 cliff 的比例，取代全圖共用的 `cliff_share` | compose terrace |
| `blocked` | u8 | 1 = 不產生 navmesh（岩丘本體） | navmesh bake |
| `no_stamp` | u8 | 1 = layout 不放 stamp | layout |
| `riser_free` | u8 | 1 = 這裡的 riser 不會因為「相鄰台階太近」被強制變成 cliff。用在夾在岩壁之間的緩坡，例如窄溝峽谷的兩端（沙漠計畫 §10.8） | compose terrace |

`blocked` 和 `no_stamp` 只在 server 用（navmesh 和 layout 都只在 server 跑），client 不必算。

### 5.2 模組介面（C++ 示意）

> **D2 已實作**，見 `game_server/src/terrain/terrain_biome.h`。跟下面的示意有兩點不同：
> - 模組分成 `Module`（登錄用，宣告 id、版本、階段、寫哪些欄位、halo）和 `ModuleInstance`（`decode` 之後的結果，負責 `apply`）。
> - **halo > 0 的模組，鄰格一律從快照讀。** 框架會先把它要寫的欄位複製一份當快照，它不寫的欄位直接借用，不複製。這樣 tile 和執行緒的切法不會影響結果。
> - server 擲骰沒有放進模組介面，而是獨立的 `roll_ground_program`（D6，`game_server/src/terrain/terrain_biome_roll.h`）。

```cpp
struct ModuleContext {
    const TerrainRecipe& recipe;      // 含 ground program
    std::int32_t nx, nz;              // 0.3 m 格點數
    std::int64_t edge_mm;
    const std::vector<std::uint8_t>& region;
    const FeatureWeights& weights;    // S2 的結果，依需要算
    Tile tile;                        // 這次要算的範圍（含 halo）
    std::uint64_t rng_seed(std::uint32_t salt) const;   // hash(ground_seed, module id, salt)
};

class Module {
public:
    virtual std::uint8_t id() const = 0;
    virtual std::uint8_t version() const = 0;
    virtual Stage stage() const = 0;                            // S3b / S3c / S3d
    virtual std::int32_t halo_mm() const = 0;                   // 影響半徑，用來切 tile
    virtual bool decode(std::span<const std::uint8_t>, std::string* error) = 0;
    virtual void apply(const ModuleContext&, Fields*) const = 0;
    // 只在 server：從 catalog 範圍擲出參數和結構，寫進 recipe。
    virtual void roll(const CatalogRanges&, RollContext*, std::vector<std::uint8_t>* payload) const = 0;
};
```

**規則：**
- `apply` 只依賴 recipe、區域圖、權重和自己的亂數，不讀其他模組的內部狀態。
- 跨模組只透過六份輸出欄位溝通，而且依 §2 的固定順序。
- 結構類模組在 S3c 覆寫 level 和 cliff，並且要告訴 S3d 不要在結構上疊加疊加層。例如岩丘本體上沒有沙，峽谷谷底有。

### 5.3 結構

- **由 server 擲出、寫進 recipe：** 每個結構一筆「類型 + 位置 + 角度 + 尺寸」。client 不做任何搜尋。
- **為什麼不讓 client 自己推導：**
  - 原型的岩丘位置要搜尋「離區域邊界、地圖邊緣、峽谷都夠遠」的空位（§10.4），峽谷要搜尋 128 個位置乘以 8 個角度（§10.6）。這些都是全域搜尋，client 重算很慢，也很難分 tile。
  - stamp 本來就是這樣做的：位置寫在 recipe 的 placements 裡。
- **大小估計：** 每個結構約 16–24 B。1440 m 的地圖約 40 座岩丘加 2 條峽谷，不到 1 KB。recipe 本來就分段傳送，多幾個 chunk 而已。

### 5.4 模組登錄和 `program_hash`

- 每個模組有固定的 `id`（u8）和 `version`（u8）。
- `program_hash` = hash(框架版本, 依 id 排序的 (id, version) 清單)。
  - server 把它寫進 recipe。
  - client 用自己的模組清單算出 hash 比對。不一致時拒絕，並且明確報錯「client 不支援模組 X 版本 Y」，而不是算出另一張地。
- 模組只要改了任何會影響輸出的地方，就要升 `version`。

### 5.5 出生點和抵達點（E1–E4，2026-11-30 決議）

**生態不再為出生點保留地圖中心。** 原本的規則（出生點固定在中心、中心所在的區是出生點的特徵、S3e 的 12/36 m 平台）已移除。理由：

- 程式真正需要的不是平地，而是三件事：站得住、在主要的可達區、附近沒有 stamp。
- 平台和 45 m 的邊距只是保證這些事的簡便做法，代價是出生區的比例被撐大（§3.2）。
- 而且以前沒有任何檢查確認出生點在主要的可達區。

**現在的做法：** 地圖、navmesh 都完成後，由 game_server 決定關卡的抵達點（`game_server/src/level_arrival.h`，只在 server）：

1. **出入口 stamp 優先。** stamp 的 site option 指定 `level_gate_exit`，用 `rotation_degrees` 決定朝向。它底下的地面要連到 navmesh 最大的連通區才採用，否則記錄原因並改用 2。每張圖的數量可以用既有的 `per_map_limits` 限制。
2. **沒有出入口 stamp：** 找離地圖中心最近、在最大連通區上的點（`nearest_main_reach`），依周圍地形決定：

| 種類 | 條件（預設） | 出口 |
|---|---|---|
| (a) 地面出口 | 半徑 12 m 內高低差 ≤ 1 m | 直立，照舊貼地 |
| (c) 平躺艙門 | 半徑 1.5 m 內高低差 ≤ 0.6 m | 平躺、門面朝上，貼地 |
| (b) 空中艙門 | 其他 | 門面朝下，懸在落點上方 4 m，不貼地，抵達的人往下掉 |

3. **出生點**（加入、進關卡、掉出地圖後重生）放在落點的地面上方 1.5 m。

**朝向：** 三種都是同一個出口 prefab 加上 rotation，用 Unity 的 Euler 角（依序 roll 繞 z、pitch 繞 x、yaw 繞 y；prefab 的正面是 +z）。抵達的人面向門的正面（攤平成水平）；門面朝上或朝下時，面向門頂傾斜的方向。

**設定：** 根 catalog 的 `level_gate.arrival_choice`（三種朝向、`sky_hatch_height`、`flat`／`hatch` 的 `{radius, range}`、`stamp_reach_radius`）。scene template 可以逐鍵覆寫，角度也是逐鍵合併。

**kernel：** `Kernel_ServerCreatePortalWithExitRotation`，在 ABI 110 內新增，旗標 `KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION`（`0x0200000000000000`）。rotation 必須在建立時給：client 從出口的 spawn 封包拿到完整旋轉，generic snapshot 區段不帶 rotation。

**仍然保留的中心規則：**
- 峽谷離地圖中心至少 50 m（抵達點會先從中心找）。
- layout 的 `center_clear`（中心的正方形內不放 stamp），這是 scene template 的設定，不屬於生態。

**實測：** 目前隨機地圖的中心 12 m 內有 5–6 m 的高低差，45 張裡 42 張是平躺艙門、3 張是空中艙門，沒有地面出口。門檻是 catalog 設定，可以再調。

| 步驟 | 內容 | 分支 |
|---|---|---|
| E1 ✅ | kernel：出口帶完整 rotation；出口落地時，抵達空間用抵達方向的直立方塊計算（傾斜的方塊會讓平躺艙門浮起 1 m） | `claude/portal-exit-rotation` `f5e27f71`（從 main） |
| E2 ✅ | game_server：抵達點的選擇、朝下出口不貼地、出生點跟著抵達點 | `claude/level-arrival` `147b2668`（疊在 E1 上） |
| E3 ✅ | catalog：`level_gate.arrival_choice` 和 stamp 的 `rotation_degrees`。⚠️ 新的 catalog 鍵，package 要重 build | `claude/level-arrival-catalog` `6de3c183`（疊在 E2 上） |
| E4 ✅ | 生態：移除 45 m 邊距和中心平台，golden hash 重新產生 | `claude/biome-e4-free-spawn` `d3785de4`（疊在 D6a 上） |

E1–E3 從 main 開出，E4 在 D 的堆疊上。**兩邊已合併**於 `claude/biome-with-arrival` `2d49d982`（D 堆疊加上 E 堆疊）：四個生態關卡改用抵達點的選擇，不再固定出生在地圖中心。

---

## 6. Recipe 格式（NKTR v2）

### 6.1 原則

- v1 的欄位全部保留，位置不變。v2 在 placements 之前插入 ground program。
- `biome = 0`：沿用 v1 的手繪地面（`ground_map` 和 `ground_orientation`）。這時沒有 ground program，行為和 v1 完全相同。
- **之後新增生態或模組，不再升 NKTR 的版本**，只新增模組 id。

### 6.2 ground program（`biome != 0` 時）

> **D1 已實作**（`claude/biome-d1-recipe-v2` `6a06690f`）。確切的位元組佈局以 `game_server/src/terrain/terrain_recipe.h` 的註解為準：下表的欄位之外還有對齊用的保留位元組，結構區塊的表頭是 `u8 id, u8 version, u16 length`。

| 欄位 | 型別 | 說明 |
|---|---|---|
| `biome` | u16 | 生態 id（0 = 手繪地面） |
| `framework_version` | u16 | 從 1 開始 |
| `program_hash` | u64 | §5.4 |
| `ground_seed` | i32 | 地面亂數的種子，跟 stamp layout 的 `seed` 分開。兩層重試換地面時就是換它 |
| `base_level` | u8 | 基準 level |
| `zoning_kind` | u8 | 0 = 分界線，1 = Voronoi |
| `feature_count` | u8 | 1–3 |
| 保留 | u8 | 0 |
| `feature_ids[3]` | u8 × 3 | 依區域順序 |
| `spawn_feature` | u8 | 區 0 的特徵（有沙原就是沙原）。E4 起不再代表地圖中心的特徵，抵達點見 §5.5 |
| `share_q16[3]` | u16 × 3 | 各區比例，只供紀錄和量測 |
| `blend_mm` | i32 | 交界混合寬度 |
| 分界線 | u8 數量 + 每條 24 B | `cos_q16`、`sin_q16`、`off_mm`、`bend_q16`、`meander_mm`、`meander_wl_mm`；salt 由 `ground_seed` 加線的序號推導 |
| （或）Voronoi | 24 B | `region_mm`、`warp_mm`、站點數，站點由 `ground_seed` 推導 |
| 模組 | u8 數量 + 每個 `u8 id, u8 version, u16 length, payload` | 各模組的參數，見 §11 |
| 結構 | u16 數量 + 每個 `u8 type, u8 version, u16 length, payload` | 岩丘、峽谷等 |

**大小估計：**
- 648 m 的沙漠：表頭和分區約 80 B，三個模組約 120 B，十幾個結構約 300 B，總共約 0.5 KB。
- 1440 m：約 1.5 KB，加上 v1 的 placements 約 1.5 KB。

> **NKTR v3（biome T2，`claude/biome-t2-feature-catalog`）：** 特徵改成 catalog 資料後，模組不能再用固定的特徵 id 找自己的區，所以 ground program 多了 `zone_modules[3]`（每區一個 u32，bit `1 << 模組 id`），標出每一區綁了哪些「依區作用」的模組（台地 3、沙丘 4、岩丘 6、山脊 2）。
> - **只有在綁法跟 v2 的固定表不同時才寫 v3**：v3 = v2 的版本號改成 3，並在 `blend_mm` 後面插入 `u32 zone_modules[3]`（多 12 B）。
> - v2 的固定表（`v2_zone_modules`）：plain 0 → 台地、dunes 1 → 沙丘、rock 2 → 岩丘、ridge 3 → 山脊，其他 id 不綁。讀 v2 時照這張表補上 `zone_modules`。
> - 出貨的沙漠、高地、森林都照固定表綁，所以 recipe 仍然是 v2，位元組不變（沙漠和高地的 golden program / heights hash 都沒動）。新生態用了新的特徵 id 並綁上模組時才會出現 v3，這時 client 必須是同一版 native。
> - 驗證：同一個模組不能綁在兩區、`feature_count` 之外的區不能綁模組、特徵 id 不能超過 126。

### 6.3 驗證

| 檢查 | 時機 | 失敗時 |
|---|---|---|
| `library_hash` | 跟 v1 一樣 | 拒絕 |
| `program_hash` | client 讀到 recipe 時 | 拒絕，並指出不支援的模組 |
| `heights_hash` | client compose 完 | 拒絕 |

---

## 7. Catalog 格式（⚠️ 要重 build package）

scene template 的 `terrain` 底下新增 `biome`。手繪地面的 scene 不變。

```yaml
terrain:
  map_size: {x: 648.0, z: 648.0}
  seed: -1
  biome:
    pick: [{type: desert, weight: 1}, {type: highland, weight: 1}]
  terrace: {level_height: 1.2, black: 12.0, riser_slope_degrees: 28.0, cliff_width: 0.3, cliff_wavelength: 25.0}
  detail: {amplitude: 0.2, wavelength: 12.0}
  stamps: {density: 35000, min: 2, max: 24, min_share: 0.83}   # 每個 stamp 的 m²，依可用面積計算，§8.2
  accept: {...}
  max_retries: 8
  grounds: {max: 4, stamp_retries: 3}              # 兩層重試，§8.1
```

> **D7a 已實作**（`claude/biome-d7a-catalog` `b84b4f89`，疊在 D6c 上）：
> - `biome.pick`、`stamps` 的 `density` / `min` / `max` / `min_share`、`grounds` 的 `max` / `stamp_retries` 都照上面的寫法。
> - 規則：
>   - 有 `biome` 時不能有 `ground_maps` 和 `placements`，terrace 至少 32 層；
>   - `density` 和 `count` / `min_count` 只能擇一；
>   - `require: [{id, count, apart}]` 指定每張地圖一定要有的 stamp（2026-12-14），可以單獨用，也可以再加 `density` 或 `count` 隨機補；放不齊就重抽（`MISSION_INTERACTION_AUTHORING.md`）；
>   - `grounds` 只能跟 `biome` 一起用。
> - 生態和第一張地面的 `ground_seed` 都由 layout 的 `seed` 推導，所以同一個 seed 會得到同一張地圖，cook 出來的和隨機的都一樣。
> - 新的 scene：`8_scene_level_biome_648`，沙漠和高地各半，stamp 的數字是暫定值。
> - 擲骰的參數範圍仍然是內建的，`biome_templates/` 在 D7b 才加。
>
> **D7b 已實作**（`claude/biome-d7b-templates` `e149c192`，疊在 D7a 上）：
> - 根 catalog 新增 `biome_template_dir: biome_templates`，每個生態一個 `<id>_biome_<name>.yaml`。`biome.pick` 的 `type` 是範本的名字。
> - 範本裡有擲骰用到的所有範圍：依地圖邊長的特徵組合和權重、比例、交界、分界線、沙地、沙原台地、山脊、沙丘、岩丘、峽谷。單位：長度用公尺，比例和分數用整數百分比，角度用整數度數。
> - 寫法的規則：
>   - 擲骰時以整數公尺抽的值（間距、波長、寬度、passage）在 catalog 裡也必須是整數；
>   - 百分比換成 Q16 的方式跟擲骰原本一樣：抽的範圍四捨五入，固定值無條件捨去（10%、5%、35% 兩種算法差 1）。
> - 出貨的 `1_biome_desert`、`2_biome_highland` 跟原本內建的數字逐欄相同（測試會檢查），golden hash 不變。
> - 原本的寫法 `{range: [a, b], cap_edge: 0.03}` 改成分開的欄位，例如 `height: [3.0, 25.0]` 加 `height_cap_percent: 3`。

**生態定義**放在新的 catalog 目錄 `biome_templates/`，每個生態一個檔，依 `$id_biome_$name` 的命名規則（例如 `1_biome_desert.yaml`）。內容包括：
- 特徵清單；
- 依地圖大小的組合權重；
- 比例規則；
- 分區方式；
- 各模組參數的 `[min, max]` 範圍；
- 結構的數量規則；
- 每個特徵允許的 stamp 池（§9）。

**範圍的縮放：** 依地圖邊長裁切的參數，在 catalog 裡寫成 `{range: [a, b], cap_edge: 0.03}` 的形式。

### 7.1 特徵和模組是 catalog 資料（biome T2，⚠️ catalog 格式變動）

> 分支 `claude/biome-t2-feature-catalog`（2026-12-03，使用者決定不加 `has_sand` 旗標，改做 T2）。取代原本寫死的 `enum BiomeFeature`、`has_canyon`、`has_forest`，以及擲骰裡寫死的「特徵 → 模組」對應和無條件的沙地。

範本新增兩個鍵：

```yaml
modules: [sand, canyon]          # 全圖作用的模組：sand、canyon；可以是空的（森林沒有沙地）
features:                        # 依出生偏好排序：一組特徵的區 0 是這裡排最前面的那個
  - {id: 0, name: plain, modules: [plain_steps]}
  - {id: 3, name: ridge, modules: [ridge]}
  - {id: 2, name: rock,  modules: [rock]}
```

- **特徵 id 由 catalog 分配**：0–126（127 = `NONE`），整個 catalog 裡「一個名字一個 id」，不同生態的同名特徵必須同 id，載入時檢查。這個 id 就是 client 讀到的 feature byte 的低 7 bit。出貨的 id 不變：plain 0、dunes 1、rock 2、ridge 3（`GAME_SERVER_TERRAIN_FEATURE_*`，測試會對照）。
- `feature_sets` 的 `features` 用名字引用 `features` 裡的特徵。
- **特徵的 `modules`**：綁在這個特徵的區上的模組。可以綁的是依區作用的 `plain_steps`、`dunes`、`rock`、`ridge`（每個模組最多綁一個特徵），以及 `canopy`（森林地面）。特徵也可以不綁任何模組（只有基準 level）。沙丘一律避開岩丘模組所在的區。
- **範本的 `modules`**：全圖作用的 `sand`（除了岩丘本體以外都有起伏）和 `canyon`。`roads` 屬於山脊，有綁山脊時才能寫。
- **參數區塊跟綁法一致**：`sand`、`plain_steps`、`dunes`、`ridge`、`rock`、`canyon`、`forest` 區塊，在有綁對應模組時必須有，沒綁時不能有。
- **取代旗標**：
  - `has_canyon` → 範本的 `modules` 有 `canyon`；
  - `has_forest` → 有特徵綁 `canopy`。這個特徵必須排在 `features` 第一個（區 0，曲線內），而且出現在每一組特徵裡；森林不能有峽谷。
- **擲骰**（`roll_ground_program`）改成一個通用迴圈：依模組 id 的順序（1 沙地、2 山脊、3 台地、4 沙丘、6 岩丘、8 樹冠）抽被綁到的模組的參數。這就是原本寫死的抽法順序，所以同樣的綁法抽出同樣的 program。結構依序是峽谷 → 道路 → 岩丘。
- **出生特徵**：一組特徵裡，在範本 `features` 排最前面的那個（原本是「有 plain 就是 plain，否則第一個」；出貨的清單 plain 排第一，結果相同）。
- **森林去掉沙地**（使用者 2026-12-03）：`3_biome_forest.yaml` 的 `modules: []`，`sand` 區塊刪除。森林的 program 少了模組 1，高度跟著變（森林沒有 golden hash；樹冠「跟著地形」和森林的驗收 / navmesh 測試重新跑過）。
- **新增生態只要資料**：用現有的模組組合新的特徵（例如綁 `plain_steps` 的 `meadow`，id 由 catalog 給）不必改程式碼。新的特徵 id 如果不在 v2 固定表裡又綁了依區作用的模組，recipe 會寫成 NKTR v3（§6.2）。

### 7.2 Unity 端：feature index + 材質表（給使用者，這個分支沒有實作）

feature byte 的意思不變：`低 7 bit = catalog 的特徵 id（0–126），0x7F = NONE，0x80 = 岩丘本體`。id 由 catalog 分配之後，Unity 不能再假設只有 4 種、也不能把 id 寫死成 RGBA 通道。建議：

1. **mesh**：每個頂點帶特徵 id 本身（例如 `uv2.x = id`，或交界處帶兩個 id 加一個權重），不再寫 one-hot 頂點顏色。`uv1.x` 的岩丘 bit 照舊。
2. **材質表**：以特徵 id 為索引，一筆是「Texture2DArray 的層、tint、tile 大小」（ScriptableObject）。因為 catalog 保證一個名字一個 id，一張全域的表就夠；要讓同名特徵在不同生態長得不一樣時，再加 `(biome, feature id)` 的覆寫。
3. **shader**：依 id 查表、從 Texture2DArray 取層；id 不在表裡或是 `NONE` 時用預設層（現在是當成 plain）。
4. **id 的來源**：出貨的 id 在 `GAME_SERVER_TERRAIN_FEATURE_*`（C#：`GameServerConstants.TerrainFeature*`）。執行時用名字查（`claude/terrain-feature-names`，`GAME_SERVER_CAPABILITY_TERRAIN_FEATURE_NAMES`，ABI 仍是 7）：
   - `GameServer_GetSceneTerrainBiome(kernel, slot, ...)`：slot 的生態範本名字、生態 id 和 `feature_count`；
   - `GameServer_GetSceneTerrainBiomeFeature(kernel, slot, index, ...)`：依範本 `features:` 的順序，每個特徵的 id、名字，以及這張地圖的 program 有沒有用到它（`in_program`）。
   - 名字取自組出這個 slot 的 catalog（client 上就是 server 同步的 bundle），跟 `CopySceneTerrainFeatures` 的 id 一定一致；不經過網路。手繪地面回傳 biome 0、空名字、沒有特徵。
   - catalog 規則：生態和特徵的名字 1–32 bytes（client 以 `char[33]` 讀），一個範本最多 127 個特徵。
   - 所以材質表可以用名字當鍵，id 在執行時解析。

---

## 8. 重試和 stamp 數量

### 8.1 兩層重試（A 已實作）

- **第一層：換地面。** 生態和特徵組合不變，換一個 `ground_seed` 重擲分區、模組參數和結構。
  - 觸發條件：只放地面就檢查不過；或同一張地面試了 `stamp_retries` 次 stamp 擺法都失敗。
- **第二層：換 stamp 擺法。** 地面不變，換 layout 的 `seed`。
- **content_check（`per_map_limits`）** 每次嘗試都檢查，不足時算一次被拒絕的嘗試。
- **fallback recipe** 也要通過同樣的檢查。

### 8.2 stamp 數量依可用面積計算

- 可用面積 = 地圖面積 − no_stamp 的面積 − layout 的 cliff 格子 − layout 的 `center_clear` 保留區。
- stamp 數量 = 可用面積 ÷ `density_m2`（預設 35,000 m²），再夾在 scene template 的 `min`、`max` 之間（2026-11-30 使用者決議，選項 2；0 表示那一側不限）；放不下時退讓到的數量是它乘上 `min_share`（預設 0.83）。
- catalog 的寫法（D7）：`stamps: {density: 35000, min: 2, max: 24}`。數字由使用者在 catalog 裡決定；不設 `density` 的 scene 照舊用 `count` / `min_count`。
- 為什麼要夾：D6c 量到，只用公式時 216 m 只剩 1 個 stamp，1440 m 有 48–56 個（§13.1）。
- **為什麼：** 216 m 的沙漠和高地，放 12 個 stamp 時失敗都是因為可用面積不夠（§10.5、§10.6）。
- **注意：** 可用面積大不代表放得下。216 m 整張沙丘的地圖有 40% 的面積沒被 no_stamp 擋住，但最大只能放約 29 m 的正方形。這是 stamp 尺寸的問題，靠 §9 解決。

---

## 9. stamp 和生態

- 每個 stamp 在 catalog 標註**允許的生態和特徵**，例如「只能放在沙丘帶的平地」。
- layout 依照區域圖過濾候選位置：一個位置所在的特徵，不在該 stamp 的允許清單裡，就跳過。
- **生態專用的 stamp 由使用者製作**（§10.7）：
  - Claude 提供定案的裸地形 OBJ；
  - 第一批是沙漠，在 `biome_previews/desert_stamp_terrain/`。
- 在專用的 stamp 做好之前，該生態先用現有的 stamp 池。放不下的情況（216 m 的沙丘）就照實回報，不改生成規則。

> **D7c 已實作**（`claude/biome-d7c-stamp-tags` `3dbabf5d`，疊在 D7b 上）：
> - stamp 檔的寫法：`biomes: {desert: [plain, dunes], highland: [plain]}`。
> - 規則：
>   - 在生態地圖上，stamp 只能放在它的生態列出的特徵區裡，以 footprint 的中心判斷；
>   - 沒列出的生態，整張地圖都不能放；
>   - 沒有 `biomes` 的 stamp 哪裡都能放（目前出貨的 stamp 都沒有標註）；
>   - 手繪地面的地圖不看標註，手放（`placements`）的 stamp 也不過濾。
> - 標註的生態沒有對應的範本，或特徵名稱不對時，載入會失敗。
> - biome T2 起，特徵名稱依該生態範本的 `features` 換成 catalog 的 id；名稱必須是那個生態有列出的特徵（例如 `desert: [ridge]` 會被拒絕）。
> - 換地面重新擲骰時，區和特徵的對應會跟著每張地面更新。
> - 實測：所有 stamp 都標成不能放在岩丘時，6 張生態地圖放了 56 個 stamp，沒有一個在岩丘區；不標註時 56 個裡有 22 個在岩丘區。
>
> **只用專用 stamp 的生態**（`claude/forest-tagged-stamps`，使用者 2026-12-03 決定）：
> - 生態範本可以寫 `stamps: tagged_only`（預設 `any`，也就是原本的規則）。這樣該生態的地圖只放 `biomes` 有寫到它的 stamp，沒標註的 stamp 不放。
> - layout 只從這些 stamp 裡抽，不會抽到不能放的 stamp 而留下空位。
> - 還沒有任何 stamp 標註這個生態時，地圖上就沒有 stamp，所以也沒有 stamp 帶來的 nest。場景要寫 `stamps: {min: 0}` 才允許這種情況；min 大於 0 時，載入會失敗並說明原因。
> - 森林（`3_biome_forest.yaml`）已經設成 `tagged_only`；場景 12 `level_forest_648` 的 min 改成 0。森林專用的 nest stamp 由使用者製作，做好後再把 min 調回來。
> - 實測：森林 3 張地圖都是 0 個 stamp。只把 fortress_0001 標成 `forest: [plain, rock]` 時，森林放了 32 個，全部是它；沙漠放了 25 個沒標註的 stamp，沒有用到它。

---

## 10. 決定性和效能

### 10.1 決定性

- S1–S4 只用整數運算。
- 每個模組的亂數初始值都經過 hash（§1.4）。
- **golden hash：** Mac、Linux、Windows 對同一組 recipe 必須得到相同的 `heights_hash`。
  - 每個生態至少 3 組 golden recipe：216 m、648 m、1440 m 各一組。
  - Linux 由使用者用 WSL2 docker 跑；Windows 原生環境還沒驗證過。

### 10.2 效能

| 項目 | 原型（單執行緒） | 目標 |
|---|---|---|
| 648 m 生成地面 | 1.3–2.0 s | ≤ 0.5 s |
| 1440 m 生成地面 | 6.5–9.5 s | ≤ 2 s，8 執行緒 |

**怎麼達成：**
- S1–S3 以 128 m 的 tile 切開，每個 tile 加上所有參與模組中最大的 `halo_mm`。
- 逐點的 noise（分界線蜿蜒、沙原起伏、兩層沙丘）是最主要的成本。
- 分區可以先在 1.2 m 的格上算，再內插到 0.3 m。這要先驗證不會影響 `heights_hash` 的穩定性。

D 開始時，要先在原型裡拆解各部分的耗時，確定瓶頸再定案。原型目前沒有拆解。

---

## 11. 第一批模組

> **D5 實作時的調整**（`claude/biome-d5a-sand` `8ee81657` 起）：
> - **「沙地基底起伏」獨立成一個模組（id 1）。** 原型的沙原起伏其實鋪在整張地圖上（沙丘區、岩丘區底下也有），不只沙原區。
> - **模組 id 依原型的執行順序重新編號：** 1 沙地基底（疊加層）、2 山脊（level）、3 沙原台地（level）、4 沙丘（疊加層）、5 峽谷（結構）、6 岩丘（結構）。
> - **特徵 id：** 沙原 0、沙丘 1、岩丘 2、山脊 3。
> - **D5 拆成四段：**
>   - D5a 沙地三模組 ✅；
>   - D5b 岩丘 ✅（`claude/biome-d5b-rock` `876e862a`）：每座岩丘是一個結構區塊（中心、長軸方向、長短半軸、高度），整張地圖共用的參數（passage、層數、頂部比例）放在模組參數區塊。修剪規則只看岩丘區的邊界和地圖邊緣；原型也會避開峽谷，正式版改由 server 擲骰時保證；
>   - D5c 山脊和峽谷 ✅（`claude/biome-d5c-highland` `ece472ac`）：
>     - 山脊的坡度限制器在 tile 外加 (層數+1)×每層距離 的窗格裡執行，跟原型整張地圖的結果逐點相同；
>     - 峽谷是 40 B 的結構區塊，緩坡長度和頂層由 server 擲骰時依當地地面算好（D6），模組只負責畫出來。
>     - 內建模組六個都到齊了；
>   - D5d golden hash 和端到端量測：併進 D6a ✅（需要擲骰才能產生完整的地圖）。
>
> 下表是原始的規劃，保留作參考。

| id | 模組 | 階段 | 輸出 | 主要參數（細節見沙漠計畫 §4 和 §10） |
|---|---|---|---|---|
| 1 | 沙原 | S3b + S3d | 台地 level、cliff 比例（單向落差）、起伏疊加層 | 起伏幅度和波長、台地層數和波長、cliff 比例 |
| 2 | 沙丘帶 | S3d | 疊加層、no_stamp | 間距、高度、高度差異、迎風坡和背風坡的 tan、稜線銳利度、連續性、扭曲、次級沙丘、平地比例 |
| 3 | 岩丘 | S3c（結構） | level、cliff = 100%、blocked、no_stamp | 每座：位置、角度、長短軸、高度、層數、頂部比例 |
| 4 | 山脊 | S3b | level（經過坡度限制器）、cliff 比例 | 波長、層數、每層最小水平距離 |
| 5 | 峽谷 | S3c（結構） | level（谷底和緩坡）、cliff（兩條長邊）、riser_free（緩坡） | 每條：位置、角度、長度、寬度（3.5–5 m，窄於巨人的 6 m 膠囊）、深度、彎曲、兩端緩坡的頂層 |

**生態對模組的組合：**
- 沙漠：{1, 2, 3}
- 高地：{1, 4, 3}，加上結構 5

---

## 12. 決議（2026-11-30，使用者全部依建議接受）

| # | 問題 | 決議 |
|---|---|---|
| C1 | 結構（岩丘、峽谷）在 server 擲出並寫進 recipe，client 不重新搜尋 | ✅ 同意（§5.3） |
| C2 | 一個 scene template 可以列多個生態讓 server 抽選，還是一個 scene 一個生態 | ✅ 可以抽選（`biome.pick`） |
| C3 | Voronoi 分區保留成選項，還是刪除 | ✅ 保留，目前沒有生態使用 |
| C4 | client 生成地面的時間目標（§10.2） | ✅ 1440 m ≤ 2 s（8 執行緒） |
| C5 | 216 m 的地圖要不要放峽谷 | ✅ 216 m 不放。註：這題是在寬口峽谷時提出的；改成窄溝之後，原型在 216 m 已經放得下（20 張裡 11 張，沙漠計畫 §10.8），但決議仍是 216 m 不放 |
| C6 | 每個 stamp 標註允許的生態和特徵（§9） | ✅ 同意 |
| C7 | 生態定義放在新目錄 `biome_templates/` | ✅ 同意 |
| Q8 | 玩家站在岩頂時 AI 的反應（沙漠計畫 Q8） | 要在遊戲裡實際跑，不在這份規格的範圍 |

---

## 13. D 的實作順序

> **merge 注意：** A（兩層重試，`claude/terrain-two-tier-retry`）不在 D 的分支堆疊上，兩邊都改了 `generate_terrain`。D4 依 main 的版本加上欄位，merge 時要手動合併：A 的換地面迴圈裡，每張地面也要各自建一次欄位。

| 步驟 | 內容 | 驗證 | 影響範圍 |
|---|---|---|---|
| D1 ✅ | 讀寫 NKTR v2：ground program 的容器和 `program_hash`；`biome = 0` 的行為不變。`claude/biome-d1-recipe-v2` `6a06690f` | 既有地形測試全綠；v1 和 v2 往返讀寫 | recipe 格式 |
| D2 ✅ | 框架骨架：`Fields`、`Module` 介面、登錄、hash 化的亂數、tile 加 halo 的排程。`claude/biome-d2-framework` `64591668`，疊在 D1 上 | 單元測試：任何 tile 大小和執行緒數的結果都相同 | 只在 game_server |
| D3 ✅ | 分區（分界線，加上 Voronoi 選項）和特徵權重。`claude/biome-d3-zoning` `3a5abcc3`，疊在 D2 上 | 分界線分區和距離跟原型逐點相同；任何 tile 切法結果都相同 | — |
| D4 ✅ | compose 的掛點：逐點 cliff、terrace 最後加疊加層、`riser_free`；navmesh 排除 blocked；layout 讀 no_stamp 和依區過濾（`stamp_allowed`）。`claude/biome-d4-hooks` `803b3423`，疊在 D3 上 | 既有地形的 `heights_hash` 不變；掛點測試；server 生成和 client compose 的 hash 一致 | compose、navmesh、layout |
| D5 ✅ | 沙漠和高地的模組（D5a–D5c，見 §11） | 跟原型一致（疊加層 ±1 mm）；Linux、Windows 的 golden hash 由使用者確認 | — |
| D6a ✅ | server 擲骰（S0）和 golden hash：沙漠、高地 × 216 / 648 / 1440 m。`claude/biome-d6-roll` `ca5c0353`，疊在 D5c 上；E4（`d3785de4`）接在它後面 | 尺寸規則、同 seed 同位元組、各區比例、結構在區內；648 m 生成後 client compose 的 hash 一致 | — |
| D6b ✅ | 依可用面積算 stamp 數量（`usable_stamp_area_m2`、`stamp_density_m2`）；兩層重試（A cherry-pick，欄位每張地面建一次）；`biome_ground_source` 換地面時重新擲骰。`claude/biome-d6b-generate` `6755ddbd`，疊在 E4 上 | 216 m 沙漠、648 m 高地生成後 client compose 的 hash 一致 | — |
| D6c ✅ | 失敗分類量測，跟原型比較（§13.1）。`biome_ground_measure`，`claude/biome-d6c-measure` `ca52661d` | — | — |
| D7a ✅ | catalog：scene template 的 `terrain.biome`、依面積的 `stamps`、`grounds`，接到 server 的生成；新 scene 8。`claude/biome-d7a-catalog` `b84b4f89` | scene 8 的 8 個 seed：沙漠和高地都出現，stamp 數在 [2, 24]，client 從 recipe compose 的 hash 一致；九種錯誤寫法都會被拒絕。⚠️ 要重 build package，由使用者處理 | catalog 格式 |
| D7b ✅ | `biome_templates/`：各模組參數的範圍、尺寸規則、組合權重改由 catalog 提供（取代擲骰的內建值）。`claude/biome-d7b-templates` `e149c192` | golden hash 不變；出貨範本和內建值逐欄相同；改過的範圍會生效；六種錯誤範本會被拒絕。⚠️ 要重 build package | catalog 格式 |
| D7c ✅ | stamp 標註允許的生態和特徵（§9），layout 依區域過濾。`claude/biome-d7c-stamp-tags` `3dbabf5d` | 標成不能放在岩丘：56 個 stamp 都不在岩丘區（對照組 22/56 在岩丘區）；錯誤標註會被拒絕。⚠️ 要重 build package | catalog 格式 |
| D8 | C# mirror（如果 client 端需要讀生態欄位），放在 `claude/*-csharp` | — | C# |

### 12.1 高密度岩丘（2026-11-30，使用者決議：目標是高密度岩丘）

- **`rock.spacing`**：岩丘網格的間距可以單獨設定，每張地圖抽一次。不設時照舊是 2 × 最大半徑 + passage。
- **沙漠範本的預設值改成高密度**：`spacing [20, 30]`、半徑 7–18 m、passage `[6, 12]`。648 m 沙漠 40 個 seed 的岩丘總數從 181 座變成 2585 座，約 14 倍。**高地後來也改成同樣的高密度**（`claude/biome-level-scenes` `3f44d012`）：原本少而大的岩丘大多被 stamp 挖掉（1440 m seed 2 的 26 座挖掉 18 座）。改成高密度後，高地 648 m 40 個 seed、1440 m 5 個 seed 都是 0 次失敗。
- **先放 stamp 再挖岩丘**（`GenerateRequest::carve_outcrops_for_stamps`，預設開啟）：
  - layout 先在拿掉岩丘的地面上擺 stamp；
  - 跟 stamp 佔地（footprint + ring，再加 3 m）重疊的岩丘從 program 裡移除；
  - 用剩下的岩丘重建地面，跑 navmesh 驗收。
  - recipe 和 client 不變，只是少了幾個岩丘區塊。stamp 數量仍然依「有岩丘的地面」計算。
  - 這是 (a) 先預留空地、(b) 失敗時壓平這兩種做法的折衷，由使用者選定。
- **實測（各 40 個 seed）**：高密度時，挖與不挖都是 0 次失敗。岩丘區的 stamp 從 6 個變成 137 個，挖掉約 13% 的岩丘。生成時間 648 m 多約 0.1 s，1440 m 多約 0.7 s。
- **注意**：passage 6 m 等於巨人膠囊的直徑，巨人大多穿不過岩丘之間；玩家和一般敵人沒問題。
- **分支**：`claude/biome-rock-spacing`（`ca0dd9db` spacing、`eedc3978` 挖岩丘、`1883bc87` 沙漠預設），疊在 D7c 上。golden hash 只有 1440 m 沙漠改變（29 座變成 504 座）。

### 13.1 D6c 量測（2026-11-30）

正式版的擲骰經過 `level_random_648` 的 layout、accept 規則、stamp library 和 `per_map_limits`（6 號已於 2026-12-03 退役；同樣的 layout 和 accept 現在在 `level_desert_648`，重跑時把 scene 參數換成它），地圖縮放到指定尺寸、terrace 32 層。20 個 seed，1440 m 是 5 個。原型的數字是沙漠計畫 §10.8 的最後一版。

| 地圖 | 沙漠：原型 → 正式版 | 高地：原型 → 正式版 | 高地 + 兩層重試（4 張地面）：原型 → 正式版 |
|---|---|---|---|
| 216 m，2 個 stamp | 2/20 → **1/20** 失敗 | 0/20 → 0/20 | — |
| 648 m，12 個（最少 10） | 0/20 → 0/20 | 1/20 → **0/20** | 0/20 → 0/20 |
| 1440 m，12 個（最少 10） | 0/5 → 0/5 | 1/5 → **0/5** | 0/5 → 0/5 |

依可用面積決定 stamp 數量（每個 35,000 m²，下限 0.83 倍），加上兩層重試（4 張地面）：

| 地圖 | 沙漠 | 高地 |
|---|---|---|
| 216 m | 0/20 失敗，平均 1 個 stamp；2 張靠換地面才通過 | 0/20，平均 1 個；1 張換地面 |
| 648 m | 0/20，平均 9.3 個 | 0/20，平均 10.8 個 |
| 1440 m | 0/5，平均 48 個 | 0/5，平均 56 個 |

- **失敗的分類：** 沙漠 216 m 唯一的失敗（seed 5）是整張沙丘的地圖，8 次嘗試都放不下 2 個 stamp，跟原型 §10.5 的情況相同。在依面積的模式裡，同一個 seed 換到第 2 張地面就通過了。其他被拒絕的嘗試幾乎都是 stamp 放不下，另有少數是走不到的面積（每組 1 次）。
- **高地沒有再出現峽谷的死角。** 648 m 的 20 張都放了 1 條峽谷，1440 m 的 5 張都放了 2 條。正式版的擲骰亂數和原型不同，是不同的樣本，所以 1/20 → 0/20 不足以證明問題已經消失；兩層重試仍然保留。
- **可用面積只代表大小，不代表放得下。** 整張沙丘的 216 m 地圖可用面積平均 38,751 m²，但仍可能放不下 stamp（§8.2 的注意事項）。
- **時間（server，單一流程）：** 648 m 每個 seed 0.7–0.9 s，1440 m 3.6–4.4 s。依面積的模式在 1440 m 放 48–56 個 stamp，比固定 12 個多約 0.5 s。
- **已決定（2026-11-30）：** 預設密度下，216 m 只會放 1 個 stamp，1440 m 會放到 48–56 個，所以數量要夾在 scene template 的上下限之間（§8.2）。機制在 `claude/biome-d6c-measure` `aa8de4fb`，catalog 鍵隨 D7 加入。

**ABI 和 schema：**
- D1–D6 改的是 recipe 的位元組格式，不是 kernel ABI，也不是 snapshot schema。
- 但 client 和 server 必須用同一版 game_server native，因為 client 要能讀 v2 的 recipe 並且有相同的模組。
- D7 改了 catalog 格式，所以 `bundle.bytes` 要重新產生。
