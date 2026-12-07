# Digger — Claude Code Context

## Project Overview

**Digger** is a UE5.2 editor plugin and runtime system for real-time landscape sculpting using a sparse voxel grid + Marching Cubes mesh fused seamlessly with UE's `ALandscapeProxy`. It ships as two UE modules:

| Module | Type | Key files |
|--------|------|-----------|
| `Digger` | Runtime | `DiggerManager`, `VoxelChunk`, `MarchingCubes`, `SparseVoxelGrid`, `VoxelBrushShape`, `DynamicHole`, `IslandActor`, `DynamicLightActor` |
| `DiggerEditor` | Editor-only | `DiggerEdMode`, `DiggerEdModeToolkit`, `DiggerEditorSettings` |

All output files live in `Plugins/Digger/Source/`.

---

## Core Architecture

### SDF Convention
- **Positive SDF = AIR** (above landscape surface or inside a dug cavity)
- **Negative SDF = SOLID** (below landscape surface or inside added material)
- Zero crossing = isosurface (the visible mesh)
- Implicit baseline: `SDF = (worldZ - landscapeHeight) / voxelSize` for unset voxels
- A `kSubSurfaceBias = 0.35f` voxel-unit negative offset is applied near the surface to keep the implicit isosurface just below the landscape mesh (prevents poke-through)

### Grid / Chunk Sizes
```
ChunkSize    = 32   (voxel grid squares per chunk axis, UPROPERTY on ADiggerManager)
Subdivisions = 4    (subdivisions per TerrainGridSize unit)
TerrainGridSize = 100 cm  (1 UU = 1 cm in UE)
LocalVoxelSize  = TerrainGridSize / Subdivisions = 25 cm
N = ChunkSize * Subdivisions = 128 voxels per chunk axis
Pad = 2  (neighbour overlap for seam-correct MC stencil)
```
`FVoxelConversion` (static helper) centralises all world↔chunk↔voxel coordinate conversions.

### Mesh Pipeline per Chunk
```
ApplyBrushStroke()          — game thread, writes SDF deltas to SparseVoxelGrid
  → MarkDirtyWithBounds()   — adds chunk to DirtyChunkCoords + CollisionDirtyCoords
    → ProcessDirtyChunks()  — called every Tick (60 fps), mesh-only pass
      → UpdateIfDirty()
        → GenerateMesh()    — async: dispatches MC to AnyBackgroundThread
          → UpdateMeshFromData()  — game thread callback, calls CreateMeshSection
    → ProcessDirtyChunksLoop()  — 0.1s timer, mesh + idle collision cook
      → RebuildCollisionIfNeeded(bIdleFullRebuild=true)
```

### Section Indices
- Each `UVoxelChunk` gets a unique `SectionIndex` from `GDiggerGlobalChunkID` (file-scope static in `VoxelChunk.cpp`)
- Collision-only section = `SectionIndex + 10000` (invisible, physics-only)
- `UVoxelChunk::ResetGlobalChunkID()` resets to 0 — called inside `ClearAllVoxelData()` only

### VoxelAABB Rules (GenerateMesh)
Three rules determine how much of a chunk the MC loop processes:

- **Rule A** (chunk has own authored voxels): tight AABB around **air voxels only** (SDF > 0). Solid voxels are excluded to prevent AABB depth from growing with accumulated history. Expanded `Pad` voxels in XY, ±1 voxel in Z.
- **Rule B** (seam-helper, no own voxels): thin face-slab of `Pad` voxels on each face touching a neighbour with data.
- **Rule C** (`bBakeFullChunkVolume = true`): invalid `FBox` sentinel = full chunk, used for baking.

---

## Key Classes

### `ADiggerManager` (Runtime, `DiggerManager.h/.cpp`)
The central actor. Owns:
- `ProceduralMeshComponent* ProceduralMesh` — all chunk sections rendered here
- `TMap<FIntVector, UVoxelChunk*> ChunkMap` — all loaded chunks
- `TSet<FIntVector> DirtyChunkCoords` — O(dirty) mesh rebuild set
- `TSet<FIntVector> CollisionDirtyCoords` — O(dirty) collision cook set
- `TArray<FIntVector> PendingChunksToLoad / PendingMeshBuild / PendingCollisionBuild` — 3-phase streaming queues
- `FOnLoadProgressUpdated OnLoadProgressUpdated` — **public** multicast delegate; broadcasts `(float Pct 0..1/-1=cancel, int32 ChunkCount)` during streaming. Listened to by `DiggerEdMode` which owns the Slate notification (Slate is not linked to the runtime module).

**Important lifecycle:**
- `BeginPlay` → `ClearAllVoxelData()` + `LoadAllChunks("Default")` (PIE always starts clean from disk)
- `EndPlay(EndPlayInEditor)` → does NOT clear; rebuilds mesh for all live chunks 0.3s deferred
- `EndPlay(Destroyed/LevelTransition)` → `ClearAllVoxelData()`
- `PostRegisterAllComponents` + `PostEditMove` → `EditorDeferredInit()` (guarded by `bEditorInitDone`)
- `EditorDeferredInit()` → 0.5s deferred `LoadAllChunks("Default")` + `SpawnOrUpdateBedrockFloor()`
- `OnPreSaveWorld` (Ctrl+S) → `SaveAllChunks()` — bound via `AddWeakLambda` in `PostRegisterAllComponents`

### `UVoxelChunk` (Runtime, `VoxelChunk.h/.cpp`)
`UObject` (not `AActor`) — no engine Tick. Manually ticked by `ADiggerManager::ProcessDirtyChunks`.
- `USparseVoxelGrid* SparseVoxelGrid`
- `UMarchingCubes* MarchingCubesGenerator`
- `TArray<TWeakObjectPtr<ADynamicHole>> SpawnedHoleInstances`
- `TArray<FSpawnedHoleData> HoleDataArray` — serialised to binary save file
- `int32 SectionIndex` — assigned at construction from `GDiggerGlobalChunkID`
- Constructor branches on `HasAnyFlags(RF_ClassDefaultObject)`: CDO uses `CreateDefaultSubobject`, runtime uses `NewObject`

### `UMarchingCubes` (Runtime, `MarchingCubes.h/.cpp`)
- `CacheHeightMap()` — synchronous landscape height sampling (call before async dispatch)
- `IsHeightCacheValid()` — checks if cache is stale
- `GenerateMeshFromGrid()` — takes `FBox BoundsHint` (VoxelAABB) to restrict the MC loop
- Step 1 fills density grid from landscape baseline + voxel overlay
- Step 1c does Laplacian smoothing on the density grid before marching

### `FDiggerEdMode` (Editor, `DiggerEdMode.h/.cpp`)
- `GetMouseWorldHit()` — the main raycast. Uses `SmartTrace` first, falls back to landscape.
  - **Fallback behaviour**: when `bFallbackToLandscapeWhenNoMeshHit = true` (default), always accepts the landscape hit. When suppressed (ray through tunnel into sky), redirects to `GetLandscapeHeightAt(P.XY)` synthetic hit rather than hiding the brush.
- `Tick()` — calls `UpdatePreviewAtCursor()` + continuous paint + scroll momentum
- `bCameraFollowsBrush` — gates `CaptureMouse(true)` in Tick; toggled by **L key**
- `OnDiggerLoadProgress(float, int32)` — handles `OnLoadProgressUpdated` delegate; owns the `TWeakPtr<SNotificationItem> LoadProgressNotification`

### `SmartTrace` (`VoxelBrushShape.cpp`)
**CLOSED CANON — never modify.** Recursive trace through holes. Key behaviour:
- Hits landscape → if inside a hole volume, jumps past landscape by `LandscapeThickness / cos(theta)` where theta = ray angle from down-vector (variable jump, clamped 5–90 cm)
- Hits hole BP actor → ignores and continues
- Hits voxel mesh / other → returns hit
- `bStartInHole` + `bHitInHole` flags control skip logic

---

## Save / Load System

**File format** (binary, per-chunk):
1. Voxel data (`USparseVoxelGrid::SerializeToArchive`)
2. Holes: `[MagicSentinel=-0x444947] [FileVersion] [HoleCount]` then per hole: `Location, Rotation, Scale, ShapeByte, HoleUID`
3. Lights: `[LightCount]` then per light: `FVector, FLinearColor, float intensity`

**Save path**: `FPaths::ProjectSavedDir() / "DiggerChunks" / SaveFileName / ChunkCoords.bin"`

**Save triggers**: `OnPreSaveWorld` (Ctrl+S in editor) → `SaveAllChunks()`

**Load triggers**:
- Editor startup: `EditorDeferredInit()` → 0.5s timer → `LoadAllChunks("Default")`
- PIE start: `BeginPlay()` → 0.5s timer → `LoadAllChunks("Default")`
- After PIE ends: 0.3s timer → `MarkDirty()` on all live chunks (data already in memory)

---

## Bedrock Floor

An invisible `UBoxComponent` (ECC_Visibility, QueryOnly) spawned by `SpawnOrUpdateBedrockFloor()`:
- Z position: `lowestLandscapeZ - BedrockDepthBelowLandscape` (default 800 cm below)
- XY half-extent: `BedrockHalfExtentXY` (default 50,000 cm = 500 m)
- Gives SmartTrace a real blocking hit inside unmeshed tunnels → brush stays visible
- Stored as `AActor* BedrockFloorActor` (Transient, RF_Transient, hidden from outliner)
- Settings: `DiggerManager` Details panel → **Digger | Bedrock**

---

## Editor Settings (`UDiggerEditorSettings`)

Located: **Project Settings → Digger → Editor Preview Settings**

Key settings relevant to brush behaviour:

| Setting | Default | Effect |
|---------|---------|--------|
| `bFallbackToLandscapeWhenNoMeshHit` | `true` | Always snap brush to landscape when no voxel mesh hit. Turn off only for fully pre-baked worlds. |
| `TunnelSuppressionAngleDeg` | `60°` | Only active when fallback=false. Rays flatter than this over air voxels are suppressed. |
| `bCameraFollowsBrush` | `true` | Viewport tracks brush during painting. L key toggles. |
| `BedrockDepthBelowLandscape` | `800 cm` | How far below landscape the bedrock collision sits. |
| `bSmoothBrushLandscapeAware` | `false` | Smooth brush respects landscape height boundary. |
| `bSnapPreviewToGrid` | `true` | Brush preview snaps to landscape surface. |

---

## Toolkit UI (`FDiggerEdModeToolkit`)

**Quick Toggles strip** (always visible, top of panel):
- **Camera [L]** — `bCameraFollowsBrush`, persisted to settings
- **Landscape Fallback** — `bFallbackToLandscapeWhenNoMeshHit`, persisted to settings

**Expandable sections** (in order):
1. Brush Tools (shape, parameters, rotation, offset, custom brush)
2. Environment (worklight, brush preview light)
3. Additional Tools (hole optimisation, debug flags)

Both quick-toggle checkboxes read live from `UDiggerEditorSettings::Get()` and write via `GetMutableDefault<>()->SaveConfig()` on change.

---

## ApplyBrushStroke Performance Notes

`UVoxelChunk::ApplyBrushStroke` runs on the **game thread**. Key optimisations in place:

1. **Steps 2+3 use flat `TArray<float>`** instead of `TMap` — contiguous memory, no per-element hashing. SDFSnapshot indexed by `(X-SnapX0) + SnapSX*(Y-SnapY0) + SnapSX*SnapSY*(Z-SnapZ0)`.
2. **Column heights cached once per (X,Y)** and reused across all Z in that column.
3. **Laplacian: 1 pass** (was 3). MC Step 1c handles additional smoothing at render time.
4. **`Modify()` gated** behind `GIsTransacting` — not called on every stroke tick.
5. **`RoutingPadding = BrushRadius + 1×VoxelSize`** (was +3×) — fewer chunks created per stroke.
6. **`DirtyChunkCoords` iteration uses `TInlineAllocator<8>`** — avoids heap allocation for the common 1-3 chunk case.

---

## Collision System

- Cook only fires **when idle** (`bIsEditorPainting = false`) via `ProcessDirtyChunksLoop` (0.1s timer)
- Cook is **O(dirty)** — only iterates `CollisionDirtyCoords`, not full `ChunkMap`
- `MarkDirtyWithBounds()` and `RequestImmediateCollisionRebuild()` both register into `CollisionDirtyCoords`
- `bNeedsFullCollisionRebuild` flag cleared only after successful idle cook
- Section: `SectionIndex + 10000`, `ECC_Visibility` blocked, `CreateMeshSection(bCreateCollision=true)`

---

## Hole System

- **`ADynamicHole`** — pool-managed actors. Pool size pre-warmed in `EditorDeferredInit` / `BeginPlay`.
- Pool actors are hidden + teleported to `(0, 0, -9,999,999)` when idle.
- `IsInsideHole(FVector)` — used by SmartTrace and fallback suppression.
- `SpawnHoleFromData()` calls `SpawnedHoleInstances.AddUnique()` to register.
- `SaveChunkData()` skips hidden actors and sentinel Z positions.
- `DiggerManager->EnsureHoleShapeLibrary()` must be called before `PrepareShapeData()`.

---

## Known Constraints / Rules

1. **SmartTrace is CLOSED CANON** — `VoxelBrushShape.cpp::SmartTrace` and `RecursiveTraceThroughHoles_Internal` must never be modified without explicit instruction.
2. **`UVoxelChunk` is `UObject`, not `AActor`** — no engine Tick; no `GetWorld()` without going through `DiggerManager`.
3. **`CreateDefaultSubobject` only in CDO constructor** — runtime chunks use `NewObject<>()`. Branch on `HasAnyFlags(RF_ClassDefaultObject)`.
4. **No `FSlateNotificationManager` in the runtime `Digger` module** — Slate is only linked in `DiggerEditor`. Use `OnLoadProgressUpdated` delegate to communicate progress to the editor module.
5. **`ClearAllVoxelData()` resets `GDiggerGlobalChunkID`** — must not be called outside of genuine teardown. `EndPlay(EndPlayInEditor)` does NOT call it.
6. **`bIsEditorPainting`** — must be `true` during continuous strokes and `false` on mouse-up. Guards collision cook and `CaptureMouse`.

---

## File Checklist (all in `Plugins/Digger/Source/`)

### Runtime (`Digger/`)
| File | Status |
|------|--------|
| `VoxelChunk.h/.cpp` | Current — flat array SDF snapshot, air-voxel AABB, 1-pass Laplacian |
| `MarchingCubes.h/.cpp` | Current — BoundsHint restriction, Step 1c Laplacian, ClipBias |
| `SparseVoxelGrid.h/.cpp` | Current |
| `DiggerManager.h/.cpp` | Current — bedrock floor, O(dirty) collision, 3-phase streaming, progress delegate, EndPlay fix |
| `VoxelBrushShape.cpp` | Current (user's version — CLOSED CANON) |
| `DynamicHole.h/.cpp` | Current |
| `DynamicLightActor.h/.cpp` | Current |
| `IslandActor.h/.cpp` | Current |
| `FSpawnedHoleData.h` | Current |
| `FSavedLightData.h` | Current |
| `SpawnedHoleDataVersion.h` | Current |
| `DiggerHistory.h` | Current |

### Editor (`DiggerEditor/`)
| File | Status |
|------|--------|
| `DiggerEdMode.h/.cpp` | Current — landscape fallback redirect, bedrock, L-key camera toggle, progress notification handler |
| `DiggerEdModeToolkit.cpp` | Current — quick toggles strip, Camera [L] + Landscape Fallback checkboxes |
| `DiggerEditorSettings.h/.cpp` | Current — bFallbackToLandscapeWhenNoMeshHit, bCameraFollowsBrush, bedrock settings |
