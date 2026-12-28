## ADDED Requirements

### Requirement: Live one-frame scene density action

The CLI SHALL expose `capture android-gles live-scene-density` for an open session and `doctor gles --operation live_scene_triangle_density` for the independent agent capability. The action SHALL require a bounded, versioned scene-scope file for the current session and support a validated tile size. It SHALL validate input, session identity, agent protocol and the required draw and presentation hooks before arming. It SHALL return one JSON receipt or error and preserve the existing `live-density --identity` behavior.

#### Scenario: Discover scene density separately from the single-draw probe
- **WHEN** the configured agent supports only the single-draw density protocol, or the running session lacks the required draw or presentation coverage
- **THEN** the applicable scene-density query or action reports `missing_capability` without arming a sample or silently running the single-draw probe

#### Scenario: Reject an invalid scene scope
- **WHEN** the scope is absent, malformed, unbounded, names inconsistent contexts or declares conflicting mappings, or the tile size is outside the supported range
- **THEN** the CLI returns a usage error before sending a request to the agent

#### Scenario: Publish matching artifacts with coverage
- **WHEN** a complete presentation interval has a verified baseline and at least one measured draw
- **THEN** the CLI publishes the baseline PNG, a baseline-aligned overlay PNG with a numeric count scale in the accompanying report, and a versioned JSON report under the session directory as one logical result; all artifacts reference the same sample and the receipt distinguishes complete configured-scope coverage from partial coverage

#### Scenario: No usable same-frame result
- **WHEN** no draw can be measured, a verified baseline is unavailable, or an override conflict invalidates original rendering
- **THEN** the CLI returns `density_unavailable` with known coverage or a reason, preserves existing overrides, and publishes no heatmap or substitute screenshot

#### Scenario: Cancel the request or reject invalid artifacts
- **WHEN** a request is cancelled or its frame metadata, readback lengths or sample IDs fail validation
- **THEN** the CLI returns the applicable error, leaves the session open if the application is still running, and does not publish a partial artifact set
