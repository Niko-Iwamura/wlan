/*
 * Wi-Fi Report Atlas — persistent SQLite network database (implementation).
 */
#include "db.h"
#include <glib/gstdio.h>

#include <stdarg.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define DB_SCHEMA_VERSION "6"
/* schema_version of the last release whose files are migrated in place (v5 ->
 * v6 adds the GPS columns and network_gps; older files were rebuilt from
 * scratch, see db_open). */
#define DB_SCHEMA_MIGRATE_FROM "5"

static const char *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS meta (\n"
    "  key TEXT PRIMARY KEY,\n"
    "  value TEXT NOT NULL\n"
    ");\n"
    "CREATE TABLE IF NOT EXISTS networks (\n"
    "  bssid TEXT NOT NULL,\n"
    "  ssid TEXT NOT NULL DEFAULT '',\n"
    "  oui TEXT NOT NULL DEFAULT '',\n"
    "  vendor TEXT NOT NULL DEFAULT '',\n"
    "  security_tags TEXT NOT NULL DEFAULT '',\n"
    "  channels TEXT NOT NULL DEFAULT '',\n"
    "  frequencies TEXT NOT NULL DEFAULT '',\n"
    "  sources TEXT NOT NULL DEFAULT '',\n"
    "  extra TEXT NOT NULL DEFAULT '',\n"
    "  network_extra TEXT NOT NULL DEFAULT '',\n"
    "  obs_count INTEGER NOT NULL DEFAULT 0,\n"
    "  signal_min REAL, signal_max REAL, signal_sum REAL NOT NULL DEFAULT 0,\n"
    "  signal_samples INTEGER NOT NULL DEFAULT 0, signal_avg REAL,\n"
    "  first_seen INTEGER, last_seen INTEGER,\n"
    "  first_lat REAL, first_lon REAL, last_lat REAL, last_lon REAL,\n"
    "  PRIMARY KEY (bssid, ssid)\n"
    ");\n"
    "CREATE TABLE IF NOT EXISTS observations (\n"
    "  bssid TEXT NOT NULL,\n"
    "  ssid TEXT NOT NULL DEFAULT '',\n"
    "  time_ms INTEGER NOT NULL,\n"
    "  frequency INTEGER NOT NULL DEFAULT 0,\n"
    "  level REAL NOT NULL DEFAULT -999,\n"
    "  channel INTEGER NOT NULL DEFAULT 0,\n"
    "  tags TEXT NOT NULL DEFAULT '',\n"
    "  latitude REAL, longitude REAL,\n"
    "  source TEXT NOT NULL DEFAULT '',\n"
    "  accuracy REAL,\n"
    "  altitude REAL,\n"
    "  fix_time_ms INTEGER,\n"
    "  interpolated INTEGER NOT NULL DEFAULT 0,\n"
    "  PRIMARY KEY (bssid, ssid, time_ms, frequency, level)\n"
    ");\n"
    "/* every GPS point a network was observed at: one row per BSSID/SSID/point */\n"
    "CREATE TABLE IF NOT EXISTS network_gps (\n"
    "  bssid TEXT NOT NULL,\n"
    "  ssid TEXT NOT NULL DEFAULT '',\n"
    "  latitude REAL NOT NULL,\n"
    "  longitude REAL NOT NULL,\n"
    "  accuracy REAL,\n"
    "  interpolated INTEGER NOT NULL DEFAULT 0,\n"
    "  observations INTEGER NOT NULL DEFAULT 0,\n"
    "  first_seen INTEGER, last_seen INTEGER,\n"
    "  signal_min REAL, signal_max REAL, signal_sum REAL NOT NULL DEFAULT 0,\n"
    "  signal_samples INTEGER NOT NULL DEFAULT 0, signal_avg REAL,\n"
    "  PRIMARY KEY (bssid, ssid, latitude, longitude)\n"
    ") WITHOUT ROWID;\n"
    "CREATE INDEX IF NOT EXISTS idx_networks_first_seen ON networks(first_seen);\n"
    "CREATE INDEX IF NOT EXISTS idx_networks_obs_count ON networks(obs_count DESC);\n"
    "CREATE INDEX IF NOT EXISTS idx_networks_obs_count_ssid ON networks(obs_count DESC, ssid);\n"
    "CREATE INDEX IF NOT EXISTS idx_obs_net ON observations(bssid, ssid);\n"
    "CREATE INDEX IF NOT EXISTS idx_obs_loc ON observations(latitude, longitude);\n"
    "CREATE INDEX IF NOT EXISTS idx_network_gps_point ON network_gps(latitude, longitude);\n";


static void db_set_error(gchar **error, const gchar *fmt, ...) {
    if (!error) return;
    va_list args;
    va_start(args, fmt);
    *error = g_strdup_vprintf(fmt, args);
    va_end(args);
}

/* ------------------------------------------------------------------ */
/* text helpers                                                        */
/* ------------------------------------------------------------------ */

static int cmp_intp(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static gint cmp_strp(gconstpointer a, gconstpointer b) {
    return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b);
}

/* Merge a stored separated list with incoming values as a sorted set. */
static gchar *db_merge_list(const gchar *stored, const gchar *sep,
                            GPtrArray *extra, GCompareFunc cmp) {
    GPtrArray *items = g_ptr_array_new_with_free_func(g_free);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (stored && *stored) {
        gchar **parts = g_strsplit(stored, sep, -1);
        for (guint i = 0; parts[i]; i++) {
            gchar *value = g_strdup(parts[i]);
            g_strstrip(value);
            if (*value && g_hash_table_add(seen, g_strdup(value)))
                g_ptr_array_add(items, value);
            else
                g_free(value);
        }
        g_strfreev(parts);
    }

    if (extra) {
        for (guint i = 0; i < extra->len; i++) {
            const gchar *item = g_ptr_array_index(extra, i);
            if (!item) continue;
            gchar *value = g_strdup(item);
            g_strstrip(value);
            if (*value && g_hash_table_add(seen, g_strdup(value)))
                g_ptr_array_add(items, value);
            else
                g_free(value);
        }
    }

    g_hash_table_destroy(seen);
    if (items->len == 0) {
        g_ptr_array_free(items, TRUE);
        return g_strdup("");
    }
    if (cmp) g_ptr_array_sort(items, cmp);
    GString *out = g_string_new("");
    for (guint i = 0; i < items->len; i++) {
        if (out->len) g_string_append(out, sep);
        g_string_append(out, g_ptr_array_index(items, i));
    }
    g_ptr_array_free(items, TRUE);
    return g_string_free(out, FALSE);
}

/* Merge stored and incoming "key: value" lines (newline-separated) into a
 * unique, order-preserving set. Used for the per-network extra blob. */
static void db_put_meta(sqlite3 *db, const gchar *key, const gchar *value);

/* per-BSSID rich fields: "bw_mhz: 40" + merged phy/country/wps lists */
static gchar *db_network_extra(const NetworkEntry *e) {
    GString *s = g_string_new("");
    if (e->has_bw) g_string_append_printf(s, "bw_mhz: %g\n", e->bw_mhz);
    if (e->has_stations && e->stations > 0) g_string_append_printf(s, "stations: %d\n", e->stations);
    if (e->has_chan_util && e->chan_util_samples > 0) g_string_append_printf(s, "chan_util_pct: %g\n", e->chan_util_pct);
    if (e->phys) for (guint i = 0; i < e->phys->len; i++)
        g_string_append_printf(s, "phy: %s\n", (gchar *)g_ptr_array_index(e->phys, i));
    if (e->countries) for (guint i = 0; i < e->countries->len; i++)
        g_string_append_printf(s, "country: %s\n", (gchar *)g_ptr_array_index(e->countries, i));
    if (e->wps_manus) for (guint i = 0; i < e->wps_manus->len; i++)
        g_string_append_printf(s, "wps_manufacturer: %s\n", (gchar *)g_ptr_array_index(e->wps_manus, i));
    if (e->wps_models) for (guint i = 0; i < e->wps_models->len; i++)
        g_string_append_printf(s, "wps_model: %s\n", (gchar *)g_ptr_array_index(e->wps_models, i));
    while (s->len && s->str[s->len - 1] == '\n') g_string_truncate(s, s->len - 1);
    return g_string_free(s, FALSE);
}

static gchar *db_merge_lines(const gchar *stored, const gchar *incoming) {
    GPtrArray *lines = g_ptr_array_new_with_free_func(g_free);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const gchar *parts[2] = { stored, incoming };
    for (guint p = 0; p < 2; p++) {
        if (!parts[p] || !*parts[p]) continue;
        gchar **split = g_strsplit(parts[p], "\n", -1);
        for (guint i = 0; split[i]; i++) {
            gchar *line = g_strdup(split[i]);
            g_strstrip(line);
            /* volatile per-scan keys (seconds_elapsed, *_dbm, ...) never merge */
            gchar *colon = strchr(line, ':');
            gboolean keep = TRUE;
            if (colon) {
                gchar *key = g_strndup(line, colon - line);
                g_strstrip(key);
                keep = g_strcmp0(key, "seconds_elapsed") && g_strcmp0(key, "last_seen_ms") &&
                       g_strcmp0(key, "link_signal_dbm") && g_strcmp0(key, "sta_signal_dbm") &&
                       g_strcmp0(key, "sta_signal_chain0_dbm") && g_strcmp0(key, "sta_signal_chain1_dbm") &&
                       g_strcmp0(key, "sta_signal_avg_dbm") && g_strcmp0(key, "sta_beacon_signal_avg_dbm");
                g_free(key);
            }
            if (keep && *line && g_hash_table_add(seen, g_strdup(line)))
                g_ptr_array_add(lines, line);
            else
                g_free(line);
        }
        g_strfreev(split);
    }
    g_hash_table_destroy(seen);
    if (lines->len == 0) {
        g_ptr_array_free(lines, TRUE);
        return g_strdup("");
    }
    GString *out = g_string_new("");
    for (guint i = 0; i < lines->len; i++) {
        if (out->len) g_string_append_c(out, '\n');
        g_string_append(out, g_ptr_array_index(lines, i));
    }
    g_ptr_array_free(lines, TRUE);
    return g_string_free(out, FALSE);
}

/* Merge stored and incoming integer lists into a sorted set. */
static gchar *db_union_numeric(const gchar *stored, GArray *extra) {
    GArray *nums = g_array_new(FALSE, FALSE, sizeof(gint));
    if (stored && *stored) {
        gchar **parts = g_strsplit(stored, " ", -1);
        for (guint i = 0; parts[i]; i++) {
            g_strstrip(parts[i]);
            if (*parts[i]) {
                gint v = (gint)g_ascii_strtoll(parts[i], NULL, 10);
                g_array_append_val(nums, v);
            }
        }
        g_strfreev(parts);
    }
    if (extra) {
        for (guint i = 0; i < extra->len; i++) {
            gint v = g_array_index(extra, gint, i);
            g_array_append_val(nums, v);
        }
    }
    if (nums->len == 0) {
        g_array_free(nums, TRUE);
        return g_strdup("");
    }

    qsort(nums->data, nums->len, sizeof(gint), cmp_intp);
    GString *out = g_string_new("");
    gboolean have_previous = FALSE;
    gint previous = 0;
    for (guint i = 0; i < nums->len; i++) {
        gint value = g_array_index(nums, gint, i);
        if (have_previous && value == previous) continue;
        if (out->len) g_string_append_c(out, ' ');
        g_string_append_printf(out, "%d", value);
        previous = value;
        have_previous = TRUE;
    }
    g_array_free(nums, TRUE);
    return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------ */
/* schema / open                                                       */
/* ------------------------------------------------------------------ */

static gboolean db_normalize_network_lists(sqlite3 *db, gchar **error);
static gboolean db_migrate_gps(sqlite3 *db, gchar **error);
static gboolean db_repair_positions(sqlite3 *db, gchar **error);

/* First / last position = where the network was heard at the earliest / latest
 * sighting that HAS a position. Rows without any GPS point are left alone. */
#define DB_POSITIONS_SQL \
    "UPDATE networks SET" \
    " (first_lat, first_lon) = (SELECT g.latitude, g.longitude FROM network_gps g" \
    "   WHERE g.bssid = networks.bssid AND g.ssid = networks.ssid" \
    "   ORDER BY g.first_seen IS NULL, g.first_seen LIMIT 1)," \
    " (last_lat, last_lon) = (SELECT g.latitude, g.longitude FROM network_gps g" \
    "   WHERE g.bssid = networks.bssid AND g.ssid = networks.ssid" \
    "   ORDER BY g.last_seen DESC LIMIT 1)" \
    " WHERE EXISTS (SELECT 1 FROM network_gps g" \
    "   WHERE g.bssid = networks.bssid AND g.ssid = networks.ssid)"

static sqlite3 *db_open(const gchar *path, gchar **error) {
    sqlite3 *db = NULL;
    if (sqlite3_open(path, &db) != SQLITE_OK) {
        db_set_error(error, "open: %s", db ? sqlite3_errmsg(db) : "unknown error");
        if (db) sqlite3_close(db);
        return NULL;
    }
    gchar *errmsg = NULL;
    if (sqlite3_exec(db, SCHEMA_SQL, NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "schema: %s", errmsg ? errmsg : "unknown error");
        sqlite3_free(errmsg);
        sqlite3_close(db);
        return NULL;
    }
    /* v1 files have a single-column key and polluted additive counts:
     * keep them as a backup and start a clean v2 database. */
    sqlite3_stmt *st = NULL;
    gchar *ver = NULL;
    if (sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key='schema_version'", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW)
            ver = g_strdup((const gchar *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    /* Files older than DB_SCHEMA_MIGRATE_FROM have a single-column key and
     * polluted additive counts: keep them as a backup and start clean. Files
     * of that release are migrated in place below. */
    gboolean stale = ver && g_strcmp0(ver, DB_SCHEMA_VERSION) != 0 &&
                     g_strcmp0(ver, DB_SCHEMA_MIGRATE_FROM) != 0;
    g_free(ver);
    if (stale) {
        sqlite3_close(db);
        gchar *bak = g_strdup_printf("%s.v1.bak", path);
        g_rename(path, bak);
        g_free(bak);
        if (sqlite3_open(path, &db) != SQLITE_OK) {
            db_set_error(error, "reopen: %s", db ? sqlite3_errmsg(db) : "unknown error");
            if (db) sqlite3_close(db);
            return NULL;
        }
        errmsg = NULL;
        if (sqlite3_exec(db, SCHEMA_SQL, NULL, NULL, &errmsg) != SQLITE_OK) {
            db_set_error(error, "schema: %s", errmsg ? errmsg : "unknown error");
            sqlite3_free(errmsg);
            sqlite3_close(db);
            return NULL;
        }
    }
    if (!db_normalize_network_lists(db, error)) {
        sqlite3_close(db);
        return NULL;
    }
    /* column additions that keep existing rows (network_extra since v5) */
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM pragma_table_info('networks') WHERE name='network_extra'",
                               -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            sqlite3_finalize(st);
        } else {
            if (st) sqlite3_finalize(st);
            sqlite3_exec(db, "ALTER TABLE networks ADD COLUMN network_extra TEXT NOT NULL DEFAULT ''", NULL, NULL, NULL);
        }
    }
    /* v5 -> v6: GPS columns on the ledger and network_gps backfilled from it */
    if (!db_migrate_gps(db, error)) {
        sqlite3_close(db);
        return NULL;
    }
    if (!db_repair_positions(db, error)) {
        sqlite3_close(db);
        return NULL;
    }
    db_put_meta(db, "schema_version", DB_SCHEMA_VERSION);
    return db;
}

/* one-time fix of rows written with the old "earliest sighting" rule */
static gboolean db_repair_positions(sqlite3 *db, gchar **error) {
    sqlite3_stmt *st = NULL;
    gboolean done = sqlite3_prepare_v2(db, "SELECT 1 FROM meta WHERE key='position_repair_version'",
                                       -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (done) return TRUE;
    gchar *errmsg = NULL;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;" DB_POSITIONS_SQL ";"
                     "INSERT OR REPLACE INTO meta(key, value) VALUES('position_repair_version', '1');"
                     "COMMIT", NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "repair positions: %s", errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    return TRUE;
}

/* Column exists? (pragma_table_info, so it works on any SQLite 3.x) */
static gboolean db_has_column(sqlite3 *db, const gchar *table, const gchar *column) {
    sqlite3_stmt *st = NULL;
    gchar *sql = g_strdup_printf("SELECT 1 FROM pragma_table_info('%s') WHERE name='%s'", table, column);
    gboolean present = sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW;
    if (st) sqlite3_finalize(st);
    g_free(sql);
    return present;
}

static gboolean db_add_column(sqlite3 *db, const gchar *table, const gchar *column,
                              const gchar *type, gchar **error) {
    gchar *sql = g_strdup_printf("ALTER TABLE %s ADD COLUMN %s %s", table, column, type);
    gchar *errmsg = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK)
        db_set_error(error, "migrate %s.%s: %s", table, column, errmsg ? errmsg : sqlite3_errmsg(db));
    sqlite3_free(errmsg);
    g_free(sql);
    return rc == SQLITE_OK;
}

/* v5 -> v6, in place. The ledger gains accuracy / altitude / fix_time_ms /
 * interpolated, and every located ledger row is folded into network_gps once.
 * The ledger already holds the position of each observation, so nothing has
 * to be imported again; rows written before this release were stamped with
 * the nearest-fix rule only (interpolated = 0, fix_time_ms unknown). */
static gboolean db_migrate_gps(sqlite3 *db, gchar **error) {
    if (!db_has_column(db, "observations", "accuracy") &&
        !db_add_column(db, "observations", "accuracy", "REAL", error)) return FALSE;
    if (!db_has_column(db, "observations", "altitude") &&
        !db_add_column(db, "observations", "altitude", "REAL", error)) return FALSE;
    if (!db_has_column(db, "observations", "fix_time_ms") &&
        !db_add_column(db, "observations", "fix_time_ms", "INTEGER", error)) return FALSE;
    if (!db_has_column(db, "observations", "interpolated") &&
        !db_add_column(db, "observations", "interpolated", "INTEGER NOT NULL DEFAULT 0", error)) return FALSE;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key='gps_backfill_version'",
                           -1, &st, NULL) != SQLITE_OK) {
        db_set_error(error, "backfill marker: %s", sqlite3_errmsg(db));
        return FALSE;
    }
    gboolean done = FALSE;
    if (sqlite3_step(st) == SQLITE_ROW)
        done = g_strcmp0((const gchar *)sqlite3_column_text(st, 0), "1") == 0;
    sqlite3_finalize(st);
    if (done) return TRUE;

    gchar *errmsg = NULL;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "begin backfill: %s", errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        return FALSE;
    }
    /* another process may have backfilled while this connection waited */
    st = NULL;
    done = FALSE;
    if (sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key='gps_backfill_version'",
                           -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        done = g_strcmp0((const gchar *)sqlite3_column_text(st, 0), "1") == 0;
    sqlite3_finalize(st);
    if (done) {
        sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
        return TRUE;
    }
    /* level < -900 is the ledger's "no signal" sentinel: never part of the stats */
    static const char *BACKFILL_SQL =
        "INSERT OR IGNORE INTO network_gps (bssid, ssid, latitude, longitude, accuracy, interpolated,"
        " observations, first_seen, last_seen, signal_min, signal_max, signal_sum, signal_samples, signal_avg) "
        "SELECT bssid, ssid, latitude, longitude, NULL, 0, COUNT(*), MIN(time_ms), MAX(time_ms),"
        " MIN(CASE WHEN level > -900 THEN level END), MAX(CASE WHEN level > -900 THEN level END),"
        " COALESCE(SUM(CASE WHEN level > -900 THEN level ELSE 0 END), 0),"
        " SUM(CASE WHEN level > -900 THEN 1 ELSE 0 END),"
        " AVG(CASE WHEN level > -900 THEN level END)"
        " FROM observations WHERE latitude IS NOT NULL"
        " GROUP BY bssid, ssid, latitude, longitude";
    if (sqlite3_exec(db, BACKFILL_SQL, NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "backfill network_gps: %s", errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    if (sqlite3_exec(db, "INSERT OR REPLACE INTO meta(key, value) VALUES('gps_backfill_version', '1')",
                     NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "stamp backfill: %s", errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    if (sqlite3_exec(db, "COMMIT", NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "commit backfill: %s", errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    return TRUE;
}

static void db_put_meta(sqlite3 *db, const gchar *key, const gchar *value) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(key, value) VALUES(?, ?)",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, value, -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

/* ------------------------------------------------------------------ */
/* upsert                                                              */
/* ------------------------------------------------------------------ */


typedef struct {
    gchar *bssid, *ssid, *tags, *channels, *frequencies, *sources;
} DbListRow;

static void db_list_row_free(gpointer data) {
    DbListRow *row = data;
    g_free(row->bssid);
    g_free(row->ssid);
    g_free(row->tags);
    g_free(row->channels);
    g_free(row->frequencies);
    g_free(row->sources);
    g_free(row);
}

/* One-time, in-place repair for v3 databases written before aggregate-list
 * merging used set semantics. Observations and network counts are preserved. */
static gboolean db_normalize_network_lists(sqlite3 *db, gchar **error) {
    sqlite3_stmt *stmt = NULL;
    gboolean done = FALSE;

    if (sqlite3_prepare_v2(db,
            "SELECT value FROM meta WHERE key='list_dedupe_version'",
            -1, &stmt, NULL) != SQLITE_OK) {
        db_set_error(error, "normalization marker: %s", sqlite3_errmsg(db));
        return FALSE;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const gchar *value = (const gchar *)sqlite3_column_text(stmt, 0);
        done = g_strcmp0(value, "1") == 0;
    }
    sqlite3_finalize(stmt);
    if (done) return TRUE;

    gchar *errmsg = NULL;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "begin normalization: %s",
                     errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        return FALSE;
    }

    /* Another process may have normalized the DB while this connection waited. */
    stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT value FROM meta WHERE key='list_dedupe_version'",
            -1, &stmt, NULL) != SQLITE_OK) {
        db_set_error(error, "recheck normalization marker: %s", sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const gchar *value = (const gchar *)sqlite3_column_text(stmt, 0);
        done = g_strcmp0(value, "1") == 0;
    }
    sqlite3_finalize(stmt);
    if (done) {
        if (sqlite3_exec(db, "COMMIT", NULL, NULL, &errmsg) != SQLITE_OK) {
            db_set_error(error, "commit normalization: %s",
                         errmsg ? errmsg : sqlite3_errmsg(db));
            sqlite3_free(errmsg);
            sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
            return FALSE;
        }
        return TRUE;
    }

    GPtrArray *rows = g_ptr_array_new_with_free_func(db_list_row_free);
    stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT bssid, ssid, security_tags, channels, frequencies, sources FROM networks",
            -1, &stmt, NULL) != SQLITE_OK) {
        db_set_error(error, "read aggregate lists: %s", sqlite3_errmsg(db));
        g_ptr_array_free(rows, TRUE);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        DbListRow *row = g_new0(DbListRow, 1);
        row->bssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 0) ?: "");
        row->ssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 1) ?: "");
        row->tags = g_strdup((const gchar *)sqlite3_column_text(stmt, 2) ?: "");
        row->channels = g_strdup((const gchar *)sqlite3_column_text(stmt, 3) ?: "");
        row->frequencies = g_strdup((const gchar *)sqlite3_column_text(stmt, 4) ?: "");
        row->sources = g_strdup((const gchar *)sqlite3_column_text(stmt, 5) ?: "");
        g_ptr_array_add(rows, row);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        db_set_error(error, "read aggregate lists: %s", sqlite3_errmsg(db));
        g_ptr_array_free(rows, TRUE);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }

    stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE networks SET security_tags=?, channels=?, frequencies=?, sources=? "
            "WHERE bssid=? AND ssid=?",
            -1, &stmt, NULL) != SQLITE_OK) {
        db_set_error(error, "prepare aggregate-list repair: %s", sqlite3_errmsg(db));
        g_ptr_array_free(rows, TRUE);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }

    for (guint i = 0; i < rows->len; i++) {
        DbListRow *row = g_ptr_array_index(rows, i);
        gchar *tags = db_merge_list(row->tags, " + ", NULL, cmp_strp);
        gchar *channels = db_union_numeric(row->channels, NULL);
        gchar *frequencies = db_union_numeric(row->frequencies, NULL);
        gchar *sources = db_merge_list(row->sources, " | ", NULL, cmp_strp);

        gboolean changed =
            g_strcmp0(tags, row->tags) != 0 ||
            g_strcmp0(channels, row->channels) != 0 ||
            g_strcmp0(frequencies, row->frequencies) != 0 ||
            g_strcmp0(sources, row->sources) != 0;

        if (changed) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, tags, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, channels, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, frequencies, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, sources, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, row->bssid, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, row->ssid, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                db_set_error(error, "repair aggregate lists: %s", sqlite3_errmsg(db));
                sqlite3_finalize(stmt);
                g_free(tags); g_free(channels); g_free(frequencies); g_free(sources);
                g_ptr_array_free(rows, TRUE);
                sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
                return FALSE;
            }
        }
        g_free(tags); g_free(channels); g_free(frequencies); g_free(sources);
    }
    sqlite3_finalize(stmt);
    g_ptr_array_free(rows, TRUE);

    stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO meta(key, value) VALUES('list_dedupe_version', '1')",
            -1, &stmt, NULL) != SQLITE_OK ||
        sqlite3_step(stmt) != SQLITE_DONE) {
        db_set_error(error, "stamp aggregate-list repair: %s", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    sqlite3_finalize(stmt);

    if (sqlite3_exec(db, "COMMIT", NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "commit aggregate-list repair: %s",
                     errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return FALSE;
    }
    return TRUE;
}







/* The per-network SELECT + UPSERT are prepared once per upsert call: parsing
 * the long ON CONFLICT statement for every network dominated bulk imports. */
typedef struct {
    sqlite3_stmt *select;   /* stored aggregate lists of one network */
    sqlite3_stmt *upsert;   /* INSERT ... ON CONFLICT(bssid, ssid) DO UPDATE */
} DbUpsertStmts;

static const char *DB_VENUE_SQL =
    "CREATE TABLE IF NOT EXISTS venues (bssid TEXT PRIMARY KEY, venue_group INTEGER, venue_type INTEGER)";

static const char *DB_UPSERT_SQL =
    "INSERT INTO networks (bssid, ssid, oui, vendor, security_tags, channels, frequencies, sources, extra, network_extra,"
    " obs_count, signal_min, signal_max, signal_sum, signal_samples, signal_avg, first_seen, last_seen,"
    " first_lat, first_lon, last_lat, last_lon)"
    " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
    " ON CONFLICT(bssid, ssid) DO UPDATE SET"
    "  obs_count = obs_count + excluded.obs_count,"
    "  signal_sum = signal_sum + excluded.signal_sum,"
    "  signal_samples = signal_samples + excluded.signal_samples,"
    "  signal_min = MIN(COALESCE(signal_min, excluded.signal_min), COALESCE(excluded.signal_min, signal_min)),"
    "  signal_max = MAX(COALESCE(signal_max, excluded.signal_max), COALESCE(excluded.signal_max, signal_max)),"
    "  signal_avg = (signal_sum + excluded.signal_sum) / NULLIF(signal_samples + excluded.signal_samples, 0),"
    "  first_seen = MIN(COALESCE(first_seen, excluded.first_seen), COALESCE(excluded.first_seen, first_seen)),"
    "  last_seen = MAX(COALESCE(last_seen, excluded.last_seen), COALESCE(excluded.last_seen, last_seen)),"
    "  first_lat = CASE WHEN excluded.first_seen < COALESCE(first_seen, excluded.first_seen) THEN excluded.first_lat ELSE first_lat END,"
    "  first_lon = CASE WHEN excluded.first_seen < COALESCE(first_seen, excluded.first_seen) THEN excluded.first_lon ELSE first_lon END,"
    "  last_lat = CASE WHEN excluded.last_seen > COALESCE(last_seen, excluded.last_seen) THEN excluded.last_lat ELSE last_lat END,"
    "  last_lon = CASE WHEN excluded.last_seen > COALESCE(last_seen, excluded.last_seen) THEN excluded.last_lon ELSE last_lon END,"
    "  security_tags = excluded.security_tags, channels = excluded.channels,"
    "  frequencies = excluded.frequencies, sources = excluded.sources,"
    "  extra = CASE WHEN excluded.extra = '' THEN extra ELSE excluded.extra END,"
    "  network_extra = CASE WHEN excluded.network_extra = '' THEN network_extra ELSE excluded.network_extra END,"
    "  vendor = CASE WHEN vendor = '' OR vendor = 'Unknown OUI' THEN excluded.vendor ELSE vendor END,"
    "  oui = CASE WHEN oui = '' THEN excluded.oui ELSE oui END";

static void db_upsert_stmts_free(DbUpsertStmts *s) {
    if (s->select) sqlite3_finalize(s->select);
    if (s->upsert) sqlite3_finalize(s->upsert);
    s->select = s->upsert = NULL;
}

static gboolean db_upsert_stmts_init(sqlite3 *db, DbUpsertStmts *s, gchar **error) {
    s->select = s->upsert = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT security_tags, channels, frequencies, sources, extra, network_extra FROM networks WHERE bssid=? AND ssid=?",
            -1, &s->select, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, DB_UPSERT_SQL, -1, &s->upsert, NULL) != SQLITE_OK) {
        db_set_error(error, "prepare network upsert: %s", sqlite3_errmsg(db));
        db_upsert_stmts_free(s);
        return FALSE;
    }
    return TRUE;
}

static void db_upsert_entry(sqlite3 *db, DbUpsertStmts *stmts, NetworkEntry *e) {
    (void)db;
    gchar *stored_tags = NULL, *stored_chans = NULL, *stored_freqs = NULL, *stored_srcs = NULL, *stored_extra = NULL, *stored_net_extra = NULL;
    sqlite3_stmt *sel = stmts->select;
    sqlite3_reset(sel);
    sqlite3_clear_bindings(sel);
    sqlite3_bind_text(sel, 1, e->bssid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(sel, 2, e->ssid, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(sel) == SQLITE_ROW) {
        stored_tags = g_strdup((const gchar *)sqlite3_column_text(sel, 0) ?: "");
        stored_chans = g_strdup((const gchar *)sqlite3_column_text(sel, 1) ?: "");
        stored_freqs = g_strdup((const gchar *)sqlite3_column_text(sel, 2) ?: "");
        stored_srcs = g_strdup((const gchar *)sqlite3_column_text(sel, 3) ?: "");
        stored_extra = g_strdup((const gchar *)sqlite3_column_text(sel, 4) ?: "");
        stored_net_extra = g_strdup((const gchar *)sqlite3_column_text(sel, 5) ?: "");
    }
    gchar *tags = db_merge_list(stored_tags ? stored_tags : "", " + ", e->tags, cmp_strp);
    gchar *srcs = db_merge_list(stored_srcs ? stored_srcs : "", " | ", e->sources, cmp_strp);
    gchar *chans = db_union_numeric(stored_chans ? stored_chans : "", e->channels);
    gchar *freqs = db_union_numeric(stored_freqs ? stored_freqs : "", e->frequencies);
    gchar *extra = db_merge_lines(stored_extra ? stored_extra : "", e->extra);
    gchar *net_extra = db_merge_lines(stored_net_extra ? stored_net_extra : "", db_network_extra(e));
    g_free(stored_tags); g_free(stored_chans); g_free(stored_freqs); g_free(stored_srcs); g_free(stored_extra); g_free(stored_net_extra);

    sqlite3_stmt *st = stmts->upsert;
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    sqlite3_bind_text(st, 1, e->bssid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, e->ssid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, e->oui, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, e->vendor, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, tags, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 6, chans, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 7, freqs, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 8, srcs, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 9, extra, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 10, net_extra, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 11, e->obs_count);
    if (e->has_level) { sqlite3_bind_double(st, 12, e->min_level); sqlite3_bind_double(st, 13, e->max_level); }
    else { sqlite3_bind_null(st, 12); sqlite3_bind_null(st, 13); }
    sqlite3_bind_double(st, 14, e->sum_level);
    sqlite3_bind_int64(st, 15, e->level_samples);
    sqlite3_bind_double(st, 16, e->level_samples ? e->sum_level / e->level_samples : 0);
    sqlite3_bind_int64(st, 17, e->first_seen);
    sqlite3_bind_int64(st, 18, e->last_seen);
    if (e->has_first_loc) { sqlite3_bind_double(st, 19, e->first_lat); sqlite3_bind_double(st, 20, e->first_lon); }
    else { sqlite3_bind_null(st, 19); sqlite3_bind_null(st, 20); }
    if (e->has_last_loc) { sqlite3_bind_double(st, 21, e->last_lat); sqlite3_bind_double(st, 22, e->last_lon); }
    else { sqlite3_bind_null(st, 21); sqlite3_bind_null(st, 22); }
    sqlite3_step(st);
    g_free(tags); g_free(srcs); g_free(chans); g_free(freqs); g_free(extra); g_free(net_extra);
}

typedef struct {
    gchar *bssid, *ssid, *oui, *vendor;
    GHashTable *tags, *sources, *chans, *freqs;
    guint obs;
    gboolean has_level;
    gdouble sum, mn, mx; guint samples;
    gint64 first, last;
    gboolean has_first_loc, has_last_loc;
    gdouble flat, flon, llat, llon;
    /* rich-capture fields aggregated across this network's observations */
    gboolean has_bw; gdouble bw_mhz;
    gboolean has_stations; gint stations;
    gboolean has_chan_util; gdouble chan_util_pct; guint chan_util_samples;
    GPtrArray *phys, *countries, *wps_manus, *wps_models;
} TempNet;

static void temp_net_free(gpointer p) {
    TempNet *t = p;
    g_free(t->bssid); g_free(t->ssid); g_free(t->oui); g_free(t->vendor);
    g_hash_table_destroy(t->tags); g_hash_table_destroy(t->sources);
    g_hash_table_destroy(t->chans); g_hash_table_destroy(t->freqs);
    if (t->phys) g_ptr_array_free(t->phys, TRUE);
    if (t->countries) g_ptr_array_free(t->countries, TRUE);
    if (t->wps_manus) g_ptr_array_free(t->wps_manus, TRUE);
    if (t->wps_models) g_ptr_array_free(t->wps_models, TRUE);
    g_free(t);
}

static gchar *db_canon(const gchar *s) {
    gchar *d = g_strdup(s ? s : "");
    g_strstrip(d);
    return d;
}

static gint cmp_gint_ptr(gconstpointer a, gconstpointer b) {
    return GPOINTER_TO_INT(a) - GPOINTER_TO_INT(b);
}

static TempNet *temp_net_get(GHashTable *map, WifiRecord *r) {
    gchar *cs = db_canon(r->ssid);
    gchar *key = g_strdup_printf("%s\x1f%s", r->bssid, cs);
    g_free(cs);
    TempNet *t = g_hash_table_lookup(map, key);
    if (!t) {
        t = g_new0(TempNet, 1);
        t->bssid = g_strdup(r->bssid);
        t->ssid = db_canon(r->ssid);
        t->oui = resolve_oui(r->bssid);
        t->vendor = resolve_vendor(r->bssid);
        t->tags = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        t->sources = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        t->chans = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, NULL);
        t->freqs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, NULL);
        t->first = t->last = r->timestamp_ms;
        t->has_first_loc = t->has_last_loc = r->has_location;
        t->flat = t->llat = r->latitude;
        t->flon = t->llon = r->longitude;
        g_hash_table_insert(map, key, t);
    } else g_free(key);
    return t;
}

static void temp_net_add_str(GPtrArray *arr, const gchar *value) {
    if (!value || !*value) return;
    for (guint i = 0; i < arr->len; i++)
        if (g_strcmp0(g_ptr_array_index(arr, i), value) == 0) return;
    g_ptr_array_add(arr, g_strdup(value));
}

static void temp_net_add(TempNet *t, WifiRecord *r) {
    t->obs++;
    if (r->has_level) {
        if (!t->has_level) { t->mn = t->mx = r->level; t->has_level = TRUE; }
        else { t->mn = MIN(t->mn, r->level); t->mx = MAX(t->mx, r->level); }
        t->sum += r->level; t->samples++;
    }
    if (r->timestamp_ms) {
        if (!t->first || r->timestamp_ms <= t->first) {
            t->first = r->timestamp_ms;
            t->has_first_loc = r->has_location; t->flat = r->latitude; t->flon = r->longitude;
        }
        if (!t->last || r->timestamp_ms >= t->last) {
            t->last = r->timestamp_ms;
            t->has_last_loc = r->has_location; t->llat = r->latitude; t->llon = r->longitude;
        }
    }
    for (guint i = 0; i < r->tags->len; i++)
        g_hash_table_add(t->tags, g_strdup(g_ptr_array_index(r->tags, i)));
    if (r->source_file && *r->source_file)
        g_hash_table_add(t->sources, g_strdup(r->source_file));
    if (r->has_channel) g_hash_table_add(t->chans, GINT_TO_POINTER((gint)r->channel));
    if (r->has_frequency) g_hash_table_add(t->freqs, GINT_TO_POINTER((gint)r->frequency));
    if (r->has_bw_mhz) {
        t->has_bw = TRUE;
        t->bw_mhz = t->bw_mhz > 0 ? MAX(t->bw_mhz, r->bw_mhz) : r->bw_mhz;
    }
    if (r->has_stations) {
        t->has_stations = TRUE;
        t->stations += r->stations;
    }
    if (r->has_chan_util) {
        t->has_chan_util = TRUE;
        t->chan_util_pct = t->chan_util_samples
            ? (t->chan_util_pct * t->chan_util_samples + r->chan_util_pct) / (t->chan_util_samples + 1)
            : r->chan_util_pct;
        t->chan_util_samples++;
    }
    if (!t->phys) t->phys = g_ptr_array_new_with_free_func(g_free);
    if (!t->countries) t->countries = g_ptr_array_new_with_free_func(g_free);
    if (!t->wps_manus) t->wps_manus = g_ptr_array_new_with_free_func(g_free);
    if (!t->wps_models) t->wps_models = g_ptr_array_new_with_free_func(g_free);
    temp_net_add_str(t->phys, r->phy);
    temp_net_add_str(t->countries, r->country);
    temp_net_add_str(t->wps_manus, r->wps_manufacturer);
    temp_net_add_str(t->wps_models, r->wps_model);
}

static NetworkEntry *temp_net_entry(TempNet *t) {
    NetworkEntry *e = g_new0(NetworkEntry, 1);
    e->bssid = g_strdup(t->bssid); e->ssid = g_strdup(t->ssid);
    e->oui = g_strdup(t->oui); e->vendor = g_strdup(t->vendor);
    e->obs_count = t->obs;
    e->has_level = t->has_level; e->min_level = t->mn; e->max_level = t->mx;
    e->sum_level = t->sum; e->level_samples = t->samples;
    e->first_seen = t->first; e->last_seen = t->last;
    e->has_first_loc = t->has_first_loc; e->first_lat = t->flat; e->first_lon = t->flon;
    e->has_last_loc = t->has_last_loc; e->last_lat = t->llat; e->last_lon = t->llon;
    e->tags = g_ptr_array_new_with_free_func(g_free);
    GList *ks = g_list_sort(g_hash_table_get_keys(t->tags), (GCompareFunc)g_strcmp0);
    for (GList *l = ks; l; l = l->next) g_ptr_array_add(e->tags, g_strdup(l->data));
    g_list_free(ks);
    e->sources = g_ptr_array_new_with_free_func(g_free);
    ks = g_list_sort(g_hash_table_get_keys(t->sources), (GCompareFunc)g_strcmp0);
    for (GList *l = ks; l; l = l->next) g_ptr_array_add(e->sources, g_strdup(l->data));
    g_list_free(ks);
    e->channels = g_array_new(FALSE, FALSE, sizeof(gint));
    ks = g_list_sort(g_hash_table_get_keys(t->chans), cmp_gint_ptr);
    for (GList *l = ks; l; l = l->next) { gint v = GPOINTER_TO_INT(l->data); g_array_append_val(e->channels, v); }
    g_list_free(ks);
    e->frequencies = g_array_new(FALSE, FALSE, sizeof(gint));
    ks = g_list_sort(g_hash_table_get_keys(t->freqs), cmp_gint_ptr);
    for (GList *l = ks; l; l = l->next) { gint v = GPOINTER_TO_INT(l->data); g_array_append_val(e->frequencies, v); }
    g_list_free(ks);
    /* rich-capture fields carried into the DB entry */
    e->has_bw = t->has_bw; e->bw_mhz = t->bw_mhz;
    e->has_stations = t->has_stations;
    e->stations = t->has_stations && t->obs ? t->stations / (gint)t->obs : 0;
    e->has_chan_util = t->has_chan_util;
    e->chan_util_pct = t->chan_util_pct;
    e->chan_util_samples = t->chan_util_samples;
    e->phys = t->phys; e->countries = t->countries;
    e->wps_manus = t->wps_manus; e->wps_models = t->wps_models;
    t->phys = t->countries = t->wps_manus = t->wps_models = NULL; /* ownership moved */
    return e;
}

/* One row per BSSID/SSID/point; counts add up, ranges widen, the smallest
 * accuracy wins. Prepared once per upsert. */
static const char *DB_GPS_UPSERT_SQL =
    "INSERT INTO network_gps (bssid, ssid, latitude, longitude, accuracy, interpolated,"
    " observations, first_seen, last_seen, signal_min, signal_max, signal_sum, signal_samples, signal_avg)"
    " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
    " ON CONFLICT(bssid, ssid, latitude, longitude) DO UPDATE SET"
    "  observations = observations + 1,"
    "  accuracy = MIN(COALESCE(accuracy, excluded.accuracy), COALESCE(excluded.accuracy, accuracy)),"
    "  interpolated = MAX(interpolated, excluded.interpolated),"
    "  first_seen = MIN(COALESCE(first_seen, excluded.first_seen), COALESCE(excluded.first_seen, first_seen)),"
    "  last_seen = MAX(COALESCE(last_seen, excluded.last_seen), COALESCE(excluded.last_seen, last_seen)),"
    "  signal_min = MIN(COALESCE(signal_min, excluded.signal_min), COALESCE(excluded.signal_min, signal_min)),"
    "  signal_max = MAX(COALESCE(signal_max, excluded.signal_max), COALESCE(excluded.signal_max, signal_max)),"
    "  signal_sum = signal_sum + COALESCE(excluded.signal_sum, 0),"
    "  signal_samples = signal_samples + COALESCE(excluded.signal_samples, 0),"
    "  signal_avg = (signal_sum + COALESCE(excluded.signal_sum, 0)) / NULLIF(signal_samples + COALESCE(excluded.signal_samples, 0), 0)";

/* Fold one located observation into network_gps (@ssid = canonical SSID). */
static void db_gps_step(sqlite3_stmt *gps, WifiRecord *r, const gchar *ssid) {
    sqlite3_reset(gps);
    sqlite3_clear_bindings(gps);
    sqlite3_bind_text(gps, 1, r->bssid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(gps, 2, ssid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(gps, 3, r->latitude);
    sqlite3_bind_double(gps, 4, r->longitude);
    if (r->loc_accuracy > 0) sqlite3_bind_double(gps, 5, r->loc_accuracy);
    else sqlite3_bind_null(gps, 5);
    sqlite3_bind_int(gps, 6, r->loc_interpolated ? 1 : 0);
    sqlite3_bind_int(gps, 7, 1);
    if (r->timestamp_ms) { sqlite3_bind_int64(gps, 8, r->timestamp_ms); sqlite3_bind_int64(gps, 9, r->timestamp_ms); }
    else { sqlite3_bind_null(gps, 8); sqlite3_bind_null(gps, 9); }
    if (r->has_level) {
        sqlite3_bind_double(gps, 10, r->level); sqlite3_bind_double(gps, 11, r->level);
        sqlite3_bind_double(gps, 12, r->level); sqlite3_bind_int(gps, 13, 1);
        sqlite3_bind_double(gps, 14, r->level);
    } else {
        sqlite3_bind_null(gps, 10); sqlite3_bind_null(gps, 11);
        sqlite3_bind_null(gps, 12); sqlite3_bind_null(gps, 13); sqlite3_bind_null(gps, 14);
    }
    sqlite3_step(gps);
}

gboolean wifi_db_upsert_dataset(const gchar *path, Dataset *ds, gchar **error) {
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) { if (error) *error = err; else g_free(err); return FALSE; }

    sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
    sqlite3_stmt *led = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO observations (bssid, ssid, time_ms, frequency, level, channel, tags, latitude, longitude, source,"
            " accuracy, altitude, fix_time_ms, interpolated)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &led, NULL) != SQLITE_OK) {
        db_set_error(error, "ledger: %s", sqlite3_errmsg(db));
        sqlite3_finalize(led);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        sqlite3_close(db);
        return FALSE;
    }
    sqlite3_stmt *gps = NULL, *relocate = NULL;
    if (sqlite3_prepare_v2(db, DB_GPS_UPSERT_SQL, -1, &gps, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
            "UPDATE observations SET latitude=?, longitude=?, accuracy=?, altitude=?, fix_time_ms=?, interpolated=?"
            " WHERE bssid=? AND ssid=? AND time_ms=? AND frequency=? AND level=? AND latitude IS NULL",
            -1, &relocate, NULL) != SQLITE_OK) {
        db_set_error(error, "prepare network_gps: %s", sqlite3_errmsg(db));
        sqlite3_finalize(led); sqlite3_finalize(gps); sqlite3_finalize(relocate);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        sqlite3_close(db);
        return FALSE;
    }
    DbUpsertStmts stmts;
    if (!db_upsert_stmts_init(db, &stmts, error)) {
        sqlite3_finalize(led); sqlite3_finalize(gps); sqlite3_finalize(relocate);
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        sqlite3_close(db);
        return FALSE;
    }
    /* venue is kept for every record, also ones the ledger already holds */
    sqlite3_stmt *venue = NULL;
    sqlite3_exec(db, DB_VENUE_SQL, NULL, NULL, NULL);
    sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO venues VALUES (?,?,?)", -1, &venue, NULL);
    GHashTable *fresh = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, temp_net_free);
    /* per-(bssid,ssid) extra blob merged from record extras */
    GHashTable *extras = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        if (!*r->bssid) continue;
        gchar *group = extra_lookup(r->extra, "venue_group");
        if (venue && group && *group) {
            gchar *type = extra_lookup(r->extra, "venue_type");
            sqlite3_reset(venue);
            sqlite3_bind_text(venue, 1, r->bssid, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(venue, 2, atoi(group));
            sqlite3_bind_int(venue, 3, type ? atoi(type) : 0);
            sqlite3_step(venue);
            g_free(type);
        }
        g_free(group);
        gchar *combo = security_combo_text(r->tags);
        gchar *cs = db_canon(r->ssid);
        sqlite3_reset(led);
        sqlite3_bind_text(led, 1, r->bssid, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(led, 2, cs, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(led, 3, r->timestamp_ms);
        sqlite3_bind_int(led, 4, r->has_frequency ? (int)r->frequency : 0);
        sqlite3_bind_double(led, 5, r->has_level ? r->level : -999.0);
        sqlite3_bind_int(led, 6, r->has_channel ? (int)r->channel : 0);
        sqlite3_bind_text(led, 7, combo, -1, SQLITE_TRANSIENT);
        if (r->has_location) { sqlite3_bind_double(led, 8, r->latitude); sqlite3_bind_double(led, 9, r->longitude); }
        else { sqlite3_bind_null(led, 8); sqlite3_bind_null(led, 9); }
        sqlite3_bind_text(led, 10, r->source_file ? r->source_file : "", -1, SQLITE_TRANSIENT);
        if (r->has_location && r->loc_accuracy > 0) sqlite3_bind_double(led, 11, r->loc_accuracy);
        else sqlite3_bind_null(led, 11);
        if (r->has_location && r->has_altitude) sqlite3_bind_double(led, 12, r->altitude);
        else sqlite3_bind_null(led, 12);
        if (r->has_location && r->loc_fix_ms) sqlite3_bind_int64(led, 13, r->loc_fix_ms);
        else sqlite3_bind_null(led, 13);
        sqlite3_bind_int(led, 14, r->has_location && r->loc_interpolated ? 1 : 0);
        gboolean is_new = sqlite3_step(led) == SQLITE_DONE && sqlite3_changes(db) == 1;
        g_free(combo);
        if (is_new) {
            temp_net_add(temp_net_get(fresh, r), r);
            if (r->has_location) db_gps_step(gps, r, cs);
        } else if (r->has_location) {
            /* A row the ledger already holds without a position (it was imported
             * when only a fix within 5 s counted) gets the position we can find
             * for it now. A position already stored is never moved. */
            sqlite3_reset(relocate);
            sqlite3_clear_bindings(relocate);
            sqlite3_bind_double(relocate, 1, r->latitude);
            sqlite3_bind_double(relocate, 2, r->longitude);
            if (r->loc_accuracy > 0) sqlite3_bind_double(relocate, 3, r->loc_accuracy);
            else sqlite3_bind_null(relocate, 3);
            if (r->has_altitude) sqlite3_bind_double(relocate, 4, r->altitude);
            else sqlite3_bind_null(relocate, 4);
            if (r->loc_fix_ms) sqlite3_bind_int64(relocate, 5, r->loc_fix_ms);
            else sqlite3_bind_null(relocate, 5);
            sqlite3_bind_int(relocate, 6, r->loc_interpolated ? 1 : 0);
            sqlite3_bind_text(relocate, 7, r->bssid, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(relocate, 8, cs, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(relocate, 9, r->timestamp_ms);
            sqlite3_bind_int(relocate, 10, r->has_frequency ? (int)r->frequency : 0);
            sqlite3_bind_double(relocate, 11, r->has_level ? r->level : -999.0);
            if (sqlite3_step(relocate) == SQLITE_DONE && sqlite3_changes(db) == 1)
                db_gps_step(gps, r, cs);
        }
        g_free(cs);
        /* merge extra lines for this network key */
        if (r->extra && *r->extra) {
            gchar *xcs = db_canon(r->ssid);
            gchar *key = g_strdup_printf("%s\x1f%s", r->bssid, xcs);
            g_free(xcs);
            gchar *cur = g_hash_table_lookup(extras, key);
            GString *acc = g_string_new(cur ? cur : "");
            gchar **lines = g_strsplit(r->extra, "\n", -1);
            for (guint li = 0; lines[li]; li++) {
                gchar *line = g_strdup(lines[li]);
                g_strstrip(line);
                if (!*line) { g_free(line); continue; }
                if (!g_strstr_len(acc->str, acc->len, line)) {
                    if (acc->len) g_string_append_c(acc, '\n');
                    g_string_append(acc, line);
                }
                g_free(line);
            }
            g_strfreev(lines);
            g_hash_table_insert(extras, key, g_string_free(acc, FALSE));
        }
    }
    sqlite3_finalize(led);
    sqlite3_finalize(gps);
    sqlite3_finalize(relocate);
    sqlite3_finalize(venue);

    GHashTableIter it; gpointer v;
    g_hash_table_iter_init(&it, fresh);
    while (g_hash_table_iter_next(&it, NULL, &v)) {
        NetworkEntry *e = temp_net_entry((TempNet *)v);
        /* attach merged extra for this network key */
        {
            gchar *key = g_strdup_printf("%s\x1f%s", e->bssid, e->ssid);
            const gchar *ex = g_hash_table_lookup(extras, key);
            g_free(key);
            e->extra = ex ? g_strdup(ex) : NULL;
        }
        db_upsert_entry(db, &stmts, e);
        network_entry_free(e);
    }
    db_upsert_stmts_free(&stmts);
    g_hash_table_destroy(fresh);

    /* positions come from network_gps, so import order does not matter */
    sqlite3_stmt *pos = NULL;
    if (sqlite3_prepare_v2(db, DB_POSITIONS_SQL " AND bssid=? AND ssid=?", -1, &pos, NULL) == SQLITE_OK) {
        GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        for (guint i = 0; i < ds->records->len; i++) {
            WifiRecord *r = g_ptr_array_index(ds->records, i);
            if (!*r->bssid || !r->has_location) continue;
            gchar *cs = db_canon(r->ssid);
            if (g_hash_table_add(seen, g_strdup_printf("%s\x1f%s", r->bssid, cs))) {
                sqlite3_reset(pos);
                sqlite3_bind_text(pos, 1, r->bssid, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(pos, 2, cs, -1, SQLITE_TRANSIENT);
                sqlite3_step(pos);
            }
            g_free(cs);
        }
        g_hash_table_destroy(seen);
    }
    sqlite3_finalize(pos);
    g_hash_table_destroy(extras);

    GDateTime *now = g_date_time_new_now_local();
    gchar *stamp = g_date_time_format(now, "%Y-%m-%d %H:%M:%S");
    g_date_time_unref(now);
    db_put_meta(db, "schema_version", DB_SCHEMA_VERSION);
    db_put_meta(db, "app", "Wi-Fi Report Atlas");
    db_put_meta(db, "format", WIFI_ATLAS_FORMAT);
    db_put_meta(db, "updated_at", stamp);
    sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    g_free(stamp);
    sqlite3_close(db);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* load / stats / export                                               */
/* ------------------------------------------------------------------ */

void db_network_free(gpointer p) {
    DbNetwork *n = p;
    if (!n) return;
    g_free(n->bssid); g_free(n->ssid); g_free(n->oui); g_free(n->vendor);
    g_free(n->security_tags); g_free(n->channels); g_free(n->frequencies);
    g_free(n->sources); g_free(n->extra); g_free(n->network_extra); g_free(n->first_seen_text); g_free(n->last_seen_text);
    g_free(n);
}

struct WifiDbNetworkReader {
    sqlite3 *db;
    sqlite3_stmt *stmt;
};

/* Columns of the network SELECTs (networks table aliased as "networks"):
 * 0..19 are the stored aggregates, 20 = gps_count (distinct points in
 * network_gps, a primary-key range count per row). */
#define DB_NETWORK_COLUMNS_SQL \
    "networks.bssid, networks.ssid, networks.oui, networks.vendor, networks.security_tags," \
    " networks.channels, networks.frequencies, networks.sources, networks.extra, networks.network_extra," \
    " networks.obs_count, networks.signal_min, networks.signal_max, networks.signal_avg," \
    " networks.first_seen, networks.last_seen," \
    " networks.first_lat, networks.first_lon, networks.last_lat, networks.last_lon," \
    " (SELECT COUNT(*) FROM network_gps g WHERE g.bssid = networks.bssid AND g.ssid = networks.ssid)"

static DbNetwork *db_network_read(sqlite3_stmt *stmt) {
    DbNetwork *n = g_new0(DbNetwork, 1);
    n->bssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 0) ?: "");
    n->ssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 1) ?: "");
    n->oui = g_strdup((const gchar *)sqlite3_column_text(stmt, 2) ?: "");
    n->vendor = g_strdup((const gchar *)sqlite3_column_text(stmt, 3) ?: "");
    n->security_tags = g_strdup((const gchar *)sqlite3_column_text(stmt, 4) ?: "");
    n->channels = g_strdup((const gchar *)sqlite3_column_text(stmt, 5) ?: "");
    n->frequencies = g_strdup((const gchar *)sqlite3_column_text(stmt, 6) ?: "");
    n->sources = g_strdup((const gchar *)sqlite3_column_text(stmt, 7) ?: "");
    n->extra = g_strdup((const gchar *)sqlite3_column_text(stmt, 8) ?: "");
    n->network_extra = g_strdup((const gchar *)sqlite3_column_text(stmt, 9) ?: "");
    /* column order: 10 obs_count, 11 signal_min, 12 signal_max, 13 signal_avg,
     * 14 first_seen, 15 last_seen, 16 first_lat, 17 first_lon, 18 last_lat, 19 last_lon */
    n->obs_count = (guint)sqlite3_column_int64(stmt, 10);
    if (sqlite3_column_type(stmt, 11) != SQLITE_NULL) {
        n->has_signal = TRUE;
        n->signal_min = sqlite3_column_double(stmt, 11);
        n->signal_max = sqlite3_column_double(stmt, 12);
        n->signal_avg = sqlite3_column_double(stmt, 13);
    }
    if (sqlite3_column_type(stmt, 14) != SQLITE_NULL) {
        n->has_seen = TRUE;
        n->first_seen = sqlite3_column_int64(stmt, 14);
        n->last_seen = sqlite3_column_int64(stmt, 15);
        n->first_seen_text = format_timestamp(n->first_seen, "");
        n->last_seen_text = format_timestamp(n->last_seen, "");
    } else {
        n->first_seen_text = g_strdup("");
        n->last_seen_text = g_strdup("");
    }
    if (sqlite3_column_type(stmt, 16) != SQLITE_NULL) {
        n->has_first_loc = TRUE;
        n->first_lat = sqlite3_column_double(stmt, 16);
        n->first_lon = sqlite3_column_double(stmt, 17);
    }
    if (sqlite3_column_type(stmt, 18) != SQLITE_NULL) {
        n->has_last_loc = TRUE;
        n->last_lat = sqlite3_column_double(stmt, 18);
        n->last_lon = sqlite3_column_double(stmt, 19);
    }
    n->gps_count = (guint)sqlite3_column_int64(stmt, 20);
    return n;
}

WifiDbNetworkReader *wifi_db_network_reader_open(const gchar *path,
                                                  gchar **error) {
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        return NULL;
    }
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db,
            "SELECT " DB_NETWORK_COLUMNS_SQL " FROM networks ORDER BY obs_count DESC, ssid",
            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_set_error(error, "prepare network reader: %s", sqlite3_errmsg(db));
        sqlite3_close(db);
        return NULL;
    }

    WifiDbNetworkReader *reader = g_new0(WifiDbNetworkReader, 1);
    reader->db = db;
    reader->stmt = stmt;
    return reader;
}

DbNetwork *wifi_db_network_reader_next(WifiDbNetworkReader *reader,
                                       gchar **error) {
    if (!reader || !reader->stmt) return NULL;
    int rc = sqlite3_step(reader->stmt);
    if (rc == SQLITE_DONE) return NULL;
    if (rc != SQLITE_ROW) {
        db_set_error(error, "read network row: %s", sqlite3_errmsg(reader->db));
        return NULL;
    }
    return db_network_read(reader->stmt);
}

void wifi_db_network_reader_close(WifiDbNetworkReader *reader) {
    if (!reader) return;
    if (reader->stmt) sqlite3_finalize(reader->stmt);
    if (reader->db) sqlite3_close(reader->db);
    g_free(reader);
}

GPtrArray *wifi_db_load_networks(const gchar *path, guint *count, gchar **error) {
    GPtrArray *out = g_ptr_array_new_with_free_func(db_network_free);
    WifiDbNetworkReader *reader = wifi_db_network_reader_open(path, error);
    if (!reader) {
        if (count) *count = 0;
        return out;
    }
    for (;;) {
        gchar *err = NULL;
        DbNetwork *network = wifi_db_network_reader_next(reader, &err);
        if (err) {
            if (error) *error = err; else g_free(err);
            break;
        }
        if (!network) break;
        g_ptr_array_add(out, network);
    }
    wifi_db_network_reader_close(reader);
    if (count) *count = out->len;
    return out;
}

gboolean wifi_db_stats(const gchar *path, guint *networks, gchar **updated_at,
                       gchar **error) {
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        return FALSE;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM networks", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW && networks)
            *networks = (guint)sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
    }
    if (updated_at) {
        *updated_at = NULL;
        if (sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key = 'updated_at'",
                               -1, &stmt, NULL) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW)
                *updated_at = g_strdup((const gchar *)sqlite3_column_text(stmt, 0) ?: "");
            sqlite3_finalize(stmt);
        }
    }
    sqlite3_close(db);
    return TRUE;
}


gboolean wifi_db_observation_count(const gchar *path, guint64 *observations,
                                   gchar **error) {
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        return FALSE;
    }

    sqlite3_stmt *stmt = NULL;
    gboolean ok = FALSE;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM observations",
                            -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            if (observations)
                *observations = (guint64)sqlite3_column_int64(stmt, 0);
            ok = TRUE;
        }
    }
    if (!ok)
        db_set_error(error, "count persistent observations: %s", sqlite3_errmsg(db));
    if (stmt) sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

void db_gps_point_free(gpointer p) {
    g_free(p);
}

gboolean wifi_db_gps_stats(const gchar *path, guint64 *points,
                           guint64 *located_observations, gchar **error) {
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        return FALSE;
    }
    sqlite3_stmt *stmt = NULL;
    gboolean ok = FALSE;
    if (sqlite3_prepare_v2(db,
            "SELECT (SELECT COUNT(*) FROM network_gps),"
            " (SELECT COUNT(*) FROM observations WHERE latitude IS NOT NULL)",
            -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            if (points) *points = (guint64)sqlite3_column_int64(stmt, 0);
            if (located_observations) *located_observations = (guint64)sqlite3_column_int64(stmt, 1);
            ok = TRUE;
        }
    }
    if (!ok)
        db_set_error(error, "GPS stats: %s", sqlite3_errmsg(db));
    if (stmt) sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

GPtrArray *wifi_db_load_network_gps(const gchar *path, const gchar *bssid,
                                   const gchar *ssid, gchar **error) {
    GPtrArray *out = g_ptr_array_new_with_free_func(db_gps_point_free);
    if (!bssid || !*bssid) {
        db_set_error(error, "GPS points: no BSSID given");
        return out;
    }
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        return out;
    }
    sqlite3_stmt *stmt = NULL;
    gboolean ok = sqlite3_prepare_v2(db,
        "SELECT latitude, longitude, accuracy, interpolated, observations, first_seen, last_seen,"
        " signal_min, signal_max, signal_avg FROM network_gps"
        " WHERE bssid = ?1 AND (?2 IS NULL OR ssid = ?2)"
        " ORDER BY first_seen, latitude, longitude", -1, &stmt, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(stmt, 1, bssid, -1, SQLITE_TRANSIENT);
        if (ssid) sqlite3_bind_text(stmt, 2, ssid, -1, SQLITE_TRANSIENT);
        else sqlite3_bind_null(stmt, 2);
        for (;;) {
            int rc = sqlite3_step(stmt);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) { ok = FALSE; break; }
            DbGpsPoint *p = g_new0(DbGpsPoint, 1);
            p->latitude = sqlite3_column_double(stmt, 0);
            p->longitude = sqlite3_column_double(stmt, 1);
            p->accuracy = sqlite3_column_type(stmt, 2) == SQLITE_NULL ? 0.0 : sqlite3_column_double(stmt, 2);
            p->interpolated = sqlite3_column_int(stmt, 3) != 0;
            p->observations = (guint)sqlite3_column_int64(stmt, 4);
            if (sqlite3_column_type(stmt, 5) != SQLITE_NULL) {
                p->has_seen = TRUE;
                p->first_seen = sqlite3_column_int64(stmt, 5);
                p->last_seen = sqlite3_column_int64(stmt, 6);
            }
            if (sqlite3_column_type(stmt, 7) != SQLITE_NULL) {
                p->has_signal = TRUE;
                p->signal_min = sqlite3_column_double(stmt, 7);
                p->signal_max = sqlite3_column_double(stmt, 8);
                p->signal_avg = sqlite3_column_double(stmt, 9);
            }
            g_ptr_array_add(out, p);
        }
    }
    if (!ok) db_set_error(error, "GPS points: %s", sqlite3_errmsg(db));
    if (stmt) sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

gboolean wifi_db_export(const gchar *src_path, const gchar *dest_path, gchar **error) {
    gchar *err = NULL;
    sqlite3 *src = db_open(src_path, &err);
    if (!src) {
        if (error) *error = err; else g_free(err);
        return FALSE;
    }
    sqlite3 *dest = NULL;
    if (sqlite3_open_v2(dest_path, &dest, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        NULL) != SQLITE_OK) {
        if (error) *error = g_strdup_printf("cannot create %s", dest_path);
        sqlite3_close(src);
        if (dest) sqlite3_close(dest);
        return FALSE;
    }
    sqlite3_backup *backup = sqlite3_backup_init(dest, "main", src, "main");
    gboolean ok = FALSE;
    if (backup) {
        int rc = sqlite3_backup_step(backup, -1);
        ok = rc == SQLITE_DONE;
        if (!ok && error)
            *error = g_strdup_printf("backup failed: %s", sqlite3_errmsg(dest));
        sqlite3_backup_finish(backup);
    }
    sqlite3_close(src);
    sqlite3_close(dest);
    return ok;
}

gboolean wifi_db_each_gps_point(const gchar *path, WifiDbPointFunc fn, gpointer data,
                                gchar **error) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    gboolean ok = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT bssid, ssid, latitude, longitude, signal_max, signal_avg FROM network_gps",
                           -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            fn((const gchar *)sqlite3_column_text(st, 0), (const gchar *)sqlite3_column_text(st, 1),
               sqlite3_column_double(st, 2), sqlite3_column_double(st, 3),
               sqlite3_column_type(st, 4) != SQLITE_NULL, sqlite3_column_double(st, 4),
               sqlite3_column_type(st, 5) != SQLITE_NULL ? sqlite3_column_double(st, 5) : 0.0, data);
        ok = rc == SQLITE_DONE;
    }
    if (!ok) db_set_error(error, "map points: %s", db ? sqlite3_errmsg(db) : "cannot open");
    sqlite3_finalize(st);
    sqlite3_close(db);
    return ok;
}

GHashTable *wifi_db_load_vehicles(const gchar *path) {
    GHashTable *set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT bssid FROM venues WHERE venue_group = 10", -1, &st, NULL) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW)
            g_hash_table_add(set, g_strdup((const gchar *)sqlite3_column_text(st, 0)));
    sqlite3_finalize(st);
    sqlite3_close(db);
    return set;
}
