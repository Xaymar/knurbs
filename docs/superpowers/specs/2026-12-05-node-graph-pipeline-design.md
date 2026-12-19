# The node graph as the Knurbs core

Status: design in review. Requested by Xaymar on 2026-12-05. It changes
layers 5 to 8 of the C++ core design
(`2026-11-22-libknurbs-cpp-core-design.md`), none of which has been built yet.

## Intent and why

Streaming software has a fixed pipeline: sources, then a filter chain per
source, then scenes, then one video mix, then encoders and outputs. Knurbs
replaces that with a node graph, and the graph *is* the core: video, audio,
encoders and outputs all live in it. This is meant to be what sets Knurbs apart
(Xaymar, 2026-12-05).

The reasons, in Xaymar's words and examples:

- **libobs renders by design in a faulty way.** Every consumer pulls a new
  render of the whole tree, so everything renders again for every view. And
  how a source renders depends on who is pulling: a source can end up
  rendering in an HDR context only because the preview it is drawn into is
  HDR. You never know how something renders.
- **Blur and bloom need third-party plugins today**, because they need loops
  (repeated passes) and blending with a side-chain input (a second input next
  to the main one). A filter chain can express neither.
- **Unlimited individual copies of a source**, each with a completely
  different filter chain, are only possible with StreamFX today.
- **Users should be able to build their own filters and shaders** in the
  graph: visual programming that works the same on every platform.
- **Graphs are shareable**, like templates, so "plugins" can be made of graph
  nodes alone and run in the node graph.

In short, in Xaymar's words (2026-12-05): Knurbs needs a 3D "game" engine that
can render at arbitrary frame rates, with proper scene trees, and a node graph
on top.

## Goals

- One graph runtime in libknurbs that is the whole media pipeline: capture,
  processing, compositing, canvases, audio, encoding and outputs are all
  nodes, connected by typed wires.
- Every node is evaluated at most once per tick, however many consumers it
  has. Results are shared, reference-counted frames.
- Every wire has one known format, fixed when the graph is compiled. A
  consumer never changes how its inputs render. Every conversion, whether
  between formats or between CPU and GPU memory, is an explicit node in the
  graph (Xaymar, 2026-12-05). Nothing is converted behind the user's back.
- Loops (a bounded number of repeated passes), multiple inputs per node and
  fan-out (one output feeding any number of inputs) are ordinary graph
  features, so blur, bloom and source copies need no plugin.
- A shader graph level: per-pixel nodes that compile into one GPU program,
  usable as a node in the pipeline graph. Built-in effects use the same
  mechanism.
- Graphs can be saved as templates: shareable files with exposed inputs,
  outputs and parameters, used as a single node in another graph.
- Parts of the graph that don't depend on each other run in parallel (Xaymar,
  2026-12-05), within the project rule that only one thread submits to a
  `VkQueue`.
- The frontend keeps the everyday scene workflow: graphs define which sources
  exist, and the scene editor only composites them (Xaymar, 2026-12-05).

## Non-goals

- Triggers, automation and animation are not built in the first version. The
  design reserves a control wire type for them (see Control wires), so they
  can be added without reshaping the graph.
- A marketplace or download service for templates.
- Native code in templates. A template is data made of node types that
  already exist. (Sandboxed Luau script nodes come later; see Scripting.)
- Scripting in the first release. Luau follows after v1 as a bundled plugin.
- OBS plugin compatibility (still handled by containerization, as in the core
  design).

## Anti-goals (a failure even if it works)

- Any node rendered twice in one tick because two things consume it.
- A node's output format or colour handling that depends on who consumes it.
- A graph editor drawn over hidden fixed-function machinery, where the graph
  shown is not what actually runs.
- Casual users forced into the graph editor to put a webcam in a corner.
- An unbounded loop, or a cycle the compiler can't order, reaching the
  executor.
- Two threads submitting to the same `VkQueue`.
- A shared template that can run native code without the user installing a
  plugin.

## Constraints

Everything in the C++ core design still holds: C++23, the `knurbs::`
namespaces used like directories, intrusive `ref<T>`, exceptions in C++ and
result codes in C, the Vulkan-only RHI, and frames that carry complete
metadata with all conversion done by the core (here: by core conversion node
types that sit visibly in the graph). In particular:

- **Plugins will run out of process** through datapath (about 80 µs per round
  trip, 64 KiB per message, bulk data as exported handles). Node interfaces
  must be coarse (one call per node per tick) and proxyable.
- **One submit thread per `VkQueue`** (project rule, 2026-11-21).
- **Naming:** node type IDs and template IDs are reverse-DNS
  (`com.xaymar.knurbs.filter.blur`), lowercase, `-` or `.` only. Port names
  and parameter keys follow the same rule.
- **Pre-1.0:** the registry and interfaces in PR #19 can still be reshaped,
  because the ABI promise only starts at libknurbs 1.0.

## Approaches considered

1. **One graph runtime as the core (chosen).** Typed wires (video, audio,
   encoded packets, control values). Every feature is a node type that
   plugins register. A compiler turns the user's graph into an execution plan,
   and an executor runs that plan on a GPU lane, an audio lane and a CPU job
   pool. One model for everything, and it replaces layers 5 to 8 of the core
   design before they are written.
2. **Separate graphs per domain.** A render graph for video, a separate audio
   graph, and a fixed encode and output stage, bridged at the seams. Each part
   is simpler to schedule, but routing across domains (a canvas into an
   encoder, audio tied to one copy of a source) would cross the seams, which
   breaks the idea of one graph, and users would have three models to learn.
3. **The object model of the core design with a graph editor on top.** Source,
   filter and scene objects stay, and the graph editor only creates and links
   them. It is the smallest change to the existing design, but underneath it
   is still pull rendering, which is the thing this design exists to remove.

Chosen by Xaymar: **1** (2026-12-05).

## Design

### Concepts

- **Graph:** a set of nodes and wires. A Knurbs session has one root graph.
  Templates are graphs too.
- **Node:** an instance of a node type, with settings (`knurbs::data`), named
  input ports, named output ports and private state. Node types come from the
  core, from plugins and from templates.
- **Port:** typed. An output port may feed any number of input ports
  (fan-out). An input port takes at most one wire; nodes that take a variable
  number of inputs (scene, mixer) declare a *port list* that grows as wires
  are attached.
- **Wire types:**
  - `video-gpu`: a reference-counted GPU frame plus its full format
    descriptor.
  - `video-cpu`: a reference-counted frame in system memory (software
    decoders, some capture APIs, software encoders), with the same
    descriptor.
  - `list.X`: an ordered list of values of any other wire type X, such as
    `list.video-gpu` or `list.audio` (see Lists).
  - `audio`: a block of planar float samples on the core audio clock, with
    channel layout and sample rate.
  - `packets`: encoded packets plus codec parameters (encoder to output).
  - `control`: reserved for typed values and events (see Control wires). Not
    built in the first version.
- **Published output:** any output port can be published under a name. Published
  video outputs are what the scene editor calls *sources*.

### Explicit conversions

Some nodes produce or need video in system memory, others on the GPU, and
formats differ between nodes. Every such transition is explicit (Xaymar,
2026-12-05), because a hidden cost turns into user complaints about why
Knurbs isn't fast:

- `video-cpu` and `video-gpu` are different types, so a CPU output can't be
  wired into a GPU input. An **upload** node turns `video-cpu` into
  `video-gpu`, and a **download** node turns `video-gpu` into `video-cpu`
  (with settings such as asynchronous readback at one frame of latency).
- A **convert** node changes a format: pixel format, bit depth, colour space,
  transfer, range, alpha mode, size, or mip generation. There is one convert
  node type per side (CPU and GPU), and the core implements both, so
  conversion is still done the same way everywhere.
- **They are inserted automatically, but never hidden** (Xaymar, 2026-12-05).
  When the user connects incompatible ports, the graph itself inserts the
  upload, download or convert node as an ordinary node on that wire, where
  the user sees it and can change or remove it. This happens in the core's
  graph model, not in the editor, so every frontend and every loaded file
  behaves the same. Type mismatches (CPU against GPU) are fixed at connect
  time. Format mismatches are only known once formats are resolved, so after a
  compile the graph inserts a convert node for each mismatch it reports and
  compiles again. A runtime format change that creates a new mismatch is
  handled the same way.
- The compiler itself never inserts anything into the plan. A mismatch that
  can't be fixed (no converter for that pair) disables the consumer, with a
  diagnostic naming both formats.
- Nodes that don't care where their video lives (a switch, a muxer, a
  pass-through) type their ports with a type variable constrained to the
  class `video`, which holds both types.
- **Expensive nodes are marked** (Xaymar, 2026-12-05), with a ⚠️ in the graph
  editor, the way After Effects marks slow effects. Node types declare a cost
  hint (upload, download, CPU format conversion, CPU-side processing) with a
  short reason, and the executor measures each node's time per tick, so the
  editor can also mark nodes that turn out slow on the user's machine.
- Adding a source to a scene in one step goes through the same insertion,
  so the simple path stays simple and still shows what happens.
- **Explicit doesn't mean slower.** When a GPU convert node feeds a GPU node
  whose work is a shader pass, the compiler may fuse the conversion into that
  pass (sampling and converting in one go). The node stays in the graph, and
  the compiled view shows the fusion.

### One generic graph, several domains

The node graph itself is generic (Xaymar, 2026-12-05). The pipeline graph, the
shader graph and later the control graph are **domains** on top of one graph
model. Each domain supplies its own port types (pipeline: `video-gpu`,
`video-cpu`, `audio`,
`packets`, ...; shader: `int`, `float`, `half`, vectors, textures, ...). The
model, type checking, cycle checks and the file format exist once.

- **Single or multiple inputs.** A node declares whether a port takes one
  wire or a variable number. Variable ports come in **slot groups**: every
  slot of a group has all the group's ports, so linked ports are added and
  removed together (Xaymar, 2026-12-05). A scene layer is a slot with a
  `video` and an `audio` input; a transition has exactly two such slots.
  Scenes and transitions are the first users, but any node type can use them.
- **Same type only.** Ports can be typed by a type variable with a
  constraint instead of a fixed type. Xaymar's example: a shader Add node takes
  any number of operands of one numeric type (`half`, `float`, `double`,
  `char`, `short`, `int`, `long`, ...), all the same, and adds them as one
  `a + b + c + ...` chain. The first wire fixes the type for all operands and
  the result.

### What the old features become

| libobs concept | In the graph |
|----------------|--------------|
| Source (capture, media, text, browser) | A node with only output ports (video and/or audio) |
| Filter chain | A chain of nodes, or one template node |
| Source copy with other filters | A second wire from the same output into a different chain |
| Scene, group, nested scene | A **scene node**: a 3D scene with a port list of layers (each a video input with an optional audio input), one composited video output and one audio output (Xaymar, 2026-12-05). Scene outputs feed back into the graph like any output. See The scene node |
| Transition, studio mode | A **transition node** with two scene-shaped inputs (video and audio each) and one video and one audio output; it crossfades the audio along with the picture. Studio mode drives the preview and program inputs |
| Canvas (video mix) | A **canvas node**: a sink with its own clock, frame rate, resolution and format |
| Audio mixer track | A **mixer node**: a port list of audio inputs with per-input gain, one audio output |
| Monitoring | A monitoring sink node on any audio wire |
| Encoder | A node with a video or audio input and a `packets` output |
| Output (stream, recording) | A sink node with `packets` inputs |
| Preview, projector | A display sink attached to any GPU video wire, through a convert node the frontend adds when the formats differ |

### The scene node

A scene is a real 3D scene, not a flat painter's list (Xaymar, 2026-12-05).
Each input is a layer: a published source drawn as a textured quad, with a
transform (position, rotation, scale in 3D), crop, opacity and blend mode.
Each layer has one of three modes (Xaymar, 2026-12-05):

- **Perspective:** the layer's 3D transform is projected through the scene's
  perspective camera.
- **Orthographic:** the same 3D transform, projected through an orthographic
  camera with the same view.
- **Planar (2D):** the old way: drawn in painter's order (layer list order),
  with a 2D transform only.

Perspective and orthographic layers have an optional **ignore depth** setting
(Xaymar, 2026-12-05): the layer neither tests nor writes depth, so it draws
over what is behind it in list order even when its 3D position is further away.

How the modes combine (my call):

- The layer list is ordered. Consecutive 3D layers (perspective or
  orthographic) form a 3D group that is rendered with a depth buffer among
  themselves. Planar layers are composited in list order before and after such
  groups. So a planar overlay at the top of the list always stays on top, and
  a planar background at the bottom always stays behind.
- The default camera is set up so that a layer with an identity transform at
  depth 0 looks pixel-identical in all three modes. Switching a layer's mode
  doesn't make it jump, and plain 2D scenes need no camera setup.
- The camera can be moved and turned: position, orientation, field of view
  (perspective) and extent (orthographic) are scene settings, editable in the
  scene editor, and later drivable by control wires for animation. Xaymar
  isn't sure yet how far a movable camera should go (2026-12-05); settings
  cost little and keep the door open.
- The scene is a list (a tree, see below) of scene objects with a kind, so
  new kinds can be added later without changing the node or the file format.
- **Frustum culling from the start** (users may expect a real 3D scene
  builder, Xaymar, 2026-12-05). Every scene object has bounds. Objects outside
  the camera's view aren't drawn, and a culled layer counts as not visible for
  activity: its source and everything upstream of it don't run that tick, and
  its audio is gated the same way as for a hidden layer. Culling is per tick and
  costs no recompile.
- **Scene trees** (Xaymar, 2026-12-05): scene objects form a proper tree.
  Groups have their own transforms, and children inherit them. Culling, depth
  sorting and activity work on the tree. Groups are part of the first version,
  because nested transforms are hard to add to a flat list later.
- **The full 3D scene builder is part of the first version** (Xaymar,
  2026-12-05: everything is needed for the first version, so people never get
  used to something that is later taken away). Object kinds in the first
  version: layers, groups, meshes (loaded by a pipeline node, like images),
  lights and extra cameras.
  Materials are shader graphs whose inputs include the surface attributes, so a
  material uses the same editor, the same requirements and the same cache as a
  filter. A layer is then simply a quad with a built-in material that shows
  its source. Occlusion culling, shadows and level of detail may be added
  later. Adding is fine; the rule is only that nothing in the first version is
  taken away later.
- Within a 3D group, opaque layers are depth-tested. Layers that blend
  (opacity below 1, alpha, a non-normal blend mode) are drawn after them,
  sorted back to front by depth. Transparent layers that intersect each other
  can't be ordered exactly by sorting. Order-independent transparency can
  replace the sort later without changing the node.

**Blending must work properly**, unlike in libobs (Xaymar, 2026-12-05). My
calls:

- A scene composites in a **linear-light working space** at 16-bit float per
  channel, with premultiplied alpha. Layer inputs take frames in that
  working format, so each source reaches the scene through a convert node
  (the scene editor adds it when the source is added). The output stays in
  the working format, and a convert node in front of a canvas or encoder
  encodes it once. Blend modes and opacity are defined in that space, so results
  don't depend on the input formats. SDR and HDR inputs mix correctly.
- A scene has its own resolution and colour primaries (scene settings, the
  canvas's by default when it is created from a canvas). Consumers that need
  another size or format get it through a convert node on their side.
  A scene that has to look different on two canvases (landscape and portrait,
  say) is two scenes sharing the same published sources.

### Audio follows scenes

Audio follows scenes, as streamers expect (Xaymar, 2026-12-05). Each scene
layer can carry the audio of its source next to the video. The scene node mixes
the audio of its visible layers into its audio output, so a source's audio is
heard only while its layer is visible in the scene that is live. Nested scenes
pass their audio up the same way, and the transition node crossfades audio
along with the picture. Anyone who wants fixed routing (a microphone that is
always on, say) wires that audio straight to a mixer instead, past the scenes.

### Activity: what runs

A node runs only when its result reaches a sink that is active this tick (my
call). Scene layers that are hidden, a transition's idle input at 0% or 100%,
and scenes that nothing on a canvas, preview or projector uses don't run.
Activity is computed per tick from cheap runtime state in the plan (layer
visibility, transition progress, which scene feeds program and preview), not
by recompiling, so a scene switch costs nothing extra. Node instances get
`activate` and `deactivate` notifications, so a browser source can refresh or
media can restart the way users expect. A node can be marked **keep active**
(a capture that is slow to start, for example), and then it runs whenever its
plan does, even when nothing shows it. A scene the frontend is *preparing* for a
switch is active in the same way until the switch completes or is cancelled
(see Readiness).

### Compilation: from graph to plan

The user edits the graph. The core compiles it into an immutable **plan**, off
the real-time threads, and swaps the new plan in at a tick boundary. Node
instances and their state carry over from the old plan to the new one when
the node still exists, so editing one corner of the graph doesn't restart a
capture elsewhere.

The compiler:

1. **Validates** types, required inputs and cycles. A cycle is only legal if it
   passes through a *previous-frame* node (see Feedback); anything else is
   rejected with an error that names the nodes in the cycle.
2. **Resolves formats.** Each node type declares, from its settings and input
   formats, the formats it accepts and the format each output produces (for
   example "same as input", or "the canvas format"). Formats propagate from
   sources to sinks. Where an output's format doesn't match what a consumer
   accepts, the consumer is disabled with a diagnostic (see Explicit
   conversions). Every conversion is a node the user can see, so "how does
   this render?" always has an answer.
3. **Expands loops** into a fixed sequence of passes (see Loops).
4. **Fuses shader graphs** into GPU programs (see Shader graphs), using cached
   SPIR-V where it exists.
5. **Assigns rates.** Each canvas, and each audio sink, is a clock root. A node
   runs at the rate of the fastest clock root downstream of it. When the
   slower rates divide it evenly (60 and 30), a slower consumer takes the
   result for its own tick time, so the node still runs once per 60 fps tick,
   never twice. When they don't (60 and 50, or 60 and 59.94), picking the
   nearest earlier result would judder, so the node also runs at the other
   root's tick times. The rule is: a node runs at most once per distinct
   timestamp. My call. Source-paced clock roots and irregular sources are
   covered in Timing and readiness.
6. **Orders and partitions** the work: a dependency order per lane, with the
   independent branches marked so the executor can run them in parallel.

A format change at runtime (a camera switching resolution, an async source
changing HDR mode) triggers a recompile of the affected part and a swap at the
next tick boundary. Wires never silently change format mid-plan.

### Execution

- **Ticks.** Each clock root ticks on the one core clock (monotonic
  nanoseconds) from the core design, so all canvases and audio stay in sync.
  On a tick, the executor runs the part of the plan that feeds that root and
  hasn't already run for this time.
- **Async sources** (cameras, media players, capture cards, game and display
  capture) produce frames on their own threads into a small timestamped
  buffer. On a tick, their node outputs the frame for the tick time as
  defined in Timing and readiness, so audio and video from the same source
  stay aligned.
- **GPU lane.** Worker threads record command buffers for independent
  branches in parallel. One submit thread per `VkQueue` takes the recorded
  work in plan order, with timeline semaphores between dependent work. Where
  the device has an async compute queue, independent branches may go there,
  again with one submit thread for that queue.
- **Audio lane.** A real-time thread with no locks or allocations on its hot
  path runs core audio nodes block by block on the core audio clock. The block
  size is the builder's call. Plugin audio nodes don't run on the real-time
  thread: they run on the CPU job pool one block ahead, with that block of
  added latency, so a slow or out-of-process plugin can't stall the mix (my
  call).
- **Nodes on both lanes** (a media source with audio and video, an audio
  visualiser): `process` is called once per video tick with every audio block
  since the previous call, and returns its audio blocks and its frame
  together. A node with only audio ports is called once per audio block, or
  once per batch of blocks when it runs out of process (the batch size is the
  builder's call).
- **CPU job pool.** Encoders, CPU-side nodes and plugin calls that are not
  GPU recording run on a job pool, ordered by plan dependencies.
- **Results** are reference-counted frames, sample blocks and packet lists.
  An output's result lives until every consumer of that tick has taken it, and
  then returns to a pool.
- **Errors.** A node that throws or whose plugin process dies is disabled and
  logged, as in the core design. Its outputs then carry a defined fallback
  (a transparent frame, silence, no packets) so the rest of the graph keeps
  running, and the node shows an error state in the editor.

### Timing and readiness

Amendment requested by Xaymar on 2026-12-19. The overall goal (Xaymar,
2026-12-19) is several outputs running side by side, each with its own scenes,
frame rate and audio streams. Three cases must work (Xaymar, 2026-12-19):

- direct one-frame-in, one-frame-out recording of display or game capture;
- recording and streaming at a fixed frame rate;
- streaming to several outputs with different frame rates at once.

On top of that, sources that deliver frames irregularly (game capture, display
capture of a VRR monitor, variable-rate media) must not break any of these,
and a scene can only be switched to once everything in it is loaded and ready
to play.

#### Clock roots

Every canvas is a clock root of one of two kinds (Xaymar, 2026-12-19):

- **Fixed-rate** ("ticking"): ticks at its frame rate on the core clock, as in
  Compilation step 5. Used for streaming and fixed-rate recording. Several
  fixed-rate canvases at different rates run side by side.
- **Source-paced** ("non-ticking"): has no rate of its own. Its setting names
  one *pacing node* upstream of it, a capture node that reports per-frame
  capture times. The canvas ticks once for every new frame that node
  delivers, at that frame's capture time. Everything feeding the canvas is
  evaluated at those times, so a capture-to-encoder branch is an exact 1:1
  copy, and a branch with overlays or a webcam still works because those are
  sampled at the game's frame times. The encoder receives real per-frame
  timestamps and writes a variable-rate file, so a source-paced canvas suits
  recording, not streaming services that expect a fixed rate.

The compiler rejects a source-paced canvas whose pacing node is not upstream
of it or does not report capture times, with a diagnostic naming both.
Audio sinks keep their own clock on the core audio clock; video frame rates
never change audio timing, so each output's audio (its scenes' audio plus any
mixers wired to it) needs nothing new.

#### Sharing nodes across clock roots

The rule from Compilation step 5 stands for every kind of root: a node runs at
most once per distinct timestamp. A game capture feeding a 1:1 recording and a
60 fps stream is captured once; each frame is evaluated once for the 1:1 branch
and the stream samples it at its own tick times. Nodes that can be evaluated
at any moment (scenes, 3D, transitions, generated content) are rendered exactly
at each tick time. Captured nodes can't invent frames, so they answer with a
sample, as below.

The earlier "slower consumers take the newest earlier result" note is
replaced by this rule: evenly dividing rates reuse a result because the
timestamps coincide, not because a nearby result is close enough.

#### Irregular sources

Every frame from a capture or async source carries its capture time on the
core clock. On a tick at time *t*, the node outputs the newest frame captured
at or before *t − d*, where *d* is a per-source delay setting. The delay
absorbs uneven arrival (a frame captured just before *t* but delivered just
after it); its default is the builder's call, at most one frame interval of
the source.

- **No new frame since the last tick:** a fixed-rate canvas repeats the last
  frame (Xaymar, 2026-12-19). The repeated frame is flagged *unchanged*, so
  any node whose inputs are all unchanged and that has no time-dependent
  state reuses its previous result instead of running again (my call). This
  saves GPU time when a game drops from 60 to 30 fps.
- **Source-paced canvas:** no frame means no tick, so the recording simply
  has a gap until the game delivers again (Xaymar, 2026-12-19). Audio keeps
  running.
- **Frame blending** between the two neighbouring frames is available only as
  an explicit node, marked ⚠️ as expensive (my call). Nothing blends behind
  the user's back.

#### Readiness

Every node instance reports a state: **loading**, **ready** or **failed**
(my call on the names). Sources that open a device, load media or start a
browser report loading until their first usable output; most nodes are ready
as soon as they are created. A failed node counts as ready for switching,
because it already shows its defined fallback and must not block a switch
forever.

Readiness flows along wires: a node's *upstream readiness* is ready only when
it and everything feeding it is ready. The transition node sees the upstream
readiness of its target input (my call: readiness travels with the data, so no
separate wire is needed and control wires stay out of v1).

**Switching** (Xaymar, 2026-12-19, option "wait until ready"):

1. When the user switches scenes, the frontend first *prepares* the target:
   its branch becomes active without being shown (as with keep active), so its
   sources start loading. In studio mode the preview scene is already active,
   so it is usually prepared before the switch.
2. The transition waits and starts by itself once the target is ready.
3. If the target is not ready after a timeout (5 s by default, adjustable;
   my call), the transition starts anyway and the frontend shows which
   node held it up.

**Video transitions with a hold segment** (Xaymar, 2026-12-19): a video
(stinger-style) transition can mark a segment of its clip to loop while the
target is not ready. It plays up to the segment, repeats the segment until its
target input reports ready, then plays out the rest. Transitions without a
hold segment simply wait before starting, as above. The clip reaches the
transition node as an ordinary input wired from a media node, and the
segment's loop-in and loop-out points are settings of the transition node (my
call), so the graph editor shows exactly what the transition plays and what
it is waiting for.

### Loops

A **repeat group** is a subgraph with a repeat count N (a setting). It has
inputs, outputs, and *carried* ports: the value of a carried output after
iteration i is the value of the matching carried input in iteration i+1. The
iteration index is available inside the group as a value. N is fixed when the
plan is compiled, so a changed N means a recompile, and every loop has a known
length before it runs. A hard upper limit on N, and on the total passes in a
plan, protects against mistakes; the values are the builder's call.

A repeat group can also *collect* an output of every iteration into a
list, and a *get* node picks one item out of a list. That covers the
bloom pattern: a repeat group downsamples N times and collects every level,
and a second repeat group upsamples N times, blending each step with the
matching collected level as a side-chain input.

### Lists

Decided by Xaymar on 2026-12-05, replacing the earlier `video-list` type.
Lists work like arrays in Unreal Blueprint or Unity Visual Scripting: any
wire type can be made into a list.

- Every domain has, for each of its wire types X, a list type `list.X`.
  Lists of lists do not exist in the first version.
- A port can be declared as a list of a type variable, so one node works for
  lists of any type; the element side and the list side bind the same
  variable.
- A list's length is known when the plan is compiled: every list comes from
  a fixed number of slots or a fixed repeat count. This keeps plans static
  and memory predictable.
- Lists are never bridged automatically. A list of `video-cpu` does not
  connect to a list of `video-gpu`; the user converts items explicitly.
- Core list nodes: *make list* (variadic items), *collect* (from a repeat
  group), *get* (an index, absolute or relative to the repeat iteration,
  also in reverse), *length* (a control value) and *concat* (joins lists of
  the same type).
- Execution wires (explicit control flow, as in Blueprint) are not part of
  the first version. Data dependencies already order the graph; whether
  they would help loops is to be seen once the editor exists.

### Feedback

A **previous-frame** node outputs whatever its input held at the previous tick
of its rate. It is the only way to close a cycle, which makes effects such as
trails and temporal smoothing possible without unbounded loops. On the first
tick and after a recompile, it outputs a defined empty value.

### Shader graphs

The pipeline graph passes whole frames between nodes. A **shader graph** works
one level lower: its nodes are per-pixel operations (maths, colour
operations, sampling an input at an offset or at given coordinates, blend
modes, time, resolution, parameters). A shader graph has video inputs, scalar
and colour parameters, and one or more video outputs, and it appears in the
pipeline graph as a single node.

When the plan is compiled, each shader graph is turned into generated shader
source, compiled to SPIR-V and cached by a hash of the graph and the compiler
version. Generated code never reaches the user, and neither does any shader
language, so a shader graph works the same on every platform. My call:
generate GLSL compute shaders and compile with glslang, which the Vulkan
backend already uses. The cache lives in the local (non-roaming) data folder.

#### Resources and bindings

A shader graph doesn't know what it will be given. It states **requirements**
for what has to be bound, and the compiler satisfies them (Xaymar,
2026-12-05). How that works (my calls):

- **Textures only come in through ports.** A shader graph never loads files
  or reaches into the core. Every texture it reads is an input port, bound
  from a `video-gpu` wire in the pipeline graph. Loading an image, a LUT or a
  noise texture is a pipeline node (*image file*, *LUT file*, *generated
  noise*), whose output is wired in like any other frame. This keeps a shader
  graph a pure function of its inputs, so it can be cached, shared and run
  out of process.
- **Input requirements.** Each texture input declares what it needs: a value
  type (colour, a single channel, vector data), precision (8-bit is enough or
  float is needed), whether it needs alpha, a colour space (linear light,
  which is the default, or "as is" for data such as depth or motion), mip
  levels, and sampler state (filtering, wrap mode). The compiler binds the
  incoming frame when it meets them. When it doesn't, the shader graph node is
  disabled until a convert node in front of that port (which
  the graph inserts automatically) fixes it. The compiler may fuse that
  convert node into the shader pass.
- **Output requirements.** Each output port declares how its size and format
  are chosen: the same as a named input, a scale of it (for downsampling in a
  repeat group), a fixed size, or a parameter, plus a format class (colour,
  HDR colour, data). The compiler picks the real image format and allocates
  it from the frame pool.
- **Scratch textures.** A shader graph that needs an intermediate result
  inside itself (a separable blur's horizontal pass, for example) declares an
  internal texture with the same size and format rules. The compiler splits
  the graph into passes at that point. To the outside it stays one node.
- **What shader nodes can do with a texture:** sample it filtered at any
  coordinate, load an exact texel, query its size and mip count, gather, and
  read a mip level. Each output is written once per output pixel. Scattered
  writes, shared memory and atomics are not available, because they can't be
  generated safely from a node graph.
- **Parameters** (numbers, colours, vectors, toggles) are a uniform block
  generated from the graph's parameter list. Later, control wires drive them.

#### Control flow, and no hand-written shader code

There is **no code node** for hand-written shader source: too risky, graphs
only (Xaymar, 2026-12-05). Instead, shader graphs have the control structures
that hand-written code would be used for (Xaymar, 2026-12-05):

- **if / else:** a branch node with a condition, whose two sub-graphs produce
  the same outputs.
- **for:** a loop node with a start, end and step, a loop index, and carried
  values (like a repeat group, but per pixel inside one shader).
- **while:** a loop node with a condition on its carried values.

Every loop has an iteration cap (a setting with a hard maximum), and the
generated code always enforces it, so no graph can loop forever and hang the
GPU. A `while` without a user-set cap gets the default cap. Loop bounds that
are known when the plan is compiled let the compiler unroll; other loops stay
dynamic.

The built-in effects (colour correction, crop, blur, bloom, sharpen and so on)
ship as templates made of shader graphs and repeat groups wherever that is
fast enough, instead of as hand-written plugin code. That puts the shader
graph to use from the start and gives users working examples to open and
change.

### Templates

A **template** is a saved graph with exposed inputs, outputs and parameters.
It is used as a single node, and it can be opened to see and edit its inside
(Xaymar, 2026-12-05: "like templates so plugins can run in the node graph").

- **File format:** JSON through `knurbs::data`, with a format version at the
  top and the type version of every node inside. The format is stable and
  versioned from the first release, because people will share these files.
  Each node type can migrate its own settings across its type versions.
- **Identity:** a reverse-DNS template ID, a display name, an author and a
  template version.
- **Safety:** a template contains only node type IDs, settings and wires. A
  template made only of core node types can't run native code. A template that
  needs a plugin's node type names it, and the node shows as missing (with its
  wires kept) until that plugin is installed.
- **Referenced, not copied** (Xaymar, 2026-12-05): a graph that uses a
  template stores its ID and version, not a copy of its contents, so updating
  a template reaches every graph that uses it. A newer template version with
  the same ID is used when it is compatible (same exposed ports and
  parameters); otherwise the graph keeps the version it was saved with, if it
  is still installed, and shows the node as missing if it isn't. Exporting a
  scene collection to share it packs in the non-bundled templates it uses, and
  importing installs them.
- **Locations:** templates are loaded from a user template folder and from
  bundled templates. How they are installed beyond copying the file is the
  frontend's call.

### Control wires (reserved)

`control` wires will carry typed values (numbers, booleans, colours, strings)
and events (a hotkey press, a scene switch, a timer, a value from a plugin).
Any node setting will be able to take a control wire instead of a fixed value,
which is how animation, triggers and automation will be built. The first
version only reserves the wire type and the rule that settings are
addressable by key, so that adding them later doesn't change the node
interface. My call.

### Scripting with Luau (after v1)

Some people will expect to script things, and the language is Luau (Xaymar,
2026-12-05). It ships **after the first release, as a bundled plugin** (Xaymar,
2026-12-05), in line with the plan that the first release has no scripting.
The design makes room for it now:

- The plugin registers a **script node** type. Its settings hold the Luau
  source and its declared ports. Its ports are `control` wires (values and
  events in, values and events out), so a script drives node settings, scene
  object transforms, the camera, transitions and outputs through the same wires
  that animation and triggers use.
- A script never touches frames or GPU resources. Per-pixel work belongs in
  shader graphs; scripts decide *what happens*, not *how pixels look*.
- Scripts run on the CPU job pool, once per tick of their rate or once per
  incoming event, each in its own Luau sandbox with no file, network or OS
  access unless the user grants it. Each call gets a time budget; a script that
  runs over is stopped and the node shows an error. That makes a script node
  in a shared template much safer than native code.
- Control wires (reserved in the first version) are therefore a precondition
  for scripting, and should be built before or together with the Luau plugin.

### Plugins and node types

The `type` interface in the PR #19 registry gains a `node` kind. The planned
`source_type`, `filter_type`, `transition_type`, `encoder_type` and
`output_type` interfaces are replaced by one **`knurbs::node_type`**:

- It describes the node type: ID, name, category (source, filter, scene,
  encoder, output, ... used for menus only), properties and defaults.
- Given settings and input formats, it declares its ports and its output
  formats (the compiler calls this; it must be cheap and side-effect free).
- It creates a per-instance object (`knurbs::node_instance`, itself a
  `knurbs::object`) with one coarse call per tick, `process`, that receives
  every input of the tick and returns every output. GPU nodes receive frames
  as exported images plus semaphores, as the core design requires for
  out-of-process plugins.
- `service` stays a separate registry kind, because services aren't nodes.

Since the ABI promise starts at 1.0, the `type_kind` enum in PR #19 can be
reshaped. My call is to append `node` and remove the per-kind values that
nothing implements yet, before 1.0.

An out-of-process plugin node costs one round trip per tick (about 80 µs). A
chain of plugin nodes adds up, which is one more reason built-in effects are
templates that run in the core.

### Frontend

The frontend design (Qt Widgets, Qt Advanced Docking System) gains two
editors (Xaymar, 2026-12-05):

- **Graph editor:** shows the root graph, templates and shader graphs. Wires
  show their resolved format, automatically inserted conversion nodes are
  marked as such, and a toggle shows the compiled view with fused passes. Any wire can be inspected with a thumbnail or a
  meter. Publishing an output gives it the name that scenes use.
- **Scene editor:** the familiar preview plus layer list. It edits one scene
  node: which published sources it composites, with position, scale, crop,
  blend mode and order. A user who only builds scenes never opens the graph
  editor.

The source list shows the published outputs. Adding a "Webcam" from the source
list creates the capture node and publishes its output in one step, so the
simple path stays simple. Studio mode, projectors and the preview are display
sinks and the transition node, driven by the frontend. The node editor widget
itself (an existing Qt node editor library or our own) is the builder's call.

### Persistence

A scene collection becomes the root graph, saved in the template file format
(a root graph is a template without exposed ports). The one-time OBS importer
(frontend work, already planned) maps scenes, sources and filter chains onto
nodes using the table above.

### Effect on the C++ core design

- Layers 1 to 4 (foundation, data, registry and modules, GPU) are unchanged,
  apart from the `node` registry kind.
- Layer 5 (frames and formats) is unchanged and becomes more important: the
  format descriptor is what wires carry and what the compiler resolves.
- Layers 6 to 8 are replaced by the graph runtime and node types:
  6. **Graph runtime:** graph model, compiler, plan, executor, CPU lane,
     repeat groups, feedback and templates, tested with fake CPU nodes.
  7. **GPU and audio lanes:** the GPU lane with per-queue submit threads,
     shader graphs and the SPIR-V cache, upload, download and convert nodes,
     the scene,
     transition, canvas and display sink nodes; the audio lane with the mixer
     and monitoring nodes.
  8. **Encoding and outputs as nodes:** encoder and output node types (with the
     patent notice still added by the registry to every encoder node type), and
     the service registry.
- The core design's layers section is updated to point here.

### Build order

The first release contains everything in this design except control wires
and Luau, so that nothing users get used to is taken away later (Xaymar,
2026-12-05). That includes shader graphs with control flow, templates, and the
full 3D scene builder.

My call for the internal order: the first implementation plan covers only
layer 6 (the graph runtime on fake nodes), because the compiler and executor
are the riskiest part and need no GPU. Each later layer gets its own plan.
Internal milestones (not releases): graph and scene editors with capture,
scene, canvas, encoder and output nodes; then shader graphs and templates;
then the 3D object kinds and materials. Control wires and the Luau plugin
follow after v1.

### Testing

- **Compiler:** format resolution and mismatch diagnostics, cycle detection,
  repeat group expansion and rate assignment, all on fake node types without a
  GPU.
- **Executor:** every node runs at most once per tick (counted by fake nodes),
  fan-out, multi-rate canvases (60 with 50 and 30, plus a source-paced
  canvas fed by a fake capture with jittered frame times: one evaluation per
  distinct timestamp, repeats and gaps as specified, unchanged-frame reuse),
  readiness propagation and switch waiting with timeout, plan swaps while running (threaded stress
  test), node failure fallback.
- **GPU:** headless image tests of shader graphs and built-in templates against
  reference images, on Windows and Linux.
- **Templates:** round-trip save and load, migration across node type
  versions, missing node types.
- **Audio:** real-time lane tests checking that the hot path doesn't allocate
  (debug build hook).

## Decided by Xaymar

- A node graph replaces the fixed-function pipeline, as Knurbs' main
  differentiator (2026-12-05).
- The graph is the core and covers everything: video, audio, encoding and
  outputs (2026-12-05).
- Users can build their own filters and shaders in the graph (2026-12-05).
- Parts of the graph that don't touch each other run in parallel (2026-12-05).
- Graphs define which sources exist; the scene is only compositing
  (2026-12-05).
- A scene is just another node: inputs go in, one composited frame comes out
  (2026-12-05).
- Graphs are shareable as templates, so "plugins" can run in the node graph
  (2026-12-05).
- Audio follows scenes: scene and transition nodes carry audio (2026-12-05).
- Graphs reference templates by ID and version instead of copying them
  (2026-12-05).
- One generic node graph with domains; single or variadic ports; linked ports
  that grow and shrink together; same-type-only ports (2026-12-05).
- CPU and GPU video are explicit separate types with upload and download
  nodes, and format conversions are explicit nodes too. They are inserted
  automatically when incompatible nodes are connected, but never hidden
  (2026-12-05).
- Knurbs is a 3D engine rendering at arbitrary frame rates, with proper scene
  trees and a node graph on top (2026-12-05).
- Scripting uses Luau, shipped after v1 as a bundled plugin (2026-12-05).
- No hand-written shader code node; shader graphs get if, for and while
  instead (2026-12-05).
- The full 3D scene builder (meshes, lights, cameras, materials) is in the
  first version; nothing shipped is taken away later (2026-12-05).
- The scene node is a real 3D scene with perspective, orthographic and planar
  (2D painter's order) layers; the 3D modes have an optional ignore-depth
  setting; blending must work properly (2026-12-05).
- Approach 1: one graph runtime as the core (2026-12-05).
- Overall goal: several outputs, each with its own scenes, frame rate and
  audio streams (2026-12-19).
- Supported cases: 1:1 recording of display or game capture, fixed-rate
  recording and streaming, and several outputs at different frame rates
  (2026-12-19).
- Fixed-rate ("ticking") canvases repeat the last frame when a source has no
  new one; source-paced ("non-ticking") canvases leave a gap (2026-12-19).
- A switch to a scene that isn't ready waits until it is ready; video
  transitions can loop a segment while they wait (2026-12-19).

## My calls (open to correction)

- Convert nodes may be fused into the next shader pass by the compiler.
- Nodes run at the times of every clock root downstream of them, at most once
  per distinct timestamp (replaces "slower consumers take the newest earlier
  result", 2026-12-19).
- Repeat groups with a compile-time count, generic lists and a get node,
  for bloom-style mip chains.
- The previous-frame node as the only way to close a cycle.
- Shader graphs generate GLSL, compiled with glslang and cached as SPIR-V.
- Built-in effects ship as templates where fast enough.
- Control wires reserved now, built later; settings addressable by key.
- One `node_type` interface replacing the per-kind plugin interfaces; a
  `node` registry kind.
- A scene collection is saved as a root graph in the template format.
- Plan swaps at tick boundaries, with node state carried over.
- Nodes only run when an active sink uses them, with per-tick activity and a
  keep-active option.
- A node runs at most once per distinct timestamp; rates that don't divide
  evenly get their own evaluations rather than judder.
- Plugin audio nodes run one block ahead on the job pool, not on the real-time
  thread.
- Iteration caps on every shader loop, enforced in generated code.
- Materials are shader graphs; a layer is a quad with a built-in material.
- How planar and 3D layers combine (3D groups in list order), the default
  camera, and back-to-front sorting of transparent 3D layers.
- Scenes composite in linear light at 16-bit float with premultiplied alpha,
  at the scene's own resolution and primaries.
- Unchanged frames let nodes with unchanged inputs and no time-dependent
  state reuse their previous result.
- Frame blending only as an explicit ⚠️ node.
- Readiness states loading, ready and failed; failed counts as ready for
  switching; readiness travels with the data rather than on a control wire.
- Switch timeout of 5 s by default, after which the transition starts anyway
  and names the node that held it up.
- Hold-segment loop points are transition node settings.

## Left to the builder

- The audio block size and the audio lane's buffering.
- Limits on repeat counts and passes per plan.
- The node editor widget (existing library or our own).
- The exact set of shader graph nodes in the first version.
- Whether an async compute queue is used in the first version.
- Result pooling and memory budgets for frames.
- The default per-source delay for irregular sources.
- How a node declares that it has time-dependent state (and so can't reuse
  its result on unchanged inputs).

## Risks

- **Scope.** This turns layers 6 to 8 into a graph runtime and adds a shader
  compiler, a 3D scene renderer and two editors, all needed for the first
  release. Layer 6 can be built and tested on fake nodes
  before any GPU work, so the riskiest part (the compiler and executor) is
  proven early.
- **Out-of-process chains.** Each plugin node costs a round trip per tick, so
  long chains of plugin nodes add latency. Mitigated by built-in effects as
  templates.
- **Shader compile time.** Compiling a shader graph takes time on the first
  use. Mitigated by the SPIR-V cache and by compiling off the real-time
  threads; the old plan keeps running until the new one is ready.
- **Usability.** The graph must not leak into the simple path. The scene editor
  and one-step "add source" are the guard; they need testing with people who
  have never seen a node editor.
