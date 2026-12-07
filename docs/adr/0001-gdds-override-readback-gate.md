# Force GDDS readback while a TextureOverride list runs

Status: accepted

A `.gdds` decoded on the shared-texture path ends up owned by the game's own
resource, so a matched `[TextureOverride]` section cannot replace it. We therefore
take the readback path — GPU decode, copy back to system memory as DDS bytes,
create an ordinary D3D11 texture — whenever the load happens while a matched
override's command list is running, carrying the flag on `CommandListState`
instead of looking anything up by hash. Considered and rejected: keying off the
draw-time shader hash (wrong value outside hunting mode, which is the bug this
replaces), and teaching the shared-texture path to satisfy `this =` (the honest
fix, but a much larger change and not started).

## Consequences

- Every GDDS loaded from inside an override pays a readback. For an override-driven
  pack that is all of its textures — `Texture++ Finale 4K` is 17,714 files — so the
  shared-texture fast path is effectively unused whenever GDDS and `TextureOverride`
  meet.
- Forced readbacks are deliberately kept out of the decode cache, so a file used
  twice in one session is decoded twice. The cache is per-session anyway.
- A resource first substantiated outside an override keeps its shared texture; a
  later use inside an override stays broken. Accepted because no pack shipped on
  this machine references a single GDDS resource from more than one section.
- When the shared-texture path learns `this =`, this decision is the one to revisit:
  the readback then becomes a fallback for formats the shared path cannot express,
  not the default.
