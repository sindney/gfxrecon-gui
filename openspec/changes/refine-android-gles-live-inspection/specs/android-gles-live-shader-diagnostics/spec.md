## ADDED Requirements

### Requirement: Leased Program ID overlay

An agent advertising interactive Program ID support SHALL accept a bounded palette assignment of unique full program identities and distinct existing palette slots. The assignment SHALL apply at matching draws without a persistent rule generation change, without altering application shader objects, and without clearing texture overrides. Only the owning host SHALL renew or replace the active overlay. The agent SHALL remove the overlay on lease expiry, session stop, or a successful external shader-rule mutation, without rolling back a newer rule set. Existing persistent `program_id` CLI rules SHALL retain their behavior.

#### Scenario: Host goes away during Program ID mode
- **WHEN** the owning host stops renewing its lease while the game continues drawing
- **THEN** the agent stops using the temporary palette and continues with the current persistent views and texture overrides

#### Scenario: External mutation wins
- **WHEN** another client commits persistent rules while a temporary palette or its selection pulse is visible
- **THEN** the agent cancels the overlay and its pulse and uses the new rules without restoring a snapshot

### Requirement: Flash a selected program without replacing its palette assignment

An agent advertising flashing support SHALL accept one bounded flash for an exact full identity and optionally a verified draw framebuffer, with the base highlight's arming, monotonic timing, status, and failure behavior. It SHALL alternate the normal persistent or original view and a solid orange highlight at no more than two cycles per second. During the flash, only the selected program's matching draws bypass its temporary palette view. The agent SHALL resume that palette assignment at expiry if its lease still holds, or resume normal rendering if it does not. It SHALL preserve texture overrides and clean up temporary objects in their rendering context. Existing continuous highlight requests SHALL retain their behavior.

#### Scenario: Select a program during a batch attribution
- **WHEN** one program in a two-program palette is flashed
- **THEN** only matching draws for that program alternate between normal and orange, the other program keeps its palette color, and the selected program returns to its own palette color at expiry

#### Scenario: No matching draw or compatible shader
- **WHEN** the selected program never draws or the temporary highlight cannot be built
- **THEN** the flash terminates with a reason without changing persistent rules, texture overrides or other palette entries

### Requirement: Report current-generation replacement evidence by identity

Live diagnostics SHALL provide replacement draw evidence by exact program identity and persistent generation, including replacement variants scoped by framebuffer. The status SHALL distinguish effective replacement draws from mere acceptance, queued compilation and driver failure, and SHALL identify temporary palette assignments separately from persistent rules.

#### Scenario: A rule set is superseded
- **WHEN** a new generation becomes current after a program drew under an earlier replacement
- **THEN** the earlier generation's draw evidence SHALL NOT indicate that a replacement drew under the new generation
