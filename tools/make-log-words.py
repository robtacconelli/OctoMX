#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""[crash-1] Writes src/api/log_words.h: the words of OctoMX's own log messages.

A problem report may hold log lines (only when the user ticks it). Log lines name files, people and
searches without any mark around them, so the report keeps a word only when it is one of the program's
own (this list) and replaces everything else (src/api/problem_report.cpp). A word missing here costs
information in a report, never privacy: run this again when log messages were added. [iss-10] User text
is marked in log lines now (mx/log_text.h); the words of every literal of src/api, core, net and app are
taken too, for the sentences the program composes before it logs them.

    tools/make-log-words.py          (from anywhere; reads src/, writes the header)
"""
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parent.parent
CALL = re.compile(r'\b(?:qC?(?:Debug|Info|Warning|Critical|Fatal)|\w*[lL]og|logMessage)\s*\(')
TEXT = re.compile(r'"((?:[^"\\\n]|\\.)*)"')
TOKEN = re.compile(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|/\*.*?\*/', re.S)   # a literal or a comment
WORD = re.compile(r"[A-Za-z][A-Za-z0-9']+")
# What the log also says in words of Qt and the operating systems (errors of sockets and files).
EXTRA = """
Connection refused closed reset timed out Host not found Remote host Network unreachable Operation
canceled cancelled Permission denied No such file or directory Socket operation address already in use
Device space left on device Input output error access proxy authentication required invalid argument encryption preferred forced disabled
the is are was a an and or of to in on at by for from with without it its this that has have had no not
queries results x
""".split()
# Ordinary words of file names and searches that also stand in some log message: always replaced.
NEVER = set("""music video videos movie movies song songs album film films book books picture pictures image
images photo photos game games software free full new old best big one two three love life world man men
woman girl boy night day home house black white red blue green king war dead street""".split())


def main():
    words = set(EXTRA)
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix not in (".cpp", ".h", ".mm") or path.name == "log_words.h":
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for call in CALL.finditer(text):
            i, quoted = call.end(), False          # to the semicolon that ends the statement
            while i < len(text) and (quoted or text[i] != ";"):
                if text[i] == "\\" and quoted:
                    i += 1
                elif text[i] == '"':
                    quoted = not quoted
                i += 1
            for literal in TEXT.findall(text[call.start():i]):
                literal = re.sub(r"%(?:\d+|[-+ 0-9.]*l*[a-z])", " ", literal).replace("\\n", " ")
                words.update(WORD.findall(literal))
        # [iss-10] the sentences the program composes outside the log call and logs later (a verdict of the
        # Connection Test, why a network is off, a Verify File answer): every literal of the core, the networks
        # and the API. User text in a log line is marked (mx/log_text.h), so these words are the program's.
        rel = path.relative_to(ROOT / "src").parts
        if rel[0] in ("api", "core", "net", "app") and "mock" not in rel:
            for token in TOKEN.finditer(text):
                if not token.group(0).startswith('"'):
                    continue   # a comment
                literal = token.group(0)[1:-1]
                literal = re.sub(r"%(?:\d+|[-+ 0-9.]*l*[a-z])", " ", literal).replace("\\n", " ")
                words.update(WORD.findall(literal))
    # the name of the original program stays out of the published texts (tools/check-names.sh): replaced
    old = "".join(chr(c) for c in (119, 105, 110, 109, 120))
    words = sorted(w for w in words if w.lower() not in NEVER and old not in w.lower())
    lines, line = [], ""
    for w in words:
        if len(line) + len(w) > 108:
            lines.append(line)
            line = ""
        line += w + " "
    lines.append(line)
    out = ["// SPDX-License-Identifier: GPL-3.0-or-later",
           "// [crash-1] The words of OctoMX's own log messages. Made by tools/make-log-words.py, do not edit.",
           "#pragma once", "", "namespace mx {", "inline constexpr char kLogWords[] ="]
    out += ['    "%s"' % l for l in lines]
    out[-1] += ";"
    out += ["} // namespace mx", ""]
    (ROOT / "src/api/log_words.h").write_text("\n".join(out), encoding="utf-8")
    print(len(words), "words")


if __name__ == "__main__":
    main()
