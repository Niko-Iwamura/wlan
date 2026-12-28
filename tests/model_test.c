#include "model.h"
#include <archive.h>
#include <archive_entry.h>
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

static void check_vendor(const char *mac, const char *expected, const char *msg) {
    gchar *vendor = resolve_vendor(mac);
    check(g_strcmp0(vendor, expected) == 0, msg);
    g_free(vendor);
}

/* build an in-memory ZIP whose member order is fully controlled */
static int make_test_zip(void **out, size_t *out_len,
                          const char *annotation_csv, const char *wifi_csv) {
    size_t cap = 65536;
    char *buf = malloc(cap);
    if (!buf) return -1;
    struct archive *a = archive_write_new();
    archive_write_set_format_zip(a);
    if (archive_write_open_memory(a, buf, cap, out_len) != ARCHIVE_OK) {
        archive_write_free(a);
        free(buf);
        return -1;
    }
    const char *names[2] = { "Annotation.csv", "WiFi.csv" };
    const char *bodies[2] = { annotation_csv, wifi_csv };
    for (int i = 0; i < 2; i++) {
        struct archive_entry *e = archive_entry_new();
        archive_entry_set_pathname(e, names[i]);
        archive_entry_set_size(e, strlen(bodies[i]));
        archive_entry_set_filetype(e, AE_IFREG);
        archive_entry_set_perm(e, 0644);
        if (archive_write_header(a, e) != ARCHIVE_OK ||
            archive_write_data(a, bodies[i], strlen(bodies[i])) < 0) {
            archive_entry_free(e);
            archive_write_free(a);
            free(buf);
            return -1;
        }
        archive_entry_free(e);
    }
    archive_write_close(a);
    archive_write_free(a);
    *out = buf;
    return 0;
}

int main(int argc, char **argv) {
    const char *logdir = argc > 1 ? argv[1] : ".";

    /* ---- sample ---- */
    Dataset *ds = dataset_new();
    GError *err = NULL;
    check(dataset_import_text(ds, dataset_sample_json(), -1, "sample.json", &err),
          "sample imports");
    if (err) g_error_free(err);
    check(ds->records->len == 8, "sample has 8 Wi-Fi records");
    check(ds->annotations->len == 1, "sample has 1 annotation");
    check(ds->metadata->len == 1, "sample has 1 metadata row");
    gint annotated = 0;
    for (guint i = 0; i < ds->records->len; i++)
        if (record_has_annotation(g_ptr_array_index(ds->records, i))) annotated++;
    check(annotated == 8, "annotation attaches to all 8 records in +/-2 min window");
    DatasetStats st = dataset_stats(ds);
    check(st.observations == 8 && st.ssids == 7 && st.bssids == 8,
          "sample stats: 8 obs, 7 SSIDs, 8 BSSIDs");
    check(st.channels == 7, "sample channels derived (3,6,1,36,11,60,149)");
    check(st.annotations == 1, "sample annotation count");

    WifiRecord *first = g_ptr_array_index(ds->records, 0);
    check(g_strcmp0(first->vendor, "TP-LINK TECHNOLOGIES CO.,LTD.") == 0, "OUI CC32E5 -> TP-Link");
    check_vendor("C8:5C:E2:70:00:00", "SYNERGY SYSTEMS AND SOLUTIONS",
                 "MA-M 28-bit assignment resolves before MA-L");
    check_vendor("8C:1F:64:AF:A0:00", "DATA ELECTRONIC DEVICES, INC",
                 "MA-S 36-bit assignment resolves before MA-L");
    check_vendor("40:D8:55:0D:70:00", "Avant Technologies",
                 "legacy IAB 36-bit assignment resolves");
    check_vendor("02:5C:E2:70:00:00", "Randomized MAC (locally administered)",
                 "locally administered MAC is not attributed to an IEEE registrant");
    check(g_strcmp0(first->band, "2.4 GHz") == 0 && first->channel == 3,
          "2422 MHz -> channel 3 / 2.4 GHz");
    gboolean has_wpa2 = FALSE;
    for (guint ti = 0; ti < first->tags->len; ti++)
        if (g_strcmp0(g_ptr_array_index(first->tags, ti), "WPA2") == 0) has_wpa2 = TRUE;
    check(has_wpa2, "WPA2 tag extracted");
    check(g_strcmp0(g_ptr_array_index(first->tags, 0), "CCMP") == 0, "tags sorted alphabetically");
    check(g_strcmp0(first->time_raw, "1797058395678000000") == 0, "raw time preserved");
    check(first->timestamp_ms == 1797058395678, "ns timestamp -> ms");

    gchar *json = dataset_export_json(ds, ds->records);
    check(strstr(json, "wifi-report-atlas/v1") != NULL, "JSON export has format");
    check(strstr(json, "TP-Link_6C1F") != NULL, "JSON export has records");
    g_free(json);
    gchar *csv = dataset_export_csv(ds, ds->records);
    check(strstr(csv, "securityTags") != NULL, "CSV export has headers");
    g_free(csv);
    dataset_free(ds);

    /* ---- real captures ---- */
    GString *path = g_string_new("");
    g_string_printf(path, "%s/2026-12-12_06-57-58.json", logdir);
    Dataset *real = dataset_new();
    err = NULL;
    check(dataset_import_file(real, path->str, &err), "real JSON log imports");
    if (err) { fprintf(stderr, "  err: %s\n", err->message); g_error_free(err); }
    check(real->records->len == 1301, "real log has 1301 Wi-Fi records");
    check(real->annotations->len == 5, "real log has 5 annotations");
    DatasetStats rs = dataset_stats(real);
    check(rs.observations == 1301 && rs.annotations == 5, "real stats");
    gsize annotated_real = 0;
    for (guint i = 0; i < real->records->len; i++)
        if (record_has_annotation(g_ptr_array_index(real->records, i))) annotated_real++;
    check(annotated_real > 0, "imported annotations attach by time window");
    fprintf(stderr, "  annotated rows: %u of %u\n", (guint)annotated_real, rs.observations);

    GPtrArray *agg_ssid = dataset_aggregate(real, FALSE);
    check(agg_ssid->len > 0, "SSID aggregate built");
    GPtrArray *agg_bssid = dataset_aggregate(real, TRUE);
    check(agg_bssid->len > 0, "BSSID aggregate built");
    g_ptr_array_unref(agg_ssid);
    g_ptr_array_unref(agg_bssid);

    guint nets = 0;
    NetworkEntry **entries = dataset_networks_sorted(real, &nets);
    check(nets > 0 && entries[0]->obs_count >= entries[nets - 1]->obs_count,
          "network catalog sorted by observations");
    network_entries_free(entries);

    /* ---- zip import ---- */
    g_string_printf(path, "%s/2026-12-12_06-57-58.zip", logdir);
    Dataset *zipds = dataset_new();
    err = NULL;
    check(dataset_import_file(zipds, path->str, &err), "zip archive imports");
    if (err) { fprintf(stderr, "  err: %s\n", err->message); g_error_free(err); }
    check(zipds->records->len == 1301, "zip WiFi.csv has 1301 records");
    check(zipds->annotations->len == 5, "zip Annotation.csv has 5 annotations");
    check(zipds->metadata->len == 1, "zip Metadata.csv has 1 metadata row");
    dataset_free(zipds);

    /* ---- second file + compare ---- */
    g_string_printf(path, "%s/2026-12-12_06-53-15.json", logdir);
    check(dataset_import_file(real, path->str, NULL), "second capture imports");
    check(real->sources->len == 2, "two sources registered");
    CompareResult *cmp = compare_captures(real,
                                          g_ptr_array_index(real->sources, 0),
                                          g_ptr_array_index(real->sources, 1), 90);
    check(cmp != NULL && cmp->common_bssids->len > 0, "compare finds shared BSSIDs");
    fprintf(stderr, "  verdict=%s jaccard=%.3f common=%u strong=%u rare=%u\n",
            cmp->verdict, cmp->jaccard, cmp->common_bssids->len,
            cmp->strong_matches->len, cmp->rare_matches->len);
    check(strlen(cmp->summary) > 0, "compare summary built");
    compare_result_free(cmp);
    dataset_free(real);

    /* ---- network catalog is folded in incrementally, file after file ---- */
    {
        /* a second capture that sees a sample BSSID again (new time, new level)
         * plus one network the sample does not know */
        const char *more_json =
            "[{\"sensor\":\"WiFi\",\"time\":\"1797058495678000000\",\"level\":\"-70\",\"frequency\":\"2412\","
            "\"capabilities\":\"[WPA2-PSK-CCMP][ESS]\",\"BSSID\":\"cc:32:e5:2b:6c:1f\",\"SSID\":\"TP-Link_6C1F\"},"
            "{\"sensor\":\"WiFi\",\"time\":\"1797058495678000000\",\"level\":\"-55\",\"frequency\":\"2437\","
            "\"capabilities\":\"[WPA2-PSK-CCMP][ESS]\",\"BSSID\":\"aa:bb:cc:dd:ee:ff\",\"SSID\":\"Newcomer\"}]";
        Dataset *inc = dataset_new();
        check(dataset_import_text(inc, dataset_sample_json(), -1, "sample.json", NULL),
              "incremental catalog: sample imports");
        check(g_hash_table_size(inc->networks) == 8, "incremental catalog: 8 networks after the first file");
        check(dataset_import_text(inc, more_json, -1, "more.json", NULL),
              "incremental catalog: second capture imports");
        check(g_hash_table_size(inc->networks) == 9, "incremental catalog: 9 networks after the second file");
        NetworkEntry *seen = g_hash_table_lookup(inc->networks, "cc:32:e5:2b:6c:1f");
        check(seen && seen->obs_count == 2 && seen->min_level == -70 && seen->max_level == -69 &&
              seen->sources->len == 2 && seen->channels->len == 2,
              "incremental catalog: known BSSID merged across both files");
        /* a third import made only of duplicates must leave the catalog alone */
        check(dataset_import_text(inc, more_json, -1, "more-copy.json", NULL) &&
              inc->duplicate_records == 2 && g_hash_table_size(inc->networks) == 9 &&
              seen->obs_count == 2 && seen->sources->len == 2,
              "incremental catalog: duplicate-only import changes nothing");

        /* the incrementally built catalog must equal a from-scratch build */
        Dataset *ref = dataset_slice_new(inc, 0);
        gboolean same = g_hash_table_size(ref->networks) == g_hash_table_size(inc->networks);
        GHashTableIter it;
        gpointer key, value;
        g_hash_table_iter_init(&it, inc->networks);
        while (same && g_hash_table_iter_next(&it, &key, &value)) {
            const NetworkEntry *a = value;
            const NetworkEntry *b = g_hash_table_lookup(ref->networks, key);
            same = b && a->obs_count == b->obs_count && a->level_samples == b->level_samples &&
                   a->min_level == b->min_level && a->max_level == b->max_level &&
                   a->first_seen == b->first_seen && a->last_seen == b->last_seen &&
                   g_strcmp0(a->ssid, b->ssid) == 0 && g_strcmp0(a->extra, b->extra) == 0 &&
                   a->tags->len == b->tags->len && a->sources->len == b->sources->len &&
                   a->channels->len == b->channels->len && a->frequencies->len == b->frequencies->len;
        }
        check(same, "incremental catalog equals a from-scratch build");
        dataset_free(ref);
        dataset_free(inc);
    }

    /* ---- sorting ---- */
    Dataset *sortds = dataset_new();
    dataset_import_text(sortds, dataset_sample_json(), -1, "sample.json", NULL);
    dataset_sort_records(sortds->records, SORT_LEVEL, FALSE);
    check(((WifiRecord *)g_ptr_array_index(sortds->records, 0))->level == -33,
          "sort by signal descending starts at -33");
    dataset_sort_records(sortds->records, SORT_SSID, TRUE);
    check(g_utf8_collate(((WifiRecord *)g_ptr_array_index(sortds->records, 0))->ssid,
                         ((WifiRecord *)g_ptr_array_index(sortds->records, 1))->ssid) <= 0,
          "sort by SSID ascending");
    dataset_free(sortds);

    /* ---- security stats: single tags + combos per network ---- */
    {
        Dataset *sec = dataset_new();
        dataset_import_text(sec, dataset_sample_json(), -1, "sample.json", NULL);
        GPtrArray *net_tags = dataset_tag_counts_networks(sec);
        guint ess = 0, wpa2 = 0, mfpc = 0;
        for (guint i = 0; i < net_tags->len; i++) {
            TagCount *tc = g_ptr_array_index(net_tags, i);
            if (g_strcmp0(tc->tag, "ESS") == 0) ess = tc->count;
            if (g_strcmp0(tc->tag, "WPA2") == 0) wpa2 = tc->count;
            if (g_strcmp0(tc->tag, "MFPC") == 0) mfpc = tc->count;
        }
        check(ess == 8, "ESS carried by all 8 networks");
        check(wpa2 == 7, "WPA2 carried by 7 of 8 networks (RSN counts as WPA2)");
        check(mfpc == 2, "MFPC carried by 2 of 8 networks");
        g_ptr_array_unref(net_tags);

        GPtrArray *combos = dataset_combo_counts(sec);
        check(combos->len == 8, "8 distinct security combos on the sample");
        if (combos->len) {
            TagCount *top = g_ptr_array_index(combos, 0);
            TagCount *last = g_ptr_array_index(combos, combos->len - 1);
            check(top->count >= 1 && last->count >= 1, "combo counts sorted");
            check(strstr(top->tag, " + ") != NULL, "combo text uses ' + ' separator");
        }
        g_ptr_array_unref(combos);

        /* slice: only the last 4 records (first_seen 4..8) */
        Dataset *slice = dataset_slice_new(sec, 4);
        check(slice->records->len == 4, "slice holds records 4..8");
        check(g_hash_table_size(slice->networks) == 4, "slice builds 4 networks");
        dataset_free(slice);
        dataset_free(sec);
    }

    /* ---- zip with Annotation.csv BEFORE WiFi.csv (member-order regression) ---- */
    {
        const char *ann_csv = "time,text\n1797058395678,entrance note\n";
        const char *wifi_csv = "time,level,frequency,capabilities,BSSID,SSID\n"
            "1797058395678,-70,2437,[ESS][WPA2-PSK-CCMP],aa:bb:cc:dd:ee:ff,OrderTest\n";
        void *zip = NULL;
        size_t zip_len = 0;
        check(make_test_zip(&zip, &zip_len, ann_csv, wifi_csv) == 0, "test zip built");
        Dataset *z = dataset_new();
        GError *ze = NULL;
        check(dataset_import_zip_memory(z, zip, zip_len, "order.zip", &ze), "order.zip imports");
        if (ze) { fprintf(stderr, "  err: %s\n", ze->message); g_error_free(ze); }
        check(z->records->len == 1 && z->annotations->len == 1, "order.zip rows");
        guint attached = 0;
        for (guint i = 0; i < z->records->len; i++)
            if (record_has_annotation(g_ptr_array_index(z->records, i))) attached++;
        check(attached == 1, "annotation attaches although stored before WiFi.csv");
        dataset_free(z);
        free(zip);
    }

    /* ---- tar import (Sensor Logger tar export) ---- */
    {
        gchar *tar = g_strdup_printf("%s/../2026-12-1.tar", logdir);
        if (g_file_test(tar, G_FILE_TEST_EXISTS)) {
            Dataset *tds = dataset_new();
            GError *te = NULL;
            check(dataset_import_file(tds, tar, &te), "tar bundle imports");
            if (te) { fprintf(stderr, "  err: %s\n", te->message); g_error_free(te); }
            check(tds->records->len == 22560, "tar has 22560 Wi-Fi rows (6 JSON members)");
            fprintf(stderr, "  tar: %u records, %u annotations, %u metadata\n",
                    tds->records->len, tds->annotations->len, tds->metadata->len);
            check(tds->annotations->len > 0, "tar annotations parsed");
            guint ta = 0;
            for (guint i = 0; i < tds->records->len; i++)
                if (record_has_annotation(g_ptr_array_index(tds->records, i))) ta++;
            check(ta > 0, "tar annotations attach to records");
            dataset_free(tds);
        } else {
            fprintf(stderr, "skip: %s not found\n", tar);
        }
        g_free(tar);
    }

    g_string_free(path, TRUE);
    fprintf(stderr, failures ? "\n%d FAILURES\n" : "\nALL MODEL TESTS PASSED\n", failures);
    return failures ? 1 : 0;
}
