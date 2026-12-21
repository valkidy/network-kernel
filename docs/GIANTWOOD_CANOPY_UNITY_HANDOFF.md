# 巨木樹海：交接 Unity（K8）

kernel 端 K0–K8 已完成（2026-12-03）。這份文件說明 Unity 要接哪些東西、哪些步驟由使用者處理。

- 規格：`docs/GIANTWOOD_CANOPY_PLAN.md` §19。
- 實作計畫：`docs/GIANTWOOD_CANOPY_IMPL_PLAN.md`（在 `claude/giantwood-canopy-plan` 分支上）。

---

## 1. 分支（每個都疊在前一個上面）

| 階段 | 分支 | commit | 內容 |
|---|---|---|---|
| K1 | `claude/giantwood-k1-static-mesh` | 114ef21b | static scene 可以放 mesh 和圓柱 |
| K2 | `claude/giantwood-k2-enclosed-zoning` | 4e987f32 | zoning_kind 2（封閉曲線） |
| K3 | `claude/giantwood-k3-canopy-module` | cefc1610 | 模組 8：server 生成樹海，寫進 recipe |
| K4 | `claude/giantwood-k4-canopy-geometry` | afe0a7b4 | 用整數 mm 從 recipe 做出幾何，並檢查 hash |
| K5 | `claude/giantwood-k5-canopy-navmesh` | 9b2b3149 | 兩份 navmesh 都包含樹海 |
| K6 | `claude/giantwood-k6-accept-check` | de932d68 | 檢查每個節點走得到；走不到的上層 2 整塊拿掉 |
| K7 | `claude/giantwood-k7-forest-biome` | d9d0a3fc | 生態 3 forest、關卡 12 `level_forest_648` |
| K8 | `claude/giantwood-k8-canopy-api` | 25f3f6b3 | 給 Unity 的查詢 API（這份文件在同一個分支） |
| bench | `claude/giantwood-k7b-benches` | 45f7e293 | 兩項 bench（疊在 K8 上） |

**合併的起點：**分支從 main `62a9c847` 開出來，合併時要注意兩件事：

- main 後來已經拿掉 random 關卡 4–7（`cc56aa3b`）。所以 `scene_template_catalog_test`（template 數 16、關卡 1–12）和 `scene_flow_startup_test`（關卡數 12）寫死的數字要依 main 重新算。
- 關卡 id 12 在 main 上還沒有人用。

---

## 2. 對 client / server 的影響

| 項目 | 會不會變 | 說明 |
|---|---|---|
| kernel ABI | 不變 | |
| game server ABI | 不變（仍是 6） | 新增 `GAME_SERVER_CAPABILITY_TERRAIN_CANOPY` 0x800，和三個 export |
| snapshot schema | 不變 | |
| recipe 格式 | **會** | 新增 zoning kind 2（K2）和模組 8 的 structure blocks（K3）。client 和 server 必須用同一版 native |
| catalog 格式 | **會** | 生態 template 多了 `forest` key，也多了生態 3 和關卡 12。舊的 package 讀新的 catalog 會出現 `unknown field` |
| `bundle.bytes` | **要更新** | catalog 變了。關卡 12 是 seed -1，開啟時才生成，不需要 cook 好的 recipe |
| package | **要重 build** | dylib / dll 要有新的 export；C# mirror 見第 4 節 |

**不需要 C# 版的幾何：**client 的地形和樹海都是在 native 程式裡從 recipe 做出來的。package 的 C# 只是 API 的薄包裝，沒有 recipe parser，也沒有幾何的移植。

---

## 3. 新的 API（`game_server_api.h`）

每個 slot 各自查詢，和現有的地形查詢一樣。樹海是 client 從 recipe 重建的，和 kernel 拿來做碰撞的是同一份幾何，不會多傳任何資料。

```c
bool GameServer_GetSceneTerrainCanopyInfo(KernelHandle*, uint32_t slot, GameServerTerrainCanopyInfo* out_info);
bool GameServer_CopySceneTerrainCanopyMesh(KernelHandle*, uint32_t slot,
    float* out_positions, uint32_t position_capacity,   /* 3 * vertex_count */
    uint32_t* out_indices, uint32_t index_capacity);     /* 3 * triangle_count */
uint32_t GameServer_CopySceneTerrainCanopyTrunks(KernelHandle*, uint32_t slot,
    GameServerTerrainCanopyTrunk* out_trunks, uint32_t capacity);  /* 回傳總數；out 為 null 時只計數 */
```

**行為：**

- 在 slot 上第一次查詢時，才從 recipe 建出樹海。
- 沒有樹海的關卡：Info 回傳 true，但 `has_canopy` 是 0、所有數量都是 0；Trunks 回傳 0。
- Mesh 的 buffer 不夠大時回傳 false，什麼都不寫。
- 座標是世界座標，單位公尺，已經加上 slot 的 offset，軸向和 kernel 一樣。
- 三角形的正面和 `GameServerStaticSceneMeshInfo` 相同：`cross(b - a, c - a)` 朝外，走得上去的面朝上。
- 這份 mesh 包含道路、連結、地面坡道、圓盤、小平台、環形平台和螺旋坡道，都是封閉的實體：上面是平的，下面是圓的（道路、環和螺旋是寬 8 m、深 4 m 的半圓柱，圓盤和小平台是半橢球；2026-12-21 以前是 1 m 厚的板子）。樹幹不在 mesh 裡，用 trunk 記錄另外取得。

### 結構（C 的 layout；C# 用 `StructLayout(Sequential)`，沒有 padding）

```c
typedef struct GameServerTerrainCanopyInfo {   /* 36 bytes */
    uint32_t struct_size;
    uint8_t  has_canopy;
    uint8_t  layer1_only;     /* 1: 這張圖沒有上層 2 */
    uint16_t reserved0;
    uint32_t vertex_count;
    uint32_t triangle_count;
    uint32_t trunk_count;
    float    layer1_height;   /* 平滑地面以上幾公尺（catalog 參數） */
    float    layer2_height;
    float    road_width;
    float    deck_thickness;  /* 道路底面最深處在路面下幾公尺（4.0；以前的板子是 1.0） */
} GameServerTerrainCanopyInfo;

typedef struct GameServerTerrainCanopyTrunk {  /* 40 bytes */
    uint32_t struct_size;
    float    x, z;            /* 世界座標，已加上 slot offset */
    float    radius;          /* 樹幹圓柱 */
    float    bottom_y;        /* 地面以下 3 m */
    float    top_y;           /* 最高層 + 30 m */
    float    ground_y;        /* 樹幹中心的實際地面 */
    float    flare_radius;    /* 根部外擴（1.35r）；入口螺旋為 0 */
    float    flare_top_y;     /* 地面 + 6 m */
    uint8_t  kind;            /* GAME_SERVER_CANOPY_TRUNK_* */
    uint8_t  reserved0[3];
} GameServerTerrainCanopyTrunk;
```

常數：

- `GAME_SERVER_TERRAIN_BIOME_FOREST = 3`
- `GAME_SERVER_CANOPY_TRUNK_LAYER_SPIRAL = 0`
- `GAME_SERVER_CANOPY_TRUNK_ENTRANCE = 1`
- `GAME_SERVER_CANOPY_TRUNK_SUPPORT = 2`
- `GAME_SERVER_CANOPY_TRUNK_DISC = 3`
- `GAME_SERVER_CANOPY_TRUNK_DENSITY = 4`

`kind` 的意思：

| kind | 意思 |
|---|---|
| `LAYER_SPIRAL` | 樹幹周圍有螺旋坡道，連接上層 1 和上層 2 |
| `ENTRANCE` | 從地面上到上層 1 的入口螺旋，沒有根部外擴 |
| `SUPPORT` | 撐在道路底下 |
| `DISC` | 撐在圓盤平台底下 |
| `DENSITY` | 填滿森林用的樹 |

---

## 4. C# mirror（使用者合併 native 之後再做）

照 terrain features 的做法（`claude/terrain-feature-api-csharp`）：

- 從已經包含 K8 native 的 `feat-unity-plugin` 開一個 `claude/giantwood-canopy-api-csharp` 分支。
- 只放 C#，不要和 native 混在同一個 commit。

要加的東西：

1. `GameServerConstants`：
   - `CapabilityTerrainCanopy = 0x800`
   - `TerrainBiomeForest = 3`
   - `CanopyTrunk*` 五個常數
2. 兩個結構，照上面的 layout，加上 `StructSize` 常數（36 和 40）。
3. `GameServerNative` 的三個 `DllImport`。
4. 包裝函式，例如 `GameServerSceneTable` 底下的：
   - `TryGetTerrainCanopyInfo(kernel, slot, out info)`
   - `CopyTerrainCanopyMesh(kernel, slot, float[] positions, uint[] indices)`
   - `CopyTerrainCanopyTrunks(kernel, slot)`：先用 null 取得數量，再複製
5. 兩個 ABI smoke runner 都要求 0x800 這個 bit，所以 dylib / dll 重新 build 之前會失敗。

---

## 5. Unity 端呈現（使用者）

**道路和平台：**

- 把 `CopySceneTerrainCanopyMesh` 的結果直接做成一個 Mesh（16k 頂點以上要用 32 位元 index）。
- 先用一個材質畫出來，就能走、能看。
- 橋的外觀（欄杆、木板、藤蔓）可以之後再沿著 mesh 加。目前 API 只給三角形，沒有道路曲線。如果之後要沿著曲線擺東西，再加一個「道路中心線」的 export（同樣用 capability bit，不 bump ABI）。

**樹：**

- 每筆 trunk 放一個樹模組 prefab：
  - 位置 `(x, ground_y, z)`；
  - 半徑 `radius`；
  - 高度到 `top_y`。
- 根部外擴的半徑是 `flare_radius`，高度到 `flare_top_y`。
- 依 `kind` 選不同的模型。例如 `LAYER_SPIRAL` / `ENTRANCE` 是有螺旋的大樹，`DENSITY` 是普通的樹。
- 碰撞已經由 kernel 處理（樹幹是 Jolt 圓柱），Unity 不需要再加 collider。

**地面材質：**

- `GameServer_CopySceneTerrainFeatures` 在森林裡回傳 PLAIN，外面是 ROCK。
- biome 是 3，可以據此換成森林地面的材質。

**測試：**用關卡 12 `level_forest_648`，在營地的 level terminal 選它。

---

## 6. 還沒做 / 已知問題

- **樹避開 stamp（`claude/giantwood-trees-clear-stamps`）：**樹幹和根部外擴、螺旋坡道、地面坡道離地 10 m 以內的部分，都不會進入 stamp 的範圍（stamp 本身加過渡斜坡帶，再加 2 m）。道路和平台可以從 stamp 上空 10 m 以上經過，所以上層 2 保得住。森林的巢穴之後改用專用的新 stamp（使用者製作）。

- **bench（`claude/giantwood-k7b-benches`）：**
  - `terrain_generate_bench --forest`：server 準備 1.6–1.7 秒（包含樹海 150–200 ms 和兩份 navmesh），client 0.32–0.36 秒。
  - `agent_cpu_bench --canopy`：546 個 agent，整個 tick 佔 33 ms 的 3–8%。
  - agent 在地面時，樹海不增加成本。agent 在樹上時，比在裸地面還便宜。
- **guard 生成在樹幹裡會一直卡著走：**guard 的 anchor 就是生成點。生成點如果落在樹幹或根部外擴的範圍裡，Jolt 會把它推出圓柱，之後它每個 tick 都往 anchor 走，一直頂著樹幹。bench 裡有 8% 的 agent 這樣，所以 bench 現在會把地面上的位置推到樹幹外面。遊戲裡的 spawner（巢穴、巡邏）會不會也把 agent 放進樹幹，還沒有查。
- **大地形起伏時上層 1 可能走不到：**起伏 ±30–40 m 時，偶爾有上層 1 的節點走不到（K6 D2 量測，16 張圖中 2 張）。accept 檢查會把這種圖退回、重試，所以不會出貨。原因沒有查。生態 3 的地面很平緩，目前碰不到。
- **寬體單位：**半徑 3 m 的寬體單位現在走得到樹海的每個節點，因為螺旋和環形平台從 6 m 加寬到 8 m（`kCanopyRingOverlapMm`，2026-12-21）。以前 6 m 的螺旋被 navmesh 侵蝕掉，寬體單位只能從地面坡道上去。巨人要不要上樹是設計問題（§19.5）。
- **底面淨空：**道路底面中間現在離地最少約 18 m（板子時約 21 m），圓盤底下約 16 m。21 m 高的巨人在樹海下面走時，頭可能會碰到底面。
- **上坡長度（2026-12-22）：**三個森林生態的入口螺旋和地面坡道都用 50% 坡度（`spiral_grade_percent`、`ramp_grade_percent`）。216 m 的圖（場景 13、14）：地面坡道約 57 m，螺旋約 49 m、0.6 圈；648 m 的場景 12 起伏大，約 78 m 和 75 m。兩層之間的連結維持 20%（`link_grade_percent`）。從地面上去的螺旋不再強制至少一圈（層間螺旋仍是），地面坡道整段坡度均勻。到 70% 時半徑 3 m 的單位會走不上螺旋。
- **第二層的螺旋偶爾走不通：**648 m 的圖上，上層的路有時會蓋在層間螺旋快到頂的那段上方，淨空不足。節點都還有別的路可到，accept 不會退回。
- **地面坡道兩側沒有碰撞，掉落規則 E 也還沒定**（實作計畫第 0 節，之後另開單）。
