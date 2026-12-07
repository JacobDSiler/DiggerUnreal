//
// DiggerManager_HistoryPatch.h
// ============================
// This file is NOT a standalone header — it shows exactly what to ADD to
// your existing DiggerManager.h.  Copy each section into the indicated location.
//
// STEP 1 — Add include near the top of DiggerManager.h
// -------------------------------------------------------
//   #include "DiggerHistory.h"
//
//
// STEP 2 — Add these public methods inside ADiggerManager
// --------------------------------------------------------

public:

    // -------------------------------------------------------------------------
    // UNDO / REDO — public API
    // -------------------------------------------------------------------------

    /** Undo the most recent action across all affected chunks. */
    UFUNCTION(BlueprintCallable, Category = "Digger|History")
    void Undo();

    /** Redo the last undone action. */
    UFUNCTION(BlueprintCallable, Category = "Digger|History")
    void Redo();

    /** True when there is at least one action to undo. */
    UFUNCTION(BlueprintCallable, Category = "Digger|History")
    bool CanUndo() const { return UndoStack.Num() > 0; }

    /** True when there is at least one action to redo. */
    UFUNCTION(BlueprintCallable, Category = "Digger|History")
    bool CanRedo() const { return RedoStack.Num() > 0; }

    /** Maximum number of actions kept on the undo stack (0 = unlimited). */
    UPROPERTY(EditAnywhere, Category = "Digger|History")
    int32 MaxUndoHistory = 64;

    // -------------------------------------------------------------------------
    // HISTORY RECORDING — called by UVoxelChunk::ApplyBrushStroke
    // -------------------------------------------------------------------------

    /**
     * Called once per chunk per brush stroke tick.
     * Accumulates chunk actions into the pending action, which is committed to
     * the undo stack when CommitPendingAction() is called (end of the stroke
     * frame or on mouse-up — whichever the owning controller triggers).
     */
    void RecordChunkAction(FDiggerChunkAction&& ChunkAction);

    /**
     * Commit all pending chunk actions as one undoable step.
     * Call this at the END of a stroke (mouse-up / touch-end) so that a whole
     * drag stroke is one undo step rather than one per tick.
     *
     * If bAutoCommitEveryTick is true (default false) this is called
     * automatically at the end of each RecordChunkAction — gives per-tick undo
     * which is fine for low-frequency tools but too granular for fast digging.
     */
    void CommitPendingAction();

    /**
     * Whether RecordChunkAction automatically commits after every call.
     * Set true for discrete tools (fill, stamp); leave false for continuous
     * brush strokes and call CommitPendingAction() on mouse-up yourself.
     */
    bool bAutoCommitEveryTick = false;

    // -------------------------------------------------------------------------
    // TIMELINE — per-chunk full history (foundation for future ZBrush panel)
    // -------------------------------------------------------------------------

    /**
     * Returns the full ordered action history for a given chunk.
     * Every action that ever modified this chunk is in here, oldest first.
     * The history is NOT trimmed by Undo/Redo — it is an audit log.
     */
    const FDiggerHistory* GetChunkHistory(const FIntVector& ChunkCoords) const
    {
        return ChunkHistories.Find(ChunkCoords);
    }

    /**
     * Replay the full history of SourceChunk onto TargetChunk, offsetting
     * voxel coordinates by the world-space difference between the two chunks.
     * bRecordForUndo: makes the replay itself undoable (recommended).
     *
     * This is the foundation for ZBrush-style "copy sculpt history to all chunks".
     */
    void ReplayChunkHistoryOnto(const FIntVector& SourceChunkCoords,
                                const FIntVector& TargetChunkCoords,
                                bool bRecordForUndo = true);

    /**
     * Replay a single recorded FDiggerChunkAction onto an arbitrary target chunk,
     * with optional coordinate offset (in voxel space).
     */
    void ReplayActionOnChunk(const FDiggerChunkAction& Action,
                             const FIntVector& TargetChunkCoords,
                             const FIntVector& VoxelOffset = FIntVector::ZeroValue,
                             bool bRecordForUndo = true);


// STEP 3 — Add these private members inside ADiggerManager
// ----------------------------------------------------------

private:

    // -------------------------------------------------------------------------
    // UNDO / REDO STACKS
    // -------------------------------------------------------------------------

    // Each entry is one logical user action, potentially spanning multiple chunks.
    // Top of stack = most recent = what Undo() will revert.
    TArray<FDiggerHistoryAction> UndoStack;
    TArray<FDiggerHistoryAction> RedoStack;

    // Accumulates chunk deltas during the current in-progress brush stroke.
    // Committed to UndoStack by CommitPendingAction().
    FDiggerHistoryAction PendingAction;
    bool bHasPendingAction = false;

    // Monotonically increasing ID assigned to each committed action.
    int32 NextActionID = 0;

    // -------------------------------------------------------------------------
    // PER-CHUNK TIMELINE
    // -------------------------------------------------------------------------

    // Full ordered history per chunk — the ZBrush-style audit log.
    // Keyed by chunk coordinates.
    TMap<FIntVector, FDiggerHistory> ChunkHistories;

    // -------------------------------------------------------------------------
    // HELPERS
    // -------------------------------------------------------------------------

    // Apply a FDiggerHistoryAction to all its chunks (bApplyNew=true → Redo,
    // false → Undo).  Finds each chunk via ChunkMap and calls ApplyChunkAction.
    void ApplyHistoryAction(const FDiggerHistoryAction& Action, bool bApplyNew);

    // Trim UndoStack to MaxUndoHistory if a limit is set.
    void TrimUndoStack();
