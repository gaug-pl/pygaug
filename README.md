# pygaug

Python bindings for the Gaug scripting language — embeds the
Gaug interpreter in-process via its C API (`gauglanguage.h`). No subprocess,
no IPC: scripts and Python share one process and convert values directly.

```python
import pygaug

# run Gaug source; returns 0 ok / 1 parse error / 2 runtime error
rc = pygaug.run('''
func fib(n) -> (
    if (n < 2) -> ( return n; );
    return fib(n - 1) + fib(n - 2);
);
''')
assert rc == pygaug.GAUG_OK

# call a function declared by a previous run()
print(pygaug.call_function("fib", 20))        # 6765

# globals bridge both ways
pygaug.set_global("config", {"retries": 3, "tags": ["a", "b"]})
print(pygaug.get_global("config"))

# interrupt a long-running script from any thread
import threading, time
threading.Timer(0.5, pygaug.cancel).start()
pygaug.run("while (true) -> ( );")
print(pygaug.cancelled())                     # True
```

### Value conversion

| Python | Gaug |
|---|---|
| `None` | `null` |
| `bool` | `true`/`false` |
| `int`, `float` | `number` |
| `str` | `string` |
| `bytes`, `bytearray` | `buffer` |
| `list`, `tuple` | `list` |
| `dict` (str/int/float keys) | `dict` |

Gaug functions, tasks, handles, and userdata have no Python equivalent —
they come back as their Gaug string form.

### API

- `init()` / `shutdown()` — lifecycle (`init` also revives after shutdown)
- `run(source) -> int` — execute source; `last_error()` gives the message
- `call_function(name, *args)` — call a `func` declared by `run()`
- `set_global(name, value)` / `get_global(name)` — dotted names nest dicts
- `list_functions()` — functions defined so far, in order
- `cancel()` / `cancelled()` — cooperative interruption, any thread
- `exit_code()` — code passed to `runtime.os.exit()`
- `set_vm_enabled(bool)` — bytecode VM (default) vs tree-walker
- `set_debug(bool)`, `set_filename(str)`, `set_args(seq)`
- `api_version()` — embedded C API version

### Threading

`run`/`call_function` release the Python GIL while Gaug executes, and the
extension serializes all interpreter access internally — you can call from
multiple Python threads safely. `cancel()` is lock-free and never blocks.
