# XXMI-Libs-Package

The DirectX 11 wrapper 3DMigoto ships as part of XXMI. It hashes the game's resources so ini mods can replace textures, meshes and shaders. Most of the vocabulary below exists because several unrelated hashes are all just called "the hash".

## Language

**Resource hash**:
The 32-bit hash 3DMigoto derives from a D3D resource's contents (texture, vertex buffer, index buffer). It identifies the resource across runs, independently of its pointer.
_Avoid_: texture hash, object hash

**Matched resource hash**:
The `Hash=` value of a `[TextureOverride]` or `[ShaderOverride]` section — the resource hash that section wants to match.
_Avoid_: section hash, override hash

**Region hash**:
The hash of one slice of a vertex or index buffer, used when several meshes share a buffer and only one of them is being overridden.
_Avoid_: sub-hash, partial hash

**Shader hash**:
The 64-bit hash of a shader's bytecode. Different width and different meaning from a resource hash; it is never comparable to one.
_Avoid_: shader id, program hash

**Override list**:
The command list belonging to a matched `[TextureOverride]` or `[ShaderOverride]` section, run when that section matches.
_Avoid_: override commands, section body

**Substantiation**:
The once-only creation of a `[Resource]` section's D3D resource from its file. Once it succeeds the resource is reused and never rebuilt.
_Avoid_: loading, instantiation, creation

**Readback path**:
Decode a `.gdds` on the GPU, copy the result back to system memory as DDS bytes, then create an ordinary D3D11 texture from them. Needed when an override has to act on the resource.
_Avoid_: CPU fallback (that is the separate gdeflate CPU decode)

**Shared-texture path**:
Decode a `.gdds` straight into a shared `ID3D11Texture2D` that the game's own resource maps onto. Faster of the two, but the game keeps ownership, so `this =` cannot replace it.
_Avoid_: GPU path (both paths decode on the GPU)

**`this`**:
The key in an override section that binds the matched resource to one of that section's own `[Resource]` sections.
_Avoid_: target, replacement

**match_priority**:
Ordering key for override sections that share a matched resource hash: the highest value is applied last and wins, ties break on section name.
_Avoid_: priority
