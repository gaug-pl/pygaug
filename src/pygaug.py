"""pygaug — Python bindings for the Gaug language runtime.

Thin wrapper over the ``pygaug._gaug`` C extension, which embeds the Gaug
interpreter (``gauglanguage.h`` C API) directly. Scripts run in-process;
values convert between Python and Gaug automatically.

Quick start::

    import pygaug

    pygaug.run('func add(a, b) -> ( return a + b; );')
    print(pygaug.call_function("add", 2, 3))   # 5

Threading: ``run``/``call_function`` release the Python GIL while Gaug
executes, but the extension serializes all interpreter access internally.
Call ``cancel()`` from any thread to interrupt a running script.
"""

import _gaug

__all__ = [
    "init", "run", "run_no_raise", "last_error", "cancel", "cancelled",
    "exit_code", "shutdown", "call_function", "call_function_value",
    "set_global", "get_global", "get_global_value", "value",
    "GaugValue", "list_functions", "exports", "exports_value",
    "list_types", "types", "GaugType", "pragma",
    "api_version", "set_vm_enabled", "set_debug",
    "set_filename", "set_args",
    "register", "unregister_function", "host_functions",
]

# GAUG_* status codes from gauglanguage.h
GAUG_OK = 0
GAUG_PARSE_ERROR = 1
GAUG_RUNTIME_ERROR = 2


def init() -> None:
    """Initialize the Gaug interpreter (idempotent; also lazy)."""
    _gaug.init()


def run(source: str) -> int:
    """Execute Gaug source. Returns 0 on success.

    Raises SyntaxError on parse errors and RuntimeError on runtime
    errors (the Gaug diagnostic is the exception message). Use
    run_no_raise() for raw status codes, or last_error() after catching.
    """
    init()
    rc = _gaug.run(source)
    if rc == GAUG_OK:
        return rc
    err = _gaug.last_error()
    if rc == GAUG_PARSE_ERROR:
        raise SyntaxError(err or "Gaug parse error")
    raise RuntimeError(err or f"Gaug run failed (rc={rc})")


def run_no_raise(source: str) -> int:
    """Execute Gaug source without raising.

    Returns 0 ok / 1 parse error / 2 runtime error; diagnostics go to
    stderr and last_error() holds the message.
    """
    init()
    return _gaug.run(source)


def last_error():
    """-> str | None: message from the most recent failed run/call."""
    return _gaug.last_error()


def cancel() -> None:
    """Interrupt the running script. Safe from any thread."""
    _gaug.cancel()


def cancelled() -> bool:
    """-> bool: whether the most recent run ended via cancel()."""
    return _gaug.cancelled()


def exit_code() -> int:
    """-> int: code passed to runtime.os.exit(), or 0."""
    return _gaug.exit_code()


def shutdown() -> None:
    """Shut the interpreter down; init() revives it."""
    _gaug.shutdown()


def call_function(name: str, *args):
    """Call a Gaug function declared by a previous run().

    Arguments and the return value convert automatically
    (None/bool/int/float/str/bytes/list/tuple/dict).
    Raises RuntimeError on Gaug errors.
    """
    return _gaug.call_function(name, *args)


def call_function_value(name: str, *args) -> "GaugValue":
    """Like call_function but returns the raw GaugValue wrapper — use when
    the result should stay Gaug-native (typed dicts, functions, tasks,
    buffers) or be passed back into Gaug without conversion."""
    init()
    return _gaug.call_function_value(name, *args)


def value(obj) -> "GaugValue":
    """Convert a Python object into a Gaug-native GaugValue without
    converting back. Pass it to set_global/call_function/check_type, or
    call .to_python() on it later."""
    init()
    return _gaug.value(obj)


GaugValue = _gaug.GaugValue


def set_global(name: str, value) -> None:
    """Publish a Python value (or a GaugValue from value()/get_global_value()
    /call_function_value()/exports_value()) as a Gaug global. Dotted names
    create nested dicts."""
    return _gaug.set_global(name, value)


def get_global(name: str):
    """Read a Gaug global back into Python (None if absent)."""
    return _gaug.get_global(name)


def get_global_value(name: str):
    """Like get_global but returns the raw GaugValue wrapper (or None)."""
    init()
    return _gaug.get_global_value(name)


def list_functions():
    """-> list[str]: functions defined by run() sources, in order."""
    return _gaug.list_functions()


def exports():
    """-> dict | None: the 'export'-marked names of the last-run source.

    Gaug's 'export name;' works in scripts as well as modules. The dict
    maps exported names to values (functions appear as their string
    form — call them with call_function(name, ...)). Sources run via
    run() share the "<script>" filename, so exports accumulate across
    runs like globals do; call set_filename() first to give a source
    its own exports namespace."""
    return _gaug.exports()


def exports_value():
    """Like exports() but returns the raw exports dict as a GaugValue."""
    init()
    return _gaug.exports_value()


def list_types():
    """-> list[dict]: {name, kind, strict} for every registered Gaug type.

    Covers the built-in strict types (i8..u64, byte, ubyte, int, uint,
    char and their aliases) plus types declared by run() sources
    ('type new ...') or registered by the host."""
    init()
    return _gaug.list_types()


class GaugType:
    """A Gaug type annotation.

    ``strict`` types correspond to Gaug's '*Name' references (built-in
    range/shape checks and 'with requirement' predicates); plain types
    match the base annotation ('number', 'string', a custom 'type new'
    record, ...).
    """

    __slots__ = ("name", "strict", "kind", "_annotation")

    def __init__(self, name: str, strict: bool = False, kind: str = "base"):
        self.name = name
        self.strict = strict
        self.kind = kind
        self._annotation = ("*" + name) if strict else name

    def __repr__(self) -> str:
        return f"<gaug {'*' if self.strict else ''}{self.name} ({self.kind})>"

    def __eq__(self, other):
        return isinstance(other, GaugType) and self._annotation == other._annotation

    def __hash__(self):
        return hash(self._annotation)

    def check(self, value) -> bool:
        """-> bool: does a Python value satisfy this Gaug type?"""
        init()
        return _gaug.check_type(value, self._annotation)

    def validate(self, value):
        """Return value if it satisfies this type, else raise TypeError."""
        if self.check(value):
            return value
        raise TypeError(f"value does not satisfy gaug type '{self._annotation}'")


class _StrictNamespace:
    """Attribute access to strict types: types.strict.u64, .i32, .byte, ...

    Resolves against the live Gaug type registry, so custom strict types
    declared by run() sources ('type new *Even = ...') are reachable too.
    """

    def _lookup(self, name: str):
        for t in _gaug.list_types():
            if t["name"] == name and t["strict"]:
                return GaugType(t["name"], strict=True, kind=t["kind"])
        return None

    def __getattr__(self, name: str):
        t = self._lookup(name)
        if t is None:
            raise AttributeError(f"no strict gaug type '{name}'")
        return t

    def __dir__(self):
        return sorted(t["name"] for t in _gaug.list_types() if t["strict"])


class _Types:
    """pygaug.types — Gaug type annotations.

    Base types are attributes (types.number, types.super, types.string,
    types.int, types.bool, types.list, types.dict, types.any, types.null,
    types.task, types.buffer, types.handle, types.function). Strict types
    live under types.strict (types.strict.u64, types.strict.i32, ...).
    """

    # 'super' is the top type in Gaug — accepts any value; 'any' is an
    # alias for it, so both names reference the same GaugType object.
    super = GaugType("super")
    any = super
    number = GaugType("number")
    int = GaugType("int")
    string = GaugType("string")
    list = GaugType("list")
    dict = GaugType("dict")
    bool = GaugType("bool")
    null = GaugType("null")
    task = GaugType("task")
    buffer = GaugType("buffer")
    handle = GaugType("handle")
    function = GaugType("function")

    strict = _StrictNamespace()

    def all(self):
        """-> dict[str, GaugType]: every registered type by name."""
        init()
        out = {}
        for t in _gaug.list_types():
            gt = GaugType(t["name"], strict=bool(t["strict"]), kind=t["kind"])
            out[t["name"]] = gt
        return out

    def custom(self):
        """-> dict[str, GaugType]: types declared by run() sources or the
        host (excludes built-in strict types)."""
        return {k: v for k, v in self.all().items() if v.kind != "strict"}

    def get(self, name: str, strict: bool = False):
        """Look up a type by name; strict=True for '*Name' references."""
        if strict:
            return self.strict._lookup(name)
        for t in _gaug.list_types():
            if t["name"] == name and not t["strict"]:
                return GaugType(name, strict=False, kind=t["kind"])
        # Base annotation keywords aren't registry entries.
        base = getattr(type(self), name, None)
        return base if isinstance(base, GaugType) else None


types = _Types()


class _Pragma:
    """pygaug.pragma — get/set Gaug's '!name' source pragmas.

    These control the DEFAULT applied to subsequently run() sources; a
    '!name:' directive on a source's first line overrides it for that
    source only. Known pragmas:

      typechecker — 0/1 (also accepts False/True)
      unused       — 0=off, 1=warn (default), 2=error
                     (also accepts "off"/"warn"/"error")
    """

    _NAMES = {"typechecker", "unused"}

    @staticmethod
    def names():
        """-> list[str]: settable pragma names."""
        init()
        return _gaug.pragma_names()

    @staticmethod
    def get(name: str) -> int:
        """-> int: current default for pragma `name`. Raises KeyError if
        unknown."""
        init()
        return _gaug.pragma_get(name)

    @staticmethod
    def set(name: str, value) -> bool:
        """Set a pragma default. `value` may be an int (typechecker 0/1,
        unused 0/1/2) or a string: "on"/"off"/"true"/"false" for
        typechecker, "off"/"warn"/"error" for unused. Returns True."""
        init()
        if isinstance(value, str):
            v = value.strip().lower()
            if name == "typechecker":
                if v in ("on", "true", "yes", "1"):
                    value = 1
                elif v in ("off", "false", "no", "0"):
                    value = 0
                else:
                    raise ValueError(f"invalid value for pragma '{name}': {value!r}")
            elif name == "unused":
                if v in ("off", "false", "no", "0"):
                    value = 0
                elif v in ("warn", "warning", "on", "true", "yes", "1"):
                    value = 1
                elif v in ("error", "strict", "2"):
                    value = 2
                else:
                    raise ValueError(f"invalid value for pragma '{name}': {value!r}")
            else:
                raise KeyError(f"unknown gaug pragma '{name}'")
        _gaug.pragma_set(name, int(value))
        return True

    # Convenience attributes mirroring the Gaug spellings.
    @property
    def typechecker(self) -> bool:
        return bool(self.get("typechecker"))

    @typechecker.setter
    def typechecker(self, enabled: bool) -> None:
        self.set("typechecker", 1 if enabled else 0)

    @property
    def unused(self) -> str:
        return {0: "off", 1: "warn", 2: "error"}.get(self.get("unused"), "warn")

    @unused.setter
    def unused(self, mode) -> None:
        self.set("unused", mode)


pragma = _Pragma()


def api_version() -> int:
    """-> int: embedded Gaug C API version."""
    return _gaug.api_version()


def set_vm_enabled(enabled: bool) -> None:
    """Use the bytecode VM (default) or the tree-walker."""
    return _gaug.set_vm_enabled(enabled)


def set_debug(enabled: bool) -> None:
    """Trace tokens and execution to stderr."""
    return _gaug.set_debug(enabled)


def set_filename(name: str) -> None:
    """Label shown in Gaug diagnostics."""
    return _gaug.set_filename(name)


def set_args(args) -> None:
    """Script arguments visible to runtime.args (sequence of str)."""
    return _gaug.set_args(args)


def register(kind: str, name: str, value) -> None:
    """Publish a Python object into Gaug under `name`.

    kind is one of:

      "func"   — a callable becomes a Gaug host function: scripts call
                 ``name(...)`` like any builtin (dotted names act like
                 modules, e.g. "ml.step" -> ``ml.step(...)``). A
                 GaugValue instead is published as a global — handy for
                 Gaug functions obtained from exports_value() or
                 get_global_value().
      "var"    — any convertible Python value (None/bool/int/float/str/
                 bytes/list/tuple/dict) or GaugValue becomes a mutable
                 Gaug global.
      "const"  — same as "var"; accepted for symmetry (Gaug globals have
                 no const flag — script-side `const` decls are separate).
      "class"  — a GaugValue is published as-is (a real Gaug class/dict).
                 A Python dict becomes a Gaug dict whose callable members
                 are registered as ``name.member`` host functions, so
                 scripts can call ``Name.member(...)`` and read
                 ``Name.field``. `this` is NOT bound — methods receive
                 only their explicit arguments. Re-registering the same
                 class name replaces the dict and drops stale members.

    Names are 1-63 chars of letters, digits, '_' or '.'. Host functions
    run with the GIL held and may themselves call pygaug.run() (nested
    interpreters are safe); the table holds at most 64 entries.
    """
    return _gaug.register(kind, name, value)


def unregister_function(name: str) -> bool:
    """Remove a Python-registered host function from Gaug (including
    'name.member' entries created by register("class", ...))."""
    return _gaug.unregister_function(name)


def host_functions() -> list:
    """-> list[str]: names of Python callables registered as host fns."""
    return _gaug.host_functions()


def main() -> None:
    print("pygaug", __version__ if "__version__" in globals() else "",
          "- Gaug", api_version())


__version__ = "1.0.5"
__gaugversion__ = api_version