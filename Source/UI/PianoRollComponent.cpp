#include "PianoRollComponent.h"
#include <map>
#include "../Utils/PitchMacroScope.h"
#include "../Utils/AppLogger.h"
#include "../Utils/ViewStateDiagnostics.h"
#include "../Undo/AmplitudeAction.h"
#include "../Undo/InspectorEditAction.h"
#include "../Utils/BasePitchCurve.h"
#include "../Utils/CurveResampler.h"
#include "../Utils/Constants.h"
#include "../Utils/Localization.h"
#include "../Utils/UI/TimecodeFont.h"
#include "../Utils/UI/Theme.h"
#include "../Utils/PitchCurveProcessor.h"
#include "../Utils/ScaleUtils.h"
#include "../Utils/NotePitch.h"
#include "../Utils/HarmonyUtils.h"
#include "../Utils/TimingRegionUtils.h"
#include "PianoRoll/PianoRollViewHelpers.h"
#include "PianoRoll/VisualWaveformEnvelope.h"
#include "PianoRoll/States/LoopDragHandler.h"
#include "PianoRoll/States/SelectHandler.h"
#include "PianoRoll/States/SplitHandler.h"
#include "PianoRoll/States/PitchDrawingHandler.h"
#include "PianoRoll/States/TimingHandler.h"
#include "Components/PitchPopupMenu.h"
#include "Components/CanvasPopupMenu.h"
#include "BinaryData.h"
#include <array>
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace
{
  juce::Image createSplitCursorImage()
  {
    auto image = juce::ImageFileFormat::loadFrom(
        BinaryData::splitcursor_png,
        static_cast<size_t>(BinaryData::splitcursor_pngSize));
    return image.rescaled(image.getWidth() / 2, image.getHeight() / 2,
                          juce::Graphics::highResamplingQuality);
  }

  juce::Image createMergeCursorImage()
  {
    auto image = juce::ImageFileFormat::loadFrom(
        BinaryData::mergecursor_png,
        static_cast<size_t>(BinaryData::mergecursor_pngSize));
    return image.rescaled(image.getWidth() / 2, (image.getHeight() + 1) / 2,
                          juce::Graphics::highResamplingQuality);
  }

  using pianoRollView::getScaleAccentColour;
  using pianoRollView::isBlackKey;
  using pianoRollView::ScaleToneState;
  using pianoRollView::getScaleToneState;
  using pianoRollView::isMultipleOf;

  int normalizeTimelineBeatDenominator(int denominator)
  {
    denominator = juce::jlimit(1, 32, denominator);
    int normalized = 1;
    while (normalized < denominator)
      normalized <<= 1;
    const int lower = normalized >> 1;
    if (lower >= 1 && (denominator - lower) < (normalized - denominator))
      normalized = lower;
    return juce::jlimit(1, 32, normalized);
  }

  double gridDivisionToQuarterNotes(TimelineGridDivision division)
  {
    switch (division)
    {
    case TimelineGridDivision::Whole:
      return 4.0;
    case TimelineGridDivision::Half:
      return 2.0;
    case TimelineGridDivision::Quarter:
      return 1.0;
    case TimelineGridDivision::Eighth:
      return 0.5;
    case TimelineGridDivision::Sixteenth:
      return 0.25;
    case TimelineGridDivision::ThirtySecond:
      return 0.125;
    }
    return 1.0;
  }

  struct NoteEditState
  {
    float midiNote;
    float pitchOffset;
    float volumeDb;
    float formantShift;
    float tiltLeft;
    float tiltRight;
    float vibrato;
    float pitchDrift;
    int smoothLeftFrames;
    int smoothRightFrames;
    float deltaScale;
    float deltaOffset;
    std::vector<float> bakedDeltaPitch;
    std::vector<float> deltaPitch;
    float correctionSource; // Correct Pitch reference (the sung pitch)

    static NoteEditState capture(const Note& note)
    {
      return {note.getMidiNote(), note.getPitchOffset(), note.getVolumeDb(), note.getFormantShift(),
              note.getTiltLeft(), note.getTiltRight(), note.getVibrato(), note.getPitchDrift(),
              note.getSmoothLeftFrames(), note.getSmoothRightFrames(),
              note.getDeltaScale(), note.getDeltaOffset(),
              note.getBakedDeltaPitch(), note.getDeltaPitch(),
              note.getLastNonMacroMidiNote()};
    }

    static NoteEditState defaultsFor(const Note& note)
    {
      return {note.getOriginalMidiNote(), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f,
              0, 0, 1.0f, 0.0f, {}, note.getOriginalDeltaPitch(),
              note.getOriginalMidiNote()};
    }

    void applyTo(Note& note) const
    {
      NotePitch::restore(note, midiNote, correctionSource);
      note.setPitchOffset(pitchOffset);
      note.setVolumeDb(volumeDb);
      note.setFormantShift(formantShift);
      note.setTiltLeft(tiltLeft);
      note.setTiltRight(tiltRight);
      note.setVibrato(vibrato);
      note.setPitchDrift(pitchDrift);
      note.setSmoothLeftFrames(smoothLeftFrames);
      note.setSmoothRightFrames(smoothRightFrames);
      note.setDeltaScale(deltaScale);
      note.setDeltaOffset(deltaOffset);
      note.setBakedDeltaPitch(bakedDeltaPitch);
      note.setDeltaPitch(deltaPitch);
      note.markDirty();
      note.markSynthDirty();
    }
  };

  // Note::deltaPitch is only the active contour when the note has no
  // analysed originalDeltaPitch (legacy projects). Otherwise it is a scratch
  // copy that stays empty after a fresh scan and is filled from the global
  // curve when a drag starts, so comparing it to the original would flag
  // every untouched note as pitch-edited. Real contour edits live in
  // bakedDeltaPitch, which is compared separately.
  bool hasUnrenderedDeltaEdit(const Note& note, const NoteEditState& current,
                              const NoteEditState& defaults)
  {
    if (note.hasOriginalDeltaPitch())
      return false;
    return current.deltaPitch != defaults.deltaPitch;
  }

  bool hasPitchEdits(const Note& note)
  {
    const auto current = NoteEditState::capture(note);
    const auto defaults = NoteEditState::defaultsFor(note);
    return current.midiNote != defaults.midiNote ||
           current.pitchOffset != defaults.pitchOffset ||
           current.tiltLeft != defaults.tiltLeft ||
           current.tiltRight != defaults.tiltRight ||
           current.vibrato != defaults.vibrato ||
           current.pitchDrift != defaults.pitchDrift ||
           current.smoothLeftFrames != defaults.smoothLeftFrames ||
           current.smoothRightFrames != defaults.smoothRightFrames ||
           current.deltaScale != defaults.deltaScale ||
           current.deltaOffset != defaults.deltaOffset ||
           current.bakedDeltaPitch != defaults.bakedDeltaPitch ||
           hasUnrenderedDeltaEdit(note, current, defaults);
  }

  bool hasFormantEdits(const Note& note) { return note.getFormantShift() != 0.0f; }
  bool hasAmplitudeEdits(const Note& note) { return note.getVolumeDb() != 0.0f; }
  bool hasTimingEdits(const Note& note)
  {
    return note.getStartFrame() != note.getSrcStartFrame() ||
           note.getEndFrame() != note.getSrcEndFrame();
  }

  class ResetNoteEditsAction final : public UndoableAction
  {
  public:
    ResetNoteEditsAction(Project& project, std::vector<Note*> notes,
                         bool pitch, bool formant, bool amplitude,
                         juce::String name, std::unique_ptr<UndoableAction> timing = {})
        : project(project), notes(std::move(notes)), name(std::move(name)),
          timing(std::move(timing))
    {
      before.reserve(this->notes.size());
      after.reserve(this->notes.size());
      for (const auto* note : this->notes)
      {
        before.push_back(NoteEditState::capture(*note));
        auto state = pitch ? NoteEditState::defaultsFor(*note) : before.back();
        state.formantShift = formant ? 0.0f : before.back().formantShift;
        state.volumeDb = amplitude ? 0.0f : before.back().volumeDb;
        after.push_back(std::move(state));
      }
    }

    void undo() override { if (timing) timing->undo(); apply(before); }
    void redo() override { apply(after); if (timing) timing->redo(); }
    juce::String getName() const override { return name; }

  private:
    void apply(const std::vector<NoteEditState>& states)
    {
      int dirtyStart = std::numeric_limits<int>::max();
      int dirtyEnd = std::numeric_limits<int>::min();
      for (size_t i = 0; i < notes.size() && i < states.size(); ++i)
      {
        if (!notes[i])
          continue;
        states[i].applyTo(*notes[i]);
        dirtyStart = std::min(dirtyStart, notes[i]->getStartFrame());
        dirtyEnd = std::max(dirtyEnd, notes[i]->getEndFrame());
      }
      project.setModified(true);
      PitchCurveProcessor::rebuildBaseFromNotes(project);
      // Same range the edit and its undo mark (Project::markNoteEditDirtyRange).
      project.markNoteEditDirtyRange(dirtyStart, dirtyEnd);
    }

    Project& project;
    std::vector<Note*> notes;
    std::vector<NoteEditState> before;
    std::vector<NoteEditState> after;
    juce::String name;
    std::unique_ptr<UndoableAction> timing;
  };

  // VariAudio's Delete Segments: the segment leaves the editor and its
  // audio returns to the pristine original. The note itself stays in the
  // list, flagged deleted, with every edit reset - so the existing restore
  // path (a dirty, neutral note is restored from the original waveform by
  // the synthesizer, PSOLA and BigVGAN alike) does the audio side, and
  // undo only restores the captured edit state and clears the flag.
  class NoteDeleteAction final : public UndoableAction
  {
  public:
    NoteDeleteAction(Project& project, std::vector<Note*> notes,
                     std::unique_ptr<UndoableAction> timing)
        : project(project), notes(std::move(notes)), timing(std::move(timing))
    {
      before.reserve(this->notes.size());
      for (const auto* note : this->notes)
        before.push_back(NoteEditState::capture(*note));
    }

    void undo() override
    {
      if (timing)
        timing->undo();
      apply(before, false);
    }
    void redo() override
    {
      applyDeleted();
      if (timing)
        timing->redo();
    }
    juce::String getName() const override { return "Delete Segments"; }

  private:
    void applyDeleted()
    {
      int dirtyStart = std::numeric_limits<int>::max();
      int dirtyEnd = std::numeric_limits<int>::min();
      for (auto* note : notes)
      {
        if (!note)
          continue;
        NoteEditState::defaultsFor(*note).applyTo(*note);
        note->setDeleted(true);
        note->setSelected(false);
        dirtyStart = std::min(dirtyStart, note->getStartFrame());
        dirtyEnd = std::max(dirtyEnd, note->getEndFrame());
      }
      project.setModified(true);
      PitchCurveProcessor::rebuildBaseFromNotes(project);
      // Same range the edit and its undo mark (Project::markNoteEditDirtyRange).
      project.markNoteEditDirtyRange(dirtyStart, dirtyEnd);
    }

    void apply(const std::vector<NoteEditState>& states, bool deleted)
    {
      int dirtyStart = std::numeric_limits<int>::max();
      int dirtyEnd = std::numeric_limits<int>::min();
      for (size_t i = 0; i < notes.size() && i < states.size(); ++i)
      {
        if (!notes[i])
          continue;
        states[i].applyTo(*notes[i]);
        notes[i]->setDeleted(deleted);
        dirtyStart = std::min(dirtyStart, notes[i]->getStartFrame());
        dirtyEnd = std::max(dirtyEnd, notes[i]->getEndFrame());
      }
      project.setModified(true);
      PitchCurveProcessor::rebuildBaseFromNotes(project);
      project.markNoteEditDirtyRange(dirtyStart, dirtyEnd);
    }

    Project& project;
    std::vector<Note*> notes;
    std::vector<NoteEditState> before;
    std::unique_ptr<UndoableAction> timing;
  };
}

PianoRollComponent::PianoRollComponent()
    : splitMouseCursor(createSplitCursorImage(), 10, 8),
      mergeMouseCursor(createMergeCursorImage(), 10, 8)
{
  // Initialize modular components
  coordMapper = std::make_unique<CoordinateMapper>();
  pianoKeysRenderer = std::make_unique<PianoKeysRenderer>();
  gridRenderer = std::make_unique<GridRenderer>();
  timelineRenderer = std::make_unique<TimelineRenderer>();
  waveformBackgroundRenderer = std::make_unique<WaveformBackgroundRenderer>();
  noteRenderer = std::make_unique<NoteRenderer>();
  pitchCurveRenderer = std::make_unique<PitchCurveRenderer>();
  // Track mode draws inactive regions with their own renderer instances. They
  // get no interaction handlers, so drags, hovers and selections on the
  // active region can never show up in them.
  previewNoteRenderer = std::make_unique<NoteRenderer>();
  previewCurveRenderer = std::make_unique<PitchCurveRenderer>();
  previewNoteRenderer->setGreyscale(false);
  scrollZoomController = std::make_unique<ScrollZoomController>();
  pitchEditor = std::make_unique<PitchEditor>();
  boxSelector = std::make_unique<BoxSelector>();
  noteSplitter = std::make_unique<NoteSplitter>();
  pitchToolHandles = std::make_unique<PitchToolHandles>();
  pitchToolController = std::make_unique<PitchToolController>();
  interactionContext = std::make_unique<PianoRollInteractionContext>(*this);

  // Initialize interaction handlers
  loopDragHandler_ = std::make_unique<LoopDragHandler>(*this);
  selectHandler_ = std::make_unique<SelectHandler>(*this);
  splitHandler_ = std::make_unique<SplitHandler>(*this);
  pitchDrawingHandler_ = std::make_unique<PitchDrawingHandler>(*this);
  timingHandler_ = std::make_unique<TimingHandler>(*this);
  currentHandler_ = selectHandler_.get();

  // Wire up components
  pianoKeysRenderer->setCoordinateMapper(coordMapper.get());
  gridRenderer->setCoordinateMapper(coordMapper.get());
  timelineRenderer->setCoordinateMapper(coordMapper.get());
  waveformBackgroundRenderer->setCoordinateMapper(coordMapper.get());
  waveformBackgroundRenderer->setPitchToolController(pitchToolController.get());
  // Lets the waveform renderer request a full-quality rebuild once a zoom settles.
  waveformBackgroundRenderer->onRepaintRequested = [this] { repaint(); };
  noteRenderer->setCoordinateMapper(coordMapper.get());
  noteRenderer->setSelectHandler(selectHandler_.get());
  noteRenderer->setSplitHandler(splitHandler_.get());
  noteRenderer->setPitchEditor(pitchEditor.get());
  noteRenderer->setPitchToolController(pitchToolController.get());
  noteRenderer->setBoxSelector(boxSelector.get());
  pitchCurveRenderer->setCoordinateMapper(coordMapper.get());
  previewNoteRenderer->setCoordinateMapper(coordMapper.get());
  previewCurveRenderer->setCoordinateMapper(coordMapper.get());
  pitchCurveRenderer->setSelectHandler(selectHandler_.get());
  pitchCurveRenderer->setPitchEditor(pitchEditor.get());
  scrollZoomController->setCoordinateMapper(coordMapper.get());
  pitchEditor->setCoordinateMapper(coordMapper.get());
  noteSplitter->setCoordinateMapper(coordMapper.get());

  // Setup scrollZoomController callbacks
  scrollZoomController->onRepaintNeeded = [this]()
  { repaint(); };
  scrollZoomController->onZoomChanged = [this](float pps)
  {
    if (onZoomChanged)
      onZoomChanged(pps);
  };
  scrollZoomController->onScrollChanged = [this](double x)
  {
    if (onScrollChanged)
      onScrollChanged(x);
  };

  // Setup pitchEditor callbacks
  pitchEditor->onNoteSelected = [this](Note *note)
  {
    if (onNoteSelected)
      onNoteSelected(note);
  };
  pitchEditor->onPitchEdited = [this]()
  {
    repaint();
    if (onPitchEdited)
      onPitchEdited();
  };
  pitchEditor->onPitchEditFinished = [this]()
  {
    if (onPitchEditFinished)
      onPitchEditFinished();
  };
  pitchEditor->onBasePitchCacheInvalidated = [this]()
  {
    invalidateBasePitchCache();
  };

  // Setup pitchToolController callbacks
  pitchToolController->onPitchEdited = [this]()
  {
    invalidateWaveformCache();
    updatePitchToolHandlesFromSelection();
    updatePreviewButtonBounds();
    repaint();
    if (onPitchEdited)
      onPitchEdited();
  };

  pitchToolController->onAmplitudeEdited = [this]()
  {
    invalidateWaveformCache();
    updatePitchToolHandlesFromSelection();
    updatePreviewButtonBounds();
    repaint();
    if (onAmplitudeEdited) onAmplitudeEdited();
  };

  // Setup noteSplitter callbacks
  noteSplitter->onNoteSplit = [this]()
  {
    invalidateBasePitchCache();
    repaint();
  };

  addAndMakeVisible(horizontalScrollBar);
  addAndMakeVisible(verticalScrollBar);

  // Use scrollZoomController's scrollbars
  addAndMakeVisible(scrollZoomController->getHorizontalScrollBar());
  addAndMakeVisible(scrollZoomController->getVerticalScrollBar());

  horizontalScrollBar.addListener(this);
  verticalScrollBar.addListener(this);

  // Style scrollbars to match theme
  styleCanvasScrollBar(horizontalScrollBar);
  styleCanvasScrollBar(verticalScrollBar);

  // Set initial scroll range
  verticalScrollBar.setRangeLimits(0, (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) *
                                          pixelsPerSemitone);
  verticalScrollBar.setCurrentRange(0, 500);

  // Default view centered on C3-C4 (MIDI 48-60)
  centerOnPitchRange(48.0f, 60.0f);

  // Enable keyboard focus for shortcuts
  setWantsKeyboardFocus(true);
  setMouseClickGrabsKeyboardFocus(true);

  // No extra controls here; overview lives outside the piano roll.
  int previewImageSize = 0;
  if (const auto *previewImageData =
          BinaryData::getNamedResource("preview_png", previewImageSize))
  {
    previewButton.setImage(
        juce::ImageFileFormat::loadFrom(previewImageData, previewImageSize));
    previewButtonWidth = std::max(1, previewButton.getWidth());
    previewButtonHeight = std::max(1, previewButton.getHeight());
  }
  previewButton.setTooltip(TR("tooltip.context_audition"));
  previewButton.setVisible(false);
  previewButton.onClick = [this]()
  {
    if (hoveredNote)
      triggerPreviewForNote(*hoveredNote);
  };
  addAndMakeVisible(previewButton);

  int resetImageSize = 0;
  if (const auto *resetImageData =
          BinaryData::getNamedResource("reset_png", resetImageSize))
  {
    resetButton.setImage(
        juce::ImageFileFormat::loadFrom(resetImageData, resetImageSize));
    resetButtonWidth = std::max(1, resetButton.getWidth());
    resetButtonHeight = std::max(1, resetButton.getHeight());
  }
  resetButton.setTooltip(TR("tooltip.restore_original"));
  resetButton.setVisible(false);
  resetButton.onClick = [this]()
  {
    if (hoveredNote)
      showResetMenu(*hoveredNote);
  };
  addAndMakeVisible(resetButton);

  // Batch 3: freehand drawing commits on stroke release; this is the
  // follow-up the removed confirmation panel's Apply used to run.
  if (pitchDrawingHandler_)
    pitchDrawingHandler_->onDrawingCommitted = [this]
    {
      invalidateBasePitchCache();
      if (onPitchEdited)
        onPitchEdited();
      if (onPitchEditCommitted)
        onPitchEditCommitted();
    };
}

PianoRollComponent::~PianoRollComponent()
{
  horizontalScrollBar.removeListener(this);
  verticalScrollBar.removeListener(this);
}

int PianoRollComponent::getVisibleContentWidth() const
{
  constexpr int verticalScrollBarSize = APP_SCROLLBAR_THICKNESS;
  return std::max(0, getWidth() - pianoKeysWidth - verticalScrollBarSize);
}

int PianoRollComponent::getVisibleContentHeight() const
{
  constexpr int horizontalScrollBarSize = APP_SCROLLBAR_THICKNESS;
  return std::max(0, getHeight() - headerHeight -
                         (showHorizontalScrollBar ? horizontalScrollBarSize : 0));
}

void PianoRollComponent::setHorizontalScrollBarVisible(bool shouldShow)
{
  if (showHorizontalScrollBar == shouldShow)
    return;

  showHorizontalScrollBar = shouldShow;
  horizontalScrollBar.setVisible(showHorizontalScrollBar);
  resized();
  repaint();
}

void PianoRollComponent::paint(juce::Graphics &g)
{
  updatePitchToolHandlesFromSelection();

  // Background (solid to keep grid clean)
  g.fillAll(APP_COLOR_BACKGROUND);
  g.setColour(juce::Colour(0xFF232323u));
  g.fillRect(0, 0, getWidth(), headerHeight);

  const int horizontalScrollBarSize =
      showHorizontalScrollBar ? APP_SCROLLBAR_THICKNESS : 0;
  constexpr int verticalScrollBarSize = APP_SCROLLBAR_THICKNESS;
  auto contentBounds = getLocalBounds();

  g.setColour(APP_COLOR_SCROLLBAR_TRACK);
  g.fillRect(getWidth() - verticalScrollBarSize, 0, verticalScrollBarSize,
             headerHeight);
  g.fillRect(getWidth() - verticalScrollBarSize, headerHeight,
             verticalScrollBarSize,
             getHeight() - headerHeight - horizontalScrollBarSize);
  if (showHorizontalScrollBar)
  {
    g.fillRect(0, getHeight() - horizontalScrollBarSize, pianoKeysWidth,
               horizontalScrollBarSize);
    g.fillRect(pianoKeysWidth, getHeight() - horizontalScrollBarSize,
               getWidth() - pianoKeysWidth - verticalScrollBarSize,
               horizontalScrollBarSize);
    g.fillRect(getWidth() - verticalScrollBarSize,
               getHeight() - horizontalScrollBarSize,
               verticalScrollBarSize, horizontalScrollBarSize);
  }

  // Create clipping region for main area (below timelines)
  auto mainArea = contentBounds
                      .withTrimmedLeft(pianoKeysWidth)
                      .withTrimmedTop(headerHeight)
                      .withTrimmedBottom(horizontalScrollBarSize)
                      .withTrimmedRight(verticalScrollBarSize);

  // Draw row backgrounds first, then waveform, then grid lines/content.
  {
    juce::Graphics::ScopedSaveState saveState(g);
    g.reduceClipRegion(mainArea);
    g.setOrigin(pianoKeysWidth - static_cast<int>(scrollX),
                headerHeight - static_cast<int>(scrollY));
    drawGrid(g, true, false);
  }

  {
    juce::Graphics::ScopedSaveState saveState(g);
    g.reduceClipRegion(mainArea);
    drawBackgroundWaveform(g, mainArea);
  }

  // Draw scrolled content (grid lines, notes, pitch curves, handles)
  {
    juce::Graphics::ScopedSaveState saveState(g);
    g.reduceClipRegion(mainArea);
    g.setOrigin(pianoKeysWidth - static_cast<int>(scrollX),
                headerHeight - static_cast<int>(scrollY));

    drawGrid(g, false, true);
    drawRegionPreviews(g);
    drawInactiveRegionEdits(g, mainArea);
    drawPinnedTrackNotes(g, mainArea);
    drawAudioSourceRegionOverlay(g);
    drawLoopOverlay(g);

    // Track mode shows the active modification only through its region's
    // window; the rest of the take would sit on top of the other regions.
    std::optional<juce::Graphics::ScopedSaveState> trackClip;
    if (const auto span = getTrackModeActiveSpan())
    {
      trackClip.emplace(g);
      const float height =
          (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
      g.reduceClipRegion(juce::Rectangle<float>(
                             timeToX(span->first), 0.0f,
                             timeToX(span->second) - timeToX(span->first),
                             height)
                             .getSmallestIntegerContainer());
    }

    drawGameChunksDebugOverlay(g);
    drawNotes(g, NoteRenderPass::Body);
    drawNotes(g, NoteRenderPass::HoverShadow);
    drawNotes(g, NoteRenderPass::HoveredBody);
    drawPitchCurves(g);
    if (currentHandler_)
      currentHandler_->draw(g);
    drawNotes(g, NoteRenderPass::Overlay);
    drawGameValuesDebugOverlay(g);
    drawSelectionRect(g);

    // Draw pitch tool handles in world space (transform applied by g.setOrigin above)
    if (editMode == EditMode::Select && pitchToolHandles && !pitchToolHandles->isEmpty())
    {
      pitchToolHandles->draw(g);
    }
  }

  if (trackGestureActive && trackBoxSelecting) {
    const auto rect = juce::Rectangle<float>(trackGestureStart, trackGestureEnd);
    g.setColour(juce::Colours::white.withAlpha(0.05f)); g.fillRect(rect);
    g.setColour(juce::Colours::white.withAlpha(0.25f)); g.drawRect(rect);
  }
  // Draw timeline (above grid, scrolls horizontally)
  drawTimeline(g);
  drawLoopTimeline(g);

  // Timing boundaries use the full canvas height. Hide the stationary
  // playhead in Timing mode so it cannot be mistaken for an editable edge.
  if (editMode != EditMode::Timing || playbackActive)
  {
    float x = static_cast<float>(pianoKeysWidth) + timeToX(cursorTime) -
              static_cast<float>(scrollX);
    float cursorTop = static_cast<float>(headerHeight);
    float cursorBottom =
        static_cast<float>(getHeight() -
                           horizontalScrollBarSize); // Exclude scrollbar

    // Only draw if cursor is in visible area
    if (x >= pianoKeysWidth && x < getWidth() - verticalScrollBarSize)
    {
      g.setColour(APP_COLOR_PITCH_CURVE);
      g.fillRect(x - 0.5f, cursorTop, 1.0f, cursorBottom - cursorTop);
    }
  }

  // Draw piano keys
  drawPianoKeys(g);

  g.setColour(juce::Colour(0xFF0D0B0Bu));
  g.drawVerticalLine(pianoKeysWidth, 0.0f,
                     static_cast<float>(getHeight() - horizontalScrollBarSize));

  const auto canvasBorderBounds = getLocalBounds()
                                      .withTrimmedRight(verticalScrollBarSize)
                                      .withTrimmedBottom(horizontalScrollBarSize);
  g.setColour(juce::Colour(0xFF3C3C3Cu));
  g.drawRect(canvasBorderBounds, 1);
}

void PianoRollComponent::resized()
{
  auto bounds = getLocalBounds();
  const int horizontalScrollBarSize =
      showHorizontalScrollBar ? APP_SCROLLBAR_THICKNESS : 0;
  constexpr int verticalScrollBarSize = APP_SCROLLBAR_THICKNESS;

  if (showHorizontalScrollBar)
  {
    horizontalScrollBar.setBounds(
        pianoKeysWidth, bounds.getHeight() - horizontalScrollBarSize,
        bounds.getWidth() - pianoKeysWidth - verticalScrollBarSize,
        horizontalScrollBarSize);
  }
  else
  {
    horizontalScrollBar.setBounds({});
  }

  verticalScrollBar.setBounds(
      bounds.getWidth() - verticalScrollBarSize, headerHeight,
      verticalScrollBarSize,
      bounds.getHeight() - horizontalScrollBarSize - headerHeight);

  updateScrollBars();
  updatePreviewButtonBounds();

  // Batch 3.2 diagnostics (thinned): at most one line per second, and
  // only when the view values changed since the last logged line, so a
  // window drag does not flood the log but the state at the moment of a
  // resize-driven disappearance is on record.
  {
    const juce::int64 nowMs = juce::Time::currentTimeMillis();
    const bool changed =
        std::abs(scrollX - lastLoggedScrollX) > 0.01 ||
        std::abs(scrollY - lastLoggedScrollY) > 0.01 ||
        std::abs(static_cast<double>(pixelsPerSecond) -
                 lastLoggedPixelsPerSecond) > 0.01 ||
        std::abs(static_cast<double>(pixelsPerSemitone) -
                 lastLoggedPixelsPerSemitone) > 0.01;
    if (changed && nowMs - lastViewStateLogMs >= 1000)
    {
      lastViewStateLogMs = nowMs;
      lastLoggedScrollX = scrollX;
      lastLoggedScrollY = scrollY;
      lastLoggedPixelsPerSecond = pixelsPerSecond;
      lastLoggedPixelsPerSemitone = pixelsPerSemitone;
      logViewStateDiagnostics("resized");
    }
  }

  // Batch 4 fix (0.4.2): there is deliberately no automatic fit
  // here. Batch 3 fitted the view to the content once a project with
  // segments met a real size, but that was a misreading of the
  // original request (a smaller fixed vertical scale and a larger
  // default window, not a fit): the armed fit could also fire late -
  // on the track panel's slide or a window resize - and squash the
  // view the user had settled on. Opening now leaves zoom and scroll
  // exactly where the defaults / restored viewport put them; fitting
  // happens only when the user asks (zoom-to-full command, Alt+double
  // click) or when the recovery path refits a content-free view.
}

void PianoRollComponent::drawBackgroundWaveform(
    juce::Graphics &g, const juce::Rectangle<int> &visibleArea)
{
  // Cheap when unchanged; picks up a region resize restamping the span.
  waveformBackgroundRenderer->setProjectDrawRange(getTrackModeActiveSpan());
  waveformBackgroundRenderer->draw(g, visibleArea);
}

void PianoRollComponent::invalidateWaveformCache()
{
  waveformBackgroundRenderer->invalidateCache();
}

void PianoRollComponent::beginMacroCurvePreview(const std::vector<Note*>& notes)
{
  pitchCurveRenderer->beginMacroPreview(notes);
}

void PianoRollComponent::beginInactiveMacroPreview(
    const std::vector<TrackPitchMacroTarget>& targets)
{
  if (!trackViewMode || !regionPreviews || !inactiveMacroPreviews.empty()) return;
  for (const auto& region : *regionPreviews) {
    if (region.active || region.pinned || !region.project) continue;
    auto target = std::find_if(targets.begin(), targets.end(), [&](const auto& item)
        { return item.project == region.sourceProject; });
    if (target == targets.end() || (target->isValid && !target->isValid())) continue;
    InactiveMacroPreview preview;
    preview.project = region.project;
    preview.isValid = target->isValid;
    std::multimap<int, const Note*> sourceNotes;
    for (const auto& note : target->project->getNotes())
      sourceNotes.emplace(note.getStartFrame(), &note);
    for (auto& display : region.project->getNotes()) {
      const auto matches = sourceNotes.equal_range(display.getStartFrame() + region.sourceFirstFrame);
      for (auto it = matches.first; it != matches.second; ++it)
        if (it->second->getEndFrame() == display.getEndFrame() + region.sourceFirstFrame) {
          preview.bindings.push_back({&display, it->second,
                                     display.getMidiNote(), display.getPitchDrift()});
          break;
        }
    }
    inactiveMacroPreviews.push_back(std::move(preview));
  }
  lastInactiveMacroUpdate = 0.0;
}

void PianoRollComponent::endMacroCurvePreview()
{
  pitchCurveRenderer->endMacroPreview();
  for (auto& preview : inactiveMacroPreviews)
    for (const auto& binding : preview.bindings) {
      NotePitch::applyCorrection(*binding.display, binding.originalMidi);
      binding.display->setPitchDrift(binding.originalDrift);
    }
  inactiveMacroPreviews.clear();
  inactiveLayer = {};
}

void PianoRollComponent::invalidateBasePitchCache()
{
  pitchCurveRenderer->invalidateBasePitchCache();
}

void PianoRollComponent::drawGrid(juce::Graphics &g, bool drawRowBackgrounds,
                                  bool drawGridLines)
{
  GridRenderer::Params params;
  const bool scaleViewActive =
      selectedScaleMode != ScaleMode::None &&
      selectedScaleMode != ScaleMode::Chromatic;
  params.scaleMode = scaleViewActive
                         ? previewScaleMode.value_or(selectedScaleMode)
                         : selectedScaleMode;
  params.scaleRootNote = previewScaleRootNote.value_or(selectedScaleRootNote);
  params.pitchAxisOffsetSemitones =
      ScaleUtils::getReferenceOffsetSemitones(pitchReferenceHz);
  params.timelineDisplayMode = timelineDisplayMode;
  params.gridSeconds = getTimelineGridSeconds();
  params.beatSeconds = getTimelineBeatSeconds();
  params.barSeconds = getTimelineBarSeconds();
  params.timelineDuration = getTimelineDuration();
  params.componentWidth = getWidth();
  params.visibleContentWidth = getVisibleContentWidth();
  params.visibleContentHeight = getVisibleContentHeight();
  params.drawRowBackgrounds = drawRowBackgrounds;
  params.drawGridLines = drawGridLines;
  gridRenderer->draw(g, params);
}

void PianoRollComponent::drawAudioSourceRegionOverlay(juce::Graphics &g)
{
  if (trackViewMode) return;
  if (!project)
    return;

  const auto &audioData = project->getAudioData();
  const double duration = static_cast<double>(audioData.getDuration());
  if (audioData.waveform.getNumSamples() <= 0 || duration <= 0.0)
    return;

  const float height =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  auto drawRange = [&](double startSeconds, double endSeconds,
                       bool drawBoundaries) {
    startSeconds = std::max(0.0, startSeconds);
    endSeconds = std::max(startSeconds, endSeconds);
    if (endSeconds <= startSeconds)
      return;
    const float startX = timeToX(startSeconds);
    const float endX = timeToX(endSeconds);
    g.setColour(juce::Colours::white.withAlpha(0.04f));
    g.fillRect(startX, 0.0f, endX - startX, height);
    if (drawBoundaries) {
      g.setColour(juce::Colours::white.withAlpha(0.25f));
      g.fillRect(startX - 0.5f, 0.0f, 1.0f, height);
      g.fillRect(endX - 0.5f, 0.0f, 1.0f, height);
    }
  };

  if (!audioData.playbackRegionRanges.empty()) {
    for (const auto &[start, end] : audioData.playbackRegionRanges)
      drawRange(start, end, true);
  } else {
    // Standalone is one continuous source: shade all visible bars as its
    // region and do not show a false audio-end boundary in the canvas.
    const double visibleEndSeconds =
        xToTime(static_cast<float>(scrollX + getVisibleContentWidth()));
    drawRange(audioData.timelineOffsetSeconds,
              std::max(duration, visibleEndSeconds), false);
  }
}

void PianoRollComponent::setRegionPreviews(MainViewRegionPreviewList previews)
{
  regionPreviews = std::move(previews);
  waveformBackgroundRenderer->setRegionPreviews(
      withoutPinnedRegions(regionPreviews));
  regionPreviewsEndSeconds = 0.0;
  if (regionPreviews)
    for (const auto &region : *regionPreviews)
      regionPreviewsEndSeconds =
          std::max(regionPreviewsEndSeconds, region.endSeconds);

  // The pointer may now sit over a region that changed state.
  if (swallowGestureUntilMouseUp && !isMouseButtonDown())
    swallowGestureUntilMouseUp = false;

  updateScrollBars();
  repaint();
}

const MainViewRegionPreview *PianoRollComponent::findActiveRegionPreview() const
{
  if (!regionPreviews)
    return nullptr;
  for (const auto &region : *regionPreviews)
    if (region.active)
      return &region;
  return nullptr;
}

bool PianoRollComponent::previewContains(const MainViewRegionPreview &region,
                                         double projectSeconds) const
{
  // Previews are placed in host-timeline seconds; the canvas is in the active
  // modification's time.
  return region.contains(projectToTimeline(projectSeconds));
}

const MainViewRegionPreview* PianoRollComponent::findTrackRegionAtPointer(
    juce::Point<float> point, bool notesOnly) const
{
  if (!trackViewMode || !regionPreviews) return nullptr;
  const double hostTime = projectToTimeline(xToTime(point.x - pianoKeysWidth + scrollX));
  const float worldY = point.y - headerHeight + scrollY;
  const MainViewRegionPreview* background = nullptr;
  // Stable drawing order, with actual note hits before empty region space.
  // The routing/bound-region flag must not influence interaction priority.
  for (auto it = regionPreviews->rbegin(); it != regionPreviews->rend(); ++it) {
    const auto& region = *it;
    if (region.pinned || !region.contains(hostTime)) continue;
    if (!background) background = &region;
    const bool live = region.sourceProject && region.sourceProject == project;
    const Project* display = live ? project : region.project.get();
    if (!display) continue;
    const double offset = region.projectHostOffsetSeconds -
        (live ? framesToSeconds(region.sourceFirstFrame) : 0.0);
    for (const auto& note : display->getNotes()) {
      if (note.isRest()) continue;
      const double start = framesToSeconds(note.getVisualStartFrame()) + offset;
      const double end = framesToSeconds(note.getVisualEndFrame()) + offset;
      const float top = coordMapper->midiToY(note.getAdjustedMidiNote());
      if (hostTime >= start && hostTime < end && worldY >= top && worldY < top + pixelsPerSemitone)
        return &region;
    }
  }
  return notesOnly ? nullptr : background;
}

bool PianoRollComponent::prepareTrackPointer(juce::Point<float> point, bool notesOnly)
{
  if (!trackViewMode || !onInactiveRegionClicked || trackGestureActive || isMouseButtonDown()) return false;
  const float worldX = point.x - pianoKeysWidth + scrollX;
  const float worldY = point.y - headerHeight + scrollY;
  if (hoveredNote && pitchToolHandles && pitchToolHandles->containsLayoutPoint(worldX, worldY))
    return false;
  if (pitchDrawingHandler_ && pitchDrawingHandler_->hasAnchors()) return false;
  const auto* region = findTrackRegionAtPointer(point, notesOnly);
  if (!region) return false;
  const double offset = region->projectHostOffsetSeconds - framesToSeconds(region->sourceFirstFrame);
  const auto* boundWindow = findActiveRegionPreview();
  if (region->sourceProject == project && juce::approximatelyEqual(offset, projectToTimeline(0.0)) &&
      boundWindow && boundWindow->key == region->key)
    return false;
  const auto key = region->key;
  const auto* before = project;
  onInactiveRegionClicked(key);
  return before != project || !juce::approximatelyEqual(offset, projectToTimeline(0.0));
}

void PianoRollComponent::drawInactiveRegionEdits(
    juce::Graphics &g, const juce::Rectangle<int> &mainArea)
{
  if (!trackViewMode || !regionPreviews || regionPreviews->empty() ||
      mainArea.isEmpty() || pixelsPerSecond <= 0.0f)
    return;

  // Preserve the active region's waveform geometry with a light-centred grey
  // note gradient, then desaturate the remaining edits in the cached layer.
  // Playhead and hover repaints only blit it.
  InactiveLayerKey key;
  key.scrollX = scrollX;
  key.scrollY = scrollY;
  key.pixelsPerSecond = pixelsPerSecond;
  key.pixelsPerSemitone = pixelsPerSemitone;
  key.width = mainArea.getWidth();
  key.height = mainArea.getHeight();
  key.previews = regionPreviews.get();
  key.displayOffset = projectToTimeline(0.0);
  key.showDeltaPitch = showDeltaPitch;
  key.showBasePitch = showBasePitch;

  const double now = juce::Time::getMillisecondCounterHiRes();
  const bool updateMacro = !inactiveMacroPreviews.empty() &&
                          now - lastInactiveMacroUpdate >= 33.0;
  if (updateMacro) lastInactiveMacroUpdate = now;
  if (!inactiveLayer.isValid() || !(key == inactiveLayerKey) || updateMacro)
  {
    inactiveLayerKey = key;
    inactiveLayer = juce::Image(juce::Image::ARGB, key.width, key.height, true);
    juce::Graphics lg(inactiveLayer);

    const double visibleHostStart =
        projectToTimeline(scrollX / pixelsPerSecond);
    const double visibleHostEnd = projectToTimeline(
        (scrollX + key.width) / pixelsPerSecond);
    const float height =
        (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
    const double savedScrollX = coordMapper->getScrollX();

    for (const auto &region : *regionPreviews)
    {
      if (region.active || region.pinned || region.project == nullptr ||
          region.endSeconds <= visibleHostStart ||
          region.startSeconds >= visibleHostEnd)
        continue;

      // Draw the region's window as if the canvas were scrolled onto it: the
      // window project's zero sits at this canvas time.
      const double zero = timelineToProject(region.projectHostOffsetSeconds);
      const double localScrollX = scrollX - zero * pixelsPerSecond;
      coordMapper->setScrollX(localScrollX);

      juce::Graphics::ScopedSaveState state(lg);
      lg.addTransform(juce::AffineTransform::translation(
          static_cast<float>(-localScrollX), static_cast<float>(-scrollY)));
      const double windowStart =
          region.startSeconds - region.projectHostOffsetSeconds;
      const double windowEnd =
          region.endSeconds - region.projectHostOffsetSeconds;
      lg.reduceClipRegion(
          juce::Rectangle<float>(
              static_cast<float>(windowStart * pixelsPerSecond), 0.0f,
              static_cast<float>((windowEnd - windowStart) * pixelsPerSecond),
              height)
              .getSmallestIntegerContainer());

      auto* curveRenderer = previewCurveRenderer.get();
      auto macro = std::find_if(inactiveMacroPreviews.begin(), inactiveMacroPreviews.end(),
          [&](const auto& item) { return item.project == region.project; });
      if (macro != inactiveMacroPreviews.end() &&
          (!macro->isValid || macro->isValid())) {
        if (!macro->renderer) {
          macro->renderer = std::make_unique<PitchCurveRenderer>();
          macro->renderer->setCoordinateMapper(coordMapper.get());
          macro->renderer->setProject(region.project.get());
          std::vector<Note*> notes;
          for (const auto& binding : macro->bindings) notes.push_back(binding.display);
          macro->renderer->beginMacroPreview(notes);
        }
        for (const auto& binding : macro->bindings) {
          NotePitch::applyCorrection(*binding.display, binding.source->getMidiNote());
          binding.display->setPitchDrift(binding.source->getPitchDrift());
        }
        curveRenderer = macro->renderer.get();
      } else {
        previewCurveRenderer->setProject(region.project.get());
      }
      previewNoteRenderer->setProject(region.project.get());
      previewNoteRenderer->draw(lg, NoteRenderer::Pass::Body, false, getWidth());

      PitchCurveRenderer::Params params;
      params.showDeltaPitch = showDeltaPitch;
      params.showBasePitch = showBasePitch;
      params.showUvInterpolationDebug = false;
      params.showActualF0Debug = false;
      params.showCleanedF0Debug = false;
      params.showVocoderF0Debug = false;
      params.componentWidth = getWidth();
      curveRenderer->draw(lg, params);
    }

    coordMapper->setScrollX(savedScrollX);
    previewNoteRenderer->setProject(nullptr);
    previewCurveRenderer->setProject(nullptr);

  }

  // World coordinates: the graphics origin is already scrolled. JUCE draws
  // images with the current colour's opacity, and the region outlines just
  // set a faint one - so set it explicitly. Slightly below full opacity to
  // keep inactive regions a step darker than the active one.
  constexpr float inactiveLayerOpacity = 1.0f;
  juce::Graphics::ScopedSaveState opaque(g);
  g.setOpacity(inactiveLayerOpacity);
  g.drawImageAt(inactiveLayer, static_cast<int>(scrollX),
                static_cast<int>(scrollY));
}

void PianoRollComponent::drawPinnedTrackNotes(
    juce::Graphics &g, const juce::Rectangle<int> &mainArea)
{
  if (!trackViewMode || !regionPreviews || regionPreviews->empty() ||
      mainArea.isEmpty() || pixelsPerSecond <= 0.0f)
    return;

  bool anyPinned = false;
  for (const auto &region : *regionPreviews)
    anyPinned = anyPinned || (region.pinned && region.project != nullptr);
  if (!anyPinned)
    return;

  InactiveLayerKey key;
  key.scrollX = scrollX;
  key.scrollY = scrollY;
  key.pixelsPerSecond = pixelsPerSecond;
  key.pixelsPerSemitone = pixelsPerSemitone;
  key.width = mainArea.getWidth();
  key.height = mainArea.getHeight();
  key.previews = regionPreviews.get();
  key.displayOffset = projectToTimeline(0.0);

  if (!pinnedLayer.isValid() || !(key == pinnedLayerKey))
  {
    pinnedLayerKey = key;
    // Bodies first, into their own image, so they can be dimmed exactly like
    // inactive regions; the outlines then go on top at full strength.
    juce::Image bodies(juce::Image::ARGB, key.width, key.height, true);
    pinnedLayer = juce::Image(juce::Image::ARGB, key.width, key.height, true);

    const double visibleHostStart =
        projectToTimeline(scrollX / pixelsPerSecond);
    const double visibleHostEnd = projectToTimeline(
        (scrollX + key.width) / pixelsPerSecond);
    const float height =
        (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
    const double savedScrollX = coordMapper->getScrollX();

    const auto drawPass = [&](juce::Image &target, bool outlines)
    {
      juce::Graphics lg(target);
      for (const auto &region : *regionPreviews)
      {
        if (!region.pinned || region.project == nullptr ||
            region.endSeconds <= visibleHostStart ||
            region.startSeconds >= visibleHostEnd)
          continue;

        // Same placement as drawInactiveRegionEdits().
        const double zero = timelineToProject(region.projectHostOffsetSeconds);
        const double localScrollX = scrollX - zero * pixelsPerSecond;
        coordMapper->setScrollX(localScrollX);

        juce::Graphics::ScopedSaveState state(lg);
        lg.addTransform(juce::AffineTransform::translation(
            static_cast<float>(-localScrollX), static_cast<float>(-scrollY)));
        const double windowStart =
            region.startSeconds - region.projectHostOffsetSeconds;
        const double windowEnd =
            region.endSeconds - region.projectHostOffsetSeconds;
        lg.reduceClipRegion(
            juce::Rectangle<float>(
                static_cast<float>(windowStart * pixelsPerSecond) - 2.0f, 0.0f,
                static_cast<float>((windowEnd - windowStart) * pixelsPerSecond) + 4.0f,
                height)
                .getSmallestIntegerContainer());

        previewNoteRenderer->setProject(region.project.get());
        previewNoteRenderer->setFillBodies(!outlines);
        previewNoteRenderer->setOutlineColour(
            outlines ? std::optional<juce::Colour>(region.outlineColour)
                     : std::nullopt);
        previewNoteRenderer->draw(lg, NoteRenderer::Pass::Body, false,
                                  getWidth());
      }
    };

    drawPass(bodies, false);
    bodies.desaturate();
    {
      // Darker than inactive regions (0.6), so pinned notes read as
      // background reference; the outline stays at full strength.
      constexpr float pinnedBodyOpacity = 0.35f;
      juce::Graphics lg(pinnedLayer);
      lg.setOpacity(pinnedBodyOpacity);
      lg.drawImageAt(bodies, 0, 0);
    }
    drawPass(pinnedLayer, true);

    coordMapper->setScrollX(savedScrollX);
    previewNoteRenderer->setProject(nullptr);
    previewNoteRenderer->setFillBodies(true);
    previewNoteRenderer->setOutlineColour(std::nullopt);
  }

  juce::Graphics::ScopedSaveState opaque(g);
  g.setOpacity(1.0f);
  g.drawImageAt(pinnedLayer, static_cast<int>(scrollX),
                static_cast<int>(scrollY));
}

void PianoRollComponent::drawRegionPreviews(juce::Graphics &g)
{
  if (!regionPreviews || regionPreviews->empty())
    return;

  const float height =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  // Previews carry host-timeline seconds; compare in host time and place
  // them on the canvas through the active modification's display offset.
  const double visibleStart =
      projectToTimeline(xToTime(static_cast<float>(scrollX)));
  const double visibleEnd = projectToTimeline(
      xToTime(static_cast<float>(scrollX + getVisibleContentWidth())));
  const auto hx = [this](double hostSeconds) {
    return timeToX(timelineToProject(hostSeconds));
  };

  // drawAudioSourceRegionOverlay() paints the active backdrop from the canvas
  // project. While that project is missing (analysis pending) the active
  // region still gets its backdrop from the preview.
  const bool projectDrawsActiveBackdrop =
      project != nullptr &&
      project->getAudioData().waveform.getNumSamples() > 0 &&
      project->getAudioData().getDuration() > 0.0f;

  for (const auto &region : *regionPreviews)
  {
    // Pinned tracks draw notes only; their region edges would clutter this
    // track's own boundaries.
    if (region.pinned)
      continue;
    if (region.endSeconds <= visibleStart || region.startSeconds >= visibleEnd ||
        region.endSeconds <= region.startSeconds)
      continue;

    const float x1 = hx(region.startSeconds);
    const float x2 = hx(region.endSeconds);

    g.setColour(juce::Colours::white.withAlpha(0.04f));
    g.fillRect(x1, 0.0f, x2 - x1, height);
    g.setColour(juce::Colours::white.withAlpha(0.25f));
    g.fillRect(x1 - 0.5f, 0.0f, 1.0f, height);
    g.fillRect(x2 - 0.5f, 0.0f, 1.0f, height);

  }
}

void PianoRollComponent::drawLoopOverlay(juce::Graphics &g)
{
  if (!project)
    return;

  double loopStartSeconds = 0.0;
  double loopEndSeconds = 0.0;
  bool loopEnabled = false;
  if (loopDragHandler_ && loopDragHandler_->isDragging())
  {
    loopStartSeconds = loopDragHandler_->getDragStartSeconds();
    loopEndSeconds = loopDragHandler_->getDragEndSeconds();
    loopEnabled = true;
  }
  else
  {
    const auto &loopRange = project->getLoopRange();
    loopStartSeconds = loopRange.startSeconds;
    loopEndSeconds = loopRange.endSeconds;
    loopEnabled = loopRange.enabled;
  }

  if (loopStartSeconds > loopEndSeconds)
    std::swap(loopStartSeconds, loopEndSeconds);

  if (loopEndSeconds <= loopStartSeconds)
    return;

  if (!loopEnabled)
    return;

  const float startX = timeToX(loopStartSeconds);
  const float endX = timeToX(loopEndSeconds);

  const float height =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;

  g.setColour(juce::Colours::white.withAlpha(0.04f));
  g.fillRect(startX, 0.0f, endX - startX, height);
}

void PianoRollComponent::drawGameChunksDebugOverlay(juce::Graphics &g)
{
  if (!showSegmentsDebug || !project)
    return;

  const auto &audioData = project->getAudioData();
  if (audioData.segmentChunkRanges.empty())
    return;

  const float height =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;

  g.setColour(juce::Colours::orange.withAlpha(0.10f));
  for (const auto &range : audioData.segmentChunkRanges)
  {
    int startFrame = std::max(0, range.first);
    int endFrame = std::max(startFrame, range.second);
    if (endFrame <= startFrame)
      continue;

    const float x1 = framesToSeconds(startFrame) * pixelsPerSecond;
    const float x2 = framesToSeconds(endFrame) * pixelsPerSecond;
    g.fillRect(x1, 0.0f, std::max(1.0f, x2 - x1), height);
  }

  g.setColour(juce::Colours::orange.withAlpha(0.75f));
  for (const auto &range : audioData.segmentChunkRanges)
  {
    int startFrame = std::max(0, range.first);
    int endFrame = std::max(startFrame, range.second);
    if (endFrame <= startFrame)
      continue;

    const float x = framesToSeconds(startFrame) * pixelsPerSecond;
    g.drawVerticalLine(static_cast<int>(x), 0.0f, height);
  }
}

void PianoRollComponent::drawGameValuesDebugOverlay(juce::Graphics &g)
{
  if (!showGameValuesDebug || !project)
    return;

  const auto &audioData = project->getAudioData();
  if (audioData.segmentDebugChunks.empty())
    return;

  const int totalFrames = static_cast<int>(audioData.f0.size());
  if (totalFrames <= 0)
    return;

  const int visibleStartFrame = std::max(
      0, static_cast<int>(scrollX / pixelsPerSecond * audioData.sampleRate /
                          HOP_SIZE));
  const int visibleEndFrame = std::min(
      totalFrames, static_cast<int>((scrollX + getVisibleContentWidth()) /
                                    pixelsPerSecond * audioData.sampleRate /
                                    HOP_SIZE) +
                       1);
  if (visibleEndFrame <= visibleStartFrame)
    return;

  const float contentHeight =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  g.setFont(juce::FontOptions(10.5f));
  const int maxChunks = 60;
  int chunksDrawn = 0;

  for (const auto &chunk : audioData.segmentDebugChunks)
  {
    const int startFrame = std::max(0, chunk.startFrame);
    const int endFrame = std::max(startFrame, chunk.endFrame);
    if (endFrame <= startFrame)
      continue;
    if (endFrame <= visibleStartFrame || startFrame >= visibleEndFrame)
      continue;

    int noteCount = 0;
    int restCount = 0;
    int eventLabelsInChunk = 0;

    const float x1 = framesToSeconds(startFrame) * pixelsPerSecond;
    const float x2 = framesToSeconds(endFrame) * pixelsPerSecond;
    const float width = x2 - x1;
    if (width < 8.0f)
      continue;

    const float chunkSeconds =
        static_cast<float>(endFrame - startFrame) * HOP_SIZE /
        static_cast<float>(audioData.sampleRate);

    // Chunk boundary and chunk-level debug label.
    g.setColour(juce::Colours::orange.withAlpha(0.78f));
    g.drawVerticalLine(static_cast<int>(x1), 0.0f, contentHeight);

    // Raw GAME event markers/labels inside this chunk.
    for (size_t i = 0; i < chunk.events.size(); ++i)
    {
      const auto &ev = chunk.events[i];
      if (ev.endFrame <= startFrame || ev.startFrame >= endFrame)
        continue;

      const int overlapStart = std::max(startFrame, ev.startFrame);
      const int overlapEnd = std::min(endFrame, ev.endFrame);
      if (overlapEnd <= overlapStart)
        continue;

      const float ex1 = framesToSeconds(overlapStart) * pixelsPerSecond;
      const float ex2 = framesToSeconds(overlapEnd) * pixelsPerSecond;
      const float ew = std::max(1.0f, ex2 - ex1);

      if (ev.isRest)
      {
        ++restCount;
        // Red: rest segments placed on nearby note lane (not at top).
        float anchorMidi = 60.0f;
        bool foundAnchor = false;
        for (int k = static_cast<int>(i) - 1; k >= 0; --k)
        {
          if (!chunk.events[static_cast<size_t>(k)].isRest)
          {
            anchorMidi = chunk.events[static_cast<size_t>(k)].midiNote;
            foundAnchor = true;
            break;
          }
        }
        if (!foundAnchor)
        {
          for (size_t k = i + 1; k < chunk.events.size(); ++k)
          {
            if (!chunk.events[k].isRest)
            {
              anchorMidi = chunk.events[k].midiNote;
              foundAnchor = true;
              break;
            }
          }
        }
        anchorMidi = juce::jlimit(static_cast<float>(MIN_MIDI_NOTE),
                                  static_cast<float>(MAX_MIDI_NOTE),
                                  anchorMidi);
        const float yCenter =
            midiToY(anchorMidi) + pixelsPerSemitone * 0.5f;
        const float restBandHeight = std::max(6.0f, pixelsPerSemitone * 0.62f);
        const float restBandTop = yCenter - restBandHeight * 0.5f;
        g.setColour(juce::Colours::red.withAlpha(0.55f));
        g.fillRect(ex1, restBandTop, ew, restBandHeight);
        g.setColour(juce::Colours::red.withAlpha(0.95f));
        g.drawVerticalLine(static_cast<int>(ex1), restBandTop,
                           restBandTop + restBandHeight);

        if (ew > 40.0f)
        {
          juce::String restTag = "rest";
          if (i == 0)
            restTag = "pre-rest";
          else if (i + 1 == chunk.events.size())
            restTag = "post-rest";
          g.setColour(juce::Colours::white.withAlpha(0.95f));
          g.drawFittedText(restTag + " d:" + juce::String(overlapEnd - overlapStart),
                           static_cast<int>(ex1) + 2,
                           static_cast<int>(restBandTop),
                           static_cast<int>(ew) - 3,
                           static_cast<int>(restBandHeight),
                           juce::Justification::centredLeft, 1, 0.85f);
        }
        else if (ew > 12.0f)
        {
          g.setColour(juce::Colours::white.withAlpha(0.95f));
          g.drawFittedText("R", static_cast<int>(ex1) + 1,
                           static_cast<int>(restBandTop),
                           static_cast<int>(ew) - 1,
                           static_cast<int>(restBandHeight),
                           juce::Justification::centredLeft, 1, 1.0f);
        }
        continue;
      }

      ++noteCount;

      // Black: midi segments (placed on their pitch row).
      const float noteMidi = juce::jlimit(static_cast<float>(MIN_MIDI_NOTE),
                                          static_cast<float>(MAX_MIDI_NOTE),
                                          ev.midiNote);
      const float yCenter = midiToY(noteMidi) + pixelsPerSemitone * 0.5f;
      const float h = std::max(6.0f, pixelsPerSemitone * 0.72f);
      const float ny = yCenter - h * 0.5f;
      g.setColour(juce::Colours::black.withAlpha(0.84f));
      g.fillRoundedRectangle(ex1, ny, ew, h, 2.0f);

      if (ew > 60.0f && eventLabelsInChunk < 80)
      {
        const juce::String noteLabel =
            "ev#" + juce::String(static_cast<int>(i)) + " m:" +
            juce::String(ev.midiNote, 2) + " f:" + juce::String(overlapStart) +
            "-" + juce::String(overlapEnd) + " d:" +
            juce::String(overlapEnd - overlapStart) + " att:" +
            juce::String(ev.attachedStartFrame) + " durS:" +
            juce::String(ev.durationSeconds, 3);
        g.setColour(juce::Colours::white.withAlpha(0.95f));
        g.drawFittedText(noteLabel, static_cast<int>(ex1) + 3,
                         static_cast<int>(ny) - 15,
                         static_cast<int>(std::min(320.0f, ew)), 13,
                         juce::Justification::centredLeft, 1, 0.70f);
        ++eventLabelsInChunk;
      }
      else if (ew > 22.0f)
      {
        g.setColour(juce::Colours::white.withAlpha(0.95f));
        g.drawFittedText("m:" + juce::String(ev.midiNote, 1),
                         static_cast<int>(ex1) + 2, static_cast<int>(ny),
                         static_cast<int>(ew) - 3, static_cast<int>(h),
                         juce::Justification::centredLeft, 1, 0.9f);
      }
      else if (ew > 8.0f)
      {
        g.setColour(juce::Colours::white.withAlpha(0.95f));
        g.drawVerticalLine(static_cast<int>(ex1 + 0.5f), ny, ny + h);
      }
    }

    const juce::String label =
        "S" + juce::String(chunk.chunkIndex) + " f:" +
        juce::String(startFrame) + "-" + juce::String(endFrame) + " len:" +
        juce::String(endFrame - startFrame) + "f/" +
        juce::String(chunkSeconds, 2) + "s n:" + juce::String(noteCount) +
        " r:" + juce::String(restCount) + " ev:" +
        juce::String(static_cast<int>(chunk.events.size())) + " rstTh:" +
        juce::String(chunk.shortRestThreshold);

    const int textX = static_cast<int>(x1 + 3.0f);
    const int textY = 16;
    const int textWidth = std::max(40, static_cast<int>(width - 6.0f));
    const int textHeight = 14;

    g.setColour(juce::Colours::black.withAlpha(0.55f));
    g.fillRect(static_cast<float>(textX), static_cast<float>(textY),
               static_cast<float>(textWidth), static_cast<float>(textHeight));
    g.setColour(juce::Colours::white.withAlpha(0.96f));
    g.drawFittedText(label, textX + 2, textY, textWidth - 4, textHeight,
                     juce::Justification::centredLeft, 1, 0.8f);

    ++chunksDrawn;
    if (chunksDrawn >= maxChunks)
      break;
  }
}

void PianoRollComponent::drawTimeline(juce::Graphics &g)
{
  TimelineRenderer::TimelineParams params;
  params.displayMode = timelineDisplayMode;
  params.beatNumerator = timelineBeatNumerator;
  params.beatSeconds = getTimelineBeatSeconds();
  params.barSeconds = getTimelineBarSeconds();
  params.componentWidth = getWidth();
  timelineRenderer->drawTimeline(g, params);
}

void PianoRollComponent::drawLoopTimeline(juce::Graphics &g)
{
  TimelineRenderer::LoopParams params;
  params.displayMode = timelineDisplayMode;
  params.beatNumerator = timelineBeatNumerator;
  params.beatSeconds = getTimelineBeatSeconds();
  params.barSeconds = getTimelineBarSeconds();
  params.componentWidth = getWidth();
  params.loopStartSeconds = 0.0;
  params.loopEndSeconds = 0.0;
  params.loopEnabled = false;
  // Match prior behaviour: if there's no project, draw only the empty gutter.
  if (project)
  {
    if (loopDragHandler_ && loopDragHandler_->isDragging())
    {
      params.loopStartSeconds = loopDragHandler_->getDragStartSeconds();
      params.loopEndSeconds = loopDragHandler_->getDragEndSeconds();
      params.loopEnabled = true;
    }
    else
    {
      const auto &loopRange = project->getLoopRange();
      params.loopStartSeconds = loopRange.startSeconds;
      params.loopEndSeconds = loopRange.endSeconds;
      params.loopEnabled = loopRange.enabled;
    }
  }
  timelineRenderer->drawLoopTimeline(g, params);
}

void PianoRollComponent::drawNotes(juce::Graphics &g, NoteRenderPass pass)
{
  auto rendererPass = NoteRenderer::Pass::Overlay;
  if (pass == NoteRenderPass::Body)
    rendererPass = NoteRenderer::Pass::Body;
  else if (pass == NoteRenderPass::HoverShadow)
    rendererPass = NoteRenderer::Pass::HoverShadow;
  else if (pass == NoteRenderPass::HoveredBody)
    rendererPass = NoteRenderer::Pass::HoveredBody;

  const bool splitModeActive = editMode == EditMode::Split;
  noteRenderer->setHoveredNote(hoveredNote);
  noteRenderer->setShowNoteFramesDebug(showNoteFramesDebug);
  noteRenderer->setPreviewPlaybackState(previewPlaybackActive,
                                        previewPlaybackStartFrame,
                                        previewPlaybackEndFrame,
                                        previewPlaybackCurrentTime);
  noteRenderer->draw(g, rendererPass, splitModeActive, getWidth());
}

void PianoRollComponent::drawPitchCurves(juce::Graphics &g)
{
  PitchCurveRenderer::Params params;
  params.showDeltaPitch = showDeltaPitch;
  params.showBasePitch = showBasePitch;
  params.showUvInterpolationDebug = showUvInterpolationDebug;
  params.showActualF0Debug = showActualF0Debug;
  params.showCleanedF0Debug = showCleanedF0Debug;
  params.showVocoderF0Debug = showVocoderF0Debug;
  params.hidePitchCurves = false;
  params.componentWidth = getWidth();

  if (editMode == EditMode::PitchDrawing && pitchDrawingHandler_ &&
      pitchDrawingHandler_->hasAnchors())
  {
    auto oldParams = params;
    oldParams.showDeltaPitch = true;
    oldParams.showBasePitch = false;
    oldParams.showUvInterpolationDebug = false;
    oldParams.showActualF0Debug = false;
    oldParams.showCleanedF0Debug = false;
    oldParams.showVocoderF0Debug = false;
    oldParams.pitchCurveAlpha = 0.24f;
    oldParams.midiCurveOverride = &pitchDrawingHandler_->getOriginalMidiCurve();
    pitchCurveRenderer->draw(g, oldParams);

    params.showDeltaPitch = true;
    params.pitchCurveAlpha = 1.0f;
    params.midiCurveOverride = &pitchDrawingHandler_->getPreviewMidiCurve();
  }
  pitchCurveRenderer->draw(g, params);
}

void PianoRollComponent::drawPianoKeys(juce::Graphics &g)
{
  ScaleMode activeScaleMode = ScaleMode::Chromatic;
  if (snapToSemitoneDrag && dragSnapMode == DragSnapMode::Scale)
  {
    const ScaleMode preferredMode =
        project != nullptr ? project->getPreferredScaleMode() : ScaleMode::Major;
    activeScaleMode = previewScaleMode.value_or(preferredMode);
  }
  const int activeScaleRootNote = previewScaleRootNote.value_or(selectedScaleRootNote);
  const int horizontalScrollBarSize =
      showHorizontalScrollBar ? APP_SCROLLBAR_THICKNESS : 0;
  pianoKeysRenderer->draw(g, getHeight(), horizontalScrollBarSize,
                          activeScaleMode, activeScaleRootNote,
                          ScaleUtils::getReferenceOffsetSemitones(
                              pitchReferenceHz));
}

float PianoRollComponent::midiToY(float midiNote) const
{
  return (MAX_MIDI_NOTE - midiNote) * pixelsPerSemitone;
}

float PianoRollComponent::yToMidi(float y) const
{
  return MAX_MIDI_NOTE - y / pixelsPerSemitone;
}

float PianoRollComponent::timeToX(double time) const
{
  return static_cast<float>(time * pixelsPerSecond);
}

double PianoRollComponent::xToTime(float x) const
{
  return x / pixelsPerSecond;
}

double PianoRollComponent::getTimelineQuarterNoteSeconds() const
{
  const double bpm = juce::jlimit(20.0, 300.0, timelineTempoBpm);
  return bpm > 0.0 ? 60.0 / bpm : (60.0 / 120.0);
}

double PianoRollComponent::getTimelineBeatSeconds() const
{
  const int denominator = normalizeTimelineBeatDenominator(timelineBeatDenominator);
  return getTimelineQuarterNoteSeconds() * (4.0 / static_cast<double>(denominator));
}

double PianoRollComponent::getTimelineBarSeconds() const
{
  const int numerator = juce::jmax(1, timelineBeatNumerator);
  return getTimelineBeatSeconds() * static_cast<double>(numerator);
}

double PianoRollComponent::getTimelineGridSeconds() const
{
  const double quarterNotes = gridDivisionToQuarterNotes(timelineGridDivision);
  return getTimelineQuarterNoteSeconds() * quarterNotes;
}

bool PianoRollComponent::shouldSnapCycleToGrid() const
{
  return timelineDisplayMode == TimelineDisplayMode::Beats &&
         timelineSnapCycle &&
         getTimelineGridSeconds() > 1.0e-6;
}

double PianoRollComponent::snapTimeToTimelineGrid(double timeSeconds) const
{
  if (!shouldSnapCycleToGrid())
    return std::max(getTimelineStart(), timeSeconds);

  const double interval = getTimelineGridSeconds();
  const double snapped =
      coordMapper->snapProjectTimeToTimelineGrid(timeSeconds, interval);
  return std::max(getTimelineStart(), snapped);
}

bool PianoRollComponent::isCanvasPoint(const juce::MouseEvent &e) const
{
  return e.x >= pianoKeysWidth && e.y >= headerHeight &&
         e.x < pianoKeysWidth + getVisibleContentWidth() &&
         e.y < headerHeight + getVisibleContentHeight();
}

void PianoRollComponent::applyModifierPanDrag(const juce::MouseEvent &e)
{
  const float deltaX = e.position.x - modifierPanLastPosition.x;
  const float deltaY = e.position.y - modifierPanLastPosition.y;
  modifierPanLastPosition = e.position;

  if (std::abs(deltaX) < 0.01f && std::abs(deltaY) < 0.01f)
    return;

  const double previousScrollX = scrollX;
  setScrollX(scrollX - static_cast<double>(deltaX));
  setScrollY(scrollY - static_cast<double>(deltaY));

  if (std::abs(scrollX - previousScrollX) >= 0.01 && onScrollChanged)
    onScrollChanged(scrollX);
}

std::vector<juce::Rectangle<float>> PianoRollComponent::trackNoteBounds(const Note& note, const Project& owner) const
{
  std::vector<juce::Rectangle<float>> result;
  if (!regionPreviews) return result;
  for (const auto& region : *regionPreviews) {
    if (region.pinned || region.sourceProject != &owner) continue;
    const double offset = region.projectHostOffsetSeconds - framesToSeconds(region.sourceFirstFrame);
    const double start = framesToSeconds(note.getVisualStartFrame()) + offset;
    const double end = framesToSeconds(note.getVisualEndFrame()) + offset;
    if (end <= region.startSeconds || start >= region.endSeconds) continue;
    const float left = pianoKeysWidth + timeToX(timelineToProject(std::max(start, region.startSeconds))) - scrollX;
    const float right = pianoKeysWidth + timeToX(timelineToProject(std::min(end, region.endSeconds))) - scrollX;
    const float y = headerHeight + coordMapper->midiToY(note.getAdjustedMidiNote()) - scrollY;
    result.emplace_back(left, y, std::max(4.0f, right - left), pixelsPerSemitone);
  }
  return result;
}

void PianoRollComponent::syncTrackPreviewSelection()
{
  if (regionPreviews)
    for (const auto& region : *regionPreviews) {
      if (region.active || region.pinned || !region.project || !region.sourceProject) continue;
      auto target = std::find_if(trackGestureTargets.begin(), trackGestureTargets.end(),
          [&](const auto& item) { return item.project == region.sourceProject; });
      if (target == trackGestureTargets.end() || (target->isValid && !target->isValid())) continue;
      for (auto& copy : region.project->getNotes())
        for (const auto& note : target->project->getNotes())
          if (note.getStartFrame() == copy.getStartFrame() + region.sourceFirstFrame &&
              note.getEndFrame() == copy.getEndFrame() + region.sourceFirstFrame) {
            copy.setSelected(note.isSelected());
            break;
          }
    }
  inactiveLayer = {};
  repaint();
}

bool PianoRollComponent::beginTrackGesture(const juce::MouseEvent& e)
{
  if (!trackViewMode || editMode != EditMode::Select || !getTrackEditTargets ||
      !e.mods.isLeftButtonDown() || !isCanvasPoint(e)) return false;
  trackGestureTargets = mouseDownTrackTargets ? std::move(*mouseDownTrackTargets)
                                              : getTrackEditTargets();
  mouseDownTrackTargets.reset();
  if (trackGestureTargets.empty()) return false;
  const float worldX = e.x - pianoKeysWidth + scrollX;
  const float worldY = e.y - headerHeight + scrollY;
  if ((hoveredNote && pitchToolHandles && pitchToolHandles->containsLayoutPoint(worldX, worldY)) ||
      findPreviewButtonNoteAt(worldX, worldY)) return false;
  Note* hit = nullptr;
  std::vector<Project*> selectedOwners;
  trackGestureNotes.clear();
  for (auto& target : trackGestureTargets) {
    for (auto* note : collectPitchMacroNotes(*target.project, true, target.frames)) {
      for (const auto& bounds : trackNoteBounds(*note, *target.project))
        if (bounds.contains(e.position)) hit = note;
      if (note->isSelected()) {
        trackGestureNotes.push_back({note, target.project, note->getMidiNote(), note->getMidiNote(),
                                     note->getLastNonMacroMidiNote(), note->getLastNonMacroMidiNote()});
        if (std::find(selectedOwners.begin(), selectedOwners.end(), target.project) == selectedOwners.end())
          selectedOwners.push_back(target.project);
      }
    }
  }
  const bool additive = e.mods.isCommandDown() || e.mods.isCtrlDown() || e.mods.isShiftDown();
  if (hit && additive) {
    hit->setSelected(!hit->isSelected());
    syncTrackPreviewSelection();
    trackGestureNotes.clear();
  } else if (hit && hit->isSelected() && selectedOwners.size() > 1) {
    std::vector<Note*> activeNotes;
    for (const auto& item : trackGestureNotes)
      if (item.owner == project) activeNotes.push_back(item.note);
    beginMacroCurvePreview(activeNotes);
    beginInactiveMacroPreview(trackGestureTargets);
  } else if (!hit) {
    trackBoxSelecting = true;
    trackBoxInitialSelection.clear();
    if (additive)
      for (const auto& item : trackGestureNotes) trackBoxInitialSelection.push_back(item.note);
    if (!additive)
      for (auto& target : trackGestureTargets)
        for (auto& note : target.project->getNotes()) note.setSelected(false);
    trackGestureNotes.clear();
    syncTrackPreviewSelection();
  } else {
    if (!hit->isSelected())
      for (auto& target : trackGestureTargets)
        for (auto& note : target.project->getNotes()) note.setSelected(false);
    syncTrackPreviewSelection();
    return false;
  }
  trackGestureActive = true;
  trackGestureStart = trackGestureEnd = e.position;
  return true;
}

void PianoRollComponent::updateTrackGesture(const juce::MouseEvent& e)
{
  trackGestureEnd = e.position;
  if (trackBoxSelecting) {
    const auto rect = juce::Rectangle<float>(trackGestureStart, trackGestureEnd);
    for (auto& target : trackGestureTargets) {
      if (target.isValid && !target.isValid()) continue;
      for (auto* note : collectPitchMacroNotes(*target.project, true, target.frames)) {
        bool selected = std::find(trackBoxInitialSelection.begin(), trackBoxInitialSelection.end(), note)
                        != trackBoxInitialSelection.end();
        for (const auto& bounds : trackNoteBounds(*note, *target.project))
          selected |= rect.intersects(bounds);
        note->setSelected(selected);
      }
    }
    syncTrackPreviewSelection();
  } else {
    float delta = (trackGestureStart.y - e.position.y) / pixelsPerSemitone;
    // One offset for every note, resolved on the first note's on-screen pitch
    // (midi + offset) like a multi-note drag, so all notes keep their intervals.
    if (!trackGestureNotes.empty()) {
      const auto& first = trackGestureNotes.front();
      const float anchor = first.midi + first.note->getPitchOffset();
      delta = pitchEditor->resolveDragOffset(delta, anchor, resolveDragSnapKind(e.mods));
    }
    for (auto& item : trackGestureNotes) {
      auto target = std::find_if(trackGestureTargets.begin(), trackGestureTargets.end(),
          [&](const auto& target) { return target.project == item.owner; });
      if (target != trackGestureTargets.end() && (!target->isValid || target->isValid())) {
        // Keep the Correct Pitch reference (see NotePitch).
        NotePitch::applyEdit(*item.note, *item.owner, item.source, item.midi,
                             item.midi + delta);
      }
    }
    repaint();
  }
}

void PianoRollComponent::finishTrackGesture()
{
  trackGestureActive = false;
  trackBoxSelecting = false;
  endMacroCurvePreview();
  auto notes = trackGestureNotes;
  auto targets = trackGestureTargets;
  notes.erase(std::remove_if(notes.begin(), notes.end(), [&](const auto& item) {
    auto target = std::find_if(targets.begin(), targets.end(), [&](const auto& target)
        { return target.project == item.owner; });
    return target == targets.end() || (target->isValid && !target->isValid());
  }), notes.end());
  for (auto& item : notes) {
    item.finalMidi = item.note->getMidiNote();
    item.finalSource = item.note->getLastNonMacroMidiNote();
  }
  if (std::none_of(notes.begin(), notes.end(), [](const auto& item) {
      return std::abs(item.finalMidi - item.midi) > 0.0001f; })) { repaint(); return; }
  auto safe = juce::Component::SafePointer<PianoRollComponent>(this);
  auto apply = [safe, notes, targets](bool redo) {
    if (!safe) return;
    for (const auto& target : targets) {
      if (target.isValid && !target.isValid()) continue;
      int first = std::numeric_limits<int>::max(), last = -1;
      for (const auto& item : notes) {
        if (item.owner != target.project) continue;
        NotePitch::restore(*item.note, redo ? item.finalMidi : item.midi,
                           redo ? item.finalSource : item.source);
        item.note->markDirty(); item.note->markSynthDirty();
        first = std::min(first, item.note->getStartFrame());
        last = std::max(last, item.note->getEndFrame());
      }
      if (last < first) continue;
      PitchCurveProcessor::rebuildBaseFromNotes(*target.project);
      target.project->markNoteEditDirtyRange(first, last);
      target.project->setModified(true);
      if (target.project == safe->project) {
        if (safe->onPitchEdited) safe->onPitchEdited();
        if (safe->onPitchEditFinished) safe->onPitchEditFinished();
      } else if (target.onChanged) target.onChanged(true);
    }
    safe->invalidateBasePitchCache(); safe->repaint();
  };
  class TrackDragAction final : public UndoableAction {
  public:
    explicit TrackDragAction(std::function<void(bool)> apply) : apply(std::move(apply)) {}
    void undo() override { apply(false); }
    void redo() override { apply(true); }
    juce::String getName() const override { return "Drag Track Notes"; }
    bool ownsProjectContext() const override { return true; }
    bool requiresAudioResynthesis() const override { return false; }
  private: std::function<void(bool)> apply;
  };
  apply(true);
  if (undoManager) undoManager->addAction(std::make_unique<TrackDragAction>(apply));
}

void PianoRollComponent::mouseDown(const juce::MouseEvent &e)
{
  swallowGestureUntilMouseUp = false;
  mouseDownTrackTargets.reset(); // fetched at most once for this click

  if (!project)
  {
    // The active region may still be analysing; the other regions stay
    // clickable so the user can move on to one that is ready.
    if (e.mods.isLeftButtonDown() && isCanvasPoint(e) && onInactiveRegionClicked)
    {
      if (const auto *region = findTrackRegionAtPointer(e.position))
      {
        const juce::String key = region->key;
        swallowGestureUntilMouseUp = true;
        onInactiveRegionClicked(key);
        repaint();
      }
    }
    return;
  }

  float adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
  float adjustedY = e.y - headerHeight + static_cast<float>(scrollY);
  if (e.getNumberOfClicks() <= 1)
    clickStartedOnSegment =
        isCanvasPoint(e) && findNoteAt(adjustedX, adjustedY) != nullptr;

  if (e.mods.isPopupMenu() && isCanvasPoint(e))
  {
    juce::PopupMenu menu;
    menu.setLookAndFeel(&canvasPopupMenu::getLookAndFeel());
    auto choice = std::make_shared<int>(0);
    menu.addCustomItem(1, std::make_unique<canvasPopupMenu::Content>(
        choice, undoManager && undoManager->canUndo() && bool(onUndoRequested),
        undoManager && undoManager->canRedo() && bool(onRedoRequested)));
    juce::Component::SafePointer<PianoRollComponent> safeThis(this);
    menu.showMenuAsync(juce::PopupMenu::Options()
                          .withTargetScreenArea(canvasPopupMenu::Content::getTargetArea(
                              e.getScreenPosition()))
                          .withDeletionCheck(*this),
                      [safeThis, choice](int result)
    {
      if (safeThis == nullptr || !safeThis->project || result == 0)
        return;
      if (*choice == 1)
      {
        safeThis->project->selectAllNotes();
        safeThis->updatePitchToolHandlesFromSelection();
        safeThis->updatePreviewButtonBounds();
        safeThis->repaint();
      }
      else if (*choice == 6 && safeThis->onUndoRequested)
        safeThis->onUndoRequested();
      else if (*choice == 7 && safeThis->onRedoRequested)
        safeThis->onRedoRequested();
      else if (*choice >= 2 && *choice <= 5)
      {
        const EditMode modes[] = { EditMode::Select, EditMode::Split,
                                   EditMode::PitchDrawing, EditMode::Timing };
        const auto mode = modes[*choice - 2];
        if (safeThis->onEditModeRequested)
          safeThis->onEditModeRequested(mode);
        else
          safeThis->setEditMode(mode);
      }
    });
    return;
  }

  // Middle-mouse drag pans the view (batch 2, U1; VariAudio). The
  // playback-cursor scrub that used to live on the middle button moved to
  // Shift+Ctrl+drag (below). Takes priority over every other gesture so
  // held modifier keys never redirect it.
  if (e.mods.isMiddleButtonDown() && e.x >= pianoKeysWidth)
  {
    modifierPanDragActive = true;
    modifierPanLastPosition = e.position;
    setMouseCursor(juce::MouseCursor::DraggingHandCursor);
    return;
  }

  // Shift+Ctrl+click moves the playback cursor (Nuendo-style seek); held
  // and dragged, it scrubs like the middle button. It outranks both the
  // Ctrl-click selection toggle and the Ctrl zoom-drag, so with Shift also
  // down a click is never a selection edit. On Windows Ctrl is also the
  // command key, so either flag counts; Alt stays out of it (Alt has its
  // own canvas gestures).
  if (e.mods.isLeftButtonDown() && e.mods.isShiftDown() &&
      (e.mods.isCtrlDown() || e.mods.isCommandDown()) &&
      !e.mods.isAltDown() && e.x >= pianoKeysWidth)
  {
    shiftCtrlSeekActive = true;
    double time = std::max(getTimelineStart(), xToTime(adjustedX));
    setCursorTime(time);
    if (onSeek)
      onSeek(time);
    return;
  }

  // Batch 3: the Ctrl-hold zoom drag is gone. Ctrl keeps its editing
  // jobs only: click toggles the selection, drag on a segment is the
  // fine (snap-off) pitch drag, Ctrl+Alt borrows the drawing tool and
  // Ctrl+Alt+Shift the stretch tool (routing at the delegation below).

  if (isCanvasPoint(e) && e.mods.isAltDown() && trackViewMode)
  {
    if (const auto* region = findTrackRegionAtPointer(e.position, true)) {
      const double offset = region->projectHostOffsetSeconds - framesToSeconds(region->sourceFirstFrame);
      const auto* boundWindow = findActiveRegionPreview();
      if (onInactiveRegionClicked && (region->sourceProject != project ||
          !juce::approximatelyEqual(offset, projectToTimeline(0.0)) ||
          !boundWindow || boundWindow->key != region->key)) {
        const auto key = region->key;
        onInactiveRegionClicked(key);
        adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
        adjustedY = e.y - headerHeight + static_cast<float>(scrollY);
      }
    }
  }
  // Batch 3: the Alt zoom rectangle is gone too. Alt belongs to the
  // mode handlers: in Select mode an Alt-click on a segment splits it,
  // Alt on a segment edge drags the boundary, and Alt on the tilt
  // handles rotates (all in SelectHandler / the tool controller). An
  // Alt-double-click on empty canvas still fits the view (mouseDoubleClick).

  // Batch 2 (U4): a plain drag on empty canvas is a range (box) selection,
  // Nuendo-style - it falls through to the mode handlers below (the track
  // gesture in track view, SelectHandler's box selection otherwise), which
  // also clear the selection on a plain click. Panning stays available on
  // the middle button (above), the scroll bars and the wheel.

  // Handle timeline clicks - seek to position
  if (e.y < timelineHeight && e.x >= pianoKeysWidth)
  {
    double time = std::max(getTimelineStart(), xToTime(adjustedX));
    setCursorTime(time);
    if (onSeek)
      onSeek(time);
    return;
  }

  // Clicking a note name auditions its labelled pitch without changing the
  // current edit or transport state.
  if (e.x < pianoKeysWidth && e.y >= headerHeight &&
      e.y < getHeight() - (showHorizontalScrollBar ? 8 : 0))
  {
    const float referenceOffset =
        ScaleUtils::getReferenceOffsetSemitones(pitchReferenceHz);
    // yToMidi() returns the note at the row's top edge and descends across
    // the row. Ceiling keeps every pixel in this rendered row mapped to its
    // label; rounding would switch to the adjacent note halfway down.
    const int midiNote = static_cast<int>(
        std::ceil(yToMidi(adjustedY) - referenceOffset));
    if (midiNote >= MIN_MIDI_NOTE && midiNote <= MAX_MIDI_NOTE &&
        onPianoKeyAudition)
    {
      pianoKeyAuditionMouseDown = true;
      onPianoKeyAudition(midiNote);
    }
    return;
  }

  // Handle loop timeline drag (always active, priority over edit modes)
  if (loopDragHandler_->mouseDown(e, adjustedX, adjustedY))
    return;

  // Ignore clicks outside main area
  if (e.y < headerHeight || e.x < pianoKeysWidth)
    return;

  if (beginTrackGesture(e)) return;

  // Bind the project owning this pointer hit internally, then deliver the
  // same event to its tool. Routing does not privilege the bound region.
  if (e.mods.isLeftButtonDown() && onInactiveRegionClicked && isCanvasPoint(e))
  {
    const auto* region = findTrackRegionAtPointer(e.position);
    const bool handleHit = hoveredNote && pitchToolHandles &&
        pitchToolHandles->containsLayoutPoint(adjustedX, adjustedY);
    const double regionOffset = region ? region->projectHostOffsetSeconds -
        framesToSeconds(region->sourceFirstFrame) : projectToTimeline(0.0);
    const auto* boundWindow = findActiveRegionPreview();
    if (region && !handleHit && (region->sourceProject != project ||
        !juce::approximatelyEqual(regionOffset, projectToTimeline(0.0)) ||
        !boundWindow || boundWindow->key != region->key))
    {
      const juce::String key = region->key; // previews may be replaced below
      const auto* requestedProject = region->sourceProject;
      const double previousHostScroll = getHostScrollSeconds();
      const double previousScrollY = scrollY;

      onInactiveRegionClicked(key);
      repaint();

      // The new region may belong to another modification (new project) or be
      // a sibling of this one (same project, new window and offset). Either
      // way the host view must not have moved for the click to carry on.
      const bool viewStill =
          std::abs(getHostScrollSeconds() - previousHostScroll) * pixelsPerSecond < 0.5 &&
          juce::approximatelyEqual(scrollY, previousScrollY);
      const bool continuesIntoRegion = project != nullptr && project == requestedProject &&
          viewStill && juce::approximatelyEqual(projectToTimeline(0.0), regionOffset);
      if (!continuesIntoRegion)
      {
        swallowGestureUntilMouseUp = true;
        return;
      }

      // Same screen point, now in the new region's time.
      adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
      adjustedY = e.y - headerHeight + static_cast<float>(scrollY);
      setHoveredNote(nullptr);
    }
    else if (trackViewMode && project != nullptr && !region && !handleHit)
    {
      // Outside every region in Track mode: the active take's audio there is
      // hidden, so nothing may be edited.
      swallowGestureUntilMouseUp = true;
      return;
    }
  }

  if (editMode == EditMode::Select)
  {
    if (auto *note = findPreviewButtonNoteAt(adjustedX, adjustedY))
    {
      triggerPreviewForNote(*note);
      return;
    }
  }

  // Batch 3: modifier-held tools. In Select mode, Ctrl+Alt borrows the
  // freehand drawing tool and Ctrl+Alt+Shift borrows the stretch
  // (timing) tool for this one gesture; the borrowed tool owns the
  // whole drag until mouseUp. Ctrl alone is never routed (selection
  // toggle / fine drag), and Alt alone stays with SelectHandler.
  if (editMode == EditMode::Select && e.mods.isLeftButtonDown() &&
      isCanvasPoint(e) && e.mods.isAltDown() &&
      (e.mods.isCtrlDown() || e.mods.isCommandDown()))
  {
    InteractionHandler *tool =
        e.mods.isShiftDown()
            ? static_cast<InteractionHandler *>(timingHandler_.get())
            : static_cast<InteractionHandler *>(pitchDrawingHandler_.get());
    if (tool != nullptr)
    {
      modifierToolHandler_ = tool;
      tool->mouseDown(e, adjustedX, adjustedY);
      updatePreviewButtonBounds();
      return;
    }
  }

  // Batch 8.1: while the spring-loaded pen (Shift+Alt) is borrowed
  // from Select mode, a press on a segment or on the pitch-tool
  // handles still belongs to Select's Alt gestures - Alt-click split,
  // Alt edge boundary drag and the tool controller's Alt rotate none
  // of which exclude Shift, so they are exactly what Shift+Alt does
  // on those targets today and must not be silently overridden. The
  // Select handler owns the gesture to mouseUp via
  // modifierToolHandler_, like the Batch 3 modifier borrow above;
  // presses anywhere else go to the pen.
  if (springPenFromSelect_ && e.mods.isLeftButtonDown() &&
      isCanvasPoint(e) && e.mods.isShiftDown() && e.mods.isAltDown() &&
      !e.mods.isCtrlDown() && !e.mods.isCommandDown() &&
      selectHandler_ != nullptr &&
      (findNoteAt(adjustedX, adjustedY) != nullptr ||
       (pitchToolHandles &&
        pitchToolHandles->hitTest(adjustedX, adjustedY) >= 0)))
  {
    modifierToolHandler_ = selectHandler_.get();
    selectHandler_->mouseDown(e, adjustedX, adjustedY);
    updatePreviewButtonBounds();
    return;
  }

  // Delegate to current mode handler
  if (currentHandler_)
  {
    currentHandler_->mouseDown(e, adjustedX, adjustedY);
    updatePreviewButtonBounds();
  }
}

void PianoRollComponent::mouseDrag(const juce::MouseEvent &e)
{
  if (trackGestureActive) { updateTrackGesture(e); return; }
  if (e.mods.isPopupMenu())
    return;
  if (swallowGestureUntilMouseUp)
    return;
  if (shiftCtrlSeekActive)
  {
    float adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
    double time = std::max(getTimelineStart(), xToTime(adjustedX));
    setCursorTime(time);
    if (onSeek)
      onSeek(time);
    return;
  }

  if (modifierPanDragActive)
  {
    applyModifierPanDrag(e);
    return;
  }

  // Throttle repaints during drag to ~60fps max
  juce::int64 now = juce::Time::getMillisecondCounter();
  bool shouldRepaint = (now - lastDragRepaintTime) >= minDragRepaintInterval;
  juce::ignoreUnused(shouldRepaint);

  float adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
  float adjustedY = e.y - headerHeight + static_cast<float>(scrollY);

  // Loop drag has priority (always active)
  if (loopDragHandler_->mouseDrag(e, adjustedX, adjustedY))
  {
    if (shouldRepaint)
    {
      repaint();
      lastDragRepaintTime = now;
    }
    return;
  }

  // Delegate to the borrowed modifier tool if one owns this drag,
  // otherwise to the current mode handler.
  InteractionHandler *dragHandler =
      modifierToolHandler_ != nullptr ? modifierToolHandler_ : currentHandler_;
  if (dragHandler && dragHandler->mouseDrag(e, adjustedX, adjustedY))
  {
    updatePreviewButtonBounds();
    if (shouldRepaint)
    {
      repaint();
      lastDragRepaintTime = now;
    }
  }
}

void PianoRollComponent::mouseUp(const juce::MouseEvent &e)
{
  if (trackGestureActive) { finishTrackGesture(); return; }
  if (e.mods.isPopupMenu())
    return;
  if (swallowGestureUntilMouseUp)
  {
    swallowGestureUntilMouseUp = false;
    return;
  }
  if (shiftCtrlSeekActive)
  {
    shiftCtrlSeekActive = false;
    return;
  }

  if (pianoKeyAuditionMouseDown)
  {
    pianoKeyAuditionMouseDown = false;
    if (onPianoKeyAuditionFinished)
      onPianoKeyAuditionFinished();
    return;
  }

  if (modifierPanDragActive)
  {
    modifierPanDragActive = false;
    if (!e.mods.isAltDown())
      updateMouseCursorForEditMode();
    return;
  }

  float adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
  float adjustedY = e.y - headerHeight + static_cast<float>(scrollY);

  // Loop drag has priority (always active)
  if (loopDragHandler_->mouseUp(e, adjustedX, adjustedY))
    return;

  // Delegate to the borrowed modifier tool if one owns this gesture,
  // otherwise to the current mode handler; the borrow ends here either
  // way.
  InteractionHandler *upHandler =
      modifierToolHandler_ != nullptr ? modifierToolHandler_ : currentHandler_;
  modifierToolHandler_ = nullptr;
  if (upHandler)
  {
    upHandler->mouseUp(e, adjustedX, adjustedY);
    updatePreviewButtonBounds();
  }
}

void PianoRollComponent::mouseMove(const juce::MouseEvent &e)
{
  if (isCanvasPoint(e)) prepareTrackPointer(e.position, true);
  const float adjustedX =
      e.x - pianoKeysWidth + static_cast<float>(scrollX);
  const float adjustedY =
      e.y - headerHeight + static_cast<float>(scrollY);

  Note *noteAtPointer = nullptr;
  if (e.y >= headerHeight && e.x >= pianoKeysWidth)
    noteAtPointer = findNoteAt(adjustedX, adjustedY);

  // Hide the bound take outside the track's playback windows, rather than
  // treating any one region as the interaction boundary.
  const bool overHoverControls = hoveredNote &&
      ((pitchToolHandles && pitchToolHandles->containsLayoutPoint(adjustedX, adjustedY)) ||
       findPreviewButtonNoteAt(adjustedX, adjustedY));
  if (isCanvasPoint(e) && trackViewMode && !overHoverControls &&
      findTrackRegionAtPointer(e.position) == nullptr)
  {
    setHoveredNote(nullptr);
    loopDragHandler_->mouseMove(e, adjustedX, adjustedY);
    setMouseCursor(loopDragHandler_->isHoveringHandle()
                       ? juce::MouseCursor::LeftRightResizeCursor
                       : juce::MouseCursor::NormalCursor);
    return;
  }

  // Handle rows (including their gaps) keep their owner. Everywhere else,
  // a note directly under the pointer takes priority over the old layout.
  const bool overCurrentHandleArea = hoveredNote && pitchToolHandles &&
      pitchToolHandles->containsLayoutPoint(adjustedX, adjustedY);
  Note *noteUnderMouse = overCurrentHandleArea ? hoveredNote : noteAtPointer;
  if (!noteUnderMouse && hoveredNote)
  {
    auto hoverLayoutBounds = getPreviewHoverBounds(*hoveredNote);
    if (pitchToolHandles && !pitchToolHandles->isEmpty())
      hoverLayoutBounds = hoverLayoutBounds.getUnion(
          pitchToolHandles->getLayoutBounds());

    // Keep controls reachable across empty canvas without masking other notes.
    if (hoverLayoutBounds.expanded(4.0f).contains(adjustedX, adjustedY))
      noteUnderMouse = hoveredNote;
  }
  if (!noteUnderMouse)
    noteUnderMouse = findPreviewButtonNoteAt(adjustedX, adjustedY);
  if (!noteUnderMouse && hoveredNote && pitchToolHandles &&
      !pitchToolHandles->isEmpty() &&
      pitchToolHandles->hitTest(adjustedX, adjustedY) >= 0)
  {
    // Keep the note's hover controls visible while moving onto a handle.
    noteUnderMouse = hoveredNote;
  }
  if (!noteUnderMouse && hoveredNote &&
      getPreviewHoverBounds(*hoveredNote).contains(adjustedX, adjustedY))
  {
    noteUnderMouse = hoveredNote;
  }
  // Pitch Drawing mode uses its own point hover treatment. Split mode must wait until
  // its handler has resolved merge-boundary hover before changing hoveredNote.
  // Otherwise the preview/reset child components are shown and hidden again
  // during the same mouse event, which can stall the Windows mouse-message
  // loop while a custom cursor is active over a boundary.
  if (editMode != EditMode::Split)
    setHoveredNote(editMode == EditMode::PitchDrawing ? nullptr : noteUnderMouse);

  // Loop timeline cursor handling (always active)
  loopDragHandler_->mouseMove(e, adjustedX, adjustedY);

  // Delegate to current mode handler
  if (currentHandler_)
    currentHandler_->mouseMove(e, adjustedX, adjustedY);

  // A merge boundary draws its own two-note hover treatment. Resolve the
  // split-mode hover once, after boundary hit-testing, so child controls never
  // enter a transient visible state over the boundary.
  if (editMode == EditMode::Split)
    setHoveredNote(splitHandler_ && splitHandler_->isHoveringMergeBoundary()
                       ? nullptr
                       : noteUnderMouse);

  // Pitch tool handle hover (uses raw event coordinates, not world-adjusted)
  if (editMode == EditMode::Select && pitchToolHandles && !pitchToolHandles->isEmpty() &&
      e.y >= headerHeight && e.x >= pianoKeysWidth)
  {
    int hitIndex = pitchToolHandles->hitTest(adjustedX, adjustedY);
    if (hitIndex != hoveredPitchToolHandle)
    {
      hoveredPitchToolHandle = hitIndex;
      pitchToolHandles->setHoveredHandleIndex(hitIndex);
      repaint();
    }
  }
  else if (hoveredPitchToolHandle != -1)
  {
    hoveredPitchToolHandle = -1;
    if (pitchToolHandles)
      pitchToolHandles->setHoveredHandleIndex(-1);
    repaint();
  }

  // Cycle handles take priority over every edit-mode cursor. Once the pointer
  // leaves a handle, the active tool immediately restores its canvas cursor.
  if (loopDragHandler_ && loopDragHandler_->isHoveringHandle())
  {
    setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
  }
  else if (editMode == EditMode::Select)
  {
    setMouseCursor(juce::MouseCursor::NormalCursor);
  }
  else if (editMode == EditMode::Split)
  {
    if (!isCanvasPoint(e))
      setMouseCursor(juce::MouseCursor::NormalCursor);
    else
    {
      const bool hoveringMergeBoundary =
          splitHandler_ && splitHandler_->isHoveringMergeBoundary();
      const bool hoveringNote =
          splitHandler_ && splitHandler_->getSplitGuideNote() != nullptr;
      setMouseCursor(hoveringMergeBoundary
                         ? mergeMouseCursor
                         : (hoveringNote ? splitMouseCursor
                                         : juce::MouseCursor::NormalCursor));
    }
  }
  else if (editMode == EditMode::PitchDrawing)
  {
    if (!isCanvasPoint(e) || !pitchDrawingHandler_)
      setMouseCursor(juce::MouseCursor::NormalCursor);
    else if (pitchDrawingHandler_->isHoveringAnchor())
      setMouseCursor(juce::MouseCursor::DraggingHandCursor);
    else
      setMouseCursor(pitchDrawingHandler_->isPointerOverPitchRegion()
                         ? juce::MouseCursor::CrosshairCursor
                         : juce::MouseCursor::NormalCursor);
  }
  else if (editMode == EditMode::Timing)
  {
    // TimingHandler owns edge-specific cursor arbitration.
  }
}

void PianoRollComponent::mouseEnter(const juce::MouseEvent &e)
{
  // The pointer may enter from a toolbar child whose pointing-hand cursor was
  // active when the edit mode changed. Re-run canvas cursor arbitration on
  // entry instead of waiting for a later move event.
  mouseMove(e);
}

void PianoRollComponent::modifierKeysChanged(
    const juce::ModifierKeys &modifiers)
{
  juce::ignoreUnused(modifiers);
  // Batch 3: no modifier changes the cursor any more (the Ctrl zoom
  // cursor and the Alt zoom-rectangle cursor went with those gestures);
  // only an in-progress middle-drag pan keeps its hand.
  if (modifierPanDragActive)
    setMouseCursor(juce::MouseCursor::DraggingHandCursor);
  else
    updateMouseCursorForEditMode();
}

void PianoRollComponent::mouseExit(const juce::MouseEvent &)
{
  if (editMode == EditMode::PitchDrawing && pitchDrawingHandler_)
    pitchDrawingHandler_->clearHover();

  if (previewButton.isMouseOverOrDragging() ||
      resetButton.isMouseOverOrDragging())
    return;

  setHoveredNote(nullptr);
}

juce::String PianoRollComponent::getTooltip()
{
  if (!pitchToolHandles || pitchToolHandles->isEmpty())
    return {};

  const auto mousePosition = getMouseXYRelative();
  const float adjustedX = mousePosition.x - pianoKeysWidth +
                          static_cast<float>(scrollX);
  const float adjustedY = mousePosition.y - headerHeight +
                          static_cast<float>(scrollY);
  const int handleIndex = pitchToolHandles->hitTest(adjustedX, adjustedY);
  if (handleIndex < 0)
    return {};

  switch (pitchToolHandles->getHandle(handleIndex).type)
  {
    case PitchToolHandles::HandleType::TiltLeft: return TR("handle.tilt_left");
    case PitchToolHandles::HandleType::Vibrato: return TR("handle.vibrato");
    case PitchToolHandles::HandleType::PitchDrift: return TR("handle.pitch_drift");
    case PitchToolHandles::HandleType::Amplitude: return TR("handle.amplitude");
    case PitchToolHandles::HandleType::Formant: return TR("handle.formant");
    case PitchToolHandles::HandleType::TiltRight: return TR("handle.tilt_right");
    case PitchToolHandles::HandleType::CorrectPitch: return TR("handle.correct_pitch");
    case PitchToolHandles::HandleType::GlueLeft: return TR("handle.glue_left");
    case PitchToolHandles::HandleType::GlueRight: return TR("handle.glue_right");
    default: return {};
  }
}

void PianoRollComponent::mouseDoubleClick(const juce::MouseEvent &e)
{
  // JUCE dispatches double-clicks after mouseUp clears the scrub state.
  // Keep repeated middle clicks from triggering transport or edit actions.
  if (e.mods.isMiddleButtonDown() || e.mods.isPopupMenu())
    return;

  if (!project)
    return;

  // VariAudio: Option/Alt-double-click where there is no segment shows the
  // whole event (as Shift+F does). A double-click that began on a segment
  // (whose first Option-click split it) is not one.
  if (e.mods.isAltDown() && isCanvasPoint(e))
  {
    const float worldX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
    const float worldY = e.y - headerHeight + static_cast<float>(scrollY);
    if (findNoteAt(worldX, worldY) == nullptr && !clickStartedOnSegment)
    {
      if (onZoomFullRequested)
        onZoomFullRequested();
      return;
    }
  }

  // VariAudio: Shift-double-click selects this and every later segment of
  // the same pitch.
  if (editMode == EditMode::Select && e.mods.isShiftDown() && isCanvasPoint(e))
  {
    const float worldX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
    const float worldY = e.y - headerHeight + static_cast<float>(scrollY);
    if (auto *note = findNoteAt(worldX, worldY))
    {
      selectFollowingSamePitch(*note);
      return;
    }
  }

  if (e.y >= timelineHeight && e.y < headerHeight && e.x >= pianoKeysWidth)
  {
    auto loopRange = project->getLoopRange();
    if (loopRange.endSeconds > loopRange.startSeconds)
    {
      project->setLoopEnabled(false);
      if (onLoopRangeChanged)
        onLoopRangeChanged(project->getLoopRange());
      repaint();
    }
    return;
  }

  // Ignore double-clicks outside main area
  if (e.y < headerHeight || e.x < pianoKeysWidth)
    return;

  float adjustedX = e.x - pianoKeysWidth + static_cast<float>(scrollX);
  float adjustedY = e.y - headerHeight + static_cast<float>(scrollY);

  // An empty-space double click works uniformly across track regions.
  const auto* pointerRegion = findTrackRegionAtPointer(e.position);
  if (pointerRegion && pointerRegion->sourceProject != project) {
    bool overNote = false;
    if (getTrackEditTargets)
      for (const auto& target : getTrackEditTargets())
        for (auto* note : collectPitchMacroNotes(*target.project, true, target.frames))
          for (const auto& bounds : trackNoteBounds(*note, *target.project))
            overNote |= bounds.contains(e.position);
    if (!overNote && onCanvasEmptyDoubleClick)
      onCanvasEmptyDoubleClick(std::max(getTimelineStart(), xToTime(adjustedX)));
    return;
  }

  // Anchors may be placed vertically outside their owning note rectangle, so
  // give Pitch Drawing mode first chance to remove one before the empty-canvas
  // double-click transport behavior runs.
  if (editMode == EditMode::PitchDrawing && pitchDrawingHandler_ &&
      pitchDrawingHandler_->removeAnchorAt(adjustedX, adjustedY))
    return;

  // VariAudio-style: double-clicking a segment body resets it (pitch, curve,
  // formant, volume and timing) as one undoable step. Smart controls keep
  // their own double-click handling.
  if (editMode == EditMode::Select && !e.mods.isAnyModifierKeyDown())
    if (auto *note = findNoteAt(adjustedX, adjustedY))
      if (!(pitchToolHandles && pitchToolHandles->hitTest(adjustedX, adjustedY) >= 0))
      {
        // Only the double-clicked segment, and only when it was edited (no
        // empty undo steps). A Correct Pitch reference that drifted (nudges
        // that went out and back) counts as an edit too.
        if (!note->isNeutralForOriginalWaveform() ||
            std::abs(note->getLastNonMacroMidiNote() - note->getOriginalMidiNote()) > 1.0e-4f)
        {
          applyRestoreAction(std::make_unique<ResetNoteEditsAction>(
              *project, std::vector<Note *>{note}, true, true, true,
              "Restore All Edits", createResetTimingAction(*note)));
          dropTransientNotePointers();
        }
        return;
      }

  // Keep note-specific double-click interactions with their edit handlers.
  // Everywhere else on the canvas, a double-click controls transport at the
  // clicked time rather than changing the current edit selection.
  if (!findNoteAt(adjustedX, adjustedY))
  {
    if (onCanvasEmptyDoubleClick)
      onCanvasEmptyDoubleClick(std::max(getTimelineStart(), xToTime(adjustedX)));
    return;
  }

  // Delegate to current mode handler
  if (currentHandler_)
    currentHandler_->mouseDoubleClick(e, adjustedX, adjustedY);
}

// Batch 3: the wheel zoom step per notch, shared by every wheel-zoom
// path below (doubled from the previous 0.3 - the user found the old
// step too slow to be useful).
constexpr float kWheelZoomStep = 0.6f;

void PianoRollComponent::mouseWheelMove(const juce::MouseEvent &e,
                                        const juce::MouseWheelDetails &wheel)
{
  float scrollMultiplier = wheel.isSmooth ? 200.0f : 80.0f;
  const int visibleHeight = getVisibleContentHeight();
  const int visibleWidth = getVisibleContentWidth();
  const double totalTime = getTimelineDuration();
  const float minPpsForFill =
      visibleHeight > 0
          ? static_cast<float>(visibleHeight) / (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1)
          : MIN_PIXELS_PER_SEMITONE;
  const float minPps = std::max(MIN_PIXELS_PER_SEMITONE, minPpsForFill);
  const float minPpsX =
      (visibleWidth > 0 && totalTime > 0.0)
          ? std::max(MIN_PIXELS_PER_SECOND,
                     static_cast<float>(visibleWidth / totalTime))
          : MIN_PIXELS_PER_SECOND;

  bool isOverPianoKeys = e.x < pianoKeysWidth;
  bool isOverTimeline = e.y < headerHeight;

  // Option/Alt + wheel: vertical zoom around the pointer (Cmd + wheel is
  // horizontal).
  if (e.mods.isAltDown() && !e.mods.isCommandDown() && !e.mods.isCtrlDown())
  {
    const float mouseY = static_cast<float>(e.y - headerHeight);
    const float zoomFactor = 1.0f + wheel.deltaY * kWheelZoomStep;
    float newPps = pixelsPerSemitone * zoomFactor;
    if (zoomFactor < 1.0f)
    {
      const float range = minPps * 0.35f;
      const float t = range > 0.0f ? juce::jlimit(0.0f, 1.0f, (pixelsPerSemitone - minPps) / range) : 0.0f;
      newPps = pixelsPerSemitone * (1.0f + (zoomFactor - 1.0f) * t);
    }
    setPixelsPerSemitone(juce::jlimit(minPps, MAX_PIXELS_PER_SEMITONE, newPps), mouseY);
    return;
  }

  // Hover-based zoom (no modifier keys needed)
  if (!e.mods.isCommandDown() && !e.mods.isCtrlDown())
  {
    // Over piano keys: vertical zoom
    if (isOverPianoKeys)
    {
      float mouseY = e.y - headerHeight;

      float zoomFactor = 1.0f + wheel.deltaY * kWheelZoomStep;
      if (zoomFactor < 1.0f)
      {
        const float range = minPps * 0.35f;
        const float t = range > 0.0f ? juce::jlimit(0.0f, 1.0f, (pixelsPerSemitone - minPps) / range) : 0.0f;
        zoomFactor = 1.0f + (zoomFactor - 1.0f) * t; // elastic resistance near min
      }
      float newPps = pixelsPerSemitone * zoomFactor;
      newPps = juce::jlimit(minPps, MAX_PIXELS_PER_SEMITONE, newPps);
      setPixelsPerSemitone(newPps, mouseY);
      return;
    }

    // Over timeline: horizontal zoom
    if (isOverTimeline)
    {
      // Calculate time at mouse position before zoom
      float mouseX = e.x - pianoKeysWidth;
      double timeAtMouse = (mouseX + scrollX) / pixelsPerSecond;

      float zoomFactor = 1.0f + wheel.deltaY * kWheelZoomStep;
      float newPps = pixelsPerSecond * zoomFactor;
      newPps =
          juce::jlimit(minPpsX, MAX_PIXELS_PER_SECOND, newPps);
      pixelsPerSecond = newPps;
      coordMapper->setPixelsPerSecond(newPps);

      // Adjust scroll position to keep time at mouse position fixed
      double newScrollX = timeAtMouse * pixelsPerSecond - mouseX;
      newScrollX = clampScrollX(newScrollX);
      scrollX = newScrollX;
      coordMapper->setScrollX(newScrollX);

      updateScrollBars();
      repaint();
      if (onZoomChanged)
        onZoomChanged(pixelsPerSecond);
      return;
    }

    // Normal scrolling in grid area
    float deltaX = wheel.deltaX;
    float deltaY = wheel.deltaY;

    if (e.mods.isShiftDown() && std::abs(deltaX) < 0.001f)
    {
      deltaX = deltaY;
      deltaY = 0.0f;
    }

    if (std::abs(deltaX) > 0.001f)
    {
      double newScrollX = scrollX - deltaX * scrollMultiplier;
      newScrollX = clampScrollX(newScrollX);
      horizontalScrollBar.setCurrentRangeStart(newScrollX);
    }

    if (std::abs(deltaY) > 0.001f)
    {
      double newScrollY = scrollY - deltaY * scrollMultiplier;
      verticalScrollBar.setCurrentRangeStart(newScrollY);
    }
    return;
  }

  // Key-based zoom in grid area
  if (e.mods.isCommandDown() || e.mods.isCtrlDown())
  {
    float zoomFactor = 1.0f + wheel.deltaY * kWheelZoomStep;

    if (e.mods.isShiftDown())
    {
      // Vertical zoom - center on mouse position
      float mouseY = static_cast<float>(e.y - headerHeight);
      float midiAtMouse = yToMidi(mouseY + static_cast<float>(scrollY));

      float newPps = pixelsPerSemitone * zoomFactor;
      if (zoomFactor < 1.0f)
      {
        const float range = minPps * 0.35f;
        const float t = range > 0.0f ? juce::jlimit(0.0f, 1.0f, (pixelsPerSemitone - minPps) / range) : 0.0f;
        newPps = pixelsPerSemitone * (1.0f + (zoomFactor - 1.0f) * t);
      }
      juce::ignoreUnused(midiAtMouse);
      setPixelsPerSemitone(newPps, mouseY);
    }
    else
    {
      // Horizontal zoom - center on mouse position
      float mouseX = static_cast<float>(e.x - pianoKeysWidth);
      double timeAtMouse = xToTime(mouseX + static_cast<float>(scrollX));

      float newPps = pixelsPerSecond * zoomFactor;
      newPps =
          juce::jlimit(minPpsX, MAX_PIXELS_PER_SECOND, newPps);

      // Adjust scroll to keep mouse position stable
      pixelsPerSecond = newPps;
      coordMapper->setPixelsPerSecond(newPps);
      float newMouseX = static_cast<float>(timeAtMouse * newPps);
      scrollX = clampScrollX(static_cast<double>(newMouseX - mouseX));
      coordMapper->setScrollX(scrollX);

      coordMapper->setPixelsPerSecond(newPps);
      updateScrollBars();
      repaint();

      if (onZoomChanged)
        onZoomChanged(pixelsPerSecond);
    }
  }
}

void PianoRollComponent::mouseMagnify(const juce::MouseEvent &e,
                                      float scaleFactor)
{
  // Pinch-to-zoom on trackpad - horizontal zoom, center on mouse position
  const int visibleWidth = getVisibleContentWidth();
  const double totalTime = getTimelineLength();
  const float minPpsX =
      (visibleWidth > 0 && totalTime > 0.0)
          ? std::max(MIN_PIXELS_PER_SECOND,
                     static_cast<float>(visibleWidth / totalTime))
          : MIN_PIXELS_PER_SECOND;
  float mouseX = static_cast<float>(e.x - pianoKeysWidth);
  double timeAtMouse = xToTime(mouseX + static_cast<float>(scrollX));

  float newPps = pixelsPerSecond * scaleFactor;
  newPps = juce::jlimit(minPpsX, MAX_PIXELS_PER_SECOND, newPps);

  // Adjust scroll to keep mouse position stable
  pixelsPerSecond = newPps;
  coordMapper->setPixelsPerSecond(newPps);
  float newMouseX = static_cast<float>(timeAtMouse * newPps);
  scrollX = clampScrollX(static_cast<double>(newMouseX - mouseX));
  coordMapper->setScrollX(scrollX);

  coordMapper->setPixelsPerSecond(newPps);
  updateScrollBars();
  repaint();

  if (onZoomChanged)
    onZoomChanged(pixelsPerSecond);
}

void PianoRollComponent::scrollBarMoved(juce::ScrollBar *scrollBar,
                                        double newRangeStart)
{
  // Batch 3.2: a scrollbar must never push a non-finite value into the
  // view state, and a corrupt stored zoom would poison the clamps below.
  if (!ViewStateDiagnostics::valueIsFinite(newRangeStart))
  {
    ViewStateDiagnostics::logLine(
        "setter-reject scrollBarMoved value=" +
        ViewStateDiagnostics::formatValue(newRangeStart));
    return;
  }
  if (!viewStateValuesAreFinite() && coordMapper != nullptr)
    recoverFromCorruptViewState("scrollBarMoved");

  if (scrollBar == &horizontalScrollBar)
  {
    // Batch 4 (candidate C): during programmatic range setup the
    // reported value is JUCE's clamping echo, not a user scroll; the
    // guarded setters own the state, so only the observers below run.
    if (!syncingScrollBars)
    {
      scrollX = clampScrollX(newRangeStart);
      coordMapper->setScrollX(scrollX);
      lastViewStateSyncSource = "scrollBarMoved(horizontal)";
    }

    // Notify scroll changed for synchronization
    if (onScrollChanged)
      onScrollChanged(scrollX);
  }
  else if (scrollBar == &verticalScrollBar && !syncingScrollBars)
  {
    // The scrollbar's range start is not guaranteed to be a valid scroll
    // position: JUCE clamps the visible range into the total range, which
    // moves the start (it becomes the total range's start when the view
    // is taller than the whole pitch space), and the value can equally be
    // stale from before a resize. setScrollY() clamps for exactly this
    // reason; applying the raw value here let a window resize or a panel
    // slide throw the view outside the pitch space and take the segments
    // off screen, so clamp it the same way.
    const double totalHeight =
        (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
    const double maxScrollY = std::max(
        0.0, totalHeight - static_cast<double>(getVisibleContentHeight()));
    scrollY = juce::jlimit(0.0, maxScrollY, newRangeStart);
    coordMapper->setScrollY(scrollY);
    lastViewStateSyncSource = "scrollBarMoved(vertical)";
    if (std::abs(verticalScrollBar.getCurrentRangeStart() - scrollY) > 0.01)
      verticalScrollBar.setCurrentRangeStart(scrollY);
  }
  updatePreviewButtonBounds();
  repaint();
}

void PianoRollComponent::setProject(Project *proj)
{
  if (pitchDrawingHandler_)
    pitchDrawingHandler_->cancel();
  liveTimelineEndSeconds = 0.0;
  liveRecordingSampleRate = 0.0;
  project = proj;
  // Batch 4 fix (0.4.2): binding a project no longer arms an initial
  // fit (the fit itself is abolished - see resized()).
  hoveredNote = nullptr;
  setPreviewPlaybackState(false, 0, 0);
  selectedScaleMode =
      project != nullptr ? project->getScaleMode() : ScaleMode::Chromatic;
  selectedScaleRootNote = project != nullptr ? project->getScaleRootNote() : 0;
  pitchReferenceHz = project != nullptr ? project->getPitchReferenceHz() : 440;
  snapToSemitoneDrag = project != nullptr ? project->getSnapToSemitones() : false;
  dragSnapMode = project != nullptr
                     ? project->getDragSnapMode()
                     : DragSnapMode::Chromatic;
  timelineDisplayMode = project != nullptr
                            ? project->getTimelineDisplayMode()
                            : TimelineDisplayMode::Time;
  timelineBeatNumerator = project != nullptr ? project->getTimelineBeatNumerator() : 4;
  timelineBeatDenominator =
      project != nullptr ? project->getTimelineBeatDenominator() : 4;
  timelineTempoBpm = project != nullptr ? project->getTimelineTempoBpm() : 120.0;
  timelineGridDivision = project != nullptr
                             ? project->getTimelineGridDivision()
                             : TimelineGridDivision::Quarter;
  timelineSnapCycle = project != nullptr ? project->getTimelineSnapCycle() : false;
  previewScaleRootNote.reset();
  previewScaleMode.reset();

  // Update modular components
  gridRenderer->setProject(proj);
  timelineRenderer->setProject(proj);
  waveformBackgroundRenderer->setProject(proj); // also clears its cache
  noteRenderer->setProject(proj);
  pitchCurveRenderer->setProject(proj); // also clears its cache
  scrollZoomController->setProject(proj);
  pitchEditor->setProject(proj);
  pitchEditor->setSnapToSemitoneDragEnabled(snapToSemitoneDrag);
  pitchEditor->setDragSnapMode(dragSnapMode);
  pitchEditor->setPitchReferenceHz(pitchReferenceHz);
  noteSplitter->setProject(proj);
  pitchToolController->setProject(proj);

  // Note: waveform and base-pitch caches are cleared by their renderers'
  // setProject calls above.

  updatePitchToolHandlesFromSelection();

  updateScrollBars();
  repaint();
}

void PianoRollComponent::beginLiveRecordingWaveform(
    double sampleRate, double timelineOffsetSeconds)
{
  waveformBackgroundRenderer->beginLiveWaveform(sampleRate,
                                                timelineOffsetSeconds);
  liveRecordingSampleRate = sampleRate;
  liveTimelineEndSeconds = std::max(0.0, timelineOffsetSeconds);
  updateScrollBars();
  repaint();
}

void PianoRollComponent::appendLiveRecordingWaveform(
    const juce::AudioBuffer<float> &buffer)
{
  waveformBackgroundRenderer->appendLiveWaveform(buffer);
  if (liveRecordingSampleRate > 0.0)
    liveTimelineEndSeconds +=
        static_cast<double>(buffer.getNumSamples()) / liveRecordingSampleRate;
  updateScrollBars();
  repaint();
}

bool PianoRollComponent::extendTimelineTo(double endSeconds)
{
  const double newEndSeconds = std::max(0.0, endSeconds);
  if (newEndSeconds <= hostTimelineEndSeconds)
    return false;

  hostTimelineEndSeconds = newEndSeconds;
  updateScrollBars();
  repaint();
  return true;
}

void PianoRollComponent::refreshScaleFromProject()
{
  selectedScaleRootNote = project ? project->getScaleRootNote() : 0;
  selectedScaleMode = project ? project->getScaleMode() : ScaleMode::Chromatic;
  previewScaleRootNote.reset();
  previewScaleMode.reset();
  repaint();
}

void PianoRollComponent::setScaleMode(ScaleMode mode)
{
  if (selectedScaleMode == mode && !previewScaleMode.has_value())
    return;

  selectedScaleMode = mode;
  if (project != nullptr)
    project->setScaleMode(mode);
  previewScaleMode.reset();
  repaint();
}

void PianoRollComponent::setScaleRootNote(int noteInOctave)
{
  const int normalized = juce::jlimit(-1, 11, noteInOctave);
  const bool changed = selectedScaleRootNote != normalized;
  if (!changed && !previewScaleRootNote.has_value())
    return;

  selectedScaleRootNote = normalized;
  if (project != nullptr && changed)
    project->setScaleRootNote(normalized);
  previewScaleRootNote.reset();
  repaint();
}

void PianoRollComponent::setScaleRootPreview(std::optional<int> noteInOctave)
{
  std::optional<int> normalizedPreview;
  if (noteInOctave.has_value())
    normalizedPreview = juce::jlimit(-1, 11, *noteInOctave);

  if (previewScaleRootNote == normalizedPreview)
    return;

  previewScaleRootNote = normalizedPreview;
  repaint();
}

void PianoRollComponent::setScaleModePreview(std::optional<ScaleMode> mode)
{
  if (mode.has_value() &&
      (selectedScaleMode == ScaleMode::Chromatic ||
       selectedScaleMode == ScaleMode::None) &&
      !(snapToSemitoneDrag && dragSnapMode == DragSnapMode::Scale))
    mode.reset();

  if (previewScaleMode == mode)
    return;

  previewScaleMode = mode;
  repaint();
}

void PianoRollComponent::setSnapToSemitoneDrag(bool enabled)
{
  if (snapToSemitoneDrag == enabled)
    return;

  snapToSemitoneDrag = enabled;
  if (project != nullptr)
    project->setSnapToSemitones(enabled);
  pitchEditor->setSnapToSemitoneDragEnabled(enabled);
  repaint();
}

void PianoRollComponent::setDragSnapMode(DragSnapMode mode)
{
  if (dragSnapMode == mode)
    return;

  dragSnapMode = mode;
  if (project != nullptr)
    project->setDragSnapMode(mode);
  pitchEditor->setDragSnapMode(mode);
  repaint();
}

void PianoRollComponent::setPitchReferenceHz(int hz)
{
  const int normalized = juce::jlimit(420, 450, hz);
  if (pitchReferenceHz == normalized)
    return;

  pitchReferenceHz = normalized;
  if (project != nullptr)
    project->setPitchReferenceHz(normalized);
  pitchEditor->setPitchReferenceHz(normalized);
  repaint();
}

void PianoRollComponent::setTimelineDisplayMode(TimelineDisplayMode mode)
{
  if (timelineDisplayMode == mode)
    return;

  timelineDisplayMode = mode;
  if (project != nullptr)
    project->setTimelineDisplayMode(mode);
  repaint();
}

void PianoRollComponent::setTimelineBeatSignature(int numerator, int denominator)
{
  const int normalizedNumerator = juce::jlimit(1, 32, numerator);
  const int normalizedDenominator = normalizeTimelineBeatDenominator(denominator);
  if (timelineBeatNumerator == normalizedNumerator &&
      timelineBeatDenominator == normalizedDenominator)
    return;

  timelineBeatNumerator = normalizedNumerator;
  timelineBeatDenominator = normalizedDenominator;
  if (project != nullptr)
    project->setTimelineBeatSignature(normalizedNumerator, normalizedDenominator);
  repaint();
}

void PianoRollComponent::setTimelineTempoBpm(double bpm)
{
  const double normalized = juce::jlimit(20.0, 300.0, bpm);
  if (std::abs(timelineTempoBpm - normalized) < 1.0e-6)
    return;

  timelineTempoBpm = normalized;
  if (project != nullptr)
    project->setTimelineTempoBpm(normalized);
  repaint();
}

void PianoRollComponent::setTimelineGridDivision(TimelineGridDivision division)
{
  if (timelineGridDivision == division)
    return;

  timelineGridDivision = division;
  if (project != nullptr)
    project->setTimelineGridDivision(division);
  repaint();
}

void PianoRollComponent::setTimelineSnapCycle(bool enabled)
{
  if (timelineSnapCycle == enabled)
    return;

  timelineSnapCycle = enabled;
  if (project != nullptr)
    project->setTimelineSnapCycle(enabled);
}

void PianoRollComponent::setCycleEditEnabled(bool enabled)
{
  if (cycleEditEnabled == enabled)
    return;

  cycleEditEnabled = enabled;
  if (!enabled && loopDragHandler_)
    loopDragHandler_->cancel();
  setMouseCursor(juce::MouseCursor::NormalCursor);
  repaint();
}

void PianoRollComponent::setUndoManager(PitchUndoManager *manager)
{
  undoManager = manager;
  pitchEditor->setUndoManager(manager);
  noteSplitter->setUndoManager(manager);
}

bool PianoRollComponent::nudgeSelectedNotesBySemitones(int semitoneDelta)
{
  if (project == nullptr || semitoneDelta == 0)
    return false;

  return shiftNotesBySemitones(
      project->getSelectedNotes(), [semitoneDelta](const Note &)
      { return std::optional<float>(static_cast<float>(semitoneDelta)); });
}

bool PianoRollComponent::nudgeSelectedNotesToNextPitch(int direction)
{
  if (project == nullptr || direction == 0)
    return false;

  const float reference = ScaleUtils::getReferenceOffsetSemitones(pitchReferenceHz);
  return shiftNotesBySemitones(
      project->getSelectedNotes(),
      [=](const Note &note)
      {
        // Absolute (batch 2, B12): step from the nearest semitone so the
        // segment lands exactly on the next semitone, whatever the
        // project's scale-snap preference says.
        const float adjusted = note.getAdjustedMidiNote();
        const int target =
            static_cast<int>(std::round(adjusted - reference)) + direction;
        return std::optional<float>(static_cast<float>(target) + reference - adjusted);
      });
}

bool PianoRollComponent::nudgeSelectedNotesByCents(int cents)
{
  if (project == nullptr || cents == 0)
    return false;

  return shiftNotesBySemitones(
      project->getSelectedNotes(), [cents](const Note &)
      { return std::optional<float>(static_cast<float>(cents) / 100.0f); });
}

PitchEditor::DragSnapKind
PianoRollComponent::resolveDragSnapKind(const juce::ModifierKeys &mods) const
{
  using Kind = PitchEditor::DragSnapKind;
  if (mods.isShiftDown())
    return Kind::Off;
  // Batch 2: holding Ctrl during a segment drag is the fine adjust - no
  // snapping while it is held. The kind is resolved per drag event, so
  // pressing or releasing Ctrl mid-drag switches live. On Windows Ctrl
  // is also the command modifier, so this must be tested before the
  // Command branch (macOS keeps Cmd = Absolute). A Ctrl+click never
  // starts a pitch drag (it edits the selection), and Shift+Ctrl is the
  // seek gesture, so this only affects drags already under way.
  if (mods.isCtrlDown())
    return Kind::Off;
  if (mods.isCommandDown())
    return Kind::Absolute;
  if (mods.isAltDown())
    return Kind::Relative;
  if (!snapToSemitoneDrag)
    return Kind::Off;
  return absoluteDragSnap ? Kind::Absolute : Kind::Relative;
}

std::vector<Note *> PianoRollComponent::getInspectorTargets() const
{
  std::vector<Note *> selected, all;
  if (project == nullptr)
    return all;
  for (auto &note : project->getNotes())
  {
    if (note.isRestOrDeleted())
      continue;
    all.push_back(&note);
    if (note.isSelected())
      selected.push_back(&note);
  }
  return selected.empty() ? all : selected;
}

float PianoRollComponent::correctionTargetFor(float sourceMidi) const
{
  if (project != nullptr)
    return ScaleUtils::correctionTargetFor(*project, sourceMidi, pitchReferenceHz);
  return ScaleUtils::snapMidiToSemitone(sourceMidi, pitchReferenceHz);
}

std::optional<float>
PianoRollComponent::getInspectorValue(InspectorParam param) const
{
  const auto targets = getInspectorTargets();
  if (targets.empty())
    return std::nullopt;
  const Note &note = *targets.front();
  switch (param)
  {
    case InspectorParam::CorrectPitch:
    {
      // Share of the original deviation from the target pitch that has been
      // removed: 0% = as sung, 100% = exactly on the semitone/scale tone. A
      // pitch outside 0-100% shows 0%, which is where a gesture starts from
      // (beginInspectorEdit re-anchors it), so the slider never jumps.
      if (project == nullptr)
        return 0.0f;
      const auto share = ScaleUtils::correctionShare(
          *project, note.getLastNonMacroMidiNote(), note.getMidiNote(), pitchReferenceHz);
      return share ? *share * 100.0f : 0.0f;
    }
    case InspectorParam::FlattenCurve:
      return juce::jlimit(0.0f, 100.0f, (1.0f - note.getVibrato()) * 100.0f);
    case InspectorParam::PitchDrift:
      return juce::jlimit(0.0f, 100.0f, (1.0f - note.getPitchDrift()) * 100.0f);
    case InspectorParam::Formant:
      return note.getFormantShift();
    case InspectorParam::Volume:
      return note.getVolumeDb();
  }
  return std::nullopt;
}

void PianoRollComponent::beginInspectorEdit(InspectorParam param)
{
  if (inspectorEditActive)
    endInspectorEdit();
  inspectorEditNotes = getInspectorTargets();
  if (inspectorEditNotes.empty())
    return;
  inspectorEditActive = true;
  inspectorEditParam = param;
  inspectorEditOldParams.clear();
  inspectorEditSourceMidi.clear();
  for (auto *note : inspectorEditNotes)
  {
    inspectorEditOldParams.push_back(TransformParams::fromNote(*note));
    // A pitch that is not a 0-100% correction of its reference (older
    // projects, pitch drawing) starts over from where it is, so the slider
    // never jumps. The undo step restores the old reference.
    if (param == InspectorParam::CorrectPitch && project != nullptr &&
        !ScaleUtils::correctionShare(*project, note->getLastNonMacroMidiNote(),
                                     note->getMidiNote(), pitchReferenceHz))
      NotePitch::setCorrectionSource(*note, note->getMidiNote());
    inspectorEditSourceMidi.push_back(note->getLastNonMacroMidiNote());
  }
}

void PianoRollComponent::setInspectorEditValue(float value)
{
  if (!inspectorEditActive || project == nullptr)
    return;

  int minFrame = std::numeric_limits<int>::max();
  int maxFrame = std::numeric_limits<int>::min();
  for (size_t i = 0; i < inspectorEditNotes.size(); ++i)
  {
    auto *note = inspectorEditNotes[i];
    switch (inspectorEditParam)
    {
      case InspectorParam::CorrectPitch:
      {
        const float source = inspectorEditSourceMidi[i];
        const float target = correctionTargetFor(source);
        NotePitch::applyCorrection(
            *note, target + (source - target) * (1.0f - value / 100.0f));
        break;
      }
      case InspectorParam::FlattenCurve:
        note->setVibrato(1.0f - value / 100.0f);
        break;
      case InspectorParam::PitchDrift:
        note->setPitchDrift(1.0f - value / 100.0f);
        break;
      case InspectorParam::Formant:
        note->setFormantShift(value);
        break;
      case InspectorParam::Volume:
        // Gain is applied to the audio once, on release (AmplitudeAction).
        note->setVolumeDb(value);
        break;
    }
    note->markDirty();
    minFrame = std::min(minFrame, note->getStartFrame());
    maxFrame = std::max(maxFrame, note->getEndFrame());
  }

  if (inspectorEditParam != InspectorParam::Volume)
  {
    PitchCurveProcessor::rebuildDeltaForNotes(*project, inspectorEditNotes);
    project->markNoteEditDirtyRange(minFrame, maxFrame);
    invalidateBasePitchCache();
    if (onPitchEdited)
      onPitchEdited();
  }
  repaint();
}

void PianoRollComponent::endInspectorEdit()
{
  if (!inspectorEditActive)
    return;
  inspectorEditActive = false;
  auto notes = std::move(inspectorEditNotes);
  auto oldParams = std::move(inspectorEditOldParams);
  inspectorEditSourceMidi.clear();
  inspectorEditNotes.clear();
  // References as they were before the gesture (beginInspectorEdit may have
  // re-anchored them).
  std::vector<float> oldSource;
  for (const auto &params : oldParams)
    oldSource.push_back(params.correctionSource);
  if (project == nullptr || notes.empty())
    return;

  if (inspectorEditParam == InspectorParam::Volume)
  {
    std::vector<float> before, after;
    for (size_t i = 0; i < notes.size(); ++i)
    {
      before.push_back(oldParams[i].volumeDb);
      after.push_back(notes[i]->getVolumeDb());
    }
    if (before == after)
      return;
    auto action = std::make_unique<AmplitudeAction>(
        *project, notes, before, after, pitchToolController->onAmplitudeEdited,
        "Change Volume");
    action->redo();
    if (undoManager)
      undoManager->addAction(std::move(action));
    return;
  }

  std::vector<TransformParams> newParams;
  std::vector<float> newSource;
  bool changed = false;
  for (size_t i = 0; i < notes.size(); ++i)
  {
    newParams.push_back(TransformParams::fromNote(*notes[i]));
    newSource.push_back(notes[i]->getLastNonMacroMidiNote());
    // A re-anchored reference alone is not an edit.
    auto compared = newParams.back();
    compared.correctionSource = oldParams[i].correctionSource;
    changed |= !(compared == oldParams[i]);
  }
  if (!changed)
  {
    for (size_t i = 0; i < notes.size(); ++i)
      NotePitch::setCorrectionSource(*notes[i], oldParams[i].correctionSource);
    return;
  }

  int minFrame = std::numeric_limits<int>::max();
  int maxFrame = std::numeric_limits<int>::min();
  for (auto *note : notes)
  {
    note->markSynthDirty();
    minFrame = std::min(minFrame, note->getStartFrame());
    maxFrame = std::max(maxFrame, note->getEndFrame());
  }
  PitchCurveProcessor::rebuildBaseFromNotes(*project);
  project->markNoteEditDirtyRange(minFrame, maxFrame);
  invalidateBasePitchCache();

  static const char *names[] = {"Correct Pitch", "Flatten Curve", "Pitch Drift",
                                "Shift Formant", "Change Volume"};
  if (undoManager)
    undoManager->addAction(std::make_unique<InspectorEditAction>(
        project, notes, oldParams, newParams, oldSource, newSource,
        names[static_cast<int>(inspectorEditParam)]));

  if (onPitchEdited)
    onPitchEdited();
  if (onPitchEditFinished)
    onPitchEditFinished();
  repaint();
}

void PianoRollComponent::setShowAllSmartControls(bool showAll)
{
  showAllSmartControls = showAll;
  updatePitchToolHandlesFromSelection();
  repaint();
}

Note *PianoRollComponent::findContiguousNeighbour(const Note &note,
                                                  bool next) const
{
  if (project == nullptr)
    return nullptr;

  // Same rule as NoteSplitter::findMergeableNotesAt: never across the
  // boundary between two analysed chunks.
  const auto &chunkRanges = project->getAudioData().segmentChunkRanges;
  const auto chunkIndex = [&chunkRanges](const Note &candidate)
  {
    if (chunkRanges.empty())
      return 0;
    const int midpoint = candidate.getSrcStartFrame() +
                         std::max(0, candidate.getSrcDurationFrames()) / 2;
    for (size_t i = 0; i < chunkRanges.size(); ++i)
      if (midpoint >= chunkRanges[i].first && midpoint < chunkRanges[i].second)
        return static_cast<int>(i);
    return -1;
  };
  const int noteChunk = chunkIndex(note);
  if (noteChunk < 0)
    return nullptr;

  for (auto &other : project->getNotes())
  {
    if (&other == &note || other.isRestOrDeleted() || chunkIndex(other) != noteChunk)
      continue;
    const bool joins =
        next ? other.getStartFrame() == note.getEndFrame() &&
                   other.getSrcStartFrame() == note.getSrcEndFrame()
             : other.getEndFrame() == note.getStartFrame() &&
                   other.getSrcEndFrame() == note.getSrcStartFrame();
    if (joins)
      return &other;
  }
  return nullptr;
}

bool PianoRollComponent::isEmptyCanvasPoint(juce::Point<float> position)
{
  if (project == nullptr || position.x < pianoKeysWidth || position.y < headerHeight ||
      position.x >= pianoKeysWidth + getVisibleContentWidth() ||
      position.y >= headerHeight + getVisibleContentHeight())
    return false;

  const float worldX = position.x - pianoKeysWidth + static_cast<float>(scrollX);
  const float worldY = position.y - headerHeight + static_cast<float>(scrollY);
  if (findNoteAt(worldX, worldY) != nullptr || findPreviewButtonNoteAt(worldX, worldY))
    return false;
  if (hoveredNote && pitchToolHandles &&
      pitchToolHandles->containsLayoutPoint(worldX, worldY))
    return false;

  // Track mode: segments of the other regions count as content too. While
  // other regions are still analysing no targets come back; keep the old
  // behaviour then (their notes cannot be hit-tested, so do not pan).
  if (trackViewMode && getTrackEditTargets)
  {
    if (!mouseDownTrackTargets)
      mouseDownTrackTargets = getTrackEditTargets();
    if (mouseDownTrackTargets->empty())
      return false;
    for (auto& target : *mouseDownTrackTargets)
    {
      if (target.isValid && !target.isValid())
        continue;
      for (auto* note : collectPitchMacroNotes(*target.project, true, target.frames))
        for (const auto& bounds : trackNoteBounds(*note, *target.project))
          if (bounds.contains(position))
            return false;
    }
  }

  // The waveform band is drawn centred in the canvas, in screen space.
  const float canvasHeight = static_cast<float>(getVisibleContentHeight());
  const float centreY = static_cast<float>(headerHeight) + canvasHeight * 0.5f;
  const float halfBand = canvasHeight * WaveformBackgroundRenderer::bandHeightRatio * 0.5f;
  const float level = waveformBackgroundRenderer
                          ? waveformBackgroundRenderer->envelopeAt(
                                static_cast<double>(worldX) / pixelsPerSecond)
                          : 0.0f;
  constexpr float silenceLevel = 0.01f;
  constexpr float margin = 3.0f;
  const bool onWaveform = level > silenceLevel &&
                          std::abs(position.y - centreY) <= level * halfBand + margin;
  return !onWaveform;
}

void PianoRollComponent::dropTransientNotePointers()
{
  // Last resort: a gesture still holding note pointers here cannot be
  // committed safely any more (the list may already be rebuilt).
  inspectorEditActive = false;
  inspectorEditNotes.clear();
  inspectorEditOldParams.clear();
  inspectorEditSourceMidi.clear();
  hoveredNote = nullptr;
  if (pitchToolHandles)
  {
    pitchToolHandles->clear();
    pitchToolHandles->setHoveredHandleIndex(-1);
  }
  hoveredPitchToolHandle = -1;
  updatePreviewButtonBounds();
  repaint();
}

bool PianoRollComponent::handleSmartControlClick(float worldX, float worldY,
                                                 const juce::ModifierKeys &mods)
{
  if (project == nullptr || !pitchToolHandles || pitchToolHandles->isEmpty())
    return false;
  // Cmd/Ctrl-click edits the selection, even over a smart control.
  if (mods.isCommandDown() || mods.isCtrlDown())
    return false;
  const int index = pitchToolHandles->hitTest(worldX, worldY);
  if (index < 0)
    return false;

  const auto handle = pitchToolHandles->getHandle(index);
  if (handle.note == nullptr)
    return false;

  bool changed = false;
  switch (handle.type)
  {
    case PitchToolHandles::HandleType::GlueLeft:
      if (auto *previous = findContiguousNeighbour(*handle.note, false))
        changed = noteSplitter->mergeNotes(previous, handle.note);
      break;
    case PitchToolHandles::HandleType::GlueRight:
      if (auto *next = findContiguousNeighbour(*handle.note, true))
        changed = noteSplitter->mergeNotes(handle.note, next);
      break;
    case PitchToolHandles::HandleType::Split:
      // Batch 2 (B8): split where the control was clicked (its centre is
      // the segment's midpoint; the click point is within a few pixels).
      changed = noteSplitter->splitNoteAtX(handle.note, worldX);
      break;
    default:
      return false;
  }

  // Merging rebuilds the note list, so drop pointers into it.
  dropTransientNotePointers();
  juce::ignoreUnused(changed);
  return true;
}

bool PianoRollComponent::selectAdjacentSegment(bool next)
{
  if (project == nullptr)
    return false;

  std::vector<Note *> ordered;
  for (auto &note : project->getNotes())
    if (!note.isRestOrDeleted())
      ordered.push_back(&note);
  if (ordered.empty())
    return false;
  std::sort(ordered.begin(), ordered.end(), [](const Note *a, const Note *b)
            { return a->getStartFrame() < b->getStartFrame(); });

  // Anchor on the last selected segment when moving right, the first when
  // moving left, so repeated presses walk through the take.
  int anchor = -1;
  for (int i = 0; i < static_cast<int>(ordered.size()); ++i)
    if (ordered[static_cast<size_t>(i)]->isSelected())
    {
      if (next || anchor < 0)
        anchor = i;
      if (!next)
        break;
    }

  int target = anchor < 0 ? (next ? 0 : static_cast<int>(ordered.size()) - 1)
                          : anchor + (next ? 1 : -1);
  target = juce::jlimit(0, static_cast<int>(ordered.size()) - 1, target);

  project->deselectAllNotes();
  ordered[static_cast<size_t>(target)]->setSelected(true);
  updatePitchToolHandlesFromSelection();
  if (onNoteSelected)
    onNoteSelected(ordered[static_cast<size_t>(target)]);
  repaint();
  return true;
}

void PianoRollComponent::selectFollowingSamePitch(Note &note)
{
  if (project == nullptr)
    return;
  const int pitch = static_cast<int>(std::round(note.getAdjustedMidiNote()));
  project->deselectAllNotes();
  for (auto &other : project->getNotes())
    if (!other.isRestOrDeleted() && other.getStartFrame() >= note.getStartFrame() &&
        static_cast<int>(std::round(other.getAdjustedMidiNote())) == pitch)
      other.setSelected(true);
  updatePitchToolHandlesFromSelection();
  repaint();
}

HarmonyUtils::Result PianoRollComponent::applyHarmonyInterval(
    HarmonyUtils::Interval interval, bool up)
{
  if (project == nullptr)
    return HarmonyUtils::Result::NoNotes;

  // Harmony follows the project key even when drag-snap is set to chromatic.
  const ScaleMode keyMode = project->getPreferredScaleMode();
  const int keyRoot = project->getScaleRootNote();
  if (interval != HarmonyUtils::Interval::Octave &&
      !HarmonyUtils::supportsDiatonicIntervals(keyMode, keyRoot))
    return HarmonyUtils::Result::ScaleUnsupported;

  // One click should turn a duplicated lead track into a harmony line, so an
  // empty selection means "every note".
  auto targets = project->getSelectedNotes();
  if (targets.empty())
    for (auto &note : project->getNotes())
      targets.push_back(&note);

  const int referenceHz = pitchReferenceHz;
  int outOfRangeCount = 0;
  const bool moved = shiftNotesBySemitones(
      targets,
      [interval, up, keyMode, keyRoot, referenceHz,
       &outOfRangeCount](const Note &note) -> std::optional<float>
      {
        const float adjustedMidi = note.getAdjustedMidiNote();
        const auto shift = HarmonyUtils::intervalShiftSemitones(
            adjustedMidi, interval, up, keyMode, keyRoot, referenceHz);
        if (!shift)
          return std::nullopt;

        // Clamping at the editor's range would land on an arbitrary,
        // possibly out-of-key pitch, so such notes stay where they are.
        const float target = adjustedMidi + static_cast<float>(*shift);
        if (target < static_cast<float>(MIN_MIDI_NOTE) ||
            target > static_cast<float>(MAX_MIDI_NOTE))
        {
          ++outOfRangeCount;
          return std::nullopt;
        }
        return static_cast<float>(*shift);
      });

  if (outOfRangeCount > 0)
    return moved ? HarmonyUtils::Result::PartlyOutOfRange
                 : HarmonyUtils::Result::OutOfRange;
  return moved ? HarmonyUtils::Result::Applied : HarmonyUtils::Result::NoNotes;
}

bool PianoRollComponent::shiftNotesBySemitones(
    const std::vector<Note *> &targets,
    const std::function<std::optional<float>(const Note &)> &shiftForNote)
{
  if (project == nullptr || targets.empty())
    return false;

  const auto &selectedNotes = targets;

  constexpr float minMidi = static_cast<float>(MIN_MIDI_NOTE);
  constexpr float maxMidi = static_cast<float>(MAX_MIDI_NOTE);

  std::vector<Note *> notesToMove;
  std::vector<float> oldMidis;
  std::vector<float> newMidis;
  // Harmony and arrow-key moves keep the Correct Pitch reference (see
  // NotePitch).
  std::vector<float> oldSources;
  std::vector<float> newSources;
  notesToMove.reserve(selectedNotes.size());
  oldMidis.reserve(selectedNotes.size());
  newMidis.reserve(selectedNotes.size());

  int dirtyStartFrame = std::numeric_limits<int>::max();
  int dirtyEndFrame = std::numeric_limits<int>::min();

  for (auto *note : selectedNotes)
  {
    if (!note || note->isRest())
      continue;

    const auto semitoneDelta = shiftForNote(*note);
    if (!semitoneDelta || std::abs(*semitoneDelta) < 1.0e-6f)
      continue;

    const float oldMidi = note->getMidiNote();
    const float offset = note->getPitchOffset();
    const float oldAdjustedMidi = oldMidi + offset;
    const float movedAdjustedMidi =
        juce::jlimit(minMidi, maxMidi,
                     oldAdjustedMidi + *semitoneDelta);
    const float movedMidi = movedAdjustedMidi - offset;

    if (std::abs(movedMidi - oldMidi) <= 1.0e-6f)
      continue;

    notesToMove.push_back(note);
    oldMidis.push_back(oldMidi);
    newMidis.push_back(movedMidi);
    oldSources.push_back(note->getLastNonMacroMidiNote());
    newSources.push_back(NotePitch::sourceAfterEdit(
        *project, *note, note->getLastNonMacroMidiNote(), oldMidi, movedMidi));
    dirtyStartFrame = std::min(dirtyStartFrame, note->getStartFrame());
    dirtyEndFrame = std::max(dirtyEndFrame, note->getEndFrame());
  }

  if (notesToMove.empty())
    return false;

  auto rebuildAndNotify =
      [this, dirtyStartFrame, dirtyEndFrame](const std::vector<Note *> &)
  {
    if (project == nullptr)
      return;

    PitchCurveProcessor::rebuildBaseFromNotes(*project);
    invalidateBasePitchCache();

    project->markNoteEditDirtyRange(dirtyStartFrame, dirtyEndFrame);

    if (onPitchEdited)
      onPitchEdited();
    if (onPitchEditFinished)
      onPitchEditFinished();

    repaint();
  };

  if (undoManager)
  {
    auto *projectPtr = project;
    auto action = std::make_unique<MultiNoteMidiNudgeAction>(
        notesToMove, oldMidis, newMidis,
        [projectPtr, dirtyStartFrame,
         dirtyEndFrame](const std::vector<Note *> &notes)
        {
          if (!projectPtr)
            return;
          PitchCurveProcessor::rebuildBaseFromNotes(*projectPtr);
          for (auto *note : notes)
            if (note)
              note->markSynthDirty();
          projectPtr->markNoteEditDirtyRange(dirtyStartFrame, dirtyEndFrame);
        },
        oldSources, newSources);
    undoManager->addAction(std::move(action));
  }

  for (size_t i = 0; i < notesToMove.size(); ++i)
  {
    NotePitch::restore(*notesToMove[i], newMidis[i], newSources[i]);
    notesToMove[i]->markDirty();
    notesToMove[i]->markSynthDirty();
  }

  rebuildAndNotify(notesToMove);
  return true;
}

bool PianoRollComponent::keyPressed(const juce::KeyPress &key)
{
  const auto mods = key.getModifiers();
  if (mods.isCommandDown() || mods.isCtrlDown() || mods.isAltDown())
    return false;

  const int keyCode = key.getKeyCode();
  if (keyCode == juce::KeyPress::backspaceKey)
  {
    // VariAudio: Backspace deletes the selected segments. A text editor
    // anywhere keeps its editing keys: this component's subtree has none,
    // but never steal Backspace from one that has focus.
    if (dynamic_cast<juce::TextEditor *>(
            juce::Component::getCurrentlyFocusedComponent()) != nullptr)
      return false;
    return deleteSelectedSegments();
  }
  if (keyCode == juce::KeyPress::upKey || keyCode == juce::KeyPress::downKey)
  {
    // VariAudio: Up/Down move by a semitone; Shift moves in cent steps and
    // ignores the pitch snap mode.
    const int direction = keyCode == juce::KeyPress::upKey ? 1 : -1;
    if (mods.isShiftDown())
      return nudgeSelectedNotesByCents(direction);
    if (project != nullptr &&
        resolveDragSnapKind({}) == PitchEditor::DragSnapKind::Absolute)
      return nudgeSelectedNotesToNextPitch(direction);
    return nudgeSelectedNotesBySemitones(direction);
  }
  if (keyCode == juce::KeyPress::leftKey || keyCode == juce::KeyPress::rightKey)
    return selectAdjacentSegment(keyCode == juce::KeyPress::rightKey);

  return false;
}

bool PianoRollComponent::keyPressed(const juce::KeyPress &key,
                                    juce::Component *)
{
  return keyPressed(key);
}

void PianoRollComponent::focusLost(FocusChangeType cause)
{
  juce::ignoreUnused(cause);
  // Don't automatically re-grab focus - let the host manage focus normally
  // Focus will be re-acquired when user clicks on the piano roll
}

void PianoRollComponent::focusGained(FocusChangeType cause)
{
  juce::ignoreUnused(cause);
  // Focus gained - nothing special needed
}

void PianoRollComponent::setTimelineDisplayOffset(double seconds)
{
  if (!coordMapper ||
      juce::approximatelyEqual(coordMapper->getTimelineDisplayOffset(), seconds))
    return;

  const double previous = coordMapper->getTimelineDisplayOffset();
  coordMapper->setTimelineDisplayOffset(seconds);

  if (trackViewMode)
  {
    // The canvas is in the active modification's time, so a new offset (a
    // different region became active, or it moved) shifts where the host
    // timeline sits on it. Move the scroll with it so the track itself stays
    // still on screen.
    scrollX -= (seconds - previous) * pixelsPerSecond;
    coordMapper->setScrollX(scrollX);
  }

  // Batch 5.2: the mapper's view start is the scroll lower bound in
  // mapper space and must track the timeline start in Clip mode too,
  // now that the Clip-mode start moves with the display offset (it
  // used to sit inside the Track-mode branch only, when the Clip
  // start was a constant 0 and the bound could not drift). The
  // updateScrollBars() re-clamp keeps a scroll position the new
  // range no longer allows from going stale between the two stores.
  coordMapper->setViewStartSeconds(getTimelineStart());
  updateScrollBars();

  // Region previews and the Track-mode clip are placed through the offset.
  waveformBackgroundRenderer->setProjectDrawRange(getTrackModeActiveSpan());
  invalidateWaveformCache();
  updatePreviewButtonBounds();
  repaint();
}

double PianoRollComponent::getHostScrollSeconds() const
{
  return projectToTimeline(scrollX / std::max(1.0e-6, (double)pixelsPerSecond));
}

double PianoRollComponent::projectToTimeline(double projectSeconds) const
{
  return coordMapper ? coordMapper->projectToTimeline(projectSeconds)
                     : projectSeconds;
}

double PianoRollComponent::timelineToProject(double timelineSeconds) const
{
  return coordMapper ? coordMapper->timelineToProject(timelineSeconds)
                     : timelineSeconds;
}

void PianoRollComponent::setCursorTime(double time)
{
  if (std::abs(cursorTime - time) < 0.0001)
    return; // Skip if no change

  // Calculate dirty rectangle for cursor position
  // Include full height so the old and new cursor lines are fully repainted.
  auto getCursorRect = [this](double t) -> juce::Rectangle<int>
  {
    float x =
        static_cast<float>(t * pixelsPerSecond - scrollX) + pianoKeysWidth;
    constexpr int cursorHalfWidth = 2;
    int rectX = static_cast<int>(x) - cursorHalfWidth;
    int rectWidth = cursorHalfWidth * 2 + 1;
    return juce::Rectangle<int>(rectX, 0, rectWidth, getHeight());
  };

  const auto oldCursorRect = getCursorRect(cursorTime);
  cursorTime = time;
  const auto cursorDirtyArea =
      oldCursorRect.getUnion(getCursorRect(cursorTime))
          .getIntersection(getLocalBounds());

  // Erase the old playhead and draw the new one in a single paint operation.
  // Separate invalidations can be presented independently when the positions
  // no longer overlap at high horizontal zoom, producing a visible blink.
  if (!cursorDirtyArea.isEmpty())
    repaint(cursorDirtyArea);

  if (onCursorMoved)
    onCursorMoved();
}

void PianoRollComponent::setPlaybackActive(bool active)
{
  if (playbackActive == active)
    return;

  playbackActive = active;
  repaint();
}

void PianoRollComponent::setPixelsPerSecond(float pps, bool centerOnCursor)
{
  // Batch 3.2: a non-finite zoom must never enter the view state (JUCE's
  // jlimit passes NaN straight through, so it would persist forever),
  // and a setter must never compute from an already-corrupt state.
  if (!ViewStateDiagnostics::valueIsFinite(pps))
  {
    ViewStateDiagnostics::logLine(
        "setter-reject setPixelsPerSecond value=" +
        ViewStateDiagnostics::formatValue(pps));
    return;
  }
  if (!viewStateValuesAreFinite() && coordMapper != nullptr)
    recoverFromCorruptViewState("setPixelsPerSecond");

  float oldPps = pixelsPerSecond;
  const int visibleWidth = getVisibleContentWidth();
  const double totalTime = getTimelineLength();
  const float minPpsX =
      (visibleWidth > 0 && totalTime > 0.0)
          ? std::max(MIN_PIXELS_PER_SECOND,
                     static_cast<float>(visibleWidth / totalTime))
          : MIN_PIXELS_PER_SECOND;
  float newPps =
      juce::jlimit(minPpsX, MAX_PIXELS_PER_SECOND, pps);

  if (std::abs(oldPps - newPps) < 0.01f)
  {
    // No significant change - but the early return must not skip the
    // store sync: if the CoordinateMapper drifted from viewState, heal
    // it here instead of letting the divergence persist (batch 3.2).
    if (coordMapper != nullptr &&
        std::abs(static_cast<double>(coordMapper->getPixelsPerSecond()) -
                 static_cast<double>(pixelsPerSecond)) >= 0.01)
      syncViewStateToCoordMapper();
    return;
  }

  if (centerOnCursor)
  {
    // Calculate cursor position relative to view
    float cursorX = static_cast<float>(cursorTime * oldPps);
    float cursorRelativeX = cursorX - static_cast<float>(scrollX);

    // Calculate new scroll position to keep cursor at same relative position
    float newCursorX = static_cast<float>(cursorTime * newPps);
    pixelsPerSecond = newPps;
    coordMapper->setPixelsPerSecond(newPps);
    scrollX = clampScrollX(static_cast<double>(newCursorX - cursorRelativeX));
    coordMapper->setScrollX(scrollX);
  }

  pixelsPerSecond = newPps;
  coordMapper->setPixelsPerSecond(newPps);
  updateScrollBars();
  lastViewStateSyncSource = "setPixelsPerSecond";
  updatePreviewButtonBounds();
  repaint();

  // Don't call onZoomChanged here to avoid infinite recursion
  // The caller is responsible for synchronizing other components
}

void PianoRollComponent::setPixelsPerSemitone(float pps, float anchorContentY)
{
  // Batch 3.2: reject non-finite zooms (see setPixelsPerSecond).
  if (!ViewStateDiagnostics::valueIsFinite(pps))
  {
    ViewStateDiagnostics::logLine(
        "setter-reject setPixelsPerSemitone value=" +
        ViewStateDiagnostics::formatValue(pps));
    return;
  }
  if (!viewStateValuesAreFinite() && coordMapper != nullptr)
    recoverFromCorruptViewState("setPixelsPerSemitone");

  const float oldPps = pixelsPerSemitone;
  const int visibleHeight = getVisibleContentHeight();
  const float minPpsForFill =
      visibleHeight > 0
          ? static_cast<float>(visibleHeight) / (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1)
          : MIN_PIXELS_PER_SEMITONE;
  const float minPps = std::max(MIN_PIXELS_PER_SEMITONE, minPpsForFill);

  const float newPps = juce::jlimit(minPps, MAX_PIXELS_PER_SEMITONE, pps);
  if (std::abs(oldPps - newPps) < 0.01f)
  {
    if (coordMapper != nullptr &&
        std::abs(static_cast<double>(coordMapper->getPixelsPerSemitone()) -
                 static_cast<double>(pixelsPerSemitone)) >= 0.01)
      syncViewStateToCoordMapper();
    return;
  }

  float effectiveAnchorY = anchorContentY;
  if (effectiveAnchorY < 0.0f)
    effectiveAnchorY = static_cast<float>(visibleHeight) * 0.5f;
  effectiveAnchorY = juce::jlimit(0.0f, static_cast<float>(visibleHeight),
                                  effectiveAnchorY);

  const float midiAtAnchor =
      MAX_MIDI_NOTE -
      (effectiveAnchorY + static_cast<float>(scrollY)) / oldPps;

  pixelsPerSemitone = newPps;
  coordMapper->setPixelsPerSemitone(pixelsPerSemitone);

  const double totalHeight =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  const double maxScrollY =
      std::max(0.0, totalHeight - static_cast<double>(visibleHeight));
  const double anchoredScrollY =
      (MAX_MIDI_NOTE - midiAtAnchor) * pixelsPerSemitone - effectiveAnchorY;
  scrollY = juce::jlimit(0.0, maxScrollY, anchoredScrollY);
  coordMapper->setScrollY(scrollY);

  updateScrollBars();
  lastViewStateSyncSource = "setPixelsPerSemitone";
  updatePreviewButtonBounds();
  repaint();
}

void PianoRollComponent::setScrollX(double x)
{
  // Batch 3.2: reject non-finite scrolls (see setPixelsPerSecond).
  if (!ViewStateDiagnostics::valueIsFinite(x))
  {
    ViewStateDiagnostics::logLine(
        "setter-reject setScrollX value=" +
        ViewStateDiagnostics::formatValue(x));
    return;
  }
  if (!viewStateValuesAreFinite() && coordMapper != nullptr)
    recoverFromCorruptViewState("setScrollX");

  const double clampedX = clampScrollX(x);

  if (std::abs(scrollX - clampedX) < 0.01)
  {
    if (coordMapper != nullptr &&
        std::abs(coordMapper->getScrollX() - scrollX) >= 0.01)
      syncViewStateToCoordMapper();
    return; // No significant change
  }

  scrollX = clampedX;
  coordMapper->setScrollX(clampedX);
  lastViewStateSyncSource = "setScrollX";
  horizontalScrollBar.setCurrentRangeStart(clampedX);

  // Don't call onScrollChanged here to avoid infinite recursion
  // The caller is responsible for synchronizing other components

  repaint();
  updatePreviewButtonBounds();
}

void PianoRollComponent::setScrollY(double y)
{
  // Batch 3.2: reject non-finite scrolls (see setPixelsPerSecond).
  if (!ViewStateDiagnostics::valueIsFinite(y))
  {
    ViewStateDiagnostics::logLine(
        "setter-reject setScrollY value=" +
        ViewStateDiagnostics::formatValue(y));
    return;
  }
  if (!viewStateValuesAreFinite() && coordMapper != nullptr)
    recoverFromCorruptViewState("setScrollY");

  const double totalHeight =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  const double maxScrollY = std::max(
      0.0, totalHeight - static_cast<double>(getVisibleContentHeight()));
  const double clampedY = juce::jlimit(0.0, maxScrollY, y);

  if (std::abs(scrollY - clampedY) < 0.01)
  {
    if (coordMapper != nullptr &&
        std::abs(coordMapper->getScrollY() - scrollY) >= 0.01)
      syncViewStateToCoordMapper();
    return;
  }

  scrollY = clampedY;
  coordMapper->setScrollY(clampedY);
  lastViewStateSyncSource = "setScrollY";
  verticalScrollBar.setCurrentRangeStart(clampedY);
  updatePreviewButtonBounds();
  repaint();
}

void PianoRollComponent::centerOnPitchRange(float minMidi, float maxMidi)
{
  // Calculate center MIDI note
  float centerMidi = (minMidi + maxMidi) / 2.0f;

  // Calculate Y position for center
  float centerY = midiToY(centerMidi);

  // Get visible height
  int visibleHeight = getHeight() - 8; // scrollbar height

  // Calculate scroll position to center the pitch range
  double newScrollY = centerY - visibleHeight / 2.0;

  // Clamp to valid range
  double totalHeight = (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  newScrollY =
      juce::jlimit(0.0, std::max(0.0, totalHeight - visibleHeight), newScrollY);

  // Batch 3.2: midiToY() reads the CoordinateMapper; if either store was
  // corrupt the computed position is unusable - recover instead of
  // writing it into the view state.
  if (!ViewStateDiagnostics::valueIsFinite(newScrollY))
  {
    if (coordMapper != nullptr)
      recoverFromCorruptViewState("centerOnPitchRange");
    return;
  }

  scrollY = newScrollY;
  coordMapper->setScrollY(newScrollY);
  verticalScrollBar.setCurrentRangeStart(newScrollY);
  updatePreviewButtonBounds();
  repaint();
}

bool PianoRollComponent::centerOnCurrentPitchRange()
{
  if (project == nullptr)
    return false;

  float minMidi = std::numeric_limits<float>::max();
  float maxMidi = std::numeric_limits<float>::lowest();
  bool hasNotePitch = false;

  for (const auto &note : project->getNotes())
  {
    if (note.isRestOrDeleted())
      continue;

    const float midi = note.getAdjustedMidiNote();
    minMidi = std::min(minMidi, midi);
    maxMidi = std::max(maxMidi, midi);
    hasNotePitch = true;

    for (const float delta : note.getActiveDeltaPitch())
    {
      minMidi = std::min(minMidi, midi + delta);
      maxMidi = std::max(maxMidi, midi + delta);
    }
  }

  if (!hasNotePitch)
    return false;

  minMidi -= 1.0f;
  maxMidi += 1.0f;
  if (maxMidi - minMidi < 2.0f)
  {
    const float centerMidi = (minMidi + maxMidi) * 0.5f;
    minMidi = centerMidi - 1.0f;
    maxMidi = centerMidi + 1.0f;
  }

  centerOnPitchRange(minMidi, maxMidi);
  return true;
}

void PianoRollComponent::fitPitchRangeToView(float minMidi, float maxMidi)
{
  if (!ViewStateDiagnostics::valueIsFinite(minMidi) || !ViewStateDiagnostics::valueIsFinite(maxMidi))
    return;

  if (minMidi > maxMidi)
    std::swap(minMidi, maxMidi);

  minMidi = juce::jlimit(static_cast<float>(MIN_MIDI_NOTE),
                         static_cast<float>(MAX_MIDI_NOTE), minMidi);
  maxMidi = juce::jlimit(static_cast<float>(MIN_MIDI_NOTE),
                         static_cast<float>(MAX_MIDI_NOTE), maxMidi);

  const int visibleHeight = getVisibleContentHeight();
  if (visibleHeight <= 0)
    return;

  const float rangeSemitones = std::max(1.0f, maxMidi - minMidi + 1.0f);
  const float minPpsForFill =
      static_cast<float>(visibleHeight) / (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1);
  const float minPps = std::max(MIN_PIXELS_PER_SEMITONE, minPpsForFill);
  pixelsPerSemitone = juce::jlimit(
      minPps, MAX_PIXELS_PER_SEMITONE,
      static_cast<float>(visibleHeight) / rangeSemitones);
  coordMapper->setPixelsPerSemitone(pixelsPerSemitone);

  const double totalHeight =
      (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;
  const double maxScrollY =
      std::max(0.0, totalHeight - static_cast<double>(visibleHeight));
  const double lowestNoteBottomY =
      (static_cast<double>(MAX_MIDI_NOTE) - static_cast<double>(minMidi) +
       1.0) *
      static_cast<double>(pixelsPerSemitone);

  scrollY = juce::jlimit(
      0.0, maxScrollY,
      lowestNoteBottomY - static_cast<double>(visibleHeight));
  coordMapper->setScrollY(scrollY);

  updateScrollBars();
  updatePreviewButtonBounds();
  repaint();
}

void PianoRollComponent::setEditMode(EditMode mode)
{
  const EditMode previousMode = editMode;
  if (previousMode == EditMode::PitchDrawing && mode != EditMode::PitchDrawing &&
      pitchDrawingHandler_)
  {
    pitchDrawingHandler_->cancel();
  }
  if (previousMode == EditMode::Timing && mode != EditMode::Timing &&
      timingHandler_)
    timingHandler_->cancel();
  editMode = mode;

  if (mode == EditMode::PitchDrawing)
    setHoveredNote(nullptr);

  // Clear split guide when leaving split mode
  if (mode != EditMode::Split && splitHandler_)
  {
    splitHandler_->clearGuide();
  }

  updateMouseCursorForEditMode();

  // Update currentHandler_ based on the new mode
  switch (mode)
  {
  case EditMode::Select:
    currentHandler_ = selectHandler_.get();
    break;
  case EditMode::Split:
    currentHandler_ = splitHandler_.get();
    break;
  case EditMode::PitchDrawing:
    currentHandler_ = pitchDrawingHandler_.get();
    break;
  case EditMode::Timing:
    currentHandler_ = timingHandler_.get();
    break;
  }

  if (mode != EditMode::Select)
  {
    hoveredPitchToolHandle = -1;
    if (pitchToolHandles)
      pitchToolHandles->setHoveredHandleIndex(-1);
  }
  updatePitchToolHandlesFromSelection();

  repaint();
}

void PianoRollComponent::updateMouseCursorForEditMode()
{
  if (editMode == EditMode::Split)
  {
    setMouseCursor(juce::MouseCursor::NormalCursor);
  }
  else if (editMode == EditMode::PitchDrawing)
  {
    const auto pointer = getMouseXYRelative();
    const bool overCanvas = pointer.x >= pianoKeysWidth &&
                            pointer.y >= headerHeight &&
                            pointer.x < pianoKeysWidth + getVisibleContentWidth() &&
                            pointer.y < headerHeight + getVisibleContentHeight();
    const float worldX = pointer.x - pianoKeysWidth +
                         static_cast<float>(scrollX);
    if (overCanvas && pitchDrawingHandler_ &&
        pitchDrawingHandler_->isPitchRegionAtWorldX(worldX))
      setMouseCursor(pitchDrawingHandler_->isHoveringAnchor()
                         ? juce::MouseCursor::DraggingHandCursor
                         : juce::MouseCursor::CrosshairCursor);
    else
      setMouseCursor(juce::MouseCursor::NormalCursor);
  }
  else if (editMode == EditMode::Timing)
  {
    setMouseCursor(juce::MouseCursor::NormalCursor);
  }
  else
  {
    setMouseCursor(juce::MouseCursor::NormalCursor);
  }
}

std::vector<Note *> PianoRollComponent::getSelectedNotes() const
{
  if (!project)
    return {};

  std::vector<Note *> selected;
  for (auto &note : project->getNotes())
  {
    if (note.isSelected())
      selected.push_back(&note);
  }
  return selected;
}

void PianoRollComponent::updatePitchToolHandlesFromSelection()
{
  if (!pitchToolHandles || !coordMapper)
    return;

  const bool isChangingPitch =
      (selectHandler_ && (selectHandler_->isSingleNoteDragging() ||
                          selectHandler_->getIsDeltaScaleDragging() ||
                          selectHandler_->getIsDeltaOffsetDragging())) ||
      (pitchToolController && pitchToolController->isDragging()) ||
      (pitchEditor && (pitchEditor->isDraggingNote() ||
                       pitchEditor->isDraggingMultiNotes()));

  if (!project || editMode != EditMode::Select)
  {
    pitchToolHandles->clear();
    hoveredPitchToolHandle = -1;
    pitchToolHandles->setHoveredHandleIndex(-1);
    return;
  }

  if (isChangingPitch)
  {
    pitchToolHandles->clear();
    hoveredPitchToolHandle = -1;
    pitchToolHandles->setHoveredHandleIndex(-1);
    return;
  }

  // Vibrato is a hover control: no hovered note means no visible handle.
  std::vector<Note *> targetNotes;
  if (hoveredNote)
    targetNotes.push_back(hoveredNote);

  const auto hoverBounds = hoveredNote ? getNoteHoverShadowBounds(*hoveredNote)
                                       : juce::Rectangle<float>();
  PitchToolHandles::Options options;
  options.showAll = showAllSmartControls;
  if (hoveredNote)
  {
    options.canGlueLeft = findContiguousNeighbour(*hoveredNote, false) != nullptr;
    options.canGlueRight = findContiguousNeighbour(*hoveredNote, true) != nullptr;
  }
  pitchToolHandles->setOptions(options);
  pitchToolHandles->updateHandles(targetNotes, *coordMapper, hoverBounds);
  if (hoveredPitchToolHandle >=
      static_cast<int>(pitchToolHandles->getHandles().size()))
  {
    hoveredPitchToolHandle = -1;
    pitchToolHandles->setHoveredHandleIndex(-1);
  }
}

Note *PianoRollComponent::findNoteAt(float x, float y)
{
  if (!project)
    return nullptr;

  for (auto &note : project->getNotes())
  {
    // Skip rest notes and deleted segments
    if (note.isRestOrDeleted())
      continue;

    float noteX = framesToSeconds(note.getStartFrame()) * pixelsPerSecond;
    float noteW = framesToSeconds(note.getDurationFrames()) * pixelsPerSecond;
    float noteY = midiToY(note.getAdjustedMidiNote());
    float noteH = pixelsPerSemitone;

    if (x >= noteX && x < noteX + noteW && y >= noteY && y < noteY + noteH)
    {
      return &note;
    }
  }

  return nullptr;
}

juce::Rectangle<float>
PianoRollComponent::getNoteHoverShadowBounds(const Note &note) const
{
  if (!project)
    return {};

  const auto &audioData = project->getAudioData();
  const float noteStartTime = static_cast<float>(framesToSeconds(note.getStartFrame()));
  const float noteEndTime = static_cast<float>(framesToSeconds(note.getEndFrame()));
  const float x = noteStartTime * pixelsPerSecond;
  const float w = (noteEndTime - noteStartTime) * pixelsPerSecond;
  const float renderedWidth = std::max(w, 4.0f);
  const float h = pixelsPerSemitone;
  const float y = midiToY(note.getAdjustedMidiNote());

  // Segment style: the highlight hugs the segment rectangle, like VariAudio.
  if (segmentStyle)
    return juce::Rectangle<float>(x, y, renderedWidth, h).expanded(4.0f, 4.0f);

  juce::Rectangle<float> shadowBounds(x, y, renderedWidth, h);
  const float *samples = nullptr;
  int totalSamples = 0;
  int startSample = 0;
  int endSample = 0;
  if (audioData.waveform.getNumSamples() > 0)
  {
    samples = audioData.waveform.getReadPointer(0);
    totalSamples = audioData.waveform.getNumSamples();
    startSample = static_cast<int>(noteStartTime * audioData.sampleRate);
    endSample = static_cast<int>(noteEndTime * audioData.sampleRate);
    startSample = std::max(0, std::min(startSample, totalSamples - 1));
    endSample = std::max(startSample + 1, std::min(endSample, totalSamples));
  }

  if (samples && totalSamples > 0 && w > 2.0f && endSample > startSample)
  {
    const int pointCount =
        std::max(2, std::min(512, static_cast<int>(std::ceil(w)) + 1));
    const auto envelope = VisualWaveformEnvelope::build(
        samples, totalSamples, startSample, endSample, pointCount,
        renderedWidth, audioData.sampleRate, pixelsPerSecond, true,
        pitchToolController ? pitchToolController->getAmplitudePreviewGain(note) : 1.0f);
    const float maxSample =
        envelope.empty()
            ? 0.0f
            : *std::max_element(envelope.begin(), envelope.end());

    const float centreY = y + h * 0.5f;
    const float waveHeight = h * 3.0f;
    shadowBounds = juce::Rectangle<float>(x, centreY - maxSample * waveHeight * 0.5f,
                                          renderedWidth, maxSample * waveHeight);
  }

  shadowBounds = shadowBounds.expanded(4.0f, 4.0f);
  if (shadowBounds.getWidth() < PitchToolHandles::buttonGroupWidth)
  {
    const float centreX = shadowBounds.getCentreX();
    shadowBounds.setX(centreX - PitchToolHandles::buttonGroupWidth * 0.5f);
    shadowBounds.setWidth(PitchToolHandles::buttonGroupWidth);
  }

  return shadowBounds;
}

juce::Rectangle<float>
PianoRollComponent::getPreviewButtonBounds(const Note &note) const
{
  const auto shadowBounds = getNoteHoverShadowBounds(note);

  constexpr float buttonGap = 4.0f;
  const float buttonWidth = static_cast<float>(previewButtonWidth);
  const float buttonHeight = static_cast<float>(previewButtonHeight);
  const float buttonGroupWidth =
      buttonWidth + buttonGap + static_cast<float>(resetButtonWidth);
  const float buttonX = shadowBounds.getCentreX() - buttonGroupWidth * 0.5f;
  const float buttonY = shadowBounds.getBottom() + 7.0f +
      (editMode == EditMode::Select ? PitchToolHandles::buttonHeight + 10.0f : 0.0f);
  return {buttonX, buttonY, buttonWidth, buttonHeight};
}

juce::Rectangle<float>
PianoRollComponent::getPreviewHoverBounds(const Note &note) const
{
  const float noteStartTime =
      static_cast<float>(framesToSeconds(note.getStartFrame()));
  const float noteEndTime =
      static_cast<float>(framesToSeconds(note.getEndFrame()));
  const float noteX = noteStartTime * pixelsPerSecond;
  const float noteW = std::max((noteEndTime - noteStartTime) * pixelsPerSecond,
                               4.0f);
  const float noteY = midiToY(note.getAdjustedMidiNote());
  const juce::Rectangle<float> noteBounds(noteX, noteY, noteW,
                                          pixelsPerSemitone);

  return noteBounds.getUnion(getPreviewButtonBounds(note))
      .getUnion(getResetButtonBounds(note))
      .expanded(4.0f);
}

juce::Rectangle<float>
PianoRollComponent::getResetButtonBounds(const Note &note) const
{
  constexpr float buttonGap = 4.0f;
  auto bounds = getPreviewButtonBounds(note);
  return {bounds.getRight() + buttonGap, bounds.getY(),
          static_cast<float>(resetButtonWidth),
          static_cast<float>(resetButtonHeight)};
}

juce::Rectangle<int>
PianoRollComponent::getPreviewButtonLocalBounds(const Note &note) const
{
  const auto bounds =
      getPreviewButtonBounds(note)
          .translated(static_cast<float>(pianoKeysWidth) -
                          static_cast<float>(scrollX),
                      static_cast<float>(headerHeight) -
                          static_cast<float>(scrollY));
  return {static_cast<int>(std::round(bounds.getX())),
          static_cast<int>(std::round(bounds.getY())), previewButtonWidth,
          previewButtonHeight};
}

juce::Rectangle<int>
PianoRollComponent::getResetButtonLocalBounds(const Note &note) const
{
  const auto bounds =
      getResetButtonBounds(note)
          .translated(static_cast<float>(pianoKeysWidth) -
                          static_cast<float>(scrollX),
                      static_cast<float>(headerHeight) -
                          static_cast<float>(scrollY));
  return {static_cast<int>(std::round(bounds.getX())),
          static_cast<int>(std::round(bounds.getY())), resetButtonWidth,
          resetButtonHeight};
}

void PianoRollComponent::updatePreviewButtonBounds()
{
  const bool isChangingPitch =
      (selectHandler_ && (selectHandler_->isSingleNoteDragging() ||
                          selectHandler_->getIsDeltaScaleDragging() ||
                          selectHandler_->getIsDeltaOffsetDragging())) ||
      (pitchToolController && pitchToolController->isDragging()) ||
      (pitchEditor && (pitchEditor->isDraggingNote() ||
                       pitchEditor->isDraggingMultiNotes()));

  const bool supportsNoteHoverControls =
      editMode == EditMode::Select || editMode == EditMode::Split ||
      editMode == EditMode::Timing;
  if (!hoveredNote || !project || !supportsNoteHoverControls ||
      isChangingPitch)
  {
    previewButton.setVisible(false);
    resetButton.setVisible(false);
    return;
  }

  const auto previewBounds = getPreviewButtonLocalBounds(*hoveredNote);
  const auto resetBounds = getResetButtonLocalBounds(*hoveredNote);
  const int horizontalScrollBarSize =
      showHorizontalScrollBar ? APP_SCROLLBAR_THICKNESS : 0;
  constexpr int verticalScrollBarSize = APP_SCROLLBAR_THICKNESS;
  const auto mainArea = getLocalBounds()
                            .withTrimmedLeft(pianoKeysWidth)
                            .withTrimmedTop(headerHeight)
                            .withTrimmedBottom(horizontalScrollBarSize)
                            .withTrimmedRight(verticalScrollBarSize);

  previewButton.setBounds(previewBounds);
  previewButton.setVisible(previewBounds.intersects(mainArea));
  resetButton.setBounds(resetBounds);
  resetButton.setVisible(resetBounds.intersects(mainArea));
}

Note *PianoRollComponent::findPreviewButtonNoteAt(float x, float y) const
{
  if (!hoveredNote || !project)
    return nullptr;

  return (getPreviewButtonBounds(*hoveredNote).contains(x, y) ||
          getResetButtonBounds(*hoveredNote).contains(x, y))
             ? hoveredNote
             : nullptr;
}

std::vector<Note *> PianoRollComponent::getResetTargetNotes(Note &note) const
{
  std::vector<Note *> targets{&note};
  if (!project || editMode != EditMode::Select)
    return targets;

  std::vector<Note *> selected;
  for (auto &candidate : project->getNotes())
    if (!candidate.isRestOrDeleted() && candidate.isSelected())
      selected.push_back(&candidate);
  return note.isSelected() && selected.size() > 1 ? selected : targets;
}

void PianoRollComponent::resetNoteEdits(Note &note, NoteRestoreMode mode)
{
  if (!project)
    return;

  const auto targets = getResetTargetNotes(note);
  if (mode == NoteRestoreMode::Amplitude)
  {
    std::vector<float> before, after(targets.size(), 0.0f);
    for (const auto* target : targets) before.push_back(target->getVolumeDb());
    if (before == after) return;
    applyRestoreAction(std::make_unique<AmplitudeAction>(
        *project, targets, before, after, pitchToolController->onAmplitudeEdited,
        "Restore Amplitude"));
    return;
  }

  const bool all = mode == NoteRestoreMode::All;
  applyRestoreAction(std::make_unique<ResetNoteEditsAction>(
      *project, targets, all || mode == NoteRestoreMode::Pitch,
      all || mode == NoteRestoreMode::Formant, all,
      all ? "Restore All Edits" : mode == NoteRestoreMode::Formant
          ? "Restore Formant" : "Restore Pitch",
      all ? createResetTimingAction(note) : nullptr));
}

bool PianoRollComponent::deleteSelectedSegments()
{
  if (!project || editMode != EditMode::Select)
    return false;

  std::vector<Note *> targets;
  for (auto &note : project->getNotes())
    if (!note.isRestOrDeleted() && note.isSelected())
      targets.push_back(&note);
  if (targets.empty())
    return false;

  // The timing part is built first, while the notes still hold their
  // edited frames: it restores the deleted segments' own ranges and moves
  // any shared-boundary companions back with them (Restore Timing rules).
  auto timing = createResetTimingAction(*targets.front());
  applyRestoreAction(std::make_unique<NoteDeleteAction>(
      *project, std::move(targets), std::move(timing)));
  return true;
}

void PianoRollComponent::applyRestoreAction(std::unique_ptr<UndoableAction> action)
{
  if (!action)
    return;

  // Same order as MainComponent::undo(): drop any transient drawing preview,
  // change the data, record history, then let the shared post-history path
  // refresh the UI and trigger the render.
  cancelPitchDrawingPreview();
  const bool requiresResynthesis = action->requiresAudioResynthesis();
  LOG("history: apply " + action->getName());
  action->redo();
  if (undoManager)
    undoManager->addAction(std::move(action));

  updatePitchToolHandlesFromSelection();
  updatePreviewButtonBounds();

  if (onHistoryActionApplied)
  {
    onHistoryActionApplied(requiresResynthesis);
    return;
  }

  // No host wiring (e.g. a bare component): keep the old behaviour.
  invalidateBasePitchCache();
  if (onPitchEdited)
    onPitchEdited();
  if (requiresResynthesis && onPitchEditFinished)
    onPitchEditFinished();
  repaint();
}

void PianoRollComponent::refreshLocalisedText()
{
  previewButton.setTooltip(TR("tooltip.context_audition"));
  resetButton.setTooltip(TR("tooltip.restore_original"));
}

void PianoRollComponent::showResetMenu(Note &note)
{
  juce::PopupMenu menu;
  menu.setLookAndFeel(&pitchPopupMenu::getLookAndFeel());
  const auto targets = getResetTargetNotes(note);
  const auto anyTarget = [&targets](bool (*predicate)(const Note&))
  {
    return std::any_of(targets.begin(), targets.end(),
                       [predicate](const Note* n) { return n && predicate(*n); });
  };
  const bool pitchChanged = anyTarget(hasPitchEdits);
  const bool formantChanged = anyTarget(hasFormantEdits);
  const bool amplitudeChanged = anyTarget(hasAmplitudeEdits);
  const bool timingChanged = anyTarget(hasTimingEdits);
  const bool anyChanged =
      pitchChanged || formantChanged || amplitudeChanged || timingChanged;

  const auto addItem = [&menu](int id, const juce::String& label, bool enabled)
  {
    juce::PopupMenu::Item item(label);
    item.itemID = id;
    item.isEnabled = enabled;
    item.customComponent = std::make_unique<pitchPopupMenu::MenuItemComponent>(
        label, false, std::function<void()>{}, false).release();
    menu.addItem(std::move(item));
  };
  addItem(1, TR("restore.pitch"), pitchChanged);
  addItem(3, TR("restore.formant"), formantChanged);
  addItem(4, TR("restore.amplitude"), amplitudeChanged);
  addItem(2, TR("restore.timing"), timingChanged);
  menu.addSeparator();
  addItem(5, TR("restore.all"), anyChanged);

  juce::Component::SafePointer<PianoRollComponent> safeThis(this);
  Note* notePtr = &note;
  menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&resetButton),
                     [safeThis, notePtr](int result)
  {
    if (safeThis == nullptr || !safeThis->project || result == 0)
      return;
    auto& notes = safeThis->project->getNotes();
    if (std::none_of(notes.begin(), notes.end(),
                     [notePtr](const Note& candidate)
                     { return &candidate == notePtr; }))
      return;
    if (result == 1)
      safeThis->resetNoteEdits(*notePtr);
    else if (result == 2)
      safeThis->resetNoteTiming(*notePtr);
    else if (result == 3)
      safeThis->resetNoteEdits(*notePtr, NoteRestoreMode::Formant);
    else if (result == 4)
      safeThis->resetNoteEdits(*notePtr, NoteRestoreMode::Amplitude);
    else if (result == 5)
      safeThis->resetNoteEdits(*notePtr, NoteRestoreMode::All);
  });
}

std::unique_ptr<UndoableAction> PianoRollComponent::createResetTimingAction(Note &note)
{
  if (!project)
    return {};

  auto& notes = project->getNotes();
  const auto targets = getResetTargetNotes(note);
  std::unordered_set<Note*> targetSet(targets.begin(), targets.end());
  std::unordered_map<Note*, NoteTimingState> desired;
  auto ensureDesired = [&](Note* candidate) -> NoteTimingState&
  {
    auto [it, inserted] = desired.emplace(
        candidate, NoteTimingState::capture(*candidate));
    juce::ignoreUnused(inserted);
    return it->second;
  };

  // Selected notes restore their own immutable ranges. Shared-boundary
  // companions outside the selection follow the restored selected edge.
  for (auto* target : targets)
  {
    if (!target)
      continue;

    Note* previous = nullptr;
    Note* next = nullptr;
    for (auto& candidate : notes)
    {
      if (&candidate == target || candidate.isRest())
        continue;
      if (candidate.getEndFrame() <= target->getStartFrame() &&
          (!previous || candidate.getEndFrame() > previous->getEndFrame()))
        previous = &candidate;
      if (candidate.getStartFrame() >= target->getEndFrame() &&
          (!next || candidate.getStartFrame() < next->getStartFrame()))
        next = &candidate;
    }

    const bool sharesLeftBoundary =
        previous && previous->getEndFrame() == target->getStartFrame();
    const bool sharesRightBoundary =
        next && next->getStartFrame() == target->getEndFrame();

    auto& targetState = ensureDesired(target);
    targetState.startFrame = target->getSrcStartFrame();
    targetState.endFrame = target->getSrcEndFrame();
    if (sharesLeftBoundary && targetSet.count(previous) == 0)
      ensureDesired(previous).endFrame = targetState.startFrame;
    if (sharesRightBoundary && targetSet.count(next) == 0)
      ensureDesired(next).startFrame = targetState.endFrame;
  }

  std::vector<NoteTimingState> before;
  std::vector<NoteTimingState> after;
  before.reserve(desired.size());
  after.reserve(desired.size());
  for (const auto& [affectedNote, targetState] : desired)
  {
    before.push_back(NoteTimingState::capture(*affectedNote));
    after.push_back(targetState);
  }

  return std::make_unique<TimingAction>(
      *project, std::move(before), std::move(after), "Restore Timing");
}

void PianoRollComponent::resetNoteTiming(Note &note)
{
  applyRestoreAction(createResetTimingAction(note));
}

void PianoRollComponent::triggerPreviewForNote(Note &note)
{
  if (!project)
    return;

  auto &notes = project->getNotes();
  auto it = std::find_if(notes.begin(), notes.end(),
                         [&note](const Note &candidate)
                         { return &candidate == &note; });
  if (it == notes.end())
    return;

  const auto sourceRegion = timingRegions::getSourceRegion(*project, note);

  auto isInSameRegion = [&](const Note &candidate)
  {
    return timingRegions::belongsTo(candidate, sourceRegion);
  };

  Note *startNote = &note;
  Note *endNote = &note;

  for (auto prev = it; prev != notes.begin();)
  {
    --prev;
    if (!prev->isRest() && isInSameRegion(*prev))
    {
      startNote = &(*prev);
      break;
    }
  }

  for (auto next = std::next(it); next != notes.end(); ++next)
  {
    if (!next->isRest() && isInSameRegion(*next))
    {
      endNote = &(*next);
      break;
    }
  }

  const int startFrame = std::max(0, startNote->getStartFrame());
  const int endFrame = std::max(startFrame, endNote->getEndFrame());
  setPreviewPlaybackState(endFrame > startFrame, startFrame, endFrame);

  if (endFrame > startFrame && onPreviewRegionRequested)
    onPreviewRegionRequested(startFrame, endFrame);
}

void PianoRollComponent::setPreviewPlaybackState(bool active, int startFrame,
                                                 int endFrame)
{
  previewPlaybackActive = active && endFrame > startFrame;
  previewPlaybackStartFrame = previewPlaybackActive ? startFrame : 0;
  previewPlaybackEndFrame = previewPlaybackActive ? endFrame : 0;
  previewPlaybackCurrentTime =
      previewPlaybackActive ? framesToSeconds(startFrame) : 0.0;
  repaint();
}

void PianoRollComponent::setPreviewPlaybackPosition(double timeSeconds)
{
  if (!previewPlaybackActive)
    return;

  if (std::abs(previewPlaybackCurrentTime - timeSeconds) < 0.0001)
    return;

  previewPlaybackCurrentTime = timeSeconds;
  repaint();
}

void PianoRollComponent::setHoveredNote(Note *note)
{
  if (hoveredNote == note)
    return;

  hoveredNote = note;
  updatePitchToolHandlesFromSelection();
  updatePreviewButtonBounds();
  repaint();
}

bool PianoRollComponent::viewStateValuesAreFinite() const
{
  if (!ViewStateDiagnostics::valueIsFinite(scrollX) || !ViewStateDiagnostics::valueIsFinite(scrollY) ||
      !ViewStateDiagnostics::valueIsFinite(pixelsPerSecond) || !ViewStateDiagnostics::valueIsFinite(pixelsPerSemitone))
    return false;
  if (coordMapper == nullptr)
    return true;
  return ViewStateDiagnostics::valueIsFinite(coordMapper->getScrollX()) &&
         ViewStateDiagnostics::valueIsFinite(coordMapper->getScrollY()) &&
         ViewStateDiagnostics::valueIsFinite(coordMapper->getPixelsPerSecond()) &&
         ViewStateDiagnostics::valueIsFinite(coordMapper->getPixelsPerSemitone());
}

void PianoRollComponent::syncViewStateToCoordMapper()
{
  if (coordMapper == nullptr)
    return;
  coordMapper->setPixelsPerSecond(pixelsPerSecond);
  coordMapper->setPixelsPerSemitone(pixelsPerSemitone);
  coordMapper->setScrollX(scrollX);
  coordMapper->setScrollY(scrollY);
}

int PianoRollComponent::countNotesInVisibleRange() const
{
  if (project == nullptr || coordMapper == nullptr)
    return 0;

  const double viewPps = coordMapper->getPixelsPerSecond();
  const double viewPpst = coordMapper->getPixelsPerSemitone();
  if (!ViewStateDiagnostics::valueIsFinite(viewPps) || !ViewStateDiagnostics::valueIsFinite(viewPpst) || viewPps <= 0.0 ||
      viewPpst <= 0.0)
    return 0;

  // The time axis must agree with what the note renderer actually
  // draws, or this count (and the content-free check built on it)
  // disagrees with the screen. NoteRenderer::draw culls purely in
  // project time: the visible window is [scrollX / pps,
  // (scrollX + componentWidth) / pps] with componentWidth = this
  // component's full width as passed to draw(), and note times are
  // framesToSeconds(getVisualStart/EndFrame()) - analysis frames via
  // HOP_SIZE / SAMPLE_RATE, not raw frames over the sample rate.
  // There is no timeline-start term: Track mode's offset shifts only
  // the ruler labels (CoordinateMapper's display offset), never the
  // drawn positions. An earlier version subtracted getTimelineStart()
  // here and divided the committed frames by the sample rate, so in
  // Track mode - and at any scrolled position - the window it tested
  // was not the window on screen.
  const double visibleStart = coordMapper->getScrollX() / viewPps;
  const double visibleEnd =
      (coordMapper->getScrollX() + static_cast<double>(getWidth())) /
      viewPps;
  const double topMidi =
      static_cast<double>(MAX_MIDI_NOTE) - coordMapper->getScrollY() / viewPpst;
  const double bottomMidi =
      static_cast<double>(MAX_MIDI_NOTE) -
      (coordMapper->getScrollY() +
       static_cast<double>(getVisibleContentHeight())) /
          viewPpst;

  // Mirror the renderer's culling, including its ghost range: in
  // segment style the source position of a timing-moved note is drawn
  // as a ghost, so a note counts as visible when either its visual
  // (edited) range or its source range intersects the window. (The
  // renderer itself does no vertical culling; the pitch band above is
  // kept so a view parked away from the content vertically still
  // reads as content-free.)
  const bool ghostMayShow = noteRenderer != nullptr &&
                            noteRenderer->isSegmentStyle() &&
                            !noteRenderer->isGreyscale();

  int count = 0;
  for (const auto &note : project->getNotes())
  {
    if (note.isRestOrDeleted())
      continue;
    const double noteStart =
        static_cast<double>(framesToSeconds(note.getVisualStartFrame()));
    const double noteEnd =
        static_cast<double>(framesToSeconds(note.getVisualEndFrame()));
    const double cullStart =
        ghostMayShow
            ? std::min(noteStart, static_cast<double>(framesToSeconds(
                                      note.getSrcStartFrame())))
            : noteStart;
    const double cullEnd =
        ghostMayShow
            ? std::max(noteEnd, static_cast<double>(framesToSeconds(
                                    note.getSrcEndFrame())))
            : noteEnd;
    const double midi = note.getAdjustedMidiNote();
    if (cullEnd >= visibleStart && cullStart <= visibleEnd &&
        midi >= bottomMidi - 1.0 && midi <= topMidi + 1.0)
      ++count;
  }
  return count;
}

void PianoRollComponent::logViewStateDiagnostics(const juce::String &tag) const
{
  juce::String line =
      tag + " " +
      ViewStateDiagnostics::formatViewState("viewState", scrollX, scrollY,
                                            pixelsPerSecond,
                                            pixelsPerSemitone);
  if (coordMapper != nullptr)
    line += " " + ViewStateDiagnostics::formatViewState(
                      "coordMapper", coordMapper->getScrollX(),
                      coordMapper->getScrollY(),
                      coordMapper->getPixelsPerSecond(),
                      coordMapper->getPixelsPerSemitone());
  if (project != nullptr)
    line += " " + ViewStateDiagnostics::formatProject(
                      "project",
                      static_cast<int>(project->getNotes().size()),
                      static_cast<int>(project->getAudioData().f0.size()),
                      project->getAudioData().waveform.getNumSamples());
  else
    line += " project{none}";
  line += " notesInVisibleRange=" + juce::String(countNotesInVisibleRange());
  line += juce::String(" lastSync=") + juce::String(lastViewStateSyncSource);
  line += " size=" + juce::String(getWidth()) + "x" +
          juce::String(getHeight());
  ViewStateDiagnostics::logLine(line);
}

void PianoRollComponent::recoverFromCorruptViewState(const char *reason)
{
  // Re-entrancy guard: recovery itself triggers updateScrollBars()
  // (via the fit), which must not start a second recovery.
  if (recoveringViewState)
  {
    pixelsPerSecond = DEFAULT_PIXELS_PER_SECOND;
    pixelsPerSemitone = DEFAULT_PIXELS_PER_SEMITONE;
    scrollX = getFitTimelineStart() * static_cast<double>(pixelsPerSecond);
    scrollY = 0.0;
    syncViewStateToCoordMapper();
    return;
  }
  recoveringViewState = true;

  // Record the corrupt values before touching anything; this line is
  // the evidence that separates a corrupt view state from a lost
  // project in the next trial log.
  juce::String line = juce::String("viewstate-recover reason=") +
                      juce::String(reason) + " " +
                      ViewStateDiagnostics::formatViewState(
                          "viewState", scrollX, scrollY, pixelsPerSecond,
                          pixelsPerSemitone);
  if (coordMapper != nullptr)
    line += " " + ViewStateDiagnostics::formatViewState(
                      "coordMapper", coordMapper->getScrollX(),
                      coordMapper->getScrollY(),
                      coordMapper->getPixelsPerSecond(),
                      coordMapper->getPixelsPerSemitone());
  if (project != nullptr)
    line += " " + ViewStateDiagnostics::formatProject(
                      "project",
                      static_cast<int>(project->getNotes().size()),
                      static_cast<int>(project->getAudioData().f0.size()),
                      project->getAudioData().waveform.getNumSamples());
  ViewStateDiagnostics::logLine(line);

  fitViewToContent();
  lastViewStateSyncSource = "recoverFromCorruptViewState";
  logViewStateDiagnostics("after-recover");
  recoveringViewState = false;
}

void PianoRollComponent::fitViewToContent()
{
  // Sanitize both stores first: the fit below calls
  // fitPitchRangeToView(), which re-enters updateScrollBars(); the
  // CoordinateMapper must already hold finite values by then, or the
  // re-entrant call would attempt its own recovery and recurse.
  pixelsPerSecond = DEFAULT_PIXELS_PER_SECOND;
  pixelsPerSemitone = DEFAULT_PIXELS_PER_SEMITONE;
  scrollX = getFitTimelineStart() * static_cast<double>(pixelsPerSecond);
  scrollY = 0.0;
  syncViewStateToCoordMapper();

  // Horizontal: fit the content into the view when its extent is
  // known (the same state the batch-3 initial fit produces), otherwise
  // fall back to the default zoom at the timeline start. The fit
  // measures getFitTimelineLength(), not the scroll ruler: a recovery
  // fit must not compress the content against host extents the
  // playhead has reached (batch 4 fix, 0.4.2).
  const int visibleWidth = getVisibleContentWidth();
  const double totalTime = getFitTimelineLength();
  float fittedPps = DEFAULT_PIXELS_PER_SECOND;
  if (visibleWidth > 0 && totalTime > 0.0)
    fittedPps = juce::jlimit(MIN_PIXELS_PER_SECOND, MAX_PIXELS_PER_SECOND,
                             static_cast<float>(visibleWidth / totalTime));
  pixelsPerSecond = fittedPps;
  scrollX = getFitTimelineStart() * static_cast<double>(fittedPps);

  // Vertical: fit the project's pitch range when there are notes to
  // fit, otherwise reset to the default zoom at the top.
  bool fittedVertically = false;
  if (project != nullptr && getVisibleContentHeight() > 0)
  {
    float minMidi = std::numeric_limits<float>::max();
    float maxMidi = std::numeric_limits<float>::lowest();
    for (const auto &note : project->getNotes())
    {
      if (note.isRestOrDeleted())
        continue;
      const float midi = note.getAdjustedMidiNote();
      minMidi = std::min(minMidi, midi);
      maxMidi = std::max(maxMidi, midi);
    }
    if (minMidi <= maxMidi)
    {
      fitPitchRangeToView(minMidi, maxMidi);
      fittedVertically = true;
    }
  }
  if (!fittedVertically)
  {
    pixelsPerSemitone = DEFAULT_PIXELS_PER_SEMITONE;
    scrollY = 0.0;
  }

  syncViewStateToCoordMapper();
}

bool PianoRollComponent::recoverIfNoContentVisible(const char *reason)
{
  if (project == nullptr || coordMapper == nullptr)
    return false;
  // With no real size yet (restore can run before the first layout)
  // the visible range is meaningless; the check would misfire on every
  // open. The finite-value guards still apply in that case.
  if (getVisibleContentWidth() <= 0 || getVisibleContentHeight() <= 0)
    return false;

  int totalSegments = 0;
  for (const auto &note : project->getNotes())
    if (!note.isRestOrDeleted())
      ++totalSegments;
  if (totalSegments == 0)
    return false;
  if (countNotesInVisibleRange() > 0)
    return false;

  // The project has segments but the current view shows none of them:
  // a finite-but-degenerate view (e.g. a restored scroll far past the
  // content). Treat it like corruption and refit.
  logViewStateDiagnostics(juce::String("content-free-view:") +
                          juce::String(reason));
  fitViewToContent();
  lastViewStateSyncSource = "recoverIfNoContentVisible";
  logViewStateDiagnostics("after-content-fit");
  return true;
}

void PianoRollComponent::updateScrollBars()
{
  // Batch 3.2: this runs on every resize and at the end of most view
  // operations, which makes it the reconciliation point for the two
  // view-state stores. A non-finite value in either store can never
  // heal on its own (JUCE's jlimit passes NaN straight through), so
  // recover to a fit-equivalent state first; otherwise complete the
  // sync batch 3.1 started by pushing the zoom factors to the
  // CoordinateMapper too, not just the scroll offsets, so the values
  // viewport capture reads (viewState) and the values the renderers
  // read (coordMapper) cannot drift apart across a resize.
  if (!viewStateValuesAreFinite())
  {
    if (coordMapper != nullptr)
      recoverFromCorruptViewState("updateScrollBars");
  }
  else if (coordMapper != nullptr &&
           (std::abs(static_cast<double>(coordMapper->getPixelsPerSecond()) -
                     static_cast<double>(pixelsPerSecond)) >= 0.01 ||
            std::abs(static_cast<double>(
                         coordMapper->getPixelsPerSemitone()) -
                     static_cast<double>(pixelsPerSemitone)) >= 0.01))
  {
    coordMapper->setPixelsPerSecond(pixelsPerSecond);
    coordMapper->setPixelsPerSemitone(pixelsPerSemitone);
    lastViewStateSyncSource = "updateScrollBars(zoom-sync)";
  }

  if (project)
  {
    float totalHeight = (MAX_MIDI_NOTE - MIN_MIDI_NOTE + 1) * pixelsPerSemitone;

    int visibleWidth = getVisibleContentWidth();
    int visibleHeight = getVisibleContentHeight();
    scrollX = clampScrollX(scrollX);
    coordMapper->setScrollX(scrollX);

    // Re-validate the vertical view state against the current height,
    // mirroring the scrollX clamp above (this runs on every resize): a
    // taller window lowers the maximum scroll, and leaving the old value
    // in place - or letting the scrollbar below adopt it - could park the
    // view outside the pitch space with the segments nowhere on screen.
    const double maxScrollY =
        std::max(0.0, static_cast<double>(totalHeight) -
                          static_cast<double>(visibleHeight));
    scrollY = juce::jlimit(0.0, maxScrollY, scrollY);
    coordMapper->setScrollY(scrollY);

    // Batch 4 (diagnosis candidate C): JUCE may synchronously call
    // scrollBarMoved back from these setters with a value it clamped
    // into the new range. That value is an echo of the programmatic
    // setup, not a user scroll, so scrollBarMoved's state writes are
    // suppressed for the duration (see syncingScrollBars).
    syncingScrollBars = true;
    horizontalScrollBar.setRangeLimits(
        getTimelineStart() * pixelsPerSecond,
        std::max(getTimelineStart() * pixelsPerSecond +
                     static_cast<double>(visibleWidth),
                 getTimelineDuration() * pixelsPerSecond));
    horizontalScrollBar.setCurrentRange(scrollX, visibleWidth);

    verticalScrollBar.setRangeLimits(0, totalHeight);
    verticalScrollBar.setCurrentRange(scrollY, visibleHeight);
    syncingScrollBars = false;
  }
}

double PianoRollComponent::getTimelineStart() const
{
  // The canvas starts at the host's time zero, which in the active
  // modification's time can be negative (a region placed later in the
  // song than its offset in the take) or positive. Batch 5.2: Clip
  // mode uses the same expression Track mode always used, so the
  // ruler and the scroll range extend left of the clip head by the
  // region's host lead-in (the display offset in seconds) - the clip
  // no longer has to be edited glued to the left edge. Project time
  // itself is unchanged: project zero stays the content start, fits
  // keep anchoring there (getFitTimelineStart), the analysis window
  // and the archive format are untouched, and with no display offset
  // (non-ARA) the start stays 0.
  return timelineToProject(0.0);
}

double PianoRollComponent::getTimelineDuration() const
{
  if (trackViewMode)
  {
    // The track's extent: every region on it plus the active region. The
    // rest of the active take is hidden in Track mode, so it does not extend
    // the timeline.
    double end = std::max(liveTimelineEndSeconds, hostTimelineEndSeconds);
    if (regionPreviewsEndSeconds > 0.0)
      end = std::max(end, timelineToProject(regionPreviewsEndSeconds));
    if (const auto span = getTrackModeActiveSpan())
      end = std::max(end, span->second);
    else if (project != nullptr)
      end = std::max(end, static_cast<double>(
                              project->getAudioData().getDuration()));
    end += getTimelineBarSeconds();
    return std::max(end, getTimelineStart() + getTimelineBarSeconds());
  }

  const double projectDuration =
      project ? static_cast<double>(project->getAudioData().getDuration()) : 0.0;
  double timelineDuration =
      std::max({projectDuration, liveTimelineEndSeconds, hostTimelineEndSeconds});

  // ARA region projects contain a playback range; give the editor one full bar
  // of writable-looking canvas after the real project end without extending
  // the underlying audio or playback range.
  if (project != nullptr &&
      !project->getAudioData().playbackRegionRanges.empty())
    timelineDuration += getTimelineBarSeconds();

  return timelineDuration;
}

double PianoRollComponent::getTimelineLength() const
{
  return std::max(0.0, getTimelineDuration() - getTimelineStart());
}

double PianoRollComponent::getFitTimelineLength() const
{
  if (trackViewMode)
    return getTimelineLength();

  // Clip mode: the content is the project itself, plus the one bar of
  // writable-looking canvas ARA region projects get - the project
  // branch of getTimelineDuration(), minus the live/host extents.
  // Those extents grow with ordinary host behaviour (the playhead
  // passing the region, a click far down the song) and are not
  // content, so a fit must not measure against them.
  const double projectDuration =
      project ? static_cast<double>(project->getAudioData().getDuration())
              : 0.0;
  double contentDuration = projectDuration;
  if (project != nullptr &&
      !project->getAudioData().playbackRegionRanges.empty())
    contentDuration += getTimelineBarSeconds();
  // Batch 5.2: measured from the content start, not the scroll
  // ruler's start - the Clip-mode ruler now reaches left into the
  // host lead-in, which is not content and must not widen the fit.
  return std::max(0.0, contentDuration - getFitTimelineStart());
}

double PianoRollComponent::getFitTimelineStart() const
{
  // Track mode's canvas is the song, so its content starts at the
  // timeline start. Clip mode's content is the project, which starts
  // at project time zero however far left the scroll ruler reaches.
  return trackViewMode ? getTimelineStart() : 0.0;
}

double PianoRollComponent::clampScrollX(double x) const
{
  const double minScrollX = getTimelineStart() * pixelsPerSecond;
  const double maxScrollX =
      std::max(minScrollX, getTimelineDuration() * pixelsPerSecond -
                               static_cast<double>(getVisibleContentWidth()));
  return juce::jlimit(minScrollX, maxScrollX, x);
}

std::optional<std::pair<double, double>>
PianoRollComponent::getTrackModeActiveSpan() const
{
  if (!trackViewMode || project == nullptr)
    return std::nullopt;
  const auto &ranges = project->getAudioData().playbackRegionRanges;
  if (ranges.empty() || ranges.front().second <= ranges.front().first)
    return std::nullopt;
  return ranges.front();
}

void PianoRollComponent::setTrackViewMode(bool shouldShowTrack)
{
  if (trackViewMode == shouldShowTrack)
    return;

  trackViewMode = shouldShowTrack;
  if (coordMapper)
    coordMapper->setViewStartSeconds(getTimelineStart());
  waveformBackgroundRenderer->setProjectDrawRange(getTrackModeActiveSpan());
  invalidateWaveformCache();
  setHoveredNote(nullptr);
  updateScrollBars();
  updatePreviewButtonBounds();
  repaint();
}

void PianoRollComponent::reapplyBasePitchForNote(Note *note)
{
  if (!note || !project)
    return;

  auto &audioData = project->getAudioData();
  int startFrame = note->getStartFrame();
  int endFrame = note->getEndFrame();
  int f0Size = static_cast<int>(audioData.f0.size());

  // Reapply base + delta from dense curves
  for (int i = startFrame; i < endFrame && i < f0Size; ++i)
  {
    float base = (i < static_cast<int>(audioData.basePitch.size()))
                     ? audioData.basePitch[static_cast<size_t>(i)]
                     : 0.0f;
    float delta = (i < static_cast<int>(audioData.deltaPitch.size()))
                      ? audioData.deltaPitch[static_cast<size_t>(i)]
                      : 0.0f;
    audioData.f0[i] = midiToFreq(base + delta);
  }

  // Always set F0 dirty range for synthesis (needed for undo/redo to trigger
  // resynthesis)
  project->markNoteEditDirtyRange(startFrame, endFrame);

  // Trigger repaint
  repaint();
}

void PianoRollComponent::cancelPitchDrawingPreview()
{
  if (pitchDrawingHandler_ && pitchDrawingHandler_->isActive())
    pitchDrawingHandler_->cancel();
}

void PianoRollComponent::drawSelectionRect(juce::Graphics &g)
{
  if (!boxSelector || !boxSelector->isSelecting())
    return;

  auto rect = boxSelector->getSelectionRect();

  // Draw semi-transparent fill
  g.setColour(juce::Colours::white.withAlpha(0.05f));
  g.fillRect(rect);

  // Draw border
  g.setColour(juce::Colours::white.withAlpha(0.25f));
  g.drawRect(rect, 1.0f);
}
