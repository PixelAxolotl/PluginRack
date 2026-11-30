#include "MeterTicker.h"

#include <algorithm>

#include "LevelMeter.h"

MeterTicker::~MeterTicker() {
    stopTimer();
}

void MeterTicker::add(LevelMeter& meter) {
    meters.push_back(&meter);
    if (!isTimerRunning()) {
        startTimerHz(30);
    }
}

void MeterTicker::remove(LevelMeter& meter) {
    meters.erase(std::remove(meters.begin(), meters.end(), &meter), meters.end());
    if (meters.empty()) {
        stopTimer();
    }
}

void MeterTicker::timerCallback() {
    // Indexed, not range-for: a tick never destroys a meter, but re-reading the
    // size each pass costs nothing and keeps a removal from invalidating the
    // iterator. No copy, so the 30 Hz pass stays allocation-free.
    for (std::size_t i = 0; i < meters.size(); ++i) {
        meters[i]->tick();
    }
}
