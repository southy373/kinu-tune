#include "../Source/Models/Project.h"
#include "../Source/Models/ProjectSerializer.h"
#include "../Source/Undo/LengthPercentAction.h"
#include "../Source/Undo/SegmentBoundaryAction.h"
#include "../Source/Undo/TimingAction.h"
#include "TestAssert.h"

#include <cmath>
#include <iostream>
#include <vector>

namespace
{

bool nearF(float a, float b, float tolerance = 1.0e-3f)
{
    return std::abs(a - b) <= tolerance;
}

// A self-consistent small project: three segments (0-100, 100-200,
// 250-300) over a 600-frame analysis, like a real analysed project.
void fillProject(Project &project)
{
    auto &audio = project.getAudioData();
    audio.sampleRate = 44100;
    audio.melSpectrogram.assign(600, std::vector<float>(1, 0.0f));
    audio.f0.assign(600, 261.6f);
    audio.basePitch.assign(600, 60.0f);
    audio.deltaPitch.assign(600, 0.0f);
    audio.voicedMask.assign(600, true);

    const int spans[3][2] = {{0, 100}, {100, 200}, {250, 300}};
    const float midis[3] = {60.3f, 61.8f, 64.0f};
    for (int i = 0; i < 3; ++i)
    {
        Note note(spans[i][0], spans[i][1], midis[i]);
        note.setSrcStartFrame(spans[i][0]);
        note.setSrcEndFrame(spans[i][1]);
        note.setOriginalMidiNote(midis[i]);
        note.setDeltaPitch(
            std::vector<float>(static_cast<size_t>(spans[i][1] - spans[i][0]),
                               0.0f));
        note.setOriginalDeltaPitch(note.getDeltaPitch());
        project.addNote(note);
    }
}

std::vector<NoteTimingState> captureStates(Project &project)
{
    std::vector<NoteTimingState> states;
    for (auto &note : project.getNotes())
        states.push_back(NoteTimingState::capture(note));
    return states;
}

} // namespace

int main()
{
    // Defaults and clamping.
    {
        Project project;
        fillProject(project);
        CHECK(nearF(project.getPitchPercent(), 100.0f));
        CHECK(nearF(project.getLengthPercent(), 100.0f));
        CHECK(nearF(project.getFormantShift(), 0.0f));

        project.setPitchPercent(500.0f);
        CHECK(nearF(project.getPitchPercent(), 200.0f));
        project.setPitchPercent(10.0f);
        CHECK(nearF(project.getPitchPercent(), 50.0f));
        project.setLengthPercent(0.0f);
        CHECK(nearF(project.getLengthPercent(), 50.0f));
    }

    // Persistence: pitch %, length % and the global formant all survive
    // JSON and binary-archive round trips.
    {
        Project project;
        fillProject(project);
        project.setPitchPercent(125.0f);
        project.setLengthPercent(80.0f);
        project.setFormantShift(3.5f);

        Project jsonRestored;
        CHECK(ProjectSerializer::fromJson(
            jsonRestored, ProjectSerializer::toJson(project)));
        CHECK(nearF(jsonRestored.getPitchPercent(), 125.0f));
        CHECK(nearF(jsonRestored.getLengthPercent(), 80.0f));
        CHECK(nearF(jsonRestored.getFormantShift(), 3.5f));

        for (auto mode :
             {ProjectSerializer::BinaryArchiveMode::selfContained,
              ProjectSerializer::BinaryArchiveMode::hostBackedARA})
        {
            juce::MemoryBlock archive;
            CHECK(ProjectSerializer::toBinaryArchive(project, archive, mode));
            Project restored;
            CHECK(ProjectSerializer::fromBinaryArchive(
                restored, archive.getData(), archive.getSize()));
            CHECK(nearF(restored.getPitchPercent(), 125.0f));
            CHECK(nearF(restored.getLengthPercent(), 80.0f));
            CHECK(nearF(restored.getFormantShift(), 3.5f));
        }
    }

    // Length % scales output frames from a stable base: 150% then back
    // to 100% restores the original frames exactly.
    {
        Project project;
        fillProject(project);
        project.scaleNotesForLengthPercent(150.0f);
        CHECK(nearF(project.getLengthPercent(), 150.0f));
        CHECK(project.getNotes()[0].getStartFrame() == 0);
        CHECK(project.getNotes()[0].getEndFrame() == 150);
        CHECK(project.getNotes()[1].getStartFrame() == 150);
        CHECK(project.getNotes()[1].getEndFrame() == 300);
        CHECK(project.getNotes()[2].getStartFrame() == 375);
        CHECK(project.getNotes()[2].getEndFrame() == 450);
        // Source frames are not part of the scale (time-stretch semantics).
        CHECK(project.getNotes()[1].getSrcStartFrame() == 100);
        CHECK(project.getNotes()[1].getSrcEndFrame() == 200);

        project.scaleNotesForLengthPercent(100.0f);
        CHECK(project.getNotes()[0].getEndFrame() == 100);
        CHECK(project.getNotes()[1].getStartFrame() == 100);
        CHECK(project.getNotes()[1].getEndFrame() == 200);
        CHECK(project.getNotes()[2].getStartFrame() == 250);
        CHECK(project.getNotes()[2].getEndFrame() == 300);

        project.scaleNotesForLengthPercent(50.0f);
        CHECK(project.getNotes()[1].getStartFrame() == 50);
        CHECK(project.getNotes()[1].getEndFrame() == 100);
        CHECK(project.getNotes()[2].getStartFrame() == 125);
        project.scaleNotesForLengthPercent(100.0f);
        CHECK(project.getNotes()[2].getStartFrame() == 250);
    }

    // The undo action restores frames and percent together.
    {
        Project project;
        fillProject(project);
        const auto before = captureStates(project);
        project.scaleNotesForLengthPercent(150.0f);
        const auto after = captureStates(project);
        LengthPercentAction action(project, before, after, 100.0f, 150.0f);
        action.undo();
        CHECK(nearF(project.getLengthPercent(), 100.0f));
        CHECK(project.getNotes()[1].getStartFrame() == 100);
        CHECK(project.getNotes()[2].getEndFrame() == 300);
        action.redo();
        CHECK(nearF(project.getLengthPercent(), 150.0f));
        CHECK(project.getNotes()[1].getStartFrame() == 150);
        CHECK(project.getNotes()[2].getEndFrame() == 450);
    }

    // A timing edit at a non-100 percent invalidates the base; the next
    // scale re-derives it from the current frames at the current percent
    // (the documented sub-frame drift case): note 1 was moved to start
    // at 160 while at 150%, so its 100% base becomes round(160 / 1.5).
    {
        Project project;
        fillProject(project);
        project.scaleNotesForLengthPercent(150.0f);
        auto moved = captureStates(project);
        moved[1].startFrame = 160;
        applyNoteTimingStates(project, moved);
        project.scaleNotesForLengthPercent(100.0f);
        CHECK(nearF(project.getLengthPercent(), 100.0f));
        CHECK(project.getNotes()[1].getStartFrame() == 107);
        CHECK(project.getNotes()[1].getEndFrame() == 200);
        CHECK(project.getNotes()[2].getStartFrame() == 250);
    }

    // Pitch % is a render-time ratio only: it never moves notes.
    {
        Project project;
        fillProject(project);
        project.setPitchPercent(150.0f);
        CHECK(project.getNotes()[1].getStartFrame() == 100);
        CHECK(project.getNotes()[1].getEndFrame() == 200);
    }

    // Batch 3: length % is anchored at the first segment's start, so a
    // project whose audio does not begin at frame 0 keeps its first
    // segment in place and only the tail stretches.
    {
        Project project;
        auto &audio = project.getAudioData();
        audio.sampleRate = 44100;
        audio.melSpectrogram.assign(600, std::vector<float>(1, 0.0f));
        audio.f0.assign(600, 261.6f);
        audio.basePitch.assign(600, 60.0f);
        audio.deltaPitch.assign(600, 0.0f);
        audio.voicedMask.assign(600, true);
        const int spans[2][2] = {{100, 200}, {250, 300}};
        for (int i = 0; i < 2; ++i)
        {
            Note note(spans[i][0], spans[i][1], 60.0f + 2.0f * i);
            note.setSrcStartFrame(spans[i][0]);
            note.setSrcEndFrame(spans[i][1]);
            note.setOriginalMidiNote(60.0f + 2.0f * i);
            note.setDeltaPitch(std::vector<float>(
                static_cast<size_t>(spans[i][1] - spans[i][0]), 0.0f));
            note.setOriginalDeltaPitch(note.getDeltaPitch());
            project.addNote(note);
        }

        project.scaleNotesForLengthPercent(200.0f);
        CHECK(project.getNotes()[0].getStartFrame() == 100); // anchor
        CHECK(project.getNotes()[0].getEndFrame() == 300);
        CHECK(project.getNotes()[1].getStartFrame() == 400);
        CHECK(project.getNotes()[1].getEndFrame() == 500);
        // The output grid scales around the same anchor.
        CHECK(project.getOutputFrameCount() == 1100);

        project.scaleNotesForLengthPercent(100.0f);
        CHECK(project.getNotes()[0].getStartFrame() == 100);
        CHECK(project.getNotes()[1].getStartFrame() == 250);
        CHECK(project.getOutputFrameCount() == 600);

        project.scaleNotesForLengthPercent(50.0f);
        CHECK(project.getNotes()[0].getStartFrame() == 100);
        CHECK(project.getNotes()[0].getEndFrame() == 150);
        CHECK(project.getNotes()[1].getStartFrame() == 175);
        CHECK(project.getOutputFrameCount() == 350);
    }

    // Batch 3: the output frame count tracks the length % (the render
    // grid the synthesizer sizes to).
    {
        Project project;
        fillProject(project);
        CHECK(project.getOutputFrameCount() == 600);
        project.scaleNotesForLengthPercent(150.0f);
        CHECK(project.getOutputFrameCount() == 900);
        project.scaleNotesForLengthPercent(200.0f);
        CHECK(project.getOutputFrameCount() == 1200);
        project.scaleNotesForLengthPercent(50.0f);
        CHECK(project.getOutputFrameCount() == 300);
    }

    // Batch 3: adjusted F0 past the analysis grid is composed from the
    // covering note instead of being clamped away (the 200% tail used
    // to come back empty/silent).
    {
        Project project;
        auto &audio = project.getAudioData();
        audio.sampleRate = 44100;
        audio.melSpectrogram.assign(600, std::vector<float>(1, 0.0f));
        audio.f0.assign(600, 261.6f);
        audio.basePitch.assign(600, 60.0f);
        audio.deltaPitch.assign(600, 0.0f);
        audio.voicedMask.assign(600, true);
        const int spans[3][2] = {{0, 100}, {100, 200}, {250, 600}};
        const float midis[3] = {60.3f, 61.8f, 64.0f};
        for (int i = 0; i < 3; ++i)
        {
            Note note(spans[i][0], spans[i][1], midis[i]);
            note.setSrcStartFrame(spans[i][0]);
            note.setSrcEndFrame(spans[i][1]);
            note.setOriginalMidiNote(midis[i]);
            note.setDeltaPitch(std::vector<float>(
                static_cast<size_t>(spans[i][1] - spans[i][0]), 0.0f));
            note.setOriginalDeltaPitch(note.getDeltaPitch());
            project.addNote(note);
        }

        project.scaleNotesForLengthPercent(200.0f);
        const auto f0 = project.getAdjustedF0ForRange(590, 700);
        CHECK(f0.size() == 110);
        // Inside the dense grid the curve is the analysis curve...
        CHECK(f0[0] > 0.0f);
        // ...and past it the covering note (midi 64) keeps sounding.
        CHECK(nearF(f0[50], 329.63f, 1.0f));
        CHECK(nearF(f0[109], 329.63f, 1.0f));
    }

    // 1.0.0 audit fix (c)-2: a segment-boundary undo/redo clamps its
    // F0 dirty range to the OUTPUT frame count, like
    // scaleNotesForLengthPercent itself. With the analysis count, a
    // boundary move in the stretched tail (length % > 100) left the
    // tail's F0 clean, so it kept its stale render.
    {
        Project project;
        fillProject(project);
        project.scaleNotesForLengthPercent(200.0f);
        CHECK(project.getOutputFrameCount() == 1200);
        project.clearAllDirty();
        CHECK(!project.hasF0DirtyRange());

        auto &note = project.getNotes()[2];
        const auto before = NoteBoundaryState::capture(note);
        auto after = before;
        after.endFrame = before.endFrame + 60;
        after.srcEndFrame = before.srcEndFrame + 30;
        SegmentBoundaryAction action(project, {before}, {after});

        action.redo();
        CHECK(project.hasF0DirtyRange());
        auto range = project.getF0DirtyRange();
        // The moved edge sits past the 600 analysis frames; the dirty
        // end (edge + 24 pad) must follow it there instead of stopping
        // at 600, and must stay inside the output grid.
        CHECK(range.second > 600);
        CHECK(range.second <= project.getOutputFrameCount());

        action.undo();
        CHECK(project.hasF0DirtyRange());
        range = project.getF0DirtyRange();
        CHECK(range.second > 600);
        CHECK(range.second <= project.getOutputFrameCount());
    }

    // 1.0.0 audit fix (c)-3: past the dense grid, a DELETED segment
    // must not supply the extrapolated F0. The cursor skips it like
    // the rest of Project does (isRestOrDeleted), so frames only it
    // covered stay silent; a live note past it still sounds.
    {
        Project project;
        auto &audio = project.getAudioData();
        audio.sampleRate = 44100;
        audio.melSpectrogram.assign(600, std::vector<float>(1, 0.0f));
        audio.f0.assign(600, 261.6f);
        audio.basePitch.assign(600, 60.0f);
        audio.deltaPitch.assign(600, 0.0f);
        audio.voicedMask.assign(600, true);
        const int spans[4][2] = {{0, 100}, {100, 200}, {250, 400}, {400, 600}};
        const float midis[4] = {60.3f, 61.8f, 64.0f, 67.0f};
        for (int i = 0; i < 4; ++i)
        {
            Note note(spans[i][0], spans[i][1], midis[i]);
            note.setSrcStartFrame(spans[i][0]);
            note.setSrcEndFrame(spans[i][1]);
            note.setOriginalMidiNote(midis[i]);
            note.setDeltaPitch(
                std::vector<float>(static_cast<size_t>(spans[i][1] - spans[i][0]),
                                   0.0f));
            note.setOriginalDeltaPitch(note.getDeltaPitch());
            project.addNote(note);
        }

        project.scaleNotesForLengthPercent(200.0f);
        // Spans are now 0-200, 200-400, 500-800, 800-1200.
        project.getNotes()[2].setDeleted(true);

        const auto f0 = project.getAdjustedF0ForRange(590, 900);
        CHECK(f0.size() == 310);
        // Frame 595 is still inside the dense grid: analysis curve.
        CHECK(f0[5] > 0.0f);
        // Frame 640 is past the grid and covered only by the deleted
        // segment (midi 64): it must stay silent, not sound at 329.6.
        CHECK(f0[50] == 0.0f);
        // Frame 810 is covered by the live midi-67 segment.
        CHECK(nearF(f0[220], 392.0f, 1.0f));
    }

    std::cout << "Global percent tests passed\n";
    return 0;
}
