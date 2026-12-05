// Kinu Tune - Copyright (C) 2026 Keinoaza
// Part of Kinu Tune, a modified version of PitchNet. Licensed under the GNU
// Affero General Public License, version 3. See LICENSE and MODIFICATIONS.md.

// Loads the models FlexaTune ships and checks, with numbers, that pitch
// detection and the resynthesis engine work on the platform this runs
// on. Since batch 8 there is exactly one engine, PC-NSF-HiFiGAN.
//
// A two-second harmonic tone at 220 Hz (A3, MIDI 57) goes through:
//   1. FCPE          the pitch detector must report 220 Hz
//   2. PC-NSF-HiFiGAN
//                    when its model is in the models folder, the engine
//                    fed the tone's analysis mel and F0 must regenerate
//                    the tone at 220 Hz (measured with FCPE)
//   3. NSF no-fallback
//                    when the model is missing at the resolved location,
//                    a render through EditorController must FAIL with a
//                    PC-NSF-HiFiGAN error (the 0.6.1 no-silent-fallback
//                    rule: with one engine there is nothing to fall back
//                    to, so the failure is the behaviour)
//   4. Dispatch      with the model present at the resolved location, a
//                    Vocoder render loads PC-NSF-HiFiGAN and runs
//                    through it (the configuration 0.6.0 got wrong, one
//                    level up)
//   5. Synth gate    the synthesizer itself, without the controller's
//                    load attempt in front of it: Vocoder selected but
//                    never loaded -> fail with a PC-NSF-HiFiGAN error
//
// argv[1] is the models folder (Resources/models).

#include "../Source/Audio/EditorController.h"
#include "../Source/Audio/FCPEPitchDetector.h"
#include "../Source/Audio/Synthesis/IncrementalSynthesizer.h"
#include "../Source/Audio/SynthesisEngineType.h"
#include "../Source/Audio/Vocoder.h"
#include "../Source/Models/Project.h"
#include "../Source/Utils/AppLogger.h"
#include "../Source/Utils/Constants.h"
#include "../Source/Utils/MelSpectrogram.h"
#include "../Source/Utils/OnnxRuntime.h"
#include "../Source/Utils/PlatformPaths.h"
#include "TestAssert.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <vector>

namespace
{
constexpr int kSampleRate = 44100;
constexpr double kSourceHz = 220.0; // A3
constexpr double kSeconds = 2.0;
constexpr double kShiftSemitones = 3.0; // a minor third, as the harmony buttons use
constexpr double kTolerancePercent = 3.0; // about half a semitone

// A tone with harmonics, a slow vibrato, a little tremolo and a soft start and
// end: near enough to a sung vowel for the models, which were trained on
// singing (a bare steady sine is "not a voice" to the note segmenter).
std::vector<float> makeTone(double hz)
{
    const auto numSamples = static_cast<size_t>(kSeconds * kSampleRate);
    std::vector<float> tone(numSamples);
    const double fade = 0.05 * kSampleRate;
    const double pi = juce::MathConstants<double>::pi;
    constexpr double vibratoRateHz = 5.5;
    constexpr double vibratoDepthCents = 40.0;
    constexpr double tremoloDepth = 0.1;
    double phase = 0.0; // of the fundamental, advanced sample by sample so the vibrato is a true frequency modulation
    for (size_t i = 0; i < numSamples; ++i)
    {
        const double t = static_cast<double>(i) / kSampleRate;
        const double cents = vibratoDepthCents * std::sin(2.0 * pi * vibratoRateHz * t);
        const double instantHz = hz * std::pow(2.0, cents / 1200.0);
        phase += 2.0 * pi * instantHz / kSampleRate;
        double value = 0.0;
        for (int harmonic = 1; harmonic <= 8; ++harmonic)
            value += std::sin(phase * harmonic) / harmonic;
        value *= 1.0 - tremoloDepth * 0.5 * (1.0 - std::cos(2.0 * pi * vibratoRateHz * t));
        double envelope = 1.0;
        if (static_cast<double>(i) < fade)
            envelope = static_cast<double>(i) / fade;
        else if (static_cast<double>(numSamples - 1 - i) < fade)
            envelope = static_cast<double>(numSamples - 1 - i) / fade;
        tone[i] = static_cast<float>(0.25 * envelope * value);
    }
    return tone;
}

// The median of the voiced frames: one number for "what pitch is this".
float voicedMedianHz(const std::vector<float> &f0)
{
    std::vector<float> voiced;
    for (float hz : f0)
        if (hz > 0.0f)
            voiced.push_back(hz);
    if (voiced.empty())
        return 0.0f;
    std::sort(voiced.begin(), voiced.end());
    return voiced[voiced.size() / 2];
}

size_t voicedCount(const std::vector<float> &f0)
{
    return static_cast<size_t>(std::count_if(f0.begin(), f0.end(), [](float hz) { return hz > 0.0f; }));
}

bool withinPercent(double value, double target, double percent)
{
    return std::abs(value - target) <= target * percent / 100.0;
}

float peak(const std::vector<float> &audio)
{
    float result = 0.0f;
    for (float sample : audio)
        result = std::max(result, std::abs(sample));
    return result;
}

// Pitch of a rendered signal, measured the same way the plug-in analyses audio.
float measureHz(FCPEPitchDetector &fcpe, const std::vector<float> &audio, int sampleRate)
{
    const auto f0 = fcpe.extractF0(audio.data(), static_cast<int>(audio.size()), sampleRate);
    return voicedMedianHz(f0);
}

// How many inference runs the vocoder's session log records. The NSF
// vocoder logs its lines under its trace switch (enabled in main).
// Counting the lines added across a render tells whether the engine
// actually ran - the same evidence the 0.6.0 field diagnosis was made
// from.
int countInferLines(const juce::String &logFileName, const juce::String &marker)
{
    const auto file = PlatformPaths::getLogFile(logFileName);
    if (!file.existsAsFile())
        return 0;
    const auto text = file.loadFileAsString();
    int count = 0;
    int from = 0;
    while (true)
    {
        const int at = text.indexOf(from, marker);
        if (at < 0)
            break;
        ++count;
        from = at + marker.length();
    }
    return count;
}

int nsfInferCount()
{
    // The NSF vocoder writes its infer lines only under its trace switch
    // (PITCHNET_VOCODER_TRACE, enabled in main below), and long inputs
    // use the chunked line, so both spellings count.
    const auto fileName = "vocoder_" + AppLogger::getSessionId() + ".txt";
    return countInferLines(fileName, "Vocoder infer [") +
           countInferLines(fileName, "Vocoder chunked infer [");
}

// The tone as an analysed project with one dirty edited note, as the
// controller render stages below need it.
void fillToneProject(Project &project, const std::vector<float> &tone)
{
    auto &audio = project.getAudioData();
    audio.sampleRate = kSampleRate;
    audio.waveform.setSize(1, static_cast<int>(tone.size()));
    audio.originalWaveform.setSize(1, static_cast<int>(tone.size()));
    for (size_t i = 0; i < tone.size(); ++i)
    {
        audio.waveform.setSample(0, static_cast<int>(i), tone[i]);
        audio.originalWaveform.setSample(0, static_cast<int>(i), tone[i]);
    }
    const int frames = static_cast<int>(tone.size()) / HOP_SIZE;
    audio.f0.assign(static_cast<size_t>(frames),
                    static_cast<float>(kSourceHz));
    audio.denseF0 = audio.f0;
    // The tone is voiced throughout; without a voiced mask the
    // synthesizer's mel gap bridging has no voiced runs to work from.
    audio.voicedMask.assign(static_cast<size_t>(frames), true);
    // The composed pitch curves the synthesizer reads the edited F0 from
    // (Project::getAdjustedF0ForRange), as analysis leaves them for a
    // note sung at 220 Hz: base at MIDI 57, no delta. Without them the
    // adjusted F0 range is empty and the render request is refused
    // before any engine runs.
    audio.basePitch.assign(static_cast<size_t>(frames), 57.0f);
    audio.deltaPitch.assign(static_cast<size_t>(frames), 0.0f);
    // The engine gate asks for a non-empty analysis mel; the renders
    // themselves build what they need, so the content is not read. 128
    // bins, the count the NSF vocoder's mel carries.
    audio.melSpectrogram.assign(static_cast<size_t>(frames),
                                std::vector<float>(128, 0.0f));

    Note note(0, frames - 2, 57.0f); // A3, the tone's pitch
    note.setSrcStartFrame(0);
    note.setSrcEndFrame(frames - 2);
    note.setOriginalMidiNote(57.0f);
    note.setPitchOffset(static_cast<float>(kShiftSemitones));
    note.markDirty();
    project.addNote(note);
}

// One render through the controller, waiting out the worker thread the
// render runs on. Returns whether the render reported success.
bool runControllerRender(EditorController &controller, Project &project)
{
    std::atomic<bool> pendingRerun{false};
    std::atomic<bool> completed{false};
    std::atomic<bool> succeeded{false};
    controller.resynthesizeIncrementalAsync(
        project, nullptr,
        [&](bool ok)
        {
            succeeded.store(ok);
            completed.store(true);
        },
        pendingRerun, false);
    // The render runs on a worker thread and reports back through the
    // message thread; on a CPU-only machine it can take a while, so
    // allow several minutes before giving up.
    for (int waited = 0; waited < 600 && !completed.load(); ++waited)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(500);
    CHECK(completed.load());
    return succeeded.load();
}

// One render straight through the synthesizer (no controller), waiting
// out its worker thread. Returns whether it reported success.
bool runSynthRender(IncrementalSynthesizer &synth)
{
    std::atomic<bool> completed{false};
    std::atomic<bool> succeeded{false};
    synth.synthesizeRegion(
        nullptr,
        [&](bool ok)
        {
            succeeded.store(ok);
            completed.store(true);
        });
    for (int waited = 0; waited < 600 && !completed.load(); ++waited)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(500);
    CHECK(completed.load());
    return succeeded.load();
}
} // namespace

int main(int argc, char **argv)
{
    juce::ScopedJuceInitialiser_GUI gui;

    // The NSF vocoder's per-inference log lines - the dispatch evidence
    // the stages below count - are written only under its trace switch;
    // turn it on before any vocoder exists (the switch is read once, on
    // first use).
#if JUCE_WINDOWS
    _putenv_s("PITCHNET_VOCODER_TRACE", "1");
#else
    setenv("PITCHNET_VOCODER_TRACE", "1", 1);
#endif

    CHECK(argc >= 2); // the models folder
    const juce::File models(juce::String::fromUTF8(argv[1]));
    CHECK(models.isDirectory());

    CHECK(OnnxRuntime::useLinkedRuntimeForTesting());
    CHECK(OnnxRuntime::isAvailable());

    const auto tone = makeTone(kSourceHz);

    // 1. FCPE finds the tone's pitch.
    FCPEPitchDetector fcpe;
    CHECK(fcpe.loadModel(models.getChildFile("fcpe.onnx"),
                         models.getChildFile("mel_filterbank.bin"),
                         models.getChildFile("cent_table.bin")));
    const auto f0 = fcpe.extractF0(tone.data(), static_cast<int>(tone.size()), kSampleRate);
    const float detectedHz = voicedMedianHz(f0);
    std::printf("FCPE: %zu frames, %zu voiced, median %.1f Hz (expected %.1f)\n",
                f0.size(), voicedCount(f0), detectedHz, kSourceHz);
    CHECK(!f0.empty());
    CHECK(voicedCount(f0) * 2 > f0.size());
    CHECK(withinPercent(detectedHz, kSourceHz, kTolerancePercent));

    // 2. PC-NSF-HiFiGAN (the default engine), when its model is in the
    //    models folder: fed the tone's analysis mel and its own F0 - the
    //    same pair EditorController's analysis hands the synthesizer -
    //    the vocoder must regenerate the tone at 220 Hz.
    const auto nsfModel = models.getChildFile("pc_nsf_hifigan.onnx");
    if (nsfModel.existsAsFile())
    {
        Vocoder vocoder;
        CHECK(vocoder.loadModel(nsfModel));

        // The analysis mel configuration (EditorController): 44.1 kHz,
        // 128 bins over 40-16000 Hz, hop 512.
        MelSpectrogram melCalc(44100, 2048, 512, 128, 40.0f, 16000.0f);
        const auto mel = melCalc.compute(tone.data(), static_cast<int>(tone.size()));
        CHECK(!mel.empty());

        const auto regenerated = vocoder.infer(mel, f0);
        const float regenHz = measureHz(fcpe, regenerated, kSampleRate);
        // The vocoder consumes min(mel, f0) frames (its own rule).
        const size_t expectedSamples = std::min(mel.size(), f0.size()) * 512;
        std::printf("PC-NSF-HiFiGAN: %zu samples (expected ~%zu), peak %.3f, %.1f Hz (expected %.1f)\n",
                    regenerated.size(), expectedSamples, peak(regenerated), regenHz, kSourceHz);
        // One output sample per input sample is the model's contract;
        // allow one frame of edge slack either way.
        CHECK(regenerated.size() <= expectedSamples + 512);
        CHECK(expectedSamples <= regenerated.size() + 512);
        CHECK(peak(regenerated) > 0.01f);
        CHECK(withinPercent(regenHz, kSourceHz, kTolerancePercent));
    }
    else
    {
        std::printf("PC-NSF-HiFiGAN: model not in the models folder, stage skipped\n");
    }

    // 3. PC-NSF-HiFiGAN's model missing at the resolved location: the
    //    render must FAIL with a PC-NSF-HiFiGAN error. Since batch 8 it
    //    is the only engine, so there is nothing a broken install could
    //    silently fall back to - the failure IS the behaviour the
    //    no-silent-fallback rule asks for. The controller resolves
    //    models through PlatformPaths, so the stage keys off the
    //    RESOLVED location, not the argv folder.
    if (!PlatformPaths::getVocoderModelFile().existsAsFile())
    {
        EditorController controller(false);
        controller.setSynthesisEngineType(SynthesisEngineType::Vocoder);

        Project project;
        fillToneProject(project, tone);

        const bool succeeded = runControllerRender(controller, project);
        const auto error = controller.getLastSynthesisError();
        std::printf("NSF no-fallback: succeeded %d, synth error '%s'\n",
                    succeeded ? 1 : 0, error.c_str());
        CHECK(!succeeded);
        CHECK(error.find("PC-NSF-HiFiGAN") != std::string::npos);
    }
    else
    {
        std::printf("NSF no-fallback: needs PC-NSF-HiFiGAN missing at "
                    "the resolved model location, stage skipped\n");
    }

    // 4. The model present at the resolved location: a Vocoder render
    //    loads PC-NSF-HiFiGAN and runs through it. This is the exact
    //    configuration of a real install - the one 0.6.0 silently
    //    routed to the wrong engine.
    if (PlatformPaths::getVocoderModelFile().existsAsFile())
    {
        EditorController controller(false);

        Project project;
        fillToneProject(project, tone);

        controller.setSynthesisEngineType(SynthesisEngineType::Vocoder);
        const int nsfBefore = nsfInferCount();
        const bool succeeded = runControllerRender(controller, project);
        std::printf("Dispatch: succeeded %d, synth error '%s', "
                    "PC-NSF-HiFiGAN infers %d\n",
                    succeeded ? 1 : 0,
                    controller.getLastSynthesisError().c_str(),
                    nsfInferCount() - nsfBefore);
        CHECK(succeeded);
        CHECK(controller.getVocoder() != nullptr &&
              controller.getVocoder()->isLoaded());
        CHECK(nsfInferCount() > nsfBefore);
    }
    else
    {
        std::printf("Dispatch: needs PC-NSF-HiFiGAN present at the "
                    "resolved model location, stage skipped\n");
    }

    // 5. The synthesizer's own gate, without the controller in front
    //    of it: the engine selected but its vocoder never loaded. The
    //    render must fail with a PC-NSF-HiFiGAN error - render paths
    //    that reach the synthesizer without the controller's load
    //    attempt are covered by this gate.
    if (PlatformPaths::getVocoderModelFile().existsAsFile())
    {
        Vocoder vocoder; // never loaded

        Project project;
        fillToneProject(project, tone);

        IncrementalSynthesizer synth;
        synth.setProject(&project);
        synth.setVocoder(&vocoder);
        synth.setSynthesisEngine(SynthesisEngineType::Vocoder);

        const bool succeeded = runSynthRender(synth);
        const auto error = synth.getLastSynthesisError();
        std::printf("Synth gate (NSF selected, unloaded): succeeded %d, "
                    "error '%s'\n",
                    succeeded ? 1 : 0, error.c_str());
        CHECK(!succeeded);
        CHECK(error.find("PC-NSF-HiFiGAN") != std::string::npos);
    }
    else
    {
        std::printf("Synth gate: needs PC-NSF-HiFiGAN present at the "
                    "resolved model location, stage skipped\n");
    }

    std::printf("ModelInferenceTests: FCPE and PC-NSF-HiFiGAN work on this platform\n");
    return 0;
}
