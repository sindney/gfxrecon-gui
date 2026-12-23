## Decisions

- Use the normalized program identity, sampler and expected texture object as the key. Single uploads update one key. Batch uploads preserve keys they do not address.
- Limit the active set to eight overrides and 128 MiB of upload payloads. Stage the batch on the owning contexts, and publish it when all uploads and observed binding checks succeed.
- Resolve the effective program's sampler units before substituting anything. Reject batch conflicts on observed draws. If later draws introduce an alias, suppress the replacements on that unit for those draws and record the conflict. Restore every changed binding at the end of the draw.
- Advertise texture replacement protocol 2 so peers agree on the new single-upload semantics and list format.
