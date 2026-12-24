"""Public runner headers compile on their own as C11 and as C++17/20/23.

Each header is the only include of a translation unit, so it must bring every
type it uses (self-containment), and parsing it as C++20/23 rejects C++
keywords used as identifiers (e.g. a field named `requires` broke C++20
builds of mod_runtime.cpp) and C-only constructs. Every header that declares
functions must also give them C linkage under C++ (an `extern "C"` block
guarded by __cplusplus), or a C++ caller links against mangled names.

The list is the set of runner headers added or changed by the feature-group /
fixed-content work; add a header here when it becomes public.
"""
import pathlib
import re
import shutil
import subprocess
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests'))
from c_toolchain import find_c_compiler  # noqa: E402

SRC = ROOT / 'runner' / 'src'
HEADERS = [
    'common_rtl.h',
    'cpu_state.h',
    'desktop/host_main.h',
    'desktop/host_rom_sequence.h',
    'fixed_content.h',
    'host_notice.h',
    'host_paths.h',
    'host_args.h',
    'launcher.h',
    'mod_group.h',
    'mod_hook.h',
    'mod_operand.h',
    'mod_runtime.h',
    'program_module.h',
    'program_sources.h',
    'snapshot_guard.h',
    'snes/interp_bridge.h',
]
INCLUDES = [SRC, SRC / 'snes']

# C++ keywords (through C++23) that are ordinary identifiers in C.
CXX_ONLY_KEYWORDS = {
    'alignas', 'alignof', 'and', 'and_eq', 'asm', 'bitand', 'bitor', 'bool',
    'catch', 'char8_t', 'char16_t', 'char32_t', 'class', 'co_await',
    'co_return', 'co_yield', 'compl', 'concept', 'const_cast', 'consteval',
    'constexpr', 'constinit', 'decltype', 'delete', 'dynamic_cast', 'explicit',
    'export', 'false', 'friend', 'mutable', 'namespace', 'new', 'noexcept',
    'not', 'not_eq', 'nullptr', 'operator', 'or', 'or_eq', 'private',
    'protected', 'public', 'reinterpret_cast', 'requires', 'static_assert',
    'static_cast', 'template', 'this', 'thread_local', 'throw', 'true', 'try',
    'typeid', 'typename', 'using', 'virtual', 'wchar_t', 'xor', 'xor_eq',
}
# Spelled in these headers only as the C/C++ shared meaning.
ALLOWED = {'bool', 'true', 'false'}


def cxx_for(cc):
    path = pathlib.Path(cc)
    name = path.name
    for c, cxx in (('clang', 'clang++'), ('gcc', 'g++'), ('cc', 'c++')):
        if name.startswith(c) or name.endswith(c) or name.endswith(c + '.exe'):
            candidate = path.with_name(name.replace(c, cxx, 1))
            if candidate.is_file() or shutil.which(str(candidate)):
                return str(candidate)
    for name in ('g++', 'clang++', 'c++'):
        found = shutil.which(name)
        if found:
            return found
    return None


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', ' ', text)
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', text)


def compile_alone(compiler, header, lang, std, tmp_path):
    suffix = '.c' if lang == 'c' else '.cpp'
    unit = tmp_path / ('unit_' + re.sub(r'\W', '_', header) + '_' + std + suffix)
    unit.write_text('#include "%s"\n' % header)
    argv = [compiler, '-x', 'c' if lang == 'c' else 'c++', '-std=' + std,
            '-fsyntax-only', '-Wall', '-Wextra', '-Werror', '-pedantic-errors']
    for inc in INCLUDES:
        argv += ['-I', str(inc)]
    argv.append(str(unit))
    return subprocess.run(argv, capture_output=True, text=True)


@pytest.fixture(scope='module')
def compilers():
    cc = find_c_compiler()
    if not cc:
        pytest.skip('C compiler required')
    cxx = cxx_for(cc)
    if not cxx:
        pytest.skip('C++ compiler required')
    return cc, cxx


@pytest.mark.parametrize('header', HEADERS)
def test_header_compiles_alone_as_c_and_cxx(header, compilers, tmp_path):
    cc, cxx = compilers
    failures = []
    for lang, std, compiler in (('c', 'c11', cc), ('c++', 'c++17', cxx),
                                ('c++', 'c++20', cxx), ('c++', 'c++23', cxx)):
        r = compile_alone(compiler, header, lang, std, tmp_path)
        if r.returncode:
            failures.append('%s %s:\n%s' % (lang, std, (r.stderr or r.stdout)[-1500:]))
    assert not failures, header + '\n' + '\n'.join(failures)


def c_view(code):
    """The header as a C compiler sees it: the branch under `#ifdef
    __cplusplus` (or `#if defined(__cplusplus)`) dropped up to its #else or
    #endif, and preprocessor lines removed."""
    out, stack = [], []          # stack entry: None, or True/False = C++ branch active
    for line in code.splitlines():
        d = line.strip()
        if d.startswith('#'):
            word = d[1:].strip()
            if word.startswith('if'):
                cxx = re.match(r'(ifdef\s+__cplusplus\b|if\s+defined\s*\(?\s*__cplusplus\b)', word)
                stack.append(True if cxx else None)
            elif word.startswith('else') and stack and stack[-1] is not None:
                stack[-1] = False
            elif word.startswith('endif') and stack:
                stack.pop()
            continue
        if True not in stack:
            out.append(line)
    return '\n'.join(out)


def test_c_view_drops_cxx_only_blocks():
    code = '#ifdef __cplusplus\nnamespace x {}\n#else\nint c_only;\n#endif\nint both;\n'
    assert c_view(code).split() == ['int', 'c_only;', 'int', 'both;']


@pytest.mark.parametrize('header', HEADERS)
def test_header_has_no_cxx_keyword_identifiers(header):
    code = c_view(strip_comments((SRC / header).read_text(encoding='utf-8')))
    used = sorted(set(re.findall(r'\b[A-Za-z_]\w*\b', code)) & (CXX_ONLY_KEYWORDS - ALLOWED))
    assert not used, '%s uses C++ keywords as C identifiers: %s' % (header, used)


# Headers of static functions only: nothing to link against.
NO_PROTOTYPES = {'desktop/host_rom_sequence.h'}


def prototypes(cc, header, includes=INCLUDES):
    """Names of the functions `header` itself declares, as the C preprocessor
    leaves it (conditionals and macros resolved, other headers dropped)."""
    argv = [cc, '-std=c11', '-E', '-x', 'c', *(a for inc in includes for a in ('-I', str(inc))), str(header)]
    run = subprocess.run(argv, capture_output=True, text=True)
    assert run.returncode == 0, run.stderr[-1500:]
    text, own = [], True
    for line in run.stdout.splitlines():
        marker = re.match(r'#\s*(?:line\s+)?\d+\s+"([^"]*)"', line)
        if marker:
            own = pathlib.Path(marker[1].replace('\\\\', '/')).name == pathlib.Path(header).name
        elif own and not line.startswith('#'):
            text.append(line)
    code = re.sub(r'__attribute__\s*\(\(.*?\)\)', ' ', ' '.join(text))
    code = re.sub(r'"(?:\\.|[^"\\])*"', '""', code)
    while '{' in code:                     # bodies: struct fields, inline functions
        code, n = re.subn(r'\{[^{}]*\}', '; ' if ')' in code else ' ', code)
        assert n
    names = []
    for statement in code.split(';'):
        statement = ' '.join(statement.split())
        call = re.match(r'(?:extern )?(?!typedef\b|static\b|_Static_assert\b)[\w \*]*?\b(\w+) ?\((?! ?\*)', statement)
        if call and statement.endswith(')') and '=' not in statement:
            names.append(call[1])
    return sorted(set(names))


def link_cxx_caller(cc, cxx, header, names, tmp_path, includes=INCLUDES):
    """A C++ program that takes the address of every function, linked with
    definitions compiled as C."""
    caller, library = tmp_path / 'caller.cpp', tmp_path / 'library.c'
    caller.write_text(f'#include "{header}"\nvoid *const table[] = {{\n' +
                      ''.join(f'  reinterpret_cast<void *>(&{n}),\n' for n in names) +
                      '};\nint main(int argc, char **) { return table[argc % ' + str(len(names)) + '] == nullptr; }\n',
                      encoding='utf-8')
    library.write_text(''.join(f'void {n}(void) {{}}\n' for n in names), encoding='utf-8')
    flags = [a for inc in includes for a in ('-I', str(inc))]
    for argv in ([cc, '-std=c11', '-fno-builtin', '-w', '-c', str(library), '-o', str(tmp_path / 'library.o')],
                 [cxx, '-std=c++17', *flags, '-c', str(caller), '-o', str(tmp_path / 'caller.o')],
                 [cxx, str(tmp_path / 'caller.o'), str(tmp_path / 'library.o'), '-o', str(tmp_path / 'caller.exe')]):
        run = subprocess.run(argv, capture_output=True, text=True)
        if run.returncode:
            return run
    return subprocess.run([str(tmp_path / 'caller.exe')], capture_output=True, text=True, timeout=60)


@pytest.mark.parametrize('header', HEADERS)
def test_header_functions_have_c_linkage_under_cxx(header, compilers, tmp_path):
    names = prototypes(compilers[0], SRC / header)
    if header in NO_PROTOTYPES:
        assert not names, header + ' declares functions now: ' + ', '.join(names)
        return
    assert names, header + ': no function declaration was found; the check would test nothing'
    run = link_cxx_caller(*compilers, header, names, tmp_path)
    assert run.returncode == 0, header + '\n' + run.stderr[-2000:]


def test_linkage_check_catches_a_missing_extern_c(compilers, tmp_path):
    header = tmp_path / 'sample.h'
    text = 'typedef struct S { int (*f)(int); } S;\nextern int (*hook)(int);\nint first(S *s);\nstatic inline int no(void) { return 0; }\nvoid second(void);\n'
    guarded = '#ifdef __cplusplus\nextern "C" {\n#endif\n' + text + '#ifdef __cplusplus\n}\n#endif\n'
    for body, linked in ((guarded, True), (text, False)):
        header.write_text(body, encoding='utf-8')
        names = prototypes(compilers[0], header, [tmp_path])
        assert names == ['first', 'second']
        assert (link_cxx_caller(*compilers, 'sample.h', names, tmp_path, [tmp_path]).returncode == 0) is linked


def test_keyword_check_catches_the_cxx20_break():
    """The check above would have caught the field that broke C++20 builds."""
    sample = 'typedef struct { const char *const *requires; unsigned n; } Decl;'
    used = set(re.findall(r'\b[A-Za-z_]\w*\b', strip_comments(sample))) & CXX_ONLY_KEYWORDS
    assert used == {'requires'}
