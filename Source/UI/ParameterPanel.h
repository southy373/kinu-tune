#pragma once

#include "../JuceHeader.h"
#include "../Audio/SynthesisEngineType.h"
#include "../Models/Note.h"
#include "../Models/Project.h"
#include "../Undo/UndoActions.h"
#include "../Utils/Localization.h"
#include "../Utils/UI/Theme.h"
#include "IMainView.h"
#include "StyledComponents.h"
#include "Sliders.h"
#include "Workspace/PanelContent.h"
#include <optional>
#include <vector>

class ParameterPanel : public juce::Component,
                       public juce::Button::Listener,
                       public PanelContent
{
public:
    ParameterPanel();
    ~ParameterPanel() override;

    void paint(juce::Graphics& g) override;
    void resized() override;

    void buttonClicked(juce::Button* button) override;

    void setProject(Project* proj);
    void setPluginMode(bool pluginMode);

    /** Re-applies every caption and tooltip after a language change. */
    void refreshLocalisedText();

    void setUiBrightness(double brightnessPercent);
    void setHostTimelineState(double bpm, int numerator, int denominator);
    void setUndoManager(PitchUndoManager* mgr) { juce::ignoreUnused(mgr); }
    void setSelectedNote(Note* note);
    void setSynthesisEngine(SynthesisEngineType type);
    SynthesisEngineType getSynthesisEngine() const { return synthesisEngine; }
    // VariAudio Changes Bypass (Rendering card, under the engine radios):
    // while on, playback is the pristine original and resynthesis is
    // suspended. Session-only - the owner (MainComponent) applies it to the
    // current project; nothing here is saved.
    // Whether the AI engine radios can be clicked (getAiResynthesisSupport).
    // Since batch 7 both engines are AI and there is no fallback engine,
    // an unavailable support level only disables the radios: the current
    // selection is left exactly as it is, and its renders fail with the
    // reason shown rather than being silently re-pointed at the other
    // engine.
    void setAiResynthesisSupport(AiResynthesisSupport support);

    // ===== Rendering card: status line under the engine radios =====
    // Names the engine the running or last render was started with. The
    // controllers share that engine (SynthesisEnginePreference), so this is
    // what produced the audio, not merely which radio is selected - the two
    // used to differ in the plug-in. Written by MainComponent::showRenderStatus.
    enum class RenderStatus { None, Rendering, Done, Failed };
    // `detail` carries the failure reason for RenderStatus::Failed when
    // the engine reported one; it is appended to the status line in
    // shortened form and shown in full as the line's tooltip.
    void setRenderStatus(RenderStatus status, SynthesisEngineType engine,
                         const juce::String& detail = {});

    // ===== Rendering card: inference device =====
    // The row only earns its space when there is a choice to make, so it shows
    // only while AI Resynthesis is the engine and the execution provider
    // exposes more than one device. Pass a list of one - or none - to hide it.
    void setRenderDeviceOptions(const juce::StringArray& deviceNames,
                                int selectedIndex);
    void updateFromNote();
    void updateGlobalSliders();
    std::function<void(Project*)> onProjectBound;

    // Height the four cards need at full size. The hosting panel scrolls the
    // content when it has less room than this instead of squeezing the cards.
    int getPreferredHeight() const override;

    std::function<void()> onParameterChanged;

    // Fired with the code to persist ("auto", "en", "zh-TW", ...) whenever the
    // language card changes. The panel applies the language itself; the owner
    // only has to write the code to its settings.
    std::function<void(const juce::String&)> onLanguageChanged;
    std::function<void()> onPreferredHeightChanged;
    std::function<void()> onParameterEditFinished;
    std::function<void(int)> onScaleRootChanged;
    std::function<void(ScaleMode)> onScaleModeChanged;
    std::function<void(bool)> onSnapToSemitonesChanged;
    std::function<void(DragSnapMode)> onDragSnapModeChanged;
    std::function<void(int)> onPitchReferenceChanged;
    std::function<void(TimelineDisplayMode)> onTimelineDisplayModeChanged;
    std::function<void(int, int)> onTimelineBeatSignatureChanged;
    std::function<void(double)> onTimelineTempoChanged;
    std::function<void(TimelineGridDivision)> onTimelineGridDivisionChanged;
    std::function<void(bool)> onTimelineSnapCycleChanged;
    std::function<void(double)> onUiBrightnessChanged;
    std::function<void(SynthesisEngineType)> onSynthesisEngineChanged;
    std::function<void(int)> onRenderDeviceChanged;
    // Batch 2 (U7): the project-wide faders. Pitch % and formant are
    // render settings: the panel writes them to the project and these
    // fire on commit (drag end, text entry, Alt+click reset) so the
    // owner can re-render. Length % moves every note, so the panel only
    // reports it; the owner performs it as an undoable action.

private:
    void setupTextButton(juce::TextButton& button);
    void showLanguageMenu();
    void refreshLanguageButtonText();
    void applyLanguageSelection(const juce::String& languageCode);
    void showDragSnapModeMenu();
    void showTimelineBeatMenu();
    void showTimelineGridMenu();

    void setScaleRootInternal(int rootNote, bool notify);
    void setScaleModeInternal(ScaleMode mode, bool notify);
    void setSnapToSemitonesInternal(bool enabled, bool notify);
    void setDragSnapModeInternal(DragSnapMode mode, bool notify);
    void setPitchReferenceInternal(int hz, bool notify);
    void refreshModeToggles();
    void refreshSynthesisToggles();
    void refreshVocoderToggleAvailability();
    void refreshRenderDeviceRow();
    void showRenderDeviceMenu();
    void setSynthesisEngineInternal(SynthesisEngineType type, bool notify);
    void refreshTimelineModeToggles();
    void setTimelineDisplayModeInternal(TimelineDisplayMode mode, bool notify);
    void setTimelineBeatSignatureInternal(int numerator, int denominator, bool notify);
    void setTimelineTempoBpmInternal(double bpm, bool notify);
    void setTimelineGridDivisionInternal(TimelineGridDivision division, bool notify);
    void setTimelineSnapCycleInternal(bool enabled, bool notify);

    Project* project = nullptr;
    Note* selectedNote = nullptr;
    bool isUpdating = false;

    // Card titles and control captions all come from the string table; see
    // refreshLocalisedText(), which is also what a language change calls.
    juce::Label pitchSectionLabel;
    juce::Rectangle<int> pitchCardBounds;
    juce::Label timeSectionLabel;
    juce::Rectangle<int> timeCardBounds;
    juce::Label synthesisSectionLabel;
    juce::Rectangle<int> synthesisCardBounds;
    juce::Label languageSectionLabel;
    juce::Rectangle<int> languageCardBounds;
    juce::Label brightnessSectionLabel;
    juce::Rectangle<int> brightnessCardBounds;

    // Interface language. "auto" follows the system language; anything else is
    // an explicit choice. The selector is a button that opens a ticked
    // menu rather than a combo box.
    ComboSelectionButton languageSelectorButton;
    juce::String selectedLanguageCode { "auto" };

    RadioButton chromaticToggle;
    RadioButton scaleToggle;

    // How an edited region is rendered: the one neural vocoder,
    // PC-NSF-HiFiGAN (batch 7 added it as the first of two engines;
    // batch 8 removed the second, leaving this single radio). The
    // member name tracks the enum, the button text is what the user
    // reads. The batch 4 pitch-shift radio group that used to sit
    // under these is gone with the routes it served; the DSP stage
    // itself stays dormant in the synthesizer.
    RadioButton vocoderEngineToggle;

    juce::Label renderDeviceLabel;
    ComboSelectionButton renderDeviceButton;

    juce::Label referenceLabel;
    SliderBox referenceSlider { "Pitch Reference" };

    // Batch 2 (U7): project-wide faders. Pitch % and formant live in the
    // Pitch card under the drag-snap row; length % lives in the Time card.

    StyledToggleButton snapToSemitonesToggle;
    CompactSelectionButton dragSnapModeButton;

    RadioButton beatsTimelineToggle;
    RadioButton timeTimelineToggle;
    juce::Label timelineBeatLabel;
    CompactSelectionButton timelineBeatButton { "4/4" };
    juce::Label timelineTempoLabel;
    SliderBox timelineTempoSlider { "Tempo" };
    juce::Label timelineGridLabel;
    CompactSelectionButton timelineGridButton { "1/4" };
    StyledToggleButton timelineSnapCycleToggle;
    MacroSlider brightnessSlider;


    int selectedScaleRootNote = 0;
    ScaleMode selectedScaleMode = ScaleMode::Major;
    ScaleMode lastNonChromaticMode = ScaleMode::Major;
    bool snapToSemitones = true;
    DragSnapMode dragSnapMode = DragSnapMode::Chromatic;
    int pitchReferenceHz = 440;
    TimelineDisplayMode timelineDisplayMode = TimelineDisplayMode::Time;
    int timelineBeatNumerator = 4;
    int timelineBeatDenominator = 4;
    double timelineTempoBpm = 120.0;
    TimelineGridDivision timelineGridDivision = TimelineGridDivision::Quarter;
    bool timelineSnapCycle = false;
    double uiBrightnessPercent = 100.0;
    SynthesisEngineType synthesisEngine = defaultSynthesisEngineType();
    AiResynthesisSupport aiSupport = AiResynthesisSupport::Accelerated;

    juce::StringArray renderDeviceNames;
    int renderDeviceIndex = 0;
    bool renderDeviceRowVisible = false;


    juce::Label renderStatusLabel;
    RenderStatus renderStatus = RenderStatus::None;
    SynthesisEngineType renderStatusEngine = defaultSynthesisEngineType();
    juce::String renderStatusDetail;
    void refreshRenderStatusText();

    // Declared last so it is torn down before the widgets it refreshes.
    LocalisationWatcher languageWatcher{[this]
                                        {
                                            refreshLocalisedText();
                                            resized();
                                            repaint();
                                        }};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ParameterPanel)
};
