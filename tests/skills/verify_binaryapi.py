"""Checks skills/binaryapi/SKILL.md against the installed Binary Ninja: no name it mentions is made up.

1. every `bv.name`, `func.name` and `Class.name` (Type, Symbol, SymbolType, the IL operations, BinaryReader ...) exists;
2. every documented call `bv.method(params)` / `Class.method(params)` names the real parameters, in order;
3. the members the skill's tables name exist on real objects of the view (a string's .start, a block's
   .outgoing_edges ...): MEMBERS below mirrors those tables;
4. every python block runs through Rikugan's guard (prompts/python/guard_prelude.py) in the namespace execute_python
   has (`from binaryninja import *`, bv, current_address), one after another as a chat would send them.

    PYTHONPATH=<Binary Ninja>/python python3 tests/skills/verify_binaryapi.py <binary>

A small binary analyses in seconds (/usr/bin/sed). Exit 0 when every check passes; each failure is printed.
"""
import inspect
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SKILL = ROOT / "skills" / "binaryapi" / "SKILL.md"
CLASSES = ("Type", "StructureBuilder", "Symbol", "SymbolType", "HighLevelILOperation", "MediumLevelILOperation",
           "LowLevelILOperation", "BinaryReader", "FindFlag", "SegmentFlag", "SectionSemantics", "Endianness")
ROOTS = ("bv", "func") + CLASSES
REF = re.compile(rf"(?<![\w.])(?:{'|'.join(ROOTS)})(?:\.[A-Za-z_]\w*)+")
CALL = re.compile(rf"`((?:{'|'.join(ROOTS)})(?:\.[A-Za-z_]\w*)+)\(([^`]*)\)`")

# what the tables say each kind of object has, and how to get one from the view
MEMBERS = {
    "StringReference": (lambda bv, f: bv.strings[0], ("start", "length", "value", "type")),
    "ReferenceSource": (lambda bv, f: next(r for s in bv.strings for r in bv.get_code_refs(s.start)),
                        ("function", "address", "arch")),
    "Symbol": (lambda bv, f: f.symbol, ("name", "type", "address")),
    "BasicBlock": (lambda bv, f: f.basic_blocks[0], ("start", "end", "outgoing_edges", "incoming_edges")),
    "BasicBlockEdge": (lambda bv, f: next(e for b in f.basic_blocks for e in b.outgoing_edges), ("target",)),
    "Segment": (lambda bv, f: bv.segments[0], ("start", "end", "executable", "readable", "writable")),
    "Section": (lambda bv, f: next(iter(bv.sections.values())), ("name", "start", "end", "semantics")),
    "DataVariable": (lambda bv, f: next(iter(bv.data_vars.values())), ("address", "type", "value", "name")),
    "Variable": (lambda bv, f: f.vars[0], ("name", "type")),
    "HighLevelILInstruction": (lambda bv, f: next(iter(f.hlil.instructions)), ("operation", "address", "operands", "traverse")),
    "HighLevelILCall": (lambda bv, f: next(e for i in f.hlil.instructions for e in i.traverse(
        lambda x: x if x.operation == bv_ops().HLIL_CALL else None)), ("dest", "params")),
    "MediumLevelILFunction": (lambda bv, f: f.mlil.ssa_form, ("get_ssa_var_definition",)),
    "ConstantReference": (lambda bv, f: next(c for _, a in f.instructions for c in f.get_constants_referenced_by(a)), ("value",)),
    "BinaryReader": (lambda bv, f: bv.reader(bv.start), ("read8", "read16", "read32", "read64", "seek", "offset")),
    "StructureType": (lambda bv, f: bv.parse_type_string("struct s { int a; }")[0], ("members", "width")),
    "StructureMember": (lambda bv, f: bv.parse_type_string("struct s { int a; }")[0].members[0], ("offset", "name", "type")),
}


def bv_ops():
    import binaryninja
    return binaryninja.HighLevelILOperation


def resolve(dotted, ctx):
    parts = dotted.split(".")
    obj = ctx[parts[0]]
    for p in parts[1:]:
        obj = getattr(obj, p)
    return obj


def check_names(text, ctx, failures):
    seen = sorted(set(m.group(0) for m in REF.finditer(text)))
    for name in seen:
        try:
            resolve(name, ctx)
        except Exception as e:
            failures.append(f"name {name}: {type(e).__name__}: {e}")
    return len(seen)


def check_signatures(text, ctx, failures):
    checked = 0
    for m in CALL.finditer(text):
        name, params = m.group(1), m.group(2).strip()
        try:
            obj = resolve(name, ctx)
            real = inspect.signature(obj)
        except Exception:
            continue  # names are checked above
        documented = [p.split("=")[0].strip() for p in params.split(",") if p.strip()] if params else []
        if not all(re.fullmatch(r"[a-z_]\w*", p) for p in documented):
            continue  # a call with values shows a use, not the parameters
        real_params = [p for p in real.parameters.values() if p.name != "self"]
        if any(p.kind in (p.VAR_POSITIONAL, p.VAR_KEYWORD) for p in real_params):
            continue
        real_names = [p.name for p in real_params]
        if documented != real_names[: len(documented)]:
            failures.append(f"signature {name}({params}): real {name}{real}")
        required = [p.name for p in real_params if p.default is p.empty]
        if len(documented) < len(required):
            failures.append(f"signature {name}({params}) leaves out required parameters: real {name}{real}")
        checked += 1
    return checked


def check_members(bv, func, failures):
    for kind, (sample, members) in MEMBERS.items():
        try:
            obj = sample(bv, func)
        except Exception as e:
            failures.append(f"members of {kind}: no sample object ({type(e).__name__}: {e})")
            continue
        for m in members:
            if not hasattr(obj, m):
                failures.append(f"member {kind}.{m} does not exist ({type(obj).__name__})")
    return sum(len(m) for _, m in MEMBERS.values())


def run_blocks(text, bv, failures):
    guard = {}
    exec((ROOT / "prompts" / "python" / "guard_prelude.py").read_text(), guard)
    # the namespace BnPython.cpp's bootstrap builds
    import binaryninja
    ns = {}
    exec("from binaryninja import *", ns)
    ns.pop("__builtins__", None)
    ns.update({"binaryninja": binaryninja, "bv": bv, "current_address": bv.entry_point})
    blocks = re.findall(r"```python\n(.*?)```", text, re.S)
    for i, code in enumerate(blocks, 1):
        r = json.loads(guard["__rk_exec"](code, ns))
        out = r["output"]
        if r["error"] or out.startswith("stderr:\n") or "\n\nstderr:\n" in out:  # the guard's stderr section
            failures.append(f"block {i} failed: {r['error'] or out}\n--- code ---\n{code}")
        else:
            print(f"--- block {i} ---\n{out[:1200]}")
    return len(blocks)


def main():
    import binaryninja

    if len(sys.argv) != 2:
        sys.exit(__doc__)
    bv = binaryninja.load(sys.argv[1])
    if bv is None:
        sys.exit(f"cannot open {sys.argv[1]}")
    func = max(bv.functions, key=lambda f: len(f.callees))  # one with calls, blocks and variables
    ctx = {"bv": bv, "func": func}
    ctx.update({c: getattr(binaryninja, c) for c in CLASSES})
    text = SKILL.read_text()
    failures = []
    names = check_names(text, ctx, failures)
    sigs = check_signatures(text, ctx, failures)
    members = check_members(bv, func, failures)
    blocks = run_blocks(text, bv, failures)
    bv.file.close()
    print(f"\n{names} names, {sigs} signatures, {members} members, {blocks} code blocks checked; {len(failures)} failures")
    for f in failures:
        print("FAIL", f)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
