#include "../Source/Utils/UI/EditorSizePolicy.h"
#include "TestAssert.h"

#include <iostream>

// Batch 8.1: the pure size-adoption decisions behind the ARA editor
// window fix - the 960x600 minimum gate (also for the in-memory
// lastEditorSize, which Batch 5.1 left ungated), the restore decision
// (a bind with no saved size now asserts the default instead of doing
// nothing), and the one-shot latch for the post-attach re-assertion.
int main() {
  using namespace EditorSizePolicy;
  const WindowSizing::Constraints constraints; // 960x600 minimum

  // --- passesMinimumGate ---
  CHECK(!passesMinimumGate(0, 0, constraints));
  CHECK(!passesMinimumGate(-1, 840, constraints));
  // The host-imposed frame from the 0.7.0 log: below the gate on width.
  CHECK(!passesMinimumGate(710, 690, constraints));
  CHECK(!passesMinimumGate(959, 600, constraints));
  CHECK(!passesMinimumGate(960, 599, constraints));
  CHECK(passesMinimumGate(960, 600, constraints));
  CHECK(passesMinimumGate(1280, 840, constraints));
  CHECK(passesMinimumGate(1040, 705, constraints));

  // --- decideRestoreSizeAction ---
  // No saved size (fresh project): the default is asserted - this is
  // the Batch 8.1 behaviour change; before, the restore returned
  // without acting and the host-imposed frame stood.
  CHECK(decideRestoreSizeAction(false, 0, 0, constraints) ==
        RestoreSizeAction::AssertDefault);
  CHECK(decideRestoreSizeAction(false, -5, 0, constraints) ==
        RestoreSizeAction::AssertDefault);
  // A saved size below the gate falls back to the default (Batch 5.1
  // policy, unchanged).
  CHECK(decideRestoreSizeAction(false, 710, 690, constraints) ==
        RestoreSizeAction::AssertDefault);
  CHECK(decideRestoreSizeAction(false, 1200, 599, constraints) ==
        RestoreSizeAction::AssertDefault);
  // A saved size at/above the gate is asserted as saved.
  CHECK(decideRestoreSizeAction(false, 960, 600, constraints) ==
        RestoreSizeAction::AssertSaved);
  CHECK(decideRestoreSizeAction(false, 1280, 840, constraints) ==
        RestoreSizeAction::AssertSaved);
  // Once per bind: after the first assertion, later restores for the
  // same project do nothing, whatever is saved.
  CHECK(decideRestoreSizeAction(true, 1280, 840, constraints) ==
        RestoreSizeAction::None);
  CHECK(decideRestoreSizeAction(true, 0, 0, constraints) ==
        RestoreSizeAction::None);

  // --- OneShotAssertion ---
  OneShotAssertion oneShot;
  CHECK(!oneShot.hasClaimed());
  CHECK(oneShot.tryClaim());
  CHECK(oneShot.hasClaimed());
  CHECK(!oneShot.tryClaim());
  CHECK(!oneShot.tryClaim());

  std::cout << "EditorSizePolicyTests: all checks passed\n";
  return 0;
}
