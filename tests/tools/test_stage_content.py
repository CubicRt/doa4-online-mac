"""Content guard for the DOA2U stage work: no number table, picture or sound of the games may enter a commit.

The converted stages are the player's own game content. Our code reads them from the player's files, so a commit that
holds a long number table or a long hex or base64 text under the stage paths, or a binary file or a path of somebody's
own PC anywhere, is a mistake until somebody says otherwise in ALLOWED, with a reason (a path is never allowed). The
guard reads the added lines of every commit in a range, so a table that was added and removed again inside the range is
reported too: it stays in the history.

Tests:  py -3 -I tests/tools/test_stage_content.py -v
Guard:  py -3 -I tests/tools/test_stage_content.py --range A..B [--exclude REF ...] [--repo DIR]
        exit 0 clean, 1 one line per hit (commit, file, line, reason), 2 the check could not be made.

This file is watched by its own guard, so the fixtures below are built at run time.
"""

import argparse
import base64
import contextlib
import fnmatch
import io
import os
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

# (path in the repository, name of the table) -> why it is ours. A binary file has the name "(binary)".
ALLOWED = {}

# Number tables and long texts are looked for here; binary files and absolute paths in every file.
WATCHED = ("*stage*", "*sea_*", "*bunny*", "*host_sfx*", "*upscale*", "tools/doa2u_importer/stages/*")
MAX_NUMBERS = 16
MAX_BLOB = 200


class GuardError(Exception):
    """The check could not be made. Never the same as clean."""


# ---- reading a source file into tokens and bracket groups --------------------------------------------------------


class Token:
    """kind: num, id, str, op, nl (Python only) or grp. A group holds its items; `code` marks a block of statements."""

    def __init__(self, kind, text, line, end=None):
        self.kind, self.text, self.line, self.end = kind, text, line, end or line
        self.items, self.code, self.escapes, self.joined = [], False, 0, False


C_TYPES = (".h", ".hpp", ".hh", ".c", ".cc", ".cpp", ".cxx", ".inl", ".inc", ".def", ".hlsl", ".hlsli", ".glsl", ".cs", ".js")
C_TOKEN = re.compile(r"""
  (?P<com>//(?:\\\r?\n|[^\n])*|/\*.*?(?:\*/|\Z))
 |(?P<raw>(?:u8|[uUL])?R"(?P<mark>[^()\\\s"]{0,16})\((?P<rawtext>.*?)\)(?P=mark)")
 |(?P<str>(?:u8|[uUL])?"(?P<text>(?:\\.|[^"\\\n])*)"?)
 |(?P<chr>(?:u8|[uUL])?'(?:\\[^\n][^'\n]*|[^'\\\n]+)')
 |(?P<num>0[xX](?:'?[0-9A-Fa-f.])+(?:[pP][+-]?\d+)?\w*|(?:\d(?:'?\d)*\.?(?:\d(?:'?\d)*)?|\.\d+)(?:[eE][+-]?\d+)?\w*)
 |(?P<id>[^\W\d]\w*)
 |(?P<op>::|->|[=!<>+\-*/%&|^]=|[^\s\w])
""", re.VERBOSE | re.DOTALL)
PY_TOKEN = re.compile(r"""
  (?P<com>\#[^\n]*)
 |(?P<str>(?P<prefix>[rRbBuUfFtT]{0,2})(?P<quote>\"{3}|'{3}|"|')(?P<text>(?:\\.|(?!(?P=quote)).)*?)(?P=quote))
 |(?P<num>0[xXbBoO][0-9A-Fa-f_]+|(?:\d[\d_]*\.?[\d_]*|\.\d[\d_]*)(?:[eE][+-]?\d+)?[jJ]?)
 |(?P<id>[^\W\d]\w*)
 |(?P<cont>\\\r?\n)
 |(?P<nl>\n)
 |(?P<op>[=!<>:+\-*/%&|^@]=|[^\s\w])
""", re.VERBOSE | re.DOTALL)
TEXT_TOKEN = re.compile(r"""
  (?P<str>"(?P<text>(?:\\.|[^"\\\n])*)")
 |(?P<num>(?:0[xX][0-9A-Fa-f]+|(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)[uUlLfFzZ]{0,3}(?!\w))
 |(?P<id>\w+)
 |(?P<op>::|[^\s\w])
""", re.VERBOSE)
ESCAPE = re.compile(r"\\(x[0-9A-Fa-f]+|[0-7]{1,3}|\r?\n|.)", re.DOTALL)
CLOSER = {"(": ")", "[": "]", "{": "}"}
# words that may stand before a bracket without being the name of what is called or indexed
KEYWORDS = frozenset("return in yield else and or not if is print case co_return elif while for assert del".split())
CONSTANT = re.compile(r"k[A-Z]\w*|[A-Z][A-Z0-9_]*|true|false|null|nullptr|True|False|None")


def mode_of(path):
    ext = os.path.splitext(path.lower())[1]
    return "c" if ext in C_TYPES else "py" if ext in (".py", ".pyi") else "text"


def string_token(match, line, raw):
    """A string's text with its escapes blanked out (same length), and how many of them were bytes given as numbers."""
    text = match.group("rawtext") if match.groupdict().get("rawtext") is not None else match.group("text")
    token = Token("str", text, line, line + match.group().count("\n"))
    if not raw:
        token.escapes = sum(1 for e in ESCAPE.finditer(text) if e.group(1)[0] == "x" or e.group(1)[0].isdigit())
        token.text = ESCAPE.sub(lambda e: " " * (len(e.group()) - 1) + ("\n" if e.group()[-1] == "\n" else " "), text)
    return token


def lex(text, mode):
    """(tokens, comments); a comment is (first line, text), and comments with nothing between them are one."""
    pattern = {"c": C_TOKEN, "py": PY_TOKEN, "text": TEXT_TOKEN}[mode]
    tokens, comments = [], []
    line, last, comment_at = 1, 0, None
    for match in pattern.finditer(text):
        line += text.count("\n", last, match.start())
        last = match.start()
        kind = match.lastgroup
        kind = next(k for k in ("com", "raw", "str", "chr", "num", "id", "cont", "nl", "op")
                    if match.groupdict().get(k) is not None)
        if kind == "com":
            body = re.sub(r"(?m)^[ \t]*(?://+|/\*+|\*+/?|#+)|\*/", lambda m: " " * len(m.group()), match.group())
            if comments and comment_at == len(tokens):
                first, before = comments[-1]
                comments[-1] = (first, before + "\n" * (line - first - before.count("\n")) + body)
            else:
                comments.append((line, body))
            comment_at = len(tokens)
        elif kind in ("raw", "str"):
            raw = kind == "raw" or "r" in (match.groupdict().get("prefix") or "").lower()
            tokens.append(string_token(match, line, raw))
        elif kind == "nl":
            tokens.append(Token("nl", "", line))
            if comment_at == len(tokens) - 1:  # the end of a comment line does not part it from the next one
                comment_at = len(tokens)
        elif kind != "cont":
            tokens.append(Token("num" if kind == "chr" else kind, match.group(), line))
    return tokens, comments


def is_op(token, *texts):
    return token.kind == "op" and token.text in texts


def drop_template(items):
    """Take `<...>` off the end of items when it stands behind a name: std::array<float, 3>{ and static_cast<int>(."""
    depth = 0
    for i in range(len(items) - 1, -1, -1):
        if is_op(items[i], ">"):
            depth += 1
        elif is_op(items[i], "<"):
            depth -= 1
            if depth == 0:
                if i and items[i - 1].kind == "id":
                    del items[i:]
                return
        elif items[i].kind not in ("id", "num") and not is_op(items[i], "::", ",", "*", "&"):
            return


def is_enum(items):
    for token in reversed(items):
        if is_op(token, ";", "=") or token.kind == "grp":
            return False
        if token.kind == "id" and token.text == "enum":
            return True
    return False


def group(tokens, mode):
    """The tokens as a tree of brackets. A bracket without its partner is an ordinary token."""
    root = Token("grp", "", 1)
    stack = [root]

    def dissolve():
        lost = stack.pop()
        stack[-1].items += [Token("op", lost.text, lost.line)] + lost.items

    for token in tokens:
        items = stack[-1].items
        if is_op(token, "(", "[", "{"):
            if mode == "c" and items and is_op(items[-1], ">"):
                drop_template(items)
            opened = Token("grp", token.text, token.line)
            opened.code = mode == "c" and token.text == "{" and is_enum(items)
            stack.append(opened)
        elif is_op(token, ")", "]", "}"):
            if token.text not in [CLOSER[g.text] for g in stack[1:]]:
                continue
            while CLOSER[stack[-1].text] != token.text:
                dissolve()
            closed = stack.pop()
            closed.end = token.end
            closed.code = closed.code or (mode == "c" and any(is_op(t, ";") for t in closed.items))
            stack[-1].items.append(closed)
        elif token.kind == "nl" and len(stack) > 1:
            continue
        else:
            if token.kind == "str" and mode != "text":
                plus = len(items) > 1 and is_op(items[-1], "+") and items[-2].kind == "str"
                if plus or (items and items[-1].kind == "str"):
                    if plus:
                        items.pop()
                    before = items[-1]
                    before.text += token.text
                    before.escapes += token.escapes
                    before.end, before.joined = token.end, True
                    continue
            items.append(token)
    while len(stack) > 1:
        dissolve()
    return root


# ---- what is a table ---------------------------------------------------------------------------------------------

HEX = re.compile(r"(?:0[xX])?[0-9A-Fa-f]{2,}")
BASE64 = re.compile(r"[A-Za-z0-9+/]+={0,2}")
NUMBER_LIST = re.compile(r"[\s,;]*(?:[+-]?(?:0[xX][0-9A-Fa-f]+|(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)f?(?:[\s,;]+|$))+")
COMPARISONS = ("==", "!=", "<=", ">=")
REGEX_MARKS = ("|", "?", "^", "$", chr(92))
DIGEST_LENGTHS = (32, 40, 56, 64, 96, 128)  # md5, git and sha sums: a few of them are pins, not data


class Hit:
    def __init__(self, line, end, name, reason):
        self.line, self.end, self.name, self.reason = line, end, name, reason
        self.commit = self.path = None


def callee_start(items, i):
    """Where the name before the bracket at i begins, or None: Vec3( np.array( doa4::Key{"""
    if items[i].text == "[" or not i or items[i - 1].kind != "id" or items[i - 1].text in KEYWORDS:
        return None
    i -= 1
    while i > 1 and is_op(items[i - 1], "::", ".", "->") and items[i - 2].kind == "id":
        i -= 2
    return i


def is_subscript(items, i, mode):
    before = items[i - 1] if i and items[i].text == "[" and mode != "text" else None
    return before is not None and (before.kind in ("grp", "str") or (before.kind == "id" and before.text not in KEYWORDS))


def is_constant(items, i):
    """kWalk, WALK, true, Mode::Loop, Mode.LOOP; the names in front of :: and . go with the last one."""
    scoped = i > 0 and is_op(items[i - 1], "::")
    while i + 2 < len(items) and is_op(items[i + 1], "::", ".") and items[i + 2].kind == "id":
        scoped = scoped or is_op(items[i + 1], "::")
        i += 2
    return bool(CONSTANT.fullmatch(items[i].text)) or (scoped and items[i].text[0].isupper())


def string_numbers(token):
    if token.escapes:
        return token.escapes
    return len(re.findall(r"[^\s,;]+", token.text)) if NUMBER_LIST.fullmatch(token.text) else 0


def split(items, *marks, words=()):
    parts = [[]]
    for token in items:
        if is_op(token, *marks) or (token.kind == "id" and token.text in words):
            parts.append([])
        else:
            parts[-1].append(token)
    return parts


def part_numbers(items, mode):
    """(numbers, made of constants only) of one value. `scale * 1.5f` is a calculation, not a table entry."""
    if any(is_op(t, *(COMPARISONS + REGEX_MARKS if mode == "text" else COMPARISONS)) for t in items):
        return 0, False
    names = set()
    for i, token in enumerate(items):
        if token.kind == "grp" and callee_start(items, i) is not None:
            names.update(range(callee_start(items, i), i))
    count, constant = 0, True
    for i, token in enumerate(items):
        if token.kind == "id" and i not in names and not is_constant(items, i):
            return 0, False
        if token.kind == "num":
            count += 1
        elif token.kind == "str":
            count += string_numbers(token)
        elif token.kind == "grp" and not is_subscript(items, i, mode):
            inner, inner_constant = group_numbers(token, mode)
            constant = constant and inner_constant
            # u32(data, 4) reads something; Vec3(1, 2, 3) is three numbers
            if inner_constant or callee_start(items, i) is None or token.text != "(":
                count += inner
    return count, constant


def group_numbers(token, mode):
    if token.code:
        return 0, False
    count, constant = 0, True
    for value in split(token.items, ",", ";"):
        parts = split(value, "=")[-1:]
        for part in split(parts[0], ":", "?", words=("if", "else") if mode == "py" else ()):
            inner, inner_constant = part_numbers(part, mode)
            count += inner
            constant = constant and inner_constant
    return count, constant


def looks_random(text):
    return len(set(text)) >= 10 and all(re.search(p, text) for p in ("[A-Z]", "[a-z]", "[0-9]"))


def blob_size(words):
    """Characters of hex or base64 in these words, 0 when they are something else or too few."""
    if not words:
        return 0
    is_hex = all(HEX.fullmatch(w) for w in words)
    if not is_hex and not looks_random("".join(words)):
        return 0
    digests = [w for w in words if HEX.fullmatch(w) and len(w) in DIGEST_LENGTHS]
    size = sum(map(len, words)) - (sum(map(len, digests)) if len(digests) <= MAX_NUMBERS else 0)
    return size if size > MAX_BLOB else 0


def text_blobs(text):
    """(start, end, size) of each run of hex or base64 words in plain text."""
    words = list(re.finditer(r"[^\s,\"'\\]+", text))
    found = []

    def runs(starts, goes_on):
        run = []
        for word in words + [None]:
            joined = word and (not run or not text[run[-1].end():word.start()].strip(" \t\r\n,"))
            if joined and starts(word.group()):
                run.append(word)
                continue
            if run and joined and goes_on(word.group()):
                run.append(word)
            size = blob_size([w.group() for w in run])
            if size:
                found.append((run[0].start(), run[-1].end(), size))
            run = [word] if word and not joined and starts(word.group()) else []

    runs(HEX.fullmatch, lambda w: False)
    runs(lambda w: len(w) >= 32 and BASE64.fullmatch(w), BASE64.fullmatch)
    for word in words:  # base85, base64url: one unbroken word of any kind
        if len(word.group()) > MAX_BLOB and "://" not in word.group() and looks_random(word.group()):
            found.append((word.start(), word.end(), len(word.group())))
    found.sort()
    return [f for i, f in enumerate(found) if not any(f[0] < g[1] for g in found[:i])]


def data_strings(token):
    for item in token.items:
        if item.kind == "str":
            yield item
        elif item.kind == "grp" and not item.code:
            yield from data_strings(item)


class Scanner:
    def __init__(self, mode, whole=None):
        self.mode, self.whole, self.hits = mode, whole, []

    def table(self, line, end, name, count):
        self.hits.append(Hit(line, end, name, f"holds {count} numbers (limit {MAX_NUMBERS})"))

    def blob(self, line, end, name, size):
        self.hits.append(Hit(line, end, name, f"holds {size} characters of hex or base64 (limit {MAX_BLOB})"))

    def name(self, items, i, outer):
        """The name the value at i is given to: `kName[3] = `, `NAME: list = `, `kName{`, `Call(`; else the outer one."""
        start = i
        while start and not (is_op(items[start - 1], ";", ",") or items[start - 1].kind == "nl"
                             or (items[start - 1].kind == "grp" and items[start - 1].code)):
            start -= 1
        before = items[start:i]
        marks = [k for k, t in enumerate(before) if is_op(t, "=")]
        if marks and self.mode == "py" and len(before) > 1 and is_op(before[1], ":"):
            before = before[:1]
        elif marks:
            before = before[:marks[-1]]
        while before and before[-1].kind == "grp" and before[-1].text == "[":
            before = before[:-1]
        if before and before[-1].kind == "id" and before[-1].text not in KEYWORDS:
            return before[-1].text
        return outer

    def items(self, items, outer, runs):
        """Look at everything in a list of tokens; with runs also at numbers that stand in it without a bracket."""
        for i, token in enumerate(items):
            if token.kind == "grp":
                self.group(items, i, outer)
            elif token.kind == "str":
                self.string(token, self.name(items, i, outer))
        if runs:
            self.runs(items, outer)

    def runs(self, items, outer):
        run, count = [], 0
        for i in range(len(items) + 1):
            token = items[i] if i < len(items) else None
            more = None
            if token is None:
                pass
            elif token.kind == "num":
                more = 1
            elif is_op(token, ",", "+", "-", chr(92)) or (self.mode == "text" and is_op(token, ";")):
                more = 0
            elif token.kind == "grp" and not token.code and not is_subscript(items, i, self.mode):
                inner, constant = group_numbers(token, self.mode)
                named = callee_start(items, i) is not None
                if not named or (self.mode == "c" and constant):  # X(1, 2) X(3, 4): the rows of a macro table
                    more = inner
            elif self.mode == "c" and token.kind == "id" and i + 1 < len(items) and items[i + 1].kind == "grp" \
                    and callee_start(items, i + 1) == i:
                more = 0
            if more is not None:
                count += more
                run.append(i)
                continue
            if count > MAX_NUMBERS and not any(group_numbers(items[k], self.mode)[0] > MAX_NUMBERS
                                               for k in run if items[k].kind == "grp"):
                filled = [k for k in run if items[k].kind != "op"]
                self.table(items[filled[0]].line, items[filled[-1]].end, self.name(items, filled[0], outer), count)
            run, count = [], 0

    def group(self, items, i, outer):
        token = items[i]
        if token.code:
            self.items(token.items, None, True)
            return
        name = self.name(items, i, outer)
        if not is_subscript(items, i, self.mode):
            count, _ = group_numbers(token, self.mode)
            if count > MAX_NUMBERS:
                self.table(token.line, token.end, name or self.whole, count)
                return
            words = [s.text.strip() for s in data_strings(token)]
            size = blob_size([w for w in words if len(w) >= 16 and (HEX.fullmatch(w) or BASE64.fullmatch(w))])
            if size:
                self.blob(token.line, token.end, name or self.whole, size)
                return
        self.items(token.items, name, False)

    def string(self, token, name):
        if string_numbers(token) > MAX_NUMBERS:
            self.table(token.line, token.end, name, string_numbers(token))
            return
        self.plain(token.text, token.line, name, token.end if token.joined else None)

    def plain(self, text, line, name, end=None):
        """The text of a string or a comment. `end` is given when its lines cannot be told apart any more."""
        for hit in scan_plain(text, None):
            first, last = (line, end) if end else (line + hit.line - 1, line + hit.end - 1)
            self.hits.append(Hit(first, last, name or hit.name, hit.reason))


def scan_plain(text, whole):
    scanner = Scanner("text", whole)
    scanner.items(group(lex(text, "text")[0], "text").items, None, True)
    for start, stop, size in text_blobs(text):
        line, end = text.count("\n", 0, start) + 1, text.count("\n", 0, stop) + 1
        if not any(h.line <= end and line <= h.end for h in scanner.hits):
            scanner.blob(line, end, None, size)
    return scanner.hits


def scan_text(path, text):
    """Every number table and long hex or base64 text of a file, by line."""
    mode = mode_of(path)
    if mode == "text":
        hits = scan_plain(text, "(whole file)" if path.lower().endswith(".json") else None)
    else:
        tokens, comments = lex(text, mode)
        scanner = Scanner(mode)
        scanner.items(group(tokens, mode).items, None, True)
        for line, comment in comments:
            scanner.plain(comment, line, None)
        hits = scanner.hits
    return sorted(hits, key=lambda h: (h.line, h.end))


def watched(path):
    return any(fnmatch.fnmatchcase(path.lower(), pattern) for pattern in WATCHED)


def scan_blob(path, data):
    """What a file must not hold, whichever commit brought it."""
    try:
        text = None if b"\0" in data else data.decode("utf-8")
    except UnicodeDecodeError:
        text = None
    if text is None:
        return [Hit(1, sys.maxsize, "(binary)", "is a binary file")]
    return scan_text(path, text) if watched(path) else []


USER_PATH = re.compile(r"(?:[A-Za-z]:|[\\/]mnt[\\/][A-Za-z]|[\\/][A-Za-z])[\\/]+users[\\/]|[\\/]home[\\/]+[\w.-]+[\\/]", re.I)


def path_lines(text):
    return [i for i, line in enumerate(text.split("\n"), 1) if USER_PATH.search(line)]


# ---- the commits of a range --------------------------------------------------------------------------------------


def git(repo, *args, data=None):
    # GIT_DIR and its like are set while a hook runs and would send every command to another repository
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
    done = subprocess.run(["git", "-C", repo, *args], input=data if data is not None else b"", capture_output=True,
                          env=env, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    if done.returncode:
        said = done.stderr.decode("utf-8", "replace").strip().splitlines()
        raise GuardError(f"git {args[0]} failed ({done.returncode}): {said[0] if said else 'no message'}")
    return done.stdout


def commit_id(repo, ref):
    try:
        return git(repo, "rev-parse", "--verify", "--end-of-options", ref + "^{commit}").decode("ascii").strip()
    except GuardError as error:
        raise GuardError(f"no commit {ref!r}: {error}") from None


def changed_files(repo, old, new):
    """{path: (blob before or None, blob after)} of the files that `new` has and `old` has not, or not like this."""
    fields = git(repo, "diff-tree", "-r", "-z", "--raw", "--no-renames", "--no-abbrev", old, new).split(b"\0")
    files = {}
    for info, path in zip(fields[0::2], fields[1::2]):
        _, mode, before, after, status = info.split(b" ")
        if status[:1] == b"D" or mode == b"160000":  # gone, or another repository
            continue
        files[path.decode("utf-8", "surrogateescape")] = (
            None if status[:1] == b"A" or info.startswith(b":160000") else before.decode("ascii"), after.decode("ascii"))
    return files


def added_lines(repo, before, after, line_count):
    if before is None:
        return set(range(1, line_count + 1))
    if before == after:  # only the file mode changed
        return set()
    patch = git(repo, "diff", "--no-ext-diff", "--no-textconv", "--no-color", "--text", "-U0", "--inter-hunk-context=0",
                before, after)
    lines = set()
    for start, count in re.findall(rb"(?m)^@@ -\S+ \+(\d+)(?:,(\d+))? @@", patch):
        lines.update(range(int(start), int(start) + (int(count) if count else 1)))
    return lines


def commit_hits(repo, commit, parents):
    """(hits, paths looked at). For a merge only what is in none of its parents."""
    sides = [changed_files(repo, parent, commit) for parent in parents]
    hits, paths = [], []
    for path in sorted(set(sides[0]).intersection(*sides[1:])):
        after = sides[0][path][1]
        data = git(repo, "cat-file", "blob", after)
        paths.append(path)
        lines = set.intersection(*(added_lines(repo, side[path][0], after, data.count(b"\n") + 1) for side in sides))
        found = [h for h in scan_blob(path, data) if any(h.line <= n <= h.end for n in lines)]
        for n in path_lines(data.decode("utf-8", "replace")):
            if n in lines and not any(h.name == "(binary)" for h in found):
                hit = Hit(n, n, None, "absolute path of somebody's PC")
                hit.is_path = True
                found.append(hit)
        for hit in sorted(found, key=lambda h: h.line):
            hit.commit, hit.path = commit, path
            hits.append(hit)
    return hits, paths


def run_guard(repo, commit_range, exclude=(), allowed=None):
    """Raises GuardError when any part of the range could not be read."""
    allowed = ALLOWED if allowed is None else allowed
    ends = commit_range.split("..")
    if len(ends) != 2 or not all(ends) or ends[1].startswith("."):
        raise GuardError(f"the range must be A..B, not {commit_range!r}")
    first, last = (commit_id(repo, end) for end in ends)
    skip = ["^" + commit_id(repo, ref) for ref in exclude]
    everything = git(repo, "rev-list", last, "^" + first).split()
    if first != last and not everything:
        raise GuardError(f"the range {commit_range!r} runs backwards")
    ours = git(repo, "rev-list", "--reverse", "--topo-order", "--parents", last, "^" + first, *skip).decode("ascii")
    empty = git(repo, "hash-object", "-t", "tree", "--stdin").decode("ascii").strip()
    result = argparse.Namespace(hits=[], commits=0, skipped=0, files=set())
    for line in ours.splitlines():
        commit, *parents = line.split()
        hits, paths = commit_hits(repo, commit, parents or [empty])
        result.commits += 1
        result.files.update(paths)
        result.hits += [h for h in hits if not (h.name and (allowed.get((h.path, h.name)) or "").strip())]
    result.skipped = len(everything) - result.commits
    return result


def describe(hit):
    if getattr(hit, "is_path", False) or hit.name == "(binary)":
        said = hit.reason
    else:
        said = f"table {hit.name or 'without a name'} {hit.reason}"
    return f"{hit.commit[:12]} {hit.path}:{hit.line}: {said}"


def guard_main(argv):
    parser = argparse.ArgumentParser(description="content guard over a range of commits", allow_abbrev=False)
    parser.add_argument("--range", required=True, metavar="A..B")
    parser.add_argument("--exclude", action="append", default=[], metavar="REF", help="commits of REF are not ours")
    parser.add_argument("--repo", default=ROOT, metavar="DIR")
    args = parser.parse_args(argv)
    try:
        result = run_guard(args.repo, args.range, args.exclude)
        lines = [describe(hit).encode("ascii", "backslashreplace").decode("ascii") for hit in result.hits]
    except Exception as error:  # a fault must not leave with 1, which means hits
        print(f"guard could not check {args.range}: {type(error).__name__}: {error}", file=sys.stderr)
        return 2
    looked = (f"{result.commits} commit(s), {len(result.files)} file(s), {sum(map(watched, result.files))} of them watched; "
              f"{result.skipped} commit(s) skipped")
    if lines:
        print("\n".join(lines))
        print(f"{len(lines)} hit(s) in {looked}", file=sys.stderr)
        return 1
    print("clean: " + looked)
    return 0


# ---- tests -------------------------------------------------------------------------------------------------------


def nums(count, start=1):
    return ", ".join(str(start + i) for i in range(count))


def c_array(name, count, start=1):
    return f"static const int {name}[{count}] = {{{nums(count, start)}}};\n"


def blob_text(length):
    """Made-up base64 text of exactly `length` characters."""
    data = bytes((i * 37 + i // 7 + 11) % 256 for i in range(length))
    return base64.b64encode(data).decode("ascii")[:length]


def hex_text(length):
    return bytes((i * 73 + 29) % 256 for i in range(length)).hex()[:length]


class Scan(unittest.TestCase):
    """What counts as a table, on made-up sources."""

    def names(self, path, text):
        return [hit.name for hit in scan_text(path, text)]

    def count_in(self, path, text):
        hits = scan_text(path, text)
        self.assertEqual(len(hits), 1, [h.reason for h in hits])
        return int(re.search(r"(\d+) numbers", hits[0].reason).group(1))

    def test_array_of_17_numbers_is_reported(self):
        hits = scan_text("src/x_stage.h", "// ours\n\n" + c_array("kName", 17))
        self.assertEqual([(h.line, h.name) for h in hits], [(3, "kName")])
        self.assertIn("17 numbers", hits[0].reason)

    def test_array_of_16_numbers_is_not(self):
        self.assertEqual(scan_text("src/x_stage.h", c_array("kName", 16)), [])

    def test_python_list_and_nested_lists_are_counted(self):
        row = "(1, 2, 3), "
        self.assertEqual(self.count_in("tools/x_stage.py", "NAME = [" + row * 6 + "]\n"), 18)
        self.assertEqual(scan_text("tools/x_stage.py", "NAME = [" + row * 5 + "]\n"), [])

    def test_nested_braces_suffixes_and_signs(self):
        row = "    {-1.5f, 0x1Fu, 12u, .5f, 1e-3f, {-7, 1'000ull}},\n"  # seven numbers
        text = "inline constexpr Row kRows[3] = {\n" + row * 3 + "};\n"
        self.assertEqual(self.count_in("src/x_stage.h", text), 21)
        self.assertEqual(scan_text("src/x_stage.h", "constexpr Row kRows[2] = {\n" + row * 2 + "};\n"), [])

    def test_array_over_many_lines_covers_all_of_them(self):
        text = "int a;\nstatic const float kLong[] = {\n" + "  1.0f,\n" * 20 + "};\nint b;\n"
        hits = scan_text("src/x_stage.cpp", text)
        self.assertEqual([(h.line, h.end) for h in hits], [(2, 23)])

    def test_constructors_casts_and_named_fields_are_numbers_too(self):
        for row in ("Vec3(1.0f, 2.0f, 3.0f)", "{.x = 1.0f, .y = 2.0f, .z = 3.0f}", "std::array<int, 3>{1, 2, 3}",
                    "Key(kWalk, 1, 2, Mode::Loop, 3)", "{float(1), static_cast<float>(2), (float)3}"):
            with self.subTest(row=row):
                text = "const auto kRows = {" + ", ".join([row] * 6) + "};\n"
                self.assertEqual(self.count_in("src/x_stage.cpp", text), 18)

    def test_numbers_chosen_by_a_condition(self):
        rows = "".join(f"  'k{i}': (1.5, {i}, 3) if kind == 7 else (4, 5, 6),\n" for i in range(3))
        self.assertEqual(self.count_in("tools/x_stage.py", "lit = {\n" + rows + "}\n"), 18)
        rows = "".join(f"  kind == 7 ? {i} : 4,\n" for i in range(9))
        self.assertEqual(self.count_in("src/x_stage.cpp", "const int kLit[] = {\n" + rows + "};\n"), 18)

    def test_names(self):
        cases = (
            ("src/x_stage.cpp", "std::array<int, 17> kStd = {{" + nums(17) + "}};", "kStd"),
            ("src/x_stage.cpp", "void F() {\n  int n = 0;\n  const int local[] = {" + nums(17) + "};\n}", "local"),
            ("src/x_stage.cpp", "const int kBrace[17]{" + nums(17) + "};", "kBrace"),
            ("tools/x_stage.py", "TABLE: list[int] = [" + nums(17) + "]", "TABLE"),
            ("tools/x_stage.py", "PTS = np.array([" + nums(17) + "], dtype=np.float32)", "PTS"),
            ("tools/x_stage.py", "def f():\n    return [" + nums(17) + "]", None),
            ("tools/x_stage.json", '{"fish": [' + nums(17) + '], "n": "x"}', "(whole file)"),
        )
        for path, text, name in cases:
            with self.subTest(name=name, path=path):
                self.assertEqual(self.count_in(path, text), 17)
                self.assertEqual(self.names(path, text), [name])

    def test_call_and_macro_with_many_numbers(self):
        self.assertEqual(self.names("src/x_stage.cpp", "void F() { Fill(" + nums(17) + "); }\n"), ["Fill"])
        self.assertEqual(scan_text("src/x_stage.cpp", "void F() { Fill(" + nums(16) + "); }\n"), [])
        rows = "#define FISH(X) \\\n" + "  X(1, 2, 3) \\\n" * 6
        self.assertEqual(len(scan_text("src/x_stage.h", rows)), 1)

    def test_numbers_without_brackets(self):
        self.assertEqual(len(scan_text("src/x_stage.inc", nums(17) + ",\n")), 1)
        self.assertEqual(scan_text("src/x_stage.inc", nums(16) + ",\n"), [])
        self.assertEqual(len(scan_text("tools/x_stage.csv", "1;2;3\n" * 6)), 1)
        self.assertEqual(len(scan_text("tools/x_stage.py", "A = " + nums(17) + "\n")), 1)

    def test_long_text_is_reported(self):
        inside, over = blob_text(MAX_BLOB), blob_text(MAX_BLOB + 1)
        self.assertEqual((len(inside), len(over)), (200, 201))
        wrapped = [blob_text(304)[i:i + 76] for i in range(0, 304, 76)]
        cases = (
            ("base64 C", "src/x_stage.cpp", 'const char* kB = "%s";\n', over, inside),
            ("base64 py", "tools/x_stage.py", "B = b'%s'\n", over, inside),
            ("hex", "tools/x_stage.py", "B = bytes.fromhex('%s')\n", hex_text(MAX_BLOB + 1), hex_text(MAX_BLOB)),
            ("raw", "src/x_stage.cpp", 'auto k = R"x(%s)x";\n', over, inside),
            ("comment", "src/x_stage.cpp", "// %s\nint a;\n", over, inside),
            ("json", "tools/x_stage.json", '{"d": "%s"}\n', over, inside),
        )
        for label, path, shape, long_text, short_text in cases:
            with self.subTest(label=label):
                self.assertEqual(len(scan_text(path, shape % long_text)), 1)
                self.assertEqual(scan_text(path, shape % short_text), [])
        shapes = (
            ("adjacent C", "src/x_stage.cpp", "const char k[] =\n" + "\n".join(f'  "{w}"' for w in wrapped) + ";\n"),
            ("adjacent py", "tools/x_stage.py", "B = (\n" + "\n".join(f"  b'{w}'" for w in wrapped) + "\n)\n"),
            ("plus", "tools/x_stage.py", "B = (" + " +\n  ".join(f'"{w}"' for w in wrapped) + ")\n"),
            ("list", "tools/x_stage.py", "B = [" + ",\n  ".join(f'"{w}"' for w in wrapped) + "]\n"),
            ("block", "tools/x_stage.py", 'B = """\n' + "\n".join(wrapped) + '\n"""\n'),
            ("bare", "tools/x_stage.txt", "\n".join(wrapped) + "\n"),
            ("hex dump", "tools/x_stage.txt", " ".join(hex_text(240)[i:i + 2] for i in range(0, 240, 2)) + "\n"),
        )
        for label, path, text in shapes:
            with self.subTest(label=label):
                self.assertEqual(len(scan_text(path, text)), 1)

    def test_byte_escapes_and_numbers_as_text(self):
        back = chr(92)
        for path, shape in (("src/x_stage.cpp", 'const char k[] = "%s";\n'), ("tools/x_stage.py", 'k = b"%s"\n')):
            with self.subTest(path=path):
                self.assertEqual(self.names(path, shape % ((back + "x9c") * 17)), ["k"])
                self.assertEqual(scan_text(path, shape % ((back + "x9c") * 16)), [])
        self.assertEqual(self.names("src/x_stage.cpp", 'auto k = R"(' + "1.5 -2 3\n" * 6 + ')";\n'), ["k"])
        self.assertEqual(self.names("tools/x_stage.py", 'K = "' + ("1 2 3" + back + "n") * 6 + '".split()\n'), ["K"])
        self.assertEqual(scan_text("tools/x_stage.py", 'K = "' + ("1 2 3" + back + "n") * 5 + '".split()\n'), [])

    def test_table_in_a_comment_is_reported(self):
        text = "int a;\n// {" + nums(9) + ",\n//  " + nums(9) + "}\nint b;\n"
        self.assertEqual([(h.line, h.end) for h in scan_text("src/x_stage.cpp", text)], [(2, 3)])
        self.assertEqual(len(scan_text("tools/x_stage.py", "# [" + nums(17) + "]\n")), 1)

    def test_ordinary_code_is_not(self):
        body = "".join(f"  Set(state, {i}, {i}.5f);\n  if (n == {i}) return {i};\n" for i in range(12))
        cases = (
            ("function", "src/x_stage.cpp", "int F(int n) {\n" + body + "  return 0;\n}\n"),
            ("switch", "src/x_stage.cpp", "int F(int n) { switch (n) {\n"
             + "".join(f"  case {i}: return {i * 2};\n" for i in range(20)) + "  }\n}\n"),
            ("enum", "src/x_stage.h", "enum class Kind : uint8_t {\n"
             + "".join(f"  kKind{i} = {i},\n" for i in range(20)) + "};\n"),
            ("fields", "src/x_stage.h", "struct S {\n" + "".join(f"  float a{i}[3] = {{0, 0, 0}};\n" for i in range(9))
             + "};\n"),
            ("reads", "tools/x_stage.py", "ROW = [" + ", ".join(f"u32(data, {i * 4})" for i in range(20)) + "]\n"),
            ("statements", "tools/x_stage.py", "".join(f"put(buf, {i}, {i})\nx{i} = {i}\n" for i in range(20))),
            ("subscripts", "tools/x_stage.py", "R = [" + ", ".join(f"row[{i}]" for i in range(20)) + "]\n"),
            ("constant subscripts", "src/x_stage.h", "int r[] = {" + ", ".join(f"kRow[{i}]" for i in range(20)) + "};\n"),
            ("offsets", "tools/x_stage.py", "R = [" + ", ".join(f"base + {i * 4}" for i in range(20)) + "]\n"),
            ("repeat", "tools/x_stage.py", "PAD = [0] * 256\n"),
            ("dimensions", "src/x_stage.h", "extern int kA" + "[3]" * 20 + ";\n"),
            ("comparisons", "src/x_stage.cpp", "static_assert(" + " && ".join(
                f"Size({i}, 2) == {i * 2}" for i in range(12)) + ");\n"),
            ("formula", "tools/x_stage.py", "V = (" + ", ".join(
                " + ".join(f"m[{i}][{k}] * v[{k}]" for k in range(3)) for i in range(3)) + ")\n"),
            ("regex", "tools/x_stage.py", 'R = re.compile(r"^(?:' + "|".join(f"{i}[4-9]" for i in range(12)) + ')$")\n'),
            ("comment prose", "src/x_stage.cpp", "// Room 1 has 2 doors, 3 walls (4 or 5), 6 lamps, 7 fish and 8 palms.\n"
             "// It took 9 runs, 10 tries, 11 days, 12 nights; 13 is unlucky, 14 is not, 15, 16 and 17 are.\n"),
            ("long prose", "tools/x_stage.py", 'T = ("the stage is read from the files of the player "\n'
             + '     "and nothing of it is kept in the program "\n' * 6 + ")\n"),
            ("digests", "tools/x_stage.py", "PINS = {" + ", ".join(
                f'"f{i}": "{hex_text(80)[i:i + 64]}"' for i in range(8)) + "}\n"),
            ("rule", "tools/x_stage.py", "# " + "-" * 240 + "\nLINE = '" + "=" * 240 + "'\n"),
            ("apostrophes", "docs/x_stage.md", "It isn't 1 and it isn't 2 (see 3.\n" * 20),
        )
        for label, path, text in cases:
            with self.subTest(label=label):
                self.assertEqual([(h.line, h.reason) for h in scan_text(path, text)], [])

    def test_table_inside_ordinary_code_is_still_seen(self):
        text = "int F(int n) {\n  if (n) {\n    Use(n, {" + nums(17) + "});\n  }\n  return n;\n}\n"
        self.assertEqual([h.line for h in scan_text("src/x_stage.cpp", text)], [3])
        # an #if with two opening lines leaves a brace open; the table after it still counts
        text = "#if A\nint F() {\n#else\nint G() {\n#endif\n  return 0;\n}\n" + c_array("kAfter", 17)
        self.assertEqual(self.names("src/x_stage.cpp", text), ["kAfter"])

    def test_two_tables_are_two_hits(self):
        text = c_array("kOne", 17) + c_array("kFew", 3) + c_array("kTwo", 40)
        self.assertEqual(self.names("src/x_stage.h", text), ["kOne", "kTwo"])

    def test_watched_paths(self):
        for path in ("src/doa4_stage_x.h", "src/Doa4Stages.cpp", "src/doa4_sea_data.h", "src/a_bunny_b.h",
                     "src/doa4_host_sfx.cpp", "tools/upscale_run.py", "tools/doa2u_importer/stages/tables.py",
                     "tools/doa2u_importer/stages/deep/x.bin", "tests/tools/test_stage_content.py"):
            with self.subTest(path=path):
                self.assertTrue(watched(path))
        for path in ("src/doa4_boot.cpp", "tools/doa2u_importer/afs.py", "README.md"):
            with self.subTest(path=path):
                self.assertFalse(watched(path))

    def test_absolute_user_path_is_reported(self):
        back = chr(92)
        for line in ("C:/" + "Users/me/x", "c:" + back + "users" + back + "me", "C:" + back * 2 + "Users" + back * 2 + "me",
                     "/c/" + "Users/me", "/mnt/c/" + "Users/me", "x=/home" + "/me/x", back + "home" + back + "me" + back):
            with self.subTest(line=line):
                self.assertEqual(path_lines("ok\n" + line + "\nok\n"), [2])
        for line in ("/home/<name>/x", "GET /users/me", "home/me/x", "Users/me", "C:/games/x"):
            with self.subTest(line=line):
                self.assertEqual(path_lines(line + "\n"), [])

    def test_binary_data(self):
        for path in ("src/x_stage.dat", "src/other.dat"):  # watched or not
            with self.subTest(path=path):
                self.assertEqual([h.name for h in scan_blob(path, b"RIFF\0\1\2")], ["(binary)"])
                self.assertEqual([h.name for h in scan_blob(path, b"a" * 9000 + b"\0")], ["(binary)"])
                self.assertEqual([h.name for h in scan_blob(path, b"\x89\xfe\xff")], ["(binary)"])
                self.assertEqual(scan_blob(path, b"// caf\xc3\xa9\n"), [])
        table = c_array("kName", 17).encode("ascii")
        self.assertEqual([h.name for h in scan_blob("src/x_stage.h", table)], ["kName"])
        self.assertEqual(scan_blob("src/other.h", table), [])

    def test_this_file_is_clean(self):
        with open(os.path.abspath(__file__), "rb") as f:
            data = f.read()
        self.assertEqual([(h.line, h.reason) for h in scan_blob("tests/tools/test_stage_content.py", data)], [])
        self.assertEqual(path_lines(data.decode("utf-8")), [])


class Repo:
    """A temporary repository of made-up files."""

    def __init__(self, case):
        self.tmp = tempfile.TemporaryDirectory(prefix="stage_guard_")
        case.addCleanup(self.tmp.cleanup)
        self.dir = self.tmp.name
        self.git("init", "-q", "-b", "main")

    def git(self, *args):
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
        head = ["git", "-C", self.dir, "-c", "core.autocrlf=false", "-c", "commit.gpgsign=false", "-c",
                "core.hooksPath=no-hooks", "-c", "user.name=T", "-c", "user.email=t@example.invalid"]
        done = subprocess.run(head + list(args), capture_output=True, env=env,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if done.returncode:
            raise AssertionError(f"git {args}: {done.stderr.decode('utf-8', 'replace')}")
        return done.stdout.decode("utf-8").strip()

    def write(self, files):
        for path, data in files.items():
            full = os.path.join(self.dir, path)
            if data is None:
                os.remove(full)
                continue
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, "wb") as f:
                f.write(data if isinstance(data, bytes) else data.encode("utf-8"))
        self.git("add", "-A")

    def commit(self, files):
        self.write(files)
        self.git("commit", "-q", "--allow-empty", "-m", "step")
        return self.git("rev-parse", "HEAD")


class Guard(unittest.TestCase):
    """Which lines of which commits are looked at."""

    def setUp(self):
        self.repo = Repo(self)
        self.base = self.repo.commit({"src/other.h": "int a;\n"})

    def hits(self, commit_range=None, **options):
        result = run_guard(self.repo.dir, commit_range or f"{self.base}..HEAD", **options)
        return [(h.commit, h.path, h.line) for h in result.hits]

    def test_listed_array_with_reason_passes(self):
        path = "src/x_stage.h"
        commit = self.repo.commit({path: c_array("kName", 17) + c_array("kOther", 17)})
        listed = {(path, "kName"): "drawn by us, 2026-12-20"}
        self.assertEqual(self.hits(), [(commit, path, 1), (commit, path, 2)])
        self.assertEqual(self.hits(allowed=listed), [(commit, path, 2)])
        self.assertEqual(len(self.hits(allowed={(path, "kName"): "  "})), 2)
        self.assertEqual(len(self.hits(allowed={("src/y_stage.h", "kName"): "drawn by us"})), 2)

    def test_table_without_a_name_cannot_be_listed(self):
        path = "tools/x_stage.py"
        self.repo.commit({path: "def f():\n    return [" + nums(17) + "]\n"})
        self.assertEqual(len(self.hits(allowed={(path, None): "why", (path, ""): "why"})), 1)

    def test_array_added_and_removed_inside_the_range_is_reported(self):
        first = self.repo.commit({"src/x_stage.h": "int a;\n" + c_array("kName", 17)})
        self.repo.commit({"src/x_stage.h": "int a;\n"})
        self.assertEqual(self.hits(), [(first, "src/x_stage.h", 2)])

    def test_table_spread_over_commits_is_judged_as_it_stands(self):
        path = "src/x_stage.h"
        row1, row2, row3 = ("  " + nums(10, start) + ",\n" for start in (1, 11, 21))

        def commit(*rows, after=""):
            return self.repo.commit({path: "int kRows[] = {\n" + "".join(rows) + "};\n" + after})

        commit(row1)
        self.assertEqual(self.hits(), [])
        second = commit(row1, row2)
        self.assertEqual(self.hits(), [(second, path, 1)])
        # a line elsewhere in the file does not make the old table ours again, a line inside it does
        third = commit(row1, row2, after="int more;\n")
        self.assertEqual(self.hits(f"{second}..HEAD"), [])
        fourth = commit(row1, row2, row3, after="int more;\n")
        self.assertEqual(self.hits(f"{third}..HEAD"), [(fourth, path, 1)])
        # twenty numbers are left, but taking a row out adds no line
        commit(row1, row3, after="int more;\n")
        self.assertEqual(self.hits(f"{fourth}..HEAD"), [])

    def test_only_added_lines_are_searched_for_paths_in_every_file(self):
        bad = "// C:/" + "Users/me\n"
        for path in ("src/x_stage.h", "src/plain.h"):
            with self.subTest(path=path):
                before = self.repo.git("rev-parse", "HEAD")
                first = self.repo.commit({path: "int a;\n" + bad})
                self.assertEqual(self.hits(f"{before}..HEAD"), [(first, path, 2)])
                self.repo.commit({path: "int a;\n" + bad + "int b;\n"})
                self.assertEqual(self.hits(f"{first}..HEAD"), [])

    def test_unwatched_file_and_rename_to_a_watched_name(self):
        text = c_array("kName", 17)
        self.repo.commit({"src/boot.h": text})
        self.assertEqual(self.hits(), [])
        moved = self.repo.commit({"src/boot.h": None, "src/boot_stage.h": text})
        self.assertEqual(self.hits(), [(moved, "src/boot_stage.h", 1)])

    def test_binary_file(self):
        for path in ("tools/doa2u_importer/stages/a.bin", "src/plain.bin"):
            with self.subTest(path=path):
                before = self.repo.git("rev-parse", "HEAD")
                commit = self.repo.commit({path: b"\0\1\2"})
                self.assertEqual(self.hits(f"{before}..HEAD"), [(commit, path, 1)])
                self.assertEqual(self.hits(f"{before}..HEAD", allowed={(path, "(binary)"): "our icon"}), [])
                changed = self.repo.commit({path: b"\0\1\3"})
                self.assertEqual(self.hits(f"{commit}..HEAD"), [(changed, path, 1)])
                self.repo.commit({path: None})
                self.assertEqual(self.hits(f"{changed}..HEAD"), [])

    def test_first_commit_of_a_history(self):
        self.repo.git("checkout", "-q", "--orphan", "fresh")
        commit = self.repo.commit({"src/x_stage.h": c_array("kName", 17)})
        self.assertEqual(self.hits(), [(commit, "src/x_stage.h", 1)])

    def test_merge_and_exclude(self):
        path = "src/x_stage.h"
        self.repo.git("checkout", "-q", "-b", "theirs")
        theirs = self.repo.commit({path: c_array("kTheirs", 17), "src/art.bin": b"\0\1"})
        self.repo.git("checkout", "-q", "main")
        self.repo.commit({"src/y_stage.h": "int y;\n"})
        self.repo.git("merge", "-q", "--no-ff", "-m", "merge", "theirs")
        self.assertEqual({h[0] for h in self.hits()}, {theirs})
        self.assertEqual(self.hits(exclude=["theirs"]), [])
        result = run_guard(self.repo.dir, f"{self.base}..HEAD", exclude=["theirs"])
        self.assertEqual((result.commits, result.skipped), (2, 1))
        # lines written in the merge itself are in neither parent
        self.repo.git("checkout", "-q", "theirs")
        self.repo.commit({"src/z.h": "int z;\n"})
        self.repo.git("checkout", "-q", "main")
        self.repo.git("merge", "-q", "--no-ff", "--no-commit", "theirs")
        own = self.repo.commit({path: c_array("kTheirs", 17) + c_array("kOwn", 17), "src/new.bin": b"\0\2"})
        self.assertEqual(len(self.repo.git("rev-list", "--parents", "-1", own).split()), 3)
        self.assertEqual(self.hits(exclude=["theirs"]), [(own, "src/new.bin", 1), (own, path, 2)])

    def test_merge_where_both_sides_changed_the_file(self):
        path = "src/x_stage.h"
        middle = "int m;\n" * 9
        start = self.repo.commit({path: "int top;\n" + middle + "int end;\n"})
        self.repo.git("checkout", "-q", "-b", "theirs")
        self.repo.commit({path: "int top;\n" + middle + c_array("kTheirs", 17)})
        self.repo.git("checkout", "-q", "main")
        self.repo.commit({path: "int ours;\n" + middle + "int end;\n"})
        self.repo.git("merge", "-q", "--no-ff", "-m", "merge", "theirs")
        self.assertEqual(self.hits(f"{start}..HEAD", exclude=["theirs"]), [])


class CommandLine(unittest.TestCase):
    """Exit codes and what is said."""

    def setUp(self):
        self.repo = Repo(self)
        self.base = self.repo.commit({"src/other.h": "int a;\n"})
        self.clean = self.repo.commit({"src/x_stage.h": "int a;\n", "src/other.h": "int b;\n"})
        self.bad = self.repo.commit({"src/x_stage.h": "int a;\n" + c_array("kName", 17)})

    def run_main(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                code = guard_main(["--repo", self.repo.dir, *args])
            except SystemExit as stop:
                code = stop.code
        return code, out.getvalue(), err.getvalue()

    def test_clean_says_what_it_looked_at(self):
        code, out, _ = self.run_main("--range", f"{self.base}..{self.clean}")
        self.assertEqual((code, out), (0, "clean: 1 commit(s), 2 file(s), 1 of them watched; 0 commit(s) skipped\n"))
        code, out, _ = self.run_main("--range", f"{self.base}..{self.bad}", "--exclude", self.bad)
        self.assertEqual((code, out), (0, "clean: 0 commit(s), 0 file(s), 0 of them watched; 2 commit(s) skipped\n"))

    def test_hit_line(self):
        code, out, _ = self.run_main("--range", f"{self.base}..{self.bad}")
        self.assertEqual((code, out),
                         (1, f"{self.bad[:12]} src/x_stage.h:2: table kName holds 17 numbers (limit 16)\n"))

    def test_a_check_that_could_not_be_made_is_not_clean(self):
        good = f"{self.base}..{self.clean}"
        cases = (("no such ref", ["--range", "nothing..HEAD"]), ("no dots", ["--range", "HEAD"]),
                 ("three dots", ["--range", f"{self.base}...{self.clean}"]), ("open end", ["--range", f"{self.base}.."]),
                 ("backwards", ["--range", f"{self.clean}..{self.base}"]),
                 ("bad exclude", ["--range", good, "--exclude", "nothing"]), ("no range", []),
                 ("no repository", ["--range", good, "--repo", os.path.join(self.repo.dir, "missing")]))
        for label, args in cases:
            with self.subTest(label=label):
                code, out, err = self.run_main(*args)
                self.assertEqual((code, out), (2, ""))
                self.assertNotEqual(err.strip(), "")

    def test_missing_object_is_not_clean(self):
        blob = self.repo.git("rev-parse", f"{self.clean}:src/x_stage.h")
        full = os.path.join(self.repo.dir, ".git", "objects", blob[:2], blob[2:])
        os.chmod(full, 0o666)
        os.remove(full)
        code, out, _ = self.run_main("--range", f"{self.base}..{self.clean}")
        self.assertEqual((code, out), (2, ""))

    def test_a_fault_in_the_guard_is_not_a_hit(self):
        with mock.patch(f"{__name__}.scan_blob", side_effect=ValueError("fault")):
            code, out, err = self.run_main("--range", f"{self.base}..{self.clean}")
        self.assertEqual((code, out), (2, ""))
        self.assertIn("fault", err)

    def test_git_variables_of_a_hook_are_ignored(self):
        with mock.patch.dict(os.environ, {"GIT_DIR": os.path.join(self.repo.dir, "missing")}):
            self.assertEqual(self.run_main("--range", f"{self.base}..{self.bad}")[0], 1)

    def test_as_a_program(self):
        for last, code in ((self.clean, 0), (self.bad, 1), ("nothing", 2)):
            with self.subTest(code=code):
                done = subprocess.run([sys.executable, "-I", os.path.abspath(__file__), "--range", f"{self.base}..{last}",
                                       "--repo", self.repo.dir], capture_output=True,
                                      creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                self.assertEqual(done.returncode, code, done.stderr)


if __name__ == "__main__":
    if any(arg.split("=")[0] in ("--range", "--exclude", "--repo") for arg in sys.argv[1:]):
        sys.exit(guard_main(sys.argv[1:]))
    unittest.main()
