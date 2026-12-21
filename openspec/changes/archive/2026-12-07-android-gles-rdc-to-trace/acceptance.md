# Android replay acceptance

The repository GLES fixture was used to verify conversion and fresh Android replay. Check the original draw order, draw parameters and defined raw buffer bytes independently. Compare selected geometry, intermediate targets and the final surface on a compatible device. For depth, prefer numeric attachments and use the same format interpretation and image orientation on both sides.

The converter rejects incompatible container profiles, invalid structured data, missing resources and unsupported draw state. A failed or interrupted conversion must leave already published outputs intact. Inspect the conversion receipt and use its chunk-to-call mapping for selected-draw replay.
