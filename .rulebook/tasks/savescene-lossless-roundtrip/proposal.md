# Proposal: SaveScene lossless round-trip + remove the baker double-write

## Why
uz::SaveScene (scene_loader.cpp) is a lossy serializer: a LoadScene->SaveScene round-trip resets mesh transforms and drops constant/inline materials. It also affects the editor save path. Separately, the lightmap baker writes the .uzscene via json::dump (reformat/re-sort) and then the CLI overwrites it with a text-merge using a different entity-identity rule — the scene is serialized twice by two writers.

## What Changes
- **NEW-SaveScene** (high): SaveScene resets mesh transforms and drops constant/inline materials on round-trip (affects the editor save path). Serialize transforms + constant/inline materials losslessly; add a round-trip test.
- **BLM-01** (high): The baker (LightmapBaker::WriteOutputs, json::dump) and the CLI (text-merge) both write the scene with divergent entity-identity rules; duplicate-named instances lose their rect and a CLI throw leaves the reformatted baker version on disk. Make a single writer own the scene write with one identity rule + temp-file+rename.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: high, high.
