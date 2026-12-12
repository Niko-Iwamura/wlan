#include "db.h"
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    } else {
        fprintf(stderr, "ok: %s\n", msg);
    }
}

static DbNetwork *find_row(GPtrArray *rows, const char *bssid) {
    for (guint i = 0; i < rows->len; i++) {
        DbNetwork *n = g_ptr_array_index(rows, i);
        if (g_strcmp0(n->bssid, bssid) == 0) return n;
    }
    return NULL;
}

int main(int argc, char **argv) {
    const char *logdir = argc > 1 ? argv[1] : ".";

    gchar *dir = g_dir_make_tmp("atlas-db-XXXXXX", NULL);
    check(dir != NULL, "temp dir created");
    gchar *db_path = g_build_filename(dir, "networks.db", NULL);
    gchar *copy_path = g_build_filename(dir, "exported.db", NULL);

    /* ---- first upsert: sample dataset (8 networks, 1 obs each) ---- */
    Dataset *ds = dataset_new();
    check(dataset_import_text(ds, dataset_sample_json(), -1, "sample.json", NULL),
          "sample imports for db test");

    gchar *error = NULL;
    check(wifi_db_upsert_dataset(db_path, ds, &error), "first upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }

    guint count = 0;
    GPtrArray *rows = wifi_db_load_networks(db_path, &count, &error);
    check(count == 8, "8 networks after first upsert");
    check(rows->len == 8, "load returns 8 rows");
    DbNetwork *tplink = find_row(rows, "cc:32:e5:2b:6c:1f");
    check(tplink != NULL, "TP-Link row present");
    if (tplink) {
        check(tplink->obs_count == 1, "TP-Link obs_count == 1 after first upsert");
        check(tplink->has_signal && tplink->signal_min == tplink->signal_max,
              "signal range stored");
        check(tplink->has_seen && tplink->first_seen == 1797058395678,
              "first_seen in epoch ms");
        check(tplink->first_seen_text && *tplink->first_seen_text,
              "first_seen_text rendered");
        check(strstr(tplink->security_tags, " + ") != NULL, "tags stored as combo text");
        check(strstr(tplink->channels, "3") != NULL, "channels stored");
        check(strstr(tplink->frequencies, "2422") != NULL, "frequencies stored");
        check(strstr(tplink->sources, "sample.json") != NULL, "sources stored");
        check(tplink->vendor && strstr(tplink->vendor, "TP-Link") != NULL,
              "vendor stored");
    }
    g_ptr_array_unref(rows);

    /* ---- second upsert of the SAME data: counts must add, not replace ---- */
    check(wifi_db_upsert_dataset(db_path, ds, &error), "second upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    rows = wifi_db_load_networks(db_path, &count, &error);
    check(count == 8, "still 8 networks after re-upsert");
    tplink = find_row(rows, "cc:32:e5:2b:6c:1f");
    check(tplink && tplink->obs_count == 2, "TP-Link obs_count == 2 after re-upsert");
    check(tplink && tplink->first_seen == 1797058395678, "first_seen unchanged");
    g_ptr_array_unref(rows);

    /* ---- real capture: merge into the same DB ---- */
    gchar *log = g_strdup_printf("%s/2026-12-12_06-57-58.json", logdir);
    if (g_file_test(log, G_FILE_TEST_EXISTS)) {
        Dataset *real = dataset_new();
        check(dataset_import_file(real, log, NULL), "real log imports for db test");
        check(wifi_db_upsert_dataset(db_path, real, &error), "real upsert");
        if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
        rows = wifi_db_load_networks(db_path, &count, &error);
        check(count > 8, "network count grew after real import");
        fprintf(stderr, "  networks now: %u (real log had %u BSSIDs)\n",
                count, g_hash_table_size(real->networks));
        g_ptr_array_unref(rows);
        dataset_free(real);
    } else {
        fprintf(stderr, "skip: %s not found\n", log);
    }
    g_free(log);

    /* ---- stats ---- */
    guint stat_count = 0;
    gchar *updated = NULL;
    check(wifi_db_stats(db_path, &stat_count, &updated, &error), "stats read");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    check(stat_count > 8, "stats report the merged count");
    check(updated && *updated, "updated_at stamped");
    g_free(updated);

    /* ---- export + verify copy ---- */
    check(wifi_db_export(db_path, copy_path, &error), "export");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    guint copy_count = 0;
    rows = wifi_db_load_networks(copy_path, &copy_count, &error);
    check(copy_count == stat_count, "exported copy holds the same row count");
    g_ptr_array_unref(rows);

    /* ---- meta values ---- */
    {
        sqlite3 *dbh = NULL;
        if (sqlite3_open(copy_path, &dbh) == SQLITE_OK) {
            sqlite3_stmt *stmt = NULL;
            if (sqlite3_prepare_v2(dbh, "SELECT value FROM meta WHERE key='schema_version'",
                                   -1, &stmt, NULL) == SQLITE_OK) {
                check(sqlite3_step(stmt) == SQLITE_ROW, "meta schema_version present");
                sqlite3_finalize(stmt);
            }
            if (sqlite3_prepare_v2(dbh, "PRAGMA integrity_check", -1, &stmt, NULL) == SQLITE_OK) {
                const char *verdict = NULL;
                if (sqlite3_step(stmt) == SQLITE_ROW)
                    verdict = (const char *)sqlite3_column_text(stmt, 0);
                check(verdict && strcmp(verdict, "ok") == 0, "integrity_check ok");
                sqlite3_finalize(stmt);
            }
            sqlite3_close(dbh);
        } else {
            check(0, "exported db opens with sqlite3");
        }
    }

    dataset_free(ds);
    g_free(copy_path);
    g_free(db_path);
    /* keep temp dir for post-mortem; print for the shell test */
    printf("%s\n", dir);
    g_free(dir);

    fprintf(stderr, failures ? "\n%d FAILURES\n" : "\nALL DB TESTS PASSED\n", failures);
    return failures ? 1 : 0;
}
