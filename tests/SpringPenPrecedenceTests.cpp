// Kinu Tune - Copyright (C) 2026 Keinoaza
// Part of Kinu Tune, a modified version of PitchNet. Licensed under the GNU
// Affero General Public License, version 3. See LICENSE and MODIFICATIONS.md.

#include "../Source/UI/PianoRollComponent.h"
#include "../Source/Undo/PitchUndoManager.h"
#include "TestAssert.h"
#include <iostream>

// Batch 8.1 precedence fix (user-decided, 2026-12-06): the segment
// split is plain Alt only, and Shift+Alt is the spring-loaded pen
// everywhere - including on a segment.
//
// As shipped, the spring pen had a Select-mode carve-out: a
// Shift+Alt press landing on a note or the pitch-tool handles was
// handed to SelectHandler, whose Alt+click split (which did not
// exclude Shift) then split the segment instead of drawing. The fix
// removes the carve-out (all presses go to the mode handler, which
// is the pen while the spring is engaged) and makes the split
// itself require plain Alt (Alt with neither Shift, Ctrl nor
// Command) in SelectHandler.
//
// These tests pin the gesture-level contract through a real
// PianoRollComponent, in the style of VariAudioInspectorTests:
//  - plain Alt+click on a segment still splits it;
//  - Shift+Alt+click on a segment does not split (Select mode: the
//    press reaches SelectHandler, e.g. when the keys land together
//    with the press before the spring poll can engage);
//  - Ctrl+Alt+click on a segment does not split (the Batch 3 draw
//    borrow claims the gesture before SelectHandler);
//  - with the roll in PitchDrawing mode - the state MainComponent
//    puts it in while the spring is engaged - a Shift+Alt stroke
//    that starts ON a segment draws (an undoable stroke is
//    committed) and does not split.
//
// The SpringLoadedPenTool state machine itself is unchanged by the
// fix and stays pinned by SpringLoadedPenTests.
namespace
{
void prepareAudio(Project& project, int frames = 600)
{
    auto& audio = project.getAudioData();
    audio.sampleRate = SAMPLE_RATE;
    audio.f0.assign(static_cast<size_t>(frames), 261.6f);
    audio.basePitch.assign(static_cast<size_t>(frames), 60.0f);
    audio.deltaPitch.assign(static_cast<size_t>(frames), 0.0f);
}

Note makeNote(int start, int end, float midi)
{
    Note note(start, end, midi);
    note.setSrcStartFrame(start);
    note.setSrcEndFrame(end);
    note.setOriginalMidiNote(midi);
    note.setDeltaPitch(std::vector<float>(static_cast<size_t>(end - start), 0.0f));
    return note;
}

struct Fixture
{
    Project project;
    PianoRollComponent roll;
    PitchUndoManager history;
    Fixture()
    {
        prepareAudio(project);
        project.addNote(makeNote(0, 100, 60.3f));
        project.addNote(makeNote(100, 200, 61.8f));
        project.addNote(makeNote(250, 300, 64.0f));
        roll.setSize(900, 420);
        roll.setProject(&project);
        roll.setUndoManager(&history);
        roll.resized();
        roll.fitPitchRangeToView(56.0f, 68.0f);
    }
    float xAt(int frame) const
    {
        return PianoRollComponent::pianoKeysWidth +
               static_cast<float>(framesToSeconds(frame)) * roll.getPixelsPerSecond() -
               static_cast<float>(roll.getScrollX());
    }
    float yAt(float midi) const
    {
        return PianoRollComponent::headerHeight +
               (MAX_MIDI_NOTE - midi) * roll.getPixelsPerSemitone() +
               roll.getPixelsPerSemitone() * 0.5f -
               static_cast<float>(roll.getScrollY());
    }
};
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;

    auto source = juce::Desktop::getInstance().getMainMouseSource();
    const auto event = [&source](juce::Component& c, juce::Point<float> at,
                                 juce::ModifierKeys mods, int clicks)
    {
        return juce::MouseEvent(source, at, mods, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, &c, &c,
                                juce::Time::getCurrentTime(), at,
                                juce::Time::getCurrentTime(), clicks, false);
    };

    const auto left = juce::ModifierKeys::leftButtonModifier;
    const auto altClick = juce::ModifierKeys(juce::ModifierKeys::altModifier | left);
    const auto shiftAltClick = juce::ModifierKeys(juce::ModifierKeys::shiftModifier |
                                                  juce::ModifierKeys::altModifier | left);
    const auto ctrlAltClick = juce::ModifierKeys(juce::ModifierKeys::ctrlModifier |
                                                 juce::ModifierKeys::altModifier | left);

    // --- Plain Alt+click on a segment still splits it -------------------
    {
        Fixture f;
        const juce::Point<float> onNote(f.xAt(50), f.yAt(60.3f));
        f.roll.mouseDown(event(f.roll, onNote, altClick, 1));
        f.roll.mouseUp(event(f.roll, onNote, altClick, 1));
        CHECK(f.project.getNotes().size() == 4);
    }

    // --- Shift+Alt+click on a segment does not split (Select mode) ------
    {
        Fixture f;
        const juce::Point<float> onNote(f.xAt(50), f.yAt(60.3f));
        f.roll.mouseDown(event(f.roll, onNote, shiftAltClick, 1));
        f.roll.mouseUp(event(f.roll, onNote, shiftAltClick, 1));
        CHECK(f.project.getNotes().size() == 3);
    }

    // --- Ctrl+Alt+click on a segment does not split (Select mode) -------
    {
        Fixture f;
        const juce::Point<float> onNote(f.xAt(50), f.yAt(60.3f));
        f.roll.mouseDown(event(f.roll, onNote, ctrlAltClick, 1));
        f.roll.mouseUp(event(f.roll, onNote, ctrlAltClick, 1));
        CHECK(f.project.getNotes().size() == 3);
    }

    // --- Spring engaged: a Shift+Alt stroke starting ON a segment draws -
    // MainComponent switches the roll to PitchDrawing while Shift+Alt
    // is held; that is the state reproduced here. Before the fix, the
    // carve-out handed this press to SelectHandler and it split.
    {
        Fixture f;
        f.roll.setEditMode(EditMode::PitchDrawing);
        const juce::Point<float> start(f.xAt(40), f.yAt(60.3f));
        const juce::Point<float> end(f.xAt(70),
                                     f.yAt(60.3f) - f.roll.getPixelsPerSemitone());
        f.roll.mouseDown(event(f.roll, start, shiftAltClick, 1));
        f.roll.mouseDrag(event(f.roll, end, shiftAltClick, 1));
        f.roll.mouseUp(event(f.roll, end, shiftAltClick, 1));
        CHECK(f.project.getNotes().size() == 3); // no split
        CHECK(f.history.canUndo());              // the pen committed a stroke
    }

    // --- A draw-tool CLICK (no drag) commits like a drag ----------------
    // 1.0.0 audit fix (c)-4: mouseDown already writes the clicked point
    // into the project (and re-centres the note), but the commit was
    // gated on dragMoved, so a click left a pitch write with no undo
    // entry, absorbed into the next stroke's session. A click now
    // commits on release, exactly like a dragged stroke.
    {
        Fixture f;
        f.roll.setEditMode(EditMode::PitchDrawing);
        // One semitone above the first segment's centre, at frame 50.
        const juce::Point<float> onNote(f.xAt(50), f.yAt(61.3f));
        f.roll.mouseDown(event(f.roll, onNote, left, 1));
        f.roll.mouseUp(event(f.roll, onNote, left, 1));
        CHECK(f.history.canUndo()); // the click became an undoable action
        CHECK(!f.project.getNotes()[0].isNeutralForOriginalWaveform());
        f.history.undo();
        CHECK(f.project.getNotes()[0].isNeutralForOriginalWaveform());
        CHECK(f.history.canRedo());
    }

    std::cout << "Spring pen precedence tests passed\n";
    return 0;
}
