/*
 * Wi-Fi Report Atlas — persistent SQLite network database (implementation).
 */
#include "db.h"

#include <stdarg.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

#define DB_SCHEMA_VERSION "1"

static const char *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS meta (\n"
    "  key TEXT PRIMARY KEY,\n"
    "  value TEXT NOT NULL\n"
    ");\n"
    "CREATE TABLE IF NOT EXISTS networks (\n"
    "  bssid TEXT PRIMARY KEY,\n"
    "  ssid TEXT NOT NULL DEFAULT '',\n"
    "  oui TEXT NOT NULL DEFAULT '',\n"
    "  vendor TEXT NOT NULL DEFAULT '',\n"
    "  security_tags TEXT NOT NULL DEFAULT '',\n"
    "  channels TEXT NOT NULL DEFAULT '',\n"
    "  frequencies TEXT NOT NULL DEFAULT '',\n"
    "  sources TEXT NOT NULL DEFAULT '',\n"
    "  obs_count INTEGER NOT NULL DEFAULT 0,\n"
    "  signal_min REAL, signal_max REAL, signal_sum REAL NOT NULL DEFAULT 0,\n"
    "  signal_samples INTEGER NOT NULL DEFAULT 0, signal_avg REAL,\n"
    "  first_seen INTEGER, last_seen INTEGER,\n"
    "  first_seen_text TEXT NOT NULL DEFAULT '',\n"
    "  last_seen_text TEXT NOT NULL DEFAULT ''\n"
    ");\n"
    "CREATE INDEX IF NOT EXISTS idx_networks_first_seen ON networks(first_seen);\n"
    "CREATE INDEX IF NOT EXISTS idx_networks_obs_count ON networks(obs_count DESC);\n";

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

/* union of a stored "sep"-separated list and a GPtrArray of strings,
 * sorted and re-joined */
static gchar *db_merge_list(const gchar *stored, const gchar *sep,
                            GPtrArray *extra, GCompareFunc cmp) {
    GPtrArray *items = g_ptr_array_new_with_free_func(g_free);
    if (stored && *stored) {
        gchar **parts = g_strsplit(stored, sep, -1);
        for (guint i = 0; parts[i]; i++) {
            g_strstrip(parts[i]);
            if (*parts[i]) g_ptr_array_add(items, g_strdup(parts[i]));
        }
        g_strfreev(parts);
    }
    if (extra) {
        for (guint i = 0; i < extra->len; i++)
            g_ptr_array_add(items, g_strdup(g_ptr_array_index(extra, i)));
    }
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

/* union of a stored space-separated int list and a GArray of gint,
 * sorted ascending and re-joined with spaces */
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
    gint *base = (gint *)nums->data;
    qsort(base, nums->len, sizeof(gint), cmp_intp);
    GString *out = g_string_new("");
    for (guint i = 0; i < nums->len; i++) {
        if (out->len) g_string_append_c(out, ' ');
        g_string_append_printf(out, "%d", g_array_index(nums, gint, i));
    }
    g_array_free(nums, TRUE);
    return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------ */
/* schema / open                                                       */
/* ------------------------------------------------------------------ */

static sqlite3 *db_open(const gchar *path, gchar **error) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        NULL) != SQLITE_OK) {
        db_set_error(error, "cannot open %s: %s", path,
                     db ? sqlite3_errmsg(db) : "unknown error");
        if (db) sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 4000);
    char *errmsg = NULL;
    if (sqlite3_exec(db, SCHEMA_SQL, NULL, NULL, &errmsg) != SQLITE_OK) {
        db_set_error(error, "schema: %s", errmsg ? errmsg : "unknown error");
        sqlite3_free(errmsg);
        sqlite3_close(db);
        return NULL;
    }
    return db;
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

static void db_read_row(sqlite3 *db, NetworkEntry *e, DbNetwork *out) {
    memset(out, 0, sizeof *out);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT ssid, oui, vendor, security_tags, channels, frequencies, sources,"
            " obs_count, signal_min, signal_max, signal_sum, signal_samples,"
            " first_seen, last_seen FROM networks WHERE bssid = ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_text(stmt, 1, e->bssid, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out->ssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 0) ?: "");
        out->oui = g_strdup((const gchar *)sqlite3_column_text(stmt, 1) ?: "");
        out->vendor = g_strdup((const gchar *)sqlite3_column_text(stmt, 2) ?: "");
        out->security_tags = g_strdup((const gchar *)sqlite3_column_text(stmt, 3) ?: "");
        out->channels = g_strdup((const gchar *)sqlite3_column_text(stmt, 4) ?: "");
        out->frequencies = g_strdup((const gchar *)sqlite3_column_text(stmt, 5) ?: "");
        out->sources = g_strdup((const gchar *)sqlite3_column_text(stmt, 6) ?: "");
        out->obs_count = (guint)sqlite3_column_int64(stmt, 7);
        if (sqlite3_column_type(stmt, 8) != SQLITE_NULL) {
            out->has_signal = TRUE;
            out->signal_min = sqlite3_column_double(stmt, 8);
            out->signal_max = sqlite3_column_double(stmt, 9);
        }
        out->signal_sum = sqlite3_column_double(stmt, 10);
        out->signal_samples = (guint)sqlite3_column_int64(stmt, 11);
        if (sqlite3_column_type(stmt, 12) != SQLITE_NULL) {
            out->has_seen = TRUE;
            out->first_seen = sqlite3_column_int64(stmt, 12);
            out->last_seen = sqlite3_column_int64(stmt, 13);
        }
    }
    sqlite3_finalize(stmt);
    (void)e;
}

static void db_write_row(sqlite3 *db, const gchar *bssid, const gchar *ssid,
                         const gchar *oui, const gchar *vendor,
                         const gchar *tags, const gchar *channels,
                         const gchar *frequencies, const gchar *sources,
                         guint obs_count, gboolean has_signal, gdouble smin,
                         gdouble smax, gdouble ssum, guint ssamples,
                         gboolean has_seen, gint64 first_seen, gint64 last_seen) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO networks (bssid, ssid, oui, vendor, security_tags,"
            " channels, frequencies, sources, obs_count, signal_min, signal_max,"
            " signal_sum, signal_samples, signal_avg, first_seen, last_seen,"
            " first_seen_text, last_seen_text)"
            " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14,"
            " ?15, ?16, ?17, ?18)",
            -1, &stmt, NULL) != SQLITE_OK)
        return;

    gdouble savg = ssamples ? ssum / (gdouble)ssamples : 0.0;
    gchar *first_text = has_seen && first_seen > 0 ? format_timestamp(first_seen, "") : g_strdup("");
    gchar *last_text = has_seen && last_seen > 0 ? format_timestamp(last_seen, "") : g_strdup("");

    sqlite3_bind_text(stmt, 1, bssid, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, ssid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, oui, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, vendor, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, tags, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, channels, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, frequencies, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, sources, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 9, (sqlite3_int64)obs_count);
    if (has_signal) {
        sqlite3_bind_double(stmt, 10, smin);
        sqlite3_bind_double(stmt, 11, smax);
    } else {
        sqlite3_bind_null(stmt, 10);
        sqlite3_bind_null(stmt, 11);
    }
    sqlite3_bind_double(stmt, 12, ssum);
    sqlite3_bind_int64(stmt, 13, (sqlite3_int64)ssamples);
    if (has_signal && ssamples)
        sqlite3_bind_double(stmt, 14, savg);
    else
        sqlite3_bind_null(stmt, 14);
    if (has_seen) {
        sqlite3_bind_int64(stmt, 15, first_seen);
        sqlite3_bind_int64(stmt, 16, last_seen);
    } else {
        sqlite3_bind_null(stmt, 15);
        sqlite3_bind_null(stmt, 16);
    }
    sqlite3_bind_text(stmt, 17, *first_text ? first_text : "—", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 18, *last_text ? last_text : "—", -1, SQLITE_TRANSIENT);

    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    g_free(first_text);
    g_free(last_text);
}

static void db_upsert_entry(sqlite3 *db, NetworkEntry *e) {
    DbNetwork old;
    db_read_row(db, e, &old);

    gboolean has_signal = old.has_signal || e->has_level;
    gdouble smin = 0, smax = 0;
    if (old.has_signal && e->has_level) {
        smin = MIN(old.signal_min, e->min_level);
        smax = MAX(old.signal_max, e->max_level);
    } else if (old.has_signal) {
        smin = old.signal_min;
        smax = old.signal_max;
    } else if (e->has_level) {
        smin = e->min_level;
        smax = e->max_level;
    }

    gboolean has_seen = old.has_seen || e->first_seen > 0;
    gint64 first_seen = 0, last_seen = 0;
    if (old.has_seen && e->first_seen > 0) {
        first_seen = MIN(old.first_seen, e->first_seen);
        last_seen = MAX(old.last_seen, e->last_seen);
    } else if (old.has_seen) {
        first_seen = old.first_seen;
        last_seen = old.last_seen;
    } else {
        first_seen = e->first_seen;
        last_seen = e->last_seen;
    }

    const gchar *existing_ssid = (old.ssid && *old.ssid) ? old.ssid : NULL;
    const gchar *entry_ssid = (e->ssid && g_strcmp0(e->ssid, "<hidden SSID>") != 0) ? e->ssid : NULL;
    gchar *ssid = g_strdup(entry_ssid ? entry_ssid
                          : existing_ssid ? existing_ssid
                          : (e->ssid ? e->ssid : ""));

    gchar *tags = db_merge_list(old.security_tags, " + ", e->tags, cmp_strp);
    gchar *channels = db_union_numeric(old.channels, e->channels);
    gchar *frequencies = db_union_numeric(old.frequencies, e->frequencies);
    gchar *sources = db_merge_list(old.sources, " | ", e->sources, cmp_strp);

    db_write_row(db, e->bssid, ssid, e->oui, e->vendor, tags, channels, frequencies,
                 sources, old.obs_count + e->obs_count,
                 has_signal, smin, smax,
                 old.signal_sum + e->sum_level,
                 old.signal_samples + e->level_samples,
                 has_seen, first_seen, last_seen);

    g_free(ssid);
    g_free(tags);
    g_free(channels);
    g_free(frequencies);
    g_free(sources);
    g_free(old.ssid);
    g_free(old.oui);
    g_free(old.vendor);
    g_free(old.security_tags);
    g_free(old.channels);
    g_free(old.frequencies);
    g_free(old.sources);
}

gboolean wifi_db_upsert_dataset(const gchar *path, Dataset *ds, gchar **error) {
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        return FALSE;
    }

    sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
    guint n = g_hash_table_size(ds->networks);
    NetworkEntry **entries = dataset_networks_sorted(ds, &n);
    for (guint i = 0; i < n; i++)
        db_upsert_entry(db, entries[i]);
    network_entries_free(entries);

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
    g_free(n->sources); g_free(n->first_seen_text); g_free(n->last_seen_text);
    g_free(n);
}

GPtrArray *wifi_db_load_networks(const gchar *path, guint *count, gchar **error) {
    GPtrArray *out = g_ptr_array_new_with_free_func(db_network_free);
    gchar *err = NULL;
    sqlite3 *db = db_open(path, &err);
    if (!db) {
        if (error) *error = err; else g_free(err);
        if (count) *count = 0;
        return out;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT bssid, ssid, oui, vendor, security_tags, channels, frequencies,"
            " sources, obs_count, signal_min, signal_max, signal_avg, first_seen, last_seen,"
            " first_seen_text, last_seen_text FROM networks ORDER BY obs_count DESC, ssid",
            -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            DbNetwork *n = g_new0(DbNetwork, 1);
            n->bssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 0) ?: "");
            n->ssid = g_strdup((const gchar *)sqlite3_column_text(stmt, 1) ?: "");
            n->oui = g_strdup((const gchar *)sqlite3_column_text(stmt, 2) ?: "");
            n->vendor = g_strdup((const gchar *)sqlite3_column_text(stmt, 3) ?: "");
            n->security_tags = g_strdup((const gchar *)sqlite3_column_text(stmt, 4) ?: "");
            n->channels = g_strdup((const gchar *)sqlite3_column_text(stmt, 5) ?: "");
            n->frequencies = g_strdup((const gchar *)sqlite3_column_text(stmt, 6) ?: "");
            n->sources = g_strdup((const gchar *)sqlite3_column_text(stmt, 7) ?: "");
            n->obs_count = (guint)sqlite3_column_int64(stmt, 8);
            if (sqlite3_column_type(stmt, 9) != SQLITE_NULL) {
                n->has_signal = TRUE;
                n->signal_min = sqlite3_column_double(stmt, 9);
                n->signal_max = sqlite3_column_double(stmt, 10);
            }
            if (sqlite3_column_type(stmt, 11) != SQLITE_NULL)
                n->signal_avg = sqlite3_column_double(stmt, 11);
            if (sqlite3_column_type(stmt, 12) != SQLITE_NULL) {
                n->has_seen = TRUE;
                n->first_seen = sqlite3_column_int64(stmt, 12);
                n->last_seen = sqlite3_column_int64(stmt, 13);
            }
            n->first_seen_text = g_strdup((const gchar *)sqlite3_column_text(stmt, 14) ?: "—");
            n->last_seen_text = g_strdup((const gchar *)sqlite3_column_text(stmt, 15) ?: "—");
            g_ptr_array_add(out, n);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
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
