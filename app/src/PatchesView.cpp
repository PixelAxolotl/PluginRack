#include "PatchesView.h"

#include <algorithm>
#include <map>

namespace {
constexpr int kRowH = 64;
constexpr int kLabelW = 190;
// Canvas inset from the viewport edge: the same 24 px the page views use
// between control groups, so the graph starts where the other pages' content
// starts instead of floating in its own margin.
constexpr int kSidePad = theme::ui::kSectionGap;
constexpr int kPillH = 36;
constexpr int kPointH = 30;
constexpr int kCardPad = theme::ui::kRowGap;
constexpr int kCardHeaderH = 30;

// Dashed bezier: build the curve once, then let JUCE cut it along its arc
// length so every dash is the same size regardless of curve length.
void drawDashedCubic(juce::Graphics& g, juce::Point<float> from, juce::Point<float> to,
                     juce::Colour colour, float bow, float c1x, float c2x) {
    // One continuous sweep: out of the source port, one bend, eased into the
    // pad. `bow` sinks both handles together to dip below whatever lies
    // between.
    juce::Path curve;
    curve.startNewSubPath(from);
    curve.cubicTo(c1x, from.y + bow, c2x, to.y + bow, to.x, to.y);

    static constexpr float kDashes[] = { 9.0f, 6.0f };
    juce::Path dashed;
    juce::PathStrokeType(2.0f, juce::PathStrokeType::curved,
                         juce::PathStrokeType::rounded)
        .createDashedStroke(dashed, curve, kDashes, 2);

    g.setColour(colour.withAlpha(0.85f));
    g.fillPath(dashed);
}

float distanceToCubic(juce::Point<float> from, juce::Point<float> to,
                      juce::Point<float> point, float bow, float c1x, float c2x) {
    float best = 1.0e9f;
    for (int i = 0; i <= 48; ++i) {
        const float t = static_cast<float>(i) / 48.0f;
        const float u = 1.0f - t;
        const float x = u*u*u*from.x + 3.0f*u*u*t*c1x + 3.0f*u*t*t*c2x + t*t*t*to.x;
        const float y = u*u*u*from.y + 3.0f*u*u*t*(from.y + bow)
                        + 3.0f*u*t*t*(to.y + bow) + t*t*t*to.y;
        best = juce::jmin(best, juce::Point<float>(x, y).getDistanceFrom(point));
    }
    return best;
}

juce::String chainItemLabel(const AudioEngine::Channel& channel,
                            const pluginrack::ChainItem& item) {
    switch (item.type) {
    case pluginrack::ChainItemType::Insert:
        for (const auto& insert : channel.inserts) {
            if (insert->id == item.id) {
                return insert->pluginName.isNotEmpty() ? insert->pluginName : "VST";
            }
        }
        return "VST";
    case pluginrack::ChainItemType::Eq: return "EQ";
    case pluginrack::ChainItemType::Multiband: return "Multiband Comp";
    case pluginrack::ChainItemType::DeEsser: return "De-esser";
    case pluginrack::ChainItemType::Limiter: return "Limiter";
    case pluginrack::ChainItemType::FeedbackSuppressor: return "Feedback Suppressor";
    case pluginrack::ChainItemType::SpectralDenoiser: return "Spectral Denoiser";
    case pluginrack::ChainItemType::Generator: return "Generator";
    case pluginrack::ChainItemType::Saturation: return "Saturation";
    case pluginrack::ChainItemType::Reverb: return "Reverb";
    case pluginrack::ChainItemType::Delay: return "Delay";
    case pluginrack::ChainItemType::Dynamics: {
        for (const auto& effect : channel.effects) {
            if (effect.id == item.id) {
                return effect.type == pluginrack::DynamicsEffectType::Compressor
                           ? "Compressor" : "Gate";
            }
        }
        return "Dynamics";
    }
    }
    return "Item";
}

juce::String chainItemLabel(const AudioEngine::Output& strip,
                            const pluginrack::ChainItem& item) {
    switch (item.type) {
    case pluginrack::ChainItemType::Insert:
        for (const auto& insert : strip.inserts) {
            if (insert->id == item.id) {
                return insert->pluginName.isNotEmpty() ? insert->pluginName : "VST";
            }
        }
        return "VST";
    case pluginrack::ChainItemType::Eq: return "EQ";
    case pluginrack::ChainItemType::Multiband: return "Multiband Comp";
    case pluginrack::ChainItemType::DeEsser: return "De-esser";
    case pluginrack::ChainItemType::Limiter: return "Limiter";
    case pluginrack::ChainItemType::FeedbackSuppressor: return "Feedback Suppressor";
    case pluginrack::ChainItemType::SpectralDenoiser: return "Spectral Denoiser";
    case pluginrack::ChainItemType::Generator: return "Generator";
    case pluginrack::ChainItemType::Saturation: return "Saturation";
    case pluginrack::ChainItemType::Reverb: return "Reverb";
    case pluginrack::ChainItemType::Delay: return "Delay";
    case pluginrack::ChainItemType::Dynamics: {
        for (const auto& effect : strip.effects) {
            if (effect.id == item.id) {
                return effect.type == pluginrack::DynamicsEffectType::Compressor
                           ? "Compressor" : "Gate";
            }
        }
        return "Dynamics";
    }
    }
    return "Item";
}

constexpr int kNoMatch = -1;

// The level a dropped cable gives a connection: what a live one already has,
// unity for a new or switched-off one.
template <typename Sends, typename Match>
std::pair<float, float> dropGains(const Sends& sends, Match match) {
    for (const auto& send : sends) {
        if (!match(*send)) continue;
        const float left = send->sendGainDbL.get();
        const float right = send->sendGainDbR.get();
        if (left > AudioEngine::kSendOffDb || right > AudioEngine::kSendOffDb)
            return {left, right};
    }
    return {0.0f, 0.0f};
}
} // namespace

PatchesView::PatchesView(AudioEngine& engine) : audioEngine(engine) {
    setOpaque(true);
    canvasContent.setOpaque(true);
    addAndMakeVisible(header);
    addAndMakeVisible(warningBar);
    warningBar.setVisible(false);
    canvasViewport.setViewedComponent(&canvasContent, false);
    canvasViewport.setScrollBarsShown(true, false);
    addAndMakeVisible(canvasViewport);
}

void PatchesView::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
}

void PatchesView::lookAndFeelChanged() {
    if (isVisible()) rebuild();
    warningBar.repaint();
    repaint();
}

void PatchesView::paintCanvas(juce::Graphics& g) {
    g.fillAll(theme::bg());

    if (inputs.empty() && outputs.empty()) {
        g.setColour(theme::dim());
        g.setFont(theme::ui::bodyFont());
        g.drawText("No channels or outputs yet.", canvasContent.getLocalBounds(),
                   juce::Justification::centred, true);
        return;
    }

    // Cables first (behind the labels), drawn as dashed cubic curves.
    // When one node is selected, its signal flow shows: every strip
    // reachable from the selection in either direction stays bright, with
    // the cables that run through the selection. A cable that bypasses the
    // selection (both ends connected, neither path running through it)
    // dims out with the unconnected strips. Column kinds below are
    // Selection::Kind values (Input 0, Bus 1, Output 2).
    static_assert(static_cast<int>(Selection::Kind::Input) == 0
                  && static_cast<int>(Selection::Kind::Bus) == 1
                  && static_cast<int>(Selection::Kind::Output) == 2);
    const int sel = selectedIndex();
    std::vector<char> upIn(inputs.size(), 0), upBus(buses.size(), 0),
        upOut(outputs.size(), 0);
    std::vector<char> downIn(inputs.size(), 0), downBus(buses.size(), 0),
        downOut(outputs.size(), 0);
    const auto mark = [&](std::vector<char>& set, int i) {
        if (i < 0 || i >= static_cast<int>(set.size())
            || set[static_cast<std::size_t>(i)])
            return false;
        set[static_cast<std::size_t>(i)] = 1;
        return true;
    };
    const auto marked = [&](const std::vector<char>& set, int i) {
        return i >= 0 && i < static_cast<int>(set.size())
               && set[static_cast<std::size_t>(i)] != 0;
    };
    // Directed endpoints: the strip the signal leaves and the one it enters.
    const auto cableEnds = [&](const Cable& cable, int& fk, int& fi, int& tk, int& ti) {
        fk = 0; fi = cable.from; tk = 2; ti = cable.to;
        if (cable.kind == Cable::Kind::InputToBus) { tk = 1; }
        else if (cable.kind == Cable::Kind::BusToOutput) { fk = 1; }
        else if (cable.kind == Cable::Kind::BusToBus) { fk = 1; tk = 1; }
    };
    const auto markedAs = [&](const std::vector<char>& inSet,
                               const std::vector<char>& busSet,
                               const std::vector<char>& outSet, int kind, int i) {
        if (kind == 0) return marked(inSet, i);
        if (kind == 1) return marked(busSet, i);
        return marked(outSet, i);
    };
    const auto markAs = [&](std::vector<char>& inSet, std::vector<char>& busSet,
                             std::vector<char>& outSet, int kind, int i) {
        if (kind == 0) return mark(inSet, i);
        if (kind == 1) return mark(busSet, i);
        return mark(outSet, i);
    };
    if (sel >= 0) {
        const int selKind = static_cast<int>(selection.kind);
        markAs(upIn, upBus, upOut, selKind, sel);
        markAs(downIn, downBus, downOut, selKind, sel);
        bool grew = true;
        while (grew) {
            grew = false;
            for (const auto& cable : cables) {
                int fk, fi, tk, ti;
                cableEnds(cable, fk, fi, tk, ti);
                // Backwards: whatever feeds a fed strip feeds the selection.
                if (markedAs(upIn, upBus, upOut, tk, ti)
                    && markAs(upIn, upBus, upOut, fk, fi))
                    grew = true;
                // Forwards: whatever the selection feeds reaches downstream.
                if (markedAs(downIn, downBus, downOut, fk, fi)
                    && markAs(downIn, downBus, downOut, tk, ti))
                    grew = true;
            }
        }
    }
    const auto inFlow = [&](int fk, int fi, int tk, int ti) {
        // A cable reads as flow through the selection when both ends sit on
        // the same side of it: an input leg, a through leg touching the
        // selection itself (it belongs to both sides), or an output leg. A
        // cable with one end upstream and the other downstream bypasses it.
        return (markedAs(upIn, upBus, upOut, fk, fi)
                && markedAs(upIn, upBus, upOut, tk, ti))
               || (markedAs(downIn, downBus, downOut, fk, fi)
                   && markedAs(downIn, downBus, downOut, tk, ti));
    };
    const auto dimmed = [&](Selection::Kind kind, int i) {
        if (sel < 0) return false;
        const int k = static_cast<int>(kind);
        return !markedAs(upIn, upBus, upOut, k, i)
               && !markedAs(downIn, downBus, downOut, k, i);
    };
    const auto cableVisible = [&](const Cable& cable) {
        if (sel < 0) return true;
        int fk, fi, tk, ti;
        cableEnds(cable, fk, fi, tk, ti);
        return inFlow(fk, fi, tk, ti);
    };
    for (const auto& cable : cables) {
        if (!cableVisible(cable)) continue;
        const juce::Point<float> to = destPoint(cable).toFloat();
        if (to.isOrigin()) continue;
        // The curve dips below whatever lies between the ports.
        const auto sp = sourcePoint(cable).toFloat();
        float c1x = 0.0f, c2x = 0.0f;
        cableHandles(sp, to, &c1x, &c2x);
        drawDashedCubic(g, sp, to, cable.colour, cableBow(sp, to), c1x, c2x);
    }

    // Pills for buses and outputs; inputs either a pill or an expanded card.
    const auto paintPill = [&g](const Node& node, bool selected, bool dimmed) {
        const auto full = theme::stripColour(node.hue);
        const auto accent = dimmed ? full.withAlpha(0.32f) : full;
        g.setColour(selected ? accent : theme::panel());
        g.fillRoundedRectangle(node.box.toFloat(), 8.0f);
        g.setColour(accent);
        g.drawRoundedRectangle(node.box.toFloat().reduced(0.5f), 8.0f, selected ? 2.5f : 2.0f);
        g.setColour(selected ? theme::onAccent(accent) : accent);
        g.setFont(theme::ui::bodyBoldFont());
        g.drawText(node.name.toUpperCase(), node.box.reduced(10, 0).withTrimmedRight(20),
                   juce::Justification::centred, true);
        // Down chevron: the pill opens into its tap card.
        const int cx = node.box.getRight() - 15;
        const int cy = node.box.getCentreY();
        juce::Path chevron;
        chevron.startNewSubPath(static_cast<float>(cx - 5), static_cast<float>(cy - 3));
        chevron.lineTo(static_cast<float>(cx), static_cast<float>(cy + 3));
        chevron.lineTo(static_cast<float>(cx + 5), static_cast<float>(cy - 3));
        g.strokePath(chevron, juce::PathStrokeType(1.8f));
        g.setColour(accent);
        const auto paintSocket = [&g, selected](juce::Point<int> p) {
            if (selected)
                g.fillEllipse(p.x - 5.0f, p.y - 5.0f, 10.0f, 10.0f);
            else
                g.drawEllipse(p.x - 5.0f, p.y - 5.0f, 10.0f, 10.0f, 1.5f);
        };
        paintSocket(node.port);
        if (node.portIn.x != 0) paintSocket(node.portIn);
    };
    const auto paintPills = [&paintPill, &dimmed](const auto& nodes,
                                                   int selectedIndex,
                                                   Selection::Kind kind) {
        for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
            // An expanded node paints its card instead; painting the pill
            // first leaves its centred title ghosting through the card.
            if (nodes[static_cast<std::size_t>(i)].expanded) continue;
            paintPill(nodes[static_cast<std::size_t>(i)], selectedIndex == i,
                      dimmed(kind, i));
        }
    };

    for (int i = 0; i < static_cast<int>(inputs.size()); ++i) {
        const auto& node = inputs[static_cast<std::size_t>(i)];
        const bool isDim = dimmed(Selection::Kind::Input, i);
        if (node.expanded) {
            paintInputCard(g, node,
                           selection.kind == Selection::Kind::Input && sel == i,
                           Selection::Kind::Input, isDim);
        } else {
            const auto full = theme::stripColour(node.hue);
            const auto accent = isDim ? full.withAlpha(0.32f) : full;
            const bool selected = selection.kind == Selection::Kind::Input && sel == i;
            g.setColour(selected ? accent : theme::panel());
            g.fillRoundedRectangle(node.box.toFloat(), 8.0f);
            g.setColour(accent);
            g.drawRoundedRectangle(node.box.toFloat().reduced(0.5f), 8.0f, selected ? 2.5f : 2.0f);
            g.setColour(selected ? theme::onAccent(accent) : accent);
            g.setFont(theme::ui::bodyBoldFont());
            g.drawText(node.name.toUpperCase(),
                       node.box.reduced(10, 0).withTrimmedRight(20),
                       juce::Justification::centred, true);
            // Down chevron: the pill opens into its tap card.
            const int cx = node.box.getRight() - 15;
            const int cy = node.box.getCentreY();
            juce::Path chevron;
            chevron.startNewSubPath(static_cast<float>(cx - 5), static_cast<float>(cy - 3));
            chevron.lineTo(static_cast<float>(cx), static_cast<float>(cy + 3));
            chevron.lineTo(static_cast<float>(cx + 5), static_cast<float>(cy - 3));
            g.strokePath(chevron, juce::PathStrokeType(1.8f));
            g.setColour(accent);
            if (selected)
                g.fillEllipse(node.port.x - 5.0f, node.port.y - 5.0f, 10.0f, 10.0f);
            else
                g.drawEllipse(node.port.x - 5.0f, node.port.y - 5.0f, 10.0f, 10.0f, 1.5f);
        }
    }
    paintPills(buses, -1, Selection::Kind::Bus);
    paintPills(outputs, -1, Selection::Kind::Output);
    for (int i = 0; i < static_cast<int>(buses.size()); ++i) {
        const auto& node = buses[static_cast<std::size_t>(i)];
        if (node.expanded) {
            paintInputCard(g, node,
                           selection.kind == Selection::Kind::Bus && sel == i,
                           Selection::Kind::Bus, dimmed(Selection::Kind::Bus, i));
        }
    }
    for (int i = 0; i < static_cast<int>(outputs.size()); ++i) {
        const auto& node = outputs[static_cast<std::size_t>(i)];
        if (node.expanded) {
            paintInputCard(g, node,
                           selection.kind == Selection::Kind::Output && sel == i,
                           Selection::Kind::Output,
                           dimmed(Selection::Kind::Output, i));
        }
    }

    if (dragging) {
        juce::Point<int> from;
        if (dragFromBus) {
            if (dragIndex >= 0 && dragIndex < static_cast<int>(buses.size())) {
                const auto& node = buses[static_cast<std::size_t>(dragIndex)];
                from = dragSocket >= 0 && dragSocket < static_cast<int>(node.sockets.size())
                           ? node.sockets[static_cast<std::size_t>(dragSocket)].pos
                           : node.port;
            } else {
                return;
            }
        } else {
            if (dragIndex < 0 || dragIndex >= static_cast<int>(inputs.size())) return;
            const auto& node = inputs[static_cast<std::size_t>(dragIndex)];
            from = dragSocket >= 0 && dragSocket < static_cast<int>(node.sockets.size())
                       ? node.sockets[static_cast<std::size_t>(dragSocket)].pos
                       : node.port;
        }
        const auto previewColour = theme::stripColour(200.0f);
        // Magnetic preview: the cable ends where the drop would land — the
        // same resolver the drop commits, so an invalid target (self, cycle)
        // rubber-bands instead of snapping.
        const std::uint32_t previewSourceId =
            (dragFromBus && dragIndex >= 0 && dragIndex < static_cast<int>(buses.size()))
                ? buses[static_cast<std::size_t>(dragIndex)].id
                : (dragIndex >= 0 && dragIndex < static_cast<int>(inputs.size())
                       ? inputs[static_cast<std::size_t>(dragIndex)].id
                       : 0);
        const auto previewTarget = resolveDropTarget(dragPos, dragFromBus, previewSourceId);
        const juce::Point<int> landing =
            previewTarget.valid ? previewTarget.anchor : dragPos;
        float c1x = 0.0f, c2x = 0.0f;
        cableHandles(from.toFloat(), landing.toFloat(), &c1x, &c2x);
        drawDashedCubic(g, from.toFloat(), landing.toFloat(), previewColour,
                        cableBow(from.toFloat(), landing.toFloat()), c1x, c2x);

        // Compatible drop targets: buses and outputs for an input socket,
        // buses and outputs for a bus socket.
        g.setColour(theme::text().withAlpha(0.7f));
        const auto highlight = [&g](juce::Point<int> p) {
            g.drawEllipse(static_cast<float>(p.x) - 7.5f, static_cast<float>(p.y) - 7.5f,
                          15.0f, 15.0f, 1.5f);
        };
        // Compatible drop targets: buses and outputs for an input socket,
        // buses and outputs for a bus socket. Expanded cards offer their row
        // pads instead of the header port, which is what the drop resolves.
        for (const auto& bus : buses) {
            if (!bus.expanded) {
                highlight(bus.portIn);
                continue;
            }
            for (const auto& dest : bus.destSockets) highlight(dest.pos);
        }
        for (const auto& output : outputs) {
            if (!output.expanded) {
                highlight(output.port);
                continue;
            }
            for (const auto& dest : output.destSockets) highlight(dest.pos);
        }
    }
}

void PatchesView::paintInputCard(juce::Graphics& g, const Node& node, bool selected,
                                  Selection::Kind column, bool dimmed) {
    const auto full = theme::stripColour(node.hue);
    const auto accent = dimmed ? full.withAlpha(0.32f) : full;
    g.setColour(selected ? accent.withAlpha(0.18f) : theme::panel());
    g.fillRoundedRectangle(node.box.toFloat(), 10.0f);
    g.setColour(accent);
    g.drawRoundedRectangle(node.box.toFloat().reduced(0.5f), 10.0f, 2.0f);

    g.setFont(theme::ui::bodyBoldFont());
    g.setColour(accent);
    g.drawText(node.name.toUpperCase(),
               node.box.withTrimmedLeft(kCardPad).withHeight(kCardHeaderH),
               juce::Justification::centredLeft, true);

    // Collapse chevron, top-right: points up because the card is open.
    const int cx = node.box.getRight() - 18;
    const int cy = node.box.getY() + kCardHeaderH / 2;
    juce::Path chevron;
    chevron.startNewSubPath(static_cast<float>(cx - 5), static_cast<float>(cy + 3));
    chevron.lineTo(static_cast<float>(cx), static_cast<float>(cy - 3));
    chevron.lineTo(static_cast<float>(cx + 5), static_cast<float>(cy + 3));
    g.strokePath(chevron, juce::PathStrokeType(1.8f));

    const auto& channel = audioEngine.getChannels();
    const double engineRate = audioEngine.getSampleRate();
    const double sampleRate = engineRate > 0.0 ? engineRate : 48000.0;

    // The badge is the cumulative latency at this socket, not the row's own
    // contribution: Input reads 0, the row that adds a delay shows the new
    // total in the strip colour, and Output reads the strip total.
    int previousLatency = 0;
    g.setFont(theme::ui::captionFont());
    for (std::size_t i = 0; i < node.sockets.size(); ++i) {
        const auto& socket = node.sockets[i];
        const int rowY = node.box.getY() + kCardHeaderH + kCardPad
                         + static_cast<int>(i) * kPointH;
        g.setColour(theme::dim());
        g.setFont(theme::ui::captionFont());
        g.drawText(socket.label, node.box.withTrimmedLeft(kCardPad)
                                     .withY(rowY).withHeight(kPointH),
                   juce::Justification::centredLeft, true);

    int latency = 0;
    // One column, one list: ids are only unique within a kind, and a real
    // zero must not fall through to another strip's figure.
    const auto latencyIn = [&](const auto& strips) {
        for (const auto& strip : strips) {
            if (strip->id == node.id) {
                return audioEngine.stripTapLatencySamples(*strip, socket.tap);
            }
        }
        return 0;
    };
    switch (column) {
        case Selection::Kind::Input: latency = latencyIn(channel); break;
        case Selection::Kind::Bus:
            latency = latencyIn(audioEngine.getBuses());
            break;
        case Selection::Kind::Output:
            latency = latencyIn(audioEngine.getOutputs());
            break;
    }
        const bool addsLatency = latency > previousLatency;
        previousLatency = latency;
        const double ms = 1000.0 * static_cast<double>(latency) / sampleRate;
        const juce::String text =
            latency == 0 ? juce::String("0 ms") : juce::String(ms, 1) + " ms";
        g.setColour(addsLatency ? accent : theme::dim());
        g.setFont(theme::ui::numberFont(11.0f));
        g.drawText(text,
                   node.box.getRight() - 78, rowY,
                   64, kPointH, juce::Justification::centredRight, false);

        g.setColour(accent);
        g.drawEllipse(socket.pos.x - 5.0f, socket.pos.y - 5.0f, 10.0f, 10.0f, 1.5f);
    }
    paintDestSockets(g, node, dimmed);
}

void PatchesView::paintDestSockets(juce::Graphics& g, const Node& node, bool dimmed) {
    // A bus shows a landing pad per row on the left edge; outputs already
    // show their rows there (their sockets are the pads), so only buses
    // need extra circles. Inputs take no patches and show none. The legacy
    // sum lands on the Input pad, so no card-level anchor is drawn.
    if (node.destSockets.size() != node.sockets.size()) return;
    const auto full = theme::stripColour(node.hue);
    const auto accent = dimmed ? full.withAlpha(0.32f) : full;
    for (std::size_t i = 0; i < node.destSockets.size(); ++i) {
        const auto& dest = node.destSockets[i];
        const auto& socket = node.sockets[i];
        if (dest.pos == socket.pos) continue;
        g.setColour(accent);
        g.drawEllipse(dest.pos.x - 5.0f, dest.pos.y - 5.0f, 10.0f, 10.0f, 1.5f);
    }
}

juce::Point<int> PatchesView::destSocketPoint(const Node& node,
                                             const pluginrack::Tap& tap) const {
    for (const auto& socket : node.destSockets) {
        if (socket.tap.kind != tap.kind) continue;
        if (tap.kind != pluginrack::Tap::Kind::Item) return socket.pos;
        if (socket.tap.itemId != tap.itemId) continue;
        if (tap.hasItemType && socket.tap.itemType != tap.itemType) continue;
        return socket.pos;
    }
    return {};
}

juce::Point<int> PatchesView::destPoint(const Cable& cable) const {
    // The landing pad when the target card is open (the Input pad doubles
    // as the legacy sum); the card port only when collapsed and pad-less.
    const bool toBus =
        cable.kind == Cable::Kind::InputToBus || cable.kind == Cable::Kind::BusToBus;
    if (cable.to < 0) return {};
    if (toBus) {
        if (cable.to >= static_cast<int>(buses.size())) return {};
        const auto& node = buses[static_cast<std::size_t>(cable.to)];
        if (node.expanded) {
            const auto p = destSocketPoint(node, cable.destTap);
            if (!p.isOrigin()) return p;
        }
        return node.portIn;
    }
    if (cable.to >= static_cast<int>(outputs.size())) return {};
    const auto& node = outputs[static_cast<std::size_t>(cable.to)];
    if (node.expanded) {
        const auto p = destSocketPoint(node, cable.destTap);
        if (!p.isOrigin()) return p;
    }
    return node.port;
}

PatchesView::DropTarget PatchesView::resolveDropTarget(juce::Point<int> pos, bool fromBus,
                                                             std::uint32_t sourceId) const {
    constexpr int kMagnetR = 18;
    const auto nearestPad = [&pos](const Node& node) -> const Socket* {
        const Socket* best = nullptr;
        int bestD = kMagnetR * kMagnetR;
        for (const auto& dest : node.destSockets) {
            const int d = dest.pos.getDistanceSquaredFrom(pos);
            if (d < bestD) {
                bestD = d;
                best = &dest;
            }
        }
        return best;
    };
    DropTarget target;
    // Pads sit outside their card and can overlap a neighbour's body, so
    // every pad wins over every body: check all pads first, then bodies.
    for (int i = 0; i < static_cast<int>(outputs.size()) && !target.valid; ++i) {
        const auto& node = outputs[static_cast<std::size_t>(i)];
        if (!node.expanded) continue;
        if (const auto* pad = nearestPad(node)) {
            target.valid = true;
            target.toBus = false;
            target.index = i;
            target.destTap = pad->tap;
            target.anchor = pad->pos;
        }
    }
    for (int i = 0; i < static_cast<int>(buses.size()) && !target.valid; ++i) {
        const auto& node = buses[static_cast<std::size_t>(i)];
        if (!node.expanded) continue;
        if (const auto* pad = nearestPad(node)) {
            target.valid = true;
            target.toBus = true;
            target.index = i;
            target.destTap = pad->tap;
            target.anchor = pad->pos;
        }
    }
    for (int i = 0; i < static_cast<int>(outputs.size()) && !target.valid; ++i) {
        const auto& node = outputs[static_cast<std::size_t>(i)];
        if (node.expanded) {
            if (node.box.contains(pos)) {
                // Body drop is the legacy sum; anchor its pad so the paint
                // matches the commit.
                target.valid = true;
                target.toBus = false;
                target.index = i;
                target.anchor = node.destSockets.empty() ? node.port
                                                         : node.destSockets[0].pos;
            }
        } else if (node.box.contains(pos) || node.port.getDistanceFrom(pos) <= kMagnetR) {
            target.valid = true;
            target.toBus = false;
            target.index = i;
            target.anchor = node.port;
        }
    }
    for (int i = 0; i < static_cast<int>(buses.size()) && !target.valid; ++i) {
        const auto& node = buses[static_cast<std::size_t>(i)];
        if (node.expanded) {
            if (node.box.contains(pos)
                || node.portIn.getDistanceFrom(pos) <= kMagnetR) {
                target.valid = true;
                target.toBus = true;
                target.index = i;
                target.anchor = node.destSockets.empty() ? node.portIn
                                                         : node.destSockets[0].pos;
            }
        } else if (node.box.contains(pos) || node.portIn.getDistanceFrom(pos) <= kMagnetR
                   || node.port.getDistanceFrom(pos) <= kMagnetR) {
            // The body and either port take the drop; the landing is the
            // legacy sum either way, so the anchor stays on the input edge.
            target.valid = true;
            target.toBus = true;
            target.index = i;
            target.anchor = node.portIn;
        }
    }
    // Self and cycle rejection lives here so the magnet agrees with the
    // drop: an invalid target rubber-bands instead of snapping.
    if (target.valid && target.toBus && fromBus) {
        const auto targetId = buses[static_cast<std::size_t>(target.index)].id;
        if (targetId == sourceId || audioEngine.busBusWouldCycle(sourceId, targetId))
            target.valid = false;
    }
    return target;
}

juce::Point<int> PatchesView::socketPoint(const Node& node,
                                          const pluginrack::Tap& tap) const {
    // A tap names a chain row by (id, type); a legacy id-only tap falls back to
    // the first socket carrying the id, the row the engine resolves it to.
    for (const auto& socket : node.sockets) {
        if (socket.tap.kind != tap.kind) continue;
        if (tap.kind != pluginrack::Tap::Kind::Item) return socket.pos;
        if (socket.tap.itemId != tap.itemId) continue;
        if (tap.hasItemType && socket.tap.itemType != tap.itemType) continue;
        return socket.pos;
    }
    return node.port;
}

juce::Point<int> PatchesView::sourcePoint(const Cable& cable) const {
    if (cable.kind == Cable::Kind::BusToOutput || cable.kind == Cable::Kind::BusToBus) {
        if (cable.from >= 0 && cable.from < static_cast<int>(buses.size())) {
            const auto& node = buses[static_cast<std::size_t>(cable.from)];
            if (node.expanded) return socketPoint(node, cable.tap);
            return node.port;
        }
        return {};
    }
    if (cable.from < 0 || cable.from >= static_cast<int>(inputs.size())) return {};
    const auto& node = inputs[static_cast<std::size_t>(cable.from)];
    if (node.expanded) return socketPoint(node, cable.tap);
    return node.port;
}

void PatchesView::cableHandles(juce::Point<float> from, juce::Point<float> to,
                               float* c1x, float* c2x) const {
    const float dx = to.x >= from.x ? to.x - from.x : from.x - to.x;
    // Small floor so same-side drops run near-straight instead of ballooning.
    const float h = juce::jlimit(4.0f, 120.0f, dx * 0.5f);
    // A landing on a right-edge port is entered from the right; threading it
    // from the left would cross its own card and max the dip out. Right-edge
    // anchors are expanded-output row pads; everything else lands on a left
    // edge or a collapsed port.
    bool enterRight = false;
    for (const auto& n : outputs) {
        if (!n.expanded) continue;
        for (const auto& dest : n.destSockets) {
            if (dest.pos.toFloat().getDistanceSquaredFrom(to) <= 24.0f * 24.0f) {
                enterRight = true;
                break;
            }
        }
        if (enterRight) break;
    }
    for (const auto& n : buses) {
        if (!n.expanded
            && n.port.toFloat().getDistanceSquaredFrom(to) <= 24.0f * 24.0f) {
            enterRight = true;
            break;
        }
    }
    *c1x = from.x + h;
    *c2x = enterRight ? to.x + h : to.x - h;
}

float PatchesView::cableBow(juce::Point<float> from,
                            juce::Point<float> to) const {
    float c1x = 0.0f, c2x = 0.0f;
    cableHandles(from, to, &c1x, &c2x);
    const auto crosses = [&](float bow) {
        for (int i = 0; i <= 64; ++i) {
            const float t = static_cast<float>(i) / 64.0f;
            const float u = 1.0f - t;
            const float x = u*u*u*from.x + 3.0f*u*u*t*c1x + 3.0f*u*t*t*c2x
                            + t*t*t*to.x;
            const float y = u*u*u*from.y + 3.0f*u*u*t*(from.y + bow)
                            + 3.0f*u*t*t*(to.y + bow) + t*t*t*to.y;
            // Only the port neighbourhoods are excused: a curve that stays
            // inside a card past them is a real clip. Whole boxes count, so
            // the dip grows until the sweep truly clears the stack.
            const float fdx = x - from.x, fdy = y - from.y;
            const float tdx = x - to.x, tdy = y - to.y;
            if (fdx * fdx + fdy * fdy < 24.0f * 24.0f) continue;
            if (tdx * tdx + tdy * tdy < 24.0f * 24.0f) continue;
            for (int b = 0; b < static_cast<int>(buses.size()); ++b) {
                if (buses[static_cast<std::size_t>(b)].box.toFloat().expanded(8.0f)
                        .contains(x, y))
                    return true;
            }
        }
        return false;
    };

    float bow = 0.0f;
    for (int step = 0; step < 50 && crosses(bow); ++step) bow += 16.0f;
    return bow;
}

void PatchesView::canvasMouseDown(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();

    if (e.mods.isPopupMenu()) {
        for (const auto& cable : cables) {
            const juce::Point<float> to = destPoint(cable).toFloat();
            if (to.isOrigin()) continue;
            const auto from = sourcePoint(cable).toFloat();
            float c1x = 0.0f, c2x = 0.0f;
            cableHandles(from, to, &c1x, &c2x);
            if (distanceToCubic(from, to, pos.toFloat(),
                                cableBow(from, to), c1x, c2x) < 7.0f) {
                deleteCable(cable);
                return;
            }
        }
        return;
    }

    // Right-edge socket on an expanded input starts a tap drag.
    for (int i = 0; i < static_cast<int>(inputs.size()); ++i) {
        auto& node = inputs[static_cast<std::size_t>(i)];
        if (node.expanded) {
            for (int s = 0; s < static_cast<int>(node.sockets.size()); ++s) {
                if (node.sockets[static_cast<std::size_t>(s)].pos.getDistanceFrom(pos) <= 9) {
                    dragging = true;
                    dragFromBus = false;
                    dragIndex = i;
                    dragSocket = s;
                    dragPos = pos;
                    return;
                }
            }
        } else if (node.port.getDistanceFrom(pos) <= 9) {
            dragging = true;
            dragFromBus = false;
            dragIndex = i;
            dragSocket = -1;
            dragPos = pos;
            return;
        }
    }
    // Bus sockets start a tap drag when expanded; the pill port starts an
    // Output-tap drag. Otherwise the body moves the column (header toggles).
    for (int i = 0; i < static_cast<int>(buses.size()); ++i) {
        auto& node = buses[static_cast<std::size_t>(i)];
        if (node.expanded) {
            for (int s = 0; s < static_cast<int>(node.sockets.size()); ++s) {
                if (node.sockets[static_cast<std::size_t>(s)].pos.getDistanceFrom(pos) <= 9) {
                    dragging = true;
                    dragFromBus = true;
                    dragIndex = i;
                    dragSocket = s;
                    dragPos = pos;
                    return;
                }
            }
        }
        if (node.port.getDistanceFrom(pos) <= 9) {
            dragging = true;
            dragFromBus = true;
            dragIndex = i;
            dragSocket = -1;
            dragPos = pos;
            return;
        }
    }
    // Landing pads are drop-only: clicking one selects the strip instead of
    // toggling the card, so picking a row never collapses it underneath.
    for (int i = 0; i < static_cast<int>(buses.size()); ++i) {
        const auto& node = buses[static_cast<std::size_t>(i)];
        if (!node.expanded) continue;
        for (const auto& dest : node.destSockets) {
            if (dest.pos.getDistanceFrom(pos) <= 9) {
                selection = {Selection::Kind::Bus, node.id};
                updateStatusText();
                canvasContent.repaint();
                return;
            }
        }
    }
    for (int i = 0; i < static_cast<int>(outputs.size()); ++i) {
        const auto& node = outputs[static_cast<std::size_t>(i)];
        if (!node.expanded) continue;
        for (const auto& dest : node.destSockets) {
            if (dest.pos.getDistanceFrom(pos) <= 9) {
                selection = {Selection::Kind::Output, node.id};
                updateStatusText();
                canvasContent.repaint();
                return;
            }
        }
    }
    // Dragging the bus body reorders the bus column.
    for (int i = 0; i < static_cast<int>(buses.size()); ++i) {
        const auto& box = buses[static_cast<std::size_t>(i)].box;
        if (box.contains(pos)) {
            // Header toggles, body drags — same rule collapsed or expanded
            // (Q2-A). A press that never moves keeps click behavior (Q3-A),
            // so a collapsed pill still opens on click.
            const bool onHeader =
                buses[static_cast<std::size_t>(i)].expanded
                && pos.y <= buses[static_cast<std::size_t>(i)].box.getY() + kCardHeaderH;
            if (onHeader) {
                const auto id = buses[static_cast<std::size_t>(i)].id;
                if (!expandedBuses.erase(id)) expandedBuses.insert(id);
                selection = {Selection::Kind::Bus, buses[static_cast<std::size_t>(i)].id};
                updateStatusText();
                updateLayout();
                return;
            }
            draggingBus = true;
            dragBusIndex = i;
            dragBusMoved = false;
            dragBusPressPos = pos;
            dragBusGrabOffset = pos.y - box.getY();
            dragBusGrabOffsetX = pos.x - box.getX();
            keepVisibleBusId = buses[static_cast<std::size_t>(i)].id;
            selection = {Selection::Kind::Bus, buses[static_cast<std::size_t>(i)].id};
            updateStatusText();
            repaint();
            return;
        }
    }

    const auto hit = [pos](const auto& nodes) {
        for (int i = 0; i < static_cast<int>(nodes.size()); ++i)
            if (nodes[static_cast<std::size_t>(i)].box.contains(pos)) return i;
        return kNoMatch;
    };
    if (const int i = hit(outputs); i >= 0) {
        const bool onHeader = outputs[static_cast<std::size_t>(i)].expanded
            || pos.y <= outputs[static_cast<std::size_t>(i)].box.getY() + kCardHeaderH;
        if (onHeader) {
            const auto id = outputs[static_cast<std::size_t>(i)].id;
            if (!expandedOutputs.erase(id)) expandedOutputs.insert(id);
            selection = {Selection::Kind::Output, outputs[static_cast<std::size_t>(i)].id};
            updateStatusText();
            updateLayout();
            return;
        }
        selection = {Selection::Kind::Output, outputs[static_cast<std::size_t>(i)].id};
        updateStatusText();
        canvasContent.repaint();
        return;
    }
    if (const int i = hit(inputs); i >= 0) {
        // Clicking an input opens its tap card; clicking the card header again
        // closes it. Row clicks only select, so a socket drag never collapses
        // the card underneath the pointer.
        const bool onHeader = pos.y <= inputs[static_cast<std::size_t>(i)].box.getY()
                                          + kCardHeaderH;
        const auto id = inputs[static_cast<std::size_t>(i)].id;
        if (!inputs[static_cast<std::size_t>(i)].expanded || onHeader)
            if (!expandedInputs.erase(id)) expandedInputs.insert(id);
        selection = {Selection::Kind::Input, inputs[static_cast<std::size_t>(i)].id};
        updateStatusText();
        updateLayout();
        return;
    }
    if (selection.id != 0) {
        selection.id = 0;
        updateStatusText();
        canvasContent.repaint();
    }
}

void PatchesView::canvasMouseDrag(const juce::MouseEvent& e) {
    if (draggingBus) {
        dragPos = e.getPosition();
        if (!dragBusMoved
            && dragPos.getDistanceSquaredFrom(dragBusPressPos) > 16) {
            dragBusMoved = true; // ~4px: click stays a click, drag is a drag
        }
        if (dragBusMoved && dragBusIndex >= 0
            && dragBusIndex < static_cast<int>(buses.size())) {
            const auto id = buses[static_cast<std::size_t>(dragBusIndex)].id;
            // Free placement while dragging (Q1-A); updateLayout clamps the
            // card into the middle band.
            busY[id] = juce::jmax(0, dragPos.y - dragBusGrabOffset);
            busX[id] = dragPos.x - dragBusGrabOffsetX;
            updateLayout();
        }
        return;
    }
    if (!dragging) return;
    dragPos = e.getPosition();
    canvasContent.repaint();
}

void PatchesView::canvasMouseUp(const juce::MouseEvent& e) {
    if (draggingBus) {
        draggingBus = false;
        const int movedIndex = dragBusIndex;
        dragBusIndex = -1;
        // A press that never moved is a click: a collapsed pill opens, an
        // expanded body just selects.
        if (!dragBusMoved && movedIndex >= 0
            && movedIndex < static_cast<int>(buses.size())
            && !buses[static_cast<std::size_t>(movedIndex)].expanded) {
            expandedBuses.insert(buses[static_cast<std::size_t>(movedIndex)].id);
            updateLayout();
            canvasContent.repaint();
            return;
        }
        updateLayout();
        if (dragBusMoved && movedIndex >= 0
            && movedIndex < static_cast<std::size_t>(buses.size())) {
            // The moved card snaps to the nearest spot that overlaps nothing.
            // Only the dropped card shifts; the rest of the canvas never moves.
            const auto clashes = [&](const juce::Rectangle<int>& r) {
                for (std::size_t j = 0; j < buses.size(); ++j) {
                    if (static_cast<int>(j) == movedIndex) continue;
                    if (r.expanded(8, 8).intersects(buses[j].box)) return true;
                }
                return false;
            };
            const auto spot = buses[static_cast<std::size_t>(movedIndex)].box;
            if (clashes(spot)) {
                const auto movedId = buses[static_cast<std::size_t>(movedIndex)].id;
                const int bw = spot.getWidth(), bh = spot.getHeight();
                const int ox = spot.getX(), oy = spot.getY();
                int bestX = ox, bestY = oy;
                bool found = false;
                // Rings around the drop point, 8px apart; each ring tries
                // straight up/down first so the card keeps its column when it
                // can, then sides, then diagonals.
                for (int r = 8; r <= 1600 && !found; r += 8) {
                    const int cand[8][2] = {{0, -r}, {0, r}, {-r, 0}, {r, 0},
                                             {-r, -r}, {r, -r}, {-r, r}, {r, r}};
                    int bestD = std::numeric_limits<int>::max();
                    for (const auto& c : cand) {
                        const int cx = clampedBusX(ox + c[0]);
                        const int cy = juce::jmax(8, oy + c[1]);
                        const juce::Rectangle<int> rc(cx, cy, bw, bh);
                        if (clashes(rc)) continue;
                        const int dx = cx - ox, dy = cy - oy;
                        if (const int d = dx * dx + dy * dy; d < bestD) {
                            bestD = d;
                            bestX = cx;
                            bestY = cy;
                            found = true;
                        }
                    }
                }
                if (found) {
                    busX[movedId] = bestX;
                    busY[movedId] = bestY;
                    updateLayout();
                }
            }
        }
        canvasContent.repaint();
        return;
    }
    if (!dragging) return;
    const auto pos = e.getPosition();
    const std::uint32_t sourceId =
        (dragFromBus && dragIndex >= 0 && dragIndex < static_cast<int>(buses.size()))
            ? buses[static_cast<std::size_t>(dragIndex)].id
            : (dragIndex >= 0 && dragIndex < static_cast<int>(inputs.size())
                   ? inputs[static_cast<std::size_t>(dragIndex)].id
                   : 0);
    // One resolver for target, landing tap, and painted endpoint: the magnet,
    // the commit, and the cable paint cannot disagree. Self and cyclic
    // bus targets come back invalid and drop nothing.
    const auto target = resolveDropTarget(pos, dragFromBus, sourceId);

    if (dragFromBus) {
        if (dragIndex < 0 || dragIndex >= static_cast<int>(buses.size())) {
            dragging = false;
            dragIndex = -1;
            dragSocket = -1;
            rebuild();
            return;
        }
        const auto& node = buses[static_cast<std::size_t>(dragIndex)];
        pluginrack::Tap tap;
        if (dragSocket >= 0 && dragSocket < static_cast<int>(node.sockets.size())) {
            tap = node.sockets[static_cast<std::size_t>(dragSocket)].tap;
        } else {
            // No row grabbed: the cable leaves the whole strip, so it taps
            // the post-chain output — same rule as input pills. A destination
            // still lands the input sum unless a pad names a row.
            tap.kind = pluginrack::Tap::Kind::Output;
        }
        if (target.valid && !target.toBus) {
            const int oi = target.index;
            const auto toId = outputs[static_cast<std::size_t>(oi)].id;
            const auto [left, right] = dropGains(
                audioEngine.getBusRoutes(), [&](const auto& route) {
                    return route.busId == node.id && route.outputId == toId;
                });
            audioEngine.setBusRoute(node.id, toId, left, right);
            audioEngine.setBusRouteTap(node.id,
                                       outputs[static_cast<std::size_t>(oi)].id, tap);
            audioEngine.setBusRouteDestTap(
                node.id, outputs[static_cast<std::size_t>(oi)].id, target.destTap);
        } else if (target.valid && target.toBus) {
            const auto toId = buses[static_cast<std::size_t>(target.index)].id;
            const auto [left, right] = dropGains(
                audioEngine.getBusBusSends(), [&](const auto& send) {
                    return send.fromBusId == node.id && send.toBusId == toId;
                });
            audioEngine.setBusBusSend(node.id, toId, left, right);
            audioEngine.setBusBusSendTap(node.id, toId, tap);
            audioEngine.setBusBusSendDestTap(node.id, toId, target.destTap);
        }
    } else if (dragIndex >= 0) {
        const auto& input = inputs[static_cast<std::size_t>(dragIndex)];
        pluginrack::Tap tap;
        if (dragSocket >= 0 && dragSocket < static_cast<int>(input.sockets.size())) {
            tap = input.sockets[static_cast<std::size_t>(dragSocket)].tap;
        } else {
            tap.kind = pluginrack::Tap::Kind::Output;
        }
        if (target.valid && !target.toBus) {
            const int oi = target.index;
            audioEngine.connectSend(input.id, outputs[static_cast<std::size_t>(oi)].id, tap);
            audioEngine.setSendDestTap(
                input.id, outputs[static_cast<std::size_t>(oi)].id, target.destTap);
        } else if (target.valid && target.toBus) {
            const int bi = target.index;
            const auto toId = buses[static_cast<std::size_t>(bi)].id;
            const auto [left, right] = dropGains(
                audioEngine.getBusSends(), [&](const auto& send) {
                    return send.channelId == input.id && send.busId == toId;
                });
            audioEngine.setBusSend(input.id, toId, left, right);
            audioEngine.setBusSendTap(input.id, buses[static_cast<std::size_t>(bi)].id, tap);
            audioEngine.setBusSendDestTap(
                input.id, buses[static_cast<std::size_t>(bi)].id, target.destTap);
        }
    }

    dragging = false;
    dragIndex = -1;
    dragSocket = -1;
    rebuild();
    // Only a landed drop commits: a missed drop rebuilds to clear the drag
    // ghost but changes nothing for the peer to follow.
    if (target.valid && onPatchesChanged) onPatchesChanged();
}

void PatchesView::deleteCable(const Cable& cable) {
    if (cable.kind == Cable::Kind::InputToBus) {
        if (cable.from < 0 || cable.from >= static_cast<int>(inputs.size())
            || cable.to < 0 || cable.to >= static_cast<int>(buses.size())) return;
        audioEngine.setBusSend(inputs[static_cast<std::size_t>(cable.from)].id,
                               buses[static_cast<std::size_t>(cable.to)].id,
                               AudioEngine::kSendOffDb, AudioEngine::kSendOffDb);
    } else if (cable.kind == Cable::Kind::BusToBus) {
        if (cable.from < 0 || cable.from >= static_cast<int>(buses.size())
            || cable.to < 0 || cable.to >= static_cast<int>(buses.size())) return;
        audioEngine.setBusBusSend(buses[static_cast<std::size_t>(cable.from)].id,
                                  buses[static_cast<std::size_t>(cable.to)].id,
                                  AudioEngine::kSendOffDb, AudioEngine::kSendOffDb);
    } else if (cable.kind == Cable::Kind::BusToOutput) {
        if (cable.from < 0 || cable.from >= static_cast<int>(buses.size())
            || cable.to < 0 || cable.to >= static_cast<int>(outputs.size())) return;
        audioEngine.setBusRoute(buses[static_cast<std::size_t>(cable.from)].id,
                                outputs[static_cast<std::size_t>(cable.to)].id,
                                AudioEngine::kSendOffDb, AudioEngine::kSendOffDb);
    } else {
        if (cable.from < 0 || cable.from >= static_cast<int>(inputs.size())
            || cable.to < 0 || cable.to >= static_cast<int>(outputs.size())) return;
        audioEngine.removeSend(inputs[static_cast<std::size_t>(cable.from)].id,
                               outputs[static_cast<std::size_t>(cable.to)].id);
    }
    rebuild();
    if (onPatchesChanged) onPatchesChanged();
}

int PatchesView::selectedIndex() const {
    if (selection.id == 0) return -1;
    const std::vector<Node>* nodes = nullptr;
    switch (selection.kind) {
    case Selection::Kind::Input: nodes = &inputs; break;
    case Selection::Kind::Bus: nodes = &buses; break;
    case Selection::Kind::Output: nodes = &outputs; break;
    }
    for (int i = 0; i < static_cast<int>(nodes->size()); ++i)
        if ((*nodes)[static_cast<std::size_t>(i)].id == selection.id) return i;
    return -1;
}

void PatchesView::updateStatusText() {
    header.setStatus(juce::String(inputs.size()) + " inputs - "
                     + juce::String(buses.size()) + " buses - "
                     + juce::String(outputs.size()) + " outputs - "
                     + juce::String(cables.size()) + " patches"
                     + (selectedIndex() >= 0 ? " - showing selected" : ""));
}

int PatchesView::clampedBusX(int x) const {
    const int viewW = juce::jmax(0, canvasViewport.getWidth());
    const int w = juce::jmax(viewW, 3 * (kSidePad + kLabelW) + 60);
    const int bandMin = w / 4;
    const int bandMax = w * 3 / 4 - (kLabelW + 20);
    if (bandMax < bandMin) return (w - (kLabelW + 20)) / 2;
    return juce::jlimit(bandMin, bandMax, x);
}

void PatchesView::PatchViewport::visibleAreaChanged(const juce::Rectangle<int>&) {
    owner.updateLayout();
}

void PatchesView::updateLayout() {
    if (inUpdateLayout) return;
    inUpdateLayout = true;
    int y = 8;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto& node = inputs[i];
        node.expanded = expandedInputs.count(node.id) > 0;
        if (!node.expanded) {
            // Same width as the open card, so expanding never reflows the
            // column mid-drag.
            node.box = {kSidePad, y, kLabelW + 20, kPillH};
            node.port = {node.box.getRight() + 10, y + kPillH / 2};
            y += kRowH;
        } else {
            const int cardH = kCardHeaderH + kCardPad * 2
                              + static_cast<int>(node.sockets.size()) * kPointH;
            node.box = {kSidePad, y, kLabelW + 20, cardH};
            for (std::size_t s = 0; s < node.sockets.size(); ++s) {
                node.sockets[s].pos = {
                    node.box.getRight() + 10,
                    node.box.getY() + kCardHeaderH + kCardPad
                        + static_cast<int>(s) * kPointH + kPointH / 2};
            }
            node.port = node.sockets.empty() ? juce::Point<int>{node.box.getRight() + 10,
                                                                node.box.getCentreY()}
                                             : node.sockets.back().pos;
            y += cardH + 8;
        }
    }

    const int viewW = juce::jmax(0, canvasViewport.getWidth());
    const int w = juce::jmax(viewW, 3 * (kSidePad + kLabelW) + 60);
    int contentH = juce::jmax(y + 16, canvasViewport.getHeight());
    // Free placement (Q1-A): the bus lives in the middle 50% of the canvas
    // width, measured from the center — never out near the side columns,
    // where stacked vertical cables turn into one unreadable line. Cards
    // share one width so the clamp holds in both states.
    const int busCardW = kLabelW + 20;
    for (std::size_t i = 0; i < buses.size(); ++i) {
        auto& bus = buses[i];
        bus.expanded = expandedBuses.count(bus.id) > 0;
        const auto savedY = busY.find(bus.id);
        // Default sits in the gap between input rows, not on a row.
        int ry = juce::jmax(8, savedY != busY.end() ? savedY->second
                                            : 8 + kRowH / 2 + static_cast<int>(i) * kRowH);
        const auto savedX = busX.find(bus.id);
        int rx = clampedBusX(savedX != busX.end() ? savedX->second
                                                       : (w - busCardW) / 2);
        const int cardH = !bus.expanded ? kPillH
            : kCardHeaderH + kCardPad * 2
              + static_cast<int>(bus.sockets.size()) * kPointH;
        if (bus.id == keepVisibleBusId && keepVisibleBusId != 0) {
            // The touched card must not render clipped: if the visible
            // viewport cuts its top or sides, shift the DISPLAYED corner just
            // enough to fit. A bottom overflow is left alone — the canvas
            // grows for it, and lifting the card would clip its header
            // against the editor top. busX/busY keep the home spot, so the
            // card moves back on its own when it fits there again.
            const juce::Rectangle<int> want(rx, ry, busCardW, cardH);
            const auto viewPos = canvasViewport.getViewPosition();
            const juce::Rectangle<int> view(
                viewPos.x, viewPos.y,
                juce::jmax(1, canvasViewport.getViewWidth()),
                juce::jmax(1, canvasViewport.getViewHeight()));
            if (!view.contains(want)) {
                int nx = rx, ny = ry;
                if (want.getY() < view.getY()) ny = view.getY(); // top clipped: move down
                if (want.getX() < view.getX()) nx = view.getX();
                if (want.getRight() > view.getRight())
                    nx = view.getRight() - busCardW;
                rx = juce::jmax(0, nx);
                ry = juce::jmax(8, ny);
            }
        }
        if (!bus.expanded) {
            bus.box = {rx, ry, busCardW, kPillH};
            bus.portIn = {rx - 10, ry + kPillH / 2};
            bus.port = {bus.box.getRight() + 10, ry + kPillH / 2};
            contentH = juce::jmax(contentH, ry + kPillH + 16);
        } else {
            bus.box = {rx, ry, busCardW, cardH};
            bus.portIn = {rx - 10, ry + kCardHeaderH / 2};
            for (std::size_t s = 0; s < bus.sockets.size(); ++s) {
                bus.sockets[s].pos = {
                    bus.box.getRight() + 10,
                    bus.box.getY() + kCardHeaderH + kCardPad
                        + static_cast<int>(s) * kPointH + kPointH / 2};
            }
            bus.destSockets.resize(bus.sockets.size());
            for (std::size_t s = 0; s < bus.sockets.size(); ++s) {
                bus.destSockets[s].tap = bus.sockets[s].tap;
                bus.destSockets[s].pos = {
                    bus.box.getX() - 10, bus.sockets[s].pos.y};
            }
            bus.port = bus.sockets.empty()
                           ? juce::Point<int>{bus.box.getRight() + 10, bus.box.getCentreY()}
                           : bus.sockets.back().pos;
            contentH = juce::jmax(contentH, ry + cardH + 16);
        }
    }
    // Expanding grows a card in place, so it can land on a neighbour (BUS 14
    // over BUS 15). Shove the overlap aside with the smallest clearing move,
    // down first. Display-only like the keep-in-view nudge: busX/busY never
    // change, so collapse puts everything back.
    const auto shiftBusNode = [](Node& n, int dx, int dy) {
        const juce::Point<int> d(dx, dy);
        n.box.translate(dx, dy);
        n.port += d;
        n.portIn += d;
        for (auto& s : n.sockets) s.pos += d;
        for (auto& s : n.destSockets) s.pos += d;
    };
    constexpr int kPushGap = 8;
    for (int pass = 0; pass < static_cast<int>(buses.size()) * 2 + 4; ++pass) {
        bool moved = false;
        for (std::size_t a = 0; a < buses.size(); ++a) {
            for (std::size_t b = a + 1; b < buses.size(); ++b) {
                const bool aKeep = buses[a].expanded, bKeep = buses[b].expanded;
                if (!aKeep && !bKeep) continue; // collapsed pair: snap-on-drop owns it
                std::size_t keeper = a, mover = b;
                if (buses[a].id == keepVisibleBusId && keepVisibleBusId != 0) {
                    keeper = a; mover = b;
                } else if (buses[b].id == keepVisibleBusId && keepVisibleBusId != 0) {
                    keeper = b; mover = a;
                } else if (aKeep != bKeep) {
                    keeper = aKeep ? a : b;
                    mover = aKeep ? b : a;
                } // both expanded: the lower index keeps
                if (draggingBus
                    && (static_cast<int>(mover) == dragBusIndex
                        || static_cast<int>(keeper) == dragBusIndex)) {
                    continue; // the pointer owns the dragged card; snap handles the drop
                }
                const auto& k = buses[keeper].box;
                auto& m = buses[mover].box;
                if (!k.expanded(kPushGap, kPushGap).intersects(m)) continue;
                // The overlap always clears downward — the canvas grows, so
                // down never runs out of room. Up is off the table: lifting a
                // card clips its header against the editor top. Sideways only
                // when it clears sooner than going down.
                const int down = k.getBottom() + kPushGap - m.getY();
                const int right = k.getRight() + kPushGap - m.getX();
                const int left = m.getRight() + kPushGap - k.getX();
                int dx = 0, dy = down, best = down;
                if (right < best) { best = right; dx = right; dy = 0; }
                if (left < best) { best = left; dx = -left; dy = 0; }
                if (dx == 0 && dy == 0) continue;
                shiftBusNode(buses[mover], dx, dy);
                // Respect the editor bounds: never above the canvas top, never
                // outside the middle band.
                auto& mb = buses[mover].box;
                const int fixX = clampedBusX(mb.getX());
                const int fixY = juce::jmax(8, mb.getY());
                if (fixX != mb.getX() || fixY != mb.getY())
                    shiftBusNode(buses[mover], fixX - mb.getX(), fixY - mb.getY());
                contentH = juce::jmax(contentH, buses[mover].box.getBottom() + 16);
                moved = true;
            }
        }
        if (!moved) break;
    }
    // Single resize at the end: sizing once with the full extent (outputs
    // included) avoids toggling the scrollbar mid-layout.
    int oy = 8;
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        auto& node = outputs[i];
        node.expanded = expandedOutputs.count(node.id) > 0;
        if (!node.expanded) {
            node.box = {w - kSidePad - kLabelW - 20, oy, kLabelW + 20, kPillH};
            node.port = {node.box.getX() - 10, oy + kPillH / 2};
            oy += kRowH;
        } else {
            const int cardH = kCardHeaderH + kCardPad * 2
                              + static_cast<int>(node.sockets.size()) * kPointH;
            node.box = {w - kSidePad - kLabelW - 20, oy, kLabelW + 20, cardH};
            node.port = {node.box.getX() - 10, node.box.getY() + kCardHeaderH / 2};
            node.destSockets.resize(node.sockets.size());
            for (std::size_t s = 0; s < node.sockets.size(); ++s) {
                node.sockets[s].pos = {
                    node.box.getX() - 10,
                    node.box.getY() + kCardHeaderH + kCardPad
                        + static_cast<int>(s) * kPointH + kPointH / 2};
                node.destSockets[s].tap = node.sockets[s].tap;
                node.destSockets[s].pos = node.sockets[s].pos;
            }
            oy += cardH + 8;
        }
    }
    contentH = juce::jmax(contentH, juce::jmax(oy + 16, canvasViewport.getHeight()));
    canvasContent.setSize(w, contentH);
    canvasContent.repaint();
    inUpdateLayout = false;
}

void PatchesView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kPagePad);
    header.setBounds(area.removeFromTop(theme::ui::kHeaderH));
    area.removeFromTop(theme::ui::kHeaderGap);
    if (warningBar.isVisible()) {
        warningBar.setBounds(area.removeFromTop(warningBar.preferredHeight()));
        area.removeFromTop(theme::ui::kRowGap);
    }
    canvasViewport.setBounds(area);
    updateLayout();
}

void PatchesView::refreshWarnings(const pluginrack::SafetyWarnings& warnings) {
    const bool changed = warningBar.setWarnings(warnings);
    const bool show = !warnings.empty();
    const bool visibleChanged = warningBar.isVisible() != show;
    if (visibleChanged) warningBar.setVisible(show);
    if (visibleChanged || (changed && show)) resized();
}

void PatchesView::rebuild() {
    inputs.clear();
    buses.clear();
    outputs.clear();
    cables.clear();

    const auto& channels = audioEngine.getChannels();
    const auto& outList = audioEngine.getOutputs();
    for (const auto& ch : channels) {
        Node node;
        node.id = ch->id;
        node.name = ch->name;
        node.hue = ch->colourHue;
        Socket inputSocket;
        inputSocket.tap.kind = pluginrack::Tap::Kind::Input;
        inputSocket.label = "Input";
        node.sockets.push_back(inputSocket);
        for (std::size_t i = 0; i < ch->chain.size(); ++i) {
            const auto& item = ch->chain[i];
            // A tap names a row by (id, type). Built-in families mint ids
            // independently, so one strip can hold a Gate row and a Feedback
            // Suppressor row that are both id 1; the type keeps them distinct,
            // so every row is a source and no row disappears from the card.
            if (static_cast<int>(i) != pluginrack::firstChainItemIndex(ch->chain, item))
                continue;
            Socket socket;
            socket.tap.kind = pluginrack::Tap::Kind::Item;
            socket.tap.itemId = item.id;
            socket.tap.hasItemType = true;
            socket.tap.itemType = item.type;
            socket.label = chainItemLabel(*ch, item);
            node.sockets.push_back(socket);
        }
        Socket outputSocket;
        outputSocket.tap.kind = pluginrack::Tap::Kind::Output;
        outputSocket.label = "Output";
        node.sockets.push_back(outputSocket);
        inputs.push_back(std::move(node));
    }
    for (const auto& bus : audioEngine.getBuses()) {
        Node node;
        node.id = bus->id;
        node.name = bus->name;
        node.hue = bus->colourHue;
        Socket inputSocket;
        inputSocket.tap.kind = pluginrack::Tap::Kind::Input;
        inputSocket.label = "Input";
        node.sockets.push_back(inputSocket);
        for (std::size_t i = 0; i < bus->chain.size(); ++i) {
            const auto& item = bus->chain[i];
            if (static_cast<int>(i) != pluginrack::firstChainItemIndex(bus->chain, item))
                continue;
            Socket socket;
            socket.tap.kind = pluginrack::Tap::Kind::Item;
            socket.tap.itemId = item.id;
            socket.tap.hasItemType = true;
            socket.tap.itemType = item.type;
            socket.label = chainItemLabel(*bus, item);
            node.sockets.push_back(socket);
        }
        Socket outputSocket;
        outputSocket.tap.kind = pluginrack::Tap::Kind::Output;
        outputSocket.label = "Output";
        node.sockets.push_back(outputSocket);
        node.destSockets = node.sockets;
        buses.push_back(std::move(node));
    }
    for (const auto& out : outList) {
        Node node;
        node.id = out->id;
        node.name = out->name;
        node.hue = out->colourHue;
        Socket inputSocket;
        inputSocket.tap.kind = pluginrack::Tap::Kind::Input;
        inputSocket.label = "Input";
        node.sockets.push_back(inputSocket);
        for (std::size_t i = 0; i < out->chain.size(); ++i) {
            const auto& item = out->chain[i];
            if (static_cast<int>(i) != pluginrack::firstChainItemIndex(out->chain, item))
                continue;
            Socket socket;
            socket.tap.kind = pluginrack::Tap::Kind::Item;
            socket.tap.itemId = item.id;
            socket.tap.hasItemType = true;
            socket.tap.itemType = item.type;
            socket.label = chainItemLabel(*out, item);
            node.sockets.push_back(socket);
        }
        Socket outputSocket;
        outputSocket.tap.kind = pluginrack::Tap::Kind::Output;
        outputSocket.label = "Output";
        node.sockets.push_back(outputSocket);
        node.destSockets = node.sockets;
        outputs.push_back(std::move(node));
    }

    const auto forgetGone = [](std::set<std::uint32_t>& open, const std::vector<Node>& nodes) {
        std::erase_if(open, [&nodes](std::uint32_t id) {
            return std::none_of(nodes.begin(), nodes.end(),
                                [id](const Node& node) { return node.id == id; });
        });
    };
    forgetGone(expandedInputs, inputs);
    forgetGone(expandedBuses, buses);
    forgetGone(expandedOutputs, outputs);

    const auto indexOfChannel = [&channels](std::uint32_t id) {
        for (int i = 0; i < static_cast<int>(channels.size()); ++i)
            if (channels[static_cast<std::size_t>(i)]->id == id) return i;
        return kNoMatch;
    };
    const auto indexOfBus = [this](std::uint32_t id) {
        const auto& list = audioEngine.getBuses();
        for (int i = 0; i < static_cast<int>(list.size()); ++i)
            if (list[static_cast<std::size_t>(i)]->id == id) return i;
        return kNoMatch;
    };
    const auto indexOfOutput = [&outList](std::uint32_t id) {
        for (int i = 0; i < static_cast<int>(outList.size()); ++i)
            if (outList[static_cast<std::size_t>(i)]->id == id) return i;
        return kNoMatch;
    };

    // One cable per active send (gain above the -60 dB floor), coloured by
    // the destination strip's identity colour.
    for (int ci = 0; ci < static_cast<int>(channels.size()); ++ci) {
        for (int oi = 0; oi < static_cast<int>(outList.size()); ++oi) {
            const auto channelId = channels[static_cast<std::size_t>(ci)]->id;
            const auto outputId = outList[static_cast<std::size_t>(oi)]->id;
            const float gain = audioEngine.getSendGainL(channelId, outputId);
            if (gain <= AudioEngine::kSendOffDb) continue;
            Cable cable;
            cable.kind = Cable::Kind::InputToOutput;
            cable.from = ci;
            cable.to = oi;
            cable.tap = audioEngine.getSendTap(channelId, outputId);
            cable.destTap = audioEngine.getSendDestTap(channelId, outputId);
            cable.colour = theme::stripColour(
                outList[static_cast<std::size_t>(oi)]->colourHue);
            cables.push_back(cable);
        }
    }
    for (const auto& send : audioEngine.getBusSends()) {
        if (send->sendGainDbL.get() <= AudioEngine::kSendOffDb
            && send->sendGainDbR.get() <= AudioEngine::kSendOffDb)
            continue;
        const int ci = indexOfChannel(send->channelId);
        const int bi = indexOfBus(send->busId);
        if (ci < 0 || bi < 0) continue;
        Cable cable;
        cable.kind = Cable::Kind::InputToBus;
        cable.from = ci;
        cable.to = bi;
        cable.tap = audioEngine.getBusSendTap(send->channelId, send->busId);
        cable.destTap = audioEngine.getBusSendDestTap(send->channelId, send->busId);
        cable.colour = theme::stripColour(
            audioEngine.getBuses()[static_cast<std::size_t>(bi)]->colourHue);
        cables.push_back(cable);
    }
    for (const auto& route : audioEngine.getBusRoutes()) {
        if (route->sendGainDbL.get() <= AudioEngine::kSendOffDb
            && route->sendGainDbR.get() <= AudioEngine::kSendOffDb)
            continue;
        const int bi = indexOfBus(route->busId);
        const int oi = indexOfOutput(route->outputId);
        if (bi < 0 || oi < 0) continue;
        Cable cable;
        cable.kind = Cable::Kind::BusToOutput;
        cable.from = bi;
        cable.to = oi;
        cable.tap = audioEngine.getBusRouteTap(route->busId, route->outputId);
        cable.destTap = audioEngine.getBusRouteDestTap(route->busId, route->outputId);
        cable.colour = theme::stripColour(
            outList[static_cast<std::size_t>(oi)]->colourHue);
        cables.push_back(cable);
    }
    for (const auto& send : audioEngine.getBusBusSends()) {
        if (send->sendGainDbL.get() <= AudioEngine::kSendOffDb
            && send->sendGainDbR.get() <= AudioEngine::kSendOffDb)
            continue;
        const int fi = indexOfBus(send->fromBusId);
        const int ti = indexOfBus(send->toBusId);
        if (fi < 0 || ti < 0) continue;
        Cable cable;
        cable.kind = Cable::Kind::BusToBus;
        cable.from = fi;
        cable.to = ti;
        cable.tap = audioEngine.getBusBusSendTap(send->fromBusId, send->toBusId);
        cable.destTap = audioEngine.getBusBusSendDestTap(send->fromBusId, send->toBusId);
        cable.colour = theme::stripColour(
            audioEngine.getBuses()[static_cast<std::size_t>(ti)]->colourHue);
        cables.push_back(cable);
    }

    if (selection.id != 0 && selectedIndex() < 0)
        selection.id = 0;

    updateStatusText();
    updateLayout();
}
