// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-2] The limits of a map of the Networks page (mx/network_map.h). Here, apart, because the parts of a map
// (mx/map_detail.h) are cut to them too.
#pragma once

#include <QtCore/QString>

namespace mx {

inline constexpr int kMapMaxNodes = 2000;      // of one map; what is left out is counted in nodesLeftOut
inline constexpr int kMapMaxSteps = 500;       // of one run; what is left out is counted in stepsLeftOut
inline constexpr int kMapUserRuns = 5;         // searches of the user a network keeps
inline constexpr int kMapOwnRuns = 20;         // runs the program made by itself, kept while the map is watched
inline constexpr int kMapMaxRuns = kMapUserRuns + kMapOwnRuns;
inline constexpr int kMapTextMax = 200;        // characters of a text: a name, the words of a search
inline constexpr int kMapMaxCounters = 12;     // of one network (NetworkPlugin::mapCounters)
// inside a part (mx/map_detail.h): what no network needs more of. Each network's writer bounds its own lists by what
// they mean (ed3kmap::kMaxFiles, ...); these only make sure that nothing a part holds grows without end
inline constexpr int kMapMaxList = kMapMaxNodes;   // entries of a list in a part
inline constexpr int kMapMaxBytes = 1024;          // bytes of a byte array in a part (Gnutella's table: 1,024)

// A text of others (a name, a program, a file, the user's search words) as a map may hold it and a view may draw it in a
// row or a label of one line; every text of a map follows it (clampToLimits puts one that does not through mapText):
//   - goes: control characters (category Cc: C0 with tab and line breaks, DEL, C1) and the line and paragraph
//     separators (Zl, Zp), so that a text is one line; every format character (Cf: the marks and embeddings that turn
//     the direction of a text, zero width spaces, U+FEFF, the word joiner, the soft hyphen, an interlinear annotation
//     from U+FFF9 to its U+FFFB with the words in it (some programs hide them), the tag characters, so the
//     flags of England, Scotland and Wales show as a black flag) but the zero width non-joiner and joiner (U+200C,
//     U+200D); private use characters (Co: they draw as a box, or as what a font of the system that made them puts
//     there); the noncharacters (U+FFFE, U+FFFF, U+FDD0 to U+FDEF, ...); a surrogate without its other half, anywhere
//   - U+200C and U+200D stay after a visible character (a letter, digit, symbol or mark: in the scripts of India they
//     follow a virama, which is a mark) when a visible character follows them, and after a mark also at the end of a
//     word (the chillu letters of Malayalam: a virama and U+200D). Persian and the scripts of India need them inside a
//     word, emoji between their parts (a family is one picture through them). At the start of a text, after a space,
//     one after the other or after a letter at the end of a word they show nothing, and they go
//   - a combining mark (categories Mn, Me) stays when it follows a visible character and at most kMapMarksMax of them
//     follow it: real writing stacks up to four (Vietnamese two, Thai three, Hebrew with its points and accents and
//     the scripts of India four), a flood of them draws over the rows above and below
//   - every space (category Zs: the no-break space, the ideographic space, ...) becomes a plain space; spaces at the
//     start and the end go, several in a row become one
//   - letters, digits, punctuation, symbols, spacing marks (Mc) and the characters this Unicode version of Qt does not
//     know yet (Cn: the letters and emoji of a newer version, which a peer's system may already have) stay as they are
//   - at most kMapTextMax UTF-16 code units, cut between two characters as the user sees them (a letter with its marks,
//     an emoji sequence), never inside one
// A text that follows the rule comes out unchanged.
inline constexpr int kMapMarksMax = 4;
QString mapText(const QString &outside);
// the text follows the rule: mapText() would give it back unchanged (cheaper than comparing: it builds nothing)
bool isMapText(QStringView text);

} // namespace mx
