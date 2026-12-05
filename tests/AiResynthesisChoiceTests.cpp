// Kinu Tune - Copyright (C) 2026 Keinoaza
// Part of Kinu Tune, a modified version of PitchNet. Licensed under the GNU
// Affero General Public License, version 3. See LICENSE and MODIFICATIONS.md.

// The engine radio on the right panel: since batch 8 there is exactly
// one engine, the PC-NSF-HiFiGAN vocoder (batch 7's second AI engine,
// SiFi-GAN, was removed), and there is no fallback engine. Where AI
// cannot run at all, the radio disables but the selection is left
// exactly as saved - it is never moved behind the user's back; its
// renders fail with the reason instead. Where the model runs on the
// CPU only - the Windows release - it stays selectable.

#include "../Source/UI/ParameterPanel.h"
#include "../Source/Utils/Localization.h"
#include "TestAssert.h"

namespace
{
juce::ToggleButton *findToggle(juce::Component &root, const juce::String &text)
{
    for (auto *child : root.getChildren())
    {
        if (auto *toggle = dynamic_cast<juce::ToggleButton *>(child))
            if (toggle->getButtonText() == text)
                return toggle;
        if (auto *found = findToggle(*child, text))
            return found;
    }
    return nullptr;
}

// triggerClick goes through the same isEnabled() gate a mouse click does
// (juce::Button drops both on a disabled button) and is delivered as a message.
void click(juce::ToggleButton &button)
{
    button.triggerClick();
    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
}

// What MainComponent wires up: the saved engine first, then the callback that
// saves a change, then whether AI Resynthesis can run here.
struct Panel
{
    ParameterPanel panel;
    SynthesisEngineType saved;
    int notifications = 0;
    juce::ToggleButton *vocoder = nullptr;

    Panel(SynthesisEngineType fromSettings, AiResynthesisSupport support) : saved(fromSettings)
    {
        panel.setSynthesisEngine(fromSettings);
        panel.onSynthesisEngineChanged = [this](SynthesisEngineType type)
        {
            saved = type;
            ++notifications;
        };
        panel.setAiResynthesisSupport(support);
        vocoder = findToggle(panel, TR("param.engine_vocoder"));
        CHECK(vocoder != nullptr);
        // Batch 8: the SiFi-GAN radio is gone. TR returns the key itself
        // for a missing string, so this also pins that the lang entry
        // went with the engine.
        CHECK(findToggle(panel, TR("param.engine_sifigan")) == nullptr);
    }
};
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;

    // CPU only (the Windows release): PC-NSF-HiFiGAN is the default and
    // stays selectable. Clicking the one (already active) radio must
    // not change or re-report anything: the click toggles it off and
    // the panel puts it straight back.
    {
        Panel p(SynthesisEngineType::Vocoder, AiResynthesisSupport::CpuOnly);
        CHECK(p.vocoder->isEnabled());
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.vocoder->getToggleState());
        CHECK(p.notifications == 0);
        // The usual description plus the CPU note, which must be translated
        // (TR returns the key itself when it is missing).
        CHECK(TR("tooltip.engine_vocoder_cpu_note") != "tooltip.engine_vocoder_cpu_note");
        CHECK(p.vocoder->getTooltip() == TR("tooltip.engine_vocoder") + "\n" +
                                             TR("tooltip.engine_vocoder_cpu_note"));

        click(*p.vocoder);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.saved == SynthesisEngineType::Vocoder);
        CHECK(p.vocoder->getToggleState());
        CHECK(p.notifications == 0);
    }

    // Accelerated (macOS, Windows with DirectML): selectable, plain tooltip.
    {
        Panel p(SynthesisEngineType::Vocoder, AiResynthesisSupport::Accelerated);
        CHECK(p.vocoder->isEnabled());
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.notifications == 0);
        CHECK(p.vocoder->getTooltip() == TR("tooltip.engine_vocoder"));
    }

    // Unavailable (ONNX Runtime not loaded, Linux): the radio disables,
    // and the saved selection is kept as it is - there is no other
    // engine to move it to, and moving it would be the silent
    // substitution the no-fallback rule removed. Nothing is reported,
    // so nothing is re-saved either.
    {
        Panel p(SynthesisEngineType::Vocoder, AiResynthesisSupport::Unavailable);
        CHECK(!p.vocoder->isEnabled());
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.vocoder->getToggleState());
        CHECK(p.saved == SynthesisEngineType::Vocoder);
        CHECK(p.notifications == 0);
        CHECK(p.vocoder->getTooltip() == TR("tooltip.engine_vocoder_unavailable"));

        // Clicking the disabled option changes nothing.
        click(*p.vocoder);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.vocoder->getToggleState());
        CHECK(p.notifications == 0);
    }

    // Settings migration: values saved by older versions land on the
    // one live engine. "PSOLA" (the Classic route removed in batch 7)
    // and "SiFiGAN" (removed in batch 8) both mean PC-NSF-HiFiGAN now;
    // the fresh-install default is PC-NSF-HiFiGAN.
    CHECK(stringToSynthesisEngineType("PSOLA") == SynthesisEngineType::Vocoder);
    CHECK(stringToSynthesisEngineType("Vocoder") == SynthesisEngineType::Vocoder);
    CHECK(stringToSynthesisEngineType("SiFiGAN") == SynthesisEngineType::Vocoder);
    CHECK(synthesisEngineTypeForSavedPreference(
              stringToSynthesisEngineType("PSOLA")) == SynthesisEngineType::Vocoder);
    CHECK(synthesisEngineTypeForSavedPreference(
              stringToSynthesisEngineType("SiFiGAN")) == SynthesisEngineType::Vocoder);
    CHECK(synthesisEngineTypeForSavedPreference(
              SynthesisEngineType::Vocoder) == SynthesisEngineType::Vocoder);
    CHECK(juce::String(synthesisEngineTypeToString(
              SynthesisEngineType::Vocoder)) == "Vocoder");
    CHECK(defaultSynthesisEngineType() == SynthesisEngineType::Vocoder);

    std::printf("AiResynthesisChoiceTests passed\n");
    return 0;
}
