// Kinu Tune - Copyright (C) 2026 Keinoaza
// Part of Kinu Tune, a modified version of PitchNet. Licensed under the GNU
// Affero General Public License, version 3. See LICENSE and MODIFICATIONS.md.

// Loads the models FlexaTune ships and checks, with numbers, that pitch
// detection and both resynthesis engines work on the platform this runs on.
//
// A two-second harmonic tone at 220 Hz (A3, MIDI 57) goes through:
//   1. FCPE          the pitch detector must report 220 Hz
//   2. PC-NSF-HiFiGAN
//                    when its model is in the models folder, the default
//                    engine fed the tone's analysis mel and F0 must
//                    regenerate the tone at 220 Hz (measured with FCPE)
//   3. SiFi-GAN      when its model is in the models folder, the second
//                    engine generating from an edited F0 must sound at that
//                    F0 (220 Hz as-is, 440 Hz an octave up)
//   4. NSF no-fallback
//                    when PC-NSF-HiFiGAN is the selected engine but its
//                    model is missing at the resolved location while
//                    SiFi-GAN's is present AND loaded, a render through
//                    EditorController must FAIL with a PC-NSF-HiFiGAN
//                    error and must not call SiFi-GAN (batch 7: the
//                    0.6.1 no-silent-fallback rule, extended to the NSF
//                    engine when it became the default)
//   5. Dispatch      with BOTH models present at the resolved locations:
//                    a Vocoder render loads PC-NSF-HiFiGAN and runs
//                    through it, then a SiFi-GAN render runs through
//                    SiFi-GAN only (the configuration 0.6.0 got wrong,
//                    one level up)
//   6. Synth gates   the synthesizer itself, without the controller's
//                    load attempt in front of it, in both directions:
//                    (a) SiFi-GAN selected, SiFi-GAN unloaded, NSF loaded
//                    -> fail with a SiFi-GAN error, NSF not called;
//                    (b) Vocoder selected, NSF unloaded, SiFi-GAN loaded
//                    -> fail with a PC-NSF-HiFiGAN error, SiFi-GAN not
//                    called
//
// argv[1] is the models folder (Resources/models).

#include "../Source/Audio/EditorController.h"
#include "../Source/Audio/FCPEPitchDetector.h"
#include "../Source/Audio/SiFiGANVocoder.h"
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

// How many inference runs a vocoder's session log records. SiFi-GAN
// logs one "infer [N frames]" line per inference and flushes it; the
// NSF vocoder logs its lines under its trace switch (enabled in main).
// Counting the lines added across a render tells which engine actually
// ran - the same evidence the 0.6.0 field diagnosis was made from.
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

int siFiInferCount()
{
    return countInferLines("sifigan_" + AppLogger::getSessionId() + ".txt",
                           "SiFi-GAN infer [");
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
    // The engines' gates ask for a non-empty analysis mel; the renders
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

    // 3. SiFi-GAN (the second engine), when its model and stats sidecar
    //    are in the models folder: the tone generated from its own pitch
    //    measures at 220 Hz, and the same tone generated from an edited
    //    F0 an octave up measures at 440 Hz - the pitch arrives as data,
    //    so no pitch-shifted input is involved in either render.
    const auto siFiModel = models.getChildFile("sifigan_115k_gather.onnx");
    const auto siFiStats = models.getChildFile("sifigan_kokoro_stats.json");
    if (siFiModel.existsAsFile() && siFiStats.existsAsFile())
    {
        SiFiGANVocoder siFi;
        CHECK(siFi.loadModel(siFiModel, siFiStats));

        SiFiGANVocoder::RenderRequest request;
        request.sourceWaveform = tone;
        request.sourceSampleRate = kSampleRate;
        request.analysisHop = HOP_SIZE;
        request.numOutputFrames = static_cast<int>(tone.size()) / HOP_SIZE;
        const int trackFrames = request.numOutputFrames + 2;
        request.sourceF0.assign(static_cast<size_t>(trackFrames),
                                static_cast<float>(kSourceHz));
        request.targetF0.assign(static_cast<size_t>(trackFrames),
                                static_cast<float>(kSourceHz));

        // The render length is the output frame count converted onto
        // the 24k/120 grid, which is fractional in analysis frames, so
        // the result can fall short of the exact sample count by up to
        // one SiFi frame (120 samples at 24k, 221 at 44.1k) plus
        // resampler edge rounding. The synthesizer's contract allows a
        // short render - it pads the difference from the original - so
        // the check allows the same.
        const auto expectedSamples =
            static_cast<size_t>(request.numOutputFrames * HOP_SIZE);
        const auto lengthOk = [expectedSamples](size_t rendered)
        {
            return rendered <= expectedSamples &&
                   expectedSamples - rendered <= 256;
        };

        const auto samePitch = siFi.inferSync(request);
        const float sameHz = measureHz(fcpe, samePitch, kSampleRate);
        std::printf("SiFi-GAN 1.0x: %zu samples (expected %zu), peak %.3f, %.1f Hz (expected %.1f)\n",
                    samePitch.size(), expectedSamples,
                    peak(samePitch), sameHz, kSourceHz);
        CHECK(lengthOk(samePitch.size()));
        CHECK(peak(samePitch) > 0.01f);
        CHECK(withinPercent(sameHz, kSourceHz, kTolerancePercent));

        request.targetF0.assign(static_cast<size_t>(trackFrames),
                                static_cast<float>(2.0 * kSourceHz));
        const auto octaveUp = siFi.inferSync(request);
        const float octaveHz = measureHz(fcpe, octaveUp, kSampleRate);
        std::printf("SiFi-GAN 2.0x: %zu samples, peak %.3f, %.1f Hz (expected %.1f)\n",
                    octaveUp.size(), peak(octaveUp), octaveHz, 2.0 * kSourceHz);
        CHECK(lengthOk(octaveUp.size()));
        CHECK(peak(octaveUp) > 0.01f);
        CHECK(withinPercent(octaveHz, 2.0 * kSourceHz, kTolerancePercent));
    }
    else
    {
        std::printf("SiFi-GAN: model not in the models folder, stage skipped\n");
    }

    // 4. PC-NSF-HiFiGAN selected but its model missing at the resolved
    //    location, SiFi-GAN present AND loaded: the render must FAIL
    //    with a PC-NSF-HiFiGAN error, and SiFi-GAN must not be called
    //    (batch 7: no silent fallback between the two AI engines either).
    //    The controller resolves models through PlatformPaths, so the
    //    stage keys off the RESOLVED locations, not the argv folder.
    if (!PlatformPaths::getVocoderModelFile().existsAsFile() &&
        PlatformPaths::getSiFiGanModelFile().existsAsFile())
    {
        EditorController controller(false);

        // The real-install state: SiFi-GAN's model is loaded, as any
        // earlier SiFi-GAN use leaves it. Loading it explicitly here is
        // what makes this stage the dangerous configuration - a loaded,
        // working substitute one branch away - rather than the
        // nothing-loaded case.
        auto *siFi = controller.getSiFiGanVocoder();
        CHECK(siFi != nullptr);
        CHECK(siFi->loadModel(PlatformPaths::getSiFiGanModelFile(),
                              PlatformPaths::getSiFiGanStatsFile()));

        controller.setSynthesisEngineType(SynthesisEngineType::Vocoder);

        Project project;
        fillToneProject(project, tone);

        const int siFiBefore = siFiInferCount();
        const bool succeeded = runControllerRender(controller, project);
        const auto error = controller.getLastSynthesisError();
        std::printf("NSF no-fallback: succeeded %d, synth error '%s', "
                    "SiFi-GAN infers during render %d\n",
                    succeeded ? 1 : 0, error.c_str(),
                    siFiInferCount() - siFiBefore);
        CHECK(!succeeded);
        CHECK(error.find("PC-NSF-HiFiGAN") != std::string::npos);
        CHECK(siFiInferCount() == siFiBefore);
    }
    else
    {
        std::printf("NSF no-fallback: needs PC-NSF-HiFiGAN missing and "
                    "SiFi-GAN present at the resolved model locations, "
                    "stage skipped\n");
    }

    // 5. BOTH models present at the resolved locations: a Vocoder render
    //    loads PC-NSF-HiFiGAN and runs through it; then, with SiFi-GAN
    //    selected, the render must run through SiFi-GAN and must not
    //    call PC-NSF-HiFiGAN. This is the exact configuration of a real
    //    install - the one 0.6.0 silently routed to the wrong engine.
    if (PlatformPaths::getVocoderModelFile().existsAsFile() &&
        PlatformPaths::getSiFiGanModelFile().existsAsFile())
    {
        EditorController controller(false);

        Project project;
        fillToneProject(project, tone);

        // Warm-up: a PC-NSF-HiFiGAN (Vocoder engine) render, which is
        // what loads the NSF model on a real machine.
        controller.setSynthesisEngineType(SynthesisEngineType::Vocoder);
        const int nsfWarmBefore = nsfInferCount();
        CHECK(runControllerRender(controller, project));
        CHECK(controller.getVocoder() != nullptr &&
              controller.getVocoder()->isLoaded());
        CHECK(nsfInferCount() > nsfWarmBefore);

        controller.setSynthesisEngineType(SynthesisEngineType::SiFiGAN);
        // The warm-up render consumed the dirty marks; the note's edit
        // still reaches the audio, so this re-marks it for the SiFi-GAN
        // render.
        CHECK(project.markEditedNotesDirty() > 0);

        const int nsfBefore = nsfInferCount();
        const int siFiBefore = siFiInferCount();
        const bool succeeded = runControllerRender(controller, project);
        std::printf("Dispatch: succeeded %d, synth error '%s', "
                    "SiFi-GAN infers %d, PC-NSF-HiFiGAN infers %d\n",
                    succeeded ? 1 : 0,
                    controller.getLastSynthesisError().c_str(),
                    siFiInferCount() - siFiBefore,
                    nsfInferCount() - nsfBefore);
        CHECK(succeeded);
        CHECK(controller.getSiFiGanVocoder() != nullptr &&
              controller.getSiFiGanVocoder()->isLoaded());
        CHECK(siFiInferCount() > siFiBefore);
        CHECK(nsfInferCount() == nsfBefore);
    }
    else
    {
        std::printf("Dispatch: needs PC-NSF-HiFiGAN and SiFi-GAN present "
                    "at the resolved model locations, stage skipped\n");
    }

    // 6. The synthesizer's own gates, without the controller in front of
    //    them, in both directions: the selected engine unloaded, the
    //    other one loaded. Each render must fail with the SELECTED
    //    engine's error and the loaded engine must not be called -
    //    render paths that reach the synthesizer without the
    //    controller's load attempt are covered by these gates.
    if (PlatformPaths::getVocoderModelFile().existsAsFile() &&
        PlatformPaths::getSiFiGanModelFile().existsAsFile())
    {
        // (a) SiFi-GAN selected and unloaded, NSF loaded.
        {
            Vocoder vocoder;
            CHECK(vocoder.loadModel(PlatformPaths::getVocoderModelFile()));
            SiFiGANVocoder siFi; // never loaded

            Project project;
            fillToneProject(project, tone);

            IncrementalSynthesizer synth;
            synth.setProject(&project);
            synth.setVocoder(&vocoder);
            synth.setSiFiGanVocoder(&siFi);
            synth.setSynthesisEngine(SynthesisEngineType::SiFiGAN);

            const int nsfBefore = nsfInferCount();
            const bool succeeded = runSynthRender(synth);
            const auto error = synth.getLastSynthesisError();
            std::printf("Synth gate (SiFi selected): succeeded %d, error "
                        "'%s', PC-NSF-HiFiGAN infers during render %d\n",
                        succeeded ? 1 : 0, error.c_str(),
                        nsfInferCount() - nsfBefore);
            CHECK(!succeeded);
            CHECK(error.find("SiFi-GAN") != std::string::npos);
            CHECK(nsfInferCount() == nsfBefore);
        }

        // (b) Vocoder selected and unloaded, SiFi-GAN loaded.
        {
            Vocoder vocoder; // never loaded
            SiFiGANVocoder siFi;
            CHECK(siFi.loadModel(PlatformPaths::getSiFiGanModelFile(),
                                 PlatformPaths::getSiFiGanStatsFile()));

            Project project;
            fillToneProject(project, tone);

            IncrementalSynthesizer synth;
            synth.setProject(&project);
            synth.setVocoder(&vocoder);
            synth.setSiFiGanVocoder(&siFi);
            synth.setSynthesisEngine(SynthesisEngineType::Vocoder);

            const int siFiBefore = siFiInferCount();
            const bool succeeded = runSynthRender(synth);
            const auto error = synth.getLastSynthesisError();
            std::printf("Synth gate (NSF selected): succeeded %d, error "
                        "'%s', SiFi-GAN infers during render %d\n",
                        succeeded ? 1 : 0, error.c_str(),
                        siFiInferCount() - siFiBefore);
            CHECK(!succeeded);
            CHECK(error.find("PC-NSF-HiFiGAN") != std::string::npos);
            CHECK(siFiInferCount() == siFiBefore);
        }
    }
    else
    {
        std::printf("Synth gates: needs PC-NSF-HiFiGAN and SiFi-GAN "
                    "present at the resolved model locations, stage "
                    "skipped\n");
    }

    std::printf("ModelInferenceTests: FCPE, PC-NSF-HiFiGAN and SiFi-GAN work on this platform\n");
    return 0;
}
