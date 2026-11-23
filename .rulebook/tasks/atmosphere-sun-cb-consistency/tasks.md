> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [ATM-03, medium] No planet-shadow test for the sun in the sky, AP volume and IBL capture.
- [ ] 1.2 [ATM-04, medium] Half of SkyAtmosphereCB is inert (ozone, Mie absorption, skyLuminanceFactor, multi-scatter) — wire or remove.
- [ ] 1.3 [ATM-06, medium] Four different sun quantities drive sky/AP/clouds/fog — unify into one source of truth.
- [ ] 1.4 [ATM-07, low] Sky IBL re-bake is a synchronous WaitIdle + SH readback every ~30 passes — make async.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
