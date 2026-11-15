# Plan – Replace the GDDS TextureOverride readback gate

Status: proposed. Derived from the review of the uncommitted
`current_shader_hash` change. This document changes no code.

Supersedes `docs/improvement/PLAN_GDDS_TextureOverride_Readback_Fix.md` and
`docs/improvement/PLAN_GDDS_GPU_TextureOverride.md` (both local-only, gitignored).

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
(`CommandList.cpp:1395-1423`) — the only place a `TextureOverride` command list
is ever executed.

## Decision

Replace the 32-bit `current_shader_hash` with a thread-local boolean
`in_texture_override`, set only while a matched TextureOverride command list
runs. A boolean also covers fuzzy sections, whose `TextureOverride::hash` is
always `0`.

Drop `TextureOverride::hash`, `mTextureOverrideMapLock` and both lock sites: the
map is render-thread-only (`ReloadConfig` runs from `Present`,
`HackerDXGI.cpp:268`, and already holds `mCriticalSection`,
`IniHandler.cpp:3518`).

## Steps

### 1. Replace the global – `DirectX11/globals.h`, `DirectX11/D3D11Wrapper.cpp`

- `globals.h:875`: `extern thread_local uint32_t current_shader_hash;` →
  `extern thread_local bool in_texture_override;`.
- `D3D11Wrapper.cpp:37`: same substitution,
  `thread_local bool in_texture_override = false;`.
- Keep `thread_local`: deferred and hooked contexts each have their own state.

### 2. Set it where an override list runs – `DirectX11/CommandList.cpp:1395-1423`

In `CheckTextureOverrideCommand::run`:

- Save `in_texture_override`, set it to `true` for the pre/post block, restore it
  after, next to the existing `state->this_target` restore.
- Delete the three `if (matches[i]->hash) current_shader_hash = ...` lines.
- Set it before the loops, not inside, so fuzzy matches are covered too.

### 3. Remove the draw-time value – `DirectX11/HackerContext.cpp:1031,1118`

- Delete the `current_shader_hash = mCurrentIndexBuffer ? ...` line in
  `BeforeDraw`.
- Replace the `current_shader_hash = 0;` line in `AfterDraw` with
  `in_texture_override = false;` at the *top* of `BeforeDraw`. A command list
  that throws would otherwise leave the flag set for the rest of the frame.
  (Same limit as today: a draw nested inside an override list clears the outer
  flag. Accept it; note it in the comment.)

### 4. Pass the flag when loading – `DirectX11/CommandList.cpp:6621-6630`

- Delete `cur_hash`, `has_override`, the `mTextureOverrideMap` lookup and its
  `std::lock_guard` (also removes the unlocked `empty()` read).
- Pass `in_texture_override` as the new readback argument to
  `Gdeflate::DecodeFile`.

### 5. Delete the dead hash and mutex

- `globals.h:286` `uint32_t hash;`, `globals.h:315` `hash(0),`.
- `IniHandler.cpp:3550` `override->hash = hash;`.
- `IniHandler.cpp:3520` and `CommandList.cpp:534-542`: the two lock sites.
- `globals.h:611` `std::mutex mTextureOverrideMapLock;` and `globals.h:11`
  `#include <mutex>` (confirm nothing else in that header needs it).

Do not touch `TextureOverrideFuzzyMatch::hash` in `ResourceHash.h`; that is a
different field.

### 6. Simplify the decoder API – `DirectX11/Gdeflate.h`, `DirectX11/Gdeflate.cpp`

- `Gdeflate.h:19-24` / `Gdeflate.cpp:160-161`: `uint32_t shader_hash` is unused.
  Replace `shader_hash, has_override` with one `bool force_readback = false`.
- `Gdeflate.cpp:273-279`: `bool readback = force_srgb || force_readback;` and
  pass `readback` on.
- Update the header comment: set while any matched TextureOverride command list
  runs, hash or fuzzy.

Optional, do only if you want one meaning per flag: `force_srgb` inside
`DStorageGPU::DecodeTexture` is used for exactly one thing, `texture_ok`
(`DStorageGPU.cpp:643-644`). Delete it, keep `force_readback`, and let callers
pass `force_srgb_requested || in_texture_override`. ~6 lines net.

### 7. Do not keep override readbacks in RAM – `DirectX11/Gdeflate.cpp:290-295`

Cache the readback DDS only when the readback was not forced by an override:

```cpp
if (!force_readback) {
    std::lock_guard<std::mutex> cache_lock(g_cache_lock);
    g_decode_cache[path] = *dds;
}
// shortcut: an override texture used by two resources is decoded twice;
// upgrade to a byte-capped cache if real packs hit it.
```

The override DDS is consumed immediately by `CreateDDSTextureFromMemoryEx`. Left
as is, every override texture adds its full uncompressed size (~16 MiB for one
4K BC3) to the process until reload or exit. The CPU path (`:359-363`) keeps its
cache; that one predates the change.

### 8. Make the decision visible – `DirectX11/Gdeflate.cpp:288`

The readback log line is identical for sRGB, format/pitch fallback and override
readback. Add the reason:

```cpp
LogInfoW(L"  GDDS: %ls not usable on the GPU path, decoding on CPU\n", path);  // existing
LogInfo("  GDDS: GPU decode succeeded (readback)\n");                        // existing
LogInfoW(L"  GDDS: readback forced by TextureOverride: %ls\n", path);         // new
```

Without it, manual case 2 below cannot be told apart from a lucky fallback.

### 9. Documentation – `README.md:20`, plan headers

- `README.md:20`: keep "Texture++" (it is the project name), but say when the
  readback happens — only when a TextureOverride section's own command list
  loads the `.gdds`.
- Keep the `force_readback` comments in `Gdeflate.h` and `DStorageGPU.h` in
  sync with step 6.

## Order of work

1. Steps 1-4: the fix. One commit.
2. Steps 5-7: delete the dead hash/mutex, simplify the API, fix the cache. One
   commit.
3. Steps 8-9: log line and docs. One commit.
4. Build and run the manual cases after each commit.

Expected size: about 30 lines removed, 8 added.

## Verification

Build `Zip Release` x64 and Win32.

Manual, `gdeflate = gpu` unless stated:

1. GDDS texture, no TextureOverride: still `GPU decode + shared texture`.
2. Hash-keyed TextureOverride binding a GDDS: new override log line, readback,
   texture appears.
3. Fuzzy-only TextureOverride (`match_index_count`, no `hash=`): same.
4. GDDS bound from a `[ShaderOverride]` list, no override section: shared
   texture path, no override log line.
5. `checktextureoverride` nested in a `CommandList` inside a TextureOverride:
   readback both levels, flag restored afterwards.
6. `reload_config` right after an override draw: no crash, no readback on the
   next non-override draw.
7. `gdeflate = 1` and `gdeflate = 0`: unchanged.
8. Memory: load a pack with several 4K GDDS overrides, watch the process; it must
   not grow by one full DDS per texture for the session.

Static checks:

- `rg "current_shader_hash|mTextureOverrideMapLock|shader_hash" DirectX11` → no hits.
- `rg "in_texture_override" DirectX11` → declaration, `CheckTextureOverrideCommand`,
  `BeforeDraw` reset, `LoadFromFile` read.

There is no automated harness for the DLL; the log lines are the test.

## Non-goals

- No new cache policy beyond the existing reload clear.
- No change to `DStorageGPU` decode logic (except the optional flag merge).
- No general fix for thread-safety of `mTextureOverrideMap`; that stays
  render-thread-only under `mCriticalSection`, as it is today.
- No change to fuzzy matching or command-list ordering.

## Risks

- If any mod relied on the draw-time hash to force readback outside
  `checktextureoverride`, it stops doing so. That path never had a correct hash
  in normal play, so this is not expected. If support sees a real case, set the
  flag from the draw handler using a resource hash — never a shader hash.
- Fuzzy overrides now read back: slower to load, correct output.
- Known remaining limit, to be a `shortcut:` comment next to the
  `if (substantiated) return;` early return (`CommandList.cpp:6432`): a GDDS
  resource first loaded outside an override was already created as a shared
  texture, so a later use inside an override keeps it. Fix only if real packs
  share a resource across sections.
- Rollback is the three commits; the current approach stays in git history.
