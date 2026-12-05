// Kinu Tune - Copyright (C) 2026 Keinoaza
// Part of Kinu Tune, a modified version of PitchNet. Licensed under the GNU
// Affero General Public License, version 3. See LICENSE and MODIFICATIONS.md.
//
// The rendering engine setting in the plug-in.
//
// The plug-in keeps several EditorControllers and binds the editor to one of
// them. Switching the engine in the editor used to reach that one controller
// only; the controllers that actually render the region on the canvas kept the
// default engine. Now they all share one SynthesisEnginePreference, and a
// switch re-renders the notes that carry edits (Project::markEditedNotesDirty),
// since the audio on hand was made by the previous engine.
//
// Since batch 8 there is exactly one engine (PC-NSF-HiFiGAN), so the sharing
// tests below can no longer watch a value change hands; they pin the plumbing
// itself - a write through one controller is the shared store's value and
// every other shared controller reads it back, including one created later -
// and that a legacy saved value ("SiFiGAN") arrives at the shared store
// already migrated to the one engine.

#include "../Source/Audio/EditorController.h"
#include "../Source/Models/Project.h"
#include "../Source/Utils/OnnxRuntime.h"
#include "TestAssert.h"

#include <iostream>
#include <memory>

namespace {

void controllersSharingAPreferenceSeeTheSameEngine() {
  auto shared = std::make_shared<SynthesisEnginePreference>();
  shared->value.store(SynthesisEngineType::Vocoder);

  EditorController boundToEditor(false);
  EditorController rendersTheCanvas(false);
  boundToEditor.shareSynthesisEngine(shared);
  rendersTheCanvas.shareSynthesisEngine(shared);
  CHECK(boundToEditor.getSynthesisEngineType() == SynthesisEngineType::Vocoder);
  CHECK(rendersTheCanvas.getSynthesisEngineType() == SynthesisEngineType::Vocoder);

  // The editor writes through its bound controller; the write lands in
  // the shared store and the renderer reads the same value back.
  boundToEditor.setSynthesisEngineType(SynthesisEngineType::Vocoder);
  CHECK(shared->value.load() == SynthesisEngineType::Vocoder);
  CHECK(rendersTheCanvas.getSynthesisEngineType() == SynthesisEngineType::Vocoder);

  // A controller created later (a modification rendered in the
  // background) reads the shared store once it shares it, not a private
  // default of its own.
  EditorController createdLater(false);
  createdLater.shareSynthesisEngine(shared);
  CHECK(createdLater.getSynthesisEngineType() == shared->value.load());

  // A write from the renderer's side is equally visible to the editor's
  // controller: there is one store, not one setting per controller.
  rendersTheCanvas.setSynthesisEngineType(
      stringToSynthesisEngineType("SiFiGAN")); // migrates to Vocoder
  CHECK(shared->value.load() == SynthesisEngineType::Vocoder);
  CHECK(boundToEditor.getSynthesisEngineType() == SynthesisEngineType::Vocoder);
  CHECK(createdLater.getSynthesisEngineType() == SynthesisEngineType::Vocoder);
}

void unsharedControllersKeepTheirOwnSetting() {
  // The standalone app owns its single controller; nothing is shared there.
  EditorController own(false);
  EditorController stranger(false);
  own.setSynthesisEngineType(stringToSynthesisEngineType("SiFiGAN"));
  stranger.setSynthesisEngineType(SynthesisEngineType::Vocoder);
  CHECK(own.getSynthesisEngineType() == SynthesisEngineType::Vocoder);
  CHECK(stranger.getSynthesisEngineType() == SynthesisEngineType::Vocoder);

  // Neither write touches a shared store elsewhere.
  auto shared = std::make_shared<SynthesisEnginePreference>();
  EditorController sharedOne(false);
  sharedOne.shareSynthesisEngine(shared);
  own.setSynthesisEngineType(SynthesisEngineType::Vocoder);
  CHECK(sharedOne.getSynthesisEngineType() == SynthesisEngineType::Vocoder);
  CHECK(shared->value.load() == SynthesisEngineType::Vocoder);
}

Project projectWithF0(int frames) {
  Project project;
  project.getAudioData().f0.assign(static_cast<size_t>(frames), 110.0f);
  return project;
}

void markEditedNotesDirtyMarksOnlyNotesWhoseEditsReachTheAudio() {
  auto project = projectWithF0(2000);

  Note untouched(100, 200, 60.0f);
  Note formantShifted(300, 400, 62.0f);
  formantShifted.setFormantShift(2.0f);
  Note offsetPitch(900, 1000, 64.0f);
  offsetPitch.setPitchOffset(0.5f);
  Note restWithEdits(1500, 1600, 60.0f);
  restWithEdits.setRest(true);
  restWithEdits.setFormantShift(3.0f);
  for (auto *note : {&untouched, &formantShifted, &offsetPitch, &restWithEdits})
    note->clearDirty();
  project.addNote(untouched);
  project.addNote(formantShifted);
  project.addNote(offsetPitch);
  project.addNote(restWithEdits);
  project.clearAllDirty();
  CHECK(!project.hasDirtyNotes());
  CHECK(!project.hasF0DirtyRange());

  CHECK(project.markEditedNotesDirty() == 2);

  const auto &notes = project.getNotes();
  CHECK(notes.size() == 4);
  CHECK(!notes[0].isDirty());
  CHECK(notes[1].isDirty());
  CHECK(notes[2].isDirty());
  CHECK(!notes[3].isDirty());

  // The F0 dirty range spans the edited notes with the same 60-frame padding
  // an edit of those notes would apply (Project::markNoteEditDirtyRange).
  CHECK(project.hasF0DirtyRange());
  const auto range = project.getF0DirtyRange();
  CHECK(range.first == 300 - 60);
  CHECK(range.second == 1000 + 60);
}

void markEditedNotesDirtyLeavesAnUneditedProjectAlone() {
  auto project = projectWithF0(2000);
  Note a(100, 200, 60.0f);
  Note b(300, 400, 62.0f);
  project.addNote(a);
  project.addNote(b);
  project.clearAllDirty();

  CHECK(project.markEditedNotesDirty() == 0);
  CHECK(!project.hasDirtyNotes());
  CHECK(!project.hasF0DirtyRange());
}

void projectWideEditsReachEveryNote() {
  auto project = projectWithF0(2000);
  Note a(100, 200, 60.0f);
  Note b(300, 400, 62.0f);
  Note rest(500, 600, 60.0f);
  rest.setRest(true);
  project.addNote(a);
  project.addNote(b);
  project.addNote(rest);
  project.clearAllDirty();
  project.setFormantShift(1.0f);

  CHECK(project.markEditedNotesDirty() == 2);
  const auto &notes = project.getNotes();
  CHECK(notes[0].isDirty());
  CHECK(notes[1].isDirty());
  CHECK(!notes[2].isDirty());
  const auto range = project.getF0DirtyRange();
  CHECK(range.first == 100 - 60);
  CHECK(range.second == 400 + 60);
}

void pitchPercentAloneIsAProjectWideEdit() {
  auto project = projectWithF0(2000);
  Note a(100, 200, 60.0f);
  Note b(300, 400, 62.0f);
  Note deleted(500, 600, 60.0f);
  deleted.setDeleted(true);
  project.addNote(a);
  project.addNote(b);
  project.addNote(deleted);
  project.clearAllDirty();

  // Back at exactly 100 there is no project-wide edit at all.
  CHECK(!project.hasProjectWideEdit());
  CHECK(project.markEditedNotesDirty() == 0);

  project.setPitchPercent(125.0f);
  CHECK(project.hasProjectWideEdit());
  CHECK(project.markEditedNotesDirty() == 2);
  const auto &notes = project.getNotes();
  CHECK(notes[0].isDirty());
  CHECK(notes[1].isDirty());
  CHECK(!notes[2].isDirty()); // deleted segments stay on the original
  const auto range = project.getF0DirtyRange();
  CHECK(range.first == 100 - 60);
  CHECK(range.second == 400 + 60);
}

} // namespace

int main() {
  // EditorController needs the JUCE runtime (message manager, fonts) like the
  // other tests that construct one (AuditionHandoffTests).
  juce::ScopedJuceInitialiser_GUI gui;
  // The detectors the controller owns need the ONNX Runtime API; the plug-in
  // loads it from its bundle, a test from the library it links.
  Ort::InitApi(OrtGetApiBase()->GetApi(ORT_API_VERSION));

  controllersSharingAPreferenceSeeTheSameEngine();
  unsharedControllersKeepTheirOwnSetting();
  markEditedNotesDirtyMarksOnlyNotesWhoseEditsReachTheAudio();
  markEditedNotesDirtyLeavesAnUneditedProjectAlone();
  projectWideEditsReachEveryNote();
  pitchPercentAloneIsAProjectWideEdit();
  std::cout << "SynthesisEngineShareTests passed" << std::endl;
  return 0;
}
