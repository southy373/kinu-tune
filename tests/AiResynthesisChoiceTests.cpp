// Kinu Tune - Copyright (C) 2026 Keinoaza
// Part of Kinu Tune, a modified version of PitchNet. Licensed under the GNU
// Affero General Public License, version 3. See LICENSE and MODIFICATIONS.md.

// The engine radios on the right panel: since batch 7 both engines are AI
// (PC-NSF-HiFiGAN and SiFi-GAN) and there is no fallback engine. Where AI
// cannot run at all, both radios disable but the selection is left exactly
// as saved - it is never moved to the other engine behind the user's back;
// its renders fail with the reason instead. Where the models run on the CPU
// only - the Windows release - both stay selectable.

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
    juce::ToggleButton *siFi = nullptr;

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
        siFi = findToggle(panel, TR("param.engine_sifigan"));
        CHECK(vocoder != nullptr);
        CHECK(siFi != nullptr);
    }
};
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;

    // CPU only (the Windows release): PC-NSF-HiFiGAN is the default and
    // stays selectable, SiFi-GAN can be picked, and back.
    {
        Panel p(SynthesisEngineType::Vocoder, AiResynthesisSupport::CpuOnly);
        CHECK(p.vocoder->isEnabled());
        CHECK(p.siFi->isEnabled());
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.notifications == 0);
        // The usual description plus the CPU note, which must be translated
        // (TR returns the key itself when it is missing).
        CHECK(TR("tooltip.engine_vocoder_cpu_note") != "tooltip.engine_vocoder_cpu_note");
        CHECK(p.vocoder->getTooltip() == TR("tooltip.engine_vocoder") + "\n" +
                                             TR("tooltip.engine_vocoder_cpu_note"));

        click(*p.siFi);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::SiFiGAN);
        CHECK(p.saved == SynthesisEngineType::SiFiGAN);
        CHECK(p.notifications == 1);

        click(*p.vocoder);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.saved == SynthesisEngineType::Vocoder);
        CHECK(p.vocoder->getToggleState());
        CHECK(!p.siFi->getToggleState());
    }

    // Reopened after SiFi-GAN was saved: it stays selected and
    // PC-NSF-HiFiGAN can still be picked.
    {
        Panel p(SynthesisEngineType::SiFiGAN, AiResynthesisSupport::CpuOnly);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::SiFiGAN);
        CHECK(p.notifications == 0);
        click(*p.vocoder);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.saved == SynthesisEngineType::Vocoder);
    }

    // Accelerated (macOS, Windows with DirectML): selectable, plain tooltips.
    {
        Panel p(SynthesisEngineType::Vocoder, AiResynthesisSupport::Accelerated);
        CHECK(p.vocoder->isEnabled());
        CHECK(p.siFi->isEnabled());
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.notifications == 0);
        CHECK(p.vocoder->getTooltip() == TR("tooltip.engine_vocoder"));
        CHECK(p.siFi->getTooltip() == TR("tooltip.engine_sifigan"));
    }

    // Unavailable (ONNX Runtime not loaded, Linux): both radios disable,
    // and the saved selection is kept as it is - batch 7 has no Classic to
    // move it to, and moving it to the other AI engine would be the silent
    // substitution the batch removed. Nothing is reported, so nothing is
    // re-saved either.
    {
        Panel p(SynthesisEngineType::Vocoder, AiResynthesisSupport::Unavailable);
        CHECK(!p.vocoder->isEnabled());
        CHECK(!p.siFi->isEnabled());
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.vocoder->getToggleState());
        CHECK(p.saved == SynthesisEngineType::Vocoder);
        CHECK(p.notifications == 0);
        CHECK(p.vocoder->getTooltip() == TR("tooltip.engine_vocoder_unavailable"));
        CHECK(p.siFi->getTooltip() == TR("tooltip.engine_sifigan_unavailable"));

        // Clicking a disabled option changes nothing.
        click(*p.siFi);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::Vocoder);
        CHECK(p.notifications == 0);
    }

    // A saved SiFi-GAN choice under Unavailable is kept the same way.
    {
        Panel p(SynthesisEngineType::SiFiGAN, AiResynthesisSupport::Unavailable);
        CHECK(p.panel.getSynthesisEngine() == SynthesisEngineType::SiFiGAN);
        CHECK(p.siFi->getToggleState());
        CHECK(p.saved == SynthesisEngineType::SiFiGAN);
        CHECK(p.notifications == 0);
    }

    // Settings migration (batch 7): values saved by older versions land on
    // a live engine. "PSOLA" (the removed Classic route) and "Vocoder"
    // both mean PC-NSF-HiFiGAN; "SiFiGAN" is unchanged; the fresh-install
    // default is PC-NSF-HiFiGAN.
    CHECK(stringToSynthesisEngineType("PSOLA") == SynthesisEngineType::Vocoder);
    CHECK(stringToSynthesisEngineType("Vocoder") == SynthesisEngineType::Vocoder);
    CHECK(stringToSynthesisEngineType("SiFiGAN") == SynthesisEngineType::SiFiGAN);
    CHECK(synthesisEngineTypeForSavedPreference(
              stringToSynthesisEngineType("PSOLA")) == SynthesisEngineType::Vocoder);
    CHECK(synthesisEngineTypeForSavedPreference(
              stringToSynthesisEngineType("SiFiGAN")) == SynthesisEngineType::SiFiGAN);
    CHECK(defaultSynthesisEngineType() == SynthesisEngineType::Vocoder);

    std::printf("AiResynthesisChoiceTests passed\n");
    return 0;
}
