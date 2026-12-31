/*
 * NXTCache C ABI — stable extern "C" surface intended for FFI consumers
 * (Java + Project Panama, .NET P/Invoke, Python ctypes, etc.).
 *
 * Conventions
 * -----------
 *  - Lifetimes: opaque handles created by nxt_cache_open_* must be released
 *    with nxt_cache_close. Output buffers from getters are allocated by the
 *    library and must be released with nxt_free.
 *  - Strings: char* outputs are NUL-terminated UTF-8. *_len fields contain
 *    the byte length excluding the NUL.
 *  - Errors: functions returning nxt_result return 0 on success, non-zero
 *    on failure. Call nxt_last_error() (thread-local) to get a human-readable
 *    message.
 *  - Threading: a single nxt_cache handle is NOT safe for concurrent use.
 *    nxt_last_error()'s buffer is thread-local.
 */

#ifndef NXTCACHE_C_H
#define NXTCACHE_C_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
  #if defined(NXTCACHE_BUILDING)
    #define NXT_API __declspec(dllexport)
  #else
    #define NXT_API __declspec(dllimport)
  #endif
#else
  #define NXT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nxt_cache nxt_cache;
typedef int             nxt_result;

#define NXT_OK            0
#define NXT_ERR_INVALID   1   /* invalid argument or handle */
#define NXT_ERR_NOT_FOUND 2   /* requested entry doesn't exist */
#define NXT_ERR_DECODE    3   /* the data is there but cannot be decoded; see below */
#define NXT_ERR_IO        4   /* sqlite or network I/O failure; see below */
#define NXT_ERR_INTERNAL  5   /* unexpected exception */

/* Damaged cache data. An archive or an index's reference table that is stored but
   damaged (it does not decompress, or its table of files or archives is wrong) is an
   error, never NXT_ERR_NOT_FOUND: that code means the cache does not hold the entry.
   Most calls return NXT_ERR_DECODE for it. The calls for raw files, archive and type
   ids, index versions, single varps, stats and ClientScripts return NXT_ERR_IO.
   nxt_last_error() names the index and archive. Nothing damaged is kept: once the
   cache is repaired, the same handle reads it. A call that runs out of memory may use
   the same codes, with a message about the allocation instead.

   A cache the game has not finished updating is not damaged. An archive that is still
   older than the reference table is read by position: a listed file it does not hold is
   absent, and a file can come back under the id of a neighbour, without an error. */

/* ---- Lifecycle ---------------------------------------------------------- */

/* Open a cache backed by local sqlite jcache files in the given directory.
   Returns NULL on failure (call nxt_last_error). */
NXT_API nxt_cache *nxt_cache_open_local(const char *cache_path);

/* Open a cache backed entirely by the live Jagex JS5 servers.
   Performs jav_config.ws fetch + handshake before returning. */
NXT_API nxt_cache *nxt_cache_open_live(void);

/* Open a cache backed by the BETA Jagex JS5 endpoint
   (https://world1.runescape.com/jav_config_beta.ws?binaryType=3). */
NXT_API nxt_cache *nxt_cache_open_live_beta(void);

/* Enable transparent live-JS5 fallback on a local cache. After this call,
   any read against the local sqlite that finds no blob will be fetched
   from the network. No-op for caches opened with nxt_cache_open_live. */
NXT_API nxt_result nxt_cache_enable_live_fallback(nxt_cache *cache);

/* Same as nxt_cache_enable_live_fallback, but uses the BETA jav_config + JS5
   endpoint. Must be called BEFORE any read that needs the fallback. */
NXT_API nxt_result nxt_cache_enable_live_fallback_beta(nxt_cache *cache);

/* ---- Caller-supplied JS5 server config ---------------------------------
 *
 * The plain live entry points (nxt_cache_open_live, nxt_cache_enable_live_fallback,
 * nxt_fetch_master_crcs) fetch their own jav_config from
 * http://world3.runescape.com/jav_config.ws?binaryType=2. A caller that already
 * holds a server config (for instance one fetched with its own binaryType and
 * cookies) passes it through the *_with_config variants below instead, and the
 * library then makes no jav_config request at all: it goes straight to the
 * JS5 handshake. Connect and I/O timeouts are the library defaults (10 s / 30 s).
 *
 * Validation (any failure -> NXT_ERR_INVALID, nothing is contacted):
 *   - config is non-NULL and config->struct_size == sizeof(nxt_js5_server_config)
 *   - key is non-NULL and exactly 32 characters (the JS5 handshake key)
 *   - build_major > 0 and build_minor >= 0
 * The key is never written to nxt_last_error() or any log.
 *
 * Versioning: struct_size must equal sizeof(nxt_js5_server_config) EXACTLY, on
 * purpose. This is v1. A future v2 that appends fields will accept both its own
 * size and the v1 size (40), so a caller built against this header keeps working
 * unchanged; a size the library does not know is always rejected.
 *
 * Ownership: the strings behind key and host are copied during the call. The
 * library keeps no pointer into the struct or its strings, so the caller may
 * free or overwrite them as soon as the call returns.
 *
 * Layout (64-bit): implicit padding at [4..7] and [34..39]; zero-initialise the
 * struct, then set struct_size. */
typedef struct nxt_js5_server_config
{
    uint32_t    struct_size;  /* [0]  IN: caller sets sizeof(nxt_js5_server_config); must
                                      match exactly (see Versioning above). */
    const char *key;          /* [8]  jav_config param 29: the 32-char JS5 key. Required.
                                      Copied during the call. */
    int32_t     build_major;  /* [16] jav_config server_version. Required, > 0. */
    int32_t     build_minor;  /* [20] Usually 1. >= 0. */
    const char *host;         /* [24] JS5 content host (jav_config param 37, else 49).
                                      NULL or "" = "content.runescape.com".
                                      Copied during the call. */
    uint16_t    port;         /* [32] 0 = 43594. */
} nxt_js5_server_config;

/* Layout pins for 64-bit targets, checked in every C11 / C++ translation unit
   that includes this header. Older C modes and 32-bit targets skip them. */
#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFu && defined(__cplusplus)
  #define NXT_JS5_LAYOUT_ASSERT(cond, msg) static_assert(cond, msg)
#elif UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFu && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  #define NXT_JS5_LAYOUT_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
  #define NXT_JS5_LAYOUT_ASSERT(cond, msg)
#endif
NXT_JS5_LAYOUT_ASSERT(sizeof(nxt_js5_server_config) == 40, "nxt_js5_server_config is a fixed 40-byte ABI on 64-bit");
NXT_JS5_LAYOUT_ASSERT(offsetof(nxt_js5_server_config, struct_size) == 0, "nxt_js5_server_config layout drifted");
NXT_JS5_LAYOUT_ASSERT(offsetof(nxt_js5_server_config, key) == 8, "nxt_js5_server_config layout drifted");
NXT_JS5_LAYOUT_ASSERT(offsetof(nxt_js5_server_config, build_major) == 16, "nxt_js5_server_config layout drifted");
NXT_JS5_LAYOUT_ASSERT(offsetof(nxt_js5_server_config, build_minor) == 20, "nxt_js5_server_config layout drifted");
NXT_JS5_LAYOUT_ASSERT(offsetof(nxt_js5_server_config, host) == 24, "nxt_js5_server_config layout drifted");
NXT_JS5_LAYOUT_ASSERT(offsetof(nxt_js5_server_config, port) == 32, "nxt_js5_server_config layout drifted");
#undef NXT_JS5_LAYOUT_ASSERT

/* nxt_cache_open_live, against the caller's server config. Returns NULL on
   failure (call nxt_last_error): an invalid config, or the connect/handshake. */
NXT_API nxt_cache *nxt_cache_open_live_with_config(const nxt_js5_server_config *config);

/* nxt_cache_enable_live_fallback, against the caller's server config. Returns
   NXT_ERR_INVALID for a null handle or invalid config, NXT_ERR_IO if the
   connect/handshake fails. Still a no-op (NXT_OK) on a live cache or a cache
   whose fallback is already enabled; the config is validated either way. */
NXT_API nxt_result nxt_cache_enable_live_fallback_with_config(nxt_cache *cache,
                                                              const nxt_js5_server_config *config);

/* Release a cache handle. Safe to pass NULL. */
NXT_API void nxt_cache_close(nxt_cache *cache);

/* Returns the last error message produced on this thread, or empty string
   if there has been none. Pointer is owned by the library — do not free. */
NXT_API const char *nxt_last_error(void);

/* ---- Memory ------------------------------------------------------------- */

/* Free a buffer returned by any getter (uint8_t* or char*). Safe to pass NULL. */
NXT_API void nxt_free(void *ptr);

/* ---- Master reference table CRCs --------------------------------------- */

/* Connect to the live JS5 server, fetch the master reference table
   (file 255,255), and return the per-major CRC list in major-id order.
   *out_crcs is a freshly allocated array of *out_count uint32 values
   (caller frees with nxt_free). The CRCs are intended for the rs2client
   login packet (state 80's LM+24+106232..+106240 array). */
NXT_API nxt_result nxt_fetch_master_crcs(uint32_t **out_crcs, size_t *out_count);

/* nxt_fetch_master_crcs, against the caller's server config (see
   nxt_js5_server_config): no jav_config request is made. NXT_ERR_INVALID for a
   null output or an invalid config. On any failure with non-NULL outputs,
   *out_crcs is NULL and *out_count is 0. */
NXT_API nxt_result nxt_fetch_master_crcs_with_config(const nxt_js5_server_config *config,
                                                     uint32_t **out_crcs, size_t *out_count);

/* ---- Raw archive access ------------------------------------------------- */

/* Read a single file from (index_id, archive_id, file_id) into a freshly
   allocated buffer. *out_data is owned by caller; release with nxt_free.
   Sets *out_size to the byte length. */
NXT_API nxt_result nxt_read_file_raw(nxt_cache *cache,
                                     int index_id, int archive_id, int file_id,
                                     uint8_t **out_data, size_t *out_size);

/* List every archive id present in an index. *out_ids is a freshly allocated
   array of *out_count ints (caller frees with nxt_free); *out_count may be 0
   (the pointer is still non-NULL and must be freed). For the map index (5)
   each id encodes a square: square_x = id & 0x7F, square_y = id >> 7. */
NXT_API nxt_result nxt_list_archive_ids(nxt_cache *cache, int index_id,
                                        int **out_ids, size_t *out_count);

/* The version in an index's reference table. It identifies the index's content as the
   server published it; a local cache may not hold every archive of that version yet.
   Reads no archive.

   Returns:
     NXT_OK            *out_version is the version. Any value is real, 0 and negative
                       ones included. A table that lists no archives counts too, unlike
                       in nxt_gameval_index_version.
     NXT_ERR_NOT_FOUND unavailable: no reference table could be read for the index, or
                       it is format 5, which has no version.
     NXT_ERR_INVALID   cache or out_version is NULL, or index_id is outside 0..254
                       (255 is the master table, not an index).
     NXT_ERR_IO        reading the table threw: for example, it is damaged, or a live
                       cache lost its connection.
   Go by the return code, never by the value. On any non-OK return with a non-NULL
   out_version, *out_version is 0. The reason is in nxt_last_error().

   A local cache without the live fallback makes no network request and never creates a
   missing cache file. With the fallback, a stored table that can be read is still used
   first; the server is asked when there is none, or when the file cannot be read (for
   example, while the game has it locked). NXT_OK does not say which of the two answered:
   a caller that needs the local version leaves the fallback off for that handle. A failed
   fetch or a damaged server table is NXT_ERR_NOT_FOUND. Enable the fallback BEFORE this
   call.

   The handle keeps the table, or the finding that there is none, and gives the same
   answer from then on. That includes a table that was only locked at the first call.
   Open a new handle for the current version.

   Libraries older than this call do not export it. A host that resolves exports by name
   should treat a missing one as "unavailable". */
NXT_API nxt_result nxt_index_version(nxt_cache *cache, int index_id, int32_t *out_version);

/* ---- GameVals (JS5 index 67) -------------------------------------------
 *
 * Symbolic id<->name tables for scriptable types (loc, npc, obj, component,
 * var_player, mapelement, ...). Each index-67 archive is one type's whole
 * table; the type name maps to a fixed archive id (see config_types/GameVal.h).
 * Names are stored UPPERCASE. Every source works: a local cache (the live
 * client ships js5-67.jcache from 951-1 on, so nxt_cache_open_local on the
 * game's cache dir is the normal path), nxt_cache_open_live(), or
 * nxt_cache_open_live_beta(). On a local cache from before 951-1 these return
 * NXT_ERR_NOT_FOUND. The tables are returned raw: var_* groups still carry
 * their packed '_'-prefixed bit table (see splitGameValBitTable).
 */

/* One group's table as JSON: { "type", "archive", "count", "entries": { id:name } }.
   group_name is a canonical name ("loc", "npc", "var_player", ...). Returns
   NXT_ERR_INVALID for an unknown name, NXT_ERR_NOT_FOUND if the group archive is
   absent. NUL-terminated UTF-8; free *out_json with nxt_free. */
NXT_API nxt_result nxt_get_gameval_group_json(nxt_cache *cache, const char *group_name,
                                              char **out_json, size_t *out_len);

/* Every gameval group in one document:
   { "index":67, "total":N, "groups": { "loc": {archive,count,entries}, ... } }.
   NUL-terminated UTF-8; free *out_json with nxt_free. */
NXT_API nxt_result nxt_dump_gamevals_json(nxt_cache *cache, char **out_json, size_t *out_len);

/* ---- gameval.sqlite ------------------------------------------------------
 *
 * Bake the gameval name index the Java host reads (gameval.sqlite, schema v1)
 * from any cache handle, and probe cheaply whether a baked one is still current.
 * These produce the same database as `nxtcache-dumper --type gameval --sqlite`
 * from the same cache: identical gameval rows, schema and meta keys (only the
 * values of meta.generator and meta.built differ).
 *
 * Intended use (the host's startup):
 *     open the local cache [+ enable the live fallback]
 *     rc = nxt_gameval_index_version(cache, &v)
 *     rc == NXT_OK and the existing DB's meta.index_version == decimal(v)
 *         -> keep the DB
 *     rc == NXT_OK otherwise -> close any reader of the DB, nxt_build_gameval_db
 *     rc == NXT_ERR_NOT_FOUND -> this cache has no gamevals; keep whatever DB exists
 *
 * "Index 67 absent" is one predicate shared by both calls: index 67's reference
 * table lists no archives. That is a cache with no js5-67.jcache, an empty one,
 * or one from before 951-1, after the live fallback if it is enabled. Both calls
 * return NXT_ERR_NOT_FOUND for it and for nothing else. A cache that lacks
 * js5-67.jcache is only read: no file is created in the cache directory.
 *
 * Enable the live fallback, if wanted, BEFORE either call. Both load index 67's
 * reference table into the handle, and a table loaded without the fallback is
 * not re-read when the fallback is enabled later.
 *
 * Threading: the same as every other export. A handle must not be used by two
 * threads at once, and nxt_last_error() is per thread. Calls on different
 * handles may run concurrently, except two builds to the same out_path. */

/* Index 67's reference-table version: the exact value nxt_build_gameval_db
   writes as meta.index_version (meta stores it as a decimal string with no
   padding: "-12" or "1729"). Decodes nothing, and never reads an archive.

   Returns:
     NXT_OK            *out_version is the version.
     NXT_ERR_NOT_FOUND index 67 is absent (see above). *out_version is 0.
     NXT_ERR_INVALID   cache or out_version is NULL.
     NXT_ERR_IO        reading the reference table threw (for example, a live
                       source that lost its connection).
   On any non-OK return with a non-NULL out_version, *out_version is 0. The
   reason is in nxt_last_error(). */
NXT_API nxt_result nxt_gameval_index_version(nxt_cache *cache, int32_t *out_version);

/* Decode every index-67 archive of `cache`, check the bit tables against the
   varbit configs (index 2 archive 69) when the cache lists them, and write
   gameval.sqlite to out_path. Configs that are listed but missing or unreadable
   are NXT_ERR_DECODE, not a skipped check.

   out_path        UTF-8, not NULL or empty. Its directory must exist.
   extra_meta_json NULL, or a UTF-8 JSON object whose values are all strings,
                   e.g. {"host_version":"1.4.2"}. Each pair becomes one meta row.
                   The keys the library writes are reserved and are rejected:
                   schema_version, built, groups, rows, bit_table_check,
                   generator, source, cache, build, index_version, source_mtime.

   The library writes these meta keys:
     schema_version  "1"
     built           local time, "YYYY-MM-DD HH:MM:SS"
     generator       "nxt_build_gameval_db"
     source          local | local+live-fallback | local+beta-fallback | live | beta
                     (a fallback enabled with nxt_cache_enable_live_fallback_with_config
                     reads as +live-fallback; nxt_cache_open_live_with_config as live)
     cache           the absolute cache directory, or the JS5 endpoint
     build           the JS5 server build (live and beta sources only)
     index_version   nxt_gameval_index_version()'s value
     source_mtime    js5-67.jcache's mtime (local sources, when that file exists)
     groups, rows, bit_table_check   the builder's counts and bit-table result

   Atomicity: the database is written to "<out_path>.partial" and renamed over
   out_path only once it is complete. An existing out_path is REPLACED; there is
   no refuse-if-exists mode. If the call fails, out_path is untouched (a previous
   DB stays byte-for-byte as it was) and the .partial file is deleted. A stale
   .partial file left by a crashed process is deleted when the next build starts.
   On Windows the final rename fails, with NXT_ERR_IO and the old DB kept, while
   any process holds out_path open without FILE_SHARE_DELETE. sqlite, and
   sqlite-jdbc with it, opens files that way, so close every connection to
   out_path before rebuilding it.

   Returns:
     NXT_OK            out_path holds the new database.
     NXT_ERR_INVALID   NULL or empty argument, malformed extra_meta_json, a
                       non-string value, or a reserved key. Nothing is written.
     NXT_ERR_NOT_FOUND index 67 is absent (see above). Nothing is written.
     NXT_ERR_DECODE    an archive that index 67 lists is missing or decodes to
                       nothing, or a bit table maps onto varbits of another domain.
                       Also when an archive is stored at another version than
                       index 67 lists, older or newer: the game cache is part-way
                       through an update. Retry once the game has finished
                       updating, on a newly opened handle, because a handle keeps
                       the reference table it loaded. A cache that stores no
                       versions (nxtcache-mirror's) is not checked.
     NXT_ERR_IO        sqlite failed, or the .partial file could not be cleared or
                       renamed over out_path (unwritable directory, out_path is a
                       directory, or out_path is held open).
     NXT_ERR_INTERNAL  out of memory, or an unexpected exception.
   The reason is in nxt_last_error(). The call can take seconds; it holds no
   lock beyond the handle the caller already must not share. */
NXT_API nxt_result nxt_build_gameval_db(nxt_cache *cache, const char *out_path,
                                        const char *extra_meta_json);

/* ---- Map collision ------------------------------------------------------
 *
 * Decode the directional clip grid for one map square (cache index 5). The
 * square is addressed by its square coordinates (world tile / 64). The output
 * is a freshly allocated, packed [4][64][64] array of uint32 clip words:
 * plane-major, then x (west-east, 0..63), then y (south-north, 0..63).
 * *out_count is the word count (always 4*64*64 = 16384). The caller frees
 * *out_clip with nxt_free. When out_plane_mask is non-NULL it receives a mask
 * with bit p set if plane p holds any non-zero tile. Returns NXT_ERR_NOT_FOUND
 * if the square is absent from the cache. Clip flag bit meanings are documented
 * in maps/MapSquare.h (ClipFlag).
 */
NXT_API nxt_result nxt_get_mapsquare_clip(nxt_cache *cache, int square_x, int square_y,
                                          uint32_t **out_clip, size_t *out_count,
                                          uint8_t *out_plane_mask);

/* ---- Map crossings ------------------------------------------------------
 *
 * Interactable scenery crossings (doors, climb-overs, ladders/stairs, agility
 * shortcuts) found in one map square. Unlike the clip grid these carry the loc
 * id + geometry a navigation consumer needs to bake an interactable transition;
 * the CLIP_* bits alone cannot name the loc. Coordinates are absolute world
 * tiles. `option_index` is the 0-based right-click option slot to invoke
 * (0xFF = none). `climb_dir` is meaningful only for NXT_CROSSING_PLANE_CHANGE:
 * bit0 = climbs up, bit1 = climbs down.
 */

#define NXT_CROSSING_DOOR         0
#define NXT_CROSSING_CLIMBOVER    1
#define NXT_CROSSING_PLANE_CHANGE 2
#define NXT_CROSSING_AGILITY      3

#define NXT_CLIMB_UP   0x1
#define NXT_CLIMB_DOWN 0x2

typedef struct nxt_crossing
{
    int32_t  object_id;
    uint16_t world_x;
    uint16_t world_y;
    uint8_t  plane;
    uint8_t  shape;
    uint8_t  rotation;
    uint8_t  kind;          /* NXT_CROSSING_* */
    uint8_t  size_x;
    uint8_t  size_y;
    uint8_t  option_index;  /* 0-based option slot, 0xFF if none */
    uint8_t  climb_dir;     /* PLANE_CHANGE only: bit0 up, bit1 down */
} nxt_crossing;

/* Decode the interactable crossings for one map square (cache index 5). On
   success *out_crossings is a freshly allocated array of *out_count records
   (free with nxt_free); an empty square yields *out_crossings == NULL and
   *out_count == 0 with NXT_OK. Returns NXT_ERR_NOT_FOUND if the square is absent.
   Crossing kind/field meanings are documented above and mirror maps::Crossing. */
NXT_API nxt_result nxt_get_mapsquare_crossings(nxt_cache *cache, int square_x, int square_y,
                                               nxt_crossing **out_crossings, size_t *out_count);

/* Decode one map square's clip grid AND its interactable crossings in a single
   pass. Both nxt_get_mapsquare_clip and nxt_get_mapsquare_crossings run the
   whole landscape decode internally, so a consumer that wants both (a
   navigation baker does) pays for that decode twice; this entry runs it once
   and publishes both results. Output and error conventions are exactly those of
   the two single-result entries: *out_clip is a freshly allocated packed
   [4][64][64] uint32 array (*out_clip_count == 4*64*64), *out_crossings is a
   freshly allocated array of *out_crossing_count records (NULL / 0 for a square
   with none), both freed with nxt_free, out_plane_mask is optional, and an
   absent square yields NXT_ERR_NOT_FOUND. On any failure no buffer is published
   and the caller has nothing to free. */
NXT_API nxt_result nxt_get_mapsquare_clip_and_crossings(nxt_cache *cache, int square_x, int square_y,
                                                       uint32_t **out_clip, size_t *out_clip_count,
                                                       uint8_t *out_plane_mask,
                                                       nxt_crossing **out_crossings,
                                                       size_t *out_crossing_count);

/* ---- Map location placements --------------------------------------------
 *
 * Every static scenery (loc) placement in one map square's location stream
 * (cache index 5, file 0), exactly as stored. Unlike the crossings above this
 * is unfiltered (every loc, interactable or not) and resolves no loc defs:
 * no terrain, collision, footprint or bridge adjustment, so `plane` is the
 * stored plane. Coordinates are absolute world tiles (square base + local), so
 * world_x >> 6 == square_x and world_y >> 6 == square_y for every record.
 * Mirrors maps::LocSpawn.
 */

/* Fixed-size POD, 12 bytes, no implicit padding. Offsets in brackets. */
typedef struct nxt_loc_spawn
{
    int32_t  object_id;     /* [0]  loc type id placed here */
    uint16_t world_x;       /* [4]  absolute world tile x */
    uint16_t world_y;       /* [6]  absolute world tile y */
    uint8_t  plane;         /* [8]  0..3, as stored (no bridge adjustment) */
    uint8_t  shape;         /* [9]  RT4 loc shape */
    uint8_t  rotation;      /* [10] 0..3 */
    uint8_t  _pad;          /* [11] always 0 */
} nxt_loc_spawn;

/* Layout pins, checked in every C11 / C++ translation unit that includes this
   header. Older C modes skip them. */
#if defined(__cplusplus)
  #define NXT_LOC_LAYOUT_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  #define NXT_LOC_LAYOUT_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
  #define NXT_LOC_LAYOUT_ASSERT(cond, msg)
#endif
NXT_LOC_LAYOUT_ASSERT(sizeof(nxt_loc_spawn) == 12, "nxt_loc_spawn is a fixed 12-byte ABI");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, object_id) == 0, "nxt_loc_spawn layout drifted");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, world_x) == 4, "nxt_loc_spawn layout drifted");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, world_y) == 6, "nxt_loc_spawn layout drifted");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, plane) == 8, "nxt_loc_spawn layout drifted");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, shape) == 9, "nxt_loc_spawn layout drifted");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, rotation) == 10, "nxt_loc_spawn layout drifted");
NXT_LOC_LAYOUT_ASSERT(offsetof(nxt_loc_spawn, _pad) == 11, "nxt_loc_spawn layout drifted");
#undef NXT_LOC_LAYOUT_ASSERT

/* Decode every loc placement in one map square (cache index 5, file 0). On
   success *out_locs is a freshly allocated array of *out_count records (free
   with nxt_free); a square with no placements yields *out_locs == NULL and
   *out_count == 0 with NXT_OK. Returns NXT_ERR_NOT_FOUND if the square is absent,
   and NXT_ERR_INVALID for a null handle / out parameter or a square outside
   0 <= square_x < 128, 0 <= square_y < 1024 (the range whose world tiles fit
   the uint16 fields). On any failure with non-NULL out parameters, *out_locs
   is NULL and *out_count is 0, so the caller has nothing to free. */
NXT_API nxt_result nxt_get_mapsquare_locs(nxt_cache *cache, int square_x, int square_y,
                                          nxt_loc_spawn **out_locs, size_t *out_count);

/* ---- World map element placements ----------------------------------------
 *
 * Where the world map places its elements (cache index 41): one record per
 * placement, naming the WME definition that nxt_get_worldmap_json(element_id)
 * decodes. Each index-41 archive is one world map area; the archive id is the
 * area id (nxt_list_archive_ids(cache, 41, ...) enumerates them). File 1 of an
 * area holds `u16 count` then count x { i32 packed coord, u16 element id,
 * u8 flags }; an area without a file 1 places nothing.
 *
 * These are the world map's own elements: area and place labels, quest starts,
 * lodestones, fairy rings, dungeon entrances and exits, and similar. Most
 * minimap function icons (banks, altars, trees, anvils) are not here; they come
 * from loc definitions placed in map squares (nxt_get_mapsquare_locs).
 *
 * Coordinates are tiles in the area's map space. For nearly every placement
 * that is the world tile. The exception is the main overview area, which draws
 * a few regions (Prifddinas, Ashdale, ...) at a position other than their real
 * one. Their elements are placed at the drawn position there, and placed again
 * at the real tile in the region's own area. Keep area_id when you need world
 * tiles, and do not assume one element id has one position.
 */

/* Fixed-size POD, 16 bytes, no implicit padding. Offsets in brackets. */
typedef struct nxt_wme_placement
{
    int32_t  area_id;       /* [0]  world map area (index-41 archive id) */
    int32_t  element_id;    /* [4]  WME definition id (nxt_get_worldmap_json) */
    uint16_t world_x;       /* [8]  tile x in the area's map space */
    uint16_t world_y;       /* [10] tile y in the area's map space */
    uint8_t  plane;         /* [12] 0..3 */
    uint8_t  flags;         /* [13] raw trailing byte of the record; meaning not pinned */
    uint16_t _pad;          /* [14] always 0 */
} nxt_wme_placement;

#if defined(__cplusplus)
  #define NXT_WME_LAYOUT_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  #define NXT_WME_LAYOUT_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
  #define NXT_WME_LAYOUT_ASSERT(cond, msg)
#endif
NXT_WME_LAYOUT_ASSERT(sizeof(nxt_wme_placement) == 16, "nxt_wme_placement is a fixed 16-byte ABI");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, area_id) == 0, "nxt_wme_placement layout drifted");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, element_id) == 4, "nxt_wme_placement layout drifted");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, world_x) == 8, "nxt_wme_placement layout drifted");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, world_y) == 10, "nxt_wme_placement layout drifted");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, plane) == 12, "nxt_wme_placement layout drifted");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, flags) == 13, "nxt_wme_placement layout drifted");
NXT_WME_LAYOUT_ASSERT(offsetof(nxt_wme_placement, _pad) == 14, "nxt_wme_placement layout drifted");
#undef NXT_WME_LAYOUT_ASSERT

/* Every element placement of one world map area, in file order. On success
   *out_placements is a freshly allocated array of *out_count records (free with
   nxt_free); an area that places nothing yields *out_placements == NULL and
   *out_count == 0 with NXT_OK. Returns NXT_ERR_INVALID for a null handle / out
   parameter or a negative area_id, NXT_ERR_NOT_FOUND if the area is absent, and
   NXT_ERR_DECODE if its element file is not exactly 2 + 7 * count bytes. On any
   failure with non-NULL out parameters, *out_placements is NULL and *out_count
   is 0, so the caller has nothing to free. */
NXT_API nxt_result nxt_get_worldmap_area_elements(nxt_cache *cache, int area_id,
                                                  nxt_wme_placement **out_placements,
                                                  size_t *out_count);

/* Every element placement of every world map area in the cache, areas in
   ascending id order and each area in file order. Same ownership and out-
   parameter rules as nxt_get_worldmap_area_elements. All or nothing: if any
   area's element file is malformed the call returns NXT_ERR_DECODE (naming the
   area in nxt_last_error) and no records, and if an area whose reference-table
   entry declares an element file has no data in the cache (a local cache with no
   live fallback) the call returns NXT_ERR_NOT_FOUND, naming the area, rather
   than a list that silently lacks it. An index 41 with no areas yields NXT_OK
   and no records. Areas the reference table shows without an element file are
   skipped unread; the others are read once and dropped afterwards, so a full
   sweep does not keep the areas' map geography resident. */
NXT_API nxt_result nxt_get_worldmap_elements(nxt_cache *cache,
                                             nxt_wme_placement **out_placements,
                                             size_t *out_count);

/* ---- Config-type getters (single-entry JSON) ---------------------------
 *
 * Each function returns a NUL-terminated UTF-8 JSON document describing one
 * decoded config entry. The shape matches the nxtcache-dumper output. The
 * caller frees *out_json with nxt_free. *out_len is the byte length minus
 * the trailing NUL. Returns NXT_ERR_NOT_FOUND if the id doesn't resolve.
 *
 * Every config getter here except sprite and model (npc, item, loc, seq,
 * varbit, enum, struct, inv, param, quest, underlay, overlay, worldmap, dbrow)
 * returns NXT_ERR_DECODE (naming the opcode in nxt_last_error) when the record
 * carries an opcode the decoder does not know, rather than a document missing
 * every field after it. nxt_dump_all_json still emits such a record, with an
 * extra "unknownOpcode" key that is present only in that case.
 *
 * Opcodes whose meaning is not established, under keys named for the opcode
 * (widths as the 951-4 client reads them): varbit "op16" / "op17" and inv
 * "op24" (bool flags), seq "op17" (bool flag), seq "op3" (the client discards
 * it; an array of smarts), seq "op27" (one SIGNED byte, -1 when absent;
 * "hasOp27" tells an absent op27 from a stored -1), worldmap "op250" /
 * "op251" (null or {"varbitId", "varpId", "min", "max"}), "op252" (null or
 * {"varbitId", "varpId", "elementIds"}) and "op253" (null or the same plus
 * "defaultElementId"). Element ids of 0xFFFF in op252/op253 are -1.
 *
 * Big-smart fields decode 0x7FFF as -1, as the client does: varbit "varId",
 * quest "questItemSprite", worldmap "spriteId" / "spriteId2". A quest
 * "name" / "listName" whose flag byte is non-zero is empty.
 *
 * The quest's progressVarbits holds
 * opcodes 4 and 22 alike; varpRequirements / varbitRequirements are opcodes
 * 18 / 19 as [{"varp"|"varbit": id, "min", "max", "description"}].
 *
 * npc static fields. A key is always present; when the record lacks the field it holds the
 * client's own default, given here. -1 means none.
 *   bool:  isOnMiniMap true, isActive true, walkSmoothing true, attackOpHasPriority true,
 *          castsShadows true, isAlwaysOnTop false, isAlwaysOnBottom false,
 *          isFamiliar false
 *   int:   gridSize 1; wanderRange 5; maxRange, never below wanderRange, and
 *          wanderRange + 2 when the record does not set it (so 7);
 *          turnSpeed 32 (0 is a real value); resizeX / resizeY / resizeZ 128, where 128 is
 *          a scale of 1.0; priorityOffset 0, SIGNED (-128..127); overlayHeight -1;
 *          basId -1; mapElementId -1 (a worldmap element id); roughBounding -1, an integer
 *          and not a flag (0 differs from absent)
 *   sound: backgroundSoundReady / Crawl / Walk / Run -1; backgroundSoundRange 0;
 *          backgroundSoundDropoffRange 0; backgroundSoundVolume 255 (0..255)
 *   cursors: six cursor ids, -1 for none. Entries 0..4 match "options" by index; entry 5
 *          is the option the client adds itself (Examine), which "options" does not hold.
 *   customBounding: null, or {"min": [x, y, z], "max": [x, y, z]} in integers.
 *
 * Deprecated npc keys, each always equal to the key it is an alias of. Seven were
 * misnamed; drawMapDot only had a wrong default. Read the new key instead:
 *   drawMapDot = isOnMiniMap, rotation = turnSpeed, isVisible = isActive,
 *   isClickable = walkSmoothing, walkAnimationId = backgroundSoundReady,
 *   rotate180Animation = backgroundSoundCrawl,
 *   rotate90RightAnimation = backgroundSoundWalk,
 *   rotate90LeftAnimation = backgroundSoundRun.
 * The meaning of npc "animateIdle" is not established.
 */

NXT_API nxt_result nxt_get_npc_json     (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_item_json    (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_loc_json     (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_seq_json     (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_varbit_json  (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_enum_json    (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_struct_json  (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_inv_json     (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_param_json   (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_quest_json   (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_underlay_json(nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_overlay_json (nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_worldmap_json(nxt_cache *, int id, char **out_json, size_t *out_len);
NXT_API nxt_result nxt_get_dbrow_json   (nxt_cache *, int id, char **out_json, size_t *out_len);

/* ---- Interface getter ---------------------------------------------------
 *
 * Decode one whole interface (cache index 3 archive = interface id, files =
 * components). Returns a JSON object: { "id": N, "components": { fileId: {..} } }.
 * Each component object carries: componentType, debugName, raw position/size,
 * options, event mask + scripts, and a type-specific block (sprite/button/
 * model/list/etc.) decoded by jag::Component::DecodeType + the 22 per-type
 * tails in rs2client.exe. NUL-terminated UTF-8; free *out_json with nxt_free.
 */
NXT_API nxt_result nxt_get_if_json      (nxt_cache *, int id, char **out_json, size_t *out_len);

/* ---- Sprites (JS5 index 8) ----------------------------------------------
 *
 * A sprite "group" (one archive id) holds one or more frames. The *_json getter
 * returns metadata only: { id, canvasWidth, canvasHeight, paletteCount,
 * frameCount, frames:[{offsetX,offsetY,width,height}] }. Actual pixels are
 * fetched per frame as RGBA8888 via nxt_get_sprite_frame_rgba.
 */
NXT_API nxt_result nxt_get_sprite_json(nxt_cache *, int id, char **out_json, size_t *out_len);

/* Quick header info for a sprite group. Any out-param may be NULL. Returns
   NXT_ERR_NOT_FOUND if the group id is absent. */
NXT_API nxt_result nxt_get_sprite_info(nxt_cache *cache, int id,
                                       int32_t *out_frame_count, int32_t *out_canvas_w,
                                       int32_t *out_canvas_h, int32_t *out_palette_count);

/* Decode one frame of a sprite group into a freshly allocated RGBA8888 buffer
   (R,G,B,A bytes, row-major, top-left origin). *out_count is the byte length
   (width*height*4); free *out_rgba with nxt_free. The geometry out-params may be
   NULL. Returns NXT_ERR_NOT_FOUND if the group is absent, NXT_ERR_INVALID if
   frame_index is out of range. */
NXT_API nxt_result nxt_get_sprite_frame_rgba(nxt_cache *cache, int id, int frame_index,
                                             uint8_t **out_rgba, size_t *out_count,
                                             int32_t *out_width, int32_t *out_height,
                                             int32_t *out_offset_x, int32_t *out_offset_y);

/* ---- Models (JS5 index 47) ----------------------------------------------
 *
 * RS3 "NXT" GPU-mesh models (version 5 "meshdata" layout). The *_json getter
 * returns metadata only ({ id, format, version, meshCount, vertexCount,
 * faceCount, hasSkins, hasColors, materialArgs, bbox }). The geometry getters
 * expose one shared vertex pool (positions/normals/UVs/colours) plus a flat
 * triangle list; face indices reference the shared pool directly. All arrays
 * are freshly allocated; free with nxt_free.
 *
 * NOTE: index-47 model groups are LZMA-compressed in the cache. If this build's
 * decompression layer lacks LZMA support these getters return NXT_ERR_DECODE.
 */

typedef struct nxt_model_info
{
    int32_t format;
    int32_t version;
    int32_t mesh_count;          /* render submeshes */
    int32_t vertex_count;        /* shared vertex pool size */
    int32_t face_count;          /* total triangles across submeshes */
    int32_t min_x, max_x, min_y, max_y, min_z, max_z;
    uint8_t has_skins;
    uint8_t has_colors;
    uint8_t _pad[2];
} nxt_model_info;

typedef struct nxt_model_face
{
    int32_t a, b, c;        /* vertex indices into the shared pool */
    int32_t material;       /* render material arg (0 = none; → JS5 index 26) */
} nxt_model_face;

NXT_API nxt_result nxt_get_model_json(nxt_cache *, int id, char **out_json, size_t *out_len);

/* Fixed-size header/summary; out_info must be non-NULL. */
NXT_API nxt_result nxt_get_model_info(nxt_cache *cache, int id, nxt_model_info *out_info);

/* Interleaved x,y,z int32 positions; *out_count == vertex_count*3. */
NXT_API nxt_result nxt_get_model_vertices(nxt_cache *cache, int id,
                                          int32_t **out_xyz, size_t *out_count);

/* Interleaved x,y,z int8 vertex normals; *out_count == vertex_count*3. */
NXT_API nxt_result nxt_get_model_normals(nxt_cache *cache, int id,
                                         int8_t **out_xyz, size_t *out_count);

/* Interleaved u,v float per vertex; *out_count == vertex_count*2. */
NXT_API nxt_result nxt_get_model_uvs(nxt_cache *cache, int id,
                                     float **out_uv, size_t *out_count);

/* Per-vertex colour packed as (raw16 << 8) | alpha8; *out_count == vertex_count.
   Empty (count 0) if the model carries no per-vertex colours. */
NXT_API nxt_result nxt_get_model_colors(nxt_cache *cache, int id,
                                        uint32_t **out_colors, size_t *out_count);

/* Triangle list; *out_count == face_count. */
NXT_API nxt_result nxt_get_model_faces(nxt_cache *cache, int id,
                                       nxt_model_face **out_faces, size_t *out_count);

/* ---- Inventory icon rendering ------------------------------------------
 *
 * Software-render an item's inventory/container icon (the picture shown in a
 * bank/inventory slot) into an RGBA8888 buffer (R,G,B,A, row-major, top-left
 * origin, *out_count == width*height*4; free with nxt_free). The item's
 * inventory model is resolved (base model only — noted/placeholder/stacked
 * variants are NOT combined), recoloured (op40) and lit per the item's 2D
 * parameters (zoom/rotation/offset/ambient/contrast), then rasterised.
 *
 * Fidelity: the real client renders these on the GPU (deferred G-buffer + SSAO
 * + PBR). This CPU renderer targets a *recognisable* icon — correct model,
 * orientation, Jagex-HSL colours and approximate diffuse shading — not a
 * pixel-exact match; framing is auto-fit to the requested size. Transparent
 * background pixels have alpha 0.
 *
 * width/height are the output dimensions (e.g. 36x32 for a slot-sized icon).
 * supersample is the SSAA factor for edge quality (1..8; pass 0 for the
 * default of 4). Returns NXT_ERR_NOT_FOUND if the item or its model is absent. */
NXT_API nxt_result nxt_render_item_icon(nxt_cache *cache, int id,
                                        int width, int height, int supersample,
                                        uint8_t **out_rgba, size_t *out_count);

/* Generic dispatch — useful for languages with reflection. Same return
   contract as the per-type getters. type_name is one of: "npc", "item",
   "loc", "seq", "varbit", "varp", "enum", "struct", "inv", "param", "quest",
   "underlay", "overlay", "worldmap", "dbrow", "sprite", "model". */
NXT_API nxt_result nxt_get_json(nxt_cache *cache, const char *type_name, int id,
                                char **out_json, size_t *out_len);

/* Bulk dump — returns a JSON array of all decoded entries of the given
   type. limit_or_neg1 caps the number of entries (use -1 for unbounded).
   The dump is all or nothing: if one archive it reads is damaged, the call fails with
   NXT_ERR_DECODE and returns no entries. An archive that is listed but not stored is
   skipped. */
NXT_API nxt_result nxt_dump_all_json(nxt_cache *cache, const char *type_name,
                                     int limit_or_neg1,
                                     char **out_json, size_t *out_len);

/* Cheap id enumeration — list every entry id of a config type WITHOUT decoding
   the entries. This is the inexpensive companion to nxt_dump_all_json: ids come
   straight from the index reference tables, so no archive data blob is fetched
   or decompressed. *out_ids is a freshly allocated, ascending array of
   *out_count ints (caller frees with nxt_free); *out_count may be 0 (the pointer
   is still non-NULL and must be freed).

   type_name is any name nxt_get_json accepts ("npc", "item", "loc", "seq",
   "varbit", "varp", "enum", "struct", "inv", "param", "quest", "underlay", "overlay",
   "worldmap", "dbrow", "model", "sprite", "if"). For "if" each id is an
   interface (archive) id. Returns NXT_ERR_INVALID for an unknown type_name. */
NXT_API nxt_result nxt_list_type_ids(nxt_cache *cache, const char *type_name,
                                     int **out_ids, size_t *out_count);

/* ---- Player variables (varps) -------------------------------------------
 *
 * Varp definitions live in JS5 index 2 (config), group 60 (VAR_PLAYER), one
 * file per varp id. The client keeps a varp in its PlayerVarDomain hashmap
 * only once the server has set it; until then a read yields the DEFAULT below.
 * So these entries let a host tell "no such varp" (NXT_ERR_NOT_FOUND) apart
 * from "valid varp, not yet set by the server" (NXT_OK with the default).
 *
 * Exists: a varp EXISTS when its id is a file in config group 60's file table,
 * read from an archive that loaded successfully. This is presence, not
 * decodability: a present entry that fails to decode still exists, but
 * nxt_get_varp_info then returns NXT_ERR_DECODE, never NXT_ERR_NOT_FOUND.
 *
 * Return codes, for both entries below:
 *   NXT_OK            the answer is valid.
 *   NXT_ERR_NOT_FOUND nxt_get_varp_info only: the varp does not exist
 *                     (negative ids included). nxt_varp_exists reports absence
 *                     as NXT_OK with *out_exists == 0 instead.
 *   NXT_ERR_IO        group 60 could not be read (missing from the reference
 *                     table, blob unreadable, network failure). Nothing is known
 *                     about the id. Never treat this as "no such varp".
 *   NXT_ERR_DECODE    nxt_get_varp_info only: the entry exists but its bytes are
 *                     malformed.
 *   NXT_ERR_INVALID   null handle or out-pointer, or io_info->struct_size is
 *                     smaller than sizeof(nxt_varp_info).
 *   NXT_ERR_INTERNAL  allocation failure (nxt_get_varp_json only). An exception
 *                     thrown while reading the cache is reported as NXT_ERR_IO.
 * nxt_last_error() carries a message for every non-OK code.
 *
 * Both are new in this revision. An older NXTCache.dll lacks them, so a binder
 * resolves them as optional symbols (GetProcAddress / SymbolLookup.find).
 *
 * Threading: NOT safe to call concurrently on one nxt_cache*, like every other
 * entry in this header. The first call loads and memoises group 60 inside the
 * handle, and the handle's containers are unsynchronised. Serialise per handle.
 * Different handles may be used from different threads. The library-global
 * ScriptVarType table is initialised exactly once, thread-safely.
 *
 * Latency: once group 60 has loaded, a call is an in-memory lookup and never
 * touches the network. The load happens on the first call per handle. On a
 * local cache it is one sqlite read. With live fallback enabled and group 60
 * missing locally, or on a nxt_cache_open_live* handle, that first call blocks
 * on one JS5 group fetch over the handle's socket. That fetch is bounded: the
 * connect times out after 10 s, and any single socket read or write that
 * makes no progress times out after 30 s (js5::ServerConfig defaults). A
 * timeout returns NXT_ERR_IO. The limits bound a stall, not a slow transfer
 * that keeps delivering bytes. A failed load is not memoised: the next call
 * reconnects and tries the fetch again, paying up to the timeout again.
 *
 * LONG varps: 764 of the 13378 varps in the current cache have a LONG base type
 * (for example ScriptVarType 110 LONG, 71 HASH64, 35, 49 CLANHASH, 118
 * PLAYER_GROUP). The client stores their values as 64-bit, so a 32-bit read of
 * such a varp's LIVE value can truncate. That concerns the agent's read path,
 * not this library. Their DEFAULTS always fit int32: 0 for type 110 and -1 for
 * the other LONG types. Every default_value in the current cache is 0 or -1.
 */

/* nxt_varp_info.base_type: the ScriptVarType's storage type. */
#define NXT_VAR_BASE_UNKNOWN   (-1)  /* opcode 3 absent, or type id not in the table */
#define NXT_VAR_BASE_INTEGER   0
#define NXT_VAR_BASE_LONG      1
#define NXT_VAR_BASE_STRING    2
#define NXT_VAR_BASE_COORDFINE 3

/* nxt_varp_info.default_rule: which branch of the client's rule produced the default. */
#define NXT_VARP_DEFAULT_NONE   0  /* unknown type: no default can be computed */
#define NXT_VARP_DEFAULT_TYPE   1  /* the ScriptVarType's default */
#define NXT_VARP_DEFAULT_DOMAIN 2  /* the player domain's default, -1 (BOOLEAN, opcode 7 absent) */

#define NXT_VARP_INFO_VERSION 1

/* Fixed-size POD, 40 bytes, no implicit padding. Offsets in brackets.
 *
 * The client's default rule (rs2client 950-1, VarDomainType__GetDefaultVarValue,
 * RVA 0x32B5B0, as used by the player domain), reproduced exactly:
 *   if (op7_absent && type_id == 1 (BOOLEAN)) default = -1  (DEFAULT_DOMAIN)
 *   else                                    default = the ScriptVarType's default
 * Type defaults: INT 0, BOOLEAN 0, LONG (110) 0, STRING "" and most other
 * types -1. They come from the library's ScriptVarType table.
 *
 * Type semantics: opcode 3 carries a ScriptVarType ID (INT = 0, BOOLEAN = 1,
 * STRING = 36, ...), not a legacy type char. The raw op4 / op5 / op110 / op8
 * fields are exactly what the client stores. Their meaning is not established.
 *
 * Opcode 9 (a payload-less flag, client VarType+0x52 in 951-4) has no field
 * here; it is exposed only through nxt_get_json("varp", ...) as "flagOp9".
 */
typedef struct nxt_varp_info
{
    uint32_t struct_size;   /* [0]  IN: caller sets sizeof(nxt_varp_info).
                                    OUT: bytes the library filled. */
    uint32_t version;       /* [4]  OUT: NXT_VARP_INFO_VERSION. */
    int32_t  id;            /* [8]  the varp id queried. */
    int32_t  type_id;       /* [12] ScriptVarType id from opcode 3; -1 if absent. */
    int32_t  base_type;     /* [16] NXT_VAR_BASE_*. */
    int32_t  default_rule;  /* [20] NXT_VARP_DEFAULT_*. */
    int64_t  default_value; /* [24] The client default. INTEGER base: the int value,
                                    sign-extended. LONG base: the 64-bit value.
                                    STRING base: 0, and the default is the empty
                                    string "" (the only STRING type, id 36).
                                    COORDFINE / UNKNOWN: 0 with DEFAULT_NONE. */
    uint8_t  op7_absent;    /* [32] 1 when opcode 7 is ABSENT. This is the client flag
                                    VarType+0x50: initialised to 1, opcode 7 clears it. */
    uint8_t  op8_present;   /* [33] 1 when opcode 8 is present (client VarType+0x51). */
    uint8_t  has_op4;       /* [34] 1 iff opcode 4 is present. */
    uint8_t  op4;           /* [35] opcode 4 raw byte (VarType+0x48), 0 if absent. */
    uint8_t  has_op5;       /* [36] 1 iff opcode 5 is present. */
    uint8_t  op5;           /* [37] opcode 5 raw byte (VarType+0x49), 0 if absent. */
    uint16_t op110;         /* [38] opcode 110 raw u16 (VarType+0x4C), 0 if absent. */
} nxt_varp_info;

/* Layout pins, checked in every C11 / C++ translation unit that includes this
   header, binders' shims included. Older C modes skip them. */
#if defined(__cplusplus)
  #define NXT_VARP_LAYOUT_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  #define NXT_VARP_LAYOUT_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
  #define NXT_VARP_LAYOUT_ASSERT(cond, msg)
#endif
NXT_VARP_LAYOUT_ASSERT(sizeof(nxt_varp_info) == 40, "nxt_varp_info is a fixed 40-byte ABI");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, struct_size) == 0, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, version) == 4, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, id) == 8, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, type_id) == 12, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, base_type) == 16, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, default_rule) == 20, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, default_value) == 24, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, op7_absent) == 32, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, op8_present) == 33, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, has_op4) == 34, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, op4) == 35, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, has_op5) == 36, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, op5) == 37, "nxt_varp_info layout drifted");
NXT_VARP_LAYOUT_ASSERT(offsetof(nxt_varp_info, op110) == 38, "nxt_varp_info layout drifted");
#undef NXT_VARP_LAYOUT_ASSERT

/* Presence check only; decodes nothing. *out_exists receives 1 or 0 on NXT_OK
   and is left untouched on any error. */
NXT_API nxt_result nxt_varp_exists(nxt_cache *cache, int id, int32_t *out_exists);

/* Decode one varp definition into *io_info. The caller owns the struct and
   sets io_info->struct_size = sizeof(nxt_varp_info) first. The library writes
   the struct only on NXT_OK. On any error it is untouched, apart from
   struct_size itself, which is left as passed. */
NXT_API nxt_result nxt_get_varp_info(nxt_cache *cache, int id, nxt_varp_info *io_info);

/* The same decode as JSON (the nxtcache-dumper "varp" shape). Also reachable
   via nxt_get_json(cache, "varp", ...), and every varp id is listed by
   nxt_list_type_ids(cache, "varp", ...). Free *out_json with nxt_free.
   NXT_ERR_NOT_FOUND means the varp does not exist. */
NXT_API nxt_result nxt_get_varp_json(nxt_cache *cache, int id, char **out_json, size_t *out_len);

/* ---- Stat (skill) definitions -------------------------------------------
 *
 * Defaults index 28, group 9, decoded as rs2client 950-1 does it (sub_3D59A0,
 * reached from the defaults dispatcher sub_2AF0D0). Each stat has a maximum
 * level, an optional base level (default 1), and either one of the group's own
 * XP tables or the default table (sub_3D5880: 120 entries, the classic
 * floor(lvl + 300 * 2^(lvl/7)) / 4 curve). The level for an XP value follows
 * jag::game::StatManager::SetStat (0x3573F0): base level plus the number of
 * table entries <= xp, capped at the maximum.
 *
 * Return codes, for every entry below:
 *   NXT_OK            the answer is valid.
 *   NXT_ERR_NOT_FOUND the group decoded but has no stat with this id (negative
 *                     ids included). Not returned by nxt_get_stats_json.
 *   NXT_ERR_IO        group 9 could not be read (absent from the cache, blob
 *                     unreadable, network failure). Nothing is known about the
 *                     id. Never treat this as "no such stat".
 *   NXT_ERR_DECODE    group 9 was read but its bytes are malformed (truncated).
 *   NXT_ERR_INVALID   null handle or out-pointer, or io_info->struct_size is
 *                     smaller than sizeof(nxt_stat_info).
 *   NXT_ERR_INTERNAL  allocation failure.
 * nxt_last_error() carries a message for every non-OK code.
 *
 * All four are new in this revision; an older NXTCache.dll lacks them, so a
 * binder resolves them as optional symbols.
 *
 * Threading: NOT safe to call concurrently on one nxt_cache*, like every other
 * entry in this header. Serialise per handle; different handles may be used
 * from different threads. Nothing is memoised in the handle: every call reads
 * and decodes the group (one file, under 1 KB), so a host converting XP to
 * levels in a hot loop should fetch the table once with nxt_get_stat_xp_table
 * and apply the rule above itself. With live fallback enabled and the group
 * missing locally, or on a nxt_cache_open_live* handle, a call can block on a
 * JS5 fetch.
 */

#define NXT_STAT_INFO_VERSION 1

/* Fixed-size POD, 56 bytes, no implicit padding. Offsets in brackets. */
typedef struct nxt_stat_info
{
    uint32_t struct_size;     /* [0]  IN: caller sets sizeof(nxt_stat_info). */
    uint32_t version;         /* [4]  OUT: NXT_STAT_INFO_VERSION. */
    int32_t  id;              /* [8]  stat id (0 = Attack, ...). */
    int32_t  max_level;       /* [12] u16 maximum level. */
    int32_t  base_level;      /* [16] level at 0 XP (flags & 8; default 1). */
    int32_t  flags;           /* [20] raw flag byte. */
    int32_t  cap_level_raw;   /* [24] the flags & 2 byte, 0 when absent. */
    int32_t  cap_level;       /* [28] flags & 1: min(cap_level_raw, max_level); else -1.
                                      Plausibly the free-to-play cap (unverified). */
    int64_t  cap_xp_tenths;   /* [32] flags & 1: 10 x XP at cap_level, as the client
                                      computes it (widened, cannot overflow); else -1. */
    int32_t  xp_table_index;  /* [40] the group's own table (flags & 4), -1 = default.
                                      Raw value, even when invalid (see [52]). */
    int32_t  xp_table_length; /* [44] entries in the table this stat actually uses. */
    int32_t  trailing_flag;   /* [48] the record's last byte == 1 (meaning unknown). */
    int32_t  xp_table_index_invalid; /* [52] 1 when xp_table_index names no table in the
                                      group; the default table is used instead (the
                                      client would index out of bounds). */
} nxt_stat_info;

#if defined(__cplusplus)
  #define NXT_STAT_LAYOUT_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  #define NXT_STAT_LAYOUT_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
  #define NXT_STAT_LAYOUT_ASSERT(cond, msg)
#endif
NXT_STAT_LAYOUT_ASSERT(sizeof(nxt_stat_info) == 56, "nxt_stat_info is a fixed 56-byte ABI");
NXT_STAT_LAYOUT_ASSERT(offsetof(nxt_stat_info, id) == 8, "nxt_stat_info layout drifted");
NXT_STAT_LAYOUT_ASSERT(offsetof(nxt_stat_info, cap_level) == 28, "nxt_stat_info layout drifted");
NXT_STAT_LAYOUT_ASSERT(offsetof(nxt_stat_info, cap_xp_tenths) == 32, "nxt_stat_info layout drifted");
NXT_STAT_LAYOUT_ASSERT(offsetof(nxt_stat_info, xp_table_index) == 40, "nxt_stat_info layout drifted");
NXT_STAT_LAYOUT_ASSERT(offsetof(nxt_stat_info, trailing_flag) == 48, "nxt_stat_info layout drifted");
NXT_STAT_LAYOUT_ASSERT(offsetof(nxt_stat_info, xp_table_index_invalid) == 52, "nxt_stat_info layout drifted");
#undef NXT_STAT_LAYOUT_ASSERT

/* One stat's definition. Same struct_size contract as nxt_get_varp_info: set
   io_info->struct_size first; the struct is written only on NXT_OK. */
NXT_API nxt_result nxt_get_stat_info(nxt_cache *cache, int stat_id, nxt_stat_info *io_info);

/* The XP table stat_id levels against (entry i = XP for level base + i + 1).
   *out_xp is freshly allocated (free with nxt_free), *out_count entries. */
NXT_API nxt_result nxt_get_stat_xp_table(nxt_cache *cache, int stat_id,
                                         uint32_t **out_xp, size_t *out_count);

/* The client's level for whole-XP value xp (StatManager::SetStat). */
NXT_API nxt_result nxt_stat_level_for_xp(nxt_cache *cache, int stat_id, uint32_t xp,
                                         int32_t *out_level);

/* Every stat and every table as JSON: { "stats": [...], "xpTables": [[...]],
   "defaultXpTable": [...] }. Free *out_json with nxt_free. */
NXT_API nxt_result nxt_get_stats_json(nxt_cache *cache, char **out_json, size_t *out_len);

/* ---- ClientScripts (CS2, JS5 index 12) -----------------------------------
 *
 * One group per script id, the script in file 0; list the ids with
 * nxt_list_archive_ids(cache, 12, ...). Opcode numbers are reshuffled per
 * client build, so the library knows no opcode: the caller parses the
 * revision's opcodes.json once into an nxt_cs2_table and passes that handle
 * to every decode. With a NULL table only the footer, switch tables and name
 * decode.
 *
 * The result is JSON: { "id", "name" (null when absent), "args" {int,string,
 * long}, "locals" {int,string,long}, "instructionCount", "complete",
 * "instructions": [{ "index", "byteOffset", "opcode", "name"?, "operandKind",
 * "constantType"?, "operand" }], "switches": [[{ "value", "target" }]],
 * "failure"?, "error"? }. operandKind is byte | int | var | varbit |
 * typed_constant; a var operand is { domain, id, flag }, a varbit operand
 * { id, flag }, a typed constant carries constantType int | long | string |
 * other. An instruction whose opcode is not in the table has "known": false
 * and no operand, and is always the last one.
 *
 * A script that stops decoding early (an opcode missing from the table, so its
 * operand width is unknown, or truncated data) is still NXT_OK: "complete" is
 * false, "failure" names the reason, and the instructions decoded before the
 * stop are kept. Free *out_json with nxt_free.
 */
typedef struct nxt_cs2_table nxt_cs2_table;

/* Parse an opcodes.json document: a JSON array of { "opcode", "operand",
   "name"? } objects (extra fields ignored). "opcode" must be a JSON integer in
   0..65535, "operand" one of the kinds above, "name" a string or absent; an
   opcode may appear once. Returns NULL on a malformed document (call
   nxt_last_error). The table is immutable once opened, so one table may be
   shared by concurrent decodes on different caches. Release with
   nxt_cs2_table_free. */
NXT_API nxt_cs2_table *nxt_cs2_table_open(const char *opcodes_json);

/* Release a table. NULL is a no-op. No decode may be using it. */
NXT_API void nxt_cs2_table_free(nxt_cs2_table *table);

/* Decode one script from the cache. table may be NULL (see above).
   NXT_ERR_INVALID: null cache or out parameter. NXT_ERR_NOT_FOUND: no such
   script. */
NXT_API nxt_result nxt_get_clientscript_json(nxt_cache *cache, int id, const nxt_cs2_table *table,
                                             char **out_json, size_t *out_len);

/* The same decode over a script file the caller already holds (no cache).
   data may be NULL only when size is 0. */
NXT_API nxt_result nxt_decode_clientscript_json(const uint8_t *data, size_t size, int id,
                                                const nxt_cs2_table *table,
                                                char **out_json, size_t *out_len);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* NXTCACHE_C_H */
