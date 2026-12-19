# libknurbs

The C++23 core library of Knurbs. It is built beside libobs and ships as a shared library with a C++ API
(`knurbs/*.hpp`) and a C API (`knurbs/c/*.h`).

## Toolchain floors

| Toolchain  | Minimum                                                                   |
| ---------- | ------------------------------------------------------------------------- |
| MSVC       | 17.14                                                                     |
| GCC        | 14 (libstdc++)                                                            |
| AppleClang | TODO: not yet known (libc++). See below.                                  |

TODO (AppleClang floor and macOS deployment target): the macOS CI job builds the `libknurbs` target (compile only,
no tests) since the final review; its first green run decides both rows. What is known:

- libknurbs raises the macOS deployment target to 13.3 for itself and its tests (`KNURBS_MACOS_MINIMUM` and
  `knurbs_apply_macos_minimum` in `CMakeLists.txt`, per target because Xcode applies `CMAKE_XCODE_ATTRIBUTE_*`
  project-wide); the rest of OBS stays at 13.0. libc++ marks the floating-point `std::to_chars` that
  `std::format` uses as introduced in macOS 13.3 (macOS CI on 023367412).
- Apple's libc++ in Xcode 26.5 has no `std::move_only_function` (macOS CI on 22b9fe316), so libknurbs uses its own
  `knurbs::move_only_function` (`knurbs/function.hpp`) on every platform. The same CI build reported no error for
  `std::jthread`, `std::format` or the other features below.
- Still to confirm by a green macOS build: no other feature needs a higher target than 13.3.

The C++ API passes standard library types (`std::string`, `std::vector`, `std::filesystem::path`,
`knurbs::move_only_function`), so a C++ plugin must be built with the same toolchain and, on Windows, the same
configuration as libknurbs: a Debug plugin against a Release `knurbs.dll` (another `_ITERATOR_DEBUG_LEVEL`) breaks
silently. The C API has no such restriction.

## C++23 library features in use

Library features newer than C++17, with their state in libc++ (macOS). The libc++ column is what macOS CI (Xcode
26.5) and a local clang 18 build with `-stdlib=libc++` showed.

| Feature | Header | Used in | libc++ |
| ------- | ------ | ------- | ------ |
| `std::move_only_function` | `<functional>` | Not used: missing from libc++. `knurbs::move_only_function` (`knurbs/function.hpp`) replaces it everywhere: log sinks, queued tasks, button and modified callbacks | Missing (Xcode 26.5, LLVM 18) |
| `std::format`, `std::format_string` | `<format>` | `knurbs/log.hpp` (logger formatting helpers), error messages in `source/` | Present (LLVM 17 and later); needs macOS 13.3 (floating-point `std::to_chars`) |
| `std::jthread` (C++20) | `<thread>` | `source/thread.cpp` (task queue thread), `source/module-loader.cpp` (entry-point threads); not in public headers | Present in Xcode 26.5; experimental (`-fexperimental-library`) in LLVM 18 |
| `std::barrier` (C++20) | `<barrier>` | `tests/` only (`test_graph_*`, `test_core`, `test_object`) | Present (LLVM 11 and later; macOS 11) |
| `std::ranges::find`, `find_if`, `any_of`, `all_of`, `count`, `lower_bound`, `sort` (C++20) | `<algorithm>` | `source/graph/` (`executor.cpp`, `compiler.cpp`, `graph.cpp`, `typing.cpp`) | Present. `std::ranges::contains` (C++23) is not used: libc++ has it from LLVM 19 only, so `find(...) != end()` stands in for it |
| `std::jthread` in the graph executor | `<thread>` | `source/graph/executor-impl.hpp` (worker pool) | As for `std::jthread` above |
| `std::format` in the graph runtime | `<format>` | `source/graph/executor.cpp`, `dispatch.hpp` (log messages, result keys) | As for `std::format` above |

## Graph runtime

`knurbs::graph` (`knurbs/graph/*.hpp`) is a generic node graph and its runtime. The pipeline of a scene is one
graph; the model itself knows nothing about video or audio.

### Concepts

- **Domain** (`domain`): names the port types of one kind of graph and their classes (every type is in the class
  `any`). It is frozen when the first graph is created on it. The core registers the pipeline domain (`com.xaymar.knurbs.graph.pipeline`). Bridges
  (`set_bridge`) and format converters tell the graph which node converts between two types or two formats.
- **Port type**: a fixed type ID, or a type variable (a name local to the node, with an optional class constraint)
  that is bound by the first wire. A `format` (implemented by the layer that owns the data) says more than the type.
- **Lists**: every type `X` a domain adds gets its list type `list.X` (`list.video-gpu`, `list.audio`,
  `list.control`, ...; `list_type()`/`list_element()`), in the class `list` only (and `any`), so domains added later
  get lists too. There are no lists of lists: `list.*` types and the class `list` can't be added by hand, and a
  `list.list.X` port fails to connect. A port is a list of a type variable with `type_expr::list`
  (`type_expr{{}, "t", "video", true}`: a list of t, the constraint on the element); the first wire binds t from
  the list side (`list.X` binds X) or the element side. Lists are never bridged: a `list.video-cpu` into a
  `list.video-gpu` is a type error at connect; convert element by element (`get`, the bridge, `make-list`). A list's
  length is known at compile time, from slots and repeat counts: its `list_format` has an entry per item (empty for
  an item without a format), whatever the element type. A list value is a `value_list`.
- **List nodes** (domain-less unless noted, under `com.xaymar.knurbs.graph.`): `make-list` (variadic `items` of t,
  slots grow on connect and shrink when unwired, `out` a list of t in slot order); `get` (`list` to `out` t; settings
  `index`, default 0, and `mode`: `absolute`, `iteration` adds the repeat iteration, `reverse-iteration` counts back
  from the last one; an index outside the list gives the fallback value, and `plan::warnings()` reports it when the
  length is known); `length` (`list` to `out` of type `control`, a `data` payload with the int `value`; only in the
  pipeline domain, the one with a `control` type); `concat` (variadic `lists`, all lists of one t, joined in slot
  order; a list input with the fallback value adds as many fallback items as the compile counted for it, so later items keep their positions); `collect` (made by repeat expansion, like `make-list`).
- **Groups and slots**: a node's ports are in groups. A single group is a set of ordinary ports; a variadic group is a
  list of slots (`min`/`max`, optionally `auto_shrink`: a slot left with no wires is removed). Every slot has all of
  the group's ports, which are therefore added and removed together (linked), and its own settings. Port keys hold the
  slot position (`layer.3.video`), but wires, publications and slot settings are attached to pin and slot IDs, so
  moving or removing a slot does not break them.
- **Pins and wires**: every port instance is a pin with a UUIDv7 ID; a wire connects an output pin to an input pin
  (one wire per input). **Publications** give an output pin a name that a consumer outside the graph can look up.
- **Snapshot**: an immutable copy of a graph at one revision. `graph` is the editable, thread-safe model; every
  successful edit increments the revision.
- **Plan** (`compile()`): an immutable compiled snapshot. Compiling expands repeat groups and template nodes, resolves
  formats along the topological order, disables nodes that cannot run (with a diagnostic that propagates through
  required inputs), and computes a schedule per clock root, split into dependency levels, with a deferred section for
  nodes that only feed a `previous-frame` (cycle-breaking) node.
- **Explicit conversions**: a format mismatch is never fixed silently. `graph::insert_conversions` adds visible
  converter nodes (`auto-inserted` = true) for the mismatches of a plan, and the caller compiles again.
- **Warnings**: `plan::warnings()` lists what the compile found wrong with nodes that still run (a constant `get`
  index outside its list), reported on the graph's own nodes like `plan::disabled()`.
- **Repeat groups** (`com.xaymar.knurbs.graph.repeat`): a node with `count` copies of an inner body, expanded at
  compile time (at most `compile_options::max_repeat_count`; `max_steps` bounds the whole expansion). IDs of the
  copies derive from the repeat node (`uuid::derive`), so they stay stable. A `collect` entry of element type `X`
  gives the repeat node an output of type `list.X` with the value of every iteration (`X` may not be a list); inside
  a second group, `get` with `mode` `iteration` or `reverse-iteration` picks them back (the bloom pattern).
- **Templates**: a graph file with a header (ID, version, signature, exposed ports and parameters). A template node
  references it by ID, version and signature; the compiler uses the newest version with the saved signature, else
  exactly the saved version, else disables the node with "missing template <id> <version>" and keeps its wires.
  `template_library` holds the known templates.
- **Expanded nodes in reports**: the plan runs the inner nodes of templates and repeat groups, but reports on the
  graph's own nodes: an inner node's diagnostic (`plan::disabled()`, `executor::disabled()`) names the node it was
  expanded from, a mismatch at an inner input that an outer input feeds is that outer input's (so the convert node
  goes on the graph's wire), and `plan::output_format()` and `executor::result()` take an expanded node's outputs.
- **Graph files** (`to_data`/`from_data`): JSON with sorted keys, every ID kept. Types, list types included, are
  written as their IDs (`list.video-cpu`). A node whose type is not registered,
  is newer than the registered one or fails to migrate loads as a **missing node**: it keeps its type ID, version,
  settings, slots, pins and wires, is disabled when compiled, and is written back as loaded.
- **Executor**: runs a plan tick by tick, per clock root, with a cache of the last `history` timestamps per node.

### Threading rules

For callers of the executor:

- `executor` is thread-safe. `tick()` may run on several threads at once for different roots; they share the worker
  pool, and a node that another thread is already evaluating at that timestamp is waited for, not run again. Roots
  that share nodes must be ticked in step: the `history` window is counted across all roots, so a root that falls more
  than `history` timestamps behind finds its shared nodes evicted and runs them again.
- `set_plan()` may be called from any thread, concurrently with ticks, and calls are serialised. It takes effect at the
  next tick boundary of each root; ticks in progress finish on their plan. It does not block on running processes. It
  must not be called from inside a node call (`process`, `update`, ... of any node): once the core has shut down (its
  destruction queue is stopped), the `deactivate()` of an instance it retires runs inline on the calling thread, which
  would call into a node from inside a node call. It may be called from `recompile_needed`.
- Compiling (`compile()`) may run while the executor ticks. It never `update()`s an existing instance: settings belong
  to plans, and the executor updates an instance when a plan with other settings first reaches it: lazily, on the
  first tick of the new plan that runs the node (or asks it for `active_inputs()`), not in `set_plan()`.
- `recompile_needed` is called on a worker thread, once per stale plan, never twice at once, with no executor lock held.
  It may call `compile()` and `set_plan()`. After `stop()` it is not called. The executor holds the callback, so it
  should reach the executor through a `weak<executor>`: a `ref` captured in it keeps the executor alive forever.
- `stop()` is idempotent and may be called from anywhere, including a worker; ticks after it run on the calling thread
  alone.
- The last reference to a plan, an instance or retired state can be dropped on any thread; the objects are released on
  the core's destruction queue, never on a ticking thread: `deactivate()` of retired instances, destruction of
  instances, of prepared plans and of the per-node state forgotten after a plan swap. After the queue has stopped (core
  shutdown) this happens inline on the thread that dropped the reference.

For plugin authors (`node_type`, `node_instance`):

- Calls into one instance are ordered `activate`, `process`*, `deactivate`, `activate`, ... `update()` is only called
  when no other call into that instance is in flight, and no call starts before it returned: `update()` is never
  concurrent with `process()` or `active_inputs()` of that instance. `process()` calls into one instance never
  overlap: when different roots (or a tick of an older plan and one of a newer plan) reach it for different
  timestamps, they run one after another, in the order the threads get there, which need not be timestamp order. For
  one timestamp and plan generation a node runs once. `active_inputs()` (which is `const`) may run on another thread
  while `process()` does, and may be called before `activate()`. `deactivate()` waits for the calls in flight.
- Two instances of one node may overlap briefly across a plan swap: the old one finishes the processes of ticks that
  started before the swap while the new one starts. They must not share unsynchronised state.
- `wanted_format()` and `output_formats()` are called while compiling, with the settings of the plan being compiled,
  while an older plan may still run the instance with older settings: they must not change instance state.
- A node must never block on another node of the graph (wait for its output, or for another thread that runs one):
  the nodes of a level run on a fixed number of workers and the ticking thread, so such a wait can deadlock.
- Nodes may be called from any worker or ticking thread. Never keep a reference to the `process_context` or what it
  gives out beyond the call.
- A throw from any call disables the node (logged once at `level::error`, listed in `executor::disabled()`); its
  outputs give the fallback value. A plan with different settings for the node re-enables it. A throw from the
  `deactivate()` of a replaced instance is only logged as a warning.
- The executor never calls plugin code with one of its locks held (see `source/README.md`). Plugin code may therefore
  call back into the executor (`result()`, `timings()`, `disabled()`), except for `set_plan()` as above and
  `tick()`: a tick from inside `process()` can need that same instance again and wait for itself.
- The interfaces carry no raw pointers or plugin-owned buffers, so a node can be proxied out of process.

## Building standalone

```sh
cmake -S libknurbs -B build-knurbs -G Ninja
cmake --build build-knurbs
ctest --test-dir build-knurbs --output-on-failure
```
