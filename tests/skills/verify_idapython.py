"""Checks skills/idapython/SKILL.md against a real IDA through idalib: no name it mentions is made up.

1. every `module.name` (idc, idaapi, idautils, ida_*) exists, nested attributes included (ida_funcs.func_t.start_ea);
2. every documented call `module.func(params)` names the real parameters, in order (defaults may be left out);
3. every python block runs through Rikugan's guard (prompts/python/guard_prelude.py) in the namespace execute_python
   has (the modules IdaHost.cpp preloads), one after another as a chat would send them, without an error.

    IDAUSR=<dir with ida-config.json and ida.reg> PYTHONPATH=<IDA>/idalib/python \
        python3 tests/skills/verify_idapython.py <binary or idb>

Exit 0 when every check passes; each failure is printed.
"""
import importlib
import inspect
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SKILL = ROOT / "skills" / "idapython" / "SKILL.md"
MODULE = r"(?:idc|idaapi|idautils|ida_[a-z]+)"
REF = re.compile(rf"(?<![\w.]){MODULE}(?:\.[A-Za-z_]\w*)+")
CALL = re.compile(rf"`((?:{MODULE})(?:\.[A-Za-z_]\w*)+)\(([^`]*)\)`")


def resolve(dotted):
    parts = dotted.split(".")
    obj = importlib.import_module(parts[0])
    for p in parts[1:]:
        obj = getattr(obj, p)
    return obj


def check_names(text, failures):
    seen = set()
    for m in REF.finditer(text):
        name = m.group(0)
        if name in seen:
            continue
        seen.add(name)
        try:
            resolve(name)
        except Exception as e:  # ModuleNotFoundError, AttributeError
            failures.append(f"name {name}: {type(e).__name__}: {e}")
    return len(seen)


def check_signatures(text, failures):
    checked = 0
    for m in CALL.finditer(text):
        name, params = m.group(1), m.group(2).strip()
        try:
            obj = resolve(name)
            real = inspect.signature(obj)
        except (ValueError, TypeError, AttributeError, ModuleNotFoundError):
            continue  # names are checked above; some SWIG wrappers have no signature
        real_params = [p for p in real.parameters.values() if p.name != "self"]
        if any(p.kind in (p.VAR_POSITIONAL, p.VAR_KEYWORD) for p in real_params):
            continue
        documented = [p.split("=")[0].strip() for p in params.split(",") if p.strip()] if params else []
        if not all(re.fullmatch(r"[a-z_]\w*", p) for p in documented):
            continue  # a call with values: `tag_remove(line.line)` shows a use, not the parameters
        real_names = [p.name for p in real_params]
        if documented != real_names[: len(documented)]:
            failures.append(f"signature {name}({params}): real {name}{real}")
        required = [p.name for p in real_params if p.default is p.empty]
        if len(documented) < len(required):
            failures.append(f"signature {name}({params}) leaves out required parameters: real {name}{real}")
        checked += 1
    return checked


def namespace_modules():
    src = (ROOT / "src" / "ida" / "host" / "IdaHost.cpp").read_text()
    block = src[src.index("kNamespaceSetup[]"):]
    block = block[block.index("for __rk_m in (") + len("for __rk_m in ("):block.index("):")]
    return re.findall(r'"(\w+)"', block)


def run_blocks(text, failures):
    guard = {}
    exec((ROOT / "prompts" / "python" / "guard_prelude.py").read_text(), guard)
    ns = {}
    for m in namespace_modules():
        try:
            ns[m] = importlib.import_module(m)
        except ImportError:
            pass
    blocks = re.findall(r"```python\n(.*?)```", text, re.S)
    for i, code in enumerate(blocks, 1):
        r = json.loads(guard["__rk_exec"](code, ns))
        out = r["output"]
        if r["error"] or out.startswith("stderr:\n") or "\n\nstderr:\n" in out:  # the guard's stderr section
            failures.append(f"block {i} failed: {r['error'] or out}\n--- code ---\n{code}")
        else:
            print(f"--- block {i} ---\n{out[:1200]}")
    return len(blocks)

# What the tables say each kind of object has, and how to get one from the database (the members mirror the skill).
def _members():
    import ida_funcs, ida_gdl, ida_hexrays, ida_segment, ida_typeinf, ida_ua, idautils

    def first_func():
        return ida_funcs.get_func(next(iter(idautils.Functions())))

    def insn():
        i = ida_ua.insn_t()
        ida_ua.decode_insn(i, first_func().start_ea)
        return i

    def cfunc():
        for ea in idautils.Functions():
            try:
                return ida_hexrays.decompile(ea)
            except ida_hexrays.DecompilationFailure:
                continue

    def call_expr():
        class Find(ida_hexrays.ctree_visitor_t):
            def __init__(self):
                super().__init__(ida_hexrays.CV_FAST)
                self.found = None

            def visit_expr(self, e):
                if e.op == ida_hexrays.cot_call and self.found is None:
                    self.found = e
                return 0
        for ea in list(idautils.Functions())[:200]:
            try:
                f = Find()
                f.apply_to(ida_hexrays.decompile(ea).body, None)
                if f.found is not None:
                    return f.found
            except ida_hexrays.DecompilationFailure:
                continue

    def udm():
        ida_typeinf.idc_parse_types("struct rk_verify_t { int a; };", 0)
        udt = ida_typeinf.udt_type_data_t()
        ida_typeinf.tinfo_t(name="rk_verify_t").get_udt_details(udt)
        return udt[0]

    return {
        "xref": (lambda: next(x for f in idautils.Functions() for x in idautils.XrefsTo(f)), ("frm", "to", "type", "iscode")),
        "Strings item": (lambda: next(iter(idautils.Strings())), ("ea", "length", "strtype")),
        "func_t": (first_func, ("start_ea", "end_ea", "flags", "size")),
        "insn_t": (insn, ("itype", "size", "ea", "ops", "get_canon_mnem")),
        "op_t": (lambda: insn().ops[0], ("type", "reg", "value", "addr", "dtype")),
        "segment_t": (lambda: ida_segment.getseg(first_func().start_ea), ("start_ea", "end_ea", "perm", "bitness")),
        "cfunc_t": (cfunc, ("entry_ea", "body", "get_lvars", "get_pseudocode")),
        "lvar_t": (lambda: cfunc().get_lvars()[0], ("name", "type")),
        "pseudocode line": (lambda: cfunc().get_pseudocode()[0], ("line",)),
        "cexpr_t (call)": (call_expr, ("op", "x", "a", "obj_ea", "ea", "numval")),
        "BasicBlock": (lambda: next(iter(ida_gdl.FlowChart(f=first_func()))), ("start_ea", "end_ea", "id", "succs", "preds")),
        "udm_t": (udm, ("name", "offset", "type")),
    }


def check_members(failures):
    count = 0
    for kind, (sample, members) in _members().items():
        try:
            obj = sample()
        except Exception as e:
            failures.append(f"members of {kind}: no sample object ({type(e).__name__}: {e})")
            continue
        if obj is None:
            failures.append(f"members of {kind}: no sample object in this database")
            continue
        for m in members:
            count += 1
            if not hasattr(obj, m):
                failures.append(f"member {kind}.{m} does not exist ({type(obj).__name__})")
    return count



def main():
    import idapro  # noqa: F401  (idalib)

    if len(sys.argv) != 2:
        sys.exit(__doc__)
    if idapro.open_database(sys.argv[1], True) != 0:
        sys.exit(f"cannot open {sys.argv[1]}")
    text = SKILL.read_text()
    failures = []
    names = check_names(text, failures)
    sigs = check_signatures(text, failures)
    members = check_members(failures)
    blocks = run_blocks(text, failures)
    idapro.close_database(False)
    print(f"\n{names} names, {sigs} signatures, {members} members, {blocks} code blocks checked; {len(failures)} failures")
    for f in failures:
        print("FAIL", f)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
