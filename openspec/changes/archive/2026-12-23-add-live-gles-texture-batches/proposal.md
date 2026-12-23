## Why

Material debugging can require editing several textures while comparing them in the same frame. A second override currently withdraws the first.

## What Changes

- Allow several active texture overrides selected by program identity, sampler name and expected original texture.
- Apply uploads as one transaction, list active overrides, and clear a selected override or the whole set.
- Refuse conflicting batches and report sampler aliases that appear during later draws.

## Capabilities

### Modified Capabilities

- `android-gles-live-shader-diagnostics` supports transactional texture override sets.
