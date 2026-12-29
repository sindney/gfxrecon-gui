## MODIFIED Requirements

### Requirement: Cached upstream optimization for replay

For Vulkan captures the application SHALL use a compatible configured gfxrecon-optimize tool to prepare a derived replay copy by default. Inspection, shader extraction and selection identities SHALL remain based on the original immutable capture. A content-verified manifest SHALL bind original bytes, optimizer bytes and derived bytes. Preparation SHALL be cached; no-change and optimizer failure SHALL use the original. The Vulkan frame context menu SHALL allow original replay. D3D12 SHALL use the original capture without invoking this optimizer or offering a Vulkan optimization toggle. Replay failures SHALL preserve diagnostics and the last working view.

#### Scenario: Game with unused Vulkan pipelines
- **WHEN** the optimizer removes unused initialization or pipeline creation calls
- **THEN** replay uses the verified derived file with original draw/module identities and records both source and derived hashes
- **AND** tested frame/draw pixels and selectors remain equivalent to original replay

#### Scenario: Changed source or optimizer
- **WHEN** original bytes, optimizer bytes or derived bytes differ from the cached manifest
- **THEN** the application rebuilds the derived copy instead of accepting stale preparation

#### Scenario: Original replay selected
- **WHEN** the user disables Optimize replay copy in the Vulkan frame context menu
- **THEN** subsequent requests replay original capture bytes and retain the preference

### Requirement: Explicit compatible replay target

The application SHALL use versioned tool adapters for compatible replay jobs on a selected Android device (Vulkan) or a compatible Windows GPU (Vulkan or D3D12). It SHALL record target/options, expose progress and cancellation, and preserve offline inspection when replay is unavailable or fails. Rendering a selected frame SHALL NOT imply constant-time seek or arbitrary draw stepping.

#### Scenario: Replay an Android capture on its original phone
- **WHEN** the selected device has a compatible replay APK and access to the capture
- **THEN** the application launches replay on that serial and collects status, logs, and requested frame artifacts

#### Scenario: Desktop GPU lacks a capture requirement
- **WHEN** replay encounters an unsupported device feature or extension
- **THEN** the application reports the incompatibility with available logs while keeping the indexed capture usable

### Requirement: Capture-aware replay target selection

The application SHALL expose Automatic, Local Windows, and Android device replay choices for compatible captures. For Vulkan, Automatic SHALL detect Android surfaces or Android device extensions in capture records and use an authorized Android device for those captures, without silently trying desktop replay. The same resolved target SHALL be used for baseline, shader overrides, resource dumps, and revert where supported. For D3D12, Automatic and explicit Local SHALL resolve to the local Windows host; Android selection SHALL be unavailable with a reason and an explicit Android request SHALL fail before contacting any device. Opening a D3D12 capture SHALL NOT rewrite the user's Vulkan target or device preferences. Successful images SHALL identify their actual replay target.

#### Scenario: Render the supplied Android triangle capture
- **WHEN** `c_frames_1_through_3.gfxr` is opened with Automatic selected and one authorized phone with the replay APK is connected
- **THEN** Render frame runs replay on that phone, retrieves the complete screenshot, and displays it in the GUI with its device serial

#### Scenario: An Android device is unavailable
- **WHEN** Automatic selects Android replay but no authorized device is available, the selected serial is disconnected, or multiple devices require selection
- **THEN** the GUI explains the required connection/selection and retains offline inspection without launching local replay

#### Scenario: Explicit desktop replay cannot support an Android capture
- **WHEN** Local Windows replay fails with `VK_ERROR_EXTENSION_NOT_PRESENT`
- **THEN** the diagnostic identifies the compatibility failure and directs the user to Automatic or Android replay instead of presenting a generic tool exit alone

#### Scenario: D3D12 opened with a saved Vulkan Android preference
- **WHEN** the workspace opens a D3D12 capture while the saved Vulkan target is Android
- **THEN** D3D12 inspection uses the local Windows host without querying ADB or changing the saved Vulkan preference
