## ADDED Requirements

### Requirement: Live color and custom stage controls
The live diagnostics CLI SHALL expose the agent's supported palette size, rule limit, color controls, custom stages and protocol version. It SHALL validate color and strength values and accept a single file-backed custom stage for an explicit full program identity. It SHALL check the agent's protocol before sending a request.

#### Scenario: Use a larger palette
- **WHEN** the host applies an ordered set of program IDs with distinct slots and requests a screenshot
- **THEN** the receipt and screenshot record preserve the order, slot and effective color of each rule

#### Scenario: Use a custom stage from a file
- **WHEN** the host supplies one readable vertex or fragment override for an explicit full program identity
- **THEN** the CLI submits the bounded source as a custom rule and records its digest without including its source in stdout or screenshot records

#### Scenario: Reject a mismatched protocol
- **WHEN** the host and agent use different live diagnostics protocol versions
- **THEN** the command fails explicitly before any rule is applied

### Requirement: Inspect a live program before editing a stage
The CLI SHALL accept a full program identity and save its original retained shader sources and interface in the session directory. The receipt SHALL identify reflected fragment outputs, sampler names and types, and the vertex outputs and fragment inputs declared in the source. It SHALL include declared names, types, array sizes and explicit locations and report unknown or implicit locations as null. It SHALL report unavailable source or reflection explicitly. Inspection SHALL NOT install replacements or change existing rules.

#### Scenario: Inspect a program with several sampler types
- **WHEN** a program in the live inventory is inspected and its original stage sources are retained
- **THEN** the CLI reports the output, sampler and varying names and saves complete GLSL for editing

#### Scenario: Inspect textures while a shader replacement is active
- **WHEN** the selected live program draws with a replacement active and draw interception is available
- **THEN** the inspection reports the original sampler bindings, effective executable bindings and the rule generation without withdrawing the replacement

#### Scenario: Export a selected live texture preview
- **WHEN** the host requests a supported bound color texture subresource
- **THEN** the CLI saves a bounded PNG sampled on the device and records the selected sampler and subresource

### Requirement: Page observed live draw coverage
The live inventory SHALL preserve the identity, draw counts and last observed frame of programs that drew during the session independently of the replacement cache. It SHALL provide a paged snapshot, report coverage omissions, and support filtering by observed draw history, recent presentation intervals and absence from the ordinary first page.

#### Scenario: Discover a program whose cache entry was evicted
- **WHEN** a program has drawn and its replacement-cache entry is later evicted
- **THEN** a drawn inventory includes its history and any resolved source digest

#### Scenario: Continue a bounded listing
- **WHEN** the host follows a cursor from an inventory response
- **THEN** the CLI returns the next page from the same snapshot or reports that the snapshot has expired

## MODIFIED Requirements

### Requirement: Live shader diagnostics actions
The CLI SHALL provide live inventory, shader rule application and clearing, status, screenshot, triangle density, program and texture inspection, and texture override actions for an open GLES session. Each action SHALL return one JSON receipt or error and validate the session, device, process and agent capabilities before sending a request.

#### Scenario: List programs
- **WHEN** the host requests the ordinary live inventory
- **THEN** the result reports recent observed activity with identities and available source metadata without installing replacements

#### Scenario: Write a searchable inventory page
- **WHEN** the host supplies `--inventory-file` to `live-list`
- **THEN** the CLI saves one inventory page under the session and returns its path, row count, summary and next cursor when available

#### Scenario: Apply a rule file
- **WHEN** the host supplies a valid ordered rule file
- **THEN** the CLI returns the accepted rules and any compilation or link failures

#### Scenario: Clear shader rules
- **WHEN** the host clears live shader rules
- **THEN** the CLI returns the status with zero active shader replacements

#### Scenario: Screenshot while a view is active
- **WHEN** the host requests a screenshot
- **THEN** the CLI writes the image and its rule and counter record under the session

#### Scenario: Sample live triangle density
- **WHEN** the host requests a supported matching direct draw with a full program identity
- **THEN** the CLI returns the heatmap, sample positions and counts

#### Scenario: Live triangle density is unavailable
- **WHEN** the agent lacks density support or the draw cannot be sampled safely
- **THEN** the CLI reports `missing_capability` or `density_unavailable` respectively

#### Scenario: Reject a malformed rule file
- **WHEN** the rule file is unreadable, exceeds its size limit, names an unknown view, or supplies source outside a custom rule
- **THEN** the CLI exits with usage error code 2 before contacting the device

#### Scenario: Session is not open
- **WHEN** a live action targets a stopped or restored session, or a different device
- **THEN** the CLI reports `no_session` or `wrong_device`

#### Scenario: Application was restarted
- **WHEN** the application no longer runs with the session's agent
- **THEN** the CLI reports `app_not_running` and retains the recovery journal

#### Scenario: Agent lacks the required live capability
- **WHEN** the session agent does not support the requested live protocol or feature
- **THEN** the CLI reports `missing_capability` before sending a request

#### Scenario: Cancellation
- **WHEN** a live action is cancelled while waiting for its response
- **THEN** the CLI exits with code 5 and leaves the session open
