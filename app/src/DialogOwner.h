#pragma once

#include <JuceHeader.h>

namespace dialogs {

// Puts a pop-up inside the app window it blocks. As a window of its own on
// Linux it can end up behind the app, which then ignores every click and looks
// frozen; WSLg ignores the usual owner hint. Call before the pop-up is shown.
// Does nothing on other platforms.
void attachToAppWindow(juce::AlertWindow&);

} // namespace dialogs
