#pragma once

#include <JuceHeader.h>

#include <cstddef>
#include <vector>

class LevelMeter;

// One 30 Hz clock shared by every meter a view owns. A full rig builds well
// over a hundred meters, and a timer in each of them meant that many
// independent wake-ups on the message thread for a single refresh pass.
//
// Registration happens only on the message thread, which is also where
// tick() runs, so the meter list needs no locking.
class MeterTicker final : private juce::Timer {
public:
    MeterTicker() = default;
    ~MeterTicker() override;

    void add(LevelMeter& meter);
    void remove(LevelMeter& meter);
    void tickShowing();

private:
    void timerCallback() override;

    std::vector<LevelMeter*> meters;

    JUCE_DECLARE_NON_COPYABLE(MeterTicker)
};
