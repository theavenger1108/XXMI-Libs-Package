# Plan – Replace the GDDS TextureOverride readback gate

Status: agreed. Derived from the review of the uncommitted `current_shader_hash`
change and the grilling round that settled the open decisions. This document
changes no code.

Supersedes `docs/improvement/PLAN_GDDS_TextureOverride_Readback_Fix.md` and
`docs/improvement/PLAN_GDDS_GPU_TextureOverride.md` (both local-only, gitignored;
deleted with this plan). Terms as defined in `GLOSSARY.md`; the decision itself
is `docs/adr/0001-gdds-override-readback-gate.md`.

## Goal

Decode a `.gdds` on the GPU, but force the readback path whenever the resource is
loaded while a matched `[TextureOverride]` command list is running. Must work for
hash-keyed and fuzzy-matched sections, without a hash lookup and without a new
mutex.

## Why the current gate is wrong

`CustomResource::LoadFromFile` asks `G->mTextureOverrideMap.find(current_shader_hash)`
(`CommandList.cpp:6621-6626`). That key comes from `BeforeDraw`
(`HackerContext.cpp:1031`):

- `mCurrentIndexBuffer` is documented "Only valid while hunting=1"
  (`HackerContext.h:121`) and is only written in hunting paths, so it is `0` in
  normal play.
- The fallback, `mCurrentPixelShader`, is the 64-bit *shader* hash from
  `SetShader` (`HackerContext.cpp:2398`), cut down to 32 bits. It is a shader
  hash, never a resource hash, and it is `0` when there are no
  `[ShaderOverride]` sections.

So outside hunting the lookup is decided by a meaningless value: a false
negative almost always, a false positive (forced readback, plus a stalled
render thread) on a 1-in-4-billion collision. In hunting mode it can also fire
for unrelated sections: it only checks the key, ignoring the section's
`match_first_index`.

The caller that actually knows is `CheckTextureOverrideCommand::run`
(`CommandList.cpp:1353-1426`) — the only place an override list is ever executed.

## Decision

Carry the flag on `CommandListState` as `bool in_texture_override`, set only
while a matched override's command list runs. The state object is a stack local
created per top-level run (`CommandList.cpp:441`), passed by pointer through
every nested list, and already in scope at the single `Substantiate` call site —
so it scopes itself: no global, no reset in `BeforeDraw`, no way for an
exception to leave it set.

A boolean also covers fuzzy sections, whose `TextureOverride::hash` is always
`0`.

Drop `TextureOverride::hash`, `mTextureOverrideMapLock` and both lock sites: the
map is render-thread-only (`ReloadConfig` runs from `Present`,
`HackerDXGI.cpp:268`, and already holds `mCriticalSection`,
`IniHandler.cpp:3518`). Record that with one comment at the declaration.

## Steps

### 1. Add the field – `DirectX11/CommandList.h:60-61`, `DirectX11/CommandList.cpp:3403`

- `CommandList.h`, next to `post`/`aborted`: `bool in_texture_override;` with a
  one-line comment: set while a matched override's command list runs.
- `CommandList.cpp:3403`: `post(false),` → `post(false), in_texture_override(false),`.

### 2. Set it where an override list runs – `DirectX11/CommandList.cpp:1395-1423`

In `CheckTextureOverrideCommand::run`:

- `uint32_t saved_shader_hash = current_shader_hash;` →
  `bool saved = state->in_texture_override;` and set it `true` for the
  pre/post block.
- Restore at `:1423` (`state->in_texture_override = saved;`) instead of
  `current_shader_hash = saved_shader_hash;`.
- Delete the three `if (matches[i]->hash) current_shader_hash = ...` lines
  (`:1401`, `:1407`, `:1414`). Setting it once before the loops covers fuzzy
  matches and every list they run.

Saved-and-restored rather than plain `false`, so a nested override run unwinds
to `true` and not to a lie.

### 3. Remove the draw-time value – `DirectX11/HackerContext.cpp:1031,1118`,
`DirectX11/globals.h:875`, `DirectX11/D3D11Wrapper.cpp:37`

- Delete the `current_shader_hash = mCurrentIndexBuffer ? ...` line in
  `BeforeDraw` and the `current_shader_hash = 0;` line in `AfterDraw`.
- Delete the `extern thread_local uint32_t current_shader_hash;` declaration and
  its definition in `D3D11Wrapper.cpp:37`.

No replacement line anywhere: with the flag on the state object there is nothing
to reset between draws.

### 4. Thread it to the loader

- `CommandList.h:610` / `CommandList.cpp:6423`: `Substantiate(..., bool force_readback)`.
- `CommandList.h:623` / `CommandList.cpp:6569`: `LoadFromFile(..., bool force_readback)`,
  passed on at `:6463`.
- `CommandList.cpp:9918`: the only `Substantiate` caller already has `state`, so
  pass `state->in_texture_override`.
- `CommandList.cpp:6621-6630`: delete `cur_hash`, `has_override`, the
  `mTextureOverrideMap` lookup and its `std::lock_guard` (also removes the
  unlocked `empty()` read), and pass the flag straight to `DecodeFile`.

### 5. Delete the dead hash and mutex

- `globals.h:286` `uint32_t hash;`, `globals.h:315` `hash(0),`.
- `IniHandler.cpp:3550` `override->hash = hash;`.
- `IniHandler.cpp:3520` and `CommandList.cpp:534-542`: the two lock sites.
- `globals.h:611` `std::mutex mTextureOverrideMapLock;` and `globals.h:11`
  `#include <mutex>` (confirm nothing else in that header needs it).
- One comment at the `mTextureOverrideMap` declaration: render-thread only, under
  `mCriticalSection` during `ReloadConfig`.

Do not touch `TextureOverrideFuzzyMatch::hash` in `ResourceHash.h`; that is a
different field.

### 6. One flag in the decoder – `DirectX11/Gdeflate.h`, `Gdeflate.cpp`,
`DirectX11/DStorageGPU.h`, `DStorageGPU.cpp`

- `Gdeflate.h:19-24` / `Gdeflate.cpp:156-161`: `uint32_t shader_hash` is unused and
  `has_override` duplicates `force_srgb`. Keep one `bool force_readback`.
- `Gdeflate.cpp:273-279`: delete the local `force_readback = force_srgb ||
  has_override;` and pass the parameter through.
- `DStorageGPU.cpp:600-613` / `.h`: drop `bool force_srgb`; `texture_ok`
  (`:643-644`) tests `!force_readback` only.
- `CommandList.cpp:6628-6630`: pass `override_color_space == CustomColorSpace::SRGB ||
  force_readback` — a colour-space override needs the DDS loader as much as an
  override does. Update the comments at `DStorageGPU.cpp:640-642` and in
  `Gdeflate.h` to say both reasons.

### 7. Do not keep override readbacks in RAM – `DirectX11/Gdeflate.cpp:290-295,359-363`

Cache the DDS only when the readback was not forced:

```cpp
if (!force_readback) {
    std::lock_guard<std::mutex> cache_lock(g_cache_lock);
    g_decode_cache[path] = *dds;
}
// shortcut: an override texture used by two resources is decoded twice;
// upgrade to a byte-capped cache if real packs hit it.
```

Both write sites, not just the GPU one: the CPU path (`:359-363`) caches today
and would otherwise keep the whole pack in memory at `gdeflate = 1`.

The cache is per-session (cleared by `ResetForReload`, `:373`) and keyed on path
alone, so it buys repeat loads within one session and nothing across sessions.
The shared-texture path never writes it (`:281-286`), so no cache entry can
poison an override.

### 8. Make the decision visible – `DirectX11/CommandList.cpp:6619`

Extend the existing per-texture line rather than adding a second one:

```cpp
LogInfoW(L"Loading custom resource %s as GDDS, bind_flags=0x%03x%s\n",
    filename.c_str(), bind_flags, force_readback ? L", readback" : L"");
```

One line per texture instead of two, still greppable (`as GDDS` + `, readback`).
Without it, verification case 2 below cannot be told apart from a lucky
format/pitch fallback.

### 9. Documentation – `README.md:20`, `GLOSSARY.md`, ADR

- `README.md:20`: keep "Texture++" (it is the project name), but say when the
  readback happens — only when a TextureOverride section's own command list
  loads the `.gdds`, or the section asks for an sRGB override.
- Keep the `force_readback` comments in `Gdeflate.h` and `DStorageGPU.h` in sync
  with step 6.
- No change needed in `GLOSSARY.md`; its readback/shared-texture entries already
  describe the two paths this plan selects between.

## Order of work

1. Steps 1-4: the fix. One commit.
2. Steps 5-7: delete the dead hash/mutex, one flag in the decoder, fix the cache.
   One commit.
3. Steps 8-9: log line and docs. One commit.
4. Build and run the manual cases after each commit.

Expected size: about 30 lines removed, 10 added.

## Verification

Build `Zip Release` x64 and Win32.

Acceptance case — the reference pack on this machine:

- `D:\XXMI Launcher\Mods\Texture++ Finale 4K` — 17,714 `.gdds`, 55.8 GB, every
  resource referenced from exactly one `[TextureOverride]` (1,254 / 2,036 / 14,424
  across `Base_4X` / `Core_4X` / `World_4X`).
- Load it with `$costume_mods = 1` — `[ShaderRegexEnableTextureOverrides] run =
  CommandListSkin` is gated on it in `Core\GIMI\main.ini`, and `CommandListSkin`
  is what issues the `checktextureoverride` lines.
- Pass: costumes render, and the log shows `as GDDS, readback` for the overridden
  textures.

Manual, `gdeflate = gpu` unless stated:

1. GDDS texture, no TextureOverride: still `GPU decode + shared texture`, no
   `, readback` in the loading line.
2. Hash-keyed TextureOverride binding a GDDS: `, readback`, texture appears.
3. Fuzzy-only TextureOverride (`match_index_count`, no `hash=`): same.
4. GDDS bound from a `[ShaderOverride]` list, no override section: shared texture
   path, no `, readback`.
5. `checktextureoverride` nested in a `CommandList` inside a TextureOverride:
   readback both levels, flag back to `true` after the inner run.
6. `reload_config` right after an override draw: no crash, no readback on the
   next non-override draw.
7. `gdeflate = 1` and `gdeflate = 0`: unchanged; at `gdeflate = 1` the CPU path
   must honour the same `, readback` and must not cache.
8. Memory: load the reference pack, watch the process; it must not grow by one
   full DDS per texture for the session.

Static checks:

- `rg "current_shader_hash|mTextureOverrideMapLock|has_override" DirectX11` → no hits.
- `rg "in_texture_override" DirectX11` → declaration, ctor init,
  `CheckTextureOverrideCommand::run`, `Substantiate` call site.
- `rg "force_readback" DirectX11` → one meaning per site, no `has_override`.

There is no automated harness for the DLL; the log lines are the test.

## Non-goals

- No support for `this =` on the shared-texture path. That is the alternative to
  this whole plan and a much larger change; see the ADR.
- No new cache policy beyond the skip in step 7.
- No general fix for thread-safety of `mTextureOverrideMap`.
- No change to fuzzy matching or command-list ordering.

## Risks

- If any mod relied on the draw-time hash to force readback outside
  `checktextureoverride`, it stops doing so. That path never had a correct hash
  in normal play, so this is not expected. If support sees a real case, set the
  flag from the draw handler using a resource hash — never a shader hash.
- Fuzzy overrides now read back: slower to load, correct output.
- Every GDDS in an override-driven pack pays a GPU decode plus a readback instead
  of the shared-texture path. Accepted as the design for now; the reference pack
  makes that 100% of its textures.
- First-load-wins, to be a `shortcut:` comment next to the
  `if (substantiated) return;` early return (`CommandList.cpp:6432`): a GDDS
  resource first loaded outside an override keeps its shared texture, so a later
  use inside an override stays broken. Checked against the reference pack and
  every other ini shipped here: no resource is referenced from more than one
  section, so no pack on this machine can hit it. Fix only if a real pack is
  reported.
- Rollback is the three commits; the current approach stays in git history.
