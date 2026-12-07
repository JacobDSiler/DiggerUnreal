// ============================================================================
// PATCH REQUIRED: FSpawnedHoleData.h
// ============================================================================
// Add the following UPROPERTY to the FSpawnedHoleData struct.
// This field is how the history system tracks which actor corresponds to which
// serialised data record across save/load and undo/redo cycles.
//
// Find your FSpawnedHoleData struct definition and add:
//
//     /** Globally unique ID matching ADynamicHole::HoleUID.
//      *  INDEX_NONE for data loaded from old saves. */
//     UPROPERTY()
//     int32 HoleUID = INDEX_NONE;
//
// Also update any constructors / assignment operators if needed.
// The binary serialisation code in VoxelChunk.cpp should also be updated
// to read/write this field (see load section around "FromBinary << Hole.Location").
// ============================================================================
