## ADDED Requirements

### Requirement: Expiring live program highlight

An agent advertising temporary highlight support SHALL accept one bounded Solid highlight at a time, keyed to a resolved full program identity and optionally to a draw framebuffer. It SHALL apply the highlight only on matching intercepted draws. The agent SHALL start a monotonic three-second window on the first draw that uses the highlight and SHALL stop using it after the deadline, even if the initiating host disappears. If no highlighted draw is possible within the bounded arming interval, the agent SHALL report why and disarm rather than applying the highlight later. Persistent shader rules, application shader objects, and texture overrides SHALL NOT be rewritten by this operation.

#### Scenario: Highlight expires despite host loss
- **WHEN** a matching draw starts a highlight and the GUI or ADB connection goes away
- **THEN** the first matching draw after expiry uses the current persistent view, or the original shader if none applies, without a host clear command

#### Scenario: A different program or framebuffer draws
- **WHEN** a pulse is active and a different program draws, or the selected program draws into a framebuffer outside the requested scope
- **THEN** that draw uses its normal persistent-rule behavior and existing texture overrides

#### Scenario: The target never draws
- **WHEN** the arming deadline passes without a successful highlight draw
- **THEN** status reports the failed attempt and a later matching draw cannot activate that expired request

### Requirement: Observe live highlight lifecycle

Live session status SHALL report highlight request identity, target, pending or active state, and a terminal outcome for expiry, cancellation, or failure. The agent SHALL refuse a second pulse while one is pending or active, and SHALL invalidate the pulse on session stop or an explicit persistent shader-rule mutation. Highlight failures SHALL preserve the normal persistent view and SHALL NOT expose diagnostic GL errors to the application.

#### Scenario: Rules are changed outside the GUI
- **WHEN** another client successfully changes persistent shader rules during a pulse
- **THEN** the agent cancels the pulse, applies the new persistent state normally, and does not restore an older rule snapshot

#### Scenario: The highlight shader cannot be built
- **WHEN** the selected program cannot build or bind the temporary diagnostic
- **THEN** status reports the failure and the draw proceeds with its normal persistent-rule behavior

### Requirement: Conditional update of persistent shader rules

An agent advertising conditional rule updates SHALL accept an optional expected persistent rule generation on a rule-set update. It SHALL check that generation atomically with committing the new rules. On mismatch it SHALL report a conflict and leave the current rules and texture overrides intact. Requests that omit the expected generation SHALL retain their existing behavior.

#### Scenario: Another client edits rules first
- **WHEN** the current rule generation has changed since the GUI read the state it is editing
- **THEN** the agent rejects the stale update and the GUI can refresh without discarding its draft
