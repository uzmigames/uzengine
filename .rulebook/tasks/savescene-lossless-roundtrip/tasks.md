> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [x] 1.1 [NEW-SaveScene, high] SaveScene resets mesh transforms and drops constant/inline materials on round-trip (affects the editor save path). Serialize transforms + constant/inline materials losslessly; add a round-trip test.
- [ ] 1.2 [BLM-01, high] The baker (LightmapBaker::WriteOutputs, json::dump) and the CLI (text-merge) both write the scene with divergent entity-identity rules; duplicate-named instances lose their rect and a CLI throw leaves the reformatted baker version on disk. Make a single writer own the scene write with one identity rule + temp-file+rename.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [x] 2.1 Update or create documentation covering the implementation
- [x] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass

Implementation notes: see `docs/engine/scene-save-roundtrip.md`. BLM-01 remains
open because its baker and CLI files were already user WIP and explicitly
protected from edits. Build and test execution is deferred to the parent for
clean-tree verification; no build was attempted in the shared checkout.
