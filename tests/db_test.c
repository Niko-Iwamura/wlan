#include "db.h"
#include <math.h>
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

/* first column of a scalar query as an int64, -1 when the query fails */
static gint64 q_int(const char *path, const char *sql) {
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    gint64 value = -1;
    if (sqlite3_open(path, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
        value = (gint64)sqlite3_column_int64(stmt, 0);
    if (stmt) sqlite3_finalize(stmt);
    if (db) sqlite3_close(db);
    return value;
}

static gdouble q_double(const char *path, const char *sql) {
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    gdouble value = G_MINDOUBLE;
    if (sqlite3_open(path, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
        value = sqlite3_column_double(stmt, 0);
    if (stmt) sqlite3_finalize(stmt);
    if (db) sqlite3_close(db);
    return value;
}

/* run a statement, TRUE when sqlite reports no error */
static gboolean q_exec(const char *path, const char *sql) {
    sqlite3 *db = NULL;
    if (sqlite3_open(path, &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return FALSE;
    }
    char *message = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &message);
    if (message) sqlite3_free(message);
    sqlite3_close(db);
    return rc == SQLITE_OK;
}

static gint64 gps_points_of(const char *path) {
    guint64 points = 0, located = 0;
    if (!wifi_db_gps_stats(path, &points, &located, NULL)) return -1;
    return (gint64)points;
}

static guint64 sum_gps_observations(const char *path) {
    return (guint64)q_int(path, "SELECT COALESCE(SUM(observations), 0) FROM network_gps");
}

/* distinct (bssid, canonical ssid, rounded point) pairs among located records */
static guint expected_gps_points(Dataset *ds) {
    GHashTable *pairs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        if (!r->has_location || !*r->bssid) continue;
        gchar *cs = g_strdup(r->ssid ? r->ssid : "");
        g_strstrip(cs);
        g_hash_table_add(pairs, g_strdup_printf("%s\x1f%s\x1f%.7f\x1f%.7f", r->bssid, cs, r->latitude, r->longitude));
        g_free(cs);
    }
    guint n = g_hash_table_size(pairs);
    g_hash_table_destroy(pairs);
    return n;
}

static guint located_records(Dataset *ds) {
    guint n = 0;
    for (guint i = 0; i < ds->records->len; i++)
        if (((WifiRecord *)g_ptr_array_index(ds->records, i))->has_location) n++;
    return n;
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

    /* ---- every GPS point a network was observed at is kept in network_gps ---- */
    guint gcount = 0;
    gchar *gps_path = g_build_filename(dir, "gps.db", NULL);
    /* One AP, four scans. Fix A is taken at T (1e12 ms) (55, 82, 10 m), fix B at
     * T+20 s (55.001, 82.002, 20 m):
     *  - T (1e12 ms): the scan runs at fix A;
     *  - T+4 s: 4 s after fix A, 16 s before B -> nearest fix within 5 s = A;
     *  - T+12 s: 12 s after A, 8 s before B -> interpolated, 60 % of the way;
     *  - T+500 s: no fix within 30 s -> no position. */
    const char *gps_json =
        "[{\"sensor\":\"WiFi\",\"time\":\"1000000000000\",\"level\":\"-50\",\"frequency\":\"2412\","
        "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:01\",\"SSID\":\"GPS-Net\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1000000004000\",\"level\":\"-60\",\"frequency\":\"2412\","
        "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:01\",\"SSID\":\"GPS-Net\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1000000012000\",\"level\":\"-70\",\"frequency\":\"2412\","
        "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:01\",\"SSID\":\"GPS-Net\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1000000500000\",\"level\":\"-55\",\"frequency\":\"2412\","
        "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:01\",\"SSID\":\"GPS-Net\"},"
        "{\"sensor\":\"Location\",\"time\":\"1000000000000\",\"latitude\":\"55.0000000\","
        "\"longitude\":\"82.0000000\",\"horizontalAccuracy\":\"10\"},"
        "{\"sensor\":\"Location\",\"time\":\"1000000020000\",\"latitude\":\"55.0010000\","
        "\"longitude\":\"82.0020000\",\"horizontalAccuracy\":\"20\"}]";
    Dataset *gds = dataset_new();
    check(dataset_import_text(gds, gps_json, -1, "gps.json", NULL), "GPS fixture imports");
    {
        WifiRecord *r0 = g_ptr_array_index(gds->records, 0);
        WifiRecord *r1 = g_ptr_array_index(gds->records, 1);
        WifiRecord *r2 = g_ptr_array_index(gds->records, 2);
        WifiRecord *r3 = g_ptr_array_index(gds->records, 3);
        check(gds->records->len == 4, "GPS fixture holds 4 scans");
        check(r0->has_location && !r0->loc_interpolated && r0->loc_fix_ms == 1000000000000LL &&
              r0->loc_accuracy == 10 && fabs(r0->latitude - 55.0) < 1e-9 && fabs(r0->longitude - 82.0) < 1e-9,
              "scan at a fix takes the fix itself");
        check(r1->has_location && !r1->loc_interpolated && r1->loc_fix_ms == 1000000000000LL &&
              fabs(r1->latitude - 55.0) < 1e-9,
              "scan 4 s from one fix takes that fix (nearest within 5 s)");
        check(r2->has_location && r2->loc_interpolated && r2->loc_fix_ms == 0 && r2->loc_accuracy == 20 &&
              fabs(r2->latitude - 55.0006) < 1e-9 && fabs(r2->longitude - 82.0012) < 1e-9,
              "scan between two fixes is interpolated (60 % of the way, worst accuracy kept)");
        check(!r3->has_location, "scan in a GPS gap longer than the window has no position");
        NetworkEntry *e = g_hash_table_lookup(gds->networks, "aa:bb:cc:00:00:01");
        check(e && e->gps_count == 2, "in-memory network counts 2 distinct GPS points");
    }
    check(wifi_db_upsert_dataset(gps_path, gds, &error), "GPS fixture upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    {
        guint64 points = 0, located = 0;
        check(wifi_db_gps_stats(gps_path, &points, &located, &error) && points == 2 && located == 3,
              "network_gps: 2 points, 3 located observations");
        g_clear_pointer(&error, g_free);
        check((guint64)sum_gps_observations(gps_path) == 3, "network_gps observation counts add up to 3");
        check(q_int(gps_path, "SELECT COUNT(*) FROM observations WHERE latitude IS NULL") == 1,
              "unlocated scan is in the ledger without a position");
        check(q_int(gps_path, "SELECT COUNT(*) FROM observations WHERE interpolated = 1") == 1,
              "ledger marks the interpolated observation");
        check(q_int(gps_path, "SELECT COUNT(*) FROM observations WHERE fix_time_ms = 1000000000000") == 2,
              "ledger keeps the fix time of the two fix-based observations");
        GPtrArray *pts = wifi_db_load_network_gps(gps_path, "aa:bb:cc:00:00:01", "GPS-Net", &error);
        check(pts && pts->len == 2 && error == NULL, "load_network_gps returns both points");
        g_clear_pointer(&error, g_free);
        if (pts && pts->len == 2) {
            DbGpsPoint *p0 = g_ptr_array_index(pts, 0);
            DbGpsPoint *p1 = g_ptr_array_index(pts, 1);
            check(fabs(p0->latitude - 55.0) < 1e-9 && fabs(p0->longitude - 82.0) < 1e-9 &&
                  p0->observations == 2 && !p0->interpolated && p0->accuracy == 10 &&
                  p0->first_seen == 1000000000000LL && p0->last_seen == 1000000004000LL,
                  "fix point: 2 observations, first/last seen, accuracy, not interpolated");
            check(p0->has_signal && p0->signal_min == -60 && p0->signal_max == -50 && fabs(p0->signal_avg + 55) < 1e-9,
                  "fix point signal min/max/avg");
            check(p1->has_signal && p1->signal_min == -70 && p1->signal_max == -70 && fabs(p1->signal_avg + 70) < 1e-9,
                  "single-observation point carries its signal avg on insert");
            check(fabs(p1->latitude - 55.0006) < 1e-9 && fabs(p1->longitude - 82.0012) < 1e-9 &&
                  p1->observations == 1 && p1->interpolated && p1->accuracy == 20,
                  "interpolated point kept with its own accuracy");
        }
        if (pts) g_ptr_array_unref(pts);
        GPtrArray *all = wifi_db_load_network_gps(gps_path, "aa:bb:cc:00:00:01", NULL, &error);
        check(all && all->len == 2, "load_network_gps with NULL SSID covers every SSID");
        if (all) g_ptr_array_unref(all);
        g_clear_pointer(&error, g_free);
        GPtrArray *none = wifi_db_load_network_gps(gps_path, "aa:bb:cc:00:00:09", NULL, NULL);
        check(none && none->len == 0, "unknown BSSID has no points");
        if (none) g_ptr_array_unref(none);
        GPtrArray *grows = wifi_db_load_networks(gps_path, &gcount, &error);
        DbNetwork *gn = gcount == 1 ? g_ptr_array_index(grows, 0) : NULL;
        check(gn && gn->gps_count == 2 && gn->obs_count == 4, "network row carries gps_count = 2");
        if (grows) g_ptr_array_unref(grows);
        g_clear_pointer(&error, g_free);
    }

    /* ---- the same capture again adds nothing ---- */
    Dataset *gagain = dataset_new();
    check(dataset_import_text(gagain, gps_json, -1, "gps-copy.json", NULL), "GPS fixture re-imports");
    check(wifi_db_upsert_dataset(gps_path, gagain, &error), "GPS fixture re-upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    check(gps_points_of(gps_path) == 2 && sum_gps_observations(gps_path) == 3,
          "re-import leaves 2 points with 3 observations");
    dataset_free(gagain);

    /* ---- a new scan 5 s after fix A joins the existing point ---- */
    const char *gps_more_json =
        "[{\"sensor\":\"WiFi\",\"time\":\"1000000005000\",\"level\":\"-45\",\"frequency\":\"2412\","
        "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:01\",\"SSID\":\"GPS-Net\"},"
        "{\"sensor\":\"Location\",\"time\":\"1000000000000\",\"latitude\":\"55.0000000\","
        "\"longitude\":\"82.0000000\",\"horizontalAccuracy\":\"10\"}]";
    Dataset *gmore = dataset_new();
    check(dataset_import_text(gmore, gps_more_json, -1, "gps-more.json", NULL), "new scan at fix A imports");
    check(wifi_db_upsert_dataset(gps_path, gmore, &error), "new scan at fix A upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    {
        check(gps_points_of(gps_path) == 2 && sum_gps_observations(gps_path) == 4,
              "new scan joins the existing point: still 2 points, 4 observations");
        GPtrArray *pts = wifi_db_load_network_gps(gps_path, "aa:bb:cc:00:00:01", "GPS-Net", NULL);
        if (pts && pts->len == 2) {
            DbGpsPoint *p0 = g_ptr_array_index(pts, 0);
            check(p0->observations == 3 && p0->signal_min == -60 && p0->signal_max == -45 &&
                  fabs(p0->signal_avg * 3 + 155) < 1e-6 && p0->last_seen == 1000000005000LL,
                  "point aggregates merge: observations 3, signal range widened, last seen moved");
        } else check(0, "two points after merge");
        if (pts) g_ptr_array_unref(pts);
    }
    dataset_free(gmore);

    /* ---- an unlocated ledger row gets its position when one can be found ---- */
    const char *gps_repair_json =
        "[{\"sensor\":\"WiFi\",\"time\":\"1000000500000\",\"level\":\"-55\",\"frequency\":\"2412\","
        "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:01\",\"SSID\":\"GPS-Net\"},"
        "{\"sensor\":\"Location\",\"time\":\"1000000490000\",\"latitude\":\"55.1000000\","
        "\"longitude\":\"82.1000000\",\"horizontalAccuracy\":\"5\"},"
        "{\"sensor\":\"Location\",\"time\":\"1000000510000\",\"latitude\":\"55.2000000\","
        "\"longitude\":\"82.2000000\",\"horizontalAccuracy\":\"5\"}]";
    Dataset *grepair = dataset_new();
    check(dataset_import_text(grepair, gps_repair_json, -1, "gps-repair.json", NULL), "repair capture imports");
    check(wifi_db_upsert_dataset(gps_path, grepair, &error), "repair capture upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    {
        guint64 points = 0, located = 0;
        check(wifi_db_gps_stats(gps_path, &points, &located, &error) && points == 3 && located == 5,
              "re-import with bracketing fixes locates the gapped scan: 3 points, 5 located");
        g_clear_pointer(&error, g_free);
        check(count_observations(gps_path) == 5, "repair does not add ledger rows");
        check(q_int(gps_path, "SELECT COUNT(*) FROM observations WHERE time_ms = 1000000500000 AND latitude IS NOT NULL"
                             " AND interpolated = 1") == 1, "repaired ledger row is marked interpolated");
        GPtrArray *rows = wifi_db_load_networks(gps_path, &gcount, &error);
        DbNetwork *n = gcount == 1 ? g_ptr_array_index(rows, 0) : NULL;
        check(n && n->obs_count == 5 && n->gps_count == 3, "network row: obs_count 5, gps_count 3");
        if (rows) g_ptr_array_unref(rows);
        g_clear_pointer(&error, g_free);
    }
    check(wifi_db_upsert_dataset(gps_path, grepair, &error), "repair capture re-upsert");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
    check(gps_points_of(gps_path) == 3 && sum_gps_observations(gps_path) == 5,
          "repair is idempotent: still 3 points, 5 observations");
    dataset_free(grepair);

    /* ---- a stored position is never moved by a later import ---- */
    {
        gchar *before = g_strdup_printf("%.7f,%.7f",
            q_double(gps_path, "SELECT latitude FROM network_gps WHERE observations = 3"),
            q_double(gps_path, "SELECT longitude FROM network_gps WHERE observations = 3"));
        g_setenv("WIFI_ATLAS_GPS_WINDOW_MS", "5000", TRUE);
        Dataset *narrow = dataset_new();
        check(dataset_import_text(narrow, gps_json, -1, "gps-narrow.json", NULL), "fixture imports with a 5 s window");
        g_unsetenv("WIFI_ATLAS_GPS_WINDOW_MS");
        WifiRecord *rn = narrow->records->len == 4 ? g_ptr_array_index(narrow->records, 2) : NULL;
        check(rn && !rn->has_location, "$WIFI_ATLAS_GPS_WINDOW_MS=5000 disables interpolation");
        check(wifi_db_upsert_dataset(gps_path, narrow, &error), "narrow-window re-upsert");
        if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
        gchar *after = g_strdup_printf("%.7f,%.7f",
            q_double(gps_path, "SELECT latitude FROM network_gps WHERE observations = 3"),
            q_double(gps_path, "SELECT longitude FROM network_gps WHERE observations = 3"));
        check(g_strcmp0(before, after) == 0 && gps_points_of(gps_path) == 3 && sum_gps_observations(gps_path) == 5,
              "stored points and counts survive a re-import that estimates differently");
        g_free(before); g_free(after);
        dataset_free(narrow);
    }
    dataset_free(gds);
    g_free(gps_path);

    /* ---- v5 databases migrate in place: columns added, network_gps backfilled ---- */
    gchar *mig_path = g_build_filename(dir, "v5.db", NULL);
    {
        const char *v5 =
            "CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
            "CREATE TABLE networks (bssid TEXT NOT NULL, ssid TEXT NOT NULL DEFAULT '', oui TEXT NOT NULL DEFAULT '',"
            " vendor TEXT NOT NULL DEFAULT '', security_tags TEXT NOT NULL DEFAULT '', channels TEXT NOT NULL DEFAULT '',"
            " frequencies TEXT NOT NULL DEFAULT '', sources TEXT NOT NULL DEFAULT '', extra TEXT NOT NULL DEFAULT '',"
            " network_extra TEXT NOT NULL DEFAULT '', obs_count INTEGER NOT NULL DEFAULT 0, signal_min REAL,"
            " signal_max REAL, signal_sum REAL NOT NULL DEFAULT 0, signal_samples INTEGER NOT NULL DEFAULT 0,"
            " signal_avg REAL, first_seen INTEGER, last_seen INTEGER, first_lat REAL, first_lon REAL, last_lat REAL,"
            " last_lon REAL, PRIMARY KEY (bssid, ssid));"
            "CREATE TABLE observations (bssid TEXT NOT NULL, ssid TEXT NOT NULL DEFAULT '', time_ms INTEGER NOT NULL,"
            " frequency INTEGER NOT NULL DEFAULT 0, level REAL NOT NULL DEFAULT -999, channel INTEGER NOT NULL DEFAULT 0,"
            " tags TEXT NOT NULL DEFAULT '', latitude REAL, longitude REAL, source TEXT NOT NULL DEFAULT '',"
            " PRIMARY KEY (bssid, ssid, time_ms, frequency, level));"
            "INSERT INTO meta VALUES('schema_version', '5'), ('list_dedupe_version', '1'), ('updated_at', '2026-12-01 00:00:00');"
            "INSERT INTO observations VALUES"
            " ('aa:bb:cc:00:00:02', 'Old', 1000000000000, 2437, -40, 6, 'ESS', 55.5, 82.5, 'old.json'),"
            " ('aa:bb:cc:00:00:02', 'Old', 1004000000000, 2437, -41, 6, 'ESS', 55.5, 82.5, 'old.json'),"
            " ('aa:bb:cc:00:00:02', 'Old', 1090000000000, 2412, -45, 1, 'ESS', NULL, NULL, 'old.json');"
            "INSERT INTO networks (bssid, ssid, obs_count, first_seen, last_seen, first_lat, first_lon)"
            " VALUES('aa:bb:cc:00:00:02', 'Old', 3, 1000000000000, 1090000000000, 55.5, 82.5);";
        check(q_exec(mig_path, v5), "v5 database written");
        gchar *bak = g_strdup_printf("%s.v1.bak", mig_path);
        guint64 points = 0, located = 0;
        check(wifi_db_gps_stats(mig_path, &points, &located, &error) && points == 1 && located == 2,
              "v5 database opens and reports the backfilled GPS point");
        if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
        check(!g_file_test(bak, G_FILE_TEST_EXISTS), "v5 database was not rebuilt from scratch");
        g_free(bak);
        check(q_int(mig_path, "SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'schema_version'") == 6,
              "schema_version stamped 6");
        check(q_int(mig_path, "SELECT COUNT(*) FROM pragma_table_info('observations')") == 14,
              "ledger gained the GPS columns");
        check(q_int(mig_path, "SELECT COUNT(*) FROM observations") == 3, "ledger rows preserved");
        GPtrArray *pts = wifi_db_load_network_gps(mig_path, "aa:bb:cc:00:00:02", "Old", &error);
        check(pts && pts->len == 1 && error == NULL, "backfilled point loads");
        g_clear_pointer(&error, g_free);
        if (pts && pts->len == 1) {
            DbGpsPoint *p = g_ptr_array_index(pts, 0);
            check(fabs(p->latitude - 55.5) < 1e-9 && fabs(p->longitude - 82.5) < 1e-9 && p->observations == 2 &&
                  !p->interpolated && p->accuracy == 0 && p->first_seen == 1000000000000LL,
                  "backfilled point: 2 observations at the stored position, accuracy unknown");
            check(p->has_signal && p->signal_min == -41 && p->signal_max == -40 && fabs(p->signal_avg + 40.5) < 1e-9,
                  "backfilled signal stats skip the no-signal sentinel");
        }
        if (pts) g_ptr_array_unref(pts);
        GPtrArray *rows = wifi_db_load_networks(mig_path, &gcount, &error);
        DbNetwork *n = gcount == 1 ? g_ptr_array_index(rows, 0) : NULL;
        check(n && n->obs_count == 3 && n->gps_count == 1 && n->has_first_loc,
              "migrated network row keeps its counts and gains gps_count");
        if (rows) g_ptr_array_unref(rows);
        g_clear_pointer(&error, g_free);
        check(wifi_db_gps_stats(mig_path, &points, &located, NULL) && points == 1 && located == 2,
              "second open does not backfill twice");
        /* the relocated row of the migrated ledger gets a position on re-import */
        Dataset *old = dataset_new();
        check(dataset_import_text(old,
              "[{\"sensor\":\"WiFi\",\"time\":\"1090000000000\",\"level\":\"-45\",\"frequency\":\"2412\","
              "\"capabilities\":\"[ESS]\",\"BSSID\":\"aa:bb:cc:00:00:02\",\"SSID\":\"Old\"},"
              "{\"sensor\":\"Location\",\"time\":\"1090000000000\",\"latitude\":\"55.6\",\"longitude\":\"82.6\","
              "\"horizontalAccuracy\":\"8\"}]", -1, "old-again.json", NULL), "v5 capture re-imports");
        check(wifi_db_upsert_dataset(mig_path, old, &error), "v5 capture re-upsert into the migrated database");
        if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
        check(gps_points_of(mig_path) == 2 && q_int(mig_path, "SELECT COUNT(*) FROM observations") == 3 &&
              q_int(mig_path, "SELECT COUNT(*) FROM observations WHERE latitude IS NOT NULL AND accuracy = 8") == 1,
              "re-import locates the unlocated v5 row without adding ledger rows");
        dataset_free(old);
        /* older databases keep the rebuild-from-scratch behaviour */
        check(q_exec(mig_path, "UPDATE meta SET value = '4' WHERE key = 'schema_version'"), "schema stamped v4");
        bak = g_strdup_printf("%s.v1.bak", mig_path);
        check(wifi_db_stats(mig_path, &gcount, NULL, &error) && gcount == 0 && g_file_test(bak, G_FILE_TEST_EXISTS),
              "v4 database is still rebuilt from scratch with a backup");
        if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
        g_free(bak);
    }
    g_free(mig_path);

    /* ---- real captures with GPS rows ---- */
    {
        const char *json_name = "2026-12-12_09-01-07.json";
        const char *zip_name = "2026-12-12_09-01-07.zip";
        const char *sparse_name = "2026-12-18_08-29-00.json";
        gchar *real_json = g_build_filename(logdir, json_name, NULL);
        gchar *real_zip = g_build_filename(logdir, zip_name, NULL);
        gchar *sparse = g_build_filename(logdir, sparse_name, NULL);
        gchar *real_path = g_build_filename(dir, "real-gps.db", NULL);
        if (g_file_test(real_json, G_FILE_TEST_EXISTS)) {
            Dataset *real = dataset_new();
            check(dataset_import_file(real, real_json, NULL), "real GPS capture imports");
            guint expected = expected_gps_points(real), located = located_records(real);
            check(located > 0, "real capture has located observations");
            check(wifi_db_upsert_dataset(real_path, real, &error), "real GPS capture upsert");
            if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
            guint64 points = 0, located64 = 0;
            check(wifi_db_gps_stats(real_path, &points, &located64, &error) && points == expected && located64 == located,
                  "network_gps holds exactly the distinct (network, point) pairs of the capture");
            g_clear_pointer(&error, g_free);
            fprintf(stderr, "  %s: %u records, %u located, %" G_GUINT64_FORMAT " GPS points\n",
                    json_name, real->records->len, located, points);
            GPtrArray *rows = wifi_db_load_networks(real_path, &gcount, &error);
            guint64 sum = 0;
            for (guint i = 0; i < rows->len; i++) sum += ((DbNetwork *)g_ptr_array_index(rows, i))->gps_count;
            g_ptr_array_unref(rows);
            g_clear_pointer(&error, g_free);
            check(sum == points, "per-network gps_count sums to the point gcount");
            GPtrArray *pts = wifi_db_load_network_gps(real_path, "44:df:65:dc:55:51", NULL, &error);
            check(pts && pts->len > 0, "one BSSID loads its points");
            if (pts) {
                guint64 obs = 0;
                for (guint i = 0; i < pts->len; i++) obs += ((DbGpsPoint *)g_ptr_array_index(pts, i))->observations;
                check(obs == (guint64)q_int(real_path,
                      "SELECT COUNT(*) FROM observations WHERE bssid = '44:df:65:dc:55:51' AND latitude IS NOT NULL"),
                      "point observation counts match the ledger for that BSSID");
                g_ptr_array_unref(pts);
            }
            g_clear_pointer(&error, g_free);
            dataset_free(real);
            if (g_file_test(real_zip, G_FILE_TEST_EXISTS)) {
                Dataset *dup = dataset_new();
                check(dataset_import_file(dup, real_zip, NULL), "same session as ZIP imports");
                check(wifi_db_upsert_dataset(real_path, dup, &error), "same session as ZIP upsert");
                if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
                check(wifi_db_gps_stats(real_path, &points, &located64, NULL) && points == expected && located64 == located,
                      "same session re-imported as ZIP adds no points");
                dataset_free(dup);
            } else fprintf(stderr, "skip: %s not found\n", zip_name);
        } else fprintf(stderr, "skip: %s not found\n", json_name);
        if (g_file_test(sparse, G_FILE_TEST_EXISTS)) {
            Dataset *real = dataset_new();
            gchar *sparse_path = g_build_filename(dir, "sparse-gps.db", NULL);
            check(dataset_import_file(real, sparse, NULL), "sparse-GPS capture imports");
            guint located = located_records(real), interpolated = 0;
            for (guint i = 0; i < real->records->len; i++)
                if (((WifiRecord *)g_ptr_array_index(real->records, i))->loc_interpolated) interpolated++;
            check(wifi_db_upsert_dataset(sparse_path, real, &error), "sparse-GPS capture upsert");
            if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); error = NULL; }
            check(located * 100 >= real->records->len * 85 && interpolated > 0,
                  "20 s GPS interval: at least 85 % of scans located, interpolation used");
            fprintf(stderr, "  %s: %u records, %u located (%u interpolated), %u GPS points\n",
                    sparse_name, real->records->len, located, interpolated, expected_gps_points(real));
            guint64 points = 0;
            check(wifi_db_gps_stats(sparse_path, &points, NULL, NULL) && points == expected_gps_points(real),
                  "sparse capture: one network_gps row per distinct (network, point)");
            dataset_free(real);
            g_free(sparse_path);
        } else fprintf(stderr, "skip: %s not found\n", sparse_name);
        g_free(real_json); g_free(real_zip); g_free(sparse); g_free(real_path);
    }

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
