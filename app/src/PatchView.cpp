#include "PatchView.h"
#include "DialogOwner.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <pluginrack/RecordingScanner.h>

namespace {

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

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

struct TakeManifestInfo {
    std::set<std::string> names; // lowercase final WAV names
    bool listed(const std::string& stem) const {
        return names.count(lowerAscii(stem + ".wav")) != 0;
    }
};

TakeManifestInfo readTakeManifestInfo(const juce::File& folder) {
    TakeManifestInfo info;
    std::vector<std::string> names;
    if (folder == juce::File() || !pluginrack::readTakeManifest(toFsPath(folder), names))
        return info;
    for (const auto& name : names) info.names.insert(lowerAscii(name));
    return info;
}

constexpr int kPad = 16;
constexpr int kCardH = 52;
constexpr int kCardGap = 10;
constexpr int kCaptionH = 28;
constexpr int kPanelHeaderH = 34;
constexpr int kRowH = 44;
constexpr int kSocketHitR = 11;
constexpr float kSocketR = 5.0f;

juce::String kindName(pluginrack::RecordSourceKind kind) {
    switch (kind) {
        case pluginrack::RecordSourceKind::Channel: return "Channel";
        case pluginrack::RecordSourceKind::Bus: return "Bus";
        case pluginrack::RecordSourceKind::Output: return "Output";
    }
    return {};
}

juce::Path cablePath(juce::Point<float> from, juce::Point<float> to) {
    juce::Path curve;
    curve.startNewSubPath(from);
    const float dx = juce::jmax(40.0f, (to.x - from.x) * 0.5f);
    curve.cubicTo(from.x + dx, from.y, to.x - dx, to.y, to.x, to.y);
    return curve;
}

// Dashed bezier, the Patches tab's cable look.
void drawDashed(juce::Graphics& g, juce::Point<float> from, juce::Point<float> to, juce::Colour colour) {
    static constexpr float kDashes[] = {9.0f, 6.0f};
    juce::Path dashed;
    juce::PathStrokeType(2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded)
        .createDashedStroke(dashed, cablePath(from, to), kDashes, 2);
    g.setColour(colour.withAlpha(0.85f));
    g.fillPath(dashed);
}

float distanceToCable(juce::Point<float> from, juce::Point<float> to, juce::Point<float> point) {
    const float dx = juce::jmax(40.0f, (to.x - from.x) * 0.5f);
    float best = 1.0e9f;
    for (int i = 0; i <= 48; ++i) {
        const float t = static_cast<float>(i) / 48.0f;
        const float u = 1.0f - t;
        const float x = u * u * u * from.x + 3.0f * u * u * t * (from.x + dx)
                        + 3.0f * u * t * t * (to.x - dx) + t * t * t * to.x;
        const float y = u * u * u * from.y + 3.0f * u * u * t * from.y + 3.0f * u * t * t * to.y
                        + t * t * t * to.y;
        best = juce::jmin(best, juce::Point<float>(x, y).getDistanceFrom(point));
    }
    return best;
}

juce::String fileTitle(const juce::File& file, const TakeManifestInfo& manifest) {
    const auto stem = file.getFileNameWithoutExtension();
    const std::string stemUtf8 = stem.toStdString();
    std::string base;
    int part = 1;
    if (manifest.listed(stemUtf8) &&
        pluginrack::parseRecordingPartStem(stemUtf8, base, part) && manifest.listed(base)) {
        const juce::File first =
            file.getSiblingFile(juce::String::fromUTF8(base.c_str()) + ".wav");
        if (first.existsAsFile()) {
            return juce::String::fromUTF8(base.c_str()) + " (part " + juce::String(part) + ")";
        }
    }
    return stem;
}

juce::Array<juce::File> takeWavFiles(const juce::File& folder) {
    juce::Array<juce::File> files;
    if (folder == juce::File() || !folder.isDirectory()) return files;
    juce::StringArray seen;
    for (const auto& entry : juce::RangedDirectoryIterator(folder, false, "*.wav")) {
        if (juce::Thread::currentThreadShouldExit()) break;
        const juce::File canonical = canonicalTrack(entry.getFile());
        const auto key = canonical.getFullPathName().toLowerCase();
        if (seen.contains(key)) continue;
        seen.add(key);
        files.add(canonical);
    }
    std::sort(files.begin(), files.end(), [](const juce::File& a, const juce::File& b) {
        const int byName = a.getFileName().compareIgnoreCase(b.getFileName());
        if (byName != 0) return byName < 0;
        return a.getFullPathName().compareIgnoreCase(b.getFullPathName()) < 0;
    });
    return files;
}

// Runs on the scan thread.
PatchTakeContents readTakeContents(const juce::File& folder, const juce::StringArray& played) {
    PatchTakeContents contents;
    contents.folder = folder;
    contents.exists = folder != juce::File() && folder.isDirectory();
    for (const auto& path : played) contents.played[path] = canonicalTrack(juce::File(path));
    const auto manifest = readTakeManifestInfo(folder);
    contents.files = takeWavFiles(folder);
    auto& s = contents.signature;
    s << "files:" << contents.files.size() << "\n";
    for (const auto& [path, track] : contents.played)
        s << path << ">" << track.getFullPathName() << "\n";
    for (const auto& file : contents.files) {
        if (juce::Thread::currentThreadShouldExit()) break;
        contents.titles.add(fileTitle(file, manifest));
        s << file.getFullPathName() << "|" << file.getSize() << "|"
          << file.getLastModificationTime().toMilliseconds() << "\n";
    }
    return contents;
}

juce::String takeViewSignature(const juce::Array<juce::File>& takes, bool listed,
                               const juce::File& selected, const PatchTakeContents& contents) {
    juce::String s;
    s << (listed ? "listed\n" : "reading\n");
    for (const auto& take : takes) s << take.getFullPathName() << "\n";
    s << "selected:" << selected.getFullPathName() << "\n";
    if (contents.folder == selected) s << contents.signature;
    return s;
}

} // namespace

PatchView::PatchView(AudioEngine& engine)
    : audioEngine(engine) {
    for (auto* b : {&recordPageButton, &playbackPageButton}) {
        theme::ui::styleButton(*b);
        b->setClickingTogglesState(false);
        addAndMakeVisible(*b);
    }
    recordPageButton.setTooltip("Which strips record, and the file each one records to");
    playbackPageButton.setTooltip("Which channel plays each file of a take");
    recordPageButton.onClick = [this] { setPage(Page::Record); };
    playbackPageButton.onClick = [this] { setPage(Page::Playback); };

    theme::ui::styleButton(closeButton);
    closeButton.onClick = [this] {
        if (onClose) onClose();
    };
    addAndMakeVisible(closeButton);

    theme::ui::styleCombo(takeCombo);
    takeCombo.setTooltip("The take whose files you are patching to channels");
    takeCombo.onChange = [this] {
        const int index = takeCombo.getSelectedId() - 1;
        selectedTake = (index >= 0 && index < takes.size()) ? takes[index] : juce::File();
        signature.clear();
        rebuild();
    };
    addChildComponent(takeCombo);

    hintLabel.setFont(theme::ui::captionFont());
    hintLabel.setColour(juce::Label::textColourId, theme::dim());
    hintLabel.setJustificationType(juce::Justification::centredRight);
    addAndMakeVisible(hintLabel);

    viewport.setViewedComponent(&canvas, false);
    viewport.setScrollBarsShown(true, false);
    addAndMakeVisible(viewport);
    setPage(Page::Record);
}

PatchView::~PatchView() { stopTimer(); }

void PatchView::showPlayback(const juce::File& takeFolder) {
    selectedTake = takeFolder;
    setPage(Page::Playback);
}

void PatchView::setPage(Page newPage) {
    page = newPage;
    recordPageButton.setToggleState(page == Page::Record, juce::dontSendNotification);
    playbackPageButton.setToggleState(page == Page::Playback, juce::dontSendNotification);
    takeCombo.setVisible(page == Page::Playback);
    hintLabel.setText(page == Page::Record
                          ? "Click a strip, or drag its socket onto the recorder, to record it. Click a file to rename it. Right-click a cable to remove it."
                          : "Drag a file's socket onto a channel. Right-click a cable to give the channel its live input back.",
                      juce::dontSendNotification);
    signature.clear();
    takeSignature.clear();
    takePollTicks = 0;
    rebuild();
    resized();
}

void PatchView::visibilityChanged() {
    if (isVisible()) {
        signature.clear();
        takeSignature.clear();
        takePollTicks = 0;
        rebuild();
        startTimerHz(4);
    } else {
        stopTimer();
    }
}

void PatchView::lookAndFeelChanged() { repaint(); }

void PatchView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kPagePad, theme::ui::kSpace2);
    auto top = area.removeFromTop(theme::ui::kControlH);
    recordPageButton.setBounds(top.removeFromLeft(90));
    top.removeFromLeft(theme::ui::kRowGap);
    playbackPageButton.setBounds(top.removeFromLeft(90));
    top.removeFromLeft(theme::ui::kRowGap);
    closeButton.setBounds(top.removeFromRight(80));
    top.removeFromRight(theme::ui::kRowGap);
    if (page == Page::Playback) {
        takeCombo.setBounds(top.removeFromLeft(juce::jmin(240, top.getWidth() / 2)));
        top.removeFromLeft(theme::ui::kRowGap);
    }
    hintLabel.setBounds(top);
    area.removeFromTop(theme::ui::kSpace2);
    viewport.setBounds(area);
    updateLayout();
}

void PatchView::paint(juce::Graphics& g) { g.fillAll(theme::bg()); }

juce::String PatchView::computeSignature() const {
    juce::String s;
    s << static_cast<int>(page) << "|" << selectedTake.getFullPathName() << "\n";
    const auto entries = audioEngine.getRecordArmEntries();
    for (const auto& e : entries) {
        s << static_cast<int>(e.kind) << ":" << static_cast<int>(e.id) << ":" << e.name << ":"
          << (e.armed ? 1 : 0) << ":" << e.recordName << "\n";
        if (page == Page::Playback && e.kind == pluginrack::RecordSourceKind::Channel)
            s << audioEngine.getChannelPlaybackState(e.id).file << "\n";
    }
    return s;
}

void PatchView::readTake() {
    juce::StringArray played;
    for (const auto& e : audioEngine.getRecordArmEntries()) {
        if (e.kind != pluginrack::RecordSourceKind::Channel) continue;
        const auto state = audioEngine.getChannelPlaybackState(e.id);
        if (state.isRecordingSource && state.file.isNotEmpty())
            played.add(juce::String(state.file));
    }
    takeScan.start([folder = selectedTake, played] { return readTakeContents(folder, played); });
}

// The takes to choose from. The chosen one stays until a read finds it gone.
juce::Array<juce::File> PatchView::listTakes(const PatchTakeContents& contents) const {
    auto list = audioEngine.listRecordedTakes(1000);
    const bool gone = contents.folder == selectedTake && !contents.exists;
    if (selectedTake != juce::File() && !gone && !list.contains(selectedTake))
        list.insert(0, selectedTake);
    return list;
}

void PatchView::timerCallback() {
    if (dragging) return;
    // JUCE does not say when the page around this view is hidden.
    if (!isShowing()) {
        resting = true;
        return;
    }
    if (resting) {
        resting = false;
        signature.clear();
        takeSignature.clear();
    }
    catchUp();
}

void PatchView::catchUp() {
    if (computeSignature() != signature) {
        rebuild();
        return;
    }
    if (page != Page::Playback) return;
    if (++takePollTicks >= 8) {
        takePollTicks = 0;
        readTake();
    }
    // Every tick: a slow read is shown as soon as it is done.
    const auto contents = takeScan.last();
    const auto list = listTakes(contents);
    if (takeViewSignature(list, audioEngine.recordedTakesListed(), selectedTake, contents)
        != takeSignature)
        rebuild();
}

void PatchView::rebuild() {
    leftCards.clear();
    rightCards.clear();
    cables.clear();
    emptyText = {};
    const auto entries = audioEngine.getRecordArmEntries();

    if (page == Page::Record) {
        leftCaptionText = "Strips";
        rightCaptionText = "Record into take";
        for (const auto& e : entries) {
            Card card;
            card.title = e.name;
            card.subtitle = kindName(e.kind);
            card.hue = e.hue;
            card.id = e.id;
            card.kind = e.kind;
            card.recordName = e.recordName;
            card.connected = e.armed;
            leftCards.push_back(card);
            if (!e.armed) continue;
            Card row = card;
            const auto stem = e.recordName.isNotEmpty()
                ? e.recordName
                : juce::String(pluginrack::sanitizeTrackName(e.name.toStdString()));
            row.title = stem + ".wav";
            row.subtitle = "Click to rename";
            rightCards.push_back(row);
            Cable cable;
            cable.from = static_cast<int>(leftCards.size()) - 1;
            cable.to = static_cast<int>(rightCards.size()) - 1;
            cables.push_back(cable);
        }
        if (leftCards.empty()) emptyText = "No strips yet.";
    } else {
        leftCaptionText = "Files in take";
        rightCaptionText = "Channels";
        takes = listTakes(takeScan.last());
        const bool listed = audioEngine.recordedTakesListed();
        takeCombo.clear(juce::dontSendNotification);
        int select = 0;
        for (int i = 0; i < takes.size(); ++i) {
            takeCombo.addItem(takes[i].getFileName(), i + 1);
            if (takes[i] == selectedTake) select = i + 1;
        }
        if (select == 0) {
            if (!takes.isEmpty()) {
                select = 1;
                selectedTake = takes[0];
            } else {
                selectedTake = juce::File();
            }
        }
        takeCombo.setSelectedId(select, juce::dontSendNotification);
        readTake();
        const auto contents = takeScan.last();
        const bool read = contents.folder == selectedTake;

        for (const auto& e : entries) {
            if (e.kind != pluginrack::RecordSourceKind::Channel) continue;
            Card card;
            card.title = e.name;
            card.hue = e.hue;
            card.id = e.id;
            const auto state = audioEngine.getChannelPlaybackState(e.id);
            if (state.isRecordingSource && state.file.isNotEmpty()) {
                const auto track = contents.played.find(juce::String(state.file));
                card.file = track != contents.played.end() ? track->second
                                                           : juce::File(state.file);
                card.subtitle = juce::String("Plays ") + card.file.getFileNameWithoutExtension();
            } else {
                card.file = juce::File();
                card.subtitle = state.isRecordingSource ? juce::String("Plays a missing file")
                                                        : juce::String("Live input");
            }
            card.connected = state.isRecordingSource;
            rightCards.push_back(card);
        }
        // What is shown, so that anything newer is seen as a change.
        takeSignature = takeViewSignature(takes, listed, selectedTake, contents);
        for (int i = 0; read && i < contents.files.size(); ++i) {
            const auto& file = contents.files.getReference(i);
            Card card;
            card.title = contents.titles[i];
            card.useHue = false;
            card.file = file;
            card.subtitle = "Not linked";
            for (std::size_t j = 0; j < rightCards.size(); ++j) {
                if (rightCards[j].file != file) continue;
                card.connected = true;
                card.subtitle = "On " + rightCards[j].title;
                Cable cable;
                cable.from = static_cast<int>(leftCards.size());
                cable.to = static_cast<int>(j);
                cables.push_back(cable);
            }
            leftCards.push_back(card);
        }
        if (takes.isEmpty())
            emptyText = listed ? "No recordings yet. Record a take, then patch it here."
                               : "Reading the takes...";
        else if (!read) emptyText = "Reading the take...";
        else if (leftCards.empty()) emptyText = "This take has no WAV files.";
    }
    if (page == Page::Record) {
        takeSignature.clear();
        takePollTicks = 0;
    }
    signature = computeSignature();
    updateLayout();
    repaint();
    canvas.repaint();
}

void PatchView::updateLayout() {
    const int width = juce::jmax(360, viewport.getWidth() - viewport.getScrollBarThickness() - 2);
    const int colW = juce::jmax(150, (width - 3 * kPad) * 40 / 100);
    const int leftX = kPad;
    const int rightX = width - kPad - colW;
    int y = kPad;
    leftCaption = {leftX, y, colW, kCaptionH};
    rightCaption = {rightX, y, colW, kCaptionH};
    y += kCaptionH + 4;
    const int firstY = y;

    int leftBottom = firstY;
    for (auto& card : leftCards) {
        card.box = {leftX, leftBottom, colW, kCardH};
        card.port = {card.box.getRight(), card.box.getCentreY()};
        leftBottom += kCardH + kCardGap;
    }

    int rightBottom = firstY;
    if (page == Page::Record) {
        const int rows = static_cast<int>(rightCards.size());
        const int panelH = kPanelHeaderH + juce::jmax(1, rows) * kRowH + 12;
        recorderPanel = {rightX, firstY, colW, panelH};
        int ry = firstY + kPanelHeaderH;
        for (auto& card : rightCards) {
            card.box = {rightX + 8, ry, colW - 16, kRowH - 4};
            card.landing = {rightX, card.box.getCentreY()};
            ry += kRowH;
        }
        rightBottom = firstY + panelH + kCardGap;
    } else {
        recorderPanel = {};
        for (auto& card : rightCards) {
            card.box = {rightX, rightBottom, colW, kCardH};
            card.landing = {card.box.getX(), card.box.getCentreY()};
            rightBottom += kCardH + kCardGap;
        }
    }
    canvas.setSize(width, juce::jmax(leftBottom, rightBottom) + kPad);
}

juce::Point<float> PatchView::cableStart(const Cable& cable) const {
    return leftCards[static_cast<std::size_t>(cable.from)].port.toFloat();
}

juce::Point<float> PatchView::cableEnd(const Cable& cable) const {
    return rightCards[static_cast<std::size_t>(cable.to)].landing.toFloat();
}

void PatchView::paintCard(juce::Graphics& g, const Card& card, bool leftColumn) {
    const auto full = card.useHue ? theme::stripColour(card.hue) : theme::cyan();
    const auto accent = card.connected ? full : full.withAlpha(0.55f);
    g.setColour(theme::panel());
    g.fillRoundedRectangle(card.box.toFloat(), 10.0f);
    g.setColour(accent);
    g.drawRoundedRectangle(card.box.toFloat().reduced(0.5f), 10.0f, 2.0f);

    auto text = card.box.reduced(12, 6);
    g.setFont(theme::ui::bodyBoldFont());
    g.setColour(accent);
    g.drawText(card.title.toUpperCase(), text.removeFromTop(text.getHeight() / 2 + 2),
               juce::Justification::centredLeft, true);
    g.setFont(theme::ui::captionFont());
    g.setColour(theme::dim());
    g.drawText(card.subtitle, text, juce::Justification::centredLeft, true);

    const auto socket = leftColumn ? card.port : card.landing;
    if (card.connected)
        g.fillEllipse(socket.x - kSocketR, socket.y - kSocketR, kSocketR * 2, kSocketR * 2);
    else
        g.drawEllipse(socket.x - kSocketR, socket.y - kSocketR, kSocketR * 2, kSocketR * 2, 1.5f);
}

void PatchView::paintCanvas(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawSectionCaption(g, leftCaption, leftCaptionText);
    theme::ui::drawSectionCaption(g, rightCaption, rightCaptionText);

    if (page == Page::Record) {
        g.setColour(theme::panel());
        g.fillRoundedRectangle(recorderPanel.toFloat(), 10.0f);
        g.setColour(dragging ? theme::cyan() : theme::border());
        g.drawRoundedRectangle(recorderPanel.toFloat().reduced(0.5f), 10.0f, dragging ? 2.0f : 1.5f);
        g.setFont(theme::ui::bodyBoldFont());
        g.setColour(theme::text());
        g.drawText("TAKE FILES", recorderPanel.withHeight(kPanelHeaderH).withTrimmedLeft(12),
                   juce::Justification::centredLeft, true);
        if (rightCards.empty()) {
            g.setFont(theme::ui::captionFont());
            g.setColour(theme::dim());
            g.drawText("Drag a strip here to record it", recorderPanel.withTrimmedTop(kPanelHeaderH),
                       juce::Justification::centred, true);
        }
    }

    for (const auto& cable : cables)
        drawDashed(g, cableStart(cable), cableEnd(cable),
                   leftCards[static_cast<std::size_t>(cable.from)].useHue
                       ? theme::stripColour(leftCards[static_cast<std::size_t>(cable.from)].hue)
                       : theme::cyan());

    for (const auto& card : leftCards) paintCard(g, card, true);
    for (const auto& card : rightCards) paintCard(g, card, false);

    if (emptyText.isNotEmpty()) {
        g.setColour(theme::dim());
        g.setFont(theme::ui::bodyFont());
        g.drawText(emptyText, canvas.getLocalBounds().withTrimmedTop(kCaptionH + 2 * kPad),
                   juce::Justification::centredTop, true);
    }

    if (dragging && dragIndex >= 0 && dragIndex < static_cast<int>(leftCards.size())) {
        const auto& from = leftCards[static_cast<std::size_t>(dragIndex)];
        const auto colour = from.useHue ? theme::stripColour(from.hue) : theme::cyan();
        drawDashed(g, from.port.toFloat(), dragPos.toFloat(), colour);
        // Valid drop targets get a ring, like the Patches tab.
        g.setColour(theme::text().withAlpha(0.7f));
        if (page == Page::Record) {
            g.drawRoundedRectangle(recorderPanel.toFloat().expanded(4.0f), 12.0f, 1.5f);
        } else {
            for (const auto& card : rightCards)
                g.drawEllipse(card.landing.x - 7.5f, card.landing.y - 7.5f, 15.0f, 15.0f, 1.5f);
        }
    }
}

void PatchView::removeCable(const Cable& cable) {
    if (page == Page::Record) {
        const auto& src = leftCards[static_cast<std::size_t>(cable.from)];
        audioEngine.setRecordArmed(src.kind, src.id, false);
    } else {
        const auto& channel = rightCards[static_cast<std::size_t>(cable.to)];
        audioEngine.clearChannelPlayback(channel.id, true);
    }
    signature.clear();
    rebuild();
}

void PatchView::canvasMouseDown(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();
    if (e.mods.isPopupMenu()) {
        for (const auto& cable : cables) {
            if (distanceToCable(cableStart(cable), cableEnd(cable), pos.toFloat()) < 7.0f) {
                removeCable(cable);
                return;
            }
        }
        return;
    }
    for (int i = 0; i < static_cast<int>(leftCards.size()); ++i) {
        if (leftCards[static_cast<std::size_t>(i)].port.getDistanceFrom(pos) <= kSocketHitR) {
            dragging = true;
            dragIndex = i;
            dragPos = pos;
            canvas.repaint();
            return;
        }
    }
    if (page == Page::Record) {
        for (const auto& row : rightCards) {
            if (row.box.contains(pos)) {
                promptRecordName(row);
                return;
            }
        }
        // Clicking a strip card arms or disarms it, so a strip can be picked
        // without dragging a cable.
        for (const auto& card : leftCards) {
            if (card.box.contains(pos)) {
                audioEngine.setRecordArmed(card.kind, card.id, !card.connected);
                signature.clear();
                rebuild();
                return;
            }
        }
    }
}

void PatchView::canvasMouseDrag(const juce::MouseEvent& e) {
    if (!dragging) return;
    dragPos = e.getPosition();
    canvas.repaint();
}

void PatchView::canvasMouseUp(const juce::MouseEvent& e) {
    if (!dragging) return;
    const int from = dragIndex;
    const auto pos = e.getPosition();
    dragging = false;
    dragIndex = -1;
    commitDrop(from, pos);
    canvas.repaint();
}

void PatchView::commitDrop(int fromIndex, juce::Point<int> pos) {
    if (fromIndex < 0 || fromIndex >= static_cast<int>(leftCards.size())) return;
    const auto source = leftCards[static_cast<std::size_t>(fromIndex)];
    if (page == Page::Record) {
        if (!recorderPanel.expanded(10).contains(pos)) return;
        audioEngine.setRecordArmed(source.kind, source.id, true);
        signature.clear();
        rebuild();
        return;
    }
    for (const auto& channel : rightCards) {
        if (!channel.box.expanded(8).contains(pos)) continue;
        const auto error = audioEngine.setChannelPlaybackFile(channel.id, source.file);
        if (error.isNotEmpty())
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
        signature.clear();
        rebuild();
        return;
    }
}

void PatchView::promptRecordName(const Card& card) {
    auto* w = new juce::AlertWindow("File name",
                                    "The file '" + card.title.upToLastOccurrenceOf(".wav", false, true)
                                        + "' records under. Leave it empty to use the strip name.",
                                    juce::MessageBoxIconType::QuestionIcon);
    w->addTextEditor("name", card.recordName, "File name");
    w->addButton("OK", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<PatchView> safe(this);
    const auto kind = card.kind;
    const auto id = card.id;
    dialogs::attachToAppWindow(*w);
    w->enterModalState(true, juce::ModalCallbackFunction::create([safe, w, kind, id](int result) {
        if (result == 1 && safe != nullptr) {
            safe->audioEngine.setRecordName(kind, id, w->getTextEditorContents("name"));
            safe->signature.clear();
            safe->rebuild();
        }
        delete w;
    }), true);
}
