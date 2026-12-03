---
name: binaryapi
description: Binary Ninja's Python API for execute_python: how scripts run here, BinaryView, Function, IL, types and symbols with exact signatures, and tested recipes for scanning functions, bulk xrefs, HLIL, instructions, strings and data
host: binja
---

# Binary Ninja's Python API in Rikugan

Write the script once, correctly, from this page. Every name here exists in the installed Binary Ninja with the
signature shown. Do not probe the API with `dir()` or `help()`: if something you need is missing here, prefer a
Rikugan tool.

## How execute_python runs

- The user approves every script before it runs. Keep each one focused so the approval is easy to judge.
- `bv` is the chat's database (a `BinaryView`), `current_address` the cursor. Every name of
  `from binaryninja import *` is there too (`Type`, `Symbol`, `SymbolType`, `BinaryReader`, `HighLevelILOperation`,
  `StructureBuilder` ...), and `binaryninja` itself. Other modules can be imported (`import re`, `import struct`).
- Refused: `subprocess`, `shlex`, `pty`, `os.system`, `os.popen`, `os.exec*`, `os.spawn*`, `eval`, `exec`, `compile`,
  `__import__(...)`. The whole script is rejected before it runs.
- The namespace persists between calls: names you define stay for the next script.
- It runs off the UI thread, and Stop in the panel interrupts it. Its changes form one undo step in Binary Ninja.
- Only `print` reaches you. `log_info` and the other `log_*` functions write to Binary Ninja's log, which you cannot
  see.
- An exception comes back as `Type: message` and the line of your script it came from.
- Output is capped: a long result keeps its head and tail and the rest goes to a file you can page with `read`.
  Print summaries and counts, and at most a few hundred lines.
- After changing the database (types, functions, bytes) call `bv.update_analysis_and_wait()` before you read what
  analysis derives from it (IL, callers, variables).

### Script or tool?

Renames, comments, types and prototypes have their own tools (`rename_function`, `rename_address`,
`rename_variable`, `set_comment`, `set_function_comment`, `set_function_prototype`, `set_type`, `create_struct`,
`apply_struct_to_address`). Use them for single changes: they show in the chat and Rikugan can undo them. Use a
script for what the tools cannot do in one call: scanning many functions, bulk cross-references, IL queries, pattern
searches, statistics, decoding data.

## Writing a good script

```python
# one job, bounded, a short report at the end
LIMIT = 200
hits = [f for f in bv.functions if f.name.startswith("sub_")][:LIMIT]
print(f"{len(hits)} unnamed functions (first {LIMIT})")
for f in hits[:20]:
    print(f"  {f.start:#x} {f.name} {f.total_bytes} bytes")
```

- Check what can be missing: `bv.get_function_at` returns `None`, `bv.get_symbol_at` returns `None`,
  `bv.find_next_data` returns `None`, `func.hlil` may be unavailable (`func.hlil_if_available` is `None` then), and
  `bv.read` returns fewer bytes (or none) past the end of mapped memory.
- Addresses are plain ints. Print them as `f"{addr:#x}"`.
- Read memory with `bv.read`, `bv.read_int`, `bv.read_pointer` or a `BinaryReader`. A `BinaryView` has no `read8`
  or `read32`: those belong to `BinaryReader`.

## Reference

### BinaryView (`bv`): the database

| Call | Gives |
|---|---|
| `bv.functions` | every `Function` |
| `bv.get_function_at(addr, plat=None)` | the function starting at `addr`, or `None` |
| `bv.get_functions_containing(addr, plat=None)` | the functions that contain `addr` (a list) |
| `bv.get_functions_by_name(name, plat=None, ordered_filter=None)` | functions with that name (a list) |
| `bv.entry_function`, `bv.entry_point`, `bv.entry_functions` | where execution starts |
| `bv.symbols` | `name -> [Symbol]` of every symbol |
| `bv.get_symbol_at(addr, namespace=None)` | the `Symbol` at `addr` (`.name`, `.type`, `.address`), or `None` |
| `bv.get_symbols_by_name(name, namespace=None, ordered_filter=None)` | symbols with that name |
| `bv.get_symbols_of_type(sym_type)` | every symbol of a `SymbolType`: imports are `SymbolType.ImportAddressSymbol` (the slot an import's address is loaded from, in every format) and `SymbolType.ImportedFunctionSymbol` |
| `bv.define_user_symbol(sym)` | name an address: `Symbol(SymbolType.DataSymbol, addr, "name")` (prefer `rename_address`) |
| `bv.get_code_refs(addr, length=None, max_items=None)` | `ReferenceSource`s of the code that refers to `addr`: `.function`, `.address`, `.arch` |
| `bv.get_data_refs(addr, length=None, max_items=None)` | addresses of data that refer to `addr` |
| `bv.get_code_refs_from(addr, func=None, arch=None, length=None)` | addresses the instruction at `addr` refers to |
| `bv.get_data_refs_from(addr, length=None)` | addresses the data at `addr` refers to |
| `bv.get_callers(addr)` | call sites of `addr` (`ReferenceSource`s) |
| `bv.get_callees(addr, func=None, arch=None)` | call targets of the instruction at `addr` |
| `bv.strings` | every `StringReference`: `.start`, `.length`, `.value`, `.type` |
| `bv.get_strings(start=None, length=None)` | the strings of a range |
| `bv.get_string_at(addr, partial=False)` | the string at `addr`, or `None` |
| `bv.read(addr, length)` | `bytes` |
| `bv.read_int(address, size, sign=True, endian=None)` | an integer of `size` bytes |
| `bv.read_pointer(address, size=None)` | a pointer-sized integer |
| `bv.write(addr, data, except_on_relocation=True)` | patch bytes; returns how many were written |
| `bv.find_next_data(start, data, flags=FindFlag.FindCaseSensitive)` | address of the next match of `data` (bytes), or `None` |
| `bv.find_all_data(start, end, data, flags=FindFlag.FindCaseSensitive, progress_func=None, match_callback=None)` | every match: `(addr, DataBuffer)` pairs |
| `bv.find_next_text(start, text, settings=None, flags=FindFlag.FindCaseSensitive)` | next disassembly line with `text`, or `None` |
| `bv.find_next_constant(start, constant, settings=None)` | next use of a constant in code, or `None` |
| `bv.get_disassembly(addr, arch=None)` | one instruction as text |
| `bv.get_instruction_length(addr, arch=None)` | its length |
| `bv.get_comment_at(addr)`, `bv.set_comment_at(addr, comment)` | address comments (prefer `set_comment`) |
| `bv.segments`, `bv.get_segment_at(addr)` | segments: `.start`, `.end`, `.executable`, `.readable`, `.writable` |
| `bv.sections`, `bv.get_sections_at(addr)` | `name -> Section` (`.name`, `.start`, `.end`, `.semantics`) |
| `bv.start`, `bv.end`, `bv.arch`, `bv.platform`, `bv.endianness`, `bv.address_size`, `bv.view_type` | the view |
| `bv.is_valid_offset(addr)`, `bv.is_offset_executable(addr)` | address checks |
| `bv.data_vars`, `bv.get_data_var_at(addr)` | defined data: `.address`, `.type`, `.value`, `.name` |
| `bv.define_user_data_var(addr, var_type, name=None)` | define data of a type (a `Type` or C text) |
| `bv.create_user_function(addr, plat=None)` | create a function |
| `bv.parse_type_string(text, import_dependencies=True)` | `(Type, QualifiedName)` from C text |
| `bv.define_user_type(name, type_obj)` | add a named type (prefer `create_struct`) |
| `bv.get_type_by_name(name)` | a named type, or `None` |
| `bv.update_analysis_and_wait()` | finish analysis after changes |
| `bv.reader(address=None)` | a `BinaryReader` at `address` |

### Function (`func`)

| Member | Gives |
|---|---|
| `func.name`, `func.start`, `func.symbol`, `func.total_bytes` | identity and size |
| `func.lowest_address`, `func.highest_address`, `func.address_ranges` | extent |
| `func.basic_blocks` | `BasicBlock`s: `.start`, `.end`, `.outgoing_edges`, `.incoming_edges` (each edge has `.target`) |
| `func.instructions` | `(tokens, addr)` of every instruction: `"".join(str(t) for t in tokens)` is its text |
| `func.callers`, `func.callees` | functions calling it, functions it calls |
| `func.call_sites`, `func.caller_sites` | its calls, the calls to it (`ReferenceSource`s) |
| `func.llil`, `func.mlil`, `func.hlil` | the IL levels (computed on first use) |
| `func.mlil_if_available`, `func.hlil_if_available` | the IL when already computed, else `None` |
| `func.vars`, `func.parameter_vars` | variables (`.name`, `.type`) |
| `func.type`, `func.return_type`, `func.can_return`, `func.is_thunk` | its type |
| `func.comment`, `func.get_comment_at(addr)`, `func.set_comment_at(addr, comment)` | comments |
| `func.get_basic_block_at(addr, arch=None)`, `func.get_llil_at(addr, arch=None)` | what is at an address |
| `func.get_constants_referenced_by(addr, arch=None)` | constants of an instruction (`.value`) |
| `func.analysis_skipped` | `True` when Binary Ninja skipped it (too large) |

### IL: LLIL, MLIL, HLIL

- `func.hlil.instructions` (and `.llil`, `.mlil`) gives every instruction of the function, statement by statement.
- An instruction has `.operation` (a `HighLevelILOperation`, `MediumLevelILOperation`, `LowLevelILOperation`),
  `.address`, `.operands`, and `str(instr)`.
- `instr.traverse(cb, *args, shallow=True)` visits it and every expression inside it and yields what `cb(expr, *args)`
  returns when it is not `None`: the usual way to find calls, constants or strings at any depth.
- Calls: `HighLevelILOperation.HLIL_CALL` (and `HighLevelILOperation.HLIL_TAILCALL`),
  `MediumLevelILOperation.MLIL_CALL`, `LowLevelILOperation.LLIL_CALL`. A call has `.dest` (its target expression) and
  `.params`.
- Constants: `HighLevelILOperation.HLIL_CONST` and `HighLevelILOperation.HLIL_CONST_PTR` have `.constant`, and so has
  `HighLevelILOperation.HLIL_IMPORT` (an imported function's address).
- `func.mlil.ssa_form` is the SSA form (a `MediumLevelILFunction`): its `get_ssa_var_definition(var)` finds where an
  SSA variable is set.

### Types and symbols

| Call | Gives |
|---|---|
| `Type.int(width, sign=True, alternate_name='')`, `Type.char()`, `Type.void()` | basic types (`width` in bytes) |
| `Type.pointer(arch, type)` | a pointer (`arch`: `bv.arch`) |
| `Type.array(type, count)` | an array |
| `Type.function(ret=None, params=None)` | a function type |
| `StructureBuilder.create(members=None)` | a structure to fill: `.append(type, name='')` |
| `bv.parse_type_string("struct cfg { int magic; char key[16]; }")` | `(Type, name)` |
| `Symbol(sym_type, addr, short_name)` | a symbol: `SymbolType.FunctionSymbol`, `SymbolType.DataSymbol` ... |
| `BinaryReader(view, endian=None, address=None)` | sequential reads: `.read8()`, `.read16()`, `.read32()`, `.read64()`, `.seek(offset)`, `.offset` |

`FindFlag.FindCaseSensitive` / `FindFlag.FindCaseInsensitive`, `SegmentFlag.SegmentExecutable`,
`SectionSemantics.ReadOnlyCodeSectionSemantics`, `Endianness.LittleEndian` / `Endianness.BigEndian` are the enums
the calls above take or return.

## Recipes

### Functions: scan, filter, rank

```python
def functions(skip_thunks=True):
    """Every analysed function, thunks left out."""
    for f in bv.functions:
        if f.analysis_skipped or (skip_thunks and f.is_thunk):
            continue
        yield f

funcs = list(functions())
print(f"{len(funcs)} functions, {sum(1 for f in funcs if f.name.startswith('sub_'))} unnamed")
for f in sorted(funcs, key=lambda f: -f.total_bytes)[:10]:
    print(f"  {f.start:#x} {f.total_bytes:6d} bytes  {f.name}  callers: {len(f.callers)}")
```

### Bulk cross-references

```python
import collections

def callers_of(name_or_addr):
    """Functions that call a function, given by name or address."""
    if isinstance(name_or_addr, int):
        targets = [name_or_addr]
    else:
        targets = [s.address for s in bv.get_symbols_by_name(name_or_addr)]
    out = set()
    for addr in targets:
        for ref in bv.get_code_refs(addr):
            if ref.function is not None:
                out.add(ref.function.start)
    return sorted(out)

# the most called functions
counts = collections.Counter()
for f in bv.functions:
    for callee in f.callees:
        counts[callee.start] += 1
for addr, n in counts.most_common(10):
    sym = bv.get_symbol_at(addr)
    print(f"{n:5d}  {sym.name if sym else hex(addr)}")

if counts:
    top = counts.most_common(1)[0][0]
    print(f"{top:#x} is called from {len(callers_of(top))} functions")
```

### HLIL: calls and their arguments

```python
def calls_in(func):
    """(address, callee name, argument texts) of every call in the function's HLIL."""
    if func.analysis_skipped:
        return []

    def call(expr):
        if expr.operation in (HighLevelILOperation.HLIL_CALL, HighLevelILOperation.HLIL_TAILCALL):
            dest = expr.dest
            name = str(dest)
            if dest.operation in (HighLevelILOperation.HLIL_CONST_PTR, HighLevelILOperation.HLIL_IMPORT):
                sym = bv.get_symbol_at(dest.constant)
                name = sym.name if sym else hex(dest.constant)
            return (expr.address, name, [str(p) for p in expr.params])
        return None

    out = []
    for instr in func.hlil.instructions:
        out.extend(instr.traverse(call))
    return out

f = max(bv.functions, key=lambda f: len(f.callees))
for addr, name, args in calls_in(f)[:15]:
    print(f"{addr:#x} {name}({', '.join(args)})")
```

### Instructions and disassembly

```python
def find_mnemonic(func, mnemonic):
    """(address, text) of the instructions with that mnemonic."""
    out = []
    for tokens, addr in func.instructions:
        text = "".join(str(t) for t in tokens)
        if text.split(" ", 1)[0] == mnemonic:
            out.append((addr, text))
    return out

hits = []
for f in list(bv.functions)[:300]:
    hits.extend(find_mnemonic(f, "eor" if bv.arch.name.startswith("aarch64") else "xor"))
print(f"{len(hits)} xor instructions in the first 300 functions")
for addr, text in hits[:10]:
    print(f"  {addr:#x} {text}")

# LLIL: every call, with its target when it is known
f = bv.entry_function or next(iter(bv.functions))
for instr in f.llil.instructions:
    if instr.operation == LowLevelILOperation.LLIL_CALL:
        print(f"{instr.address:#x} call {instr.dest}")
```

### Strings and data

```python
found = []
for s in bv.strings:
    if any(k in s.value.lower() for k in ("http", "password", "key")):
        users = {ref.function.name for ref in bv.get_code_refs(s.start) if ref.function is not None}
        found.append((s.start, s.value[:80], sorted(users)))
print(f"{len(found)} interesting strings of {len(bv.strings)}")
for addr, text, users in found[:20]:
    print(f"  {addr:#x} {text!r} used by {users[:3]}")

# a value table read without defining anything: dwords from an address
def read_dwords(addr, count):
    r = BinaryReader(bv, address=addr)
    return [r.read32() for _ in range(count)]

print([hex(v) for v in read_dwords(bv.start, 4)])
```

### Byte patterns

```python
def find_all(pattern, limit=50):
    """Every match of a byte string, in the whole view."""
    out = []
    addr = bv.start
    while len(out) < limit:
        addr = bv.find_next_data(addr, pattern)
        if addr is None:
            break
        out.append(addr)
        addr += 1
    return out

for addr in find_all(b"\x7fELF", limit=5):
    funcs = bv.get_functions_containing(addr)
    print(f"{addr:#x} in {funcs[0].name if funcs else '(no function)'}")
```

### Sections, segments, imports

```python
for name, sec in bv.sections.items():
    print(f"{name:20} {sec.start:#x}-{sec.end:#x} {sec.semantics.name}")
for seg in bv.segments:
    print(f"segment {seg.start:#x}-{seg.end:#x} {'x' if seg.executable else '-'}")

def import_users(sym):
    """Functions that use an import: the code that loads its slot, or, when that is a small stub (an ELF's PLT
    entry), the stub's callers."""
    users = set()
    for ref in bv.get_code_refs(sym.address):
        f = ref.function
        if f is None:
            continue
        if f.total_bytes <= 32 and len(f.basic_blocks) == 1:
            users.update(c.start for c in f.callers)
        else:
            users.add(f.start)
    return users

imports = bv.get_symbols_of_type(SymbolType.ImportAddressSymbol) or bv.get_symbols_of_type(SymbolType.ImportedFunctionSymbol)
print(f"{len(imports)} imports")
for sym in sorted(imports, key=lambda s: -len(import_users(s)))[:10]:
    print(f"  {sym.name}: used by {len(import_users(sym))} functions")
```

### Basic blocks

```python
f = max(bv.functions, key=lambda f: len(f.basic_blocks))
edges = sum(len(b.outgoing_edges) for b in f.basic_blocks)
print(f"{f.name}: {len(f.basic_blocks)} blocks, {edges} edges")
for b in list(f.basic_blocks)[:5]:
    print(f"  {b.start:#x}-{b.end:#x} -> {[hex(e.target.start) for e in b.outgoing_edges]}")
```

### Types and structures

```python
t, name = bv.parse_type_string("struct rk_config_t { uint32_t magic; char key[16]; void* next; }")
print(f"{name}: {t.width} bytes")
for m in t.members:
    print(f"  +{m.offset:#x} {m.name}: {m.type}")

# the same structure built member by member
s = StructureBuilder.create()
s.append(Type.int(4, False), "magic")
s.append(Type.array(Type.char(), 16), "key")
s.append(Type.pointer(bv.arch, Type.void()), "next")
print(f"built: {s.width} bytes")
```

### Patching (when the user asked for it)

```python
def patch_asm(addr, asm):
    """Assemble `asm` at `addr` and write it; returns the original bytes (write them back to undo)."""
    code = bv.arch.assemble(asm, addr)
    before = bv.read(addr, len(code))
    bv.write(addr, code)
    return before
```
