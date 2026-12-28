// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/network_map.h"

#include <QtCore/QTextBoundaryFinder>

namespace mx {

QString mapName(MapId m)
{
    if (m == MapId::I2p) return QStringLiteral("I2P");
    const Net n = netOf(m);
    return n == Net::Unknown ? QString() : netName(n);
}

namespace {
// what the rule of mapText() (mx/map_limits.h) does with one character
enum class Kind { Keep, Drop, Space, Joiner, Mark };
Kind kindOf(char32_t u)
{
    if (u < 0x80) {
        if (u >= 0x21 && u < 0x7F) return Kind::Keep;
        return u == 0x20 ? Kind::Space : Kind::Drop;
    }
    if (u == 0x200C || u == 0x200D) return Kind::Joiner;
    if ((u & 0xFFFE) == 0xFFFE || (u >= 0xFDD0 && u <= 0xFDEF)) return Kind::Drop;   // noncharacters
    switch (QChar::category(u)) {
    case QChar::Other_Control:
    case QChar::Separator_Line:
    case QChar::Separator_Paragraph:
    case QChar::Other_Format:
    case QChar::Other_PrivateUse:
    case QChar::Other_Surrogate: return Kind::Drop;
    case QChar::Separator_Space: return Kind::Space;
    case QChar::Mark_NonSpacing:
    case QChar::Mark_Enclosing: return Kind::Mark;
    default: return Kind::Keep;   // letters, digits, punctuation, symbols, spacing marks, not yet assigned
    }
}

// One pass of the rule. With `out` null it only checks: false at the first character the rule would change, and the
// text is not copied. With `out` it writes the text that follows the rule (and returns whether it was already so)
bool applyRule(QStringView in, QString *out)
{
    if (!out && in.size() > kMapTextMax) return false;
    const qsizetype stop = kMapTextMax + 32;           // enough to cut at a character boundary below kMapTextMax
    bool same = true, any = false, space = false;      // any: something is kept; space: one waits for the next character
    bool visible = false;                              // the last one kept is one a mark or a joiner may follow
    char32_t joiner = 0;                               // a joiner waiting for the next visible character
    bool joinerAfterMark = false;                      // ... after a mark (a virama): it stays at the end of a word too
    int marks = 0;
    qsizetype noEnd = -1;                              // from here on no U+FFFB follows (an annotation without its end)
    const auto change = [&] {
        same = false;
        return out != nullptr;                         // checking: stop here
    };
    const auto put = [&](char32_t u) {
        if (out) out->append(QChar::fromUcs4(u));
    };
    for (qsizetype i = 0; i < in.size(); ++i) {
        if (out && out->size() >= stop) {
            change();
            break;
        }
        char32_t u = in.at(i).unicode();
        if (QChar::isHighSurrogate(u) && i + 1 < in.size() && QChar::isLowSurrogate(in.at(i + 1).unicode())) {
            u = QChar::surrogateToUcs4(char16_t(u), in.at(i + 1).unicode());
            ++i;
        }
        switch (kindOf(u)) {
        case Kind::Drop:
            if (!change()) return false;
            if (u == 0xFFF9 && (noEnd < 0 || i < noEnd)) {   // an interlinear annotation: its words go up to its end
                const qsizetype end = in.indexOf(QChar(0xFFFB), i + 1);
                if (end < 0) noEnd = i;
                else i = end;
            }
            break;
        case Kind::Space:
            if (u != 0x20 || space || !any || (joiner && !joinerAfterMark))   // another space, a second one, one at
                if (!change()) return false;                                 // the start, one after a lone joiner
            if (joiner && joinerAfterMark) put(joiner);
            joiner = 0;
            if (any) {
                space = true;
                visible = false;
                marks = 0;
            }
            break;
        case Kind::Joiner:
            if (!visible || space || joiner) {
                if (!change()) return false;
                break;
            }
            joiner = u;
            joinerAfterMark = marks > 0;               // the last one kept is a mark: nothing else came since
            break;
        case Kind::Mark:
            if (!visible || space || marks >= kMapMarksMax) {
                if (!change()) return false;
                break;
            }
            if (joiner) put(joiner);
            joiner = 0;
            put(u);
            ++marks;
            any = true;
            break;
        case Kind::Keep:
            if (space) put(0x20);
            if (joiner) put(joiner);
            space = false;
            joiner = 0;
            put(u);
            visible = any = true;
            marks = 0;
            break;
        }
    }
    if (space || (joiner && !joinerAfterMark))         // at the end
        if (!change()) return false;
    if (joiner && joinerAfterMark) put(joiner);
    if (out && out->size() > kMapTextMax) {
        QTextBoundaryFinder f(QTextBoundaryFinder::Grapheme, *out);
        f.setPosition(kMapTextMax);
        if (!f.isAtBoundary()) f.toPreviousBoundary();
        out->truncate(qMax<qsizetype>(0, f.position()));
        // what the cut left at the end: a space, a joiner after a space (one after a letter or a mark stays, as at the end
        // of the text)
        while (!out->isEmpty() && out->back() == QLatin1Char(' ')) out->chop(1);
    }
    return same;
}
} // namespace

QString mapText(const QString &outside)
{
    if (isMapText(outside)) return outside;            // most texts: shared, not copied
    QString out;
    out.reserve(qMin<qsizetype>(outside.size(), kMapTextMax + 32));
    applyRule(outside, &out);
    return out;
}

bool isMapText(QStringView text)
{
    // most texts of a map are ASCII: those are checked here, the rest by the whole rule
    if (text.size() > kMapTextMax) return false;
    bool space = true;                                 // a space here would be one at the start or a second one
    for (const QChar c : text) {
        const char16_t u = c.unicode();
        if (u >= 0x80) return applyRule(text, nullptr);
        if (u == 0x20) {
            if (space) return false;
            space = true;
        } else if (u < 0x21 || u == 0x7F) {
            return false;
        } else {
            space = false;
        }
    }
    return !space || text.isEmpty();
}

bool clampToLimits(NetworkMap &map)
{
    // first only read: a map within the limits is not touched, so the lists it shares with the plugin stay shared
    const NetworkMap &in = map;
    const qsizetype nodes = qMin<qsizetype>(in.nodes.size(), kMapMaxNodes), runs = qMin<qsizetype>(in.runs.size(), kMapMaxRuns);
    QList<qsizetype> overNodes, overRuns;      // a text, byte array or list over the limits (mapfields::over)
    for (qsizetype i = 0; i < nodes; ++i)
        if (mapfields::over(in.nodes.at(i))) overNodes << i;
    for (qsizetype i = 0; i < runs; ++i)
        if (in.runs.at(i).steps.size() > kMapMaxSteps || mapfields::over(in.runs.at(i))) overRuns << i;
    const bool figures = in.detail.overLimits();
    if (overNodes.isEmpty() && overRuns.isEmpty() && !figures && in.nodes.size() == nodes && in.runs.size() == runs)
        return false;

    if (map.nodes.size() > nodes) {
        map.nodesLeftOut += int(map.nodes.size() - nodes);
        map.nodes.resize(nodes);
    }
    for (const qsizetype i : std::as_const(overNodes))
        mapfields::cut(map.nodes[i]);
    if (map.runs.size() > runs) map.runs.resize(runs);   // the newest first: the oldest go
    for (const qsizetype i : std::as_const(overRuns)) {
        MapRun &r = map.runs[i];
        if (r.steps.size() > kMapMaxSteps) {
            r.stepsLeftOut += int(r.steps.size() - kMapMaxSteps);
            r.steps.resize(kMapMaxSteps);
        }
        mapfields::cut(r);
    }
    map.detail.cutToLimits();
    return true;
}

} // namespace mx
