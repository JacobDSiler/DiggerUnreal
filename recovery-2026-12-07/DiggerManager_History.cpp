// DiggerManager_History.cpp
// =========================
// Undo / Redo / Timeline implementation for ADiggerManager.
//
// ADD THIS FILE to your build as a new .cpp in the same module as DiggerManager.
// It uses the same #includes as DiggerManager.cpp — add whatever your project
// needs.  The key ones required here are listed below.
//
// HOW TO WIRE UNDO/REDO TO INPUT:
//   In your PlayerController or EditorTool, call:
//       DiggerManager->Undo();   // on Ctrl+Z
//       DiggerManager->Redo();   // on Ctrl+Y / Ctrl+Shift+Z
//       DiggerManager->CommitPendingAction(); // on mouse-up / stroke end
//
// =============================================================================

#include "DiggerManager.h"
#include "VoxelChunk.h"
#include "DiggerHistory.h"
#include "VoxelConversion.h"
#include "DiggerDebug.h"


// =============================================================================
// RECORDING — called by UVoxelChunk::ApplyBrushStroke each tick
// =============================================================================

void ADiggerManager::RecordChunkAction(FDiggerChunkAction&& ChunkAction)
{
    if (ChunkAction.Deltas.Num() == 0) return;

    if (!bHasPendingAction)
    {
        // Start a new pending action.  Label comes from the brush type.
        FString Label = TEXT("Stroke");
        if (ChunkAction.SourceStroke.BrushType == EVoxelBrushType::Smooth) Label = TEXT("Smooth");
        else if (ChunkAction.SourceStroke.bDig)                             Label = TEXT("Dig");
        else                                                                 Label = TEXT("Add");

        PendingAction       = FDiggerHistoryAction(Label, NextActionID++);
        bHasPendingAction   = true;
    }

    // Merge into the pending action (same chunk can be touched multiple times
    // within one stroke — we append; dedup is not needed for correctness).
    FDiggerChunkAction& Dest = PendingAction.GetOrAddChunkAction(ChunkAction.ChunkCoords);
    Dest.SourceStroke = ChunkAction.SourceStroke; // keep most recent stroke data
    Dest.Deltas.Append(ChunkAction.Deltas);

    // Also append to the per-chunk timeline (audit log — never trimmed).
    FDiggerHistory& History = ChunkHistories.FindOrAdd(ChunkAction.ChunkCoords);
    History.AppendAction(ChunkAction);

    if (bAutoCommitEveryTick)
        CommitPendingAction();
}


// =============================================================================
// COMMIT — call on mouse-up / stroke end to seal the pending action
// =============================================================================

void ADiggerManager::CommitPendingAction()
{
    if (!bHasPendingAction || PendingAction.IsEmpty()) 
    {
        bHasPendingAction = false;
        return;
    }

    // Clear the redo stack — any new action invalidates the redo history.
    RedoStack.Empty();

    UndoStack.Push(MoveTemp(PendingAction));
    PendingAction     = FDiggerHistoryAction();
    bHasPendingAction = false;

    TrimUndoStack();

    if (DiggerDebug::Voxels())
        UE_LOG(LogTemp, Log, TEXT("[History] Committed action. UndoStack depth: %d"), UndoStack.Num());
}


// =============================================================================
// UNDO
// =============================================================================

void ADiggerManager::Undo()
{
    // If there is an uncommitted in-progress stroke, commit it first so we
    // undo the whole stroke rather than leaving it dangling.
    if (bHasPendingAction)
        CommitPendingAction();

    if (UndoStack.Num() == 0)
    {
        if (DiggerDebug::Voxels())
            UE_LOG(LogTemp, Log, TEXT("[History] Nothing to undo."));
        return;
    }

    FDiggerHistoryAction Action = UndoStack.Pop();

    if (DiggerDebug::Voxels())
        UE_LOG(LogTemp, Log, TEXT("[History] Undoing action '%s' (ID %d) across %d chunk(s)."),
            *Action.ActionLabel, Action.ActionID, Action.ChunkActions.Num());

    ApplyHistoryAction(Action, /*bApplyNew=*/false);

    RedoStack.Push(MoveTemp(Action));
}


// =============================================================================
// REDO
// =============================================================================

void ADiggerManager::Redo()
{
    if (RedoStack.Num() == 0)
    {
        if (DiggerDebug::Voxels())
            UE_LOG(LogTemp, Log, TEXT("[History] Nothing to redo."));
        return;
    }

    FDiggerHistoryAction Action = RedoStack.Pop();

    if (DiggerDebug::Voxels())
        UE_LOG(LogTemp, Log, TEXT("[History] Redoing action '%s' (ID %d) across %d chunk(s)."),
            *Action.ActionLabel, Action.ActionID, Action.ChunkActions.Num());

    ApplyHistoryAction(Action, /*bApplyNew=*/true);

    UndoStack.Push(MoveTemp(Action));
    TrimUndoStack();
}


// =============================================================================
// APPLY HISTORY ACTION — shared by Undo and Redo
// =============================================================================

void ADiggerManager::ApplyHistoryAction(const FDiggerHistoryAction& Action, bool bApplyNew)
{
    for (const FDiggerChunkAction& ChunkAction : Action.ChunkActions)
    {
        UVoxelChunk** ChunkPtr = ChunkMap.Find(ChunkAction.ChunkCoords);
        if (!ChunkPtr || !*ChunkPtr)
        {
            UE_LOG(LogTemp, Warning,
                TEXT("[History] Chunk %s not found during %s — skipping."),
                *ChunkAction.ChunkCoords.ToString(),
                bApplyNew ? TEXT("Redo") : TEXT("Undo"));
            continue;
        }

        // bRecordForUndo=false: Undo/Redo must NOT record themselves onto the
        // stack again or you'd get infinite recursion.
        (*ChunkPtr)->ApplyChunkAction(ChunkAction, bApplyNew, /*bRecordForUndo=*/false);
    }
}


// =============================================================================
// TIMELINE — ZBrush-style history replay
// =============================================================================

void ADiggerManager::ReplayChunkHistoryOnto(const FIntVector& SourceChunkCoords,
                                             const FIntVector& TargetChunkCoords,
                                             bool bRecordForUndo)
{
    if (SourceChunkCoords == TargetChunkCoords) return;

    const FDiggerHistory* SourceHistory = ChunkHistories.Find(SourceChunkCoords);
    if (!SourceHistory || SourceHistory->Actions.Num() == 0)
    {
        UE_LOG(LogTemp, Warning,
            TEXT("[History] ReplayChunkHistoryOnto: no history for source chunk %s."),
            *SourceChunkCoords.ToString());
        return;
    }

    UVoxelChunk** TargetPtr = ChunkMap.Find(TargetChunkCoords);
    if (!TargetPtr || !*TargetPtr)
    {
        UE_LOG(LogTemp, Warning,
            TEXT("[History] ReplayChunkHistoryOnto: target chunk %s not found."),
            *TargetChunkCoords.ToString());
        return;
    }

    // Coordinate offset between source and target, in voxel space.
    // Both chunks use the same voxel resolution so this is just the integer
    // chunk index difference scaled to voxels-per-chunk.
    const int32 VoxelsPerChunk = FVoxelConversion::ChunkSize * FVoxelConversion::Subdivisions;
    const FIntVector ChunkOffset = TargetChunkCoords - SourceChunkCoords;
    const FIntVector VoxelOffset = FIntVector(
        ChunkOffset.X * VoxelsPerChunk,
        ChunkOffset.Y * VoxelsPerChunk,
        ChunkOffset.Z * VoxelsPerChunk);

    for (const FDiggerChunkAction& SrcAction : SourceHistory->Actions)
        ReplayActionOnChunk(SrcAction, TargetChunkCoords, VoxelOffset, bRecordForUndo);

    if (DiggerDebug::Voxels())
        UE_LOG(LogTemp, Log,
            TEXT("[History] Replayed %d actions from chunk %s onto %s."),
            SourceHistory->Actions.Num(),
            *SourceChunkCoords.ToString(),
            *TargetChunkCoords.ToString());
}


void ADiggerManager::ReplayActionOnChunk(const FDiggerChunkAction& Action,
                                          const FIntVector& TargetChunkCoords,
                                          const FIntVector& VoxelOffset,
                                          bool bRecordForUndo)
{
    UVoxelChunk** TargetPtr = ChunkMap.Find(TargetChunkCoords);
    if (!TargetPtr || !*TargetPtr) return;

    // Build a translated copy of the action for the target chunk.
    // Voxel coords are local within each chunk, so the offset is the
    // chunk-relative shift only (not world offset).
    FDiggerChunkAction TranslatedAction(TargetChunkCoords);
    TranslatedAction.SourceStroke = Action.SourceStroke;

    // Translate the stroke world position to the target chunk's space.
    // This keeps visual feedback (brush sphere) in the right place.
    const FVector SourceChunkWorld = FVoxelConversion::ChunkToWorld(Action.ChunkCoords);
    const FVector TargetChunkWorld = FVoxelConversion::ChunkToWorld(TargetChunkCoords);
    const FVector WorldOffset      = TargetChunkWorld - SourceChunkWorld;
    TranslatedAction.SourceStroke.BrushPosition += WorldOffset;

    const int32 VoxelsPerChunk = FVoxelConversion::ChunkSize * FVoxelConversion::Subdivisions;

    for (const FVoxelDelta& Delta : Action.Deltas)
    {
        FIntVector TranslatedCoord = Delta.VoxelCoord + VoxelOffset;

        // Clamp to target chunk's voxel range — deltas that shift outside are dropped.
        if (TranslatedCoord.X < 0 || TranslatedCoord.X >= VoxelsPerChunk ||
            TranslatedCoord.Y < 0 || TranslatedCoord.Y >= VoxelsPerChunk ||
            TranslatedCoord.Z < 0 || TranslatedCoord.Z >= VoxelsPerChunk)
            continue;

        TranslatedAction.AddDelta(TranslatedCoord, Delta.OldSDF, Delta.NewSDF, Delta.bWasWritten);
    }

    if (TranslatedAction.Deltas.Num() == 0) return;

    (*TargetPtr)->ApplyChunkAction(TranslatedAction, /*bApplyNew=*/true, bRecordForUndo);
}


// =============================================================================
// HELPERS
// =============================================================================

void ADiggerManager::TrimUndoStack()
{
    if (MaxUndoHistory <= 0) return;
    while (UndoStack.Num() > MaxUndoHistory)
        UndoStack.RemoveAt(0); // remove oldest (bottom of stack)
}
