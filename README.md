# NXTCacheLibrary

A C++20 library for reading the RuneScape **NXT** game cache — the
sqlite-backed `js5-*.jcache` files the NXT client stores on disk, and the live
JS5 binary protocol the client uses to fetch them.

It decodes the cache's config types into plain structs (and JSON), exposes a
flat C ABI so non-C++ hosts can consume it, and ships two command-line tools
built on top.

## What it does

- **Read a local cache** — open a directory of `js5-*.jcache` files and pull
  archives, files, and decoded config types out of it.
- **Read the live cache** — fetch `jav_config`, run the JS5 handshake, and
  stream archives straight from Jagex's content servers. Usable standalone, or
  as a transparent fallback for archives missing from a local cache.
- **Decode config types** — npc, item, loc, seq, varbit, enum, struct, inv,
  param, quest, underlay, overlay, worldmap, dbrow, interfaces, sprites,
  models, gamevals, stylesheets (UI skins), stat (skill) definitions, and
  map/loc spawns.
- **Disassemble clientscripts** — decode CS2 scripts (index 12) into header,
  instructions and switch tables, given a per-revision opcode table.
- **Build map-square clip grids** — directional per-tile collision flags plus
  the interactable scenery crossings that sit alongside them, for pathfinding
  consumers.
- **Render item icons** — rasterise an item's inventory model to RGBA/BMP with
  supersampling and optional background compositing.

## Layout

| Path | What lives there |
|---|---|
| `src/core/` | Cache/archive/index primitives, buffer, container decode |
| `src/network/` | jav_config fetch, JS5 socket protocol, compression |
| `src/config_types/` | Per-type decoders (item, npc, loc, interfaces, ...) |
| `src/maps/` | Map-square clip grids, loc spawns, crossings |
| `src/render/` | Item icon rasteriser |
| `src/c_api/` | Flat C ABI (`nxtcache_c.h`) + tests |
| `src/dumper/` | `nxtcache-dumper` CLI |
| `src/mirror/` | `nxtcache-mirror` CLI |
| `src/gzip/` | Vendored mapbox/gzip-hpp (see THIRD_PARTY_NOTICES.md) |

## Building

Requires CMake >= 3.15 and a C++20 compiler. Dependencies (sqlite3, zlib,
bzip2, liblzma, curl) are fetched automatically by vcpkg at configure time;
nlohmann/json comes in via FetchContent. No manual dependency setup.

```sh
cmake -B build
cmake --build build --config Release
```

The build produces `NXTCache` (shared library) plus `nxtcache-dumper` and
`nxtcache-mirror`. Turn the tools off with `-DNXTCACHE_BUILD_DUMPER=OFF` /
`-DNXTCACHE_BUILD_MIRROR=OFF`.

On Windows the static-md vcpkg triplet is used so static dependencies are baked
into `NXTCache.dll` while the dynamic CRT is kept — required for loading the
library from a JVM without CRT heap-ownership conflicts.

## Tools

### `nxtcache-dumper`

Decodes cache types to JSON on stdout or to a file.

```sh
# every item in a local cache, pretty-printed
nxtcache-dumper --type item --cache /path/to/jcache --pretty

# one npc, straight from the live servers
nxtcache-dumper --type npc --id 1 --source live

# one interface JSON file per archive (streams; required for bulk dumps)
nxtcache-dumper --type if --cache /path/to/jcache --out-dir ./interfaces

# render an item's inventory icon to a BMP
nxtcache-dumper --type itemicon --id 4151 --cache /path/to/jcache \
                --width 64 --height 64 --out whip.bmp

# bake the Java host's gameval.sqlite (name index, schema v1) from the local
# cache; live caches ship the gameval index (67) from 951-1 on
nxtcache-dumper --type gameval --cache /path/to/jcache --sqlite gameval.sqlite

# disassemble every CS2 clientscript (index 12), one file per script
nxtcache-dumper --type clientscript --cache /path/to/jcache \
                --opcodes opcodes.json --out-dir ./scripts

# which scripts use opcodes 940 or 1271
nxtcache-dumper --type clientscript --cache /path/to/jcache \
                --opcodes opcodes.json --grep-op 940,1271

# one stylesheet (UI skin, index 60) with its parent chain resolved
nxtcache-dumper --type stylesheet --id 117 --cache /path/to/jcache --pretty
```

Clientscript opcode numbers are reshuffled with every client build, so the
library holds no opcode table. `--opcodes` takes a per-revision JSON array of
`{ "opcode", "operand", "name"? }` objects, where `operand` is `byte`, `int`,
`var`, `varbit` or `typed_constant`. The table supplies the operand widths, so
instructions decode only with it; `--no-names` keeps it for widths and prints
raw opcode numbers.

`--help` lists every type and option.

### Stylesheets (index 60)

A stylesheet is a UI skin: a parent id plus a list of `{key, value}` pairs that
the client applies to a component (an Input field's background sprite, font,
caret colour, margins, and so on). Each group of JS5 index 60 is one sheet, and
the group id is the stylesheet id. The format, from the 951-4 client
(`StyleSheet__Decode`), is:

```
i16 BE parentId                    -1 = none
u16 BE count
count x { u8 valueType             must be 0, or the client drops the sheet
          i32 BE keyHash           Java String.hashCode of the property name
          i32 BE value }
```

Inside a sheet the first entry for a key wins; a key the sheet lacks comes from
its parent chain. `StyleSheetType` (`src/config_types/StyleSheetType.h`) decodes
one sheet, and `resolveStyleSheetValue` / `resolveStyleSheet` apply the parent
chain. `--type stylesheet` emits, per sheet:

- `entries`: the sheet's own pairs in file order;
- `resolved`: every key visible after the parent chain, with `from`, the sheet
  that supplied it.

Each pair carries `key` (the property name, e.g. `input.sprite`, or `null` when
it is unknown), `hash` (signed, so it compares directly with Java's
`String.hashCode()`), and `value`.

Key names are not stored in the cache, only their hashes. The library knows 214
names: every string in the 951-4 client binary whose hash appears in index 60.
That covers 214 of the 235 distinct hashes in the 951-4 cache, with no hash
matching two strings. The other 21 hashes match no client string, and the client
never reads them, so they stay raw.

Interface components name their skin in `InterfaceComponentDef::styleSheetId`
(JSON `styleSheetId`, header version >= 6). That field was called
`triggerScriptRef` until the 951-4 RE showed it is the stylesheet id: the client
stores it at `comp+0x8E` and applies it through `Component__SetStyleSheet`. The
cache stores it as 4 bytes, and the client keeps the low 16 bits, signed. The
old JSON key `triggerScriptRef` is gone; no consumer read it.

### `nxtcache-mirror`

Pulls the full cache over the JS5 protocol into local `js5-<N>.jcache` sqlite
files. Every blob is stored as the **raw JS5 container exactly as it arrived** —
never decompressed or re-packed — so the result reproduces the source
byte-for-byte. Retries through network hiccups and commits in per-index
transactions. The library and the dumper read a mirrored cache as well as the
game's own.

Resumable: run the same command again to continue. Stored archives that still match
the server's reference table (CRC-32) are kept, and only the rest is downloaded.
After a game update, a run **replaces** the old version: archives that changed or are
no longer listed are removed. To keep an old version, mirror into another folder.
Indices that the game does not use are left out. So are archives that a reference table
lists with compressed size 0: the server does not have them, and the output names them.
A folder that holds the game's own cache is refused. `--out` is required.

```sh
nxtcache-mirror --out ./cache
nxtcache-mirror --out ./cache --indices 2,67
```

| Exit code | Meaning |
|---|---|
| 0 | Complete, or `--help` |
| 1 | Stopped by an error |
| 2 | Bad arguments, for example no `--out`; nothing was requested or created |
| 3 | Finished, but incomplete: run the same command again |

It is 3 when archives could not be downloaded or the game was updated during the run;
the last lines of the output name the archives and indices. An archive that the server
never delivers gives 3 every time, so a script should limit its repeats. Index files of
another version that `--indices` leaves out, or whose index the game no longer has, are
named too, but the exit code stays 0: the same command would not change them.

## C ABI

`src/c_api/nxtcache_c.h` is a flat C interface for consumers that can't link
C++ (JVM/.NET/FFI hosts). Open a cache, call getters, free what you get back:

```c
nxt_cache *cache = nxt_cache_open_local("/path/to/jcache");
if (!cache) { fprintf(stderr, "%s\n", nxt_last_error()); return 1; }

char  *json = NULL;
size_t len  = 0;
if (nxt_get_json(cache, "item", 4151, &json, &len) == NXT_OK) {
    printf("%.*s\n", (int)len, json);
    nxt_free(json);
}
nxt_cache_close(cache);
```

Every entry point returns an `nxt_result`; on failure `nxt_last_error()` carries
the message. Anything handed back through an out-parameter is owned by the
caller and must be released with `nxt_free`.

Map squares are addressed by square coordinates (world tile / 64). Alongside the
clip grid (`nxt_get_mapsquare_clip`) and interactable crossings
(`nxt_get_mapsquare_crossings`), `nxt_get_mapsquare_locs` returns every static
scenery placement in a square as 12-byte `nxt_loc_spawn` records (loc id,
absolute world x/y, plane, shape, rotation), unfiltered and without loc-def
resolution. An empty square is `NXT_OK` with a NULL array; a square absent from
the cache is `NXT_ERR_NOT_FOUND`:

```c
nxt_loc_spawn *locs  = NULL;
size_t         count = 0;
if (nxt_get_mapsquare_locs(cache, 50, 50, &locs, &count) == NXT_OK) {
    for (size_t i = 0; i < count; i++)
        printf("loc %d at %u,%u,%u\n", locs[i].object_id,
               locs[i].world_x, locs[i].world_y, locs[i].plane);
    nxt_free(locs);
}
```

Stat (skill) definitions come from defaults index 28, group 9. `nxt_get_stat_info`
fills a fixed-size `nxt_stat_info` (max level, base level, XP table in use),
`nxt_get_stat_xp_table` returns the XP thresholds the stat levels against (its
own table, or the default 120-entry curve), and `nxt_stat_level_for_xp` applies
the client's XP-to-level rule. `nxt_get_stats_json` returns the whole group.

## License

MIT — see [LICENSE](LICENSE).

Third-party components are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

This project is an independent, clean-room effort for reading cache files the
NXT client has already downloaded. It is not affiliated with, endorsed by, or
sponsored by Jagex Ltd. RuneScape is a trademark of Jagex Ltd. No game assets
are distributed in this repository.
