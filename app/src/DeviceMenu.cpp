#include "DeviceMenu.h"

#include "DeviceNames.h"

#include <algorithm>

namespace {
const juce::String kSystemDefault = systemDefaultDeviceName();
const juce::String kNone = silentDeviceName();

void addRecordingSubmenu(juce::PopupMenu& menu, const DeviceMenu::RecordingChoices& choices) {
    juce::PopupMenu recording;
    const auto onBrowse = choices.onBrowse;
    const auto onChooseFile = choices.onChooseFile;
    recording.addItem("Choose file...", static_cast<bool>(onBrowse), false,
                      [onBrowse] { if (onBrowse) onBrowse(); });
    if (!choices.takes.isEmpty()) {
        recording.addSeparator();
        recording.addSectionHeader("RECORDED TAKES");
        for (const auto& take : choices.takes) {
            juce::Array<juce::File> files =
                take.findChildFiles(juce::File::findFiles, false, "*.wav");
            if (files.isEmpty()) continue;
            std::sort(files.begin(), files.end(), [](const juce::File& a, const juce::File& b) {
                return a.getFileName().compareNatural(b.getFileName()) < 0;
            });
            juce::PopupMenu takeMenu;
            for (const auto& file : files) {
                takeMenu.addItem(file.getFileNameWithoutExtension(), static_cast<bool>(onChooseFile),
                                 file.getFullPathName() == choices.currentFile,
                                 [onChooseFile, file] { if (onChooseFile) onChooseFile(file); });
            }
            recording.addSubMenu(take.getFileName(), takeMenu);
        }
    }
    menu.addSubMenu("Recording", recording, true, std::unique_ptr<juce::Drawable>(),
                    choices.currentFile.isNotEmpty());
}

void buildMenu(juce::PopupMenu& menu, const juce::String& header,
               const juce::String& current, const juce::StringArray& devices,
               std::function<void(juce::String)> onChoose,
               const DeviceMenu::RecordingChoices* recording) {
    menu.addSectionHeader(header);
    menu.addItem(kSystemDefault, true, current == kSystemDefault,
                 [onChoose] { onChoose(kSystemDefault); });
    menu.addItem(kNone, true, current == kNone && (recording == nullptr || recording->currentFile.isEmpty()),
                 [onChoose] { onChoose(kNone); });
    if (recording != nullptr) addRecordingSubmenu(menu, *recording);
    menu.addSeparator();
    for (const auto& d : devices) {
        menu.addItem(d, true, current == d, [onChoose, d] { onChoose(d); });
    }
#if JUCE_WINDOWS && !JUCE_ASIO
    // ASIO is a compile-time JUCE flag; without it the type can never appear
    // in the list (DeviceStream.cpp only tries ASIO when JUCE_ASIO is set).
    menu.addSeparator();
    menu.addItem(juce::String("ASIO (SDK not installed)"), false, false, [] {});
#endif
}
}

namespace DeviceMenu {
void showDeviceMenu(bool forInput, juce::Component& target, const juce::String& current,
                    const juce::StringArray& devices,
                    std::function<void(juce::String)> onChoose,
                    const RecordingChoices* recording) {
    juce::PopupMenu menu;
    buildMenu(menu, forInput ? "INPUT DEVICES" : "OUTPUT DEVICES", current, devices,
              std::move(onChoose), recording);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(target).withMinimumWidth(240));
}
}
