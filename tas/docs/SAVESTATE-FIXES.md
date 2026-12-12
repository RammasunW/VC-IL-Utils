# Savestate integration — damage classes, fixes and evidence

This document records every change the TAS framework makes to the behaviour of the
savestate provider (`gta_savestates`, SSS3 v5 format), why each change exists, and
what evidence supports it. The provider itself is **not modified**: it is only read
for analysis and never redistributed. All repairs live in the TAS controller
(`probe_control.cpp`) and the probe DLL (`jp_probe.cpp`).

## Why repairs are needed at all

The provider restores a snapshot by copying the globals image and arena pages back
into the new process and then walking the graphics catalog to remap object pointers
(`src3/state3.cpp`, `RemapMemory`). That remap is a **word-pattern rewrite**: every
32-bit word equal to an old graphics-object address is replaced with the new one.
It cannot tell a pointer from a float, an ASCII string, a packed pair of 16-bit
values, or a byte array. Three damage classes follow:

1. **Missed pointers** — a real pointer not in the rewrite set becomes dangling.
2. **Numeric collisions** — a game float whose bit pattern equals a graphics
   address is rewritten into a pointer. Coordinates collapse towards zero
   (2.35e-38), producing spikes, stretched limbs and broken meshes.
3. **Packed data** — two 16-bit values stored in one word are rewritten as if the
   whole word were a pointer.

The TAS controller therefore repairs state **after the provider finishes loading but
before the first simulation update**, using the checkpoint file itself as the source
of truth plus a verified clean donor for static tables.

## Snapshot format used by the repair code

SSS3 v5 header (34 DWORDs, 136 bytes):

| Field | Meaning |
| --- | --- |
| `header[0..1]` | magic `0x33535353`, version `5` |
| `header[6]` / `header[7]` | globals base / end (`0x680000` / `0xA0E000`) |
| `header[8..9]` | arena base / size (`0x30000000`, 46,137,344) |
| `header[10..11]` | arena pages / saved pages (11,264 / 10,122) |
| `header[22..25]` | GPU8 catalog offset and size (u64) |
| `header[26]` | `1` for the JP layout |

Layout: 136-byte header → raw globals image (`globalsEnd - globalsBase`) → saved
4 KiB arena pages in bitmap order → GPU8 catalog. The catalog is `magic 0x38555047`,
count, then 48-byte object headers with per-object payloads.

## Repair families

### 1. Transmission static words

* **Table**: `0x00975EA8`, 106 vehicles × stride `0xDC`, 23 static words each.
* **Symptom**: PCJ600 gear thresholds and shared-gear vehicles change value on load;
  the bike shifts at the wrong speed or not at all.
* **Fix**: the 23 static words are identical in every snapshot of a session, so any
  word that differs from the take's **start snapshot** is restored from it.
* **Log**: `checkpoint transmission data repaired from start snapshot changed=N`
* **Expected on a clean save**: `changed=0`.

### 2. Streaming info states

* **Table**: `0x0094ADD8`, `0x1F0F` (7,951) entries × `0x14`, state word at `+8`.
* **Symptom**: silent streaming corruption. A model is believed loaded but its
  object does not exist, so it is invisible yet logically usable — the failure that
  softlocks missions when a script needs that model.
* **Detection**: low byte (`m_loadState`) `>= 0x80` (pointer-shaped) or an
  impossible `m_nextID` (`!= 0xFFFF && >= 7,951`).
* **Fix**: affected entries are restored from the take's start snapshot when the
  donor entry is valid.
* **Log**: `checkpoint streaming states repaired from start snapshot changed=N`
* **Expected on a clean save**: `changed=0`.

### 3. Entity words in object pools

* **Pools scanned**: building `0x0097C248` (7,000 entries) and dummy `0x009723C8`
  (4,400 entries). Word `0x0097C264`, previously assumed to be the third pool,
  does not resolve to a `CPool` at all and was removed.
* **Symptom**: object/building matrix positions and bounding floats wrong after a
  load; map props offset.
* **Detection**: a word that matches the catalog but reads as an implausible float
  (`|f| < 1e-3` or `>= 1e5`) is "tainted"; a word that is both a catalogue address
  and a plausible float is a restorable collision.
* **Fix**: restorable words are written back from the snapshot after validating
  that the owning pool pointer still resolves (`writableWord`).
* **Log**: `checkpoint entity words to restore changed=N tainted=N` and
  `checkpoint entity words restored changed=N candidates=N`
* **Note**: a third auto-discovered pool `0x009B3A5C` (1,385 entries) reported 93
  tainted words, a signature of pointer data rather than coordinates, and was
  deliberately excluded until it is identified.

### 4. Model vertex arrays (spiky geometry / stretched limbs)

* **Symptom**: after a reload, a ped's arm stretches across the map, a shoulder
  elongates, a nose becomes pinocchio-long; some textures break.
* **Root cause, proven from a capture**: vertex arrays contain coordinates whose
  float bits are also graphics-object addresses. Example, saved while deformed and
  compared with the clean checkpoint at the same addresses:

  | Address | Corrupted capture | Clean checkpoint |
  | --- | --- | --- |
  | `0x30E86418` … 26 words, stride 12 | `0x01002D40` = 2.35e-38 | `0x3FEDC2E0` = **1.857** |

  `0x3FEDC2E0` is in the catalog (66,025 entries) so it is remapped; `0x01002D40`
  is the new address, so the coordinate collapses and those vertices spike.
* **Coverage bug**: the walk iterated `id < 130` with a ped-vtable gate
  (`info[0] == 0x6953E4`). The affected array belongs to **model 158**
  (geometry `0x3099F308`, `morph[5]`, array `0x30E861D4`, length `0x4DAC`), so it
  was never scanned.
* **Fix**: use the real layout from plugin-sdk — `CBaseModelInfo` is `0x28` bytes,
  so every `CClumpModelInfo` keeps its clump at `+0x28`. The walk now covers
  `id < 400` and validates structurally: clump type 2, atomic type 1,
  `atomic[15] == clump`, geometry type 8, `morph[0] == geometry`.
* **Offline coverage check** on the clean checkpoint:
  `models=390 clumps=60 atomics=566 geometries=566 arrays=1132`, target covered.
* **Live result**: `checkpoint asset data restored changed=124 candidates=124`
  (previously 51), and no spikes across repeated loads.

### 5. Collision models (`CColModel`)

* **Motivation**: a collapsed collision shape would make a ped immune to gunfire
  (bullets are tested against spheres) with no death animation and no alarm.
* **Layout used** (plugin-sdk): bound sphere `+0x00`, bound box `+0x10`,
  counts `+0x28`, `m_pSpheres +0x34`, `m_pBoxes +0x3C`, size `0x4C`.
  Reached via `CBaseModelInfo::m_pColModel +0x1C` and
  `CPedModelInfo::m_pHitColModel +0x40`.
* **Fix**: the inline bounds and the sphere/box arrays are scanned for
  catalogue-colliding floats and restored like vertex data.
* **Evidence**: the old archive reports `col models=241 withSpheres=186
  modelsWithHits=0`, so collision data was intact there; the pass is insurance.

### 6. Path tables (pre-existing, documented here for completeness)

* 20,400 packed 16-bit connections at `0x9EE7EC` — rewritten by the provider as if
  they were pointers, changing pedestrian search draw counts. Restored from the
  verified snapshot after load (`checkpoint path connections restored changed=N`).
* Path-node first-connection index at `+12` of the 20-byte records at `0x9B3E6C`
  (Baron3 boat-return crash at `0x437B3D`).
* Sector pool flags at `0x9E9058`-family restored from the snapshot.

## Diagnostics and switches

| Marker / flag | Effect |
| --- | --- |
| `no-restore.v1` / `-NoRestore` | Skips **all** table and arena repairs (A/B control). |
| `no-donor.v1` / `-NoDonorRestore` | Skips only the start-snapshot donor repairs (streaming + transmission). |
| `float-restore.v1` | Enables the unsafe address-keyed float pass. **Do not use**; see below. |
| `trace-script-commands.v1` / `-TraceScriptCommands` | Logs every script command executed per frame and shows the Commands block in the telemetry HUD. |
| `constant-rng.v1` / `-ConstantRng` | Reseeds the game RNG to 42 at pads/process/world entries. Diagnostic only. |

Counters to watch on every checkpoint load:

```
checkpoint entity words to restore changed=N tainted=N      -> tainted must be 0
checkpoint streaming states repaired from start snapshot changed=N  -> must be 0
checkpoint transmission data repaired from start snapshot changed=N -> must be 0
checkpoint asset data restored changed=N                    -> stable across loads
```

## Failed approaches (kept so they are not repeated)

**Address-keyed float restore.** A pass that restored *every* catalogue∩float word
by snapshot address reported `changed=3105 of 3341` and crashed the game at
`gta-vc.exe+0x227802` (`access read 43E52760`, a float bit pattern dereferenced as a
pointer). Cause: with `ForceRecreate` the provider recreates objects at new
addresses, so snapshot addresses no longer identify the same field. Only
structurally validated writes are safe. The pass is disabled behind a marker.

**Third pool by hard-coded address.** `0x0097C264` was assumed to be a pool; live
discovery showed it does not resolve to a `CPool`. Three globals
(`0x00C00BBC`, `0x00C01FBC`, `0x00C06A80`) resolve to the same struct whose
`entries`/`flags` lie outside the real arena — false positives from an
over-permissive validation range.

## Results

* **20,166-frame take** (59,515 → 79,681, 11 min 12.7 s at 29.98 fps) replayed
  **frame-exact**: 20 batches × 1,000 + 166, `replayed=20166 frames match`,
  `issues=no`.
* **Checkpoint cleanliness**: three save → load → save → load cycles on the fixed
  build all report `tainted=0` and `changed=0` donor repairs, including a reload of
  a checkpoint that had itself been loaded and re-saved.
* **Graphics**: no spikes or stretched limbs across ~10 loads after the model-array
  fix.

## Known gaps

* The **ped pool** has not been located: its pointer is not a bare global in the
  scanned data range, and pool auto-discovery found only the three known pools.
  Ped instance state (health/AI) is therefore not repaired.
* **HUD/big-message state** is not part of the gameplay digest and varies between
  loads (the "MISSION PASSED" banner can be missing on a given load). Cosmetic.
* **Silent streaming misses** that are not visible in the streaming table cannot be
  detected from the file; only a functional test exposes them.
* The provider still remaps on every load, so every fix must be applied on every
  load; the snapshot files themselves are not rewritten.
