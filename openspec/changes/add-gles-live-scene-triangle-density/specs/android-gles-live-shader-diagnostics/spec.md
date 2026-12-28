## ADDED Requirements

### Requirement: Sample one original scene frame

The live agent SHALL collect original intercepted draws within one complete presentation interval bounded by successful swaps on the same selected EGL display, context and window surface. The request SHALL require inactive shader and texture overrides and SHALL NOT clear or install overrides. The agent SHALL associate the draw sample with an unmodified image read from the submitted EGL surface before the closing swap and SHALL NOT substitute a later image or an Android compositor screenshot. Probe draws SHALL use private resources without rasterization, avoid duplicating application side effects, restore application bindings, and allow each original draw and swap to proceed exactly once.

#### Scenario: Arm in the middle of a changing frame
- **WHEN** a request is armed between swaps and the fixture moves scene geometry and changes a baseline frame marker on each frame
- **THEN** the sample starts after the next successful swap on the selected surface, excludes draws before that boundary and after the closing swap, and the marker and measured geometry agree on which frame was sampled

#### Scenario: Presentation cannot pair with the sampled draws
- **WHEN** the sampled surface changes, the closing swap fails, or the baseline cannot be safely read
- **THEN** the request ends without a publishable scene-density result and does not merge draws from another presentation

#### Scenario: Overrides or conflicting work are active
- **WHEN** shader or texture overrides are active or pending, or another operation cannot coexist with the sample
- **THEN** the agent refuses to sample without changing active rules or textures; if original rendering cannot be verified through the sampled frame, the agent invalidates it

### Requirement: Bound and account for scene-density coverage

The scene-density action SHALL measure only original draws in explicitly selected scene targets/programs with verified baseline coordinate mappings. Exclusions SHALL override inclusions. Post-processing, HUD and auxiliary passes SHALL be excluded by the supplied scope, and work that cannot be isolated from them SHALL remain outside measured scope. The action SHALL NOT infer scene membership solely from a program ID, framebuffer number, or the size of a primitive. It SHALL bound draw observations, duplicate work, time spent waiting, readbacks, analysis and artifacts. It SHALL account for intercepted draws by exclusive outcome and disclose instrumentation limits, known and unknown geometry, reasons for exclusions and in-scope skips, and measured-over-observed-in-scope draw coverage. Drawing SHALL continue when a limit is reached.

#### Scenario: Geometry shares a program with post-processing and HUD
- **WHEN** an original program is used in an included scene target and excluded post-processing or HUD targets
- **THEN** only the scene-target draws contribute; the exclusions remain visible even though the program is shared and the baseline shows the normal post-processing and HUD

#### Scenario: A mixed pass cannot be selected reliably
- **WHEN** geometry and HUD share indistinguishable draw selectors and that mixed pass is omitted from the verified scope
- **THEN** its draws are reported outside the configured scope and the report does not present configured-scope coverage as whole-scene coverage

#### Scenario: Unsupported draws and exhausted budgets
- **WHEN** a sampled frame contains unsupported draws or reaches the work or detail cap
- **THEN** the action keeps original draws running, reports the affected counts and reasons (including truncated details), does not credit partly measured draws, and labels any usable result as partial

### Requirement: Attribute projected triangle-density hotspots to draws

The report SHALL count a triangle as subpixel only if its clipped, projected area in source framebuffer pixels is strictly between zero and one square pixel. Its denominator SHALL be the number of measured triangles with positive clipped projected area. Each subpixel triangle SHALL contribute once to each baseline-aligned tile with positive geometric overlap after applying the verified mapping. Each nonempty tile SHALL identify its contributing original draw ordinals and counts. The report SHALL rank measured draws by descending subpixel triangle count, breaking ties by original draw order, and SHALL report each draw's subpixel fraction separately (null when there are no positive-area projected triangles). Draws SHALL remain distinct even when they use the same program. The artifacts and CLI documentation SHALL label the measurement pre-rasterization and distinguish it from visible fragment coverage, overdraw and GPU cost.

#### Scenario: Two geometry draws use the same program
- **WHEN** one measured draw contains more subpixel triangles but a lower subpixel fraction than a second draw using the same program
- **THEN** both draws have separate ordinals, the first ranks higher by count, the fractions reflect their respective denominators, and any shared hotspot tile lists both original contributors and their counts

#### Scenario: An offscreen viewport maps onto the baseline
- **WHEN** a measured viewport has a nonzero origin and its source rectangle maps linearly into a different-sized baseline region
- **THEN** the one-square-pixel threshold uses source pixels, the overlay uses the mapped baseline coordinates, and the top-left tile totals agree with the contributing draw counts

#### Scenario: Empty and boundary geometry
- **WHEN** measured draws contain clipped-away or zero-area triangles, a positive-area triangle smaller than a pixel, and a triangle of exactly one square pixel
- **THEN** only positive projected areas contribute to the denominator, only areas strictly below one square pixel contribute to the numerator, and a tile touched only at its boundary does not receive a hit
