// UNCOMPILED: app/ is Windows-only and this file was written without a
// toolchain. It mirrors RecordView.

#include "PatchView.h"

#include <algorithm>

namespace {

constexpr int kRowH = 28;
constexpr int kRowGap = 4;
constexpr int kCaptionH = 26;
constexpr int kSectionGap = 18;
constexpr int kMargin = 8;

int centreY(const juce::Rectangle<int>& r) { return r.getCentreY(); }

} // namespace

PatchView::PatchView(AudioEngine& engine)
    : audioEngine(engine) {
    viewport.setViewedComponent(&content, false);
    viewport.setScrollBarsShown(true, false);
    addAndMakeVisible(viewport);
    content.onPaint = [this](juce::Graphics& g) { paintCables(g); };

    theme::ui::styleCombo(takeCombo);
    takeCombo.setTooltip("The take whose files you are patching to channels");
    takeCombo.onChange = [this] {
        const int index = takeCombo.getSelectedId() - 1;
        selectedTake = (index >= 0 && index < takes.size()) ? takes[index] : juce::File();
        signature.clear(); // forces a rebuild of the file rows
        rebuild();
    };
    content.addAndMakeVisible(takeCombo);
}

PatchView::~PatchView() { stopTimer(); }

void PatchView::visibilityChanged() {
    if (isVisible()) {
        signature.clear();
        rebuild();
        startTimerHz(4);
    } else {
        stopTimer();
    }
}

void PatchView::lookAndFeelChanged() { repaint(); }

void PatchView::resized() {
    viewport.setBounds(getLocalBounds());
    layoutRows();
}

void PatchView::paint(juce::Graphics& g) { g.fillAll(theme::bg()); }

juce::String PatchView::computeSignature() const {
    juce::String s;
    for (const auto& e : audioEngine.getRecordArmEntries())
        s << static_cast<int>(e.kind) << ":" << static_cast<int>(e.id) << ":" << e.name << ":"
          << (e.armed ? 1 : 0) << ":" << e.recordName << "\n";
    s << "take=" << selectedTake.getFullPathName() << "\n";
    for (const auto& e : audioEngine.getRecordArmEntries()) {
        if (e.kind != pluginrack::RecordSourceKind::Channel) continue;
        s << audioEngine.getChannelPlaybackState(e.id).file << "\n";
    }
    for (const auto& t : audioEngine.listRecordedTakes()) s << t.getFileName() << ";";
    return s;
}

void PatchView::timerCallback() {
    // A name being typed is committed on Return or focus loss; never rebuild
    // underneath an editor that has the keyboard.
    for (const auto& row : recordRows)
        if (row->fileName.hasKeyboardFocus(true)) return;
    if (computeSignature() != signature) rebuild();
}

void PatchView::rebuild() {
    recordRows.clear();
    playRows.clear();
    channelNodes.clear();
    channelEntries.clear();

    // ---- Record side: every strip, bus and output ----
    const auto entries = audioEngine.getRecordArmEntries();
    for (const auto& e : entries) {
        auto row = std::make_unique<RecordRow>();
        row->entry = e;
        row->arm.setToggleState(e.armed, juce::dontSendNotification);
        row->arm.setTooltip("Record this strip");
        const auto kind = e.kind;
        const auto id = e.id;
        auto* armPtr = &row->arm;
        row->arm.onClick = [this, kind, id, armPtr] {
            audioEngine.setRecordArmed(kind, id, armPtr->getToggleState());
        };
        row->source.setText(e.name, juce::dontSendNotification);
        row->source.setFont(theme::ui::bodyFont());
        row->source.setColour(juce::Label::textColourId, e.armed ? theme::text() : theme::dim());
        row->fileName.setText(e.recordName, juce::dontSendNotification);
        row->fileName.setTextToShowWhenEmpty(e.name, theme::dim());
        row->fileName.setTooltip("File name this strip records under. Leave empty to use the strip name.");
        auto* editorPtr = &row->fileName;
        const auto commit = [this, kind, id, editorPtr] {
            audioEngine.setRecordName(kind, id, editorPtr->getText());
        };
        row->fileName.onReturnKey = commit;
        row->fileName.onFocusLost = commit;
        content.addAndMakeVisible(row->arm);
        content.addAndMakeVisible(row->source);
        content.addAndMakeVisible(row->fileName);
        if (e.kind == pluginrack::RecordSourceKind::Channel) channelEntries.push_back(e);
        recordRows.push_back(std::move(row));
    }

    // ---- Play-back side: the files of one take, and the channels ----
    takes = audioEngine.listRecordedTakes();
    takeCombo.clear(juce::dontSendNotification);
    int select = 0;
    for (int i = 0; i < takes.size(); ++i) {
        takeCombo.addItem(takes[i].getFileName(), i + 1);
        if (takes[i] == selectedTake) select = i + 1;
    }
    if (select == 0 && takes.size() > 0) {
        select = 1;
        selectedTake = takes[0];
    }
    if (takes.isEmpty()) selectedTake = juce::File();
    takeCombo.setSelectedId(select, juce::dontSendNotification);

    for (const auto& e : channelEntries) {
        auto node = std::make_unique<ChannelNode>();
        node->id = e.id;
        node->name = e.name;
        const auto state = audioEngine.getChannelPlaybackState(e.id);
        node->label.setText(e.name + (state.isRecordingSource
                                          ? juce::String("  <- ") + juce::File(state.file).getFileNameWithoutExtension()
                                          : juce::String("  (live input)")),
                            juce::dontSendNotification);
        node->label.setFont(theme::ui::bodyFont());
        node->label.setColour(juce::Label::textColourId, state.isRecordingSource ? theme::text() : theme::dim());
        node->unplug.setVisible(state.isRecordingSource);
        node->unplug.setTooltip("Stop playing a file on this channel and bring back its live input");
        theme::ui::styleButton(node->unplug);
        const auto channelId = e.id;
        node->unplug.onClick = [this, channelId] {
            audioEngine.clearChannelPlayback(channelId, true);
            signature.clear();
            juce::MessageManager::callAsync([safe = juce::Component::SafePointer<PatchView>(this)] {
                if (safe != nullptr) safe->rebuild();
            });
        };
        content.addAndMakeVisible(node->label);
        content.addChildComponent(node->unplug);
        node->unplug.setVisible(state.isRecordingSource);
        channelNodes.push_back(std::move(node));
    }

    if (selectedTake != juce::File()) {
        auto files = selectedTake.findChildFiles(juce::File::findFiles, false, "*.wav");
        std::sort(files.begin(), files.end(), [](const juce::File& a, const juce::File& b) {
            return a.getFileName().compareIgnoreCase(b.getFileName()) < 0;
        });
        for (const auto& file : files) {
            auto row = std::make_unique<PlayRow>();
            row->file = file;
            row->label.setText(file.getFileNameWithoutExtension(), juce::dontSendNotification);
            row->label.setFont(theme::ui::bodyFont());
            row->label.setColour(juce::Label::textColourId, theme::text());
            theme::ui::styleCombo(row->target);
            row->target.addItem("(not linked)", 1);
            int current = 1;
            for (std::size_t i = 0; i < channelEntries.size(); ++i) {
                row->target.addItem(channelEntries[i].name, 100 + static_cast<int>(i));
                if (juce::File(audioEngine.getChannelPlaybackState(channelEntries[i].id).file) == file)
                    current = 100 + static_cast<int>(i);
            }
            row->target.setSelectedId(current, juce::dontSendNotification);
            row->target.setScrollWheelEnabled(false);
            row->target.setTooltip("Channel that plays this file");
            auto* rowPtr = row.get();
            row->target.onChange = [this, rowPtr] { chooseTarget(*rowPtr); };
            content.addAndMakeVisible(row->label);
            content.addAndMakeVisible(row->target);
            playRows.push_back(std::move(row));
        }
    }

    emptyText = {};
    if (recordRows.empty()) emptyText = "No strips yet.";
    signature = computeSignature();
    layoutRows();
    repaint();
}

void PatchView::chooseTarget(PlayRow& row) {
    const int id = row.target.getSelectedId();
    const int targetIndex = id >= 100 ? id - 100 : -1;
    const std::uint32_t targetChannel =
        (targetIndex >= 0 && targetIndex < static_cast<int>(channelEntries.size()))
            ? channelEntries[static_cast<std::size_t>(targetIndex)].id
            : 0;
    // Free the channel that played this file until now (it gets its live
    // input back); the new target is switched straight to the file.
    for (const auto& e : channelEntries) {
        if (e.id == targetChannel) continue;
        if (juce::File(audioEngine.getChannelPlaybackState(e.id).file) == row.file)
            audioEngine.clearChannelPlayback(e.id, true);
    }
    if (targetChannel != 0) {
        const auto error = audioEngine.setChannelPlaybackFile(targetChannel, row.file);
        if (error.isNotEmpty())
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
    }
    signature.clear();
    juce::MessageManager::callAsync([safe = juce::Component::SafePointer<PatchView>(this)] {
        if (safe != nullptr) safe->rebuild();
    });
}

void PatchView::layoutRows() {
    const int width = juce::jmax(300, viewport.getWidth() - viewport.getScrollBarThickness() - 2);
    int y = kMargin;

    recordCaption = {kMargin, y, width - 2 * kMargin, kCaptionH};
    y += kCaptionH;
    const int sourceW = juce::jmax(120, width * 36 / 100);
    const int fileX = width * 58 / 100;
    for (auto& row : recordRows) {
        row->arm.setBounds(kMargin, y, 24, kRowH);
        row->source.setBounds(kMargin + 28, y, sourceW - 28, kRowH);
        row->fileName.setBounds(fileX, y, width - fileX - kMargin - 40, kRowH);
        y += kRowH + kRowGap;
    }
    if (recordRows.empty()) {
        emptyNote = {kMargin, y, width - 2 * kMargin, kRowH};
        y += kRowH;
    } else {
        emptyNote = {};
    }

    y += kSectionGap;
    playCaption = {kMargin, y, width - 2 * kMargin, kCaptionH};
    y += kCaptionH;
    takeCombo.setBounds(kMargin, y, juce::jmin(260, width / 2), kRowH);
    y += kRowH + kRowGap;

    const int fileLabelW = width * 22 / 100;
    const int comboX = kMargin + fileLabelW + 4;
    const int comboW = width * 22 / 100;
    const int nodeX = width * 58 / 100;
    int fy = y;
    for (auto& row : playRows) {
        row->label.setBounds(kMargin, fy, fileLabelW, kRowH);
        row->target.setBounds(comboX, fy, comboW, kRowH);
        fy += kRowH + kRowGap;
    }
    int cy = y;
    for (auto& node : channelNodes) {
        node->label.setBounds(nodeX, cy, width - nodeX - kMargin - 70, kRowH);
        node->unplug.setBounds(width - kMargin - 66, cy, 66, kRowH);
        cy += kRowH + kRowGap;
    }
    y = juce::jmax(fy, cy) + kMargin;
    content.setSize(width, y);
}

void PatchView::paintCables(juce::Graphics& g) {
    g.setColour(theme::dim());
    theme::ui::drawSectionCaption(g, recordCaption, "Record - strip to file");
    theme::ui::drawSectionCaption(g, playCaption, "Play back - file to channel");
    if (emptyNote.getWidth() > 0) {
        g.setColour(theme::dim());
        g.setFont(theme::ui::bodyFont());
        g.drawText(emptyText, emptyNote, juce::Justification::centredLeft);
    }

    const auto cable = [&g](juce::Point<float> a, juce::Point<float> b, juce::Colour colour) {
        juce::Path p;
        p.startNewSubPath(a);
        const float dx = juce::jmax(24.0f, (b.x - a.x) * 0.5f);
        p.cubicTo(a.x + dx, a.y, b.x - dx, b.y, b.x, b.y);
        g.setColour(colour);
        g.strokePath(p, juce::PathStrokeType(2.0f));
        g.fillEllipse(a.x - 3.0f, a.y - 3.0f, 6.0f, 6.0f);
        g.fillEllipse(b.x - 3.0f, b.y - 3.0f, 6.0f, 6.0f);
    };

    for (const auto& row : recordRows) {
        const auto from = row->source.getBounds();
        const auto to = row->fileName.getBounds();
        const auto colour = row->entry.armed ? theme::cyan() : theme::border();
        cable({static_cast<float>(from.getRight()), static_cast<float>(centreY(from))},
              {static_cast<float>(to.getX()), static_cast<float>(centreY(to))}, colour);
        g.setColour(theme::dim());
        g.setFont(theme::ui::captionFont());
        g.drawText(".wav", to.getRight() + 4, to.getY(), 36, to.getHeight(), juce::Justification::centredLeft);
    }

    for (const auto& row : playRows) {
        const int selected = row->target.getSelectedId();
        if (selected < 100) continue;
        const std::size_t index = static_cast<std::size_t>(selected - 100);
        if (index >= channelNodes.size()) continue;
        const auto from = row->target.getBounds();
        const auto to = channelNodes[index]->label.getBounds();
        cable({static_cast<float>(from.getRight()), static_cast<float>(centreY(from))},
              {static_cast<float>(to.getX()), static_cast<float>(centreY(to))}, theme::cyan());
    }
}
