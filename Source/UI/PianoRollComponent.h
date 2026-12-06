#pragma once

#include "../JuceHeader.h"
#include "../Models/Project.h"
#include "../Utils/Constants.h"
#include "../Utils/HarmonyUtils.h"
#include "../Utils/TransformParams.h"
#include "../Utils/Localization.h"
#include "../Utils/BasePitchPreview.h"
#include "../Undo/UndoActions.h"
#include "Commands.h"
#include "PianoRoll/BoxSelector.h"
#include "PianoRoll/CoordinateMapper.h"
#include "PianoRoll/GridRenderer.h"
#include "PianoRoll/NoteRenderer.h"
#include "PianoRoll/NoteSplitter.h"
#include "PianoRoll/PianoKeysRenderer.h"
#include "PianoRoll/PitchCurveRenderer.h"
#include "PianoRoll/PitchEditor.h"
#include "PianoRoll/TimelineRenderer.h"
#include "PianoRoll/WaveformBackgroundRenderer.h"
#include "PianoRoll/PitchToolController.h"
#include "PianoRoll/PitchToolHandles.h"
#include "PianoRoll/PianoRollViewState.h"
#include "PianoRoll/ScrollZoomController.h"
#include "Buttons.h"
#include "RegionPreview.h"

#include <memory>
#include <optional>

class PitchUndoManager;
class PianoRollInteractionContext;

// Interaction handler forward declarations
class InteractionHandler;
class LoopDragHandler;
class SelectHandler;
class SplitHandler;
class PitchDrawingHandler;
class TimingHandler;

/**
 * Piano roll component for displaying and editing notes.
 * Supports DPI-aware scaling for multi-monitor setups.
 */
class PianoRollComponent : public juce::Component,
                           public juce::ScrollBar::Listener,
                           public juce::KeyListener,
                           public juce::TooltipClient
{
  friend class PianoRollInteractionContext;
  friend struct PianoRollComponentTestAccess;

public:
  using juce::Component::keyPressed;

  static constexpr int pianoKeysWidth = 30;
  static constexpr int timelineHeight = 18;
  static constexpr int loopTimelineHeight = 16;
  static constexpr int headerHeight = timelineHeight + loopTimelineHeight;
  static constexpr juce::int64 minDragRepaintInterval = 16; // ~60fps max

  PianoRollComponent();
  ~PianoRollComponent() override;

  // Snap for a note drag: Shift = Off, Cmd = Absolute, Alt = Relative,
  // otherwise the configured mode (VariAudio Pitch Snap Mode).
  PitchEditor::DragSnapKind resolveDragSnapKind(
      const juce::ModifierKeys &mods) const;
  void setAbsoluteDragSnap(bool absolute) { absoluteDragSnap = absolute; }
  bool getAbsoluteDragSnap() const { return absoluteDragSnap; }

  // True where a drag should pan the view: no segment, control or button,
  // and outside the waveform band (component coordinates).
  bool isEmptyCanvasPoint(juce::Point<float> position);

  // Forget hover and smart-control pointers into the note list. Call after
  // anything that may rebuild the list (undo/redo, merge, split).
  void dropTransientNotePointers();

  // Adjacent segment that shares a boundary in time and source, or nullptr.
  Note *findContiguousNeighbour(const Note &note, bool next) const;

  // Inspector sliders (VariAudio section). They act on the selected
  // segments, or on every segment when nothing is selected; one slider
  // gesture is one undo step.
  enum class InspectorParam { CorrectPitch, FlattenCurve, PitchDrift, Formant, Volume };
  std::vector<Note *> getInspectorTargets() const;
  // Value shown for the first target, or nullopt when there are no targets.
  std::optional<float> getInspectorValue(InspectorParam param) const;
  void beginInspectorEdit(InspectorParam param);
  void setInspectorEditValue(float value);
  void endInspectorEdit();
  bool isInspectorEditActive() const { return inspectorEditActive; }

  // VariAudio "Show All Smart Controls" (false = default set only).
  void setShowAllSmartControls(bool showAll);
  bool getShowAllSmartControls() const { return showAllSmartControls; }

  // Moves the selected notes (or every note when nothing is selected) by a
  // scale-degree interval in the project key, as one undoable step.
  HarmonyUtils::Result applyHarmonyInterval(HarmonyUtils::Interval interval,
                                            bool up);

  void paint(juce::Graphics &g) override;
  void resized() override;
  void mouseDown(const juce::MouseEvent &e) override;
  void mouseDrag(const juce::MouseEvent &e) override;
  void mouseUp(const juce::MouseEvent &e) override;
  void mouseMove(const juce::MouseEvent &e) override;
  void mouseEnter(const juce::MouseEvent &e) override;
  void mouseExit(const juce::MouseEvent &e) override;
  juce::String getTooltip() override;
  void mouseDoubleClick(const juce::MouseEvent &e) override;
  void mouseWheelMove(const juce::MouseEvent &e,
                      const juce::MouseWheelDetails &wheel) override;
  void mouseMagnify(const juce::MouseEvent &e, float scaleFactor) override;
  void modifierKeysChanged(const juce::ModifierKeys &modifiers) override;

  // Focus handling - re-grab focus when lost (important for plugin mode)
  void focusLost(FocusChangeType cause) override;
  void focusGained(FocusChangeType cause) override;

  // KeyListener
  bool keyPressed(const juce::KeyPress &key) override;
  bool keyPressed(const juce::KeyPress &key,
                  juce::Component *originatingComponent) override;

  void requestCanvasKeyboardFocus();

  // ScrollBar::Listener
  void scrollBarMoved(juce::ScrollBar *scrollBar,
                      double newRangeStart) override;

  // Project
  void setProject(Project *proj);
  void beginLiveRecordingWaveform(double sampleRate,
                                  double timelineOffsetSeconds);
  void appendLiveRecordingWaveform(const juce::AudioBuffer<float> &buffer);
  // Extends the plugin canvas to include the furthest host playhead position.
  bool extendTimelineTo(double endSeconds);
  Project *getProject() const { return project; }
  std::vector<Note *> getSelectedNotes() const;
  PianoRollInteractionContext &getInteractionContext()
  {
    return *interactionContext;
  }

  // Undo Manager
  void setUndoManager(PitchUndoManager *manager);
  PitchUndoManager *getUndoManager() const { return undoManager; }

  // Cursor
  void setCursorTime(double time);
  void setPlaybackActive(bool active);
  double getCursorTime() const { return cursorTime; }

  // Zoom with optional center point
  void setPixelsPerSecond(float pps, bool centerOnCursor = false);
  void setPixelsPerSemitone(float pps, float anchorContentY = -1.0f);
  float getPixelsPerSecond() const { return pixelsPerSecond; }
  float getPixelsPerSemitone() const { return pixelsPerSemitone; }

  // Scale-grid visualization
  void setScaleMode(ScaleMode mode);
  void setScaleRootNote(int noteInOctave);
  void refreshScaleFromProject();
  void setScaleRootPreview(std::optional<int> noteInOctave);
  void setScaleModePreview(std::optional<ScaleMode> mode);
  void setSnapToSemitoneDrag(bool enabled);
  void setDragSnapMode(DragSnapMode mode);
  void setPitchReferenceHz(int hz);
  void setTimelineDisplayMode(TimelineDisplayMode mode);

  // Where the drawn content currently sits on the host timeline. Display only:
  // nothing in the project moves. May be negative. See CoordinateMapper.
  void setTimelineDisplayOffset(double seconds);
  double projectToTimeline(double projectSeconds) const;
  double timelineToProject(double timelineSeconds) const;
  void setTimelineBeatSignature(int numerator, int denominator);
  void setTimelineTempoBpm(double bpm);
  void setTimelineGridDivision(TimelineGridDivision division);
  void setTimelineSnapCycle(bool enabled);

  // Enable/disable cycle (loop) range editing on the timeline strip.
  // Turned off in non-ARA plugin mode, where the host transport is not ours
  // to drive.
  void setCycleEditEnabled(bool enabled);
  bool isCycleEditEnabled() const { return cycleEditEnabled; }

  // Scroll
  void setScrollX(double x);
  double getScrollX() const { return scrollX; }
  void setScrollY(double y);
  double getScrollY() const { return scrollY; }
  // Batch 3.2: if the bound project has segments but none of them fall
  // inside the visible range (a finite-but-degenerate view, e.g. a
  // restored scroll parked far past the content), refit the view to the
  // content and return true.
  bool recoverIfNoContentVisible(const char *reason);
  // Batch 4 (diagnosis candidate E) added this so a restored
  // viewport superseded the one-time initial fit. Batch 4 fix
  // (0.4.2) abolished the initial fit itself, so nothing reads the
  // flag any more; the call from MainComponent::restoreViewportState
  // is retained as a no-op safeguard.
  void suppressInitialFit() { initialFitDone = true; }
  // Batch 3.2: append one diagnostics line with both view-state stores
  // and the bound project's summary (see ViewStateDiagnostics).
  void logViewStateDiagnostics(const juce::String &tag) const;
  // End of the scrollable timeline, in the canvas's (project) time.
  double getTimelineDuration() const;
  // Start of the scrollable timeline: the host's time zero, expressed
  // in project time (may be negative when the region sits later in
  // the song than its offset in the take). Batch 5.2: Clip mode uses
  // the same expression, so the ruler and the scroll range extend
  // left of the clip head by the region's host lead-in; with no
  // display offset (non-ARA) it is 0, as before.
  double getTimelineStart() const;
  double getTimelineLength() const;
  // Batch 4 fix (0.4.2): the length horizontal fits measure against.
  // In Clip mode a fit measures the content only - the project
  // duration plus the one writable bar ARA region projects get -
  // never the host extents the playhead has reached: a fit that
  // measured those compressed the content into a sliver at the front
  // of the view whenever it fired after playback had ranged far past
  // the region. Track mode keeps the scroll ruler above. The scroll
  // range itself (getTimelineLength()) is unchanged either way.
  double getFitTimelineLength() const;
  // Batch 5.2: where a horizontal fit lands and what it measures
  // from - the content start, which is project time zero. In Track
  // mode that is the timeline start itself; in Clip mode the scroll
  // ruler now reaches left of the content (the host lead-in), and a
  // fit must not measure or land on that lead-in.
  double getFitTimelineStart() const;
  // Host-timeline seconds at the left edge of the view.
  double getHostScrollSeconds() const;

  // Track mode (ARA): show the whole track on the host timeline. The canvas
  // stays in the active modification's time; only its scrollable range
  // widens to the song, the active take is clipped to its region, and the
  // other regions (setRegionPreviews) are drawn and clickable. Clip mode is
  // the plain source view.
  void setTrackViewMode(bool shouldShowTrack);
  bool isTrackViewMode() const { return trackViewMode; }
  void centerOnPitchRange(float minMidi, float maxMidi);
  bool centerOnCurrentPitchRange();
  void fitPitchRangeToView(float minMidi, float maxMidi);
  int getVisibleContentWidth() const;
  int getVisibleContentHeight() const;
  void setHorizontalScrollBarVisible(bool shouldShow);

  // Edit mode
  void setEditMode(EditMode mode);
  EditMode getEditMode() const { return editMode; }
  // Batch 8.1: true while the spring-loaded pen (Shift+Alt) is
  // borrowed from Select mode. Shift+Alt presses on a segment or the
  // pitch-tool handles then still belong to Select's Alt gestures
  // (see mouseDown); presses elsewhere draw with the pen.
  void setSpringPenFromSelect(bool active) { springPenFromSelect_ = active; }

  // Cancel any transient pitch edit before undo/redo changes project history.
  void cancelPitchDrawingPreview();

  // View settings
  void setShowDeltaPitch(bool show)
  {
    showDeltaPitch = show;
    repaint();
  }
  void setShowBasePitch(bool show)
  {
    showBasePitch = show;
    repaint();
  }
  void setShowSegmentsDebug(bool show)
  {
    showSegmentsDebug = show;
    repaint();
  }
  void setShowGameValuesDebug(bool show)
  {
    showGameValuesDebug = show;
    repaint();
  }
  void setShowNoteFramesDebug(bool show)
  {
    showNoteFramesDebug = show;
    repaint();
  }
  void setShowUvInterpolationDebug(bool show)
  {
    showUvInterpolationDebug = show;
    repaint();
  }
  void setShowActualF0Debug(bool show)
  {
    showActualF0Debug = show;
    repaint();
  }
  void setShowCleanedF0Debug(bool show)
  {
    showCleanedF0Debug = show;
    repaint();
  }
  void setShowVocoderF0Debug(bool show)
  {
    showVocoderF0Debug = show;
    repaint();
  }
  bool getShowDeltaPitch() const { return showDeltaPitch; }
  bool getShowBasePitch() const { return showBasePitch; }

  // Callbacks
  std::function<void(EditMode)> onEditModeRequested;
  // Option/Alt-double-click on empty space (VariAudio: zoom to show all).
  std::function<void()> onZoomFullRequested;
  std::function<void()> onUndoRequested;
  std::function<void()> onRedoRequested;
  std::function<void(Note *)> onNoteSelected;
  std::function<void()> onPitchEdited;
  std::function<void()> onPitchEditFinished; // Called when dragging ends
  std::function<void()> onAmplitudeEdited; // Gain commit, undo, or redo
  // Restore actions are applied here and then handed to the host exactly as
  // an undo/redo is: same UI refresh, same resynthesis trigger, nothing sent
  // to the plugin before the render lands. The argument mirrors
  // UndoableAction::requiresAudioResynthesis().
  std::function<void(bool requiresResynthesis)> onHistoryActionApplied;
  std::function<void()> onPitchPreviewRenderRequested;
  std::function<void()> onPitchEditCommitted;
  std::function<void(const Note &)> onNoteDragAudition;
  std::function<void()> onNoteDragAuditionFinished;
  std::function<void(int midiNote)> onPianoKeyAudition;
  std::function<void()> onPianoKeyAuditionFinished;
  std::function<void()> onCursorMoved;
  std::function<void(double)> onSeek;
  // Invoked for a double-click on unoccupied canvas space. The owner seeks
  // before toggling transport so playback starts or stops at that position.
  std::function<void(double)> onCanvasEmptyDoubleClick;
  std::function<void(float)> onZoomChanged;
  std::function<void(double)> onScrollChanged;
  std::function<void(const LoopRange &)> onLoopRangeChanged;
  std::function<void(int, int)> onPreviewRegionRequested;
  std::function<void(int, int)>
      onReinterpolateUV; // Called to re-infer UV regions (startFrame, endFrame)

  void setPreviewPlaybackState(bool active, int startFrame, int endFrame);
  void setPreviewPlaybackPosition(double timeSeconds);

  // ARA: every region of the track, drawn behind the editable project. The
  // active entry keeps the region backdrop; the others are dimmed read-only
  // previews. A click inside an inactive region fires onInactiveRegionClicked
  // so the owner can make it active; if the owner swaps the project in
  // synchronously, the same click continues into the new region (selecting
  // or dragging the note under the pointer).
  void setRegionPreviews(MainViewRegionPreviewList previews);
  std::function<void(const juce::String &)> onInactiveRegionClicked;

private:
  enum class NoteRenderPass
  {
    Body,
    Overlay,
    HoverShadow,
    HoveredBody
  };

  void drawBackgroundWaveform(juce::Graphics &g,
                              const juce::Rectangle<int> &visibleArea);
  void drawGrid(juce::Graphics &g, bool drawRowBackgrounds = true,
                bool drawGridLines = true);
  void drawTimeline(juce::Graphics &g);
  void drawLoopTimeline(juce::Graphics &g);
  void drawNotes(juce::Graphics &g, NoteRenderPass pass);
  void drawPitchCurves(juce::Graphics &g);
  void drawPianoKeys(juce::Graphics &g);
  void drawSelectionRect(juce::Graphics &g); // Box selection rectangle
  void drawAudioSourceRegionOverlay(juce::Graphics &g);
  void drawRegionPreviews(juce::Graphics &g);
  // Track mode: inactive regions' notes and pitch curves, drawn with the same
  // renderers as the active region and then greyed.
  // Notes of pinned tracks: inactive-region bodies, outlined in track colour.
  void drawPinnedTrackNotes(juce::Graphics &g,
                            const juce::Rectangle<int> &mainArea);
  void drawInactiveRegionEdits(juce::Graphics &g,
                               const juce::Rectangle<int> &mainArea);
  const MainViewRegionPreview *findActiveRegionPreview() const;
  bool previewContains(const MainViewRegionPreview &region,
                       double projectSeconds) const;
  double clampScrollX(double x) const;
  // The active region's span in project time, only in Track mode.
  std::optional<std::pair<double, double>> getTrackModeActiveSpan() const;
  const MainViewRegionPreview* findTrackRegionAtPointer(juce::Point<float>, bool notesOnly = false) const;
  bool prepareTrackPointer(juce::Point<float>, bool notesOnly = false);
  void drawLoopOverlay(juce::Graphics &g);
  void drawGameChunksDebugOverlay(juce::Graphics &g);
  void drawGameValuesDebugOverlay(juce::Graphics &g);
  void updatePitchToolHandlesFromSelection();

  float midiToY(float midiNote) const;
  float yToMidi(float y) const;
  float timeToX(double time) const;
  double xToTime(float x) const;
  double getTimelineQuarterNoteSeconds() const;
  double getTimelineBeatSeconds() const;
  double getTimelineBarSeconds() const;
  double getTimelineGridSeconds() const;
  bool shouldSnapCycleToGrid() const;
  double snapTimeToTimelineGrid(double timeSeconds) const;
  bool isCanvasPoint(const juce::MouseEvent &e) const;
  void applyModifierPanDrag(const juce::MouseEvent &e);
  void updateMouseCursorForEditMode();

  Note *findNoteAt(float x, float y);
  Note *findPreviewButtonNoteAt(float x, float y) const;
  juce::Rectangle<float> getPreviewButtonBounds(const Note &note) const;
  juce::Rectangle<float> getNoteHoverShadowBounds(const Note &note) const;
  juce::Rectangle<float> getResetButtonBounds(const Note &note) const;
  juce::Rectangle<float> getPreviewHoverBounds(const Note &note) const;
  juce::Rectangle<int> getPreviewButtonLocalBounds(const Note &note) const;
  juce::Rectangle<int> getResetButtonLocalBounds(const Note &note) const;
  void updatePreviewButtonBounds();
  void triggerPreviewForNote(Note &note);
  std::vector<Note *> getResetTargetNotes(Note &note) const;
  enum class NoteRestoreMode { Pitch, Formant, Amplitude, All };
  void resetNoteEdits(Note &note, NoteRestoreMode mode = NoteRestoreMode::Pitch);
  std::unique_ptr<UndoableAction> createResetTimingAction(Note &note);
  void resetNoteTiming(Note &note);
  // Runs a Restore action, records it, and reports it via
  // onHistoryActionApplied so it is processed like undo/redo.
  void applyRestoreAction(std::unique_ptr<UndoableAction> action);
  void showResetMenu(Note &note);
  void setHoveredNote(Note *note);
  void updateScrollBars();
  // Batch 3.2: view-state integrity. The renderers read the
  // CoordinateMapper while viewport capture reads viewState, so the two
  // stores must agree and stay finite; these helpers enforce that.
  bool viewStateValuesAreFinite() const;
  void syncViewStateToCoordMapper();
  void fitViewToContent();
  void recoverFromCorruptViewState(const char *reason);
  // Notes whose time/pitch span intersects the visible range, computed
  // from the CoordinateMapper (what paint() will actually draw).
  int countNotesInVisibleRange() const;
  const char *lastViewStateSyncSource = "none";
  // Batch 4 (diagnosis candidate C): true while updateScrollBars()
  // programs the scrollbar ranges. JUCE can answer such a call by
  // synchronously invoking scrollBarMoved with its own clamped value;
  // while this is set, scrollBarMoved must not write that value back
  // into the view state (the guarded setters own it).
  bool syncingScrollBars = false;
  bool nudgeSelectedNotesBySemitones(int semitoneDelta);
  // Absolute snap: moves each selected segment onto the next semitone (or
  // scale tone) in the given direction.
  bool nudgeSelectedNotesToNextPitch(int direction);
  // Shifts the selection by cents, ignoring snapping (Shift+Up/Down).
  bool nudgeSelectedNotesByCents(int cents);
  // Moves the selection to the previous/next segment (Left/Right).
  bool selectAdjacentSegment(bool next);
  // Selects the clicked segment and every later one with the same pitch.
  void selectFollowingSamePitch(Note &note);
  // Glue / split smart controls. Returns true when the click was consumed.
  bool handleSmartControlClick(float worldX, float worldY,
                               const juce::ModifierKeys &mods);
  // Moves each target note by the semitone count the callback returns (no
  // value or zero leaves the note alone) as one undoable step.
  bool shiftNotesBySemitones(
      const std::vector<Note *> &targets,
      const std::function<std::optional<float>(const Note &)> &shiftForNote);
  void reapplyBasePitchForNote(
      Note *note); // Recalculate F0 from base pitch + delta after undo/redo

  Project *project = nullptr;
  // Batch 3's one-time initial fit armed on these; batch 4 fix
  // (0.4.2) abolished the fit, so they are vestigial - only
  // suppressInitialFit() still writes initialFitDone, and nothing
  // reads either field.
  Project *initialFitProject = nullptr;
  bool initialFitDone = true;
  PitchUndoManager *undoManager = nullptr;
  // VariAudio look and smart controls (see NoteRenderer::setSegmentStyle).
  bool segmentStyle = true;
  bool showAllSmartControls = false; // VariAudio default: frequent controls only
  // Inspector slider gesture in progress.
  bool inspectorEditActive = false;
  InspectorParam inspectorEditParam = InspectorParam::CorrectPitch;
  std::vector<Note *> inspectorEditNotes;
  std::vector<TransformParams> inspectorEditOldParams;
  std::vector<float> inspectorEditSourceMidi;
  float correctionTargetFor(float sourceMidi) const;
  bool absoluteDragSnap = true; // Pitch Snap Mode Absolute by default
  // The first click of the current (double-)click landed on a segment. An
  // Option-click splits it, after which the double-click point may hit no
  // segment; it must still not count as an empty-space double-click.
  bool clickStartedOnSegment = false;

  // New modular components
  std::unique_ptr<CoordinateMapper> coordMapper;
  std::unique_ptr<PianoKeysRenderer> pianoKeysRenderer;
  std::unique_ptr<GridRenderer> gridRenderer;
  std::unique_ptr<TimelineRenderer> timelineRenderer;
  std::unique_ptr<WaveformBackgroundRenderer> waveformBackgroundRenderer;
  double liveTimelineEndSeconds = 0.0;
  double hostTimelineEndSeconds = 0.0;
  double liveRecordingSampleRate = 0.0;
  std::unique_ptr<NoteRenderer> noteRenderer;
  std::unique_ptr<PitchCurveRenderer> pitchCurveRenderer;
  std::unique_ptr<NoteRenderer> previewNoteRenderer;
  std::unique_ptr<PitchCurveRenderer> previewCurveRenderer;
  struct InactiveLayerKey
  {
    double scrollX = 0.0, scrollY = 0.0, displayOffset = 0.0;
    float pixelsPerSecond = 0.0f, pixelsPerSemitone = 0.0f;
    int width = 0, height = 0;
    const void *previews = nullptr;
    bool showDeltaPitch = false, showBasePitch = false;
    bool operator==(const InactiveLayerKey &o) const
    {
      return scrollX == o.scrollX && scrollY == o.scrollY &&
             displayOffset == o.displayOffset &&
             pixelsPerSecond == o.pixelsPerSecond &&
             pixelsPerSemitone == o.pixelsPerSemitone && width == o.width &&
             height == o.height && previews == o.previews &&
             showDeltaPitch == o.showDeltaPitch &&
             showBasePitch == o.showBasePitch;
    }
  };
  struct InactiveMacroPreview {
    struct Binding {
      Note* display;
      const Note* source;
      float originalMidi, originalDrift;
    };
    std::shared_ptr<Project> project;
    std::function<bool()> isValid;
    std::vector<Binding> bindings;
    std::unique_ptr<PitchCurveRenderer> renderer;
  };
  std::vector<InactiveMacroPreview> inactiveMacroPreviews;
  double lastInactiveMacroUpdate = 0.0;
  struct TrackGestureNote {
    Note* note;
    Project* owner;
    float midi, finalMidi;
    // Correct Pitch reference before and after the drag.
    float source, finalSource;
  };
  bool trackGestureActive = false, trackBoxSelecting = false;
  juce::Point<float> trackGestureStart, trackGestureEnd;
  std::vector<TrackPitchMacroTarget> trackGestureTargets;
  // Track targets fetched once per mouseDown (fetching requests analysis and
  // sets a status message), shared by the empty-canvas test and
  // beginTrackGesture.
  std::optional<std::vector<TrackPitchMacroTarget>> mouseDownTrackTargets;
  std::vector<TrackGestureNote> trackGestureNotes;
  std::vector<const Note*> trackBoxInitialSelection;
  std::vector<juce::Rectangle<float>> trackNoteBounds(const Note&, const Project&) const;
  void syncTrackPreviewSelection();
  InactiveLayerKey inactiveLayerKey;
  juce::Image inactiveLayer;
  InactiveLayerKey pinnedLayerKey;
  juce::Image pinnedLayer;
  std::unique_ptr<ScrollZoomController> scrollZoomController;
  std::unique_ptr<PitchEditor> pitchEditor;
  std::unique_ptr<BoxSelector> boxSelector;
  std::unique_ptr<NoteSplitter> noteSplitter;
  std::unique_ptr<PitchToolHandles> pitchToolHandles;
  std::unique_ptr<PitchToolController> pitchToolController;

  std::unique_ptr<PianoRollInteractionContext> interactionContext;

  PianoRollViewState viewState;
  int &hoveredPitchToolHandle = viewState.hoveredPitchToolHandle;
  Note *hoveredNote = nullptr;
  Button previewButton;
  Button resetButton;
  int previewButtonWidth = 28;
  int previewButtonHeight = 28;
  int resetButtonWidth = 28;
  int resetButtonHeight = 28;
  bool previewPlaybackActive = false;
  int previewPlaybackStartFrame = 0;
  int previewPlaybackEndFrame = 0;
  double previewPlaybackCurrentTime = 0.0;

  float &pixelsPerSecond = viewState.pixelsPerSecond;
  float &pixelsPerSemitone = viewState.pixelsPerSemitone;

  double &cursorTime = viewState.cursorTime;
  bool playbackActive = false;
  double &scrollX = viewState.scrollX;
  double &scrollY = viewState.scrollY;

  // Batch 3.2: re-entrancy guard for recoverFromCorruptViewState()
  // (the recovery's fit re-enters updateScrollBars()).
  bool recoveringViewState = false;

  // Batch 3.2: throttling state for the resized() diagnostics line (at
  // most one line per second, and only when the view values changed).
  juce::int64 lastViewStateLogMs = 0;
  double lastLoggedScrollX = 0.0, lastLoggedScrollY = 0.0;
  double lastLoggedPixelsPerSecond = 0.0, lastLoggedPixelsPerSemitone = 0.0;

  // Edit mode
  EditMode &editMode = viewState.editMode;
  juce::MouseCursor splitMouseCursor;
  juce::MouseCursor mergeMouseCursor;

  // View settings
  bool &showDeltaPitch = viewState.showDeltaPitch;
  bool &showBasePitch = viewState.showBasePitch;
  bool &showSegmentsDebug = viewState.showSegmentsDebug;
  bool &showGameValuesDebug = viewState.showGameValuesDebug;
  bool &showNoteFramesDebug = viewState.showNoteFramesDebug;
  bool &showUvInterpolationDebug = viewState.showUvInterpolationDebug;
  bool &showActualF0Debug = viewState.showActualF0Debug;
  bool &showCleanedF0Debug = viewState.showCleanedF0Debug;
  bool &showVocoderF0Debug = viewState.showVocoderF0Debug;
  bool &snapToSemitoneDrag = viewState.snapToSemitoneDrag;
  DragSnapMode &dragSnapMode = viewState.dragSnapMode;
  int &pitchReferenceHz = viewState.pitchReferenceHz;
  TimelineDisplayMode &timelineDisplayMode = viewState.timelineDisplayMode;
  int &timelineBeatNumerator = viewState.timelineBeatNumerator;
  int &timelineBeatDenominator = viewState.timelineBeatDenominator;
  double &timelineTempoBpm = viewState.timelineTempoBpm;
  TimelineGridDivision &timelineGridDivision = viewState.timelineGridDivision;
  bool &timelineSnapCycle = viewState.timelineSnapCycle;
  bool &cycleEditEnabled = viewState.cycleEditEnabled;
  ScaleMode &selectedScaleMode = viewState.selectedScaleMode;
  int &selectedScaleRootNote = viewState.selectedScaleRootNote;
  std::optional<int> &previewScaleRootNote = viewState.previewScaleRootNote;
  std::optional<ScaleMode> &previewScaleMode = viewState.previewScaleMode;

  // Interaction handlers (state machine pattern)
  std::unique_ptr<LoopDragHandler> loopDragHandler_;
  std::unique_ptr<SelectHandler> selectHandler_;
  std::unique_ptr<SplitHandler> splitHandler_;
  std::unique_ptr<PitchDrawingHandler> pitchDrawingHandler_;
  std::unique_ptr<TimingHandler> timingHandler_;
  InteractionHandler *currentHandler_ = nullptr;


  // Scrollbars
  juce::ScrollBar horizontalScrollBar{false};
  juce::ScrollBar verticalScrollBar{true};
  bool showHorizontalScrollBar = true;

public:
  // VariAudio's Delete Segments (Backspace): removes the selected segments
  // from editing; their audio returns to the pristine original. Undoable.
  bool deleteSelectedSegments();
  void invalidateWaveformCache();
  void invalidateBasePitchCache();
  void beginMacroCurvePreview(const std::vector<Note*>& notes);
  void endMacroCurvePreview();
  std::function<std::vector<TrackPitchMacroTarget>()> getTrackEditTargets;
  bool beginTrackGesture(const juce::MouseEvent&);
  void updateTrackGesture(const juce::MouseEvent&);
  void finishTrackGesture();
  void beginInactiveMacroPreview(const std::vector<TrackPitchMacroTarget>& targets);

private:
  // Mouse drag throttling
  juce::int64 lastDragRepaintTime = 0;
  bool modifierPanDragActive = false;
  juce::Point<float> modifierPanLastPosition;
  bool pianoKeyAuditionMouseDown = false;
  // Batch 3: the tool borrowed by a modifier-held gesture (Ctrl+Alt =
  // drawing, Ctrl+Alt+Shift = stretch) in Select mode. Set on mouseDown,
  // owns the drag, cleared on mouseUp.
  InteractionHandler *modifierToolHandler_ = nullptr;
  // Batch 8.1: the spring-loaded pen is borrowed from Select mode
  // (set by MainComponent, which owns the spring state).
  bool springPenFromSelect_ = false;
  bool shiftCtrlSeekActive = false;
  MainViewRegionPreviewList regionPreviews;
  bool trackViewMode = false;
  double regionPreviewsEndSeconds = 0.0;
  // Set when a click only activated another region (its project was not
  // ready yet), so the rest of that gesture must not edit anything.
  bool swallowGestureUntilMouseUp = false;

  // Re-applies the hover-button tooltips after a language change; the menus
  // and handle labels are built on demand, so they need nothing here.
  void refreshLocalisedText();

  LocalisationWatcher languageWatcher{[this] { refreshLocalisedText(); }};

  JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PianoRollComponent)
};
