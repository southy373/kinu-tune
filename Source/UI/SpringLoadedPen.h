#pragma once

#include "PianoRoll/PianoRollViewState.h"

#include <optional>

// Batch 8.1: spring-loaded pen tool. While Shift+Alt is held, the pen
// (pitch drawing) tool is borrowed; releasing either key returns to
// the tool that was selected before. This class is the pure state
// machine: MainComponent polls the modifier state on its 60 Hz timer
// (so it tracks the keys during mouse movement over any part of the
// editor, not only on key events delivered to a focused component)
// and applies a returned mode through MainComponent::setEditMode,
// which is what drives the piano roll, the toolbar button states and
// the cursor - exactly as if the draw tool had been clicked.
//
// The combo itself (Shift+Alt with neither Ctrl nor Command, so the
// Batch 3 Ctrl+Alt draw borrow and Ctrl+Alt+Shift stretch borrow are
// untouched) is computed by the caller; this class only sees "held".
//
// Two guards keep the spring from fighting the user:
//  - No transition while a mouse button is down. Engaging mid-drag
//    would hijack gestures that use Shift/Alt live (e.g. drag snap
//    resolution), and reverting mid-stroke would orphan the drawing
//    handler's drag state; a due revert simply lands on the first
//    poll after the buttons come up.
//  - If the user picks a tool (toolbar / command) while the spring
//    is engaged, the spring ends there: the picked tool stands, the
//    release restores nothing, and the still-held combo does not
//    re-engage until it has been fully released and pressed again.
class SpringLoadedPenTool {
public:
  // Feed the current state; returns the mode to switch to when a
  // switch is due, or std::nullopt to leave the mode alone.
  // currentMode is the editor's current effective mode.
  std::optional<EditMode> update(bool comboHeld, bool anyMouseButtonDown,
                                 EditMode currentMode) {
    if (!comboHeld) {
      blockedUntilRelease = false;
      if (engaged && !anyMouseButtonDown) {
        engaged = false;
        return restoreMode;
      }
      return std::nullopt;
    }
    if (engaged || blockedUntilRelease || anyMouseButtonDown)
      return std::nullopt;
    if (currentMode == EditMode::PitchDrawing)
      return std::nullopt; // pen already selected: the combo is a no-op
    engaged = true;
    restoreMode = currentMode;
    return EditMode::PitchDrawing;
  }

  // The user picked a tool while the spring might be engaged (routed
  // through MainComponent::setEditMode for every non-spring change).
  // The picked mode is already in effect, so the spring just ends;
  // if the combo is still held it must not re-engage until released.
  void noteUserModeChange(bool comboHeld) {
    if (!engaged)
      return;
    engaged = false;
    if (comboHeld)
      blockedUntilRelease = true;
  }

  bool isEngaged() const { return engaged; }
  EditMode getRestoreMode() const { return restoreMode; }

private:
  bool engaged = false;
  bool blockedUntilRelease = false;
  EditMode restoreMode = EditMode::Select;
};
