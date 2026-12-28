#include "PluginKnobWatcher.h"

#include "ParameterEvents.h"
#include "SliderTouch.h"

PluginKnobWatcher::~PluginKnobWatcher() {
    clear();
}

void PluginKnobWatcher::setPlugin(juce::AudioPluginInstance* newInstance) {
    if (newInstance == instance && remoteSetValue == nullptr) return;
    clear();
    instance = newInstance;
    if (instance == nullptr) return;

    for (auto* parameter : instance->getParameters()) {
        parameters.push_back(parameter);
        if (parameter != nullptr) parameter->addListener(this);
    }
}

void PluginKnobWatcher::setRemote(std::vector<RemoteParameter> descriptors,
                                   std::function<void(int, float)> setValue) {
    clear();
    remoteParameters = std::move(descriptors);
    remoteValues.assign(remoteParameters.size(), 0.0f);
    remoteTexts.assign(remoteParameters.size(), juce::String());
    for (std::size_t i = 0; i < remoteParameters.size(); ++i)
        remoteValues[i] =
            juce::jlimit(0.0f, 1.0f, remoteParameters[i].defaultValue);
    remoteSetValue = std::move(setValue);
}

void PluginKnobWatcher::setRemoteValue(int parameterIndex, float newValue, bool gestureStart,
                                         bool gestureEnd, const juce::String& text) {
    post([parameterIndex, newValue, gestureStart, gestureEnd, text](PluginKnobWatcher& watcher) {
        const int slot = watcher.remoteIndexFor(parameterIndex);
        if (slot < 0) return;
        const auto index = static_cast<std::size_t>(slot);
        watcher.remoteValues[index] = juce::jlimit(0.0f, 1.0f, newValue);
        // Keep the plugin's own text beside the value: the app has no
        // instance to format a normalised value with, so once this is set the
        // strip reads in the plugin's scale ("-6.0 dB", "1.2 kHz"). An empty
        // text leaves the previous one in place, so a gesture-only message
        // does not blank the readout.
        if (text.isNotEmpty() && index < watcher.remoteTexts.size())
            watcher.remoteTexts[index] = text;
        // Our own strip moves must not be mistaken for knob grabs; an incoming
        // editor edit is not ours, but the same window keeps the in-process
        // value fallback below from stealing the target back.
        watcher.shared->suppressUntilMs = juce::Time::getMillisecondCounter() + 300;
        // A gesture release clears the held knob so the next grab can bind a
        // new parameter. Plain value changes never clear it: mid-gesture
        // automation must not steal the strip.
        if (gestureEnd && watcher.gestureIndex == parameterIndex) {
            watcher.gestureIndex = -1;
            return;
        }
        if (!gestureStart) return;
        // Another knob is already held: this gesture belongs to a parameter
        // the plugin linked to it, not to a knob the user grabbed.
        if (watcher.gestureIndex >= 0) return;
        if (slider_touch::isDriving()) return;
        watcher.gestureIndex = parameterIndex;
        watcher.bindRemote(parameterIndex);
    });
}

void PluginKnobWatcher::resetRemoteGesture() {
    post([](PluginKnobWatcher& watcher) { watcher.gestureIndex = -1; });
}

int PluginKnobWatcher::remoteIndexFor(int parameterIndex) const {    for (std::size_t i = 0; i < remoteParameters.size(); ++i)
        if (remoteParameters[i].index == parameterIndex) return static_cast<int>(i);
    return -1;
}

void PluginKnobWatcher::bindRemote(int parameterIndex) {
    const int slot = remoteIndexFor(parameterIndex);
    if (slot < 0 || remoteSetValue == nullptr) return;

    auto state = shared;
    // The dial closures read this watcher's vectors through the alive token:
    // clear() flips it and drops the vectors, so a stale dial goes inert
    // instead of indexing a moved-from vector.
    slider_touch::Dial dial;
    const auto& descriptor = remoteParameters[static_cast<std::size_t>(slot)];
    dial.name = descriptor.name.trim();
    if (dial.name.isEmpty()) dial.name = "Plugin Knob";
    dial.getProportion = [state, this, slot] {
        if (!state->alive) return 0.0;
        if (slot < 0 || static_cast<std::size_t>(slot) >= remoteValues.size()) return 0.0;
        return juce::jlimit(0.0, 1.0, static_cast<double>(remoteValues[static_cast<std::size_t>(slot)]));
    };
    dial.setProportion = [state, this, parameterIndex](double proportion) {
        if (!state->alive) return;
        if (remoteSetValue == nullptr) return;
        // Our own move: keep it from being mistaken for a knob grab.
        state->suppressUntilMs = juce::Time::getMillisecondCounter() + 300;
        remoteSetValue(parameterIndex, static_cast<float>(juce::jlimit(0.0, 1.0, proportion)));
    };
    dial.getText = [state, this, slot] {
        if (!state->alive) return juce::String("--");
        if (slot < 0 || static_cast<std::size_t>(slot) >= remoteValues.size())
            return juce::String("--");
        const auto index = static_cast<std::size_t>(slot);
        // The plugin's own text when it has relayed any, else the normalised
        // value as a bare number.
        if (index < remoteTexts.size() && remoteTexts[index].isNotEmpty())
            return remoteTexts[index];
        return juce::String(remoteValues[index], 2);
    };
    dial.defaultProportion =
        juce::jlimit(0.0, 1.0, static_cast<double>(descriptor.defaultValue));

    int steps = descriptor.numSteps;
    if (steps < 2 || steps >= 1000000) steps = 0;
    dial.numSteps = steps;
    dial.steps = steps;
    dial.numStates = steps;
    dial.stateCount = steps;
    dial.states = steps;
    dial.interval = (steps > 1) ? (1.0 / static_cast<double>(steps - 1)) : 0.0;
    dial.getNumSteps = [state, steps] {
        if (!state->alive) return 0;
        return steps;
    };

    slider_touch::recordDial(std::move(dial));
}

void PluginKnobWatcher::clear() {
    // Detach first: the parameters belong to the processor, so this listener
    // relationship must not outlive it.
    for (auto* parameter : parameters)
        if (parameter != nullptr) parameter->removeListener(this);
    parameters.clear();
    instance = nullptr;
    remoteParameters.clear();
    remoteValues.clear();
    remoteTexts.clear();
    remoteSetValue = nullptr;

    shared->alive = false; // any dial still pointing at a parameter goes inert
    shared = std::make_shared<Shared>();
    gestureIndex = -1;
    slider_touch::clear();
}

void PluginKnobWatcher::post(std::function<void(PluginKnobWatcher&)> action) {
    // Gestures arrive on the plugin's UI thread and value changes can arrive on
    // the audio thread; the strip lives on the message thread.
    auto state = shared;
    juce::MessageManager::callAsync([state, this, action = std::move(action)] {
        if (state->alive) action(*this);
    });
}

juce::AudioProcessorParameter* PluginKnobWatcher::parameterForIndex(int index) const {
    if (index < 0) return nullptr;
    if (index < static_cast<int>(parameters.size())) {
        if (auto* parameter = parameters[static_cast<std::size_t>(index)])
            if (parameter->getParameterIndex() == index) return parameter;
    }
    for (auto* parameter : parameters)
        if (parameter != nullptr && parameter->getParameterIndex() == index) return parameter;
    return nullptr;
}

void PluginKnobWatcher::parameterGestureChanged(int parameterIndex, bool gestureIsStarting) {
    post([parameterIndex, gestureIsStarting](PluginKnobWatcher& watcher) {
        if (gestureIsStarting) {
            // Another knob is already held: this gesture belongs to a parameter
            // the plugin linked to it, not to a knob the user grabbed.
            if (watcher.gestureIndex >= 0) return;
            if (slider_touch::isDriving()) return;
            watcher.gestureIndex = parameterIndex;
            watcher.bind(parameterIndex);
        } else if (watcher.gestureIndex == parameterIndex) {
            watcher.gestureIndex = -1;
        }
    });
}

void PluginKnobWatcher::parameterValueChanged(int parameterIndex, float) {
    // Fallback for plugins that never report a gesture. While a knob is held
    // its gesture owns the strip, and edits made by the strip itself are
    // suppressed so a plugin's linked parameters cannot steal the target. A
    // moving meter would steal it on every block.
    if (instance != nullptr && isMeterTick(*instance, parameterIndex)) return;
    post([parameterIndex](PluginKnobWatcher& watcher) {
        if (watcher.gestureIndex >= 0) return;
        if (slider_touch::isDriving()) return;
        if (juce::Time::getMillisecondCounter() < watcher.shared->suppressUntilMs) return;
        watcher.bind(parameterIndex);
    });
}

void PluginKnobWatcher::bind(int parameterIndex) {
    auto* parameter = parameterForIndex(parameterIndex);
    if (parameter == nullptr) return;

    auto state = shared;
    slider_touch::Dial dial;
    dial.name = parameter->getName(48).trim();
    if (dial.name.isEmpty()) dial.name = "Plugin Knob";
    dial.getProportion = [state, parameter] {
        if (!state->alive) return 0.0;
        return juce::jlimit(0.0, 1.0, static_cast<double>(parameter->getValue()));
    };
    dial.setProportion = [state, parameter](double proportion) {
        if (!state->alive) return;
        // Our own move: keep it from being mistaken for a knob grab.
        state->suppressUntilMs = juce::Time::getMillisecondCounter() + 300;
        parameter->setValueNotifyingHost(static_cast<float>(juce::jlimit(0.0, 1.0, proportion)));
    };
    dial.getText = [state, parameter] {
        if (!state->alive) return juce::String("--");
        return parameter->getText(parameter->getValue(), 24);
    };
    // VST3 reports each parameter's default alongside its info, and JUCE keeps
    // it on the AudioProcessorParameter.
    dial.defaultProportion =
        juce::jlimit(0.0, 1.0, static_cast<double>(parameter->getDefaultValue()));

    // Stepped/discrete parameters (toggles, mode switches, ...) get their state
    // count so the touch-and-slide strip can snap onto their positions.
    int steps = parameter->getNumSteps();
    if (steps < 2 || steps >= 1000000) steps = 0;
    dial.numSteps = steps;
    dial.steps = steps;
    dial.numStates = steps;
    dial.stateCount = steps;
    dial.states = steps;
    dial.interval = (steps > 1) ? (1.0 / static_cast<double>(steps - 1)) : 0.0;
    dial.getNumSteps = [state, parameter] {
        if (!state->alive) return 0;
        int n = parameter->getNumSteps();
        if (n < 2 || n >= 1000000) return 0;
        return n;
    };

    slider_touch::recordDial(std::move(dial));
}
