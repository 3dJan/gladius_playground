# Gladius Release Notes

## Version 1.2.14 (Unreleased)

### Features

- **Desktop Design Agent surface comments**: In Preview, enable **Pick / Comment**, hover to
  preview the contributing graph nodes, and click a surface to pin it. Stage the comment in the
  Design Agent composer, use **Preview Cross-section** to review the image, then send explicitly.
  The context includes the hit point,
  graph instances, and generated snippet locations where available. A cross-section image is
  included when the selected model accepts images and reference images are allowed in privacy
  settings. Picks require a settled, unclipped preview of a supported implicit graph.
  For matching graphs authored from snippets, the context groups contributing nodes by original
  statement and function instance, and includes the call site's location when it is available.
  With a surface pinned, hover over a node's type label in the graph to inspect its evaluated
  inputs, outputs, and shape sensitivities for each shown function instance.
  Open **Coordinate Probe** on the Graph tab to inspect a point in world millimetres and
  read the translucency channel when the graph provides it.
  Developers with OpenCL and WebGPU available can run **Run Surface Inspection GPU Parity** to
  compare CPU fields and normals with both render backends on sphere, scalar/vector math, dense
  RGBA image, beam BVH, pure-BVH, voxel-accelerated, fast-winding and NanoVDB mesh fixtures.
  With OpenVDB enabled, it also compares sparse VDB images, voxel-accelerated beam lattices and
  NanoVDB meshes against OpenCL, including a genuine preflight-rejected NanoVDB fallback.
  The task checks trigonometric, inverse trigonometric, hyperbolic, exponential and logarithmic
  functions, powers, fractional math, selection, interpolation, modulo operations, and matrix
  arithmetic on both backends, plus inverse transforms on OpenCL.
  Mesh inspection uses WebGPU's mesh BVH or OpenCL's **PureBVH**, **VoxelAccelerated**,
  **FastWindingNumber** and **NanoVDB** methods. OpenCL voxel inspection uses the renderer's
  prepared grid and does not report a normal at voxel boundaries. OpenCL fast-winding inspection
  mirrors the renderer's far-field shortcut and winding sign and uses the sign cache only after it
  is ready. NanoVDB inspection mirrors the renderer's near/far face-index dispatch and follows the
  renderer's BVH fallback when NanoVDB is preflight-rejected or fails to build.
  OpenCL inspection supports nonsingular `Inverse` inputs; the WebGPU renderer does not support
  the node. [The signature and backend contract](docs/design_agent_surface_inspection.md)
  documents accepted signatures, intentional backend differences and test evidence.
  On Linux, [the GDB allocation check](gladius/tests/check_surface_allocations.gdb) detects
  heap allocations during valid prepared evaluation, including dense and sparse image, beam,
  BVH, voxel, fast-winding and NanoVDB paths. The **Run Surface Inspection Allocation Check**
  task runs the selected prepared evaluator tests. From the built unit-test directory, run:
  ```sh
  GLIBC_TUNABLES=glibc.rtld.optional_static_tls=32768 \
    gdb --batch -nx -x "$(git rev-parse --show-toplevel)/gladius/tests/check_surface_allocations.gdb" \
    --args ./gladius_test \
    '--gtest_filter=InstrumentedCpuVisitor.EvaluateInstrumented_RepeatedFunction_SeparatesInstances:InstrumentedCpuVisitor.EvaluateTrace_DenseImageStack_UsesDetachedRGBAAndAlphaGradient:InstrumentedCpuVisitor.EvaluateAcceptedSignatureMatrix_MatchesExpectedValues:InstrumentedCpuVisitor.EvaluateTrace_MeshSnapshotPreservesSignedAndUnsignedDistance:InstrumentedCpuVisitor.EvaluateTrace_MeshFastWindingNumberUsesPreparedSnapshot:InstrumentedCpuVisitor.EvaluateTrace_MeshNanoVdbUsesPreparedSnapshot:InstrumentedCpuVisitor.EvaluateTrace_VdbImageUsesDetachedGridAndTrilinearPartials:InstrumentedCpuVisitor.EvaluateTrace_BeamLatticeUsesDetachedCapsTaperAndBalls'
  ```
  `inspect_surface_point` and `measure_wall_thickness` inspect the current preview in millimetres;
  the thickness tool reports the nearest measured exit along the inward normal and nearby
  directions, not the model's global minimum.
  `scan_wall_thickness` samples a bounded grid and reports its coverage and thinnest measured
  points; it cannot certify unsampled areas.
- **Design Agent vision capability discovery**: when a provider's model-list protocol omits vision
  modalities, Gladius tries the alternate supported listing protocol and matches the result back to
  the configured model ID. Manual vision overrides survive model refreshes; if neither protocol
  reports capability, image inputs stay disabled until vision is explicitly enabled.
- **Design Agent workflow panel**: the Design Agent now lives in one dockable side panel instead of
  three separate windows. A vertical workflow tree shows the five design phases (Understand,
  Decompose, Explore, Develop, Validate) as circles on one continuous line, and each phase expands
  in place to show the artifacts it actually produced: requirements, the design structure,
  alternatives and system configurations with real previews, planning tasks, and validation.
  Measured evaluator results are shown separately from unverified agent claims, the prompt and agent
  status stay pinned at the bottom of the panel, and the former verbose logs moved into collapsible
  "Activity log" / "Developer diagnostics" sections. A run can now be paused and resumed between
  agent steps.
- **Design Agent prompt card**: the prompt field, the "Clear session" action, the
  model and fallback pickers and the send action now sit inside a single rounded card with a
  focus-highlighted border, the way modern chat composers look. An empty field shows the
  placeholder "What do you want to build?", send is an icon button, "Attach image" and
  "Paste image" are icon buttons in the card's toolbar, and the pickers stay usable at half the
  previous panel width by wrapping onto a second toolbar row instead of shrinking. The status line
  and the pause / stop / settings controls stay above the card, and the footer height is measured
  from its contents instead of being hard coded. While no provider or model is configured yet, the
  card reserves the extra toolbar row its "Setup Provider Wizard" button needs, so that button is
  always visible instead of being cut off at the card's bottom edge.
- **Large Design Agent prompts**: the Design Agent prompt field is no longer limited to ~2000
  characters and two visible lines. It now grows with the text up to ten lines, `Ctrl/Cmd+Enter`
  sends (plain `Enter` inserts a newline), a maximize button opens a resizable
  "Agent Prompt Editor" window bound to the same draft, and dropping a `.txt`/`.md` file onto the
  window appends its contents as prompt instructions (desktop only).
- **Smooth window resize experience**: Eliminated flicker and clearing of rendered content during window resize operations. The viewport now preserves the displayed 3D scene during manual resize, maximize/restore, and multi-monitor transitions, providing a more professional and polished user experience.
- **Compact layout for phones and small windows**: Gladius now detects a phone-sized or touch-driven surface (a small viewport area or a coarse pointer) and switches to a compact layout: the Design Agent panel takes the whole main space, the preview and graph start hidden, and the top bar carries one toggle per window that swaps the window owning the main space. Touch targets grow to a 44 px floor, shortcut hints disappear, keyboard-only chrome is hidden, and browser page scrolling / pinch-zoom is suppressed over the canvas. Two fingers drive camera pan and pinch dolly on the web build; one finger still orbits. The realtime raymarch preview defaults to off on a compact surface because phone-class GPUs cannot keep up - it can still be enabled per preview. Settings ▸ Appearance ▸ "Layout mode" forces Auto / Desktop / Compact, and `?layout=compact|desktop|auto` (web) or `GLADIUS_LAYOUT` (desktop) overrides it for a single run.

- **Design Agent failure reporting**: an agent run that ended without a result is now explained
  instead of silently going quiet. A model turn that returned neither text nor a tool call (a local
  endpoint spending its whole output budget on hidden reasoning, for example) used to be treated as
  "the agent is done": the run reported success with an empty document and no message. The loop now
  retries such a turn twice and then reports a classified error in the status line, pointing at the
  setting that fixes it. Turns cut off at the model output limit get the split-your-snippets hint
  even when no tool call followed them.
- **Design Agent provider retries**: when a provider call fails for a transient reason (network or
  timeout failure, HTTP 5xx, HTTP 429 rate limit), the Design Agent now retries that provider a
  configurable number of times at a fixed delay before moving on to the next provider in the chain.
  Settings ▸ Design Agent exposes **Provider retries**, **Retry delay** and **Empty answer retries**
  (how often a model turn that answered nothing is nudged before the run is reported as failed).
  Each attempt is shown in the status line ("Retry 2/3: OpenAI Main (HTTP 503 …)") and the final
  error names how many attempts were made. If the whole run still fails, a **Retry** button appears
  above the prompt card and resumes the failed request with the same prompt and attachments — the
  draft stays in the card, so a fix (new key, different model) can be applied and applied before
  retrying. In **Work autonomously** mode the run retries itself instead of waiting for the click:
  a failed run is resumed automatically (up to three times per failure streak), and when the
  context window overflows an unattended run walks a larger shrinking ladder and folds the dropped
  history into the rolling summary before each retry, so a long local-model session keeps going
  without supervision.
- **Design Agent per-request tunables**: the settings section now exposes **Max output tokens**,
  **Thinking tokens** (hidden-reasoning budget), **Request timeout** and **Prompt cache** breakpoints
  (Auto / None / Tools / All), persisted with the other agent settings and applied to every provider
  profile. The interactive defaults were raised to 8192 output tokens, a 1024 token thinking cap and a
  600 s request timeout — matching what the design-agent benchmark runs with — replacing the old
  4096 / uncapped reasoning / 120 s combination that produced truncated and empty answers on local models.
- **API keys for the browser build via the password manager**: Gladius Web can now use an AI provider
  without storing its API key anywhere. The key is entered into a real HTML username/password form
  layered over the canvas, so browsers and password managers recognise it and can save and autofill
  it, while Gladius keeps it in Wasm memory only and loses it on reload. Each provider profile has a
  stable credential identity (`gladius-<profile>`), shown in the settings row, and an API key is now
  structurally incapable of entering `settings.json`, the agent session, a 3MF sidecar or a log line:
  the persistent provider profile no longer has a key field at all. Desktop credential handling is
  unchanged (OS keychain, edited in the settings field). Setup is no longer a dead end with zero
  providers configured - the setup wizard and "+ Profile" are always reachable. See
  `docs/web-api-credentials.md`.
- **Reference images from a file, a URL or the clipboard**: the Design Agent prompt now offers three
  ways to attach a reference image - the image button opens the platform's file chooser, a new link
  button opens an inline "attach image from URL" field with its own Fetch / Cancel action, and
  `Ctrl/Cmd+V` (or the paste button) attaches the clipboard image. On the web build all three work:
  the file chooser is the browser's native one and the URL is downloaded by the page, so the "Attach
  image" button is no longer a silent no-op there. Every path enforces the same rules (PNG, JPEG or
  WebP, at most 8 MB, format taken from the bytes rather than the filename), dropped images are
  attached to the prompt instead of being rejected, and JPEG/WebP previews now decode on every
  platform.

### Improvements

- **Design Agent with SubQ**: SubQ's model listing does not report image modalities, so SubQ
  Savant and Snap models are now recognised as vision-capable from their known model families.
  Their Chat Completions endpoint also rejects every sampling temperature except `1`, so
  requests to SubQ models now send `temperature: 1` instead of the generic default and no
  longer fail with `400 unsupported_value` when images are enabled.
- **Design Agent conversation section**: the transcript is no longer a flat list of `[Agent] ...`
  lines at the window margin. Each turn gets a role chip on the rail column and its text on the same
  content column the phase artifacts above use, so it reads as a continuation of the workflow;
  consecutive turns of one speaker no longer repeat their role line, tool traces are muted and cut
  short, a long answer is truncated with an explicit "Show N earlier turns" row instead of scrolling
  away, clicking a cut-off turn expands the transcript, and the section stays visible with a hint
  before the first turn exists. Set `GLADIUS_AGENT_DEMO` (desktop) or `?agentDemo=1` (web) to review
  the panel with an example session and no AI provider configured.
- **Design Agent provider failures are now readable**: a failed provider call no longer surfaces a raw
  transport string or vendor JSON. Failures are classified into actionable cases - missing or invalid
  API key, model not found, rate limited, out of quota, unreachable endpoint, timeout, malformed or
  empty response, and provider not configured - each with a one line summary and what to do about it
  (for example "Add the API key in Settings and try again"). The original provider text is still kept
  in "Developer diagnostics" for debugging.
- **No OpenRouter provider or models by default**: Gladius no longer seeds an `openrouter_default`
  provider profile or fetches its model list on first run. Providers and their models are added
  explicitly in Settings, and an empty provider now shows which step is missing instead of failing
  silently. Sending a prompt without a usable provider or model is refused before the draft is
  consumed, with a link straight to the provider settings.
- **Unanswered agent questions stay visible**: when the agent answers with a question instead of
  running a tool, the reply is pinned in a card above the prompt instead of being buried in the
  collapsed activity log. The card offers Continue (answer for this step) and Autonomous (switch to
  autonomous mode and keep going), the status line reports that the agent is waiting for a reply, and
  the current workflow phase is marked as needing attention.
- **Autonomy mode is visible in the panel**: the footer status line now carries a chip showing the
  active mode - Ask frequently, Ask at major decisions, or Work autonomously. Clicking it opens the
  three modes, and the choice is saved with the rest of the Design Agent settings. The chip is a
  quiet bordered label in the regular text colour rather than accent-coloured text, so it reads as a
  setting and not as a warning next to the status line.
- **Signal colours are now used consistently**: red text means one thing only - something failed and
  needs a fix. Blocked actions ("cannot delete, this is referenced"), missing or degraded states
  ("no 3MF model loaded", "NanoVDB is currently degraded"), and input hints are amber instead, and
  what the app is doing right now stays blue. The theme accent is a selection mark (borders, bands,
  active nodes) and is no longer used to colour text, so the transcript role lines, the
  "Required"/"Optional" labels, the "Show N earlier turns" row and the send icon read as ordinary
  text. The palette and the rules live in one header (`src/ui/SignalColors.h`) that all views share
  instead of each hard coding its own red.
- Removed the "Start fresh" control from the Design Agent. Resetting the design is what New Document
  does, and clearing the conversation is what "Clear session" does, so the extra toggle (and its
  mid-run template reseed) only caused accidental loss of work.
- **Design without manufacturing constraints**: a new `unconstrained-default` rule set covers
  concept designs that are not aimed at a machine yet. Every DfAM rule ships disabled, so no rule
  can block `finish_design`, and the slice-based printability analysis is skipped entirely instead of
  being measured and then ignored - geometry, bounding box, interface and visual gates still run.
  Select it from the Manufacturing rules panel or with `set_manufacturing_process` and
  `process: "unconstrained"`; `check_printability` reports `analysisSkipped` so an unmeasured model is
  never mistaken for a clean one.
- Added minimum viewport dimension validation to prevent edge cases with very small window sizes
- MCP server over HTTP is now documented and wired up for agents: `.mcp.json` exposes a `gladius`
  `type: "http"` entry alongside the `gladius-stdio` fallback, VS Code tasks start the HTTP server
  (UI or headless), the protocol docs describe the real routes (`POST /`, `GET /health`) and method
  allow-list, and new HTTP transport tests cover the routing, CORS preflight and stop semantics

## Version 1.2.13

### Features

- Improved slice view
  - Automatic view adjustments
  - Rulers

### Bug Fixes

- Fixing issues in the app initialization
