#pragma once

#include <JuceHeader.h>

#include <memory>
#include <vector>

// Follows the knobs the user grabs inside a VST's own editor window so the
// rack's TOUCH AND SLIDE strip can drive them.
//
// A plugin's UI lives in its own native child window, so JUCE never sees those
// clicks. What it does see is the parameter gesture: VST3 plugins call
// beginEdit() as soon as a knob is grabbed (before any movement), and JUCE
// forwards that to AudioProcessorParameter::Listener. That makes a plain touch
// register the knob immediately; the value-change callback is only a fallback
// for plugins that never send gestures.
class PluginKnobWatcher final : private juce::AudioProcessorParameter::Listener {
public:
    PluginKnobWatcher() = default;
    ~PluginKnobWatcher() override;

    // The instance is not owned here: call clear() before it is destroyed.
    void setPlugin(juce::AudioPluginInstance* instance);
    // Remote mode for an isolated editor: there is no in-process instance, so
    // the descriptors come from PluginHost::requestParameterInfo and user
    // edits leave through setValue instead of an AudioProcessorParameter*.
    // Replaces any in-process binding; clear() drops both modes.
    struct RemoteParameter {
        int index = 0;
        juce::String name;
        float defaultValue = 0.5f;
        int numSteps = 0;
    };
    void setRemote(std::vector<RemoteParameter> parameters,
                   std::function<void(int, float)> setValue);
    // Applies an edit the isolated editor made without firing the setValue
    // callback (that would echo the editor's own change back into it). The
    // touch strip polls the stored value, so it follows the editor. With
    // gestureStart the parameter also becomes the strip's target, like a grab;
    // gestureEnd releases it so a later grab can bind a new parameter. `text`
    // is the plugin's own display string for this value: the app holds no
    // instance for an isolated editor, so this is the only way the strip can
    // show the plugin's scale instead of the normalised 0..1 value.
    void setRemoteValue(int parameterIndex, float newValue, bool gestureStart = false,
                        bool gestureEnd = false, const juce::String& text = {});
    // Releases a held remote gesture without touching the stored values. The
    // host calls it through the gesture-reset observer when a UI gap proves an
    // edit was lost: the lost message may be the gesture end itself, and
    // without this the strip would stay bound to a released knob forever.
    void resetRemoteGesture();
    void clear();

private:
    struct Shared {
        bool alive = true;
        juce::uint32 suppressUntilMs = 0;
    };

    void parameterValueChanged(int parameterIndex, float newValue) override;
    void parameterGestureChanged(int parameterIndex, bool gestureIsStarting) override;

    void post(std::function<void(PluginKnobWatcher&)> action);
    juce::AudioProcessorParameter* parameterForIndex(int index) const;
    void bind(int parameterIndex);

    juce::AudioPluginInstance* instance = nullptr; // never owned
    std::vector<juce::AudioProcessorParameter*> parameters;
    // Remote mode: descriptors for the isolated editor's parameters, the last
    // values the editor reported, and where user edits go. Empty setValue
    // means the in-process path above is active.
    std::vector<RemoteParameter> remoteParameters;
    std::vector<float> remoteValues;
    // The plugin's own display text per parameter, as last relayed by the
    // editor. Empty until an edit arrives, which is when the strip falls back
    // to the plain number.
    std::vector<juce::String> remoteTexts;
    std::function<void(int, float)> remoteSetValue;
    int remoteIndexFor(int parameterIndex) const;
    void bindRemote(int parameterIndex);
    int gestureIndex = -1; // >= 0 while a knob is held in the plugin's own UI
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PluginKnobWatcher)
};
