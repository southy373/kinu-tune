#pragma once

#include "WindowSizing.h"

// Batch 8.1 (ARA window-size follow-up): the pure decisions behind the
// editor's size adoption and re-assertion, split out of PluginEditor
// and MainComponent so they can be unit-tested headlessly. The
// investigation (ara-window-size-investigation.md) found the chain
// that kept the ARA editor small in Nuendo: the host ignores the
// creation-time size request and imposes its own frame, and the
// plug-in then memorised that frame (lastEditorSize with no minimum
// gate, and a restore path that did nothing when no size was saved)
// and re-asserted it on later opens.
namespace EditorSizePolicy {

// A stored size (the per-processor lastEditorSize, or a project's
// saved uiWidth/uiHeight) is adopted only when BOTH dimensions meet
// the WindowSizing minimum - the gate Batch 5.1 applied to project
// sizes. Below-gate values are typically frames the host imposed
// (Nuendo opened the 0.7.0 ARA editor at 710x690 against a declared
// 960 minimum); adopting one would make the plug-in itself keep the
// small size alive.
inline bool passesMinimumGate(int width, int height,
                              const WindowSizing::Constraints &constraints) {
  return width >= constraints.minWidth && height >= constraints.minHeight;
}

enum class RestoreSizeAction {
  None,          // already asserted for this bind - leave the frame alone
  AssertSaved,   // assert the project's saved size (it passes the gate)
  AssertDefault, // no usable saved size - assert the default size instead
};

// What restoreProjectPresentation should do about the frame for one
// project bind. Batch 8.1 changes the no-saved-size case from "nothing"
// (the frame the host imposed at creation simply stood) to
// AssertDefault; a saved size below the gate already fell back to the
// default under Batch 5.1 and still does.
inline RestoreSizeAction decideRestoreSizeAction(
    bool alreadyAsserted, int savedWidth, int savedHeight,
    const WindowSizing::Constraints &constraints) {
  if (alreadyAsserted)
    return RestoreSizeAction::None;
  if (passesMinimumGate(savedWidth, savedHeight, constraints))
    return RestoreSizeAction::AssertSaved;
  return RestoreSizeAction::AssertDefault;
}

// One-shot latch: claims exactly once per instance. Used for the
// editor's post-attach default-size re-assertion - the creation-time
// request is the one Nuendo ignores, so once the editor has been
// shown the plug-in asks one more time, and never again.
class OneShotAssertion {
public:
  bool tryClaim() {
    if (claimed)
      return false;
    claimed = true;
    return true;
  }
  bool hasClaimed() const { return claimed; }

private:
  bool claimed = false;
};

} // namespace EditorSizePolicy
