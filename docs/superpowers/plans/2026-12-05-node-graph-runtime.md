# Node graph runtime (libknurbs layer 6) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build the graph runtime of libknurbs: the graph model, the
compiler that turns a graph into a plan, the executor that runs the plan on
the CPU, repeat groups, feedback, templates and graph persistence, all tested
with fake CPU nodes and no GPU.

**Architecture:** A new namespace `knurbs::graph` in libknurbs. The graph is
generic: domains (pipeline now, shader and control later) supply port types,
and the model, type checking (variadic slot groups, type variables), cycles
and file format are shared. A `graph` is the editable model. `compile()` takes an immutable snapshot of it and
produces an immutable `plan`. An `executor` runs plans tick by tick on a
worker pool, keeps node instances alive across plan swaps, and evaluates
each node at most once per timestamp. Formats and payloads are opaque here
(`format` and `object`), so layer 5 (frames and formats) and layer 7 (GPU and
audio lanes) can plug in without changing this layer.

**Tech Stack:** C++23, CMake, cmocka, libknurbs foundation (layers 1 to 3).

**Spec:** `docs/superpowers/specs/2026-12-05-node-graph-pipeline-design.md`
(and, for everything it doesn't change,
`docs/superpowers/specs/2026-11-22-libknurbs-cpp-core-design.md`).

**Base:** branch `add-libknurbs-foundation` (draft PR #19) or `root` once that
PR has merged. Work on a new branch `add-graph-runtime` off it.

## Global Constraints

- Everything in the Global Constraints of
  `docs/superpowers/plans/2026-11-23-libknurbs-foundation.md` holds (C++23
  feature floor, `source/` not `src/`, namespaces like directories, exceptions
  in `knurbs::error`, `ref<T>`/`weak<T>` only, no third-party types in
  installed headers, no process-wide mutable globals, StreamFX-derived
  `libknurbs/.clang-format`).
- New public headers go in `libknurbs/include/knurbs/graph/`, implementation in
  `libknurbs/source/graph/`, tests in `libknurbs/tests/` as
  `test_graph_<area>.cpp`, registered with `knurbs_add_test`.
- Core node type IDs are reverse-DNS under `com.xaymar.knurbs.graph.`
  (`previous-frame`, `repeat`, `index`, `template`, `missing`). Port names,
  settings keys and published names of keys: lowercase, `-` or `.` only.
- Node interfaces must stay proxyable for out-of-process plugins: no raw
  pointers, function pointers or plugin-owned buffers in `node_type` or
  `node_instance` signatures; only `data`, strings, numbers, `ref<format>`
  and `ref<object>` payloads. Coarse calls: one `process` per node per
  timestamp.
- The executor never calls plugin code while holding an executor lock.
- Every call into a `node_type` or `node_instance` goes through one dispatch
  helper that catches exceptions, holds a strong reference for the call, and
  disables the node on a throw (spec, "Errors").
- Timestamps are `std::int64_t` nanoseconds on the core clock
  (`knurbs::platform::now_ns()` epoch). Tick times of a rate `num/den` are
  `floor(k * 1'000'000'000 * den / num)` computed without overflow (use
  128-bit intermediate), so ticks of 60 and 30 fps land on identical
  timestamps.
- No C API in this plan. The C mirror of `knurbs::graph` gets its own plan
  once the interfaces have settled (pre-1.0, so they may still change).

## Review Focus

1. **Editing while running:** a graph edited and recompiled while ticks are in
   flight must never run a tick with half of an old and half of a new plan,
   and a node that survives the edit keeps its state (Task 11 stress test).
2. **Two clock roots asking for the same timestamp at once** from different
   threads must still run the shared node once (Task 9,
   `test_concurrent_roots_same_time`).
3. **A node that throws on every call** must not take down its tick, stall the
   executor or spam the log once per tick (Task 10, logged once per disable).
4. **A loaded file with unknown node types or a missing template** must load,
   keep its wires and save back unchanged (Task 13, round trip with a missing
   type).
5. **Huge or nested repeat counts** must be rejected by the compiler with a
   clear error instead of building a plan with millions of steps (Task 6,
   limits).

---

### Task 1: Domains, port types, values and the `node` registry kind

**Files:**
- Create: `libknurbs/include/knurbs/graph/types.hpp`, `libknurbs/include/knurbs/graph/domain.hpp`
- Create: `libknurbs/source/graph/types.cpp`, `libknurbs/source/graph/domain.cpp`
- Modify: `libknurbs/include/knurbs/registry.hpp` (`type_kind`)
- Modify: `libknurbs/include/knurbs/c/registry.h` (`knurbs_type_kind`: `KNURBS_TYPE_NODE = 0`, `KNURBS_TYPE_SERVICE = 1`) and its `static_assert`s in `libknurbs/source/c/registry.cpp`
- Modify: the kinds used in `libknurbs/tests/test_registry.cpp`, `test_module.cpp`, `tests/c/test_c_registry.c`, `tests/modules/fake-ok.cpp`, `tests/modules/fake-throws.cpp`, `tests/modules/fake-c.c`
- Modify: `libknurbs/CMakeLists.txt`, `libknurbs/tests/CMakeLists.txt`
- Test: `libknurbs/tests/test_graph_types.cpp`

The node graph is generic (Xaymar, 2026-12-05): the pipeline graph, the shader
graph and later the control graph are **domains** on top of one graph model.
A domain names its port types and the classes they belong to; everything
else (model, type checking, cycles, file format) is shared.

**Interfaces:**
- Produces (namespace `knurbs::graph`):
  - `class domain : public object`: `static ref<domain> create(std::string_view id);` (reverse-DNS ID) `std::string_view id() const noexcept;` `void add_type(std::string_view type_id, std::initializer_list<std::string_view> classes = {});` (type IDs and class names follow the key naming rules; every type is also in the class `any`) `bool has_type(std::string_view) const;` `bool in_class(std::string_view type_id, std::string_view class_name) const;`. A domain is frozen once a graph uses it (`add_type` then throws `error::unsupported`).
    - Conversion nodes (inserted automatically but visibly, Xaymar 2026-12-05): `void set_bridge(std::string_view from_type, std::string_view to_type, std::string_view node_type_id);` (a node with one input of `from_type` named `in` and one output of `to_type` named `out`; for the pipeline these are upload `video-cpu → video-gpu` and download `video-gpu → video-cpu`, registered by the GPU-lane plan) `std::optional<std::string> bridge(std::string_view from, std::string_view to) const;` and `void set_converter(std::string_view type, ref<converter>);` `ref<converter> converter_for(std::string_view type) const;` with `class converter : public object { public: virtual std::string node_type_id() const = 0; virtual ref<data> settings(const format& from, const format& to) const = 0; /* empty: can't convert this pair */ };` Bridges and converters may be set after freezing.
  - `class domain_registry` owned by `core` (`core::graph_domains()`, added to `core.hpp`): `void add(ref<domain>);` (`error::already_exists` for a duplicate ID) `ref<domain> find(std::string_view id) const;`
  - `ref<domain> pipeline_domain(core&);` The core registers `com.xaymar.knurbs.graph.pipeline` at creation with the types `video-gpu`, `video-cpu` (both in class `video`), `video-list`, `audio`, `packets`, `control`. The shader domain (`com.xaymar.knurbs.graph.shader`, numeric and texture types) is registered by the shader graph plan, not here.
  - `struct type_expr { std::string type; std::string variable; std::string constraint; };` Exactly one of `type` (a fixed type ID) or `variable` (a type variable name local to the node, such as `t`) is set. `constraint` is a class name the variable must stay within (empty means `any`).
  - `enum class arity : std::uint8_t { single, variadic };`
  - `struct port_decl { std::string name; type_expr type; bool required = true; };`
  - `struct port_group { std::string name; arity count = arity::single; std::uint32_t min = 0; std::uint32_t max = 0; /* 0: unlimited */ bool auto_shrink = false; std::vector<port_decl> inputs; std::vector<port_decl> outputs; };`
    A **variadic group** is a list of slots; every slot has all of the group's ports, so the ports of one slot are added and removed together (a scene layer is the group `layer` with inputs `video` and `audio`; a transition's inputs are the group `scene` with `video` and `audio`, `min = max = 2`). Scenes and transitions are the first users; any node type may use groups (Xaymar, 2026-12-05). A single group is just a set of ordinary ports.
  - `struct port_set { std::vector<port_group> groups; };`
  - Port keys: a port of a single group is its plain name (`in`); a port of slot `n` of a variadic group is `<group>.<n>.<port>` (`layer.3.video`); when a variadic group has exactly one port and that port has the group's name, the key is `<group>.<n>` (`operands.2`). `std::string port_key(std::string_view group, std::optional<std::uint32_t> slot, std::string_view port);` and `std::optional<port_ref> parse_port_key(std::string_view);` with `struct port_ref { std::string group; std::optional<std::uint32_t> slot; std::string port; };` — parsing needs the node's `port_set` to tell the short form apart, so the signature is `parse_port_key(const port_set&, std::string_view)`.
  - `class format : public object` (abstract, implemented by layer 5 and by tests): `virtual std::string_view type() const noexcept = 0;` (the port type it belongs to) `virtual bool equals(const format&) const noexcept = 0; virtual std::string describe() const = 0;`
  - `using timestamp = std::int64_t;`
  - `struct rate { std::int64_t num; std::int64_t den; };` plus `timestamp tick_time(rate, std::int64_t k);` and `std::int64_t tick_index_at_or_before(rate, timestamp);`
  - `struct value { ref<object> payload; ref<format> fmt; };` A null `payload` is the **fallback value** (transparent frame, silence, no packets, as the consumer's type implies).
  - `class value_list : public object` with `static ref<value_list> create(std::vector<value>)`, `std::size_t size() const noexcept`, `const value& at(std::size_t) const` (throws `error::out_of_range`).
- Produces: `knurbs::type_kind` becomes `{ node, service }` (pre-1.0 reshape, spec "Plugins and node types").

- [ ] **Step 1: Write the failing tests** in `test_graph_types.cpp`:
  - `test_pipeline_domain_types`: `pipeline_domain(*core)` has exactly `video-gpu`, `video-cpu`, `video-list`, `audio`, `packets`, `control`, each in class `any`, and `video-gpu` and `video-cpu` in class `video`.
  - `test_domain_classes`: a test domain with `int` and `float` in class `numeric` and `float2` in `vector`: `in_class("int","numeric")` is true, `in_class("float2","numeric")` false.
  - `test_domain_frozen`: after a graph is created on it (Task 3 adds this assertion; here, after calling the internal `freeze()`), `add_type` throws `error::unsupported`.
  - `test_domain_duplicate_id`: adding a second domain with the same ID throws `error::already_exists`.
  - `test_port_keys`: `port_key("in", {}, "in") == "in"`, `port_key("layer", 3, "video") == "layer.3.video"`, `port_key("operands", 2, "operands") == "operands.2"`; `parse_port_key` reverses each for a matching `port_set` and returns `nullopt` for `layer.x.video` and `layer.3.nope`.
  - `test_tick_time_aligned_rates`: for `k` in `0..600`, `tick_time({30,1}, k) == tick_time({60,1}, 2*k)`; `tick_time({60000,1001}, 1) == 16683333`.
  - `test_tick_time_large_k`: `tick_time({60,1}, 1LL<<34)` equals `286331153066666666` (needs the 128-bit intermediate), and `tick_time({60,1}, 1LL<<40)`, whose result exceeds `INT64_MAX`, throws `error::out_of_range`.
  - `test_tick_index_round_trip`: `tick_index_at_or_before(r, tick_time(r, k)) == k` and `tick_index_at_or_before(r, tick_time(r, k) + 1) == k` for 60, 50 and 60000/1001.
  - `test_value_list_bounds`: `at(size())` throws `error::out_of_range`.
  - `test_rate_invalid`: `tick_time({0,1}, 1)` and `tick_time({60,0}, 1)` throw `error::invalid_argument`.
- [ ] **Step 2:** Switch every test and fake module listed above to `node` (where it used `source`, `filter`, `transition`, `encoder` or `output`) and `service`; where a test relied on two different kinds, use `node` and `service`.
- [ ] **Step 3: Run** `ctest -R "test_graph_types|test_registry|test_module|test_c_registry" --output-on-failure`. Expected: build fails (no `knurbs/graph/types.hpp`).
- [ ] **Step 4: Implement** the declarations above. 128-bit intermediate for `tick_time`: `unsigned __int128` on GCC/Clang, `_umul128`/`_udiv128` on MSVC, behind one internal helper in `types.cpp`.
- [ ] **Step 5: Run** the same command. Expected: PASS.
- [ ] **Step 6: Commit** `libknurbs: Add graph domains, port types and values`.

### Task 2: `node_type` and `node_instance` interfaces

**Files:**
- Create: `libknurbs/include/knurbs/graph/node.hpp`
- Create: `libknurbs/source/graph/node.cpp`
- Create: `libknurbs/tests/graph-fakes.hpp` (fake formats, domains and node types, grows in later tasks)
- Test: `libknurbs/tests/test_graph_node.cpp`

**Interfaces:**
- Consumes: Task 1; `knurbs::type`, `knurbs::registry`.
- Produces (namespace `knurbs::graph`):
  - `enum class node_flags : std::uint32_t { none = 0, breaks_cycles = 1, clock_root = 2 };` with `|`, `&` operators.
  - `using format_map = std::map<std::string, ref<format>, std::less<>>;` and `using value_map = std::map<std::string, value, std::less<>>;` keyed by port key.
  - `struct tick_info { timestamp time; rate root_rate; };`
  - `class process_context` (passed by reference, not storable): `timestamp time() const noexcept; const value_map& inputs() const noexcept; const data& slot_settings(std::string_view group, std::uint32_t slot) const; void report_format_change() noexcept;`
  - `class node_type : public knurbs::type` with `type_kind kind() const noexcept final` returning `type_kind::node`, plus:
    - `virtual std::string_view domain() const noexcept = 0;` (a domain ID; a node can only be added to a graph of that domain)
    - `virtual std::string_view category() const noexcept = 0;` (menus only)
    - `virtual port_set ports(const data& settings) const = 0;`
    - `virtual node_flags flags() const noexcept { return node_flags::none; }`
    - `virtual cost_hint cost(const data& settings) const { return {}; }` with `struct cost_hint { bool expensive = false; std::string reason; };` (shown as ⚠️ in the editor, Xaymar 2026-12-05; upload, download and CPU conversions return `expensive`)
    - `virtual std::optional<rate> clock_rate(const data& settings) const { return std::nullopt; }` (only for `clock_root`)
    - `virtual ref<node_instance> create(const data& settings) const = 0;`
    - `virtual void migrate(data& settings, std::uint32_t from_version) const {}`
  - `class node_instance : public object`:
    - `virtual void update(const data& settings) {}`
    - `virtual format_map output_formats(const format_map& inputs) = 0;`
    - `virtual ref<format> wanted_format(std::string_view input, const ref<format>& offered) { return offered; }`
    - `virtual std::vector<std::string> active_inputs(const tick_info&) const;` default: an empty vector meaning "all connected inputs".
    - `virtual void activate() {}` / `virtual void deactivate() {}`
    - `virtual value_map process(process_context& ctx) = 0;`
  - `graph-fakes.hpp` (tests only):
    - `fake_format(std::string type, std::string name)`.
    - Pipeline-domain fakes: `fake_source` (output `out`: payload `fake_payload{int counter}` incremented per process), `fake_add` (input `in`, output `out`, adds a settings int `add`), `fake_mix` (variadic group `in` with one port `in`, `min = 0`, `auto_shrink = true`; output `out`; sums payloads of present inputs), `fake_scene` (variadic group `layer` with inputs `video` and `audio`, `min = 0`, `auto_shrink = false`; outputs `video`, `audio`), `fake_sink` (clock root, input `in`, setting `fps` int, records `(time, payload)` pairs), `fake_switch` (inputs `a`, `b`, setting `pick`, `active_inputs` returns only the picked one), `fake_throw` (throws `std::runtime_error` from `process` when setting `throw` is true), `fake_wait` (process waits on a shared `std::latch`). Every fake counts its `process`, `activate` and `deactivate` calls in an `std::atomic<int>` the test can read, and reports the format named by its setting `format` (default `"rgba"`).
    - A numeric test domain `com.example.numbers` with types `char`, `short`, `int`, `long`, `half`, `float`, `double` (class `numeric`) and `float2` (class `vector`), and two fakes in it: `fake_const` (output `out` of the fixed type in setting `type`) and `fake_num_add` (variadic group `operands`, one port `operands` of `type_expr{variable: "t", constraint: "numeric"}`, `min = 2`, `auto_shrink = true`; output `result` of variable `t`). This is the Add node from Xaymar's example (2026-12-05).

- [ ] **Step 1: Write the failing tests** in `test_graph_node.cpp`:
  - `test_node_type_registers_as_node`: a `fake_add` registered in `core::registry()` is listed under `type_kind::node`.
  - `test_default_active_inputs_empty`.
  - `test_default_cost_not_expensive`: a fake without an override returns `expensive == false` and an empty reason.
  - `test_fake_num_add_ports`: `ports()` of `fake_num_add` has one variadic group `operands` with `min == 2` and a result typed by variable `t`.
- [ ] **Step 2: Run** `ctest -R test_graph_node`. Expected: FAIL (missing header).
- [ ] **Step 3: Implement** `node.hpp`/`node.cpp` and `graph-fakes.hpp`.
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Add graph node interfaces`.

### Task 3: The graph model: slots and type variables

**Files:**
- Create: `libknurbs/include/knurbs/uuid.hpp`, `libknurbs/source/uuid.cpp`
- Create: `libknurbs/include/knurbs/graph/graph.hpp`
- Create: `libknurbs/source/graph/graph-impl.hpp`, `libknurbs/source/graph/graph.cpp`, `libknurbs/source/graph/typing.hpp`, `libknurbs/source/graph/typing.cpp`
- Test: `libknurbs/tests/test_uuid.cpp`, `libknurbs/tests/test_graph_model.cpp`, `libknurbs/tests/test_graph_typing.cpp`

Node, slot and pin IDs are time-and-random UUIDs (UUIDv7), so no two IDs on one
system ever collide; stacked graphs (templates) derive theirs from the parent
(Xaymar, 2026-12-05).

**Interfaces:**
- Consumes: Tasks 1 and 2; `core::registry()`, `core::graph_domains()`.
- Produces (namespace `knurbs::graph`):
  - In namespace `knurbs` (`knurbs/uuid.hpp`): `class uuid` — 16 bytes, value type, `==`, `<=>`, `std::hash` specialisation. `static uuid generate();` (UUIDv7: 48-bit Unix milliseconds, version 7, variant 10, then random bits from a per-process CSPRNG-seeded generator; IDs made in the same millisecond by one process are strictly increasing, using the 12-bit `rand_a` field as a counter). `static uuid derive(const uuid& parent, std::string_view name);` (deterministic UUIDv8: version 8, variant 10, the remaining 122 bits from a 128-bit hash of `parent` and `name`; used for nodes and pins created by expanding templates and repeat groups). `static std::optional<uuid> parse(std::string_view);` (canonical lowercase or uppercase 8-4-4-4-12) `std::string to_string() const;` (lowercase 8-4-4-4-12) `bool is_nil() const noexcept;`
  - `using node_id = uuid; using slot_id = uuid; using pin_id = uuid;` (the nil UUID is invalid)
  - `struct endpoint { node_id node; std::string port; };` (`port` is a port key, resolved against current slot positions; a convenience for callers)
  - `struct pin_record { pin_id id; std::string key; bool output; };` (`key` is the port key at the slot's current position)
  - `struct slot_record { slot_id id; std::string group; ref<data> settings; };`
  - `struct node_record { node_id id; std::string type_id; std::uint32_t type_version; ref<data> settings; std::vector<slot_record> slots; std::vector<pin_record> pins; std::map<std::string, std::string, std::less<>> bound_types; bool missing; };` (`slots` in slot order per group; `bound_types`: type variable → type ID, for the variables currently fixed)
  - `struct wire_record { pin_id from; pin_id to; };` Wires reference pins, never positions.
  - `struct published_record { std::string name; pin_id output; };`
  - `class snapshot : public object` (immutable): `std::string_view domain() const noexcept; std::uint64_t revision() const noexcept; const std::vector<node_record>& nodes() const noexcept; const std::vector<wire_record>& wires() const noexcept; const std::vector<published_record>& published() const noexcept; std::optional<endpoint> endpoint_of(pin_id) const; std::optional<pin_id> pin_of(const endpoint&) const;`
  - `class graph : public object` (thread-safe, one mutex):
    - `static ref<graph> create(ref<core> c, std::string_view domain_id);` (holds a `weak<core>`; freezes the domain)
    - `node_id add_node(std::string_view type_id, ref<data> settings);` Gives the node a fresh `uuid::generate()` ID and a fresh pin ID for each of its ports. A type of another domain throws `error::invalid_argument`. An unknown type ID is allowed and the node is `missing` (spec, Templates "Safety"); its pins are created on demand by whatever wires reference, and type checks are skipped on its side. New nodes start with `min` slots in every variadic group.
    - `void remove_node(node_id);` (also removes its wires and publications)
    - `void set_settings(node_id, ref<data>);`
    - Slots: `std::uint32_t slot_count(node_id, std::string_view group) const;` `std::uint32_t add_slot(node_id, std::string_view group, std::optional<std::uint32_t> at = {});` `void remove_slot(node_id, std::string_view group, std::uint32_t slot);` `void move_slot(node_id, std::string_view group, std::uint32_t from, std::uint32_t to);` `ref<data> slot_settings(node_id, std::string_view group, std::uint32_t slot) const;` `void set_slot_settings(node_id, std::string_view group, std::uint32_t slot, ref<data>);` Every slot has a `slot_id` and its ports have pin IDs, created with the slot. Slot numbers in port keys are positions; removing or moving a slot only changes positions, so wires, publications and slot settings stay attached to their pins and slots without being rewritten. `remove_slot` drops the wires on that slot's pins. `remove_slot` below `min` throws `error::invalid_argument`. `pin_id pin(const endpoint&) const;` and `endpoint endpoint_of(pin_id) const;` translate (`error::not_found` for unknown ones).
    - `std::vector<node_id> connect(const endpoint& output, const endpoint& input);` Returns the nodes it inserted (usually none). When the two fixed types differ and the domain has a bridge for that pair, `connect` adds the bridge node and wires `output → bridge.in` and `bridge.out → input` instead, in one edit (one revision step); without a bridge it throws the type mismatch as below. Inserted nodes get the settings key `auto-inserted` = true, so editors can mark them. Connecting to slot `n == slot_count` of a variadic group adds that slot first. A slot number above `slot_count`, or adding a slot beyond `max`, throws `error::out_of_range`.
    - `void disconnect(const endpoint& input);` In an `auto_shrink` group, a slot left with no wires is removed (later slots move up one position), but never below `min`.
    - `void publish(const endpoint& output, std::string_view name);` / `void unpublish(std::string_view name);`
    - `std::optional<std::string> port_type(const endpoint&) const;` the fixed type, the bound type of its variable, or empty while the variable is unbound.
    - `ref<snapshot> snapshot() const;`
    - `std::uint64_t revision() const noexcept;` (incremented by every successful edit)
  - **Type checking** (`typing.cpp`): on `connect`, the output's type and the input's type are unified. A fixed type against a fixed type must be equal. A variable that is unbound binds to the other side's type if that type is in the variable's constraint class; all ports of that node using the same variable then have that type. Two unbound variables on both sides can't be connected (`error::invalid_argument`, "connect a typed port first"). On `disconnect` and slot removal, a node's variable is unbound again when no wire on any of its ports using that variable remains. A type change of a bound variable never happens implicitly: to change `int` to `float`, the user disconnects first.
  - Errors: unknown node → `error::not_found`; unknown port, an output used as input or the other way round, a type mismatch (message `"type mismatch: <a> vs <b>"`), a type outside a variable's constraint (message `"<type> is not <class>"`), invalid published name → `error::invalid_argument`; an input that already has a wire, a duplicate published name → `error::already_exists`. Ports of a node come from `node_type::ports(settings)`; changing settings so a connected port disappears drops that wire.

- [ ] **Step 1: Write the failing tests** in `test_uuid.cpp`:
  - `test_generate_v7_fields`: version nibble 7, variant bits `10`, and the first 48 bits within ±1000 ms of `std::chrono::system_clock::now()` in Unix ms.
  - `test_generate_unique_and_increasing`: 100 000 IDs from one thread are all distinct and strictly increasing; 4 threads × 25 000 IDs are all distinct.
  - `test_derive_deterministic`: `derive(p, "3/abc")` twice is equal, differs for another name or parent, has version 8 and variant `10`.
  - `test_parse_round_trip`: `parse(u.to_string()) == u`; `parse` of an uppercase form works; `parse("not-a-uuid")`, a 35-character string and one with a non-hex digit give `nullopt`.
- [ ] **Step 1b: Write the failing tests** in `test_graph_model.cpp`:
  - `test_ids_are_uuids`: every node and pin ID in a snapshot is a version-7 UUID, and all are distinct.
  - `test_add_connect_snapshot`: source → add → sink; snapshot has 3 nodes, 2 wires; revision is 5 (3 adds, 2 connects).
  - `test_wrong_domain_rejected`: adding `fake_num_add` to a pipeline graph throws `error::invalid_argument`.
  - `test_fan_out`: one `fake_source.out` connected to two `fake_add.in`; both wires present.
  - `test_input_takes_one_wire`: second connect to the same input throws `error::already_exists`.
  - `test_type_mismatch`: an `audio` output into a `video-gpu` input throws `error::invalid_argument` with `"type mismatch: audio vs video-gpu"`; so does `video-cpu` into `video-gpu` while the domain has no bridge for that pair.
  - `test_bridge_inserted_on_connect`: with a fake upload node set as the `video-cpu → video-gpu` bridge, `connect(cpu_source.out, gpu_sink.in)` returns one node ID; the snapshot holds that node (type = fake upload, `auto-inserted` true) and the wires `cpu_source.out → upload.in` and `upload.out → gpu_sink.in`; the revision advanced by exactly one.
  - `test_inserted_bridge_is_ordinary`: the inserted node can be removed or have its settings changed like any other node.
  - `test_variadic_grows_on_connect`: `fake_mix` starts with 0 slots; connecting to `in.0` then `in.1` gives `slot_count == 2`; connecting to `in.3` throws `error::out_of_range`.
  - `test_auto_shrink_moves_up`: three wires into `in.0..2`; remember the pin ID of `in.2`; disconnect `in.1`: `slot_count == 2`, the remembered pin now has key `in.1` and still carries its wire (same `wire_record`).
  - `test_group_slots_move_together`: `fake_scene` with `add_slot("layer")` twice: ports `layer.0.video`, `layer.0.audio`, `layer.1.video`, `layer.1.audio` exist; `remove_slot(layer, 0)` drops both wires of slot 0; slot 1 (same `slot_id`, same settings, same pin IDs and wires) is now at position 0.
  - `test_no_auto_shrink_keeps_slot`: disconnecting both ports of a `fake_scene` layer keeps the slot and its settings.
  - `test_move_slot`: `move_slot(layer, 2, 0)`: the slot IDs come in the new order, and no `wire_record` changed.
  - `test_max_slots`: a fake transition (group `scene`, `min = max = 2`) starts with 2 slots; connecting to `scene.2.video` and `add_slot` both throw `error::out_of_range`.
  - `test_min_slots`: `fake_num_add` starts with 2 slots; `remove_slot` below 2 throws `error::invalid_argument`; disconnecting in an auto-shrink group never goes below 2.
  - `test_remove_node_drops_wires_and_publications`.
  - `test_settings_change_drops_vanished_port_wires`: a fake whose ports depend on a settings int `outputs`; lowering it drops the wire from the vanished port.
  - `test_missing_type_node_keeps_wires`: `add_node("com.example.unknown", ...)` gives `missing == true`; wires to/from its ports (any name) can be made.
  - `test_snapshot_is_immutable`: edits after `snapshot()` don't change the earlier snapshot.
  - `test_publish_names`: `publish` with `"Cam"` (uppercase) throws `error::invalid_argument`; `"cam-soft"` works; duplicate throws `error::already_exists`.
- [ ] **Step 2: Write the failing tests** in `test_graph_typing.cpp` (numbers domain):
  - `test_variable_binds_on_first_wire`: `const(int)` → `add.operands.0`: `port_type(add.result) == "int"` and `port_type(add.operands.1) == "int"`.
  - `test_same_type_only`: after that, `const(float)` → `add.operands.1` throws `"type mismatch: float vs int"`.
  - `test_constraint_enforced`: `const(float2)` into an unbound `add.operands.0` throws `"float2 is not numeric"`.
  - `test_variable_unbinds`: disconnect the only operand wire: `port_type(add.result)` is empty again, and a `float` operand is accepted.
  - `test_chain_binds_through`: `const(double)` → `add1.operands.0`, `add1.result` → `add2.operands.0`: `add2.result` is `double`.
  - `test_two_unbound_variables_rejected`: `add1.result` → `add2.operands.0` with both unbound throws `error::invalid_argument`.
  - `test_output_bound_variable_limits_inputs`: `add.result` → a `fake_sink`-like `int`-only input first: `add` binds to `int`, so a `float` operand is then rejected.
- [ ] **Step 3: Run** `ctest -R "test_graph_model|test_graph_typing"`. Expected: FAIL.
- [ ] **Step 4: Implement** with the derived-implementation pattern (`graph_impl final : graph`). The snapshot copies vectors; node settings and slot settings are cloned into the snapshot so later edits never alias them.
- [ ] **Step 5: Run** again. Expected: PASS.
- [ ] **Step 6: Commit** `libknurbs: Add the generic graph model with slots and type variables`.

### Task 4: Compiler part 1: instances, validation and cycles

**Files:**
- Create: `libknurbs/include/knurbs/graph/plan.hpp`, `libknurbs/include/knurbs/graph/compiler.hpp`
- Create: `libknurbs/source/graph/plan-impl.hpp`, `libknurbs/source/graph/compiler.cpp`, `libknurbs/source/graph/instance-store.hpp`, `libknurbs/source/graph/instance-store.cpp`, `libknurbs/source/graph/core-nodes.cpp`
- Test: `libknurbs/tests/test_graph_compile.cpp`

**Interfaces:**
- Consumes: Tasks 1 to 3.
- Produces:
  - `class instance_store : public object` (in `knurbs::graph`, public because the executor and compiler share it): `static ref<instance_store> create();` Holds `node_id → (type_id, ref<node_instance>)`. Internal API used by the compiler: obtain an instance for a node (create when new or when the type changed, `update(settings)` when the settings differ from the last ones seen).
  - `struct diagnostic { node_id node; std::string message; };`
  - `class plan : public object` (immutable): `std::uint64_t graph_revision() const noexcept; const std::vector<diagnostic>& disabled() const noexcept;` plus the inspection API that Tasks 5 to 8 extend: `std::vector<node_id> order() const;` (a topological order of every enabled node, including inserted ones).
  - `ref<plan> compile(const snapshot&, const registry&, instance_store&, const compile_options& = {});` with `struct compile_options { std::uint32_t max_repeat_count = 64; std::size_t max_steps = 4096; };`
  - Core node type `com.xaymar.knurbs.graph.previous-frame` (flags `breaks_cycles`; one input `in`, one output `out`, any type of the graph's domain, given by setting `type`), registered by a function `void register_core_node_types(registry&)` called from `core::create`.
  - Errors: a cycle with no `breaks_cycles` node throws `error::invalid_argument` whose message lists the node IDs of the cycle, in order. Missing node types, and nodes with a required input that is unconnected or fed only by disabled nodes, are **disabled** with a diagnostic, not errors; disabling propagates downstream through required inputs.

- [ ] **Step 1: Write the failing tests** in `test_graph_compile.cpp`:
  - `test_compile_linear_order`: source → add → sink; `order()` is `[source, add, sink]`.
  - `test_cycle_rejected`: add1 → add2 → add1 throws `error::invalid_argument`; the message contains both IDs.
  - `test_cycle_through_previous_frame_ok`: add1 → previous-frame → add1 (through a `fake_mix` list input) compiles.
  - `test_missing_type_disables_downstream`: missing → add → sink; `disabled()` holds missing and add and sink, with messages containing `"missing node type"`.
  - `test_unconnected_required_input_disables`.
  - `test_instances_survive_recompile`: compile twice from two snapshots; the `fake_add` instance pointer is the same object, and its `update` ran once when settings changed between them and not at all when they didn't.
  - `test_type_change_recreates_instance`.
- [ ] **Step 2: Run** `ctest -R test_graph_compile`. Expected: FAIL.
- [ ] **Step 3: Implement.** Cycle detection: Tarjan's SCC over the wire graph with edges out of `breaks_cycles` nodes removed; any SCC with more than one node, or a self-loop, is a cycle.
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Compile graphs into plans`.

### Task 5: Compiler part 2: format resolution and mismatch diagnostics

Conversions are explicit nodes, inserted automatically into the graph but
never hidden (Xaymar, 2026-12-05): the compiler only checks formats; the graph
inserts convert nodes as ordinary nodes.

**Files:**
- Modify: `libknurbs/source/graph/compiler.cpp`, `libknurbs/include/knurbs/graph/plan.hpp`
- Test: `libknurbs/tests/test_graph_formats.cpp`

**Interfaces:**
- Consumes: Task 4.
- Produces:
  - `struct wire_info { endpoint from; endpoint to; ref<format> fmt; };` and `plan::wires() const -> std::vector<wire_info>`.
  - `plan::output_format(const endpoint&) const -> ref<format>`.
  - `struct format_mismatch { endpoint input; ref<format> offered; ref<format> wanted; };` and `plan::mismatches() const -> std::vector<format_mismatch>`.
  - `std::vector<node_id> graph::insert_conversions(const plan&);` (in `graph.hpp`) For each mismatch whose input is still wired as compiled, asks the domain's converter for the input's type; when it returns settings, inserts that convert node on the wire (`auto-inserted` = true), in one edit. Mismatches without a converter (or with empty settings) are left alone and stay disabled. The caller compiles again afterwards; a second pass that inserts nothing new ends the loop. The executor's `recompile_needed` path (Task 11) runs the same compile → insert → compile sequence, so runtime format changes are fixed the same way.
  - Rules: formats propagate in `order()`. For each connected input, the compiler calls `wanted_format(input, offered)`; when the result is not `equals` to `offered`, the consumer is disabled with the diagnostic `"format mismatch on <port>: <describe offered> vs <describe wanted>"` and the mismatch is listed. Disabling propagates downstream as in Task 4. A format whose `type()` differs from the output port's type is a plugin bug: the producer is disabled with `"reported format of type <a> on a <b> port"`.

- [ ] **Step 1: Write the failing tests** in `test_graph_formats.cpp` (fakes report the format named in settings and want the format named in setting `wants`, default "same as offered"):
  - `test_formats_propagate`: `plan.output_format(add.out)` is the source's format.
  - `test_mismatch_disables_consumer`: source `rgba` → sink wanting `hdr`: the sink is disabled with the diagnostic text above, `mismatches()` holds one entry with both formats, the source is not disabled, and no node was added (`order()` holds exactly the graph's nodes).
  - `test_explicit_convert_node_fixes_mismatch`: a fake convert node (`rgba` in, `hdr` out) between them: nothing disabled, `mismatches()` empty.
  - `test_insert_conversions`: with a fake converter set for the type, `insert_conversions(plan)` returns one node, the graph now holds `source → convert(auto-inserted) → sink`, and compiling again gives no mismatches; a second `insert_conversions` on the new plan returns nothing.
  - `test_insert_conversions_without_converter`: no converter set: nothing inserted, sink stays disabled.
  - `test_insert_conversions_stale_plan`: the mismatched wire was disconnected after the compile: nothing inserted.
  - `test_wrong_reported_type_disables_producer`: a fake on a `video-gpu` port reporting a `video-cpu` format is disabled.
- [ ] **Step 2: Run** `ctest -R test_graph_formats`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Resolve wire formats and insert conversion nodes`.

### Task 6: Subgraphs: repeat groups and the index node

**Files:**
- Create: `libknurbs/source/graph/subgraph.hpp`, `libknurbs/source/graph/subgraph.cpp`
- Modify: `libknurbs/source/graph/compiler.cpp`, `libknurbs/source/graph/core-nodes.cpp`
- Test: `libknurbs/tests/test_graph_repeat.cpp`

**Interfaces:**
- Consumes: Tasks 3 to 5; the graph file format of Task 12 is not needed yet (the subgraph is held as `data`, the same shape Task 12 will write, see below).
- Produces:
  - Core node type `com.xaymar.knurbs.graph.repeat`. Settings: `count` (int), `graph` (object: `nodes`, `wires` arrays as in Task 12), `inputs`, `outputs`, `carried`, `collect` (arrays of objects `{ "name", "node", "port", "type" }`; `carried` entries have `"input-node"`, `"input-port"`, `"output-node"`, `"output-port"`). Its ports: one input per `inputs` and `carried` entry, one output per `outputs` and `carried` entry, and one `video-list` output per `collect` entry.
  - Core node type `com.xaymar.knurbs.graph.index`: input `list` (`video-list`), output `out` (`video-gpu`). Settings: `index` (int, default 0), `mode` (`"absolute"`, `"iteration"`, `"reverse-iteration"`). In `iteration` mode the index is `repeat-iteration + index`; in `reverse-iteration` it is `repeat-count - 1 - repeat-iteration + index`.
  - Expansion (internal, `expand_subgraphs(...)`): before validation, the compiler unrolls every repeat node into `count` copies of its subgraph. Iteration `i`'s carried outputs feed iteration `i+1`'s carried inputs; iteration 0 takes the repeat node's carried inputs; the last iteration's carried outputs are the repeat node's carried outputs. Each copied node's settings get the reserved keys `repeat-iteration` and `repeat-count` (innermost group wins). Collected outputs become one internal collect node producing a `value_list` in iteration order. Expanded node and pin IDs are `uuid::derive(repeat node ID, "<iteration>/<inner ID>")`, so they are the same on every compile and instances survive recompiles.
  - Limits: `count < 1` or `count > compile_options::max_repeat_count`, or more than `max_steps` nodes after expansion, throw `error::invalid_argument` naming the repeat node. Nested repeat groups multiply.

- [ ] **Step 1: Write the failing tests** in `test_graph_repeat.cpp`:
  - `test_repeat_carried_chain`: repeat `count = 4` with one `fake_add{add=1}` carried in→out; source payload 10 → sink receives 14.
  - `test_repeat_collect_and_index`: collect the carried value after each iteration (list 11, 12, 13, 14); an index node `absolute 0` on that list gives 11; inside a second repeat (`count = 4`), an index node in `reverse-iteration` mode feeding a recording fake gives 14, 13, 12, 11 in iteration order (the bloom pattern from the spec).
  - `test_repeat_count_limits`: `count = 0` and `count = 65` throw `error::invalid_argument`; nested 64 × 64 throws for `max_steps`.
  - `test_repeat_ids_stable`: two compiles of the same graph give the same expanded IDs, and instances are reused.
  - `test_repeat_settings_keys`: a fake inside sees `repeat-iteration` 0..3 and `repeat-count` 4.
- [ ] **Step 2: Run** `ctest -R test_graph_repeat`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Expand repeat groups in the graph compiler`.

### Task 7: Clock roots and per-root schedules

**Files:**
- Modify: `libknurbs/source/graph/compiler.cpp`, `libknurbs/include/knurbs/graph/plan.hpp`
- Test: `libknurbs/tests/test_graph_schedule.cpp`

**Interfaces:**
- Consumes: Tasks 4 to 6.
- Produces:
  - `struct root_info { node_id node; rate r; };` and `plan::roots() const -> std::vector<root_info>` (enabled `clock_root` nodes, sorted by ID).
  - `plan::schedule(node_id root) const -> std::vector<node_id>`: the enabled nodes upstream of that root, in dependency order, with nodes upstream of a `breaks_cycles` node's input placed in a **deferred** section after the root itself. `plan::deferred_start(node_id root) const -> std::size_t` gives where that section starts.
  - `plan::independent_groups(node_id root) const -> std::vector<std::vector<node_id>>`: the schedule split into dependency levels (every node in a level depends only on earlier levels); the executor runs a level in parallel.

- [ ] **Step 1: Write the failing tests** in `test_graph_schedule.cpp`:
  - `test_roots_listed_with_rates`: sinks at 60 and 50 fps → two roots with those rates.
  - `test_schedule_only_upstream`: a branch that only feeds root B is absent from root A's schedule.
  - `test_deferred_section`: source → add → sink and add → previous-frame → mix → sink: previous-frame's upstream (`add`) is scheduled in the main section because the sink needs it; a node only reachable through previous-frame's input goes after `deferred_start`.
  - `test_independent_levels`: two sources each through an add into one mix: the levels are `{src1, src2}`, `{add1, add2}`, `{mix}`, `{sink}`.
- [ ] **Step 2: Run** `ctest -R test_graph_schedule`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Schedule graph plans per clock root`.

### Task 8: The executor: ticks, once per timestamp, fan-out

**Files:**
- Create: `libknurbs/include/knurbs/graph/executor.hpp`
- Create: `libknurbs/source/graph/executor-impl.hpp`, `libknurbs/source/graph/executor.cpp`, `libknurbs/source/graph/dispatch.hpp`
- Test: `libknurbs/tests/test_graph_executor.cpp`

**Interfaces:**
- Consumes: Tasks 4 to 7.
- Produces:
  - `class executor : public object`:
    - `struct options { std::uint32_t workers = 0; std::uint32_t history = 4; knurbs::move_only_function<void()> recompile_needed; };` In this task, a tick runs its schedule on the calling thread only and `workers` is ignored; Task 9 adds the workers.
    - `static ref<executor> create(ref<core> c, ref<instance_store> store, options opts);`
    - `void set_plan(ref<plan> p);` (takes effect at the start of the next `tick`; Task 11)
    - `void tick(node_id root, timestamp t);` runs root's schedule for time `t` on the calling thread plus workers, and returns when the root (and its deferred section) has run. Callable from several threads at once for different roots.
    - `value result(const endpoint& output, timestamp t) const;` (for tests and display sinks: the cached value, or the fallback value if absent)
    - `void stop() noexcept;` (joins workers; also on last release)
    - `struct node_timing { node_id node; std::uint64_t runs; std::int64_t last_ns; std::int64_t average_ns; std::int64_t max_ns; };` and `std::vector<node_timing> timings() const;` (`process` wall time per node, measured by the dispatch helper; `average_ns` is an exponential moving average with weight 1/16; the editor uses it to mark slow nodes)
  - Results are cached per node for its last `history` timestamps. A node already evaluated for `t` (by any root) is not evaluated again; a concurrent request for the same `(node, t)` waits for the one in progress (a per-entry state: `pending`, `running`, `done`).
  - Previous-frame: the executor stores, after each evaluation of the previous-frame node's input producer, that value; the previous-frame node's output at time `t` is the stored value from the producer's latest evaluation before `t`. The first tick and the first tick after its instance is recreated give the fallback value.
  - `dispatch.hpp`: `template<class F> auto dispatch(node_record_ref, F&& f)` used for every call into a node (catches, holds a ref, records disable; Task 10 fills in the disable path).

- [ ] **Step 1: Write the failing tests** in `test_graph_executor.cpp`:
  - `test_tick_runs_chain`: source → add(+5) → sink; after `tick(sink, 0)` the sink recorded payload `1 + 5`.
  - `test_fan_out_runs_once`: one source feeding two adds into a mix: the source's `process` count is 1 after one tick.
  - `test_two_roots_same_time_once`: 60 fps and 30 fps sinks share a source; ticking both roots at `tick_time({30,1},k)` for `k = 0..9` and the 60 fps root at all its tick times: the source ran 20 times (once per distinct timestamp), not 30.
  - `test_uneven_rates_get_own_runs`: 60 and 50 fps: over one second the source ran once per distinct timestamp in the union of both tick sets (110 − shared ones; compute the expected count in the test).
  - `test_concurrent_roots_same_time`: two threads tick two roots at the same `t` 1000 times with increasing `t`; the shared source's count equals the number of distinct `t`.
  - `test_previous_frame_feedback`: add(+1) fed by mix(source, previous-frame(add)): sink sees 1, 2, 3, … over ticks (fallback counted as 0).
  - `test_timings`: a `fake_wait` released after ~5 ms reports `runs == 1` and `last_ns >= 5'000'000`; a node that never ran isn't listed.
  - `test_result_history`: `result(out, t)` works for the last 4 timestamps and gives the fallback for an older one.
- [ ] **Step 2: Run** `ctest -R test_graph_executor`. Expected: FAIL.
- [ ] **Step 3: Implement.** No lock is held while `process` runs.
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Run graph plans tick by tick`.

### Task 9: Parallel branches

**Files:**
- Modify: `libknurbs/source/graph/executor.cpp`
- Test: `libknurbs/tests/test_graph_parallel.cpp`

**Interfaces:**
- Consumes: Task 8 (`independent_groups`, `executor::options::workers`).
- Produces: `options::workers` takes effect: 0 means `hardware_concurrency() - 1`, at least 1. Workers are `std::jthread`s named `knurbs-graph-<n>` (via `thread::set_current_name`). The nodes of one level of `independent_groups` run concurrently on the workers and the ticking thread; the next level starts when the previous one is done.

- [ ] **Step 1: Write the failing tests** in `test_graph_parallel.cpp`:
  - `test_independent_branches_overlap` (`workers = 2`): two `fake_wait` sources share a `std::latch(2)`; each counts down and then waits with a 5 s limit (`try_wait` loop) and records whether it timed out. One tick: neither timed out.
  - `test_dependent_nodes_ordered`: add's `process` sees the source's payload of the same tick (never the fallback) over 1000 ticks with `workers = 4`.
  - `test_concurrent_roots_same_time` from Task 8 runs again with `workers = 8` here, 10 000 iterations.
- [ ] **Step 2: Run** `ctest -R test_graph_parallel`. Expected: `test_independent_branches_overlap` FAILS (both waits time out, because Task 8 runs a tick serially).
- [ ] **Step 3: Implement** level-parallel execution.
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Run independent graph branches in parallel`.

### Task 10: Activity, keep-active and node failure

**Files:**
- Modify: `libknurbs/source/graph/executor.cpp`, `libknurbs/source/graph/dispatch.hpp`, `libknurbs/include/knurbs/graph/executor.hpp`
- Test: `libknurbs/tests/test_graph_activity.cpp`

**Interfaces:**
- Consumes: Tasks 8 and 9.
- Produces:
  - Activity per tick: starting from the root, the executor walks inputs backwards; for each node it asks `active_inputs(tick_info)` (empty = all connected) and only evaluates producers of those inputs. Inputs not active are absent from `process_context::inputs()`.
  - A node used by no root for longer than the period of the slowest root (`max over roots of tick_time(r,1)`) gets `deactivate()`, once; the next time it runs, `activate()` comes first. A node gets `activate()` before its first `process`.
  - Settings key `keep-active` (bool, read by the executor from every node's settings, default false): the node runs on every tick of every root it is structurally upstream of, even when activity skips it; its result is computed but not passed to inactive inputs.
  - Failure: a throwing `process`, `activate`, `update` or `output_formats` disables the node. Its outputs give the fallback value from then on, it is logged once at `level::error` as `"graph: node <id> (<type id>) disabled: <what>"`, and `executor::disabled() const -> std::vector<diagnostic>` lists it. `set_settings` on that node (a new plan with changed settings) re-enables it.

- [ ] **Step 1: Write the failing tests** in `test_graph_activity.cpp`:
  - `test_inactive_branch_not_run`: `fake_switch{pick=a}` over sources A and B: after 10 ticks B ran 0 times and A 10 times.
  - `test_switch_activates_and_deactivates`: switch to `b` (new plan with changed settings): B gets `activate` then `process`; after one slow-root period without use, A gets exactly one `deactivate`.
  - `test_keep_active_runs_when_hidden`: B with `keep-active = true` runs every tick while unpicked.
  - `test_throwing_node_disabled_once`: `fake_throw` between source and sink: 100 ticks complete, the sink gets fallback values, the log sink saw the disable message once, `disabled()` lists the node.
  - `test_reenable_on_settings_change`: set `throw = false` and recompile: the node runs again and leaves `disabled()`.
- [ ] **Step 2: Run** `ctest -R test_graph_activity`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Run only active graph nodes and disable failing ones`.

### Task 11: Plan swaps and format-change recompiles

**Files:**
- Modify: `libknurbs/source/graph/executor.cpp`
- Test: `libknurbs/tests/test_graph_swap.cpp`

**Interfaces:**
- Consumes: Tasks 8 to 10.
- Produces:
  - `set_plan` is atomic per tick: a `tick` that has started finishes on the plan it started with; the next tick of any root uses the newest plan. Instances of nodes that left the plan are deactivated (if active) and released on the core's destruction queue, never on a tick thread mid-tick.
  - `process_context::report_format_change()` marks the plan stale and calls `options::recompile_needed` once per stale plan, on a worker thread outside any executor lock. The caller (frontend, later a session object) recompiles and calls `set_plan`. Until then the node keeps running on the old plan.

- [ ] **Step 1: Write the failing tests** in `test_graph_swap.cpp`:
  - `test_swap_at_tick_boundary`: a `fake_wait` node blocks a tick; `set_plan` with a changed `fake_add` setting from another thread; release the wait; the blocked tick's sink value uses the old setting, the next tick the new one.
  - `test_state_carried_over`: `fake_source`'s counter keeps increasing across 50 swaps.
  - `test_removed_node_released_off_tick`: remove a node, swap, tick; its destructor ran on the destruction queue's thread (checked with `on_queue_thread()` recorded in the destructor).
  - `test_swap_stress` (threads): one thread ticks a 60 fps root 5 000 times, another edits `fake_add` settings and swaps plans 500 times; afterwards every recorded sink value equals `counter + add` for one of the settings that existed (no torn mix), and no tick saw a fallback from the add node.
  - `test_format_change_requests_recompile`: a fake source calls `report_format_change()` on tick 3: `recompile_needed` ran exactly once by tick 10 and the ticks kept producing values.
- [ ] **Step 2: Run** `ctest -R test_graph_swap`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Swap graph plans at tick boundaries`.

### Task 12: Graph file format (save and load)

**Files:**
- Create: `libknurbs/include/knurbs/graph/file.hpp`, `libknurbs/source/graph/file.cpp`
- Test: `libknurbs/tests/test_graph_file.cpp`

**Interfaces:**
- Consumes: Task 3; `knurbs::data`.
- Produces:
  - `ref<data> to_data(const snapshot&, const template_header& = {});`
  - `ref<graph> from_data(ref<core> c, const data& file);` (throws `error::invalid_argument` for a malformed file, `error::version_mismatch` for a newer `format`)
  - `struct template_header { std::string id; std::string name; std::string author; std::uint32_t version = 0; std::vector<exposed_port> inputs; std::vector<exposed_port> outputs; std::vector<exposed_parameter> parameters; };` with `struct exposed_port { std::string name; std::string type; pin_id target; };` and `struct exposed_parameter { std::string name; node_id node; std::string key; };` A root graph has an empty `id`.
  - `template_header read_header(const data& file);`
  - File shape (all keys lowercase, `data_array` holds only objects):

```json
{
  "format": 1,
  "id": "com.example.bloom", "name": "Bloom", "author": "…", "version": 3,
  "domain": "com.xaymar.knurbs.graph.pipeline",
  "inputs":  [{ "name": "in",  "type": "video-gpu", "pin": "0193…-…" }],
  "outputs": [{ "name": "out", "type": "video-gpu", "pin": "0193…-…" }],
  "parameters": [{ "name": "radius", "node": "0193…-…", "key": "radius" }],
  "nodes": [{ "id": "0193…-…", "type": "com.xaymar.knurbs.filter.blur", "type-version": 2, "settings": { },
             "slots": [{ "id": "0193…-…", "group": "layer", "settings": { } }],
             "pins":  [{ "id": "0193…-…", "slot": "0193…-…", "port": "video" },
                       { "id": "0193…-…", "port": "out" }] }],
  "wires": [{ "from": "0193…-…", "to": "0193…-…" }],
  "published": [{ "name": "cam-soft", "pin": "0193…-…" }]
}
```

  - IDs are canonical lowercase UUID strings. A pin names its port and, for a slot port, its slot; slots are listed in position order per group.
  - Loading runs `node_type::migrate(settings, saved type-version)` when the installed type's `version()` is newer, and keeps missing types as missing nodes with their settings and wires untouched. Saving a missing node writes back exactly what was loaded.

- [ ] **Step 1: Write the failing tests** in `test_graph_file.cpp`:
  - `test_round_trip`: build a graph with fan-out, a variadic group with slot settings, a grouped slot and a publication; `to_data` → JSON → `from_data` → `to_data` gives identical JSON.
  - `test_missing_type_round_trip`: a file with an unknown type loads, compiles with that node disabled, and saves back byte-identical JSON.
  - `test_migrate_called`: a fake type at `version() == 3` loading `type-version: 1` sees `migrate(settings, 1)` once.
  - `test_newer_format_rejected`: `format: 2` throws `error::version_mismatch`.
  - `test_malformed_rejected`: a wire naming a node ID that doesn't exist throws `error::invalid_argument`.
  - `test_node_ids_preserved`: node, slot and pin UUIDs in the file are the ones in the loaded graph; a node added afterwards gets a fresh UUIDv7 that differs from all of them.
- [ ] **Step 2: Run** `ctest -R test_graph_file`. Expected: FAIL.
- [ ] **Step 3: Implement.** `graph` gets an internal `add_node_with_id` used only by `from_data`.
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Save and load graphs`.

### Task 13: Templates: library, references and expansion

**Files:**
- Create: `libknurbs/include/knurbs/graph/templates.hpp`, `libknurbs/source/graph/templates.cpp`
- Modify: `libknurbs/source/graph/subgraph.cpp`, `libknurbs/source/graph/compiler.cpp`, `libknurbs/source/graph/core-nodes.cpp`
- Test: `libknurbs/tests/test_graph_templates.cpp`

**Interfaces:**
- Consumes: Tasks 6 and 12.
- Produces:
  - `class template_library : public object`: `static ref<template_library> create(ref<core>);` `void add_directory(const std::filesystem::path&);` (loads every `*.knurbs-graph.json`; files that fail to parse are logged and skipped) `void add(ref<data> file);` `std::vector<template_header> list() const;` `ref<data> find(std::string_view id, std::uint32_t version) const;` `ref<data> newest_compatible(std::string_view id, std::string_view signature) const;`
  - `std::string signature(const template_header&);` canonical text of the exposed interface: inputs and outputs as `name:type` sorted by name, then parameters sorted, joined with `;` and `|` (e.g. `"in:video|out:video|radius"`).
  - Template use is a node of type `com.xaymar.knurbs.graph.template` with settings `template-id`, `template-version`, `template-signature` and the exposed parameters by name. Its ports come from the header found in the library (`compile_options::templates`, `ref<template_library>`).
  - Resolution at compile (spec, Templates "Referenced, not copied"): use `newest_compatible(id, signature)`; if none is compatible, use `find(id, template-version)`; if neither exists, the node is disabled with `"missing template <id> <version>"` and keeps its wires.
  - Expansion reuses Task 6's subgraph inlining: exposed inputs and outputs map onto inner endpoints, exposed parameters overwrite the inner node's settings key. Expanded IDs are derived like repeat groups: `uuid::derive(template node ID, "<inner ID>")`.
  - `ref<data> export_collection(const snapshot&, const template_library&, const std::vector<std::string>& bundled_ids);` returns `{ "graph": <file>, "templates": [<file>, …] }` with every non-bundled template the graph uses (transitively); `void import_collection(const data&, template_library&)` adds them.

- [ ] **Step 1: Write the failing tests** in `test_graph_templates.cpp`:
  - `test_template_expands`: a template "plus-two" (two `fake_add{add=1}`) used between source and sink: sink sees `counter + 2`.
  - `test_parameter_override`: exposed parameter `amount` mapped to the first add's `add`; setting `amount = 5` gives `counter + 6`.
  - `test_newer_compatible_version_used`: library holds v1 and v2 with the same signature; a node saved with v1 runs v2.
  - `test_incompatible_version_keeps_saved`: v2 has an extra input; the node keeps running v1.
  - `test_missing_template_disabled_keeps_wires`: nothing in the library: node disabled with the message above; file round trip unchanged.
  - `test_export_packs_non_bundled`: a graph using a bundled and a user template; `export_collection` contains only the user template, including one it uses internally.
  - `test_nested_template_cycle_rejected`: template A uses B, B uses A: compile throws `error::invalid_argument` naming both IDs.
- [ ] **Step 2: Run** `ctest -R test_graph_templates`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** again. Expected: PASS.
- [ ] **Step 5: Commit** `libknurbs: Add graph templates`.

### Task 14: Documentation and CI

**Files:**
- Modify: `libknurbs/README.md` (graph runtime section: concepts, threading rules, which calls may run concurrently; any new C++23 library features used)
- Modify: `libknurbs/source/README.md` (the executor's locks and their levels)
- Test: the whole libknurbs suite

- [ ] **Step 1:** Write the README sections.
- [ ] **Step 2: Run** the full libknurbs suite on Linux (cloud) and Windows (Irkela, after asking the coordinator for a slot and taking `machine.lock`): `ctest --test-dir build -R "^test_" --output-on-failure`. Expected: all pass. Run `test_graph_swap` and `test_graph_parallel` 20 times in a row (`ctest -R "test_graph_(swap|parallel)" --repeat until-fail:20`). Expected: no failure.
- [ ] **Step 3: Commit** `libknurbs: Document the graph runtime`.

## Left out of this plan on purpose

Covered by later plans, per the spec's build order: the GPU lane, shader
graphs and the SPIR-V cache, real formats (layer 5), the upload, download and convert nodes, the audio lane, scene, transition, canvas, mixer and display
sink nodes, async source buffering, encoder and output nodes, the C API for
`knurbs::graph`, and both editors in knurbs-frontend.
