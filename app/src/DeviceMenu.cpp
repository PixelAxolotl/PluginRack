#include "DeviceMenu.h"

#include "DeviceNames.h"

#include <algorithm>
#include <filesystem>
#include <string>

#include <pluginrack/RecordingScanner.h>

namespace {
const juce::String kSystemDefault = systemDefaultDeviceName();
const juce::String kNone = silentDeviceName();

std::filesystem::path toFsPath(const juce::File& file) {
    return std::filesystem::path(std::wstring(file.getFullPathName().toWideCharPointer()));
}

juce::File toJuceFile(const std::filesystem::path& path) {
    return juce::File(juce::String(path.wstring().c_str()));
}

juce::File canonicalTrack(const juce::File& file) {
    if (file == juce::File()) return file;
    return toJuceFile(pluginrack::canonicalTrackFile(toFsPath(file)));
}

void addRecordingSubmenu(juce::PopupMenu& menu, const DeviceMenu::RecordingChoices& choices) {
    juce::PopupMenu recording;
    const auto onBrowse = choices.onBrowse;
    const auto onChooseFile = choices.onChooseFile;
    recording.addItem("Choose file...", static_cast<bool>(onBrowse), false,
                      [onBrowse] { if (onBrowse) onBrowse(); });
    const auto currentCanonical =
        choices.currentFile.isNotEmpty()
            ? canonicalTrack(juce::File(choices.currentFile)).getFullPathName()
            : juce::String();
    if (!choices.takes.isEmpty() || choices.stillReading) {
        recording.addSeparator();
        recording.addSectionHeader("RECORDED TAKES");
        if (choices.stillReading)
            recording.addItem("Reading the takes - open again", false, false, [] {});
        for (const auto& take : choices.takes) {
            juce::Array<juce::File> files;
            juce::StringArray seen;
            const auto rawFiles = take.findChildFiles(juce::File::findFiles, false, "*.wav");
            for (const auto& raw : rawFiles) {
                const juce::File canonical = canonicalTrack(raw);
                const auto key = canonical.getFullPathName().toLowerCase();
                if (seen.contains(key)) continue;
                seen.add(key);
                files.add(canonical);
            }
            if (files.isEmpty()) continue;
            std::sort(files.begin(), files.end(), [](const juce::File& a, const juce::File& b) {
                const int order = a.getFileName().compareNatural(b.getFileName());
                return order != 0 ? order < 0
                                  : a.getFullPathName().compareNatural(b.getFullPathName()) < 0;
            });
            juce::PopupMenu takeMenu;
            for (const auto& file : files) {
                takeMenu.addItem(file.getFileNameWithoutExtension(), static_cast<bool>(onChooseFile),
                                 file.getFullPathName().equalsIgnoreCase(currentCanonical),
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
