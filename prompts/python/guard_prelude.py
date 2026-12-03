# Rikugan script guard, run once in the host's Python interpreter.
#
# Defines __rk_exec(src, ns) -> str, a JSON object {"output": str, "error": str | None}:
# - the code is rejected by the AST checks: output is "" and error the violation ("Blocked — ...");
# - otherwise error is None and output is what the script printed: "stdout:\n..." and/or
#   "stderr:\n..." joined by "\n", or "(no output)"; an exception is written to stderr as "Type: msg", followed by
#   "  at line N: <that line>" for the line of the script it came from.
#
# Imports work as usual, except of the blocked modules (refused when the code is checked, and again when it runs, so
# a module name built at run time is refused too). This is a guard against the obvious ways to start processes, not
# a sandbox: the user approves every script before it runs.
#
# Every name defined here starts with __rk_ (no module docstring either): this runs in the host's shared namespace.

import ast as __rk_ast
import builtins as __rk_builtins
import contextlib as __rk_contextlib
import io as __rk_io
import json as __rk_json
import traceback as __rk_traceback

# Modules that must never be imported (by an import statement or at run time).
__rk_BLOCKED_MODULES = frozenset({"subprocess", "shlex", "pty", "commands"})

# Built-in calls that must never appear.
__rk_BLOCKED_CALLS = frozenset({"exec", "eval", "compile", "__import__"})

# os functions that start processes: never called (os.system(...)) or imported (from os import system).
__rk_BLOCKED_OS = frozenset({"system", "popen"})


def __rk_blocked_os(name):
    return name in __rk_BLOCKED_OS or name.startswith("exec") or name.startswith("spawn")


# Builtins removed from the execution namespace to prevent reflective bypasses (eval("os.system")); __import__ is
# replaced by __rk_guarded_import.
__rk_REMOVED_BUILTINS = frozenset({"exec", "eval", "compile", "breakpoint", "exit", "quit"})

# The file name the script runs under: its frames in a traceback.
__rk_SCRIPT = "<execute_python>"


def __rk_guarded_import(name, globals=None, locals=None, fromlist=(), level=0):
    """__import__ that refuses the blocked modules and the process-starting os functions."""
    root = name.split(".")[0]
    if level == 0 and root in __rk_BLOCKED_MODULES:
        raise ImportError(f"Blocked — import of disallowed module '{name}'")
    if level == 0 and root == "os" and fromlist:
        for item in fromlist:
            if isinstance(item, str) and __rk_blocked_os(item):
                raise ImportError(f"Blocked — import of disallowed 'os.{item}'")
    return __rk_builtins.__import__(name, globals, locals, fromlist, level)


def __rk_safe_builtins():
    """A restricted __builtins__ dict: dangerous names removed, imports through __rk_guarded_import."""
    safe = {k: v for k, v in vars(__rk_builtins).items() if k not in __rk_REMOVED_BUILTINS}
    safe["__import__"] = __rk_guarded_import
    return safe


def __rk_check_ast(code):
    """The violation message for blocked constructs in `code`, or None when it is safe."""
    try:
        tree = __rk_ast.parse(code)
    except SyntaxError:
        return "Blocked — code contains a syntax error and cannot be validated"

    for node in __rk_ast.walk(tree):
        # import subprocess / from subprocess import ...
        if isinstance(node, __rk_ast.Import):
            for alias in node.names:
                root = alias.name.split(".")[0]
                if root in __rk_BLOCKED_MODULES:
                    return f"Blocked — import of disallowed module '{alias.name}'"

        elif isinstance(node, __rk_ast.ImportFrom):
            if node.module and node.level == 0:
                root = node.module.split(".")[0]
                if root in __rk_BLOCKED_MODULES:
                    return f"Blocked — import from disallowed module '{node.module}'"
                if root == "os":
                    for alias in node.names:
                        if alias.name == "*" or __rk_blocked_os(alias.name):
                            return f"Blocked — import of disallowed 'os.{alias.name}'"

        # exec(), eval(), compile(), __import__()
        elif isinstance(node, __rk_ast.Call):
            func = node.func
            if isinstance(func, __rk_ast.Name) and func.id in __rk_BLOCKED_CALLS:
                return f"Blocked — call to disallowed built-in '{func.id}()'"

            # os.system(), os.popen(), os.exec*(), os.spawn*()
            if isinstance(func, __rk_ast.Attribute) and isinstance(func.value, __rk_ast.Name):
                if func.value.id == "os" and __rk_blocked_os(func.attr):
                    return f"Blocked — call to disallowed 'os.{func.attr}()'"

        # subscript access to __builtins__ (e.g. __builtins__['__import__'])
        elif isinstance(node, __rk_ast.Subscript):
            if isinstance(node.value, __rk_ast.Name) and node.value.id == "__builtins__":
                return "Blocked — direct subscript access to __builtins__"

    return None


def __rk_error_text(e, src):
    """'Type: msg', then the line of the script the exception came from (its innermost frame in the script)."""
    text = f"{type(e).__name__}: {e}\n"
    frames = [f for f in __rk_traceback.extract_tb(e.__traceback__) if f.filename == __rk_SCRIPT]
    if frames:
        n = frames[-1].lineno
        lines = src.splitlines()
        if n and 0 < n <= len(lines):
            text += f"  at line {n}: {lines[n - 1].strip()}\n"
    return text


def __rk_exec(src, ns):
    """Check `src`, run it in `ns` with restricted builtins, return the JSON result described above."""
    violation = __rk_check_ast(src)
    if violation:
        return __rk_json.dumps({"output": "", "error": violation})

    # restrict __builtins__ even when the namespace was handed full access
    ns_builtins = ns.get("__builtins__")
    if ns_builtins is None or ns_builtins is __rk_builtins or ns_builtins is vars(__rk_builtins):
        ns["__builtins__"] = __rk_safe_builtins()
    elif isinstance(ns_builtins, dict):
        for name in __rk_REMOVED_BUILTINS:
            ns_builtins.pop(name, None)
        ns_builtins["__import__"] = __rk_guarded_import

    stdout_buf = __rk_io.StringIO()
    stderr_buf = __rk_io.StringIO()
    with __rk_contextlib.redirect_stdout(stdout_buf), __rk_contextlib.redirect_stderr(stderr_buf):
        try:
            exec(compile(src, __rk_SCRIPT, "exec"), ns)
        except Exception as e:
            stderr_buf.write(__rk_error_text(e, src))

    stdout = stdout_buf.getvalue()
    stderr = stderr_buf.getvalue()
    parts = []
    if stdout:
        parts.append(f"stdout:\n{stdout}")
    if stderr:
        parts.append(f"stderr:\n{stderr}")
    if not parts:
        parts.append("(no output)")
    return __rk_json.dumps({"output": "\n".join(parts), "error": None})
