---
name: idapython
description: IDAPython for execute_python in IDA 9: how scripts run here, every module's key functions with exact signatures, and tested recipes for scanning functions, bulk xrefs, decompiling, instructions, strings and data
host: ida
---

# IDAPython in Rikugan (IDA 9.x)

Write the script once, correctly, from this page. Every function named here exists in IDA 9.3 with the signature shown.
Do not probe the API with `dir()` or `help()`: if something you need is missing here, prefer a Rikugan tool.

## How execute_python runs

- The user approves every script before it runs. Keep each one focused so the approval is easy to judge.
- It runs on IDA's main thread. IDA is frozen until the script returns and there is no timeout, so bound every
  loop (a function count, a byte range) and never wait for input.
- The namespace persists between calls: variables and helper functions you define stay for the next script.
- Preloaded: `idaapi`, `idautils`, `idc`, `ida_auto`, `ida_bytes`, `ida_entry`, `ida_frame`, `ida_funcs`, `ida_gdl`,
  `ida_hexrays`, `ida_ida`, `ida_idaapi`, `ida_idp`, `ida_kernwin`, `ida_lines`, `ida_loader`, `ida_nalt`,
  `ida_name`, `ida_offset`, `ida_search`, `ida_segment`, `ida_segregs`, `ida_strlist`, `ida_typeinf`, `ida_ua`,
  `ida_xref`. Any other module can be imported (`import re`, `import collections`, `from ida_hexrays import *`).
- Refused: `subprocess`, `shlex`, `pty`, `os.system`, `os.popen`, `os.exec*`, `os.spawn*`, `eval`, `exec`, `compile`,
  `__import__(...)`. The whole script is rejected before it runs.
- Only `print` reaches you. `ida_kernwin.msg` writes to IDA's output window, which you cannot see.
- An exception comes back as `Type: message` and the line of your script it came from.
- Output is capped: a long result keeps its head and tail and the rest goes to a file you can page with `read`.
  Print summaries and counts, and at most a few hundred lines.
- IDA 9 removed the modules `ida_struct` and `ida_enum` (structures and enums are types: `ida_typeinf`) and the
  `find_binary` functions of `ida_search` and `idc` (use `ida_bytes.find_bytes`).

### Script or tool?

Renames, comments, types and prototypes have their own tools (`rename_function`, `rename_address`,
`rename_variable`, `set_comment`, `set_function_comment`, `set_function_prototype`, `set_type`, `create_struct`,
`apply_struct_to_address`). Use them: the user can undo them and they show in the chat. Use a script for what the
tools cannot do in one call: scanning many functions, bulk cross-references, pattern searches, statistics, decoding
data. A script's changes to the database cannot be undone from Rikugan.

## Writing a good script

```python
# one job, bounded, a short report at the end
LIMIT = 200
hits = []
for ea in idautils.Functions():
    if len(hits) >= LIMIT:
        break
    name = ida_funcs.get_func_name(ea)
    if name.startswith("sub_"):
        hits.append((ea, name))
print(f"{len(hits)} unnamed functions (first {LIMIT})")
for ea, name in hits[:20]:
    print(f"  {ea:#x} {name}")
```

- Check every result that can fail: `ida_funcs.get_func` returns `None`, address lookups return `idc.BADADDR`,
  `ida_bytes.get_bytes` returns `None`, `ida_hexrays.decompile` raises `ida_hexrays.DecompilationFailure`.
- Addresses are plain ints. Print them as `f"{ea:#x}"`.
- Put reusable helpers in a first script, then call them from the next ones (the namespace persists).

## Module reference

### idautils: iterators

| Call | Gives |
|---|---|
| `idautils.Functions(start=None, end=None)` | start address of every function (in a range when given) |
| `idautils.Heads(start=None, end=None)` | address of every item (instruction or data) |
| `idautils.FuncItems(start)` | every instruction address of the function containing `start` |
| `idautils.Chunks(start)` | `(start_ea, end_ea)` of each chunk of a function |
| `idautils.XrefsTo(ea, flags=0)` | xref objects to `ea`: `.frm`, `.to`, `.type`, `.iscode` |
| `idautils.XrefsFrom(ea, flags=0)` | xref objects from `ea` |
| `idautils.CodeRefsTo(ea, flow)` | addresses that jump or call to `ea` (`flow`: include fall-through) |
| `idautils.CodeRefsFrom(ea, flow)` | code targets of the instruction at `ea` |
| `idautils.DataRefsTo(ea)` / `idautils.DataRefsFrom(ea)` | data references to / from `ea` |
| `idautils.Strings(default_setup=False)` | the string list: items with `.ea`, `.length`, `.strtype`, `str(item)` |
| `idautils.Segments()` | start address of every segment |
| `idautils.Names()` | `(ea, name)` of every named address |
| `idautils.Entries()` | `(index, ordinal, ea, name)` of every entry point and export |
| `idautils.DecodeInstruction(ea)` | an `ida_ua.insn_t`, or `None` |

`flags` of `XrefsTo` / `XrefsFrom`: `ida_xref.XREF_ALL` (0, every xref), `ida_xref.XREF_FAR` (no ordinary flow),
`ida_xref.XREF_DATA` (data only). `idautils.XrefTypeName(typecode)` names an xref's `.type` ("Code_Near_Call", "Data_Read").

### idc: one-call helpers

| Call | Gives |
|---|---|
| `idc.get_func_name(ea)` | name of the function containing `ea` |
| `idc.get_name(ea, gtn_flags=0)` | name at `ea` ("" when none) |
| `idc.get_name_ea_simple(name)` | address of `name`, or `idc.BADADDR` |
| `idc.set_name(ea, name, flags=0)` | rename (prefer the `rename_*` tools) |
| `idc.get_func_attr(ea, attr)` | `idc.FUNCATTR_START`, `idc.FUNCATTR_END`, `idc.FUNCATTR_FLAGS` ... |
| `idc.get_func_flags(ea)` | flags of the function at `ea` (`idc.FUNC_LIB`, `idc.FUNC_THUNK` ...) |
| `idc.get_wide_byte(ea)`, `idc.get_wide_word(ea)`, `idc.get_wide_dword(ea)`, `idc.get_qword(ea)` | values |
| `idc.get_bytes(ea, size, use_dbg=False)` | `bytes`, or `None` |
| `idc.get_strlit_contents(ea, length=-1, strtype=0)` | the string's `bytes` (`strtype`: `idc.STRTYPE_C`, `idc.STRTYPE_C_16`) |
| `idc.print_insn_mnem(ea)` | mnemonic ("call", "mov") |
| `idc.print_operand(ea, n)` | operand `n` as text |
| `idc.get_operand_type(ea, n)` | `idc.o_reg`, `idc.o_imm`, `idc.o_mem`, `idc.o_near`, `idc.o_displ`, `idc.o_phrase` ... |
| `idc.get_operand_value(ea, n)` | immediate value, or target address |
| `idc.generate_disasm_line(ea, flags)` / `idc.GetDisasm(ea)` | the disassembly line (`GetDisasm` without tags) |
| `idc.next_head(ea, maxea=idc.BADADDR)`, `idc.prev_head(ea, minea=0)` | next / previous item |
| `idc.get_item_size(ea)` | size of the item at `ea` |
| `idc.get_cmt(ea, rptble)`, `idc.set_cmt(ea, comm, rptble)` | comments (`rptble`: repeatable) |
| `idc.get_func_cmt(ea, repeatable)`, `idc.set_func_cmt(ea, cmt, repeatable)` | function comments |
| `idc.get_segm_name(ea)`, `idc.get_segm_start(ea)`, `idc.get_segm_end(ea)` | segment of `ea` |
| `idc.get_type(ea)` | the type at `ea` as C text, or `None` |
| `idc.SetType(ea, newtype)` | apply a C declaration ("int __cdecl f(char *s);"); prefer `set_type` |
| `idc.demangle_name(name, disable_mask)` | demangled name or `None` (`disable_mask`: `idc.get_inf_attr(idc.INF_SHORT_DN)`) |
| `idc.get_input_file_path()`, `idc.get_root_filename()` | the input file |
| `idc.here()` | the cursor address |
| `idc.BADADDR` | "no address" |

### ida_funcs: functions

| Call | Gives |
|---|---|
| `ida_funcs.get_func(ea)` | the `func_t` containing `ea`, or `None`: `.start_ea`, `.end_ea`, `.flags`, `.size()` |
| `ida_funcs.get_func_name(ea)` | its name |
| `ida_funcs.get_func_qty()`, `ida_funcs.getn_func(n)` | count, and the `n`th function |
| `ida_funcs.add_func(ea)` | create a function at `ea` |
| `ida_funcs.calc_thunk_func_target(pfn)` | `(target_ea, ptr)` of a thunk |
| flags | `ida_funcs.FUNC_LIB` (library), `ida_funcs.FUNC_THUNK` (thunk) |

### ida_bytes: bytes, flags, items, searching

| Call | Gives |
|---|---|
| `ida_bytes.get_byte(ea)`, `ida_bytes.get_word(ea)`, `ida_bytes.get_dword(ea)`, `ida_bytes.get_qword(ea)` | values |
| `ida_bytes.get_bytes(ea, size, gmb_flags=1)` | `bytes`, or `None` |
| `ida_bytes.patch_bytes(ea, buf)`, `ida_bytes.patch_byte(ea, x)` | patch (the original stays: `get_original_byte`) |
| `ida_bytes.get_original_byte(ea)`, `ida_bytes.revert_byte(ea)` | before a patch, undo a patch |
| `ida_bytes.get_flags(ea)` | flags for `is_code(F)`, `is_data(F)`, `is_strlit(F)` |
| `ida_bytes.find_bytes(bs, range_start, range_size=None, range_end=BADADDR, mask=None, flags=8, radix=16)` | address of a byte pattern, or `BADADDR` |
| `ida_bytes.find_string(_str, range_start, range_end=BADADDR, ...)` | address of a string, or `BADADDR` |
| `ida_bytes.next_head(ea, maxea)`, `ida_bytes.prev_head(ea, minea)` | `maxea` / `minea` are required here |
| `ida_bytes.get_item_head(ea)`, `ida_bytes.get_item_end(ea)`, `ida_bytes.get_item_size(ea)` | the item around `ea` |
| `ida_bytes.create_strlit(start, len, strtype)`, `ida_bytes.create_dword(ea, length)`, `ida_bytes.create_qword(ea, length)` | define data |
| `ida_bytes.del_items(ea, flags=0, nbytes=1)` | undefine |
| `ida_bytes.get_strlit_contents(ea, len, type)` | the string's `bytes` |

`find_bytes` takes the pattern as bytes (`b"\x48\x8b"`) or as hex text (`"48 8B ?? ?? 05"`, `??` matches any byte).
Search the next match from `found + 1`.

### ida_ua and ida_idp: instructions

| Call | Gives |
|---|---|
| `insn = ida_ua.insn_t(); n = ida_ua.decode_insn(insn, ea)` | decode; `n` is the length, 0 when it is no instruction |
| `insn.itype`, `insn.size`, `insn.ea`, `insn.get_canon_mnem()` | the instruction |
| `insn.ops[i]` | operand `i`: `.type`, `.reg`, `.value`, `.addr`, `.dtype` (`.type == ida_ua.o_void` past the last) |
| `ida_ua.print_insn_mnem(ea)`, `ida_ua.print_operand(ea, n)` | text |
| `ida_ua.decode_prev_insn(out, ea)` | decode the instruction before `ea` into `out` (an `insn_t`); returns its address |
| `ida_idp.is_call_insn(insn)`, `ida_idp.is_ret_insn(insn)` | kind of instruction |
| `ida_idp.get_reg_name(reg, width)` | register name (`width` in bytes) |

Operand types: `ida_ua.o_void` 0, `o_reg` 1, `o_mem` 2, `o_phrase` 3, `o_displ` 4, `o_imm` 5, `o_far` 6, `o_near` 7.

### ida_xref: cross-reference kinds

Code: `ida_xref.fl_CF` call far, `fl_CN` call near, `fl_JF` / `fl_JN` jumps, `fl_F` ordinary flow. Data: `ida_xref.dr_O`
offset, `dr_W` write, `dr_R` read. `ida_xref.add_cref(frm, to, type)`, `ida_xref.add_dref(frm, to, type)` add one.

### ida_hexrays: the decompiler

| Call | Gives |
|---|---|
| `ida_hexrays.init_hexrays_plugin()` | `True` when a decompiler for this processor is available |
| `ida_hexrays.decompile(ea, hf=None, flags=0)` | a `cfunc_t`; raises `ida_hexrays.DecompilationFailure` |
| `str(cfunc)` | the pseudocode as text |
| `cfunc.get_pseudocode()` | lines: `ida_lines.tag_remove(line.line)` gives their text |
| `cfunc.entry_ea`, `cfunc.body`, `cfunc.get_lvars()` | entry, the ctree, the local variables (`.name`, `.type()`) |
| `ida_hexrays.ctree_visitor_t(ida_hexrays.CV_FAST)` | subclass it, override `visit_expr(self, e)` / `visit_insn(self, i)`, return 0 |
| `visitor.apply_to(cfunc.body, None)` | walk the tree |
| `e.op`, `e.x`, `e.a`, `e.obj_ea`, `e.ea`, `e.numval()` | an expression: kind, operand, call arguments, object, address, number |
| `ida_hexrays.rename_lvar(func_ea, oldname, newname)` | rename a local (prefer `rename_variable`) |
| `ida_hexrays.mark_cfunc_dirty(ea)` | decompile again next time |

Expression kinds: `ida_hexrays.cot_call`, `cot_obj`, `cot_num`, `cot_str`, `cot_var`, `cot_asg` ... statement kinds:
`ida_hexrays.cit_if`, `cit_while`, `cit_for`, `cit_return` ... `ida_hexrays.get_ctype_name(op)` names one.

### ida_typeinf: types, structures, enums

| Call | Gives |
|---|---|
| `tif = ida_typeinf.tinfo_t()` | an empty type |
| `ida_typeinf.parse_decl(tif, None, decl, ida_typeinf.PT_SIL)` | parse one C declaration into `tif` (returns its name, or `None`) |
| `ida_typeinf.idc_parse_types(input, flags)` | add every declaration in `input` to the database; returns the error count |
| `ida_typeinf.tinfo_t(name="cfg_t")` | a named type of the database (`tif.dstr()` is empty when it does not exist) |
| `ida_typeinf.apply_tinfo(ea, tif, ida_typeinf.TINFO_DEFINITE)` | apply a type at `ea` |
| `ida_typeinf.apply_cdecl(til, ea, decl, flags=0)` | parse and apply (`til`: `ida_typeinf.get_idati()`) |
| `ida_typeinf.print_type(ea, prtype_flags)` | the type at `ea` as C (`ida_typeinf.PRTYPE_1LINE`) |
| `tif.dstr()`, `tif.get_size()`, `tif.is_struct()` | describe a type |
| `tif.get_udt_details(udt)` | members into `udt = ida_typeinf.udt_type_data_t()`: each `.name`, `.offset` (bits), `.type` |

### ida_segment, ida_nalt, ida_entry, ida_ida: the binary

| Call | Gives |
|---|---|
| `ida_segment.getseg(ea)` | the `segment_t`: `.start_ea`, `.end_ea`, `.perm` (`ida_segment.SEGPERM_EXEC` ...), `.bitness` |
| `ida_segment.get_segm_name(s)`, `ida_segment.get_segm_class(s)` | its name, class ("CODE", "DATA") |
| `ida_segment.get_segm_by_name(name)`, `ida_segment.get_segm_qty()`, `ida_segment.getnseg(n)` | lookups |
| `ida_nalt.get_import_module_qty()`, `ida_nalt.get_import_module_name(mod_index)` | import modules |
| `ida_nalt.enum_import_names(mod_index, callback)` | `callback(ea, name, ordinal)` per import, return `True` to go on |
| `ida_nalt.get_imagebase()`, `ida_nalt.get_input_file_path()`, `ida_nalt.retrieve_input_file_sha256()` | the input |
| `ida_entry.get_entry_qty()`, `ida_entry.get_entry_ordinal(idx)`, `ida_entry.get_entry(ord)`, `ida_entry.get_entry_name(ord)` | entry points |
| `ida_ida.inf_get_procname()`, `ida_ida.inf_is_64bit()`, `ida_ida.inf_is_be()`, `ida_ida.inf_get_min_ea()`, `ida_ida.inf_get_max_ea()` | processor and layout |

### ida_gdl, ida_lines, ida_strlist, ida_name, ida_kernwin, ida_auto

| Call | Gives |
|---|---|
| `ida_gdl.FlowChart(f=pfn)` | basic blocks of a function: `.start_ea`, `.end_ea`, `.id`, `.succs()`, `.preds()` |
| `ida_lines.generate_disasm_line(ea, flags=0)`, `ida_lines.tag_remove(nonnul_instr)` | a disassembly line, without colour tags |
| `ida_strlist.build_strlist()`, `ida_strlist.get_strlist_qty()`, `ida_strlist.get_strlist_item(si, n)` | the string list (`si = ida_strlist.string_info_t()`) |
| `ida_name.get_name(ea)`, `ida_name.set_name(ea, name, flags=0)`, `ida_name.get_name_ea(_from, name)` | names (`ida_name.SN_NOWARN`: no dialog) |
| `ida_name.demangle_name(name, disable_mask)` | demangled, or `None` |
| `ida_kernwin.get_screen_ea()`, `ida_kernwin.jumpto(ea)` | the cursor (prefer `jump_to`) |
| `ida_auto.auto_wait()` | wait for auto-analysis after creating code or functions |

## Recipes

### Functions: scan, filter, rank

```python
import collections

def functions(skip_lib=True):
    """(ea, name, size) of each function, library and thunk functions left out."""
    for ea in idautils.Functions():
        f = ida_funcs.get_func(ea)
        if f is None:
            continue
        if skip_lib and f.flags & (ida_funcs.FUNC_LIB | ida_funcs.FUNC_THUNK):
            continue
        yield ea, ida_funcs.get_func_name(ea), f.size()

funcs = list(functions())
print(f"{len(funcs)} functions, {sum(1 for _, n, _ in funcs if n.startswith('sub_'))} unnamed")
for ea, name, size in sorted(funcs, key=lambda t: -t[2])[:10]:
    print(f"  {ea:#x} {size:6d} bytes  {name}")
```

### Bulk cross-references

```python
def callers(target):
    """Addresses of the functions that call `target` (by address or name)."""
    ea = target if isinstance(target, int) else idc.get_name_ea_simple(target)
    if ea == idc.BADADDR:
        return []
    out = set()
    for x in idautils.XrefsTo(ea, ida_xref.XREF_ALL):
        f = ida_funcs.get_func(x.frm)
        if x.iscode and f is not None:
            out.add(f.start_ea)
    return sorted(out)

def callees(func_ea):
    """(call site, target) of every direct call in the function."""
    out = []
    for ea in idautils.FuncItems(func_ea):
        if idc.print_insn_mnem(ea).startswith("call"):
            for to in idautils.CodeRefsFrom(ea, False):
                out.append((ea, to))
    return out

counts = collections.Counter()
for f_ea in idautils.Functions():
    for _, to in callees(f_ea):
        counts[to] += 1
for to, n in counts.most_common(10):
    print(f"{n:5d}  {idc.get_name(to) or hex(to)}")
```

### Decompile and walk the pseudocode

```python
def pseudocode(ea):
    """The function's pseudocode as text, or the reason it failed."""
    if not ida_hexrays.init_hexrays_plugin():
        return "no decompiler for this processor"
    try:
        return str(ida_hexrays.decompile(ea))
    except ida_hexrays.DecompilationFailure as e:
        return f"decompilation failed: {e}"

class CallCollector(ida_hexrays.ctree_visitor_t):
    """Calls in a function: (address, callee name, argument count)."""
    def __init__(self):
        super().__init__(ida_hexrays.CV_FAST)
        self.calls = []

    def visit_expr(self, e):
        if e.op == ida_hexrays.cot_call:
            callee = idc.get_name(e.x.obj_ea) if e.x.op == ida_hexrays.cot_obj else "(indirect)"
            self.calls.append((e.ea, callee, len(e.a)))
        return 0

first = next(iter(idautils.Functions()), None)
if first is not None and ida_hexrays.init_hexrays_plugin():
    try:
        cfunc = ida_hexrays.decompile(first)
        v = CallCollector()
        v.apply_to(cfunc.body, None)
        print(f"{ida_funcs.get_func_name(first)}: {len(v.calls)} calls")
        for ea, name, argc in v.calls[:10]:
            print(f"  {ea:#x} {name}({argc} args)")
        for lv in cfunc.get_lvars():
            print(f"  var {lv.name}: {lv.type().dstr()}")
    except ida_hexrays.DecompilationFailure as e:
        print(f"decompilation failed: {e}")
```

### Instructions and operands

```python
def scan_instructions(func_ea, wanted=("xor",)):
    """Instructions with one of the `wanted` mnemonics, their operands decoded."""
    insn = ida_ua.insn_t()
    out = []
    for ea in idautils.FuncItems(func_ea):
        if ida_ua.decode_insn(insn, ea) == 0:
            continue
        mnem = insn.get_canon_mnem()
        if mnem not in wanted:
            continue
        ops = []
        for op in insn.ops:
            if op.type == ida_ua.o_void:
                break
            if op.type == ida_ua.o_imm:
                ops.append(f"imm {op.value:#x}")
            elif op.type == ida_ua.o_reg:
                ops.append(ida_idp.get_reg_name(op.reg, ida_ua.get_dtype_size(op.dtype)))
            elif op.type in (ida_ua.o_mem, ida_ua.o_near, ida_ua.o_far):
                ops.append(f"addr {op.addr:#x}")
            else:
                ops.append(idc.print_operand(ea, len(ops)))
        out.append((ea, mnem, ops))
    return out

# xor of a register with an immediate: a common string or key decoder
for f_ea in list(idautils.Functions())[:300]:
    for ea, mnem, ops in scan_instructions(f_ea):
        if any(o.startswith("imm") for o in ops):
            print(f"{ea:#x} {mnem} {', '.join(ops)}")
            break
```

### Byte patterns

```python
def find_all(pattern, limit=50):
    """Every match of a hex pattern ("48 8B ?? ??"), in the whole database."""
    out = []
    ea = ida_ida.inf_get_min_ea()
    end = ida_ida.inf_get_max_ea()
    while len(out) < limit:
        ea = ida_bytes.find_bytes(pattern, ea, range_end=end)
        if ea == idc.BADADDR:
            break
        out.append(ea)
        ea += 1
    return out

for ea in find_all("55 48 89 E5", limit=5):  # push rbp; mov rbp, rsp
    print(f"{ea:#x} in {idc.get_func_name(ea) or '(no function)'}")
```

### Strings and data

```python
strings = idautils.Strings()  # IDA's string list
found = []
for s in strings:
    text = str(s)
    if any(k in text.lower() for k in ("http", "password", "key")):
        refs = [x.frm for x in idautils.XrefsTo(s.ea)]
        found.append((s.ea, text[:80], refs))
print(f"{len(found)} interesting strings of {sum(1 for _ in strings)}")
for ea, text, refs in found[:20]:
    users = sorted({idc.get_func_name(r) for r in refs if idc.get_func_name(r)})
    print(f"  {ea:#x} {text!r} used by {users[:3]}")

# a value table: dwords from an address, read without defining anything
def read_dwords(ea, count):
    raw = ida_bytes.get_bytes(ea, 4 * count)
    if raw is None:
        return []
    order = "big" if ida_ida.inf_is_be() else "little"
    return [int.from_bytes(raw[i:i + 4], order) for i in range(0, len(raw), 4)]
```

### Imports, exports, segments

```python
imports = {}
for i in range(ida_nalt.get_import_module_qty()):
    module = ida_nalt.get_import_module_name(i) or f"module{i}"
    names = []
    def add(ea, name, ordinal, names=names):
        names.append(name or f"#{ordinal}")
        return True
    ida_nalt.enum_import_names(i, add)
    imports[module] = names
for module, names in imports.items():
    print(f"{module}: {len(names)} imports, e.g. {names[:5]}")

for index, ordinal, ea, name in list(idautils.Entries())[:10]:
    print(f"export {name} at {ea:#x}")

for seg_ea in idautils.Segments():
    s = ida_segment.getseg(seg_ea)
    x = "x" if s.perm & ida_segment.SEGPERM_EXEC else "-"
    print(f"{ida_segment.get_segm_name(s):12} {s.start_ea:#x}-{s.end_ea:#x} {x}")
```

### Basic blocks

```python
f = ida_funcs.get_func(next(iter(idautils.Functions())))
blocks = list(ida_gdl.FlowChart(f=f))
edges = sum(len(list(b.succs())) for b in blocks)
print(f"{ida_funcs.get_func_name(f.start_ea)}: {len(blocks)} blocks, {edges} edges")
for b in blocks[:5]:
    print(f"  block {b.id} {b.start_ea:#x}-{b.end_ea:#x} -> {[s.id for s in b.succs()]}")
```

### Types and structures (IDA 9)

```python
# a structure into the database, then its layout
errors = ida_typeinf.idc_parse_types("struct rk_config_t { unsigned int magic; char key[16]; void *next; };", 0)
tif = ida_typeinf.tinfo_t(name="rk_config_t")
if errors == 0 and tif.is_struct():
    udt = ida_typeinf.udt_type_data_t()
    tif.get_udt_details(udt)
    print(f"{tif.dstr()}: {tif.get_size()} bytes")
    for m in udt:
        print(f"  +{m.offset // 8:#x} {m.name}: {m.type.dstr()}")

# a prototype parsed (not applied): check a declaration before set_function_prototype
proto = ida_typeinf.tinfo_t()
if ida_typeinf.parse_decl(proto, None, "int __cdecl decrypt(unsigned char *buf, int len);", ida_typeinf.PT_SIL) is not None:
    print(proto.dstr())
```

### Patching (when the user asked for it)

```python
def patch(ea, data):
    """Patch `data` at `ea` and return the original bytes (ida_bytes.revert_byte undoes each byte)."""
    before = ida_bytes.get_bytes(ea, len(data))
    ida_bytes.patch_bytes(ea, data)
    return before

def unpatch(ea, size):
    for i in range(size):
        ida_bytes.revert_byte(ea + i)
```
