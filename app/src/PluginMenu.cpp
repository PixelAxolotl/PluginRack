#include "PluginMenu.h"

#include "PluginLibrary.h"
#include "SafeMode.h"
#include "Theme.h"

#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>

namespace {

// One chooser at a time: the menu only ever opens one, and JUCE wants the
// chooser to outlive its async callback.
std::unique_ptr<juce::FileChooser> activeChooser;

using ChooseCallback = std::function<void(const juce::File&, int uniqueId)>;

struct Entry {
    juce::String label;
    juce::File file;
    // Which class inside the bundle this row stands for. A bundle can expose
    // several processors, so the path alone does not identify the plugin.
    int uniqueId = 0;
};

struct Vendor {
    juce::String name;
    std::vector<Entry> entries;
};

bool caseInsensitiveLess(const juce::String& a, const juce::String& b) {
    return a.compareIgnoreCase(b) < 0;
}

void addFormatBranch(juce::PopupMenu& menu, const juce::String& format,
                     const juce::Array<juce::PluginDescription>& plugins,
                     const ChooseCallback& onChoose) {
    std::vector<Vendor> vendors;
    for (const auto& description : plugins) {
        const auto vendorName = PluginLibrary::vendorNameFor(description);
        auto vendor = std::find_if(vendors.begin(), vendors.end(),
                                   [&vendorName](const Vendor& candidate) {
                                       return candidate.name.equalsIgnoreCase(vendorName);
                                   });
        if (vendor == vendors.end()) {
            vendors.push_back({vendorName, {}});
            vendor = std::prev(vendors.end());
        }
        vendor->entries.push_back(
            {PluginLibrary::displayNameFor(description),
             juce::File(description.fileOrIdentifier), description.uniqueId});
    }

    std::sort(vendors.begin(), vendors.end(), [](const Vendor& a, const Vendor& b) {
        return caseInsensitiveLess(a.name, b.name);
    });

    juce::PopupMenu formatMenu;
    for (auto& vendor : vendors) {
        std::sort(vendor.entries.begin(), vendor.entries.end(),
                  [](const Entry& a, const Entry& b) {
                      if (a.label.compareIgnoreCase(b.label) != 0)
                          return caseInsensitiveLess(a.label, b.label);
                      return caseInsensitiveLess(a.file.getFullPathName(),
                                                 b.file.getFullPathName());
                  });

        juce::PopupMenu vendorMenu;
        juce::StringArray usedLabels;
        for (const auto& entry : vendor.entries) {
            // Two builds of the same plugin must stay tellable apart.
            auto label = entry.label;
            for (int suffix = 2; usedLabels.contains(label); ++suffix)
                label = entry.label + " (" + juce::String(suffix) + ")";
            usedLabels.add(label);
            vendorMenu.addItem(label, true, false,
                               [onChoose, file = entry.file, uniqueId = entry.uniqueId] {
                                   onChoose(file, uniqueId);
                               });
        }
        formatMenu.addSubMenu(vendor.name, vendorMenu);
    }

    menu.addSubMenu(format, formatMenu);
}

void addPluginBranches(juce::PopupMenu& menu,
                       const juce::Array<juce::PluginDescription>& plugins,
                       const ChooseCallback& onChoose) {
    juce::StringArray formats;
    for (const auto& description : plugins)
        formats.addIfNotAlreadyThere(description.pluginFormatName.isNotEmpty()
                                         ? description.pluginFormatName
                                         : juce::String("Plugins"));

    if (formats.isEmpty()) {
        menu.addItem("No plugins found", false, false, nullptr);
        return;
    }

    formats.sort(true);
    for (const auto& format : formats) {
        juce::Array<juce::PluginDescription> ofFormat;
        for (const auto& description : plugins)
            if ((description.pluginFormatName.isNotEmpty()
                     ? description.pluginFormatName
                     : juce::String("Plugins")) == format)
                ofFormat.add(description);
        addFormatBranch(menu, format, ofFormat, onChoose);
    }
}

// First-launch progress row: sits above the plugin branches while the
// library is still walking folders, so the empty menu explains itself.
void addScanProgressRow(juce::PopupMenu& menu) {
    auto& library = PluginLibrary::getInstance();
    if (!library.isScanning()) return;
    menu.addItem("Scanning plugins... " + library.getStatusText(), false, false, [] {});
}

void reopenMenu(juce::Component::SafePointer<juce::Component> anchor, ChooseCallback onChoose,
                PluginMenu::BuiltInCallback onBuiltIn = {}) {
    juce::MessageManager::callAsync(
        [anchor, onChoose = std::move(onChoose), onBuiltIn = std::move(onBuiltIn)]() mutable {
            if (anchor == nullptr) return;
            PluginMenu::showAddPluginMenu(*anchor, std::move(onChoose), std::move(onBuiltIn));
        });
}

// Adding a folder starts a background scan, so a menu reopened right away can
// only show the catalogue from before it. This listener reopens the picker
// once that scan finishes, which is when the new folder's plugins exist.
// PluginLibrary clears `scanning` and broadcasts on the message thread, so a
// plain ChangeListener is enough.
class ScanRefresh final : public juce::ChangeListener {
public:
    static ScanRefresh& getInstance() {
        // Deliberately leaked: it has to outlive the shutdown-time teardown of
        // the library it listens to, and it is idle between scans.
        static auto* instance = new ScanRefresh();
        return *instance;
    }

    void refreshWhenScanFinishes(juce::Component::SafePointer<juce::Component> anchor,
                                 ChooseCallback onChoose,
                                 PluginMenu::BuiltInCallback onBuiltIn = {}) {
        pendingAnchor = anchor;
        pendingChoose = std::move(onChoose);
        pendingBuiltIn = std::move(onBuiltIn);
        if (!listening) {
            PluginLibrary::getInstance().addChangeListener(this);
            listening = true;
        }
    }

    // The shown menu was dismissed without picking an item: drop the pending
    // reopen so a finishing scan does not pop the menu back up uninvited.
    void menuClosed() { clearPending(); }

private:
    void changeListenerCallback(juce::ChangeBroadcaster*) override {
        if (pendingAnchor == nullptr || !pendingAnchor->isShowing()) {
            clearPending();
            return;
        }
        if (PluginLibrary::getInstance().isScanning()) return;
        auto anchor = pendingAnchor;
        auto onChoose = std::move(pendingChoose);
        auto onBuiltIn = std::move(pendingBuiltIn);
        clearPending();
        PluginMenu::showAddPluginMenu(*anchor, std::move(onChoose), std::move(onBuiltIn));
    }

    void clearPending() {
        pendingAnchor = nullptr;
        pendingChoose = nullptr;
        pendingBuiltIn = nullptr;
        if (listening) {
            PluginLibrary::getInstance().removeChangeListener(this);
            listening = false;
        }
    }

    juce::Component::SafePointer<juce::Component> pendingAnchor;
    ChooseCallback pendingChoose;
    PluginMenu::BuiltInCallback pendingBuiltIn;
    bool listening = false;
};

// First-launch scan: the menu is built with whatever the library has right
// now (nothing on a fresh launch), then rebuilt once when that first scan
// finishes. Armed only by showAddPluginMenu when it starts the first scan;
// rescan/add-folder flows keep using ScanRefresh above.
class FirstScanRefresh final : public juce::ChangeListener {
public:
    static void watch(juce::Component::SafePointer<juce::Component> anchor,
                      ChooseCallback onChoose,
                      PluginMenu::BuiltInCallback onBuiltIn) {
        cancel();
        auto* refresh = new FirstScanRefresh();
        refresh->anchor = anchor;
        refresh->onChoose = std::move(onChoose);
        refresh->onBuiltIn = std::move(onBuiltIn);
        PluginLibrary::getInstance().addChangeListener(refresh);
        getSlot().reset(refresh);
    }

    // Fired by the shown menu's showMenuAsync callback: the user dismissed
    // the menu or picked something before the scan finished, so never reshow.
    static void onMenuClosed() {
        auto& slot = getSlot();
        if (slot != nullptr && !slot->reshown) cancel();
    }

    static void cancel() {
        auto& slot = getSlot();
        if (slot != nullptr) {
            PluginLibrary::getInstance().removeChangeListener(slot.get());
            slot.reset();
        }
    }

private:
    void changeListenerCallback(juce::ChangeBroadcaster*) override {
        auto& library = PluginLibrary::getInstance();
        if (anchor == nullptr) {
            cancel();
            return;
        }
        // Still walking folders, or a broadcast unrelated to the first scan.
        if (library.isScanning() || !library.hasScanned()) return;
        // First scan done: rebuild once with the fresh catalogue.
        reshown = true;
        auto anchorCopy = anchor;
        auto choose = std::move(onChoose);
        auto builtIn = std::move(onBuiltIn);
        // Remove the listener BEFORE the programmatic dismiss: that dismiss
        // fires the old menu's async callback, and onMenuClosed must no-op.
        cancel();
        juce::PopupMenu::dismissAllActiveMenus();
        PluginMenu::showAddPluginMenu(*anchorCopy, std::move(choose), std::move(builtIn));
    }

    static std::unique_ptr<FirstScanRefresh>& getSlot() {
        static std::unique_ptr<FirstScanRefresh> slot;
        return slot;
    }

    juce::Component::SafePointer<juce::Component> anchor;
    ChooseCallback onChoose;
    PluginMenu::BuiltInCallback onBuiltIn;
    bool reshown = false;
};

void addPluginFolder(juce::Component::SafePointer<juce::Component> anchor, ChooseCallback onChoose,
                     PluginMenu::BuiltInCallback onBuiltIn = {}) {
    activeChooser = std::make_unique<juce::FileChooser>(
        "Add a plugin folder", juce::File::getSpecialLocation(juce::File::userHomeDirectory),
        juce::String());
    activeChooser->launchAsync(
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
        [anchor, onChoose = std::move(onChoose), onBuiltIn = std::move(onBuiltIn)](
            const juce::FileChooser& chooser) mutable {
            const auto folder = chooser.getResult();
            if (folder == juce::File() || !folder.isDirectory()) return;
            auto& library = PluginLibrary::getInstance();
            library.addExtraFolder(folder);
            // Reopen now (the status row shows the scan running) and again when
            // it finishes, because only then does the menu list the new folder.
            ScanRefresh::getInstance().refreshWhenScanFinishes(anchor, onChoose, onBuiltIn);
            library.rescan(folder);
            reopenMenu(anchor, std::move(onChoose), std::move(onBuiltIn));
        });
}

void browseForFile(ChooseCallback onChoose) {
    activeChooser = std::make_unique<juce::FileChooser>(
        "Select a VST3 plugin", juce::File::getSpecialLocation(juce::File::userHomeDirectory),
        "*.vst3");
    activeChooser->launchAsync(
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [onChoose = std::move(onChoose)](const juce::FileChooser& chooser) mutable {
            const auto file = chooser.getResult();
            if (file == juce::File()) return;
            // Picked by path, so the class inside the bundle is unknown here:
            // 0 asks the loader for the bundle's first class, as before.
            onChoose(file, 0);
        });
}

// The rows that follow the plugin list: what was found, then the folder
// actions, then the file-browser fallback.
void addActionRows(juce::PopupMenu& menu, juce::Component::SafePointer<juce::Component> anchor,
                   const ChooseCallback& onChoose,
                   const PluginMenu::BuiltInCallback& onBuiltIn = {}) {
    auto& library = PluginLibrary::getInstance();
    menu.addSeparator();
    menu.addItem(library.getStatusText(), false, false, nullptr);
    menu.addItem("Add plugin folder...", true, false, [anchor, onChoose, onBuiltIn] {
        addPluginFolder(anchor, onChoose, onBuiltIn);
    });
    menu.addItem("Rescan plugin folders", true, false, [anchor, onChoose, onBuiltIn] {
        ScanRefresh::getInstance().refreshWhenScanFinishes(anchor, onChoose, onBuiltIn);
        PluginLibrary::getInstance().rescan();
        reopenMenu(anchor, onChoose, onBuiltIn);
    });
    menu.addItem("Browse...", true, false, [onChoose] { browseForFile(onChoose); });
}

class PluginSearchPanel final : public juce::Component,
                                private juce::ListBoxModel,
                                private juce::KeyListener {
public:
    PluginSearchPanel(juce::Array<juce::PluginDescription> plugins, ChooseCallback onChoose)
        : plugins_(std::move(plugins)), onChoose_(std::move(onChoose)) {
        editor_.setTextToShowWhenEmpty("Plugin or vendor name", theme::dim());
        editor_.setTitle("Search plugins");
        editor_.onTextChange = [this] { filter(); };
        editor_.onReturnKey = [this] { choose(list_.getSelectedRow()); };
        editor_.onEscapeKey = [this] { dismiss(); };
        editor_.addKeyListener(this);
        addAndMakeVisible(editor_);
        list_.setModel(this);
        list_.setRowHeight(24);
        list_.setColour(juce::ListBox::backgroundColourId, theme::panel());
        list_.setTitle("Matching plugins");
        addAndMakeVisible(list_);
        setSize(340, 360);
        filter();
    }

    ~PluginSearchPanel() override {
        editor_.removeKeyListener(this);
        list_.setModel(nullptr);
    }

    void resized() override {
        auto area = getLocalBounds().reduced(6);
        editor_.setBounds(area.removeFromTop(28));
        area.removeFromTop(6);
        list_.setBounds(area);
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(theme::panel());
        if (!matches_.isEmpty()) return;
        g.setColour(theme::dim());
        g.setFont(theme::ui::captionFont());
        g.drawText("No plugin matches", list_.getBounds(), juce::Justification::centred);
    }

    void parentHierarchyChanged() override {
        if (isShowing()) editor_.grabKeyboardFocus();
    }

private:
    int getNumRows() override { return matches_.size(); }

    void paintListBoxItem(int row, juce::Graphics& g, int width, int height,
                          bool selected) override {
        if (!juce::isPositiveAndBelow(row, matches_.size())) return;
        const auto& plugin = matches_.getReference(row);
        const auto face = selected ? theme::violet() : theme::panel();
        g.fillAll(face);
        auto area = juce::Rectangle<int>(width, height).reduced(6, 0);
        g.setFont(theme::ui::captionFont());
        g.setColour(selected ? theme::onAccent(face) : theme::dim());
        g.drawText(PluginLibrary::vendorNameFor(plugin), area.removeFromRight(width / 3),
                   juce::Justification::centredRight, true);
        g.setColour(selected ? theme::onAccent(face) : theme::text());
        g.drawText(PluginLibrary::displayNameFor(plugin), area,
                   juce::Justification::centredLeft, true);
    }

    juce::String getNameForRow(int row) override {
        return juce::isPositiveAndBelow(row, matches_.size())
                   ? PluginLibrary::displayNameFor(matches_.getReference(row))
                   : juce::String();
    }

    void listBoxItemClicked(int row, const juce::MouseEvent&) override { choose(row); }
    void returnKeyPressed(int row) override { choose(row); }

    // The list follows the arrow keys while the text box keeps the focus.
    bool keyPressed(const juce::KeyPress& key, juce::Component*) override {
        const int step = key == juce::KeyPress::downKey ? 1 : key == juce::KeyPress::upKey ? -1 : 0;
        if (step == 0 || matches_.isEmpty()) return false;
        list_.selectRow(juce::jlimit(0, matches_.size() - 1, list_.getSelectedRow() + step));
        return true;
    }

    void filter() {
        matches_.clearQuick();
        for (const auto& plugin : plugins_)
            if (PluginMenu::matchesSearch(plugin, editor_.getText())) matches_.add(plugin);
        list_.updateContent();
        if (!matches_.isEmpty()) list_.selectRow(0);
        list_.setVisible(!matches_.isEmpty());
        list_.repaint();
        repaint();
    }

    void choose(int row) {
        if (!juce::isPositiveAndBelow(row, matches_.size()) || !onChoose_) return;
        const juce::File file(matches_.getReference(row).fileOrIdentifier);
        const int uniqueId = matches_.getReference(row).uniqueId;
        // Taken out first: a double click must not add the plugin twice.
        const auto onChoose = std::exchange(onChoose_, nullptr);
        dismiss();
        onChoose(file, uniqueId);
    }

    void dismiss() {
        if (auto* box = findParentComponentOfClass<juce::CallOutBox>()) box->dismiss();
    }

    juce::Array<juce::PluginDescription> plugins_;
    juce::Array<juce::PluginDescription> matches_;
    ChooseCallback onChoose_;
    juce::TextEditor editor_;
    juce::ListBox list_;
};

void openSearch(juce::Component::SafePointer<juce::Component> anchor, const ChooseCallback& onChoose) {
    if (anchor == nullptr) return;
    juce::CallOutBox::launchAsynchronously(
        PluginMenu::createSearchPanel(PluginLibrary::getInstance().getPlugins(), onChoose),
        anchor->getScreenBounds(), nullptr);
}

void buildAddPluginMenu(juce::PopupMenu& menu,
                        juce::Component::SafePointer<juce::Component> anchor,
                        const ChooseCallback& onChoose,
                        const PluginMenu::BuiltInCallback& onBuiltIn) {
    menu.addSectionHeader("ADD PLUGIN");

    // Built-in effects sit above the VST branches so the singleton move is
    // discoverable without leaving the picker. Dynamics id 1 is the
    // compressor and id 2 the gate (the original chain order). Without a
    // callback the submenu would offer items that cannot run.
    juce::PopupMenu builtInMenu;
    if (onBuiltIn) {
    builtInMenu.addItem("EQ", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Eq, 0});
    });
    // Compressor and gate are one object (the Dynamics card): one entry
    // restores or moves both rows together, each still switched on its own.
    builtInMenu.addItem("Comp/Gate", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Dynamics, 1});
    });
    builtInMenu.addItem("Multiband Comp", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Multiband, 1});
    });
    builtInMenu.addItem("De-esser", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::DeEsser, 1});
    });
    builtInMenu.addItem("Limiter", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Limiter, 1});
    });
    builtInMenu.addItem("Feedback Suppressor", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::FeedbackSuppressor, 1});
    });
    builtInMenu.addItem("Spectral Denoiser", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::SpectralDenoiser, 1});
    });
    builtInMenu.addItem("Test Tone Generator", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Generator, 1});
    });
    builtInMenu.addItem("Saturation", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Saturation, 1});
    });
    builtInMenu.addItem("Reverb", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Reverb, 1});
    });
    builtInMenu.addItem("Delay", true, false, [onBuiltIn] {
        onBuiltIn({pluginrack::ChainItemType::Delay, 1});
    });
    }
    if (onBuiltIn) menu.addSubMenu("Built-In effects", builtInMenu);

    if (!safeMode::allowsPluginScan()) {
        menu.addItem("Plugins disabled in safe mode (this session only)", false, false, nullptr);
        return;
    }
    if (!PluginLibrary::getInstance().getPlugins().isEmpty())
        menu.addItem("Search plugins...", true, false,
                     [anchor, onChoose] { openSearch(anchor, onChoose); });
    addScanProgressRow(menu);
    addPluginBranches(menu, PluginLibrary::getInstance().getPlugins(), onChoose);
    addActionRows(menu, anchor, onChoose, onBuiltIn);
}

} // namespace

namespace PluginMenu {

bool matchesSearch(const juce::PluginDescription& description, const juce::String& query) {
    const auto haystack = PluginLibrary::displayNameFor(description) + " "
                          + PluginLibrary::vendorNameFor(description) + " "
                          + description.pluginFormatName;
    for (const auto& word : juce::StringArray::fromTokens(query, true))
        if (word.isNotEmpty() && !haystack.containsIgnoreCase(word)) return false;
    return true;
}

std::unique_ptr<juce::Component> createSearchPanel(
    juce::Array<juce::PluginDescription> plugins,
    std::function<void(const juce::File&, int)> onChoose) {
    return std::make_unique<PluginSearchPanel>(std::move(plugins), std::move(onChoose));
}

void showAddPluginMenu(juce::Component& anchor, std::function<void(const juce::File&, int)> onChoose,
                       BuiltInCallback onBuiltIn) {
    auto& library = PluginLibrary::getInstance();
    // First click after launch: the cache is loaded, but a library that was
    // never scanned still needs one so the menu has something to show.
    bool startedFirstScan = false;
    if (safeMode::allowsPluginScan() && !library.hasScanned() && !library.isScanning()) {
        library.beginBackgroundScan();
        startedFirstScan = true;
    }

    const juce::Component::SafePointer<juce::Component> safeAnchor(&anchor);

    // Rebuild once when the scan this call started finishes, so the open menu
    // fills in. The menu's own close callback disarms this if the user
    // dismisses or picks first. An already-scanned library never arms it.
    if (startedFirstScan && library.isScanning())
        FirstScanRefresh::watch(safeAnchor, onChoose, onBuiltIn);

    juce::PopupMenu menu;
    buildAddPluginMenu(menu, safeAnchor, std::move(onChoose), std::move(onBuiltIn));

    menu.showMenuAsync(juce::PopupMenu::Options()
                           .withTargetComponent(anchor)
                           .withMinimumWidth(260),
                       [](int result) {
                           FirstScanRefresh::onMenuClosed();
                           // A picked item may have armed a scan-finished
                           // reopen; only a plain dismissal disarms it.
                           if (result == 0) ScanRefresh::getInstance().menuClosed();
                       });
}

} // namespace PluginMenu
