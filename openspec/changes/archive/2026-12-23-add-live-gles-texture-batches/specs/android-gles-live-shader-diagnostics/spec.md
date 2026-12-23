## MODIFIED Requirements

### Requirement: Reversible live texture replacement
The live agent SHALL accept PNG or ASTC base images for explicit program identities, samplers and expected original texture objects. It SHALL validate dimensions and formats against the original bound image and limit the active set to eight overrides and 128 MiB of upload payloads. It SHALL use separate replacement textures, apply uploads atomically, and restore application bindings after matching draws. The host SHALL be able to list overrides and clear one or the entire set independently of shader rules.

#### Scenario: Replace multiple material textures
- **WHEN** a valid batch selects textures used by separate draws
- **THEN** both replacements become active and clearing one preserves the other

#### Scenario: Reject an incompatible batch
- **WHEN** an upload is invalid or two entries request different replacements for the same unit on an observed draw
- **THEN** the agent rejects the batch and preserves the previous set

#### Scenario: A later draw introduces a sampler alias
- **WHEN** two active overrides later resolve to the same unit on one draw
- **THEN** the agent preserves the original binding on that unit for the affected draw and reports the conflict

#### Scenario: Clear the texture overrides
- **WHEN** the host clears the whole set
- **THEN** later draws use their original texture bindings with the current shader rules
