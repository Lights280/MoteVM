# moteln Static Linker

[简体中文](../../self/moteln.md) | [English](moteln.md)

`moteln` merges several MOTEBC 1.0 modules (`.mbc`) into one module. It works entirely at
**link time**: cross-module calls in the output are ordinary `CALL` instructions, so `motevm`
needs no changes and the result is still standard MOTEBC 1.0. See
[05 · Toolchain](../05-toolchain.md) for the overview and
[02 · Bytecode Format](../02-bytecode-format.md) for the container.

```text
app.mbc + lib.mbc --moteln--> linked.mbc --motevm--> stdout/trap
```

Scope:

- No runtime loading/unloading and no relocatable objects.
- No `.mtr` archives as input; unpack them to `.mbc` first.
- Flat namespace with exact `(name, arity)` matching; no namespaces or function deduplication.

## 1. Usage

```text
moteln [options] <input.mbc>...
```

Inputs merge in command-line order; the first input supplies the default entry and default META.

```bash
moteln app.mbc lib.mbc -o linked.mbc
motevm linked.mbc
```

## 2. Symbol Resolution

- **Exports**: FUNCS bit0 (assembler syntax `.func name <arity> <regs> flags=1`). An anonymous
  exported function cannot be referenced.
- **Callers** declare a dependency with an ordinary `.import name <arity>` and call it with
  `hostcall`; arguments are in `r0..r(arity-1)` and the result is written to the destination register.
- If **another input** exports a function with the same name and arity, `moteln` rewrites that
  `HOSTCALL` into a `CALL` to the merged FUNCS index and removes the import from IMPORTS.
- Imports with no match (including host functions such as `print` and `const_addr`) are preserved
  and bound by `motevm` at load time.
- `--host NAME` forces a name to stay a host import, resolving an export/import name collision.
- A module importing its **own** exported name is not resolved to itself (that would recurse); it
  stays a host import. Call the local function directly with `CALL` instead.
- Duplicate exports, matching names with different arities, and conflicting arities for the same
  import name across inputs are errors.
- Duplicate non-exported function/global names across inputs keep the first name; later duplicates
  are anonymous in FUNCS/GLOBALS (debug metadata only).

`CALL` and `HOSTCALL` share the register convention: arguments in `r0..r(arity-1)`, result in the
destination register, and callee changes to other registers do not propagate to the caller.

## 3. Constants and `const_addr` / `const_len`

CONST is merged in input order and deduplicated by exact `(kind, payload)`. After merging, every
module after the first has **shifted constant indices**; the first input can shift too if it contains
duplicate constants.

`const_addr` / `const_len` take a numeric index at runtime, which the linker cannot rewrite reliably.
Therefore:

- Linking fails with `E043` by default when a module that imports `const_addr` or `const_len` would
  actually have its constant indices shifted.
- The first input normally keeps its indices (merging starts from an empty pool and appends in input
  order), so importing `const_addr` there is safe; a later input can also stay identical when its
  constants are fully deduplicated into the earlier prefix. The linker checks the index map per module
  and rejects only modules that really shift.
- `--allow-const-shift` accepts the risk explicitly; constant addressing in those scripts may break.
- The guard is name-based: hand-written bytecode that hardcodes constant indices without importing
  `const_addr`/`const_len` cannot be detected.

## 4. Entry and Metadata

- Default entry: the first input's `header.entry`.
- `--entry NAME`: selects the unique merged function with that name; it must have arity 0.
- `--module-name NAME`: overrides the output META module name; otherwise the first input's name is used.
- Other META keys (source file, build id, comment) are inherited from the first input.
- DEBUG is preserved by default. `.loc` / `.local` PCs are function-relative and are copied as-is;
  local-variable name constant indices are remapped. `--no-debug` drops the section.
- Note: the DEBUG line table stores no per-function filename. After linking, `.loc` filenames come
  from the first input's META key 2, so line numbers survive but the filename may point at the first
  input when debugging another module.

## 5. Options

| Option | Meaning |
|---|---|
| `-o, --output FILE` | Output `.mbc` (required; `-` = stdout) |
| `--entry NAME` | Entry function name (default: first input's entry) |
| `--module-name NAME` | Output META module name |
| `--no-debug` | Omit the DEBUG section |
| `--host NAME` | Keep this name as a host import (repeatable) |
| `--allow-const-shift` | Allow `const_addr`/`const_len` index shifts |
| `--version` / `--help` | Version / help |

Exit codes: `0` success, `1` usage, `2` input or link error, `4` internal or I/O error.

## 6. Diagnostic Codes

| Code | Meaning |
|---|---|
| `E040` | Input cannot be read, loaded, or parsed/verified |
| `E041` | Duplicate exported name across inputs |
| `E042` | Import/export arity conflict, or same import name with conflicting arities |
| `E043` | `const_addr`/`const_len` found without `--allow-const-shift` |
| `E044` | Entry missing, ambiguous, or not arity 0 |
| `E045` | Merged table or 16-bit index limit exceeded |
| `E046` | Emitted image failed the post-link self-check |
| `E047` | Internal invariant failure |

## 7. Example

`lib.mta`:

```mta
.module "lib"
.entry bmain
.func add 2 2 flags=1
    add r0, r0, r1
    ret r0
.end
.func bmain 0 1
    ret r0
.end
```

`app.mta`:

```mta
.module "app"
.import add 2
.import print 1
.entry main
.func main 0 4
    llo r0, 2
    llo r1, 3
    hostcall r2, add
    mov r0, r2
    hostcall r3, print
    ret r0
.end
```

```bash
moteasm lib.mta -o lib.mbc
moteasm app.mta -o app.mbc
moteln app.mbc lib.mbc -o linked.mbc
motevm linked.mbc       # prints 5
motedis linked.mbc      # shows CALL r2, add; IMPORTS only has print
```

## 8. Limits

- Every input must be known at link time; there is no runtime loading, unloading, or module isolation.
- Each input is at most 64 MiB, and the CLI caps the total input size at 256 MiB.
- Each merged table is capped at 65536 entries, `CALL` indices are 16-bit, and the output is at most 64 MiB.
- `.mtr` is not accepted; per-input constant index spaces are not preserved.
