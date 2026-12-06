#include "SelectHandler.h"
#include "../../PianoRollComponent.h"
#include "../../../Utils/PitchCurveProcessor.h"
#include "../../../Utils/ScaleUtils.h"
#include "../../../Utils/NotePitch.h"
#include "../../../Utils/BasePitchPreview.h"
#include "../../../Utils/TransformParams.h"
#include "../../../Undo/PitchToolAction.h"

#include <unordered_set>

namespace
{
void rebuildProjectForNotes(Project *project,
                            const std::vector<Note *> &notes)
{
  if (!project)
    return;

  PitchCurveProcessor::rebuildBaseFromNotes(*project);

  int minFrame = std::numeric_limits<int>::max();
  int maxFrame = std::numeric_limits<int>::min();
  for (auto *note : notes)
  {
    if (!note)
      continue;
    note->markSynthDirty();
    minFrame = std::min(minFrame, note->getStartFrame());
    maxFrame = std::max(maxFrame, note->getEndFrame());
  }

  project->markNoteEditDirtyRange(minFrame, maxFrame);
}
}

SelectHandler::SelectHandler(PianoRollComponent &owner)
    : InteractionHandler(owner) {}

bool SelectHandler::mouseDown(const juce::MouseEvent &e, float worldX,
                              float worldY)
{
  auto *project = owner_.project;
  if (!project)
    return false;

  mouseDownWorldY = worldY;
  dragThresholdPassed = false;

  // Glue smart controls act on click (splitting is Alt-click only).
  if (owner_.handleSmartControlClick(worldX, worldY, e.mods))
    return true;

  // Pitch tool controller interaction (Cmd/Ctrl clicks are selection edits)
  const bool selectionModifier = e.mods.isCommandDown() || e.mods.isCtrlDown();
  if (!selectionModifier && owner_.pitchToolController && owner_.pitchToolHandles)
  {
    juce::MouseEvent adjustedEvent =
        e.withNewPosition(juce::Point<float>(worldX, worldY));
    if (owner_.pitchToolController->mouseDown(
            adjustedEvent, *owner_.pitchToolHandles,
            owner_.getSelectedNotes(), *owner_.coordMapper))
    {
      // Match note dragging: hide controls immediately and leave only the
      // live drag-value tip visible until mouse-up.
      owner_.updatePitchToolHandlesFromSelection();
      owner_.repaint();
      return true;
    }
  }

  // Batch 2 (B4): Alt+press within a few pixels of a segment's start or
  // end edge starts a boundary drag instead of a split. The press alone
  // changes nothing; the drag reassigns frames across the boundary.
  // (Smart-control handles were already claimed by the tool controller
  // above, so an Alt+tilt on a corner handle still rotates, B6.)
  if (e.mods.isAltDown() && !e.mods.isCommandDown() && !e.mods.isCtrlDown())
  {
    if (Note *edgeNote = owner_.findNoteAt(worldX, worldY))
    {
      if (!edgeNote->isRestOrDeleted() && owner_.coordMapper)
      {
        const float leftX = owner_.coordMapper->timeToX(
            owner_.coordMapper->framesToSeconds(edgeNote->getStartFrame()));
        const float rightX = owner_.coordMapper->timeToX(
            owner_.coordMapper->framesToSeconds(edgeNote->getEndFrame()));
        constexpr float kEdgeTolerance = 6.0f;
        const bool onStart = std::abs(worldX - leftX) <= kEdgeTolerance;
        const bool onEnd =
            !onStart && std::abs(worldX - rightX) <= kEdgeTolerance;
        if (onStart || onEnd)
        {
          beginBoundaryDrag(*edgeNote, onStart, worldX);
          return true;
        }
      }
    }
  }

  // Check if clicking on a note
  Note *note = owner_.findNoteAt(worldX, worldY);

  if (note && e.mods.isAltDown() && !e.mods.isShiftDown() &&
      !e.mods.isCtrlDown() && !e.mods.isCommandDown())
  {
    // VariAudio: plain Alt-click on a segment splits it at the pointer.
    // With Shift or Ctrl also held the press is not a split (Batch 8.1
    // precedence, user-decided: Shift+Alt is the spring-loaded pen and
    // Ctrl+Alt is the Batch 3 draw borrow, so neither may split).
    owner_.noteSplitter->splitNoteAtX(note, worldX);
    owner_.setHoveredNote(nullptr);
    owner_.repaint();
    return true;
  }

  if (note && (e.mods.isCommandDown() || e.mods.isCtrlDown()))
  {
    // Cmd-click toggles the segment in the selection without dragging.
    note->setSelected(!note->isSelected());
    owner_.updatePitchToolHandlesFromSelection();
    if (owner_.onNoteSelected)
      owner_.onNoteSelected(note);
    owner_.repaint();
    return true;
  }

  if (note && !note->isSelected())
  {
    // VariAudio: clicking a segment selects it (and only it); Shift-click adds
    // it to the selection and drags the whole selection.
    if (!e.mods.isShiftDown())
      project->deselectAllNotes();
    note->setSelected(true);
    if (owner_.onNoteSelected)
      owner_.onNoteSelected(note);
  }

  if (note)
  {
    // Check if clicking on an already selected note (for multi-note drag)
    auto selectedNotes = project->getSelectedNotes();
    bool clickedOnSelected =
        note->isSelected() && selectedNotes.size() > 1;

    if (clickedOnSelected)
    {
      // Start multi-note drag
      // Feedback starts when the drag does (VariAudio: a click is silent).
      owner_.pitchEditor->startMultiNoteDrag(selectedNotes, worldY, note);
    }
    else
    {
      // Edit the note without changing the box selection.
      // Capture delta slice from global dense deltaPitch for this note
      auto &audioData = project->getAudioData();
      int startFrame = note->getStartFrame();
      int endFrame = note->getEndFrame();
      int numFrames = endFrame - startFrame;

      std::vector<float> delta(numFrames, 0.0f);
      for (int i = 0; i < numFrames; ++i)
      {
        int globalFrame = startFrame + i;
        if (globalFrame >= 0 &&
            globalFrame <
                static_cast<int>(audioData.deltaPitch.size()))
          delta[i] =
              audioData.deltaPitch[static_cast<size_t>(globalFrame)];
      }
      note->setDeltaPitch(std::move(delta));

      // Start single note dragging
      isDragging = true;
      draggedNote = note;
      owner_.updatePitchToolHandlesFromSelection();
      dragStartY = worldY;
      originalPitchOffset = note->getPitchOffset();
      originalMidiNote = note->getMidiNote();

      // Save boundary F0 values and original F0 for undo
      int f0Size = static_cast<int>(audioData.f0.size());

      boundaryF0Start = (startFrame > 0 && startFrame - 1 < f0Size)
                            ? audioData.f0[startFrame - 1]
                            : 0.0f;
      boundaryF0End =
          (endFrame < f0Size) ? audioData.f0[endFrame] : 0.0f;

      // Save original F0 values for undo
      originalF0Values.clear();
      for (int i = startFrame; i < endFrame && i < f0Size; ++i)
        originalF0Values.push_back(audioData.f0[i]);

      prepareDragBasePreview();
      // Feedback starts when the drag does (VariAudio: a click is silent).
    }

    owner_.repaint();
  }
  else
  {
    // Clicked on empty area - start box selection
    project->deselectAllNotes();
    owner_.updatePitchToolHandlesFromSelection();
    owner_.boxSelector->startSelection(worldX, worldY);
    owner_.repaint();
  }

  return true;
}

bool SelectHandler::mouseDrag(const juce::MouseEvent &e, float worldX,
                              float worldY)
{
  auto *project = owner_.project;
  if (!project)
    return false;

  const auto now = juce::Time::currentTimeMillis();
  const bool shouldRepaint =
      (now - owner_.lastDragRepaintTime) >=
      PianoRollComponent::minDragRepaintInterval;

  // Pitch tool drag
  if (owner_.pitchToolController &&
      owner_.pitchToolController->isDragging())
  {
    juce::MouseEvent adjustedEvent =
        e.withNewPosition(juce::Point<float>(worldX, worldY));
    auto selectedNotes = owner_.getSelectedNotes();
    if (owner_.pitchToolController->mouseDrag(
            adjustedEvent, selectedNotes, *owner_.coordMapper))
    {
      owner_.updatePitchToolHandlesFromSelection();
      if (owner_.onPitchEdited)
        owner_.onPitchEdited();
      if (shouldRepaint)
      {
        owner_.repaint();
        owner_.lastDragRepaintTime = now;
      }
      return true;
    }
  }

  // Segment boundary drag (batch 2, B4): visual preview only; the real
  // frames move on mouse-up.
  if (isBoundaryDragging && boundaryNote)
  {
    const float pixelsPerSecond =
        juce::jmax(1.0f, owner_.coordMapper->getPixelsPerSecond());
    const int frameDelta = static_cast<int>(std::lround(
        static_cast<double>(worldX - boundaryDragStartWorldX) /
        pixelsPerSecond * SAMPLE_RATE / HOP_SIZE));
    boundaryCurrentDelta =
        juce::jlimit(boundaryMinDelta, boundaryMaxDelta, frameDelta);
    applyBoundaryPreview();
    if (shouldRepaint)
    {
      owner_.repaint();
      owner_.lastDragRepaintTime = now;
    }
    return true;
  }

  // Delta scale drag
  if (isDeltaScaleDragging)
  {
    float deltaY = deltaScaleDragStartY - worldY;
    float newFactor =
        juce::jlimit(0.0f, 4.0f, 1.0f + deltaY * 0.01f);

    if (std::abs(newFactor - deltaScaleFactor) > 0.0001f)
    {
      deltaScaleFactor = newFactor;
      auto &audioData = project->getAudioData();

      for (auto &edit : deltaScaleEdits)
      {
        if (edit.idx < 0 ||
            edit.idx >=
                static_cast<int>(audioData.deltaPitch.size()))
          continue;

        const float newDelta = edit.oldDelta * deltaScaleFactor;
        edit.newDelta = newDelta;
        audioData.deltaPitch[static_cast<size_t>(edit.idx)] =
            newDelta;

        float newF0 = edit.oldF0;
        if (!edit.oldVoiced)
        {
          newF0 = 0.0f;
        }
        else
        {
          float baseMidi = 0.0f;
          bool hasBase = false;
          if (edit.idx >= 0 &&
              edit.idx <
                  static_cast<int>(audioData.basePitch.size()))
          {
            baseMidi =
                audioData.basePitch[static_cast<size_t>(edit.idx)];
            hasBase = true;
          }
          else if (edit.oldF0 > 0.0f)
          {
            baseMidi = freqToMidi(edit.oldF0) - edit.oldDelta;
            hasBase = true;
          }
          if (hasBase)
            newF0 = midiToFreq(baseMidi + newDelta);
        }

        if (edit.idx < static_cast<int>(audioData.f0.size()))
          audioData.f0[static_cast<size_t>(edit.idx)] = newF0;
        edit.newF0 = newF0;
      }
    }

    if (shouldRepaint)
    {
      owner_.repaint();
      owner_.lastDragRepaintTime = now;
    }
    return true;
  }

  // Delta offset drag
  if (isDeltaOffsetDragging)
  {
    deltaOffsetSemitones =
        (deltaOffsetDragStartY - worldY) / owner_.pixelsPerSemitone;
    auto &audioData = project->getAudioData();

    for (auto &edit : deltaOffsetEdits)
    {
      if (edit.idx < 0 ||
          edit.idx >=
              static_cast<int>(audioData.deltaPitch.size()))
        continue;

      const float newDelta = edit.oldDelta + deltaOffsetSemitones;
      edit.newDelta = newDelta;
      audioData.deltaPitch[static_cast<size_t>(edit.idx)] = newDelta;

      float newF0 = edit.oldF0;
      if (!edit.oldVoiced)
      {
        newF0 = 0.0f;
      }
      else
      {
        float baseMidi = 0.0f;
        bool hasBase = false;
        if (edit.idx >= 0 &&
            edit.idx <
                static_cast<int>(audioData.basePitch.size()))
        {
          baseMidi =
              audioData.basePitch[static_cast<size_t>(edit.idx)];
          hasBase = true;
        }
        else if (edit.oldF0 > 0.0f)
        {
          baseMidi = freqToMidi(edit.oldF0) - edit.oldDelta;
          hasBase = true;
        }
        if (hasBase)
          newF0 = midiToFreq(baseMidi + newDelta);
      }

      if (edit.idx < static_cast<int>(audioData.f0.size()))
        audioData.f0[static_cast<size_t>(edit.idx)] = newF0;
      edit.newF0 = newF0;
    }

    if (shouldRepaint)
    {
      owner_.repaint();
      owner_.lastDragRepaintTime = now;
    }
    return true;
  }

  // Box selection
  if (owner_.boxSelector->isSelecting())
  {
    owner_.boxSelector->updateSelection(worldX, worldY);
    project->deselectAllNotes();
    auto notesInRect = owner_.boxSelector->getNotesInRect(
        project, owner_.coordMapper.get());
    for (auto *note : notesInRect)
      note->setSelected(true);

    if (shouldRepaint)
    {
      owner_.repaint();
      owner_.lastDragRepaintTime = now;
    }
    return true;
  }

  // A click with a few pixels of jitter (the first click of a double-click)
  // must not become a pitch edit.
  constexpr float kDragThreshold = 3.0f;
  if ((owner_.pitchEditor->isDraggingMultiNotes() || (isDragging && draggedNote)) &&
      !dragThresholdPassed)
  {
    if (std::abs(worldY - mouseDownWorldY) < kDragThreshold)
      return true;
    dragThresholdPassed = true;
  }

  // Multi-note drag
  if (owner_.pitchEditor->isDraggingMultiNotes())
  {
    owner_.pitchEditor->updateMultiNoteDrag(
        worldX, worldY, owner_.resolveDragSnapKind(e.mods));
    if (owner_.onNoteDragAudition)
    {
      if (auto *note = owner_.pitchEditor->getHoveredMultiDragNote())
        owner_.onNoteDragAudition(*note);
      else if (!owner_.pitchEditor->getDraggedNotes().empty())
        owner_.onNoteDragAudition(*owner_.pitchEditor->getDraggedNotes().front());
    }
    owner_.updatePitchToolHandlesFromSelection();
    if (shouldRepaint)
    {
      owner_.repaint();
      owner_.lastDragRepaintTime = now;
    }
    return true;
  }

  // Single note drag
  if (isDragging && draggedNote)
  {
    float deltaY = dragStartY - worldY;
    float deltaSemitones = deltaY / owner_.pixelsPerSemitone;
    const auto snapKind = owner_.resolveDragSnapKind(e.mods);
    // Absolute lands the pitch shown on screen (midi + offset at drag start)
    // on a semitone, so include the starting offset in the anchor.
    deltaSemitones =
        snapKind == PitchEditor::DragSnapKind::Absolute
            ? owner_.pitchEditor->resolveDragOffset(
                  deltaSemitones + originalPitchOffset, originalMidiNote, snapKind)
            : owner_.pitchEditor->resolveDragOffset(deltaSemitones,
                                                    originalMidiNote, snapKind);

    draggedNote->setPitchOffset(deltaSemitones);
    draggedNote->markDirty();
    applyDragBasePreview(deltaSemitones);
    if (owner_.onNoteDragAudition)
      owner_.onNoteDragAudition(*draggedNote);

    // Update handle positions to follow notes during drag
    owner_.updatePitchToolHandlesFromSelection();

    if (shouldRepaint)
    {
      owner_.repaint();
      owner_.lastDragRepaintTime = now;
    }
    return true;
  }

  return false;
}

bool SelectHandler::mouseUp(const juce::MouseEvent &e, float worldX,
                            float worldY)
{
  auto *project = owner_.project;
  if (!project)
    return false;

  // Segment boundary commit (batch 2, B4)
  if (isBoundaryDragging)
  {
    Note *note = boundaryNote;
    Note *neighbour = boundaryNeighbour;
    const bool startEdge = boundaryIsStart;
    const int delta = boundaryCurrentDelta;
    const auto beforeStates = boundaryBeforeStates;
    if (note)
      note->clearTimingPreview();
    if (neighbour)
      neighbour->clearTimingPreview();
    isBoundaryDragging = false;
    boundaryNote = nullptr;
    boundaryNeighbour = nullptr;
    boundaryBeforeStates.clear();
    boundaryCurrentDelta = 0;

    if (delta != 0 && note)
    {
      auto afterStates = beforeStates;
      for (auto &state : afterStates)
      {
        if (state.note == note)
        {
          if (startEdge)
          {
            state.startFrame += delta;
            state.srcStartFrame += delta;
          }
          else
          {
            state.endFrame += delta;
            state.srcEndFrame += delta;
          }
        }
        else if (state.note == neighbour)
        {
          if (startEdge)
          {
            state.endFrame += delta;
            state.srcEndFrame += delta;
          }
          else
          {
            state.startFrame += delta;
            state.srcStartFrame += delta;
          }
        }
      }
      applyNoteBoundaryStates(*project, afterStates);
      if (owner_.undoManager)
        owner_.undoManager->addAction(std::make_unique<SegmentBoundaryAction>(
            *project, beforeStates, afterStates));
      if (owner_.onPitchEdited)
        owner_.onPitchEdited();
      if (owner_.onPitchEditFinished)
        owner_.onPitchEditFinished();
    }
    owner_.repaint();
    return true;
  }

  // Pitch tool mouseUp
  if (owner_.pitchToolController &&
      owner_.pitchToolController->isDragging())
  {
    const bool amplitudeEdit = owner_.pitchToolController->getActiveHandleType() ==
        PitchToolHandles::HandleType::Amplitude;
    owner_.pitchToolController->mouseUp(e, owner_.undoManager,
                                        nullptr);
    owner_.updatePitchToolHandlesFromSelection();
    if (owner_.onPitchEdited)
      owner_.onPitchEdited();
    if (!amplitudeEdit && owner_.onPitchEditFinished)
      owner_.onPitchEditFinished();
    owner_.repaint();
    return true;
  }

  // Delta scale commit
  if (isDeltaScaleDragging)
  {
    const bool hasChange =
        std::abs(deltaScaleFactor - 1.0f) >= 0.001f;
    auto &audioData = project->getAudioData();

    if (!hasChange)
    {
      // No meaningful change: restore global arrays from captured old values
      for (const auto &edit : deltaScaleEdits)
      {
        if (edit.idx >= 0 &&
            edit.idx <
                static_cast<int>(audioData.deltaPitch.size()))
          audioData.deltaPitch[static_cast<size_t>(edit.idx)] =
              edit.oldDelta;
        if (edit.idx >= 0 &&
            edit.idx < static_cast<int>(audioData.f0.size()))
          audioData.f0[static_cast<size_t>(edit.idx)] = edit.oldF0;
      }
    }
    else if (!deltaScaleTargetNotes.empty())
    {
      // Capture old per-note params BEFORE updating
      std::vector<TransformParams> oldParams;
      oldParams.reserve(deltaScaleTargetNotes.size());
      for (auto *note : deltaScaleTargetNotes)
        oldParams.push_back(note ? TransformParams::fromNote(*note) : TransformParams{});

      // Update per-note deltaScale/deltaOffset
      for (auto *note : deltaScaleTargetNotes)
      {
        if (!note)
          continue;
        note->setDeltaScale(note->getDeltaScale() * deltaScaleFactor);
        note->setDeltaOffset(note->getDeltaOffset() * deltaScaleFactor);
        note->markDirty();
      }

      // Rebuild global arrays from per-note data (ensures consistency)
      PitchCurveProcessor::rebuildBaseFromNotes(*project);

      // Capture new per-note params AFTER updating
      std::vector<TransformParams> newParams;
      newParams.reserve(deltaScaleTargetNotes.size());
      for (auto *note : deltaScaleTargetNotes)
        newParams.push_back(note ? TransformParams::fromNote(*note) : TransformParams{});

      // Set dirty range for synthesis (the same range its undo marks)
      {
        int dirtyStart = std::numeric_limits<int>::max();
        int dirtyEnd = std::numeric_limits<int>::min();
        for (const auto *note : deltaScaleTargetNotes)
        {
          if (!note)
            continue;
          dirtyStart = std::min(dirtyStart, note->getStartFrame());
          dirtyEnd = std::max(dirtyEnd, note->getEndFrame());
        }
        project->markNoteEditDirtyRange(dirtyStart, dirtyEnd);
      }

      // Create undo action using PitchToolAction (saves per-note params)
      if (owner_.undoManager)
      {
        auto action = std::make_unique<PitchToolAction>(
            project, deltaScaleTargetNotes, oldParams, newParams,
            nullptr);
        owner_.undoManager->addAction(std::move(action));
      }

      if (owner_.onPitchEdited)
        owner_.onPitchEdited();
      if (owner_.onPitchEditFinished)
        owner_.onPitchEditFinished();
    }

    isDeltaScaleDragging = false;
    deltaScaleDragStartY = 0.0f;
    deltaScaleFactor = 1.0f;
    deltaScaleMinFrame = std::numeric_limits<int>::max();
    deltaScaleMaxFrame = std::numeric_limits<int>::min();
    deltaScaleTargetNotes.clear();
    deltaScaleEdits.clear();
    owner_.repaint();
    return true;
  }

  // Delta offset commit
  if (isDeltaOffsetDragging)
  {
    const bool hasChange =
        std::abs(deltaOffsetSemitones) >= 0.001f;
    auto &audioData = project->getAudioData();

    if (!hasChange)
    {
      // No meaningful change: restore global arrays from captured old values
      for (const auto &edit : deltaOffsetEdits)
      {
        if (edit.idx >= 0 &&
            edit.idx <
                static_cast<int>(audioData.deltaPitch.size()))
          audioData.deltaPitch[static_cast<size_t>(edit.idx)] =
              edit.oldDelta;
        if (edit.idx >= 0 &&
            edit.idx < static_cast<int>(audioData.f0.size()))
          audioData.f0[static_cast<size_t>(edit.idx)] = edit.oldF0;
      }
    }
    else if (!deltaOffsetTargetNotes.empty())
    {
      // Capture old per-note params BEFORE updating
      std::vector<TransformParams> oldParams;
      oldParams.reserve(deltaOffsetTargetNotes.size());
      for (auto *note : deltaOffsetTargetNotes)
        oldParams.push_back(note ? TransformParams::fromNote(*note) : TransformParams{});

      // Update per-note deltaOffset
      for (auto *note : deltaOffsetTargetNotes)
      {
        if (!note)
          continue;
        note->setDeltaOffset(note->getDeltaOffset() + deltaOffsetSemitones);
        note->markDirty();
      }

      // Rebuild global arrays from per-note data (ensures consistency)
      PitchCurveProcessor::rebuildBaseFromNotes(*project);

      // Capture new per-note params AFTER updating
      std::vector<TransformParams> newParams;
      newParams.reserve(deltaOffsetTargetNotes.size());
      for (auto *note : deltaOffsetTargetNotes)
        newParams.push_back(note ? TransformParams::fromNote(*note) : TransformParams{});

      // Set dirty range for synthesis (the same range its undo marks)
      {
        int dirtyStart = std::numeric_limits<int>::max();
        int dirtyEnd = std::numeric_limits<int>::min();
        for (const auto *note : deltaOffsetTargetNotes)
        {
          if (!note)
            continue;
          dirtyStart = std::min(dirtyStart, note->getStartFrame());
          dirtyEnd = std::max(dirtyEnd, note->getEndFrame());
        }
        project->markNoteEditDirtyRange(dirtyStart, dirtyEnd);
      }

      // Create undo action using PitchToolAction (saves per-note params)
      if (owner_.undoManager)
      {
        auto action = std::make_unique<PitchToolAction>(
            project, deltaOffsetTargetNotes, oldParams, newParams,
            nullptr);
        owner_.undoManager->addAction(std::move(action));
      }

      if (owner_.onPitchEdited)
        owner_.onPitchEdited();
      if (owner_.onPitchEditFinished)
        owner_.onPitchEditFinished();
    }

    isDeltaOffsetDragging = false;
    deltaOffsetDragStartY = 0.0f;
    deltaOffsetSemitones = 0.0f;
    deltaOffsetMinFrame = std::numeric_limits<int>::max();
    deltaOffsetMaxFrame = std::numeric_limits<int>::min();
    deltaOffsetTargetNotes.clear();
    deltaOffsetEdits.clear();
    owner_.repaint();
    return true;
  }

  // Box selection end
  if (owner_.boxSelector->isSelecting())
  {
    auto notesInRect = owner_.boxSelector->getNotesInRect(
        project, owner_.coordMapper.get());
    for (auto *note : notesInRect)
    {
      note->setSelected(true);
    }
    owner_.boxSelector->setLastSelectionFromBox(!notesInRect.empty());
    owner_.boxSelector->endSelection();
    owner_.updatePitchToolHandlesFromSelection();
    owner_.repaint();
    return true;
  }

  // Multi-note drag end
  if (owner_.pitchEditor->isDraggingMultiNotes())
  {
    owner_.pitchEditor->endMultiNoteDrag();
    if (owner_.onNoteDragAuditionFinished)
      owner_.onNoteDragAuditionFinished();
    owner_.repaint();
    return true;
  }

  // Single note drag end
  if (isDragging && draggedNote)
  {
    float newOffset = draggedNote->getPitchOffset();

    // Check if there was any meaningful change
    constexpr float CHANGE_THRESHOLD = 0.001f;
    bool hasChange = std::abs(newOffset) >= CHANGE_THRESHOLD;

    if (hasChange)
    {
      int startFrame = draggedNote->getStartFrame();
      int endFrame = draggedNote->getEndFrame();
      auto &audioData = project->getAudioData();
      int f0Size = static_cast<int>(audioData.f0.size());

      // Update note's midiNote with final offset, keeping the Correct Pitch
      // reference (see NotePitch).
      const float oldSource = draggedNote->getLastNonMacroMidiNote();
      const float finalMidiNote = originalMidiNote + newOffset;
      const float newSource = NotePitch::applyEdit(
          *draggedNote, *project, oldSource, originalMidiNote, finalMidiNote);
      draggedNote->setPitchOffset(0.0f);
      draggedNote->markSynthDirty();

      // Rebuild base pitch curve and F0
      PitchCurveProcessor::rebuildBaseFromNotes(*project);
      owner_.invalidateBasePitchCache();

      // Mark dirty range for synthesis
      project->markNoteEditDirtyRange(startFrame, endFrame);

      // Create undo action
      if (owner_.undoManager)
      {
        // The rebuild above may have resized f0; read its size now.
        f0Size = static_cast<int>(audioData.f0.size());
        std::vector<F0FrameEdit> f0Edits;
        for (int i = startFrame; i < endFrame && i < f0Size; ++i)
        {
          int localIdx = i - startFrame;
          F0FrameEdit edit;
          edit.idx = i;
          edit.oldF0 =
              (localIdx <
               static_cast<int>(originalF0Values.size()))
                  ? originalF0Values[localIdx]
                  : 0.0f;
          edit.newF0 = audioData.f0[static_cast<size_t>(i)];
          f0Edits.push_back(edit);
        }
        const int capturedStart = startFrame;
        const int capturedEnd = endFrame;
        auto *projectPtr = project;
        auto action = std::make_unique<NotePitchDragAction>(
            draggedNote, &audioData.f0, originalMidiNote,
            finalMidiNote, std::move(f0Edits),
            [projectPtr, capturedStart, capturedEnd](Note *n)
            {
              if (projectPtr)
              {
                PitchCurveProcessor::rebuildBaseFromNotes(
                    *projectPtr);
                projectPtr->markNoteEditDirtyRange(capturedStart,
                                                   capturedEnd);
                if (n)
                {
                  n->markSynthDirty();
                }
              }
            },
            oldSource, newSource);
        owner_.undoManager->addAction(std::move(action));
      }

      if (owner_.onPitchEdited)
        owner_.onPitchEdited();
      owner_.repaint();
      if (owner_.onPitchEditFinished)
        owner_.onPitchEditFinished();
    }
    else
    {
      // No meaningful change: reset and repaint
      restoreDragBasePreview();
      draggedNote->setPitchOffset(0.0f);
      owner_.repaint();
    }
  }

  isDragging = false;
  draggedNote = nullptr;
  owner_.updatePitchToolHandlesFromSelection();
  if (owner_.onNoteDragAuditionFinished)
    owner_.onNoteDragAuditionFinished();
  dragPreviewStartFrame = -1;
  dragPreviewEndFrame = -1;
  dragPreviewWeights.clear();
  dragBasePitchSnapshot.clear();
  dragF0Snapshot.clear();
  return true;
}

void SelectHandler::mouseMove(const juce::MouseEvent &e, float worldX,
                              float worldY)
{
  // Pitch tool handle hover
  if (owner_.pitchToolHandles && !owner_.pitchToolHandles->isEmpty() &&
      e.y >= PianoRollComponent::headerHeight &&
      e.x >= PianoRollComponent::pianoKeysWidth)
  {
    int hitIndex = owner_.pitchToolHandles->hitTest(worldX, worldY);
    if (hitIndex != owner_.hoveredPitchToolHandle)
    {
      owner_.hoveredPitchToolHandle = hitIndex;
      owner_.pitchToolHandles->setHoveredHandleIndex(hitIndex);
      owner_.repaint();
    }
  }
  else if (owner_.hoveredPitchToolHandle != -1)
  {
    owner_.hoveredPitchToolHandle = -1;
    if (owner_.pitchToolHandles)
      owner_.pitchToolHandles->setHoveredHandleIndex(-1);
    owner_.repaint();
  }
}

void SelectHandler::mouseDoubleClick(const juce::MouseEvent &e,
                                     float worldX, float worldY)
{
  auto *project = owner_.project;
  if (!project)
    return;

  // Check if double-clicking on a pitch tool handle
  if (owner_.pitchToolHandles &&
      !project->getSelectedNotes().empty())
  {
    int hitIndex =
        owner_.pitchToolHandles->hitTest(worldX, worldY);
    if (hitIndex >= 0)
    {
      const auto &handle =
          owner_.pitchToolHandles->getHandle(hitIndex);

      // SmoothLeft/SmoothRight: Toggle smoothing (moved from mouseMove bug fix)
      if (handle.type ==
              PitchToolHandles::HandleType::SmoothLeft ||
          handle.type ==
              PitchToolHandles::HandleType::SmoothRight)
      {
        auto selectedNotes = project->getSelectedNotes();
        if (!selectedNotes.empty())
        {

          // Capture old params
          std::vector<TransformParams> oldParams;
          oldParams.reserve(selectedNotes.size());
          for (auto *note : selectedNotes)
          {
            if (note)
              oldParams.push_back(TransformParams::fromNote(*note));
            else
              oldParams.emplace_back();
          }

          // Apply toggle
          for (auto *note : selectedNotes)
          {
            if (!note)
              continue;
            if (handle.type ==
                PitchToolHandles::HandleType::SmoothLeft)
            {
              int current = note->getSmoothLeftFrames();
              note->setSmoothLeftFrames(
                  current != 0 ? 0 : 1);
            }
            else
            {
              int current = note->getSmoothRightFrames();
              note->setSmoothRightFrames(
                  current != 0 ? 0 : 1);
            }
            note->markDirty();
          }

          // Capture new params
          std::vector<TransformParams> newParams;
          newParams.reserve(selectedNotes.size());
          for (auto *note : selectedNotes)
          {
            if (note)
              newParams.push_back(TransformParams::fromNote(*note));
            else
              newParams.emplace_back();
          }

          // Register undo
          if (owner_.undoManager)
          {
            auto action = std::make_unique<PitchToolAction>(
                project, selectedNotes, oldParams, newParams,
                nullptr);
            owner_.undoManager->addAction(std::move(action));
          }

          // Rebuild and update
          PitchCurveProcessor::rebuildBaseFromNotes(*project);

          // Mark dirty range
          int minFrame = std::numeric_limits<int>::max();
          int maxFrame = std::numeric_limits<int>::min();
          for (const auto *note : selectedNotes)
          {
            if (note)
            {
              minFrame =
                  std::min(minFrame, note->getStartFrame());
              maxFrame =
                  std::max(maxFrame, note->getEndFrame());
            }
          }
          project->markNoteEditDirtyRange(minFrame, maxFrame);

          owner_.updatePitchToolHandlesFromSelection();
          if (owner_.onPitchEdited)
            owner_.onPitchEdited();
          if (owner_.onPitchEditFinished)
            owner_.onPitchEditFinished();
          owner_.repaint();
          return;
        }
      }

      // Vibrato/drift: toggle between 0% and 100% (original).
      if (handle.type ==
          PitchToolHandles::HandleType::Vibrato ||
          handle.type == PitchToolHandles::HandleType::PitchDrift)
      {
        const bool drift = handle.type == PitchToolHandles::HandleType::PitchDrift;
        const auto getter = drift ? &Note::getPitchDrift : &Note::getVibrato;
        const auto setter = drift ? &Note::setPitchDrift : &Note::setVibrato;
        auto selectedNotes = project->getSelectedNotes();

        float currentScale =
            (selectedNotes[0]->*getter)();
        float newScale =
            (std::abs(currentScale - 1.0f) < 0.001f) ? 0.0f : 1.0f;

        if (owner_.undoManager)
        {
          std::vector<float> oldScales;
          std::vector<float> newScales;
          oldScales.reserve(selectedNotes.size());
          newScales.reserve(selectedNotes.size());

          for (auto *note : selectedNotes)
          {
            if (note)
            {
              oldScales.push_back((note->*getter)());
              newScales.push_back(newScale);
            }
          }

          auto action = std::make_unique<MultiNoteFloatPropertyAction>(
              selectedNotes, oldScales, newScales,
              setter, drift ? "Toggle Pitch Drift" : "Toggle Vibrato",
              [project, selectedNotes]()
              { rebuildProjectForNotes(project, selectedNotes); });
          owner_.undoManager->addAction(std::move(action));
        }

        for (auto *note : selectedNotes)
        {
          if (note)
          {
            (note->*setter)(newScale);
            note->markDirty();
          }
        }

        rebuildAndNotify();
        return;
      }

      // TiltLeft: Reset tiltLeft to 0
      if (handle.type ==
          PitchToolHandles::HandleType::TiltLeft)
      {
        auto selectedNotes = project->getSelectedNotes();
        std::vector<float> oldTilts;
        std::vector<float> oldMidiNotes;
        std::vector<float> oldSources;
        std::vector<float> newSources;

        for (auto *note : selectedNotes)
        {
          if (note)
          {
            oldTilts.push_back(note->getTiltLeft());
            oldMidiNotes.push_back(note->getMidiNote());
            oldSources.push_back(note->getLastNonMacroMidiNote());
            const float oldTiltMean =
                (note->getTiltLeft() + note->getTiltRight()) /
                2.0f;
            const float baseline =
                note->getMidiNote() - oldTiltMean;
            note->setTiltLeft(0.0f);
            const float newTiltMean =
                (note->getTiltLeft() + note->getTiltRight()) /
                2.0f;
            // Keep the Correct Pitch reference (see NotePitch).
            newSources.push_back(NotePitch::applyEdit(
                *note, *project, oldSources.back(), oldMidiNotes.back(),
                baseline + newTiltMean));
            note->markDirty();
          }
        }

        if (owner_.undoManager)
          owner_.undoManager->addAction(std::make_unique<TiltResetAction>(
              selectedNotes, TiltResetAction::TiltSide::Left,
              oldTilts, oldMidiNotes,
              [project, selectedNotes]()
              { rebuildProjectForNotes(project, selectedNotes); },
              oldSources, newSources));

        rebuildAndNotify();
        return;
      }

      // TiltRight: Reset tiltRight to 0
      if (handle.type ==
          PitchToolHandles::HandleType::TiltRight)
      {
        auto selectedNotes = project->getSelectedNotes();
        std::vector<float> oldTilts;
        std::vector<float> oldMidiNotes;
        std::vector<float> oldSources;
        std::vector<float> newSources;

        for (auto *note : selectedNotes)
        {
          if (note)
          {
            oldTilts.push_back(note->getTiltRight());
            oldMidiNotes.push_back(note->getMidiNote());
            oldSources.push_back(note->getLastNonMacroMidiNote());
            const float oldTiltMean =
                (note->getTiltLeft() + note->getTiltRight()) /
                2.0f;
            const float baseline =
                note->getMidiNote() - oldTiltMean;
            note->setTiltRight(0.0f);
            const float newTiltMean =
                (note->getTiltLeft() + note->getTiltRight()) /
                2.0f;
            // Keep the Correct Pitch reference (see NotePitch).
            newSources.push_back(NotePitch::applyEdit(
                *note, *project, oldSources.back(), oldMidiNotes.back(),
                baseline + newTiltMean));
            note->markDirty();
          }
        }

        if (owner_.undoManager)
          owner_.undoManager->addAction(std::make_unique<TiltResetAction>(
              selectedNotes, TiltResetAction::TiltSide::Right,
              oldTilts, oldMidiNotes,
              [project, selectedNotes]()
              { rebuildProjectForNotes(project, selectedNotes); },
              oldSources, newSources));

        rebuildAndNotify();
        return;
      }
    }
  }

  // Check if double-clicking on a note
  Note *note = owner_.findNoteAt(worldX, worldY);

  if (note)
  {
    auto snapForDoubleClick = [&owner_ = owner_](float midi)
    {
      return ScaleUtils::snapMidiToSemitone(
          midi, owner_.pitchReferenceHz);
    };

    if (note->isSelected())
    {
      auto selectedNotes = project->getSelectedNotes();
      if (selectedNotes.size() > 1)
      {
        std::vector<Note *> notesToSnap;
        std::vector<float> oldMidis;
        std::vector<float> oldOffsets;
        std::vector<float> newMidis;
        std::vector<float> oldSources;
        std::vector<float> newSources;

        notesToSnap.reserve(selectedNotes.size());
        oldMidis.reserve(selectedNotes.size());
        oldOffsets.reserve(selectedNotes.size());
        newMidis.reserve(selectedNotes.size());

        for (auto *selected : selectedNotes)
        {
          if (!selected || selected->isRest())
            continue;

          float oldMidi = selected->getMidiNote();
          float oldOffset = selected->getPitchOffset();
          float adjustedMidi = oldMidi + oldOffset;
          float snappedMidi = snapForDoubleClick(adjustedMidi);

          if (std::abs(snappedMidi - adjustedMidi) <= 0.001f)
            continue;

          notesToSnap.push_back(selected);
          oldMidis.push_back(oldMidi);
          oldOffsets.push_back(oldOffset);
          newMidis.push_back(snappedMidi);
          oldSources.push_back(selected->getLastNonMacroMidiNote());
          newSources.push_back(NotePitch::sourceAfterEdit(
              *project, *selected, selected->getLastNonMacroMidiNote(), oldMidi,
              snappedMidi));
        }

        if (!notesToSnap.empty())
        {
          if (owner_.undoManager)
          {
            auto action =
                std::make_unique<MultiNoteSnapToSemitoneAction>(
                    notesToSnap, oldMidis, oldOffsets, newMidis,
                    [project](const std::vector<Note *> &notes)
                    {
                      rebuildProjectForNotes(project, notes);
                    },
                    oldSources, newSources);
            owner_.undoManager->addAction(std::move(action));
          }

          for (size_t i = 0; i < notesToSnap.size(); ++i)
          {
            NotePitch::restore(*notesToSnap[i], newMidis[i], newSources[i]);
            notesToSnap[i]->setPitchOffset(0.0f);
            notesToSnap[i]->markDirty();
          }

          rebuildAndNotify();
        }
        return;
      }
    }

    // Snap single note pitch
    float oldMidi = note->getMidiNote();
    float oldOffset = note->getPitchOffset();
    float adjustedMidi = oldMidi + oldOffset;
    float snappedMidi = snapForDoubleClick(adjustedMidi);

    if (std::abs(snappedMidi - adjustedMidi) > 0.001f)
    {
      const float oldSource = note->getLastNonMacroMidiNote();
      const float newSource =
          NotePitch::sourceAfterEdit(*project, *note, oldSource, oldMidi, snappedMidi);
      if (owner_.undoManager)
      {
        auto action =
            std::make_unique<NoteSnapToSemitoneAction>(
                note, oldMidi, oldOffset, snappedMidi,
                [project](Note *changedNote)
                { rebuildProjectForNotes(project, {changedNote}); },
                oldSource, newSource);
        owner_.undoManager->addAction(std::move(action));
      }

      NotePitch::restore(*note, snappedMidi, newSource);
      note->setPitchOffset(0.0f);
      note->markDirty();
      rebuildAndNotify();
    }
  }
}

bool SelectHandler::isActive() const
{
  return isDragging || isBoundaryDragging || isDeltaScaleDragging ||
         isDeltaOffsetDragging ||
         (owner_.pitchToolController &&
          owner_.pitchToolController->isDragging()) ||
         owner_.boxSelector->isSelecting() ||
         owner_.pitchEditor->isDraggingMultiNotes();
}

void SelectHandler::cancel()
{
  if (isBoundaryDragging)
  {
    if (boundaryNote)
      boundaryNote->clearTimingPreview();
    if (boundaryNeighbour)
      boundaryNeighbour->clearTimingPreview();
    isBoundaryDragging = false;
    boundaryNote = nullptr;
    boundaryNeighbour = nullptr;
    boundaryBeforeStates.clear();
    boundaryCurrentDelta = 0;
  }
  if (isDragging && draggedNote)
  {
    restoreDragBasePreview();
    draggedNote->setPitchOffset(0.0f);
    isDragging = false;
    draggedNote = nullptr;
    dragPreviewStartFrame = -1;
    dragPreviewEndFrame = -1;
    dragPreviewWeights.clear();
    dragBasePitchSnapshot.clear();
    dragF0Snapshot.clear();
  }
  if (owner_.onNoteDragAuditionFinished)
    owner_.onNoteDragAuditionFinished();
  if (isDeltaScaleDragging)
  {
    auto *project = owner_.project;
    if (project)
    {
      auto &audioData = project->getAudioData();
      for (const auto &edit : deltaScaleEdits)
      {
        if (edit.idx >= 0 &&
            edit.idx <
                static_cast<int>(audioData.deltaPitch.size()))
          audioData.deltaPitch[static_cast<size_t>(edit.idx)] =
              edit.oldDelta;
        if (edit.idx >= 0 &&
            edit.idx < static_cast<int>(audioData.f0.size()))
          audioData.f0[static_cast<size_t>(edit.idx)] = edit.oldF0;
      }
    }
    isDeltaScaleDragging = false;
    deltaScaleTargetNotes.clear();
    deltaScaleEdits.clear();
  }
  if (isDeltaOffsetDragging)
  {
    auto *project = owner_.project;
    if (project)
    {
      auto &audioData = project->getAudioData();
      for (const auto &edit : deltaOffsetEdits)
      {
        if (edit.idx >= 0 &&
            edit.idx <
                static_cast<int>(audioData.deltaPitch.size()))
          audioData.deltaPitch[static_cast<size_t>(edit.idx)] =
              edit.oldDelta;
        if (edit.idx >= 0 &&
            edit.idx < static_cast<int>(audioData.f0.size()))
          audioData.f0[static_cast<size_t>(edit.idx)] = edit.oldF0;
      }
    }
    isDeltaOffsetDragging = false;
    deltaOffsetTargetNotes.clear();
    deltaOffsetEdits.clear();
  }
  owner_.repaint();
}

// --- Private helpers ---

void SelectHandler::beginBoundaryDrag(Note &note, bool startEdge, float worldX)
{
  auto *project = owner_.project;
  boundaryNote = &note;
  boundaryIsStart = startEdge;
  // A neighbour that shares this exact boundary (output and source, same
  // analysis chunk) gives its frames up; any other side is a gap of
  // unowned frames, where only this note moves.
  boundaryNeighbour = owner_.findContiguousNeighbour(note, !startEdge);
  boundaryDragStartWorldX = worldX;
  boundaryCurrentDelta = 0;
  boundaryBeforeStates.clear();
  boundaryBeforeStates.push_back(NoteBoundaryState::capture(note));
  if (boundaryNeighbour)
    boundaryBeforeStates.push_back(
        NoteBoundaryState::capture(*boundaryNeighbour));

  const int numFrames = project->getAudioData().getNumFrames();
  if (startEdge)
  {
    const int boundary = note.getStartFrame();
    const int srcBoundary = note.getSrcStartFrame();
    // Shrinking this note: it must keep at least one frame on both
    // timelines.
    boundaryMaxDelta = std::min(note.getEndFrame() - 1 - boundary,
                                note.getSrcEndFrame() - 1 - srcBoundary);
    if (boundaryNeighbour)
    {
      // Growing into the neighbour: it must keep one frame too.
      boundaryMinDelta =
          std::max(boundaryNeighbour->getStartFrame() + 1 - boundary,
                   boundaryNeighbour->getSrcStartFrame() + 1 - srcBoundary);
    }
    else
    {
      // Growing into the gap: stop at the nearest segment on either
      // timeline (touching is allowed, overlapping is not).
      int outputLimit = 0;
      int sourceLimit = 0;
      for (auto &other : project->getNotes())
      {
        if (&other == &note || other.isRest())
          continue;
        if (other.getEndFrame() <= boundary)
          outputLimit = std::max(outputLimit, other.getEndFrame());
        if (other.getSrcEndFrame() <= srcBoundary)
          sourceLimit = std::max(sourceLimit, other.getSrcEndFrame());
      }
      boundaryMinDelta = std::max(outputLimit - boundary,
                                  sourceLimit - srcBoundary);
    }
  }
  else
  {
    const int boundary = note.getEndFrame();
    const int srcBoundary = note.getSrcEndFrame();
    boundaryMinDelta = std::max(note.getStartFrame() + 1 - boundary,
                                note.getSrcStartFrame() + 1 - srcBoundary);
    if (boundaryNeighbour)
    {
      boundaryMaxDelta =
          std::min(boundaryNeighbour->getEndFrame() - 1 - boundary,
                   boundaryNeighbour->getSrcEndFrame() - 1 - srcBoundary);
    }
    else
    {
      int outputLimit = numFrames;
      int sourceLimit = numFrames;
      for (auto &other : project->getNotes())
      {
        if (&other == &note || other.isRest())
          continue;
        if (other.getStartFrame() >= boundary)
          outputLimit = std::min(outputLimit, other.getStartFrame());
        if (other.getSrcStartFrame() >= srcBoundary)
          sourceLimit = std::min(sourceLimit, other.getSrcStartFrame());
      }
      boundaryMaxDelta = std::min(outputLimit - boundary,
                                  sourceLimit - srcBoundary);
    }
  }

  isBoundaryDragging = true;
  owner_.repaint();
}

void SelectHandler::applyBoundaryPreview()
{
  if (!boundaryNote || boundaryBeforeStates.empty())
    return;

  const auto &before = boundaryBeforeStates.front();
  if (boundaryIsStart)
  {
    boundaryNote->setTimingPreviewStartFrame(
        static_cast<float>(before.startFrame + boundaryCurrentDelta));
    if (boundaryNeighbour && boundaryBeforeStates.size() > 1)
      boundaryNeighbour->setTimingPreviewEndFrame(static_cast<float>(
          boundaryBeforeStates[1].endFrame + boundaryCurrentDelta));
  }
  else
  {
    boundaryNote->setTimingPreviewEndFrame(
        static_cast<float>(before.endFrame + boundaryCurrentDelta));
    if (boundaryNeighbour && boundaryBeforeStates.size() > 1)
      boundaryNeighbour->setTimingPreviewStartFrame(static_cast<float>(
          boundaryBeforeStates[1].startFrame + boundaryCurrentDelta));
  }
}

void SelectHandler::rebuildAndNotify()
{
  PitchCurveProcessor::rebuildBaseFromNotes(*owner_.project);
  if (owner_.onPitchEdited)
    owner_.onPitchEdited();
  if (owner_.onPitchEditFinished)
    owner_.onPitchEditFinished();
  owner_.repaint();
}

bool SelectHandler::initDeltaDrag(
    float worldY,
    bool &isDraggingOut,
    float &dragStartYOut,
    std::vector<Note *> &targetNotesOut,
    std::vector<F0FrameEdit> &editsOut,
    int &minFrameOut,
    int &maxFrameOut)
{

  auto *project = owner_.project;
  if (!project)
    return false;

  isDraggingOut = true;
  dragStartYOut = worldY;
  targetNotesOut.clear();
  editsOut.clear();
  minFrameOut = std::numeric_limits<int>::max();
  maxFrameOut = std::numeric_limits<int>::min();

  auto &audioData = project->getAudioData();
  if (audioData.deltaPitch.size() < audioData.f0.size())
    audioData.deltaPitch.resize(audioData.f0.size(), 0.0f);

  auto selectedNotes = project->getSelectedNotes();
  std::unordered_set<int> seenFrames;
  for (auto *selected : selectedNotes)
  {
    if (!selected || selected->isRest())
      continue;
    targetNotesOut.push_back(selected);

    const int startFrame = std::max(0, selected->getStartFrame());
    const int endFrame = std::min(
        selected->getEndFrame(),
        static_cast<int>(audioData.deltaPitch.size()));
    for (int frame = startFrame; frame < endFrame; ++frame)
    {
      if (!seenFrames.insert(frame).second)
        continue;
      F0FrameEdit edit;
      edit.idx = frame;
      edit.oldDelta =
          audioData.deltaPitch[static_cast<size_t>(frame)];
      if (frame < static_cast<int>(audioData.f0.size()))
        edit.oldF0 = audioData.f0[static_cast<size_t>(frame)];
      if (frame < static_cast<int>(audioData.voicedMask.size()))
        edit.oldVoiced =
            audioData.voicedMask[static_cast<size_t>(frame)];
      else
        edit.oldVoiced = true;
      edit.newVoiced = edit.oldVoiced;
      editsOut.push_back(edit);
      minFrameOut = std::min(minFrameOut, frame);
      maxFrameOut = std::max(maxFrameOut, frame);
    }
  }

  if (editsOut.empty())
  {
    isDraggingOut = false;
    targetNotesOut.clear();
    return false;
  }

  return true;
}

void SelectHandler::prepareDragBasePreview()
{
  auto *project = owner_.project;
  if (!project || !draggedNote)
    return;

  auto &audioData = project->getAudioData();
  if (audioData.basePitch.empty() || audioData.f0.empty())
    return;

  auto range = computeBasePitchPreviewRange(
      project->getNotes(),
      static_cast<int>(audioData.basePitch.size()),
      [this](const Note &note)
      { return &note == draggedNote; });

  if (range.startFrame < 0 ||
      range.endFrame <= range.startFrame || range.weights.empty())
  {
    return;
  }

  dragPreviewStartFrame = range.startFrame;
  dragPreviewEndFrame = range.endFrame;
  dragPreviewWeights = std::move(range.weights);

  const int count = dragPreviewEndFrame - dragPreviewStartFrame;
  dragBasePitchSnapshot.resize(static_cast<size_t>(count));
  dragF0Snapshot.resize(static_cast<size_t>(count));

  for (int i = 0; i < count; ++i)
  {
    const int frame = dragPreviewStartFrame + i;
    dragBasePitchSnapshot[static_cast<size_t>(i)] =
        audioData.basePitch[static_cast<size_t>(frame)];
    dragF0Snapshot[static_cast<size_t>(i)] =
        audioData.f0[static_cast<size_t>(frame)];
  }

  lastDragPitchOffset = 0.0f;
}

void SelectHandler::applyDragBasePreview(float pitchOffsetSemitones)
{
  if (std::abs(pitchOffsetSemitones - lastDragPitchOffset) < 0.0001f)
    return;

  lastDragPitchOffset = pitchOffsetSemitones;
  auto *project = owner_.project;
  if (!project || dragPreviewStartFrame < 0 ||
      dragPreviewEndFrame <= dragPreviewStartFrame ||
      dragPreviewWeights.empty() || dragBasePitchSnapshot.empty())
    return;

  auto &audioData = project->getAudioData();
  const int count = dragPreviewEndFrame - dragPreviewStartFrame;

  if (audioData.basePitch.size() <
      static_cast<size_t>(dragPreviewEndFrame))
    return;

  if (audioData.baseF0.size() < audioData.basePitch.size())
    audioData.baseF0.resize(audioData.basePitch.size(), 0.0f);

  for (int i = 0; i < count; ++i)
  {
    const int frame = dragPreviewStartFrame + i;
    const float baseMidi =
        dragBasePitchSnapshot[static_cast<size_t>(i)] +
        pitchOffsetSemitones *
            dragPreviewWeights[static_cast<size_t>(i)];
    audioData.basePitch[static_cast<size_t>(frame)] = baseMidi;
    audioData.baseF0[static_cast<size_t>(frame)] =
        midiToFreq(baseMidi);

    const float deltaMidi =
        (frame < static_cast<int>(audioData.deltaPitch.size()))
            ? audioData.deltaPitch[static_cast<size_t>(frame)]
            : 0.0f;
    if (frame < static_cast<int>(audioData.voicedMask.size()) &&
        !audioData.voicedMask[static_cast<size_t>(frame)])
    {
      audioData.f0[static_cast<size_t>(frame)] = 0.0f;
    }
    else
    {
      audioData.f0[static_cast<size_t>(frame)] =
          midiToFreq(baseMidi + deltaMidi);
    }
  }
}

void SelectHandler::restoreDragBasePreview()
{
  auto *project = owner_.project;
  if (!project || dragPreviewStartFrame < 0 ||
      dragPreviewEndFrame <= dragPreviewStartFrame ||
      dragBasePitchSnapshot.empty() || dragF0Snapshot.empty())
    return;

  auto &audioData = project->getAudioData();
  const int count = dragPreviewEndFrame - dragPreviewStartFrame;
  if (audioData.basePitch.size() <
      static_cast<size_t>(dragPreviewEndFrame))
    return;

  for (int i = 0; i < count; ++i)
  {
    const int frame = dragPreviewStartFrame + i;
    audioData.basePitch[static_cast<size_t>(frame)] =
        dragBasePitchSnapshot[static_cast<size_t>(i)];
    if (frame < static_cast<int>(audioData.baseF0.size()))
      audioData.baseF0[static_cast<size_t>(frame)] = midiToFreq(
          audioData.basePitch[static_cast<size_t>(frame)]);
    audioData.f0[static_cast<size_t>(frame)] =
        dragF0Snapshot[static_cast<size_t>(i)];
  }
  lastDragPitchOffset = 0.0f;
}
