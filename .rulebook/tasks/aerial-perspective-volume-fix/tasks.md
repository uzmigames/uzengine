> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [ATM-01, high] AP volume stores per-slice segments but is consumed as the camera-to-depth integral — make the volume store the accumulated transmittance/inscatter (or the consumer integrate across slices).
- [ ] 1.2 [ATM-05, medium] AP volume samples a multi-scatter LUT that no pass writes — write it or remove the dependency.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
