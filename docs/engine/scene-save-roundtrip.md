# Scene save round-trip

`LoadScene` puts mesh transforms in a standalone `SceneComponent`. The renderer
uses that component, while `StaticMeshComponent` also inherits a separate
transform. `SaveScene` must serialize the standalone transform when present.
The inherited transform remains the fallback for meshes constructed without a
standalone component.

The loader retains authored Euler degrees on the entity alongside their
quaternion. Saving an unchanged rotation reuses those degrees, preserving
winding and avoiding quaternion/Euler conversion drift. An edited quaternion is
converted normally; loading its saved degrees establishes the next round-trip
baseline. Entity storage is serialized in insertion order so successive
load/save operations do not reverse the entity array.

Any assigned material in slot zero is serialized, including texture-free,
non-emissive constant materials. Saved fields include texture paths, packed ORM,
base color tint, roughness, metallic, normal/AO intensity, specular, transmission,
IOR, thickness, blend/shading modes, alpha-test settings, and emission (including
zero intensity). The material graph reference is retained. Material asset
references are flattened into the resolved inline values supported by the scene
loader; saving does not create or update a material asset.

The editor's `uz_save_scene` and Lua scene save API call this same serializer.
The general serializer still produces JSON with two-space indentation. It does
not preserve arbitrary original source whitespace, unknown fields, or prefab
hierarchy. This change does not claim a byte-for-byte copy of an authored scene.

`runtime/tests/engine/ecs/test_scene_save_roundtrip.cpp` covers loaded mesh
transforms, inline constant and textured materials, material graph references,
edited rotations, inherited transform fallback, and byte-identical second saves
after reload. `runtime/build.zig` discovers every `.cpp` in `tests/engine/ecs`
through `addCppDir`, so no build-list edit is needed.

## Remaining baker write ownership

BLM-01 is not implemented in this change. Both
`runtime/engine/renderer/passes/pathtracing/lightmap_baker.cpp` and
`runtime/tools/uzcook.cpp` were already modified in the user's working tree and
were explicitly protected from edits.

At committed HEAD, `LightmapBaker::Impl::WriteOutputs` writes the scene with
`json::dump(1)` after matching top-level entities by name, mesh path, and position.
The CLI then rewrites the original source text using unique names alone, skipping
duplicate or unnamed entities. Both truncate the destination directly. The CLI
can therefore discard rects assigned by the baker or leave the baker's reformatted
file behind if merging fails.

Completing BLM-01 requires permission to edit those protected paths: one shared
writer must perform the source-text edits with one entity identity rule and
publish through a temporary file plus rename, and the second write must be
removed. The shared checkout is intentionally not built or tested; the parent
must verify these changes in a clean tree.
