#pragma once

#include "../JuceHeader.h"

#include <atomic>

/**
 * Engines available for resynthesising edited regions. Since batch 8
 * there is exactly one: the PC-NSF-HiFiGAN neural vocoder. Batch 7
 * removed the Classic (PSOLA) engine and the BigVGAN route; batch 8
 * removed the SiFi-GAN engine (the project's own trained model did not
 * reach usable quality on real narration voices, and model development
 * was discontinued). With a single engine there is nothing to fall back
 * to - if its model cannot load, renders fail with the reason shown,
 * never a substitute engine (the 0.6.1 no-silent-fallback rule). The
 * enum and the settings plumbing around it stay, so saved preferences
 * keep a defined migration path (see the string conversion below).
 */
enum class SynthesisEngineType
{
    Vocoder = 0,   // PC-NSF-HiFiGAN neural vocoder (mel + F0 -> waveform)
};

/**
 * Default engine for a fresh install/instance with no saved preference:
 * the PC-NSF-HiFiGAN vocoder, on every platform. Its model ships with
 * the installer, so a fresh install can always select it; where ONNX
 * Runtime itself cannot run, the selection stays and renders fail with
 * the reason shown rather than switching engines behind the user's back.
 */
SynthesisEngineType defaultSynthesisEngineType();

/**
 * Apply policy when restoring an engine preference. The saved choice is
 * kept as it is - there is no fallback engine to move it to, and a
 * choice whose model cannot load fails visibly at render time instead.
 * Kept as the single place saved values pass through, so the string
 * conversion's migrations (a saved "PSOLA" or "SiFiGAN" lands on the
 * vocoder) and any future policy meet in one spot.
 */
SynthesisEngineType synthesisEngineTypeForSavedPreference(SynthesisEngineType type);

/**
 * Whether the AI engines can be chosen on this computer.
 */
enum class AiResynthesisSupport
{
    Unavailable,  // cannot run here: shown disabled; a saved selection stays
                  // selected and its renders fail with the reason shown
    CpuOnly,      // runs on the CPU only: selectable, but every render is slow
    Accelerated   // runs off the CPU (Core ML, DirectML)
};

/**
 * - macOS: Accelerated (Core ML).
 * - Windows: Unavailable when the bundled ONNX Runtime cannot be loaded,
 *   or when the PC-NSF-HiFiGAN model is not in the models folder;
 *   Accelerated when a DirectML build finds DirectML and a hardware
 *   adapter; CpuOnly otherwise. The Windows release build enables
 *   DirectML with a bundled runtime, and the vocoder falls back to the
 *   CPU where DirectML cannot run, so the user may pick the AI engine
 *   there too.
 * - Linux, and any build without ONNX Runtime: Unavailable.
 *
 * Kept next to defaultSynthesisEngineType() so the two answers are decided in
 * one place. ParameterPanel::setAiResynthesisSupport is the only place this
 * answer reaches the engine choice; since batch 7 it only enables or
 * disables the radio - it never moves a selection to another engine.
 */
AiResynthesisSupport getAiResynthesisSupport();

/**
 * One engine setting shared by every EditorController that renders for the
 * same plug-in instance.
 *
 * The plug-in keeps several controllers (the composite analysis, the region on
 * the canvas, one per modification rendered in the background) and binds the
 * editor to just one of them. A change made in the editor used to reach that
 * one controller while the others went on rendering with the default engine.
 * Controllers that share a preference read and write this single value
 * (EditorController::shareSynthesisEngine), so there is nothing to keep in
 * step and nothing a new controller can miss.
 */
struct SynthesisEnginePreference
{
    std::atomic<SynthesisEngineType> value{defaultSynthesisEngineType()};
};

/**
 * Convert SynthesisEngineType to string for display/storage.
 */
inline const char* synthesisEngineTypeToString(SynthesisEngineType type)
{
    switch (type)
    {
        case SynthesisEngineType::Vocoder: return "Vocoder";
        default:                           return "Vocoder";
    }
}

/**
 * Convert string to SynthesisEngineType.
 */
inline SynthesisEngineType stringToSynthesisEngineType(const juce::String& str)
{
    // Settings migrations: the Classic engine is gone (batch 7), so a
    // "PSOLA" value saved by an older version lands on the PC-NSF-HiFiGAN
    // vocoder rather than erroring or sticking; the SiFi-GAN engine is
    // gone too (batch 8), so a saved "SiFiGAN" lands on the vocoder the
    // same way - it is the only engine left.
    if (str == "PSOLA")
        return SynthesisEngineType::Vocoder;
    if (str == "Vocoder")
        return SynthesisEngineType::Vocoder;
    if (str == "SiFiGAN")
        return SynthesisEngineType::Vocoder;
    return defaultSynthesisEngineType();
}
