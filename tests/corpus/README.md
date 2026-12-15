# Generated test corpus

Self-checking Insty programs, generated with fixed seeds by `gen.py`. Each
program's `main` returns 42 when every check holds, otherwise
`1 + (index of the first failing check % 40)`. The expected values come from
oracles in the generator that model the language (integer widths and wrapping,
truncating division, IEEE-754 floats, destructor order, aliasing of pointers
and slices, ...) — never from the compiler — so a failure is a disagreement
between the compiler and the language, or between targets.

| Category    | What it exercises |
|-------------|-------------------|
| `intexpr`   | integer expression trees over every width, at run time and over constants |
| `ctrl`      | random structured control flow, calls, a local array, short-circuit side effects |
| `calls`     | 1–14 arguments of every scalar kind and of small structs; struct returns (register, stack and by-reference passing) |
| `floats`    | f64/f32 arithmetic and comparisons, bit-exact; float↔integer conversions |
| `fmt`       | string interpolation of every scalar kind |
| `raii`      | destructor order through scopes, loops, early returns, temporaries, reassignment |
| `sumtypes`  | tagged unions with payloads, `switch` with block/expression/default arms |
| `generics`  | `Vector<i64>`, `Vector<String>`, `StringMap<i64>` against Python lists/dicts |
| `wide`      | i128/u128 arithmetic, shifts, division, comparisons, decimal formatting |
| `aggr`      | struct/array value semantics, pointers and slices that alias, nested fields |
| `comptime`  | `[comptime(on)]` functions called with constants (compile-time VM) and with run-time values |
| `strings`   | `String` and `std::str` against Python's `str`; run-time vs compile-time `@hash` |
| `closures`  | captured copies, block bodies, lambdas as `func<>` values |
| `operators` | a value class with overloaded arithmetic, comparison and `[]` operators |
| `errors`    | programs that must be rejected, each with the diagnostic code it must report |

## Running

```bash
python tests/corpus/run.py --insty build/insty.exe                 # every target, -O0 and -O2
python tests/corpus/run.py --insty build/insty.exe --targets wasm --filter ctrl_00
python tests/corpus/run.py --insty build/insty.exe --opts O1,O3 --extra-flags=--bounds-check
```

Targets are `windows` (PE, Windows hosts), `linux` (ELF; natively on Linux,
through WSL on Windows) and `wasm` (wasmtime); one that cannot run on this
host is skipped. CTest runs one `insty_corpus_<category>_<target>` test each.

## Directives

A file may say, in a `//` comment in its first 30 lines:

- `// expect: N` — the exit status to expect (default 42)
- `// expect-error: E2005` — compilation must fail and mention the code
- `// targets: windows wasm`, `// opts: O0`, `// flags: --bounds-check`

Hand-written cases can go in `tests/corpus/cases/`, which the runner also
reads by default.

## Regenerating

```bash
python tests/corpus/gen.py                    # rewrites generated/ (deterministic)
python tests/corpus/gen.py --only ctrl --count 5 --out /tmp/x
```

When a generated check fails, the file is a complete reproducer: compile it,
and the failing check index is the exit status minus one.
