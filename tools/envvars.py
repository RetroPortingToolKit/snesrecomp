#!/usr/bin/env python3
"""Generate docs/ENV_VARS.md: every environment variable the toolkit reads.

    python tools/envvars.py            rewrite docs/ENV_VARS.md
    python tools/envvars.py --check    exit 1 (and print a diff) if it is stale
    python tools/envvars.py WORD ...   print the variables whose name or
                                       description contains every WORD

What is scanned (tracked and untracked-but-not-ignored files; third_party/,
external/ and lib/ are skipped):

* C/C++ (and Rust, with the same lexer): getenv / SDL_getenv / std::getenv,
  plus every repo helper that passes one of its own parameters to getenv
  (found automatically, including macros, helpers that build the name with
  snprintf such as HostGetenv("X") -> SNESRECOMP_X, and helpers of helpers).
  Rust: std::env::var / var_os / env! / option_env!.
* Python: os.environ.get / os.getenv / os.environ["X"] / "X" in os.environ.
* Writes (setenv, _putenv_s, os.environ["X"] = ..., dict(os.environ, X=...))
  are listed under "Set at"; a variable that is only written is listed only
  when it is an SDL_* variable.

The description of a variable is, in order of preference: the comment on the
read line or directly above it; the comment above the small function that
reads it, if it names the variable; another comment in the same file that
names it; the comment above that function even if it does not; the comment at
a place that sets it; the first doc paragraph that names it (docs/*.md and
README.md before docs/<subfolder>/). A comment that names only other
variables is skipped. The entry says where its description came from.
To describe a variable, start a comment on the line above the read with its
name, e.g. /* SNESRECOMP_X=<n>: what it does. */
Shell, PowerShell and CMake reads are not scanned.

--check ignores source line numbers, so the committed file only goes stale when
a variable, a description, a location's file or a read expression changes.
"""
import argparse
import bisect
import difflib
import os
import re
import subprocess
import sys
import tokenize
import io

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_REL = "docs/ENV_VARS.md"
SKIP_TOP = {"third_party", "external", "lib"}
C_EXT = (".c", ".h", ".cpp", ".hpp", ".cc", ".cxx", ".inc", ".m", ".mm")
RS_EXT = (".rs",)
PY_EXT = (".py",)
SELF = "tools/envvars.py"

ENV_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
BASE_READERS = {"getenv", "SDL_getenv", "secure_getenv"}
# Helpers that write the environment, and link-time getenv mocks, are not readers.
SETTER_HINT = re.compile(r"(?:^|_)(?:set|put|unset)env|^_?(?:set|put)|__wrap", re.I)
MAX_DESC = 420

AREAS = [
    ("runtime", "Runtime", "runner/src outside desktop/: the recompiled game's runtime"),
    ("desktop", "Desktop host", "runner/src/desktop/ and host/: the SDL desktop host and setup host"),
    ("recompiler", "Recompiler", "recompiler/ and recompiler-rs/: analysis and code generation"),
    ("tools", "Tools", "tools/, fuzz/, cosim/, _triage/ and snesrecomp_cli.py"),
    ("tests", "Tests", "tests/ and runner/tests/"),
]
AREA_RANK = {a[0]: i for i, a in enumerate(AREAS)}


def area_of(rel):
    if rel.startswith(("tests/", "runner/tests/")):
        return "tests"
    if rel.startswith(("runner/src/desktop/", "host/")):
        return "desktop"
    if rel.startswith("runner/"):
        return "runtime"
    if rel.startswith(("recompiler/", "recompiler-rs/")):
        return "recompiler"
    return "tools"


# --------------------------------------------------------------------------
# File discovery

def list_files(root):
    rels = None
    try:
        out = subprocess.run(
            ["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
            cwd=root, capture_output=True, check=True).stdout
        rels = [p for p in out.decode("utf-8", "replace").split("\0") if p]
    except (OSError, subprocess.CalledProcessError):
        rels = []
        for dp, dn, fn in os.walk(root):
            dn[:] = [d for d in dn if not d.startswith(".") and d not in ("build", "__pycache__")]
            for f in fn:
                rels.append(os.path.relpath(os.path.join(dp, f), root).replace(os.sep, "/"))
    keep = []
    for r in sorted(set(rels)):
        top = r.split("/", 1)[0]
        if top in SKIP_TOP or top.startswith(".") or r == SELF:
            continue
        if any(part.startswith(".") or part in ("build", "__pycache__") for part in r.split("/")[:-1]):
            continue
        if r.endswith(C_EXT + RS_EXT + PY_EXT) and os.path.isfile(os.path.join(root, r)):
            keep.append(r)
    return keep


def read_text(path):
    with open(path, "rb") as f:
        data = f.read()
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        text = data.decode("cp1252", errors="replace")
    return text.replace("\r\n", "\n").replace("\r", "\n")


# --------------------------------------------------------------------------
# Text helpers

def clean_text(t):
    t = re.sub(r"\s+", " ", t).strip()
    t = t.strip(" -=*/#;")
    return t


def cap(t, n=MAX_DESC):
    if len(t) <= n:
        return t
    cut = t.rfind(" ", 0, n)
    return t[: cut if cut > n // 2 else n].rstrip(" ,;:") + " ..."


def md_escape(t):
    # A bare <word> would render as an HTML tag on GitHub.
    return re.sub(r"<(?=[A-Za-z/])", r"\\<", t)


def word_re(name):
    return re.compile(r"(?<![A-Za-z0-9_])" + re.escape(name) + r"(?![A-Za-z0-9_])")


def useful_comment(t):
    t = clean_text(t)
    letters = re.sub(r"[^A-Za-z]", "", t)
    if len(letters) < 8:
        return ""
    if re.match(r"^(TODO|FIXME|XXX|NOLINT|clang-format|pylint|noqa|type:)", t, re.I):
        return ""
    return t


def sentences_with(text, rx):
    """From the first sentence that names the variable, up to ~300 characters."""
    parts = re.split(r"(?<=[.!?])\s+(?=[A-Z`(])", text)
    hit = [i for i, p in enumerate(parts) if rx.search(p)]
    if not hit:
        return text
    out = []
    for i in range(hit[0], len(parts)):
        out.append(parts[i])
        if len(" ".join(out)) > MAX_DESC * 0.7:
            break
    return " ".join(out)


# --------------------------------------------------------------------------
# C-like lexing

# Comments, string literals and char literals ('x', '\n'; a Rust lifetime 'a
# is not one because no quote follows it).
LEX = re.compile(r"//[^\n]*|/\*.*?(?:\*/|\Z)|\"(?:[^\"\\\n]|\\.|\\\n)*\"|'(?:[^'\\\n]|\\[^\n]{1,8}?)'", re.S)
STRUCT = re.compile(r"[{}]|^[ \t]*#(?:[^\n\\]|\\.|\\\n)*", re.M)


class CFile:
    """Comments blanked (nc), and comments + literals blanked (ns)."""

    def __init__(self, rel, text, rust=False):
        self.rel, self.text, self.rust = rel, text, rust
        self.lines = text.split("\n")
        self.line_starts = [0]
        for m in re.finditer("\n", text):
            self.line_starts.append(m.end())
        nc, ns, comments = [], [], []
        last = 0
        for m in LEX.finditer(text):
            a, b = m.span()
            nc.append(text[last:a]); ns.append(text[last:a])
            tok = m.group(0)
            if tok.startswith("/"):
                comments.append((a, b, tok))
                blank = re.sub(r"[^\n]", " ", tok)
                nc.append(blank); ns.append(blank)
            else:
                nc.append(tok); ns.append(tok[0] + re.sub(r"[^\n]", " ", tok[1:-1]) + tok[-1])
            last = b
        nc.append(text[last:]); ns.append(text[last:])
        self.nc = "".join(nc)
        self.ns = "".join(ns)
        nclines = self.nc.split("\n")
        self.comment_only = {k + 1 for k, (o, c2) in enumerate(zip(self.lines, nclines))
                             if o.strip() and not c2.strip()}
        # (start_line, end_line, cleaned text, cleaned text per source line);
        # a run of // lines is one comment
        self.comments = []
        for a, b, raw in comments:
            sl, el = self.lineno(a), self.lineno(max(a, b - 1))
            per_line = [self._clean_comment(x if raw.startswith("//") else ("/*" + x + "*/"))
                        for x in raw.split("\n")] if not raw.startswith("//") else [self._clean_comment(raw)]
            if raw.startswith("//") and self.comments and self.comments[-1][4] \
                    and self.comments[-1][1] == sl - 1 and sl in self.comment_only and sl - 1 in self.comment_only:
                psl, _, ptext, plines, _ = self.comments[-1]
                self.comments[-1] = (psl, el, clean_text(ptext + " " + per_line[0]), plines + per_line, True)
            else:
                self.comments.append((sl, el, self._clean_comment(raw), per_line, raw.startswith("//")))
        self.blank = {k + 1 for k, o in enumerate(self.lines) if not o.strip()}
        self.funcs = self._functions()
        self.macros = self._macros()

    @staticmethod
    def _clean_comment(raw):
        if raw.startswith("//"):
            body = re.sub(r"^//+!?<?", "", raw)
        else:
            body = raw[2:-2] if raw.endswith("*/") else raw[2:]
            body = body.lstrip("*!<")
            body = "\n".join(re.sub(r"^\s*\*+(?!/)", "", ln) for ln in body.split("\n"))
        return clean_text(body)

    def lineno(self, off):
        return bisect.bisect_right(self.line_starts, off)

    def comments_on(self, first, last):
        return [c for c in self.comments if c[0] <= last and c[1] >= first]

    def block_above(self, line):
        """Comment block ending on the line directly above `line`: (first line, [text per line])."""
        k = line - 1
        if k not in self.comment_only:
            return None
        first = k
        while first - 1 in self.comment_only:
            first -= 1
        cs = self.comments_on(first, k)
        return (cs[0][0], [x for c in cs for x in c[3]]) if cs else None

    def same_line(self, line):
        """Comments that start on `line` when it also holds code."""
        if line in self.comment_only:
            return ""
        return " ".join(c[2] for c in self.comments if c[0] == line)

    def header_line(self, f):
        """First line of a function's declaration (return type lines included)."""
        line = f["line"]
        while True:
            above = line - 1
            if above < 1 or above in self.comment_only or above in self.blank:
                return line
            code = self._nc_line(above).strip()
            if code.endswith((";", "}", "{")) or code.startswith("#"):
                return line
            line = above

    def _nc_line(self, line):
        a = self.line_starts[line - 1]
        b = self.line_starts[line] - 1 if line < len(self.line_starts) else len(self.nc)
        return self.nc[a:b]

    # -- structure
    def _functions(self):
        ns, funcs = self.ns, []
        stack = []  # 'f' function, 'o' other
        n = len(ns)
        # #if/#else branches that each open a brace: count only the first branch.
        pp = []  # [stack at #if, stack after the first branch or None]
        for m in STRUCT.finditer(ns):
            c, i = m.group(0), m.start()
            if c not in "{}":
                d = re.match(r"\s*#\s*(\w+)", c)
                d = d.group(1) if d else ""
                if d.startswith("if"):
                    pp.append([list(stack), None])
                elif d in ("elif", "else") and pp:
                    if pp[-1][1] is None:
                        pp[-1][1] = list(stack)
                    stack[:] = pp[-1][0]
                elif d == "endif" and pp:
                    saved = pp.pop()
                    if saved[1] is not None:
                        stack[:] = saved[1]
                continue
            if c == "{":
                if "f" in stack:
                    stack.append("o")
                else:
                    f = self._func_head(i)
                    if f:
                        f["open"] = i
                        funcs.append(f)
                        stack.append("f")
                    else:
                        stack.append("o")
            elif c == "}":
                if stack:
                    k = stack.pop()
                    if k == "f" and "f" not in stack:
                        funcs[-1]["close"] = i
        for f in funcs:
            f.setdefault("close", n)
            f["end_line"] = self.lineno(f["close"])
        return funcs

    def _func_head(self, brace):
        ns = self.ns
        j = brace - 1
        # allow trailing qualifiers: const, noexcept, override, final
        tail = re.search(r"\)\s*(?:(?:const|noexcept|override|final|volatile)\s*)*$", ns[max(0, brace - 200):brace])
        if not tail:
            return None
        close = brace - (len(ns[max(0, brace - 200):brace]) - tail.start())
        depth, k = 0, close
        while k >= 0:
            ch = ns[k]
            if ch == ")":
                depth += 1
            elif ch == "(":
                depth -= 1
                if depth == 0:
                    break
            elif ch in ";{}":
                return None
            k -= 1
        if k < 0:
            return None
        m = re.search(r"([A-Za-z_][A-Za-z0-9_:~]*)\s*$", ns[max(0, k - 200):k])
        if not m:
            return None
        name = m.group(1).split("::")[-1]
        if name in ("if", "for", "while", "switch", "return", "sizeof", "catch", "defined"):
            return None
        params = split_args(self.ns, self.nc, k + 1, close)
        pnames = []
        for p in params:
            p = re.sub(r"=.*$", "", p).strip()
            p = re.sub(r"\[[^\]]*\]", "", p).strip()
            if p in ("void", "", "..."):
                continue
            mm = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*$", p)
            pnames.append(mm.group(1) if mm else "")
        head_start = max(0, k - 200) + m.start()
        before = ns[max(0, head_start - 120):head_start]
        is_static = bool(re.search(r"\bstatic\b[^;{}]*$", before))
        return {"name": name, "params": pnames, "line": self.lineno(head_start),
                "name_off": head_start, "static": is_static, "kind": "func"}

    def _macros(self):
        out = []
        for m in re.finditer(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)(\(([^)]*)\))?((?:[^\n\\]|\\\n|\\.)*)",
                             self.nc, re.M):
            name, has_params, params, body = m.group(1), m.group(2), m.group(3), m.group(4)
            entry = {"name": name, "line": self.lineno(m.start()), "body_off": m.start(4),
                     "body": body, "static": False, "kind": "macro", "name_off": m.start(1)}
            if has_params is not None:
                entry["params"] = [p.strip() for p in params.split(",") if p.strip()]
            else:
                entry["params"] = None
            out.append(entry)
        return out

    def enclosing(self, off):
        for f in self.funcs:
            if f["open"] < off < f["close"]:
                return f
        for mac in self.macros:
            if mac["params"] is not None and mac["body_off"] <= off <= mac["body_off"] + len(mac["body"]):
                return mac
        return None


def split_args(ns, nc, start, end):
    """Top-level comma split of ns[start:end]; returns the nc text of each arg."""
    out, depth, a = [], 0, start
    for k in range(start, end):
        ch = ns[k]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            out.append(nc[a:k]); a = k + 1
    out.append(nc[a:end])
    return [x.strip() for x in out]


def call_args(cf, open_paren):
    """Args of the call whose '(' is at open_paren; (args, close_offset)."""
    ns, depth = cf.ns, 0
    for k in range(open_paren, len(ns)):
        ch = ns[k]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return split_args(ns, cf.nc, open_paren + 1, k), k
    return None, None


STR_LIT = re.compile(r'"((?:[^"\\\n]|\\.)*)"')


def strip_parens(e):
    e = e.strip()
    while True:
        m = re.match(r"^\((?:const\s+)?(?:char|void)\s*\*?\s*\)\s*(.*)$", e, re.S)
        if m:
            e = m.group(1).strip(); continue
        if e.startswith("(") and e.endswith(")"):
            depth = 0
            for k, ch in enumerate(e):
                depth += ch == "("
                depth -= ch == ")"
                if depth == 0 and k < len(e) - 1:
                    return e
            e = e[1:-1].strip(); continue
        return e


# --------------------------------------------------------------------------
# Templates: a name is a list of parts ("lit", s) | ("param", i) | ("hole", label)

def tpl_text(parts, args=None):
    s = []
    for kind, v in parts:
        if kind == "lit":
            s.append(v)
        elif kind == "param":
            s.append("<%s>" % (args[v] if args and v < len(args) else "arg%d" % v))
        else:
            s.append("<%s>" % v)
    return "".join(s)


def tpl_has(parts, kind):
    return any(p[0] == kind for p in parts)


def merge_lits(parts):
    out = []
    for p in parts:
        if out and p[0] == "lit" and out[-1][0] == "lit":
            out[-1] = ("lit", out[-1][1] + p[1])
        else:
            out.append(p)
    return out


class Scanner:
    def __init__(self, root):
        self.root = root
        self.files = list_files(root)
        self.cfiles = {}
        self.pyfiles = {}
        for rel in self.files:
            text = read_text(os.path.join(root, rel))
            if rel.endswith(PY_EXT):
                self.pyfiles[rel] = text
            elif "getenv" in text or "env" in text:
                self.cfiles[rel] = CFile(rel, text, rust=rel.endswith(RS_EXT))
        self.str_macros = {}
        for cf in self.cfiles.values():
            for mac in cf.macros:
                if mac["params"] is None:
                    lits = STR_LIT.findall(mac["body"])
                    if lits and re.fullmatch(r'\s*(?:"(?:[^"\\\n]|\\.)*"\s*)+', mac["body"]):
                        self.str_macros.setdefault(mac["name"], "".join(lits))
        self._call_rx = {}
        self.objs = {}        # rel -> CFile / PyFile, for set-site comments
        self.reads = []       # dicts: name|pattern, rel, line, ...
        self.sets = []        # (name, rel, line)
        self.unresolved = []  # (rel, line, expr, why)

    # -- expression -> template parts, relative to an enclosing function
    def expr_parts(self, cf, expr, encl, site_off):
        e = strip_parens(expr)
        params = encl["params"] if encl and encl.get("params") else []
        # string literal(s), possibly with string macros
        toks = re.findall(r'"(?:[^"\\\n]|\\.)*"|[A-Za-z_]\w*|\S', e)
        if toks and all(t.startswith('"') or (re.match(r"[A-Za-z_]", t) and t in self.str_macros) for t in toks) \
                and any(t.startswith('"') or t in self.str_macros for t in toks):
            return [[("lit", "".join(t[1:-1] if t.startswith('"') else self.str_macros[t] for t in toks))]]
        if e in self.str_macros:
            return [[("lit", self.str_macros[e])]]
        m = re.fullmatch(r"([A-Za-z_]\w*)", e)
        if m and m.group(1) in params:
            return [[("param", params.index(m.group(1)))]]
        if m and encl and encl["kind"] == "func":
            ident = m.group(1)
            body = cf.nc[encl["open"]:site_off]
            # snprintf(buf, cap, "FMT", args...) into this buffer
            last = None
            for sm in re.finditer(r"\b(?:snprintf|sprintf_s|_snprintf|sprintf)\s*\(\s*" + re.escape(ident) + r"\b", body):
                last = sm
            if last:
                op = encl["open"] + last.end() - 1
                op = cf.nc.rfind("(", encl["open"], encl["open"] + last.end())
                args, _ = call_args(cf, op)
                if args:
                    fi = next((k for k, a in enumerate(args) if a.startswith('"')), None)
                    if fi is not None:
                        fmt = "".join(STR_LIT.findall(args[fi]))
                        rest = args[fi + 1:]
                        return [self.fmt_parts(cf, fmt, rest, encl, site_off)]
            # assignment / initialisation: take env-looking literals as defaults
            asg = None
            for am in re.finditer(r"(?<![=!<>])\b" + re.escape(ident) + r"\s*=(?!=)([^;]*);", body):
                asg = am
            if asg:
                lits = [s for s in STR_LIT.findall(asg.group(1)) if ENV_NAME.match(s) and s.upper() == s and "_" in s]
                if lits:
                    return [[("lit", s)] for s in lits]
                inner = strip_parens(asg.group(1))
                mm = re.fullmatch(r"([A-Za-z_]\w*)", inner)
                if mm and mm.group(1) in params:
                    return [[("param", params.index(mm.group(1)))]]
        m = re.fullmatch(r"([A-Za-z_]\w*)\s*\[[^\]]*\]", e)
        if m:
            arr = re.search(re.escape(m.group(1)) + r"\s*\[[^\]]*\]\s*=\s*\{([^}]*)\}", cf.nc)
            if arr:
                lits = STR_LIT.findall(arr.group(1))
                if lits:
                    return [[("lit", s)] for s in lits]
        return None

    def fmt_parts(self, cf, fmt, args, encl, site_off):
        parts, ai = [], 0
        params = encl["params"] if encl and encl.get("params") else []
        for tok in re.split(r"(%[-+ #0]*\d*(?:\.\d+)?(?:hh|h|ll|l|z|j|t)?[sduixXc%])", fmt):
            if not tok:
                continue
            if tok.startswith("%") and len(tok) > 1:
                if tok == "%%":
                    parts.append(("lit", "%")); continue
                a = strip_parens(args[ai]) if ai < len(args) else ""
                ai += 1
                if tok.endswith("s"):
                    if re.fullmatch(r"[A-Za-z_]\w*", a) and a in params:
                        parts.append(("param", params.index(a)))
                        continue
                    lits = [s for s in STR_LIT.findall(a) if ENV_NAME.match(s)]
                    ids = re.findall(r"[A-Za-z_]\w*", STR_LIT.sub("", a))
                    label = ids[-1] if ids else "s"
                    if lits:
                        parts.append(("alt", (lits[-1], label)))
                    else:
                        parts.append(("hole", label))
                else:
                    parts.append(("hole", "n"))
            else:
                parts.append(("lit", tok))
        return parts

    @staticmethod
    def expand_alts(parts):
        """('alt', (literal, label)) -> the literal variant first, then the label variant."""
        variants = [[]]
        for p in parts:
            if p[0] == "alt":
                lit, label = p[1]
                variants = [v + [("lit", lit)] for v in variants] + [v + [("hole", label)] for v in variants]
            else:
                variants = [v + [p] for v in variants]
        return [merge_lits(v) for v in variants]

    # -- wrappers
    def find_wrappers(self):
        """name -> list of {file, def, variants: [parts]}; fixpoint over helpers of helpers."""
        self.wrappers = {}   # (rel, name) -> {"def": d, "variants": [...]}
        readers = set(BASE_READERS)
        changed = True
        rounds = 0
        while changed and rounds < 8:
            changed, rounds = False, rounds + 1
            for rel, cf in self.cfiles.items():
                for name, open_paren, args, site in self.calls(cf, readers):
                    encl = cf.enclosing(site)
                    if not encl or not encl.get("params"):
                        continue
                    if SETTER_HINT.search(encl["name"]) or encl["name"] in BASE_READERS:
                        continue
                    for parts in self.site_parts(cf, name, args, encl, site, rel) or []:
                        if not tpl_has(parts, "param"):
                            continue
                        key = (rel, encl["name"])
                        w = self.wrappers.setdefault(key, {"def": encl, "variants": []})
                        if parts not in w["variants"]:
                            w["variants"].append(parts)
                            changed = True
                        if encl["name"] not in readers:
                            readers.add(encl["name"])
        self.readers = readers

    def wrapper_for(self, rel, name):
        if (rel, name) in self.wrappers:
            return self.wrappers[(rel, name)]
        cands = [w for (r, n), w in self.wrappers.items() if n == name and not w["def"]["static"]]
        if len(cands) == 1:
            return cands[0]
        # header-defined helpers included by this file
        cands = [w for (r, n), w in self.wrappers.items() if n == name and r.endswith((".h", ".hpp", ".inc"))]
        return cands[0] if len(cands) == 1 else None

    def site_parts(self, cf, name, args, encl, site, rel):
        """Name templates produced by one reader call, relative to `encl`."""
        if name in BASE_READERS:
            if not args:
                return None
            got = self.expr_parts(cf, args[0], encl, site)
            if got is None:
                return None
            out = []
            for g in got:
                out.extend(self.expand_alts(g))
            return out
        w = self.wrapper_for(rel, name)
        if not w:
            return None
        out = []
        for parts in w["variants"]:
            new, ok = [], True
            for p in parts:
                if p[0] != "param":
                    new.append(p); continue
                a = args[p[1]] if p[1] < len(args) else None
                if a is None:
                    ok = False; break
                got = self.expr_parts(cf, a, encl, site)
                if not got or len(got) != 1:
                    ok = False; break
                new.extend(got[0])
            if ok:
                for v in self.expand_alts(merge_lits(new)):
                    out.append(v)
        return out or None

    def calls(self, cf, names):
        if not names:
            return
        key = frozenset(names)
        rx = self._call_rx.get(key)
        if rx is None:
            alt = "|".join(sorted(map(re.escape, names), key=len, reverse=True))
            rx = self._call_rx[key] = re.compile(r"(?<![\w.>])(?:std::)?(" + alt + r")\s*\(")
        for m in rx.finditer(cf.ns):
            name = m.group(1)
            open_paren = m.end() - 1
            # skip definitions and prototypes
            is_def = any(d.get("name_off") == m.start(1) for d in cf.funcs + cf.macros)
            if is_def:
                continue
            args, close = call_args(cf, open_paren)
            if args is None:
                continue
            if args and re.match(r"^(?:const\s+)?(?:unsigned\s+|signed\s+|struct\s+)?[A-Za-z_]\w*[\s*&]+[A-Za-z_]\w*$", args[0]) \
                    and not args[0].startswith(("return", "case")):
                continue  # prototype: (const char *name, ...)
            yield name, open_paren, args, m.start(1)

    # -- scanning
    def scan_c(self):
        self.find_wrappers()
        for rel, cf in self.cfiles.items():
            if cf.rust:
                self.scan_rust(rel, cf)
                continue
            self.objs[rel] = cf
            for name, open_paren, args, site in self.calls(cf, self.readers):
                encl = cf.enclosing(site)
                w_self = encl and self.wrappers.get((rel, encl["name"]))
                parts_list = self.site_parts(cf, name, args, encl, site, rel)
                line = cf.lineno(site)
                expr = ", ".join(args) if args else ""
                if parts_list is None:
                    if w_self or (encl and encl.get("kind") == "macro" and encl["name"] in self.readers):
                        continue  # inside a helper: resolved at its callers
                    if name not in BASE_READERS and self.wrapper_for(rel, name) is None:
                        continue  # ambiguous helper name, not a reader here
                    self.unresolved.append((rel, line, "%s(%s)" % (name, expr), "name not a literal"))
                    continue
                # A name taken from the enclosing function's parameter is that
                # helper's business: resolved at its callers (or, for setters
                # and getenv mocks, not a read of any fixed name).
                parts_list = [p for p in parts_list if not tpl_has(p, "param")]
                if not parts_list:
                    continue
                prim = [p for p in parts_list if not tpl_has(p, "hole")]
                rest = [p for p in parts_list if p not in prim]
                info = {"rel": rel, "line": line, "via": None if name in BASE_READERS else name,
                        "call": "%s(%s)" % (name, expr), "lang": "c", "cf": cf, "off": site,
                        "encl": encl}
                if name not in BASE_READERS:
                    w = self.wrapper_for(rel, name)
                    info["sig"] = "%s(%s)" % (name, ", ".join(w["def"]["params"] or []))
                    info["args"] = args
                    info["params"] = w["def"]["params"] or []
                if prim:
                    for p in prim:
                        d = dict(info, name=p[0][1])
                        d["aliases"] = [tpl_text(r) for r in rest]
                        self.reads.append(d)
                else:
                    for r in rest:
                        self.reads.append(dict(info, pattern=tpl_text(r)))
            # writes
            for m in re.finditer(r"\b(\w*(?:setenv|SETENV|putenv_s|setenv_compat))\s*\(\s*\"([A-Za-z_]\w*)\"", cf.nc):
                if not re.match(r"(?i)unsetenv", m.group(1)):
                    self.sets.append((m.group(2), rel, cf.lineno(m.start())))
            for m in re.finditer(r"\b_?putenv\s*\(\s*\"([A-Za-z_]\w*)=", cf.nc):
                self.sets.append((m.group(1), rel, cf.lineno(m.start())))

    def scan_rust(self, rel, cf):
        rx = re.compile(r"\b(env::var(?:_os)?|option_env!|env!)\s*\(\s*\"([A-Za-z_]\w*)\"")
        for m in rx.finditer(cf.nc):
            self.reads.append({"rel": rel, "line": cf.lineno(m.start()), "name": m.group(2), "via": None,
                               "call": m.group(0) + ")", "lang": "rust", "cf": cf, "off": m.start(),
                               "encl": cf.enclosing(m.start()), "aliases": []})

    PY_READ = [
        re.compile(r"\b(?:os\.)?environ\.get\(\s*(['\"])([A-Za-z_]\w*)\1"),
        re.compile(r"\bos\.getenv\(\s*(['\"])([A-Za-z_]\w*)\1"),
        re.compile(r"\b(?:os\.)?environ\[\s*(['\"])([A-Za-z_]\w*)\1\s*\](?!\s*=[^=])"),
        re.compile(r"(['\"])([A-Za-z_]\w*)\1\s+(?:not\s+)?in\s+(?:os\.)?environ\b"),
    ]
    PY_NONLIT = re.compile(r"\b(?:os\.)?(?:environ\.get|getenv)\(\s*(?!['\"])([^)\s,]+)")

    def scan_py(self):
        for rel, text in self.pyfiles.items():
            if "environ" not in text and "getenv" not in text:
                continue
            lines = text.split("\n")
            pf = PyFile(rel, text)
            self.objs[rel] = pf
            for i, ln in enumerate(lines, 1):
                code = pf.code_line(i)
                for rx in self.PY_READ:
                    for m in rx.finditer(code):
                        self.reads.append({"rel": rel, "line": i, "name": m.group(2), "via": None,
                                           "call": ln.strip(), "lang": "py", "pf": pf, "aliases": []})
                for m in self.PY_NONLIT.finditer(re.sub(r"(?<![A-Za-z])(['\"]).*?\1", "\"\"", code)):
                    self.unresolved.append((rel, i, m.group(0) + ")", "name not a literal"))
                # writes
                for m in re.finditer(r"\b(?:os\.)?environ\[\s*['\"]([A-Za-z_]\w*)['\"]\s*\]\s*=(?!=)", code):
                    self.sets.append((m.group(1), rel, i))
                for m in re.finditer(r"\b\w*env\w*\[\s*['\"]([A-Za-z_]\w*)['\"]\s*\]\s*=(?!=)", code):
                    if "environ[" not in m.group(0):
                        self.sets.append((m.group(1), rel, i))
                for m in re.finditer(r"\benviron\.setdefault\(\s*['\"]([A-Za-z_]\w*)['\"]", code):
                    self.sets.append((m.group(1), rel, i))
                if re.search(r"dict\(\s*(?:os\.)?environ\b|\*\*\s*(?:os\.)?environ\b|(?:os\.)?environ\s*\|", code):
                    dm = re.search(r"dict\(\s*(?:os\.)?environ\s*,(.*)", code)
                    if dm:
                        for km in re.finditer(r"(?<![\w.])([A-Za-z_]\w*)\s*=(?!=)", dm.group(1)):
                            if km.group(1) != "env":
                                self.sets.append((km.group(1), rel, i))
                    for km in re.finditer(r"['\"]([A-Za-z_]\w*)['\"]\s*:", code):
                        self.sets.append((km.group(1), rel, i))

    def run(self):
        self.scan_c()
        self.scan_py()
        return self


class PyFile:
    def __init__(self, rel, text):
        self.rel, self.text = rel, text
        self.lines = text.split("\n")
        self.comments = {}  # line -> text
        self.comment_only = set()
        self.str_spans = []
        self.str_tail = {}  # last line of a multi-line string -> column after it
        try:
            for tok in tokenize.generate_tokens(io.StringIO(text).readline):
                if tok.type == tokenize.COMMENT:
                    ln = tok.start[0]
                    self.comments[ln] = clean_text(tok.string.lstrip("#"))
                    if not tok.line[:tok.start[1]].strip():
                        self.comment_only.add(ln)
                elif tok.type == tokenize.STRING and tok.start[0] != tok.end[0]:
                    self.str_spans.append((tok.start[0], tok.end[0]))
                    self.str_tail[tok.end[0]] = tok.end[1]
        except (tokenize.TokenError, IndentationError, SyntaxError):
            for k, ln in enumerate(self.lines, 1):
                s = ln.strip()
                if s.startswith("#"):
                    self.comments[k] = clean_text(s.lstrip("#"))
                    self.comment_only.add(k)
        self.in_string = set()
        for a, b in self.str_spans:
            self.in_string.update(range(a + 1, b))

    def blocks(self):
        """Runs of comment-only lines as (first line, [text per line])."""
        out, cur = [], None
        for ln in sorted(self.comments):
            if ln in self.comment_only and cur and cur[0] + len(cur[1]) == ln:
                cur[1].append(self.comments[ln])
            else:
                cur = (ln, [self.comments[ln]])
                out.append(cur)
        return out

    def code_line(self, i):
        if i in self.in_string or i in self.comment_only:
            return ""
        ln = self.lines[i - 1]
        if i in self.str_tail:
            ln = " " * self.str_tail[i] + ln[self.str_tail[i]:]
        if i in self.comments:
            k = ln.rfind("#")
            ln = ln[:k] if k >= 0 else ln
        return ln

    def same_line(self, i):
        return self.comments.get(i, "") if i not in self.comment_only else ""

    def block_above(self, i):
        k = i - 1
        if k not in self.comment_only:
            return None
        out = []
        while k in self.comment_only:
            out.append(self.comments[k]); k -= 1
        return (k + 1, list(reversed(out)))


# --------------------------------------------------------------------------
# Descriptions

class Docs:
    def __init__(self, root, files):
        self.entries = []  # (rel, line, text)
        md = []
        for dp, dn, fn in os.walk(os.path.join(root, "docs")):
            dn[:] = sorted(d for d in dn if not d.startswith("."))
            for f in sorted(fn):
                if f.endswith(".md"):
                    rel = os.path.relpath(os.path.join(dp, f), root).replace(os.sep, "/")
                    if rel != OUT_REL:
                        md.append(rel)
        if os.path.isfile(os.path.join(root, "README.md")):
            md.append("README.md")
        # docs/*.md and README first; dated logs in docs/<subfolder>/ last
        md.sort(key=lambda r: (r.count("/") > 1, r))
        self.files = md
        self.text = {rel: read_text(os.path.join(root, rel)).split("\n") for rel in md}
        self.index = {}  # identifier -> [(rel, line index)] in file order
        for rel in md:
            for i, l in enumerate(self.text[rel]):
                for tok in set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", l)):
                    self.index.setdefault(tok, []).append((rel, i))

    def mentions(self, name):
        out = []
        for rel, _ in self.index.get(name, []):
            if rel not in out:
                out.append(rel)
        return out

    def describe(self, name):
        rx = word_re(name)
        best = None
        for rel in self.mentions(name):
            lines = self.text[rel]
            in_code = False
            for i, l in enumerate(lines):
                if l.lstrip().startswith("```"):
                    in_code = not in_code
                    continue
                if in_code or name not in l or not rx.search(l):
                    continue
                lead = re.match(r"^\s*(?:[-*+]|\d+\.|\|)?\s*\**`?" + re.escape(name), l)
                score = 0 if lead else 1
                if best is None or score < best[0]:
                    best = (score, rel, i)
                if score == 0:
                    break
            if best and best[0] == 0:
                break
        if not best:
            return None
        _, rel, i = best
        lines = self.text[rel]
        l = lines[i].strip()
        if l.startswith("#"):
            for j in range(i + 1, min(i + 8, len(lines))):
                if lines[j].strip() and not lines[j].strip().startswith(("#", "```", "|-", "|:")):
                    l = l.lstrip("# ") + ": " + lines[j].strip(); break
        elif l.startswith("|"):
            cells = [c.strip() for c in l.strip("|").split("|")]
            cells = [c for c in cells if c and not rx.fullmatch(c.strip("`* "))]
            l = "; ".join(cells)
        else:
            # the whole paragraph (or list item) around the mention
            item = re.compile(r"^\s*([-*+|#>]|\d+\.|```)")
            a = i
            while a > 0 and not item.match(lines[a]) and lines[a - 1].strip() and not lines[a - 1].lstrip().startswith(("#", "|", "```")):
                a -= 1
            j = i + 1
            while j < len(lines) and lines[j].strip() and not item.match(lines[j]) and j - i < 30:
                j += 1
            l = " ".join(x.strip() for x in lines[a:j])
            if l.rstrip().endswith(":") and j + 1 < len(lines) and not lines[j].strip():
                j += 1  # the list after "...:" may follow a blank line
            if l.rstrip().endswith(":") and j < len(lines) and re.match(r"^\s*([-*+]|\d+\.)\s", lines[j]):
                while j < len(lines) and lines[j].strip() and len(l) < MAX_DESC:
                    l += " " + lines[j].strip(); j += 1
            l = re.sub(r"^\s*(?:[-*+>]|\d+\.)\s+", "", l)
        l = re.sub(r"\[([^\]]+)\]\([^)]*\)", r"\1", l)
        l = clean_text(l)
        l = sentences_with(l, rx)
        return (cap(l), "docs", rel, i + 1)


KNOWN = set()  # every variable name found, filled in by build()


def names_others(t, name):
    return any(w in KNOWN and w != name for w in re.findall(r"[A-Z][A-Z0-9_]{3,}", t))


def starts_other(line, name):
    m = re.match(r"\W*([A-Z][A-Z0-9_]{3,})", line)
    return bool(m and m.group(1) in KNOWN and m.group(1) != name)


def focus(block, name):
    """(text, line) from a comment block for this variable, or None.

    A block that names the variable gives the lines from the first that names
    it up to the next line about another variable. A block that names only
    other variables is about them."""
    if not block:
        return None
    first, per_line = block
    rx = word_re(name)
    hit = next((i for i, x in enumerate(per_line) if rx.search(x)), None)
    if hit is None:
        t = clean_text(" ".join(per_line))
        return None if names_others(t, name) else (t, first)
    # a mention in the middle of a sentence: back up to where the sentence starts
    start = hit
    if re.match(r"\s*[a-z(]", per_line[hit]):
        while start > 0 and hit - start < 3 and per_line[start - 1].strip() \
                and not re.search(r"[.!?:]$", per_line[start - 1].strip()) \
                and not starts_other(per_line[start - 1], name):
            start -= 1
    out = per_line[start:hit + 1]
    for x in per_line[hit + 1:]:
        if starts_other(x, name):
            break  # the next entry of a list of variables
        out.append(x)
    return (sentences_with(clean_text(" ".join(out)), rx), first + hit)


def describe_site(r, name, tier):
    """(text, kind, rel, line) from the source around one read, or None.

    tier "near": the comment on or directly above the read.
    tier "header": the comment above a short reading function, when it names
    the variable; tier "header_any": the same comment even when it does not."""
    rel, line = r["rel"], r["line"]
    obj = r.get("pf") or r.get("cf")
    if tier == "near":
        same = obj.same_line(line)
        t = focus((line, [same]), name) if same else None
        if t and useful_comment(t[0]):
            return (cap(useful_comment(t[0])), "comment on the read", rel, line)
        t = focus(obj.block_above(line), name)
        if t and useful_comment(t[0]):
            return (cap(useful_comment(t[0])), "comment above the read", rel, t[1])
        return None
    encl = r.get("encl")
    if r["lang"] == "c" and encl and encl.get("kind") == "func" and line - encl["line"] <= 8 \
            and encl["end_line"] - encl["line"] <= 25:
        block = obj.block_above(obj.header_line(encl))
        if block and (tier == "header_any" or any(word_re(name).search(x) for x in block[1])):
            t = focus(block, name)
            if t and useful_comment(t[0]):
                return (cap(useful_comment(t[0])), "comment above the reading function", rel, t[1])
    return None


def describe_in_file(r, name, short=None):
    """Another comment in the same file that names the variable."""
    rxs = [word_re(name)]
    if short and len(short) >= 6:
        rxs.append(word_re(short))
    if r["lang"] == "py":
        cands = r["pf"].blocks()
    else:
        cands = [(c[0], c[3]) for c in r["cf"].comments]
    hits = []
    for rx in rxs:
        hits = [(ln, pl, rx) for ln, pl in cands if any(rx.search(x) for x in pl)]
        if hits:
            break
    if not hits:
        return None
    before = [h for h in hits if h[0] <= r["line"]]
    ln, pl, rx = (max(before, key=lambda h: h[0]) if before else min(hits, key=lambda h: h[0]))
    if rx.pattern != word_re(name).pattern:
        # matched the short helper argument: refocus on it
        k = next(i for i, x in enumerate(pl) if rx.search(x))
        t = (sentences_with(clean_text(" ".join(pl[k:])), rx), ln + k)
    else:
        t = focus((ln, pl), name)
    if not t or not useful_comment(t[0]):
        return None
    return (cap(useful_comment(t[0])), "comment elsewhere in the file", r["rel"], t[1])


# --------------------------------------------------------------------------
# Values

CMP = r"(?:strcmp|strncmp|_stricmp|stricmp|strcasecmp|_strnicmp|strncasecmp|SDL_strcasecmp|SDL_strcmp)"
NUM = r"(?:atoi|atol|atoll|atof|strtol|strtoul|strtoll|strtoull|strtod|strtof|SDL_atoi|SDL_strtol|SDL_strtoul)"


def infer_values(r):
    hints = []
    if r.get("via"):
        params, args = r.get("params", []), r.get("args", [])
        extra = []
        for k, p in enumerate(params):
            if k < len(args) and p and re.fullmatch(r"-?(?:0x[0-9A-Fa-f]+|\d+(?:\.\d*)?)[uUlLfF]*|true|false|NULL|\"[^\"]*\"", args[k].strip()):
                if not args[k].startswith('"') or k > 0:
                    extra.append("%s=%s" % (p, args[k].strip()))
        h = "read through `%s`" % r["sig"]
        if extra:
            h += " with " + ", ".join("`%s`" % e for e in extra)
        hints.append(h)
        return hints
    if r["lang"] == "py":
        code = r["call"]
        m = re.search(r"\.get\(\s*['\"]" + re.escape(r["name"]) + r"['\"]\s*,\s*([^)]+)\)", code)
        if m:
            hints.append("default `%s`" % m.group(1).strip())
        if re.search(r"==\s*['\"]1['\"]", code):
            hints.append("`1` enables")
        if re.search(r"\bint\(\s*os\.", code):
            hints.append("integer")
        return hints
    if r["lang"] != "c":
        return hints
    cf = r["cf"]
    first = r["line"]
    m = re.search(r"([A-Za-z_]\w*)\s*=\s*(?:\([^()]*\)\s*)?(?:std::)?(?:SDL_)?getenv\s*\(", cf._nc_line(first))
    ctx_lines = [cf._nc_line(first)]
    for k in range(first + 1, min(first + 5, len(cf.lines) + 1)):
        ln = cf._nc_line(k)
        if "getenv" in ln or (m and re.search(r"(?<![=!<>])\b" + re.escape(m.group(1)) + r"\s*=(?!=)", ln)):
            break  # the next read, or the variable reused for something else
        ctx_lines.append(ln)
    ctx = "\n".join(ctx_lines)
    vs = [re.escape(m.group(1))] if m else []
    vs.append(r"(?:std::)?(?:SDL_)?getenv\s*\(\s*\"" + re.escape(r.get("name", "")) + r"\"\s*\)")
    v = "(?:%s)" % "|".join(vs)
    on = set()
    for mm in re.finditer(r"(?:" + v + r"\s*\[\s*0\s*\]|\*\s*" + v + r")\s*==\s*'(.)'", ctx):
        on.add(mm.group(1))
    if on:
        hints.append("enabled by a value starting with " + " or ".join("`%s`" % c for c in sorted(on)))
    if re.search(r"(?:" + v + r"\s*\[\s*0\s*\]|\*\s*" + v + r")\s*!=\s*'0'", ctx):
        hints.append("any value not starting with `0` enables")
    if re.search(NUM + r"\s*\(\s*" + v, ctx):
        hints.append("number")
    vals = re.findall(CMP + r"\s*\(\s*" + v + r"\s*,\s*\"([^\"]*)\"", ctx)
    vals += re.findall(CMP + r"\s*\(\s*\"([^\"]*)\"\s*,\s*" + v, ctx)
    if vals:
        seen = []
        for x in vals:
            if x not in seen:
                seen.append(x)
        hints.append("values " + ", ".join("`%s`" % x for x in seen))
    return hints


# --------------------------------------------------------------------------
# Model and rendering

def build(root):
    sc = Scanner(root).run()
    KNOWN.clear()
    KNOWN.update(r["name"] for r in sc.reads if "name" in r)
    docs = Docs(root, sc.files)
    by = {}
    for r in sc.reads:
        key = r.get("name") or r.get("pattern")
        by.setdefault(key, []).append(r)
    sets = {}
    for name, rel, line in sc.sets:
        sets.setdefault(name, set()).add((rel, line))
    for name in sets:
        if name.startswith("SDL_") and name not in by:
            by[name] = []
    vars_ = []
    for key in sorted(by):
        reads = sorted(by[key], key=lambda r: (AREA_RANK[area_of(r["rel"])], r["rel"], r["line"]))
        is_pattern = bool(reads) and "pattern" in reads[0]
        sites = []
        for r in reads:
            if (r["rel"], r["line"]) not in sites:
                sites.append((r["rel"], r["line"]))
        set_sites = sorted(sets.get(key, set()))
        area = area_of(reads[0]["rel"]) if reads else area_of(set_sites[0][0])
        desc = None
        for tier in ("near", "header", "file", "header_any"):
            for r in reads:
                if tier == "file":
                    short = None
                    if r.get("via") and r.get("args"):
                        lits = STR_LIT.findall(r["args"][0])
                        short = lits[0] if lits else None
                    desc = describe_in_file(r, key, short)
                else:
                    desc = describe_site(r, key, tier)
                if desc:
                    break
            if desc:
                break
        if not desc:
            for rel, line in set_sites:
                obj = sc.objs.get(rel)
                if obj is None:
                    continue
                site = {"rel": rel, "line": line, "encl": None,
                        "lang": "py" if isinstance(obj, PyFile) else "c",
                        "pf" if isinstance(obj, PyFile) else "cf": obj}
                desc = describe_site(site, key, "near")
                if desc:
                    desc = (desc[0], desc[1].replace("the read", "where it is set"), desc[2], desc[3])
                    break
        if not desc and not is_pattern:
            desc = docs.describe(key)
        aliases = []
        for r in reads:
            for a in r.get("aliases", []):
                if a not in aliases:
                    aliases.append(a)
        values = infer_values(reads[0]) if reads else []
        read_as = None
        if reads:
            r0 = reads[0]
            src_lines = r0["cf"].lines if r0["lang"] != "py" else r0["pf"].lines
            k = r0["line"] - 1
            src = src_lines[k].strip()
            # a call that continues onto the next lines: join until balanced
            while src.count("(") > src.count(")") and k + 1 < len(src_lines) and k - r0["line"] < 4:
                k += 1
                src += " " + src_lines[k].strip()
            read_as = cap(src, 220)
        vars_.append({"name": key, "pattern": is_pattern, "area": area, "desc": desc, "reads": sites,
                      "sets": set_sites, "aliases": aliases, "values": values, "read_as": read_as,
                      "docs": [] if is_pattern else docs.mentions(key)})
    unresolved = sorted(set(sc.unresolved))
    return vars_, unresolved


def loc(rel, line):
    return "[%s:%d](../%s#L%d)" % (rel, line, rel, line)


def loc_list(sites, limit=12):
    out = [loc(r, l) for r, l in sites[:limit]]
    if len(sites) > limit:
        out.append("and %d more" % (len(sites) - limit))
    return ", ".join(out)


def entry(v):
    L = ["### `%s`" % v["name"], ""]
    if v["desc"]:
        text, kind, rel, line = v["desc"]
        L.append(md_escape(text))
        L.append("")
        src = "%s %s" % ("first doc mention," if kind == "docs" else kind + ",", loc(rel, line))
        L.append("- Description from: " + src)
    if v["aliases"]:
        L.append("- Also read as: " + ", ".join("`%s`" % a for a in v["aliases"]))
    if v["values"]:
        L.append("- Values (inferred from the read): " + "; ".join(v["values"]))
    if v["read_as"]:
        L.append("- Read as: `%s`" % v["read_as"].replace("`", "'"))
    if v["reads"]:
        L.append("- Read at: " + loc_list(v["reads"]))
    if v["sets"]:
        L.append("- Set at: " + loc_list(v["sets"], 8))
    if v["docs"]:
        L.append("- Mentioned in: " + ", ".join("[%s](../%s)" % (d, d) for d in v["docs"][:8])
                 + (" and %d more" % (len(v["docs"]) - 8) if len(v["docs"]) > 8 else ""))
    L.append("")
    return L


def render(root=ROOT):
    vars_, unresolved = build(root)
    named = [v for v in vars_ if not v["pattern"]]
    patterns = [v for v in vars_ if v["pattern"]]
    described = [v for v in named if v["desc"]]
    missing = [v for v in named if not v["desc"]]

    sections = []  # (title, anchor, [(name, lines)])
    for key, title, blurb in AREAS:
        group = [v for v in described if v["area"] == key]
        if group:
            sections.append(("%s (%d)" % (title, len(group)), blurb, group, entry))
    if missing:
        sections.append(("Needs a description (%d)" % len(missing),
                         "Read by the code, but no comment at the read and no doc names it. "
                         "Add a short comment on or above the read, then regenerate.", missing, entry))
    if patterns:
        sections.append(("Templated names (%d)" % len(patterns),
                         "Names the code builds at run time; `<...>` is the part that varies.", patterns, entry))

    head = [
        "# Environment variables",
        "",
        "<!-- GENERATED by tools/envvars.py from the code. Do not edit by hand. -->",
        "",
        "Regenerate with `python tools/envvars.py`; `python tools/envvars.py --check` (also run by",
        "`tests/test_envvars.py`) fails when this file is stale; `git config core.hooksPath .githooks` adds a",
        "pre-commit check. Search with `python tools/envvars.py WORD ...`. To describe a variable, put a comment",
        "starting with its name on the line above the read, e.g. `/* SNESRECOMP_X=<n>: what it does. */`.",
        "",
        "Every variable the toolkit's C/C++, Rust and Python sources read, found from the reads",
        "themselves (`getenv`, the repo's getenv helpers, `os.environ`). A description is the code comment",
        "at the read when there is one, otherwise a comment elsewhere in that file or the first doc line",
        "that names the variable; each entry says which. \"Values\" is inferred from the read expression;",
        "\"Read as\" is the first read, verbatim. Source line numbers are refreshed on regeneration and",
        "ignored by `--check`. Shell, PowerShell and CMake reads are not scanned.",
        "",
        "%d variables: %d described, %d need a description, %d templated names, %d unresolved reads." % (
            len(named), len(described), len(missing), len(patterns), len(unresolved)),
        "",
    ]
    body = []
    toc_targets = []  # (kind, title or name, body_line_index)
    for title, blurb, group, fn in sections:
        toc_targets.append(("h", title, len(body)))
        body += ["## " + title, "", blurb, ""]
        for v in group:
            toc_targets.append(("v", v["name"], len(body)))
            body += fn(v)
    toc_targets.append(("h", "Unresolved reads (%d)" % len(unresolved), len(body)))
    body += ["## Unresolved reads (%d)" % len(unresolved), "",
             "Reads whose variable name the scanner could not work out (a name passed in from a table or "
             "computed elsewhere). Check these by hand.", ""]
    for rel, line, expr, why in unresolved:
        body.append("- %s: `%s`" % (loc(rel, line), expr.replace("`", "'")))
    body.append("")

    toc_len = 3 + len(toc_targets) + 1
    start = len(head) + toc_len + 1  # 1-based line of body[0]
    toc = ["## Contents", "", "Line numbers in this file (read a range to get one entry)."]
    for kind, label, idx in toc_targets:
        if kind == "h":
            toc.append("- line %d: **%s**" % (start + idx, label))
        else:
            toc.append("  - line %d: `%s`" % (start + idx, label))
    toc.append("")
    text = "\n".join(head + toc + body).rstrip("\n") + "\n"
    assert text.split("\n")[start - 1].startswith("## "), "TOC line numbers are off"
    return text


def normalize(t):
    t = t.replace("\r\n", "\n")
    t = re.sub(r"(\[[^\]\n]*?):\d+\]", r"\1]", t)
    t = re.sub(r"#L\d+\)", ")", t)
    return t


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", action="store_true", help="exit 1 if %s is stale" % OUT_REL)
    ap.add_argument("--root", default=ROOT, help=argparse.SUPPRESS)
    ap.add_argument("words", nargs="*", help="search the generated reference")
    a = ap.parse_args(argv)
    out = os.path.join(a.root, OUT_REL)
    text = render(a.root)
    if a.check:
        cur = read_text(out) if os.path.exists(out) else ""
        if normalize(cur) == normalize(text):
            print("envvars: %s is current" % OUT_REL)
            return 0
        diff = difflib.unified_diff(normalize(cur).splitlines(), normalize(text).splitlines(),
                                    "committed " + OUT_REL, "generated", lineterm="", n=1)
        print("\n".join(list(diff)[:400]))
        print("envvars: %s is stale; run: python tools/envvars.py" % OUT_REL)
        return 1
    if a.words:
        words = [w.lower() for w in a.words]
        blocks = re.split(r"\n(?=### )", text)
        hits = [b for b in blocks if b.startswith("### ") and all(w in b.lower() for w in words)]
        for b in hits:
            print(b.split("\n- Read at")[0].strip())
            print()
        print("-- %d hit(s)" % len(hits))
        return 0
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    n = text.count("\n### ")
    print("envvars: wrote %s (%d entries)" % (OUT_REL, n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
