#include "Project.h"
#include "../Utils/Constants.h"
#include "../Utils/PitchCurveProcessor.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
    constexpr float twoPi = 6.2831853071795864769f;

    int normalizeBeatNumerator(int numerator)
    {
        return juce::jlimit(1, 32, numerator);
    }

    int normalizeBeatDenominator(int denominator)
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

    TimelineGridDivision normalizeGridDivision(TimelineGridDivision division)
    {
        switch (division)
        {
        case TimelineGridDivision::Whole:
        case TimelineGridDivision::Half:
        case TimelineGridDivision::Quarter:
        case TimelineGridDivision::Eighth:
        case TimelineGridDivision::Sixteenth:
        case TimelineGridDivision::ThirtySecond:
            return division;
        default:
            return TimelineGridDivision::Quarter;
        }
    }
}

Project::Project()
    : macroParameters(std::make_shared<MacroParameters>())
{
}

void Project::addNote(Note note)
{
    // Timeline consumers (including note preview context) expect neighboring
    // notes to also be neighboring elements. A split creates its tail after
    // all existing notes, so appending it would break that invariant.
    const int startFrame = note.getStartFrame();
    const auto insertAt = std::upper_bound(
        notes.begin(), notes.end(), startFrame,
        [](int start, const Note &existing)
        {
            return start < existing.getStartFrame();
        });
    notes.insert(insertAt, std::move(note));
}

Note *Project::getNoteAtFrame(int frame)
{
    for (auto &note : notes)
    {
        if (note.containsFrame(frame))
            return &note;
    }
    return nullptr;
}

std::vector<Note *> Project::getNotesInRange(int startFrame, int endFrame)
{
    std::vector<Note *> result;
    for (auto &note : notes)
    {
        if (note.getStartFrame() < endFrame && note.getEndFrame() > startFrame)
            result.push_back(&note);
    }
    return result;
}

std::vector<Note *> Project::getSelectedNotes()
{
    std::vector<Note *> result;
    for (auto &note : notes)
    {
        if (note.isSelected())
            result.push_back(&note);
    }
    return result;
}

bool Project::removeNoteByStartFrame(int startFrame)
{
    for (auto it = notes.begin(); it != notes.end(); ++it)
    {
        if (it->getStartFrame() == startFrame)
        {
            notes.erase(it);
            return true;
        }
    }
    return false;
}

void Project::deselectAllNotes()
{
    for (auto &note : notes)
        note.setSelected(false);
}

void Project::selectAllNotes(bool includeRests)
{
    for (auto &note : notes)
    {
        if (!includeRests && note.isRestOrDeleted())
            continue;
        note.setSelected(true);
    }
}

std::vector<Note *> Project::getDirtyNotes()
{
    std::vector<Note *> result;
    for (auto &note : notes)
    {
        if (note.isDirty())
            result.push_back(&note);
    }
    return result;
}

void Project::clearAllDirty()
{
    for (auto &note : notes)
        note.clearDirty();
    // Also clear F0 dirty range
    f0DirtyStart = -1;
    f0DirtyEnd = -1;
}

bool Project::hasProjectWideEdit() const
{
    return globalPitchOffset != 0.0f || formantShift != 0.0f ||
           getPitchPercent() != 100.0f;
}

int Project::markEditedNotesDirty()
{
    const bool wholeProjectEdited = hasProjectWideEdit();

    int marked = 0;
    int start = -1;
    int end = -1;
    for (auto &note : notes)
    {
        // Deleted segments stay on the pristine original even when a global
        // edit dirties everything else: they are outside editing entirely.
        if (note.isRestOrDeleted())
            continue;
        if (!wholeProjectEdited && note.isNeutralForOriginalWaveform())
            continue;

        note.markDirty();
        ++marked;
        start = start < 0 ? note.getStartFrame() : std::min(start, note.getStartFrame());
        end = end < 0 ? note.getEndFrame() : std::max(end, note.getEndFrame());
    }

    if (marked > 0)
        markNoteEditDirtyRange(start, end);
    return marked;
}

bool Project::hasDirtyNotes() const
{
    for (const auto &note : notes)
    {
        if (note.isDirty())
            return true;
    }
    return false;
}

void Project::setF0DirtyRange(int startFrame, int endFrame)
{
    if (f0DirtyStart < 0 || startFrame < f0DirtyStart)
        f0DirtyStart = startFrame;
    if (f0DirtyEnd < 0 || endFrame > f0DirtyEnd)
        f0DirtyEnd = endFrame;
}

void Project::markNoteEditDirtyRange(int startFrame, int endFrame)
{
    if (startFrame > endFrame)
        return;

    // Covers the base-pitch glide into neighbouring notes (the 80 ms
    // smoothing window reaches ~4 frames past a note) and the splice fades
    // (~1 frame), with plenty of margin. The synthesiser extends the render
    // window to the surrounding voiced phrase on its own.
    constexpr int kPaddingFrames = 60;

    const int frameCount = static_cast<int>(audioData.f0.size());
    setF0DirtyRange(std::max(0, startFrame - kPaddingFrames),
                    std::min(frameCount, endFrame + kPaddingFrames));
}

void Project::clearF0DirtyRange()
{
    f0DirtyStart = -1;
    f0DirtyEnd = -1;
}

bool Project::hasF0DirtyRange() const
{
    return f0DirtyStart >= 0 && f0DirtyEnd >= 0;
}

std::pair<int, int> Project::getF0DirtyRange() const
{
    return {f0DirtyStart, f0DirtyEnd};
}

std::pair<int, int> Project::getDirtyFrameRange() const
{
    int minStart = -1;
    int maxEnd = -1;

    // Check dirty notes
    for (const auto &note : notes)
    {
        if (note.isDirty())
        {
            if (minStart < 0 || note.getStartFrame() < minStart)
                minStart = note.getStartFrame();
            if (maxEnd < 0 || note.getEndFrame() > maxEnd)
                maxEnd = note.getEndFrame();
        }
    }

    // Also include the F0 dirty range from pitch-curve edits
    if (f0DirtyStart >= 0)
    {
        if (minStart < 0 || f0DirtyStart < minStart)
            minStart = f0DirtyStart;
    }
    if (f0DirtyEnd >= 0)
    {
        if (maxEnd < 0 || f0DirtyEnd > maxEnd)
            maxEnd = f0DirtyEnd;
    }

    return {minStart, maxEnd};
}

std::vector<float> Project::getAdjustedF0() const
{
    if (audioData.basePitch.empty() || audioData.deltaPitch.empty())
        return {};

    // Compose base + delta as dense curve; UV blending is handled downstream
    // by synthesis masks, so we do not zero F0 here.
    std::vector<float> adjustedF0 = PitchCurveProcessor::composeF0(*this,
                                                                   /*applyUvMask=*/false,
                                                                   globalPitchOffset);

    return adjustedF0;
}

std::vector<float> Project::getAdjustedF0ForRange(int startFrame, int endFrame) const
{
    if (audioData.basePitch.empty() || audioData.deltaPitch.empty())
        return {};

    startFrame = std::max(0, startFrame);

    if (startFrame >= endFrame)
        return {};

    // Batch 3: the range is NOT clamped to the dense grid any more. A
    // length % above 100 stretches the output past the analysis frames,
    // and clamping here silently dropped that tail (one half of the
    // "200% = silence" bug). Frames past the grid are composed from the
    // covering note below.
    const int denseFrames = static_cast<int>(audioData.basePitch.size());
    const int rangeSize = endFrame - startFrame;
    std::vector<float> adjustedF0(static_cast<size_t>(rangeSize), 0.0f);

    size_t noteCursor = 0; // notes are stored in frame order
    for (int i = 0; i < rangeSize; ++i)
    {
        const int globalIdx = startFrame + i;
        if (globalIdx < denseFrames)
        {
            const float base = audioData.basePitch[static_cast<size_t>(globalIdx)];
            const float delta = (globalIdx < static_cast<int>(audioData.deltaPitch.size()))
                                    ? audioData.deltaPitch[static_cast<size_t>(globalIdx)]
                                    : 0.0f;
            float midi = base + delta + globalPitchOffset;
            adjustedF0[static_cast<size_t>(i)] = midiToFreq(midi);
            continue;
        }

        // Past the dense grid the curve has no data by definition; the
        // covering note's adjusted pitch, flat, is the honest
        // approximation (the source audio for these frames still comes
        // from the note's own tail via the timing map). Deleted
        // segments are skipped too (isRestOrDeleted, as everywhere
        // else in this file): a deleted segment is outside editing
        // entirely and must not lend its pitch to the tail (1.0.0
        // audit fix (c)-3).
        while (noteCursor < notes.size() &&
               (notes[noteCursor].isRestOrDeleted() ||
                notes[noteCursor].getEndFrame() <= globalIdx))
            ++noteCursor;
        if (noteCursor < notes.size() &&
            notes[noteCursor].getStartFrame() <= globalIdx)
            adjustedF0[static_cast<size_t>(i)] =
                midiToFreq(notes[noteCursor].getAdjustedMidiNote() +
                           globalPitchOffset);
    }

    return adjustedF0;
}

void Project::setLoopRange(double startSeconds, double endSeconds)
{
    if (startSeconds > endSeconds)
        std::swap(startSeconds, endSeconds);

    const double duration = audioData.getDuration();
    if (duration > 0.0)
    {
        startSeconds = juce::jlimit(0.0, duration, startSeconds);
        endSeconds = juce::jlimit(0.0, duration, endSeconds);
    }

    loopRange.startSeconds = startSeconds;
    loopRange.endSeconds = endSeconds;
    loopRange.enabled = loopRange.endSeconds > loopRange.startSeconds;
}

void Project::setLoopEnabled(bool enabled)
{
    if (enabled && loopRange.endSeconds <= loopRange.startSeconds)
        loopRange.enabled = false;
    else
        loopRange.enabled = enabled;
}

void Project::clearLoopRange()
{
    loopRange = {};
}

void Project::setUseProjectKey(bool inherit)
{
    if (useProjectKey == inherit) return;
    if (!inherit) {
        scaleRootNote = getScaleRootNote();
        preferredScaleMode = getPreferredScaleMode();
    }
    useProjectKey = inherit;
    modified = true;
}

void Project::setProjectKey(int root, ScaleMode mode)
{
    macroParameters->projectKeyRoot = juce::jlimit(0, 11, root);
    if (mode >= ScaleMode::Major && mode <= ScaleMode::WholeTone)
        macroParameters->projectKeyMode = mode;
    macroParameters->projectKeyInitialized = true;
    modified = true;
}

void Project::setScaleMode(ScaleMode mode)
{
    bool changed = false;
    if (mode != ScaleMode::None && mode != ScaleMode::Chromatic &&
        preferredScaleMode != mode)
    {
        preferredScaleMode = mode;
        changed = true;
    }

    if (macroParameters->scaleMode != mode)
    {
        macroParameters->scaleMode = mode;
        changed = true;
    }

    if (changed)
        modified = true;
}

void Project::setPreferredScaleMode(ScaleMode mode)
{
    setUseProjectKey(false);
    if (mode == ScaleMode::None || mode == ScaleMode::Chromatic ||
        preferredScaleMode == mode)
        return;

    preferredScaleMode = mode;
    modified = true;
}

void Project::setScaleRootNote(int noteInOctave)
{
    setUseProjectKey(false);
    const int normalized = juce::jlimit(-1, 11, noteInOctave);
    if (scaleRootNote == normalized)
        return;

    scaleRootNote = normalized;
    modified = true;
}

void Project::setPitchReferenceHz(int hz)
{
    const int normalized = juce::jlimit(420, 450, hz);
    if (macroParameters->pitchReferenceHz == normalized)
        return;

    macroParameters->pitchReferenceHz = normalized;
    modified = true;
}

void Project::setSnapToSemitones(bool enabled)
{
    if (macroParameters->snapToSemitones == enabled)
        return;

    macroParameters->snapToSemitones = enabled;
    modified = true;
}

void Project::setDragSnapMode(DragSnapMode mode)
{
    if (macroParameters->dragSnapMode == mode)
        return;

    macroParameters->dragSnapMode = mode;
    modified = true;
}

int Project::getLengthAnchorFrame() const
{
    int anchor = 0;
    bool found = false;
    for (const auto &note : notes)
    {
        if (!found || note.getStartFrame() < anchor)
        {
            anchor = note.getStartFrame();
            found = true;
        }
    }
    return anchor;
}

int Project::getOutputFrameCount() const
{
    const int analysisFrames = audioData.getNumFrames();
    int result = analysisFrames;

    const double k = static_cast<double>(lengthPercent) / 100.0;
    if (std::abs(k - 1.0) > 1.0e-9 && analysisFrames > 0)
    {
        const int anchor = getLengthAnchorFrame();
        result = anchor + static_cast<int>(
                              std::lround((analysisFrames - anchor) * k));
    }

    // A note can reach past the scaled analysis end (the max(start + 1)
    // guard in scaleNotesForLengthPercent); the output must cover it.
    for (const auto &note : notes)
        result = std::max(result, note.getEndFrame());
    return std::max(1, result);
}

void Project::ensureLengthBase()
{
    if (lengthBaseValid && lengthBaseFrames.size() == notes.size())
        return;

    // The base is the frame layout at 100%. When the current percent is
    // not 100 the frames on the notes are already scaled, so divide the
    // scale back out (this is where a sub-frame of drift can enter after
    // timing edits made at a non-100 percent; see MODIFICATIONS.md).
    // Batch 3: the divide-back is anchored like the scale itself - the
    // anchor frame is the same at any percent, so it divides out
    // exactly. (Projects saved by the pre-anchor build divide back with
    // a small one-time error bounded by the first segment's offset.)
    const double k = static_cast<double>(lengthPercent) / 100.0;
    const int anchor = getLengthAnchorFrame();
    lengthBaseFrames.clear();
    lengthBaseFrames.reserve(notes.size());
    for (const auto &note : notes)
    {
        int start = note.getStartFrame();
        int end = note.getEndFrame();
        if (std::abs(k - 1.0) > 1.0e-9)
        {
            start = anchor + static_cast<int>(std::lround((start - anchor) / k));
            end = anchor + static_cast<int>(std::lround((end - anchor) / k));
        }
        lengthBaseFrames.emplace_back(start, end);
    }
    lengthBaseValid = true;
}

void Project::scaleNotesForLengthPercent(float percent)
{
    const float clamped = juce::jlimit(50.0f, 200.0f, percent);
    ensureLengthBase();

    const double k = static_cast<double>(clamped) / 100.0;
    // Batch 3: scale around the anchor (the earliest base start), so the
    // first segment's start never moves and only the tail stretches.
    int anchor = 0;
    if (!lengthBaseFrames.empty())
    {
        anchor = lengthBaseFrames.front().first;
        for (const auto &base : lengthBaseFrames)
            anchor = std::min(anchor, base.first);
    }
    int dirtyStart = std::numeric_limits<int>::max();
    int dirtyEnd = std::numeric_limits<int>::min();
    for (size_t i = 0; i < notes.size(); ++i)
    {
        auto &note = notes[i];
        const int start = anchor + static_cast<int>(std::lround(
                                       (lengthBaseFrames[i].first - anchor) * k));
        const int end = std::max(
            start + 1,
            anchor + static_cast<int>(std::lround(
                         (lengthBaseFrames[i].second - anchor) * k)));
        if (note.getStartFrame() != start || note.getEndFrame() != end)
        {
            dirtyStart = std::min({dirtyStart, note.getStartFrame(), start});
            dirtyEnd = std::max({dirtyEnd, note.getEndFrame(), end});
            note.setStartFrame(start);
            note.setEndFrame(end);
        }
        note.markDirty();
        note.markSynthDirty();
    }

    lengthPercent = clamped;
    modified = true;

    PitchCurveProcessor::rebuildBaseFromNotes(*this);
    if (dirtyStart <= dirtyEnd)
    {
        // Batch 3: clamp against the OUTPUT frame count, not the
        // analysis count - at 200% the second half of the layout was
        // never marked dirty and so never rendered.
        const int frameCount = getOutputFrameCount();
        setF0DirtyRange(std::max(0, dirtyStart - 24),
                        std::min(frameCount, dirtyEnd + 24));
    }
}

void Project::setTimelineDisplayMode(TimelineDisplayMode mode)
{
    if (macroParameters->timelineDisplayMode == mode)
        return;

    macroParameters->timelineDisplayMode = mode;
    modified = true;
}

void Project::setTimelineBeatSignature(int numerator, int denominator)
{
    const int normalizedNumerator = normalizeBeatNumerator(numerator);
    const int normalizedDenominator = normalizeBeatDenominator(denominator);

    if (macroParameters->timelineBeatNumerator == normalizedNumerator &&
        macroParameters->timelineBeatDenominator == normalizedDenominator)
        return;

    macroParameters->timelineBeatNumerator = normalizedNumerator;
    macroParameters->timelineBeatDenominator = normalizedDenominator;
    modified = true;
}

void Project::setTimelineTempoBpm(double bpm)
{
    const double normalized = juce::jlimit(20.0, 300.0, bpm);
    if (std::abs(macroParameters->timelineTempoBpm - normalized) < 1.0e-6)
        return;

    macroParameters->timelineTempoBpm = normalized;
    modified = true;
}

void Project::setTimelineGridDivision(TimelineGridDivision division)
{
    const auto normalized = normalizeGridDivision(division);
    if (macroParameters->timelineGridDivision == normalized)
        return;

    macroParameters->timelineGridDivision = normalized;
    modified = true;
}

void Project::setTimelineSnapCycle(bool enabled)
{
    if (macroParameters->timelineSnapCycle == enabled)
        return;

    macroParameters->timelineSnapCycle = enabled;
    modified = true;
}

void Project::setMacroParameters(std::shared_ptr<MacroParameters> parameters)
{
    if (parameters)
        macroParameters = std::move(parameters);
}
