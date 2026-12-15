# selfhost: the Insty compiler in Insty (stage1)

Stage1 is the compiler being rewritten in Insty. It is built by the C++
compiler (stage0, `../src`) and checked against it piece by piece; the plan and
progress live in `../../BOOTSTRAP.md`.

| Piece | File | Oracle |
|-------|------|--------|
| Lexer | `src/lexer.ins` | `--emit-tokens`, byte for byte (`tests/lex_diff.py`, `tests/lex_fuzz.py`) |
| Parser | `src/ast.ins`, `src/parser.ins`, `src/ast_dump.ins` | `--dump-ast`, byte for byte (`tests/lex_diff.py --mode dump-ast`, `tests/parse_fuzz.py`) |
| Module pipeline, `#if` | `src/driver.ins`, `src/comptime_if.ins`, `src/target.ins` | `--dump-sema`, `--sections tree --plain` (`tests/sema_diff.py`) |
| Types | `src/types.ins` | through the `--dump-sema` tables |
| Sema | `src/sema.ins`, `src/sema_info.ins`, `src/ast_clone.ins` | `--dump-sema`, every section (`tests/sema_diff.py`, `tests/parse_fuzz.py --mode dump-sema`; extra inputs in `tests/sema/`) |
| Machine IR, dumper | `src/machine_ir.ins`, `src/mir_dump.ins` | the `--dump-mir` text format |
| Instruction selection | `src/isel.ins`, `src/layout.ins` (in progress) | `--dump-mir` `## isel` sections (`tests/mir_diff.py`) |
| Rest of the backend | (next) | later `--dump-mir` stages, then a byte-identical .exe |

## Build

```bash
# Windows (stage1 targets x86_64_windows first)
build-local/insty.exe --target x86_64_windows --stack-size 64M \
    -L selfhost/src selfhost/src/main.ins -o build-local/insty1.exe
```

## Check

```bash
# every .ins file in the repository lexes identically
python selfhost/tests/lex_diff.py --stage0 build-local/insty.exe --stage1 build-local/insty1.exe
# random, mostly malformed input (add --seed N for a different run)
python selfhost/tests/lex_fuzz.py --stage0 build-local/insty.exe --stage1 build-local/insty1.exe
# the same for parse trees
python selfhost/tests/lex_diff.py --mode dump-ast --stage0 build-local/insty.exe --stage1 build-local/insty1.exe
python selfhost/tests/parse_fuzz.py --stage0 build-local/insty.exe --stage1 build-local/insty1.exe
# sema (`--sections` / `--plain` / `--prefix` narrow the comparison)
python selfhost/tests/sema_diff.py --stage0 build-local/insty.exe --stage1 build-local/insty1.exe
python selfhost/tests/parse_fuzz.py --mode dump-sema --stage0 build-local/insty.exe \
    --stage1 build-local/insty1.exe
# instruction selection, per function (counts same / differ / missing)
python selfhost/tests/mir_diff.py --stage0 build-local/insty.exe --stage1 build-local/insty1.exe \
    tests/corpus/cases/*.ins
```

CTest runs the lexer, parser and sema checks (`insty_selfhost_*`), building stage1
first. Every script runs the compilers under `tools/sandbox.py`'s limits.

## Conventions

- Tokens are plain structs; their text is a range (`Str`) in one shared
  `Arena`, so token vectors copy cheaply and text may hold NUL bytes. The tree
  keeps using the same arena; a build shares one across all its modules.
- Tree nodes are a sum type (`Node`) of pointers to per-kind classes. Sema's
  per-node results are side tables keyed by node address (`node_addr`), as
  in stage0.
- Sema's records are classes held by pointer; a record taken from another
  module is copied first, as the C++ copies its record vectors.
- Insty cannot split a class across modules, and modules cannot import each
  other cyclically, so the checker is one module (`sema.ins`), like
  typecheck.cpp. A generic class's body is checked in the importing module:
  anything it calls must be exported (`sema_info.bytes_less`).
- Token kinds are a `u8` C enum with a `T` prefix (`TKwModule`), keeping bare
  variant names clear of other modules' names.
- Behaviour, including error positions and odd corner cases, matches stage0
  exactly until stage1 replaces it. Deliberate departures get recorded in
  BOOTSTRAP.md first.
