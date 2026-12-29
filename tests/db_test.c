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


static gboolean separated_values_are_unique(const char *text, const char *separator) {
    gchar **parts = g_strsplit(text ? text : "", separator, -1);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gboolean unique = TRUE;
    for (guint i = 0; parts[i]; i++) {
        g_strstrip(parts[i]);
        if (*parts[i] && !g_hash_table_add(seen, g_strdup(parts[i])))
            unique = FALSE;
    }
    g_hash_table_destroy(seen);
    g_strfreev(parts);
    return unique;
}

static guint count_observations(const char *path) {
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    guint count = 0;
    if (sqlite3_open(path, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM observations", -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
        count = (guint)sqlite3_column_int64(stmt, 0);
    if (stmt) sqlite3_finalize(stmt);
    if (db) sqlite3_close(db);
    return count;
}

static gboolean seed_duplicate_aggregate_lists(const char *path) {
    sqlite3 *db = NULL;
    if (sqlite3_open(path, &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return FALSE;
    }
    const char *sql =
        "UPDATE networks SET "
        "security_tags='CCMP + CCMP + ESS + ESS', "
        "channels='3 3 6 6', frequencies='2422 2422 2437 2437', "
        "sources='sample.json | sample.json' "
        "WHERE bssid='cc:32:e5:2b:6c:1f';"
        "DELETE FROM meta WHERE key='list_dedupe_version';";
    char *message = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &message);
    if (message) sqlite3_free(message);
    sqlite3_close(db);
    return rc == SQLITE_OK;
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
    WifiDbNetworkReader *reader = wifi_db_network_reader_open(db_path, &error);
    guint streamed_count = 0;
    while (reader) {
        DbNetwork *network = wifi_db_network_reader_next(reader, &error);
        if (!network) break;
        streamed_count++;
        db_network_free(network);
    }
    check(reader != NULL && streamed_count == 8 && error == NULL,
          "forward-only DB reader streams all 8 networks");
    wifi_db_network_reader_close(reader);
    g_clear_pointer(&error, g_free);
    guint64 ledger_count = 0;
    check(wifi_db_observation_count(db_path, &ledger_count, &error) && ledger_count == 8,
          "DB API reports exact first-import ledger count");
    g_clear_pointer(&error, g_free);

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
        gchar *expected_vendor = resolve_vendor("cc:32:e5:2b:6c:1f");
        check(tplink->vendor && g_strcmp0(tplink->vendor, expected_vendor) == 0,
              "vendor matches the OUI resolver");
        g_free(expected_vendor);
    }
    g_ptr_array_unref(rows);

    /* ---- re-import from a fresh Dataset: the persistent ledger must dedupe ---- */
    Dataset *same = dataset_new();
    check(dataset_import_text(same, dataset_sample_json(), -1, "sample-copy.json", NULL),
          "same capture re-imports into a fresh Dataset");
    check(wifi_db_upsert_dataset(db_path, same, &error), "re-upsert same observations");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    rows = wifi_db_load_networks(db_path, &count, &error);
    check(count == 8, "still 8 network rows after duplicate re-import");
    tplink = find_row(rows, "cc:32:e5:2b:6c:1f");
    check(tplink && tplink->obs_count == 1, "TP-Link obs_count stays 1 after duplicate re-import");
    check(count_observations(db_path) == 8, "ledger stores only 8 unique observations");
    check(wifi_db_observation_count(db_path, &ledger_count, &error) && ledger_count == 8,
          "DB API count remains 8 after duplicate re-import");
    g_clear_pointer(&error, g_free);
    g_ptr_array_unref(rows);
    dataset_free(same);

    /* ---- repair aggregate lists already polluted by older v3 builds ---- */
    check(seed_duplicate_aggregate_lists(db_path), "seed duplicate aggregate values");
    rows = wifi_db_load_networks(db_path, &count, &error); /* opening DB runs one-time repair */
    tplink = find_row(rows, "cc:32:e5:2b:6c:1f");
    check(tplink && g_strcmp0(tplink->security_tags, "CCMP + ESS") == 0,
          "existing security tags are normalized to a set");
    check(tplink && g_strcmp0(tplink->channels, "3 6") == 0,
          "existing channels are normalized to a sorted set");
    check(tplink && g_strcmp0(tplink->frequencies, "2422 2437") == 0,
          "existing frequencies are normalized to a sorted set");
    check(tplink && g_strcmp0(tplink->sources, "sample.json") == 0,
          "existing source list is deduplicated");
    g_ptr_array_unref(rows);

    /* ---- a genuinely new scan updates counts but must not duplicate set fields ---- */
    const char *extra_json =
        "[{\"sensor\":\"WiFi\",\"time\":\"1797058435678000000\","
        "\"level\":\"-70\",\"frequency\":\"2422\","
        "\"capabilities\":\"[WPA2-PSK-TKIP+CCMP][RSN-PSK-TKIP+CCMP][ESS][WPS]\","
        "\"BSSID\":\"cc:32:e5:2b:6c:1f\",\"SSID\":\"TP-Link_6C1F\"}]";
    Dataset *extra = dataset_new();
    check(dataset_import_text(extra, extra_json, -1, "extra.json", NULL),
          "new observation imports");
    check(wifi_db_upsert_dataset(db_path, extra, &error), "new observation upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    rows = wifi_db_load_networks(db_path, &count, &error);
    tplink = find_row(rows, "cc:32:e5:2b:6c:1f");
    check(count == 8, "new observation does not add a duplicate network row");
    check(tplink && tplink->obs_count == 2, "new observation increments obs_count exactly once");
    check(tplink && g_strcmp0(tplink->channels, "3 6") == 0,
          "new scan does not repeat existing channels");
    check(tplink && separated_values_are_unique(tplink->security_tags, " + "),
          "security tags stay unique after incremental merge");
    check(tplink && separated_values_are_unique(tplink->frequencies, " "),
          "frequencies stay unique after incremental merge");
    check(tplink && separated_values_are_unique(tplink->sources, " | "),
          "sources stay unique after incremental merge");
    g_ptr_array_unref(rows);
    check(count_observations(db_path) == 9, "ledger has 9 unique observations");
    check(wifi_db_observation_count(db_path, &ledger_count, &error) && ledger_count == 9,
          "DB API reports 9 after a genuinely new observation");
    g_clear_pointer(&error, g_free);

    Dataset *extra_repeat = dataset_new();
    check(dataset_import_text(extra_repeat, extra_json, -1, "extra-copy.json", NULL),
          "same new observation loads from another export");
    check(wifi_db_upsert_dataset(db_path, extra_repeat, &error),
          "duplicate new observation is ignored");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    rows = wifi_db_load_networks(db_path, &count, &error);
    tplink = find_row(rows, "cc:32:e5:2b:6c:1f");
    check(tplink && tplink->obs_count == 2, "duplicate new observation does not increment counts");
    check(tplink && !strstr(tplink->sources, "extra-copy.json"),
          "duplicate export is not recorded as a new data source");
    check(count_observations(db_path) == 9, "ledger remains unchanged after duplicate re-import");
    g_ptr_array_unref(rows);
    dataset_free(extra_repeat);
    dataset_free(extra);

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
    check(stat_count == count, "stats match the loaded network row count");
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
