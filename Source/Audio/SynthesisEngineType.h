#pragma once

#include "../JuceHeader.h"

#include <atomic>

/**
 * Engines available for resynthesising edited regions. Both are neural
 * vocoders; batch 7 removed the Classic (PSOLA) engine and the BigVGAN
 * route, so there is no non-AI engine left to fall back to - an engine
 * whose model cannot load fails its renders with the reason shown,
 * never a substitute engine (the 0.6.1 no-silent-fallback rule, now
 * covering both engines).
 */
enum class SynthesisEngineType
{
    Vocoder = 0,   // PC-NSF-HiFiGAN neural vocoder (mel + F0 -> waveform)
    SiFiGAN        // SiFi-GAN neural vocoder (source features + edited F0 -> waveform), the Plan B route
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
 * Apply policy when restoring an engine preference. Batch 7: the saved
 * choice is kept as it is - there is no fallback engine to move it to,
 * and a choice whose model cannot load fails visibly at render time
 * instead. Kept as the single place saved values pass through, so the
 * string conversion's migration (a saved "PSOLA" lands on the vocoder)
 * and any future policy meet in one spot.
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
 *   or when neither the PC-NSF-HiFiGAN model nor the SiFi-GAN model pair
 *   is in the models folder; Accelerated when a DirectML build finds
 *   DirectML and a hardware adapter; CpuOnly otherwise. The Windows
 *   release build enables DirectML with a bundled runtime, and the
 *   vocoders fall back to the CPU where DirectML cannot run, so the user
 *   may pick an AI engine there too.
 * - Linux, and any build without ONNX Runtime: Unavailable.
 *
 * Kept next to defaultSynthesisEngineType() so the two answers are decided in
 * one place. ParameterPanel::setAiResynthesisSupport is the only place this
 * answer reaches the engine choice; since batch 7 it only enables or
 * disables the radios - it never moves a selection to another engine.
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
        case SynthesisEngineType::SiFiGAN: return "SiFiGAN";
        default:                           return "Vocoder";
    }
}

/**
 * Convert string to SynthesisEngineType.
 */
inline SynthesisEngineType stringToSynthesisEngineType(const juce::String& str)
{
    // Settings migration (batch 7): the Classic engine is gone, so a
    // "PSOLA" value saved by an older version lands on the PC-NSF-HiFiGAN
    // vocoder - the first engine - rather than erroring or sticking.
    if (str == "PSOLA")
        return SynthesisEngineType::Vocoder;
    if (str == "Vocoder")
        return SynthesisEngineType::Vocoder;
    if (str == "SiFiGAN")
        return SynthesisEngineType::SiFiGAN;
    return defaultSynthesisEngineType();
}
