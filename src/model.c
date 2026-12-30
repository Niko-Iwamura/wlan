/*
 * Wi-Fi Report Atlas — data model implementation.
 */
#include "model.h"
#include <glib/gstdio.h>
#include "oui_table.h"

#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static gchar *sdup(const gchar *s) { return g_strdup(s ? s : ""); }

static gboolean extra_key_is_stable(const gchar *key);

static gchar *lower_sdup(const gchar *s) {
    if (!s) return g_strdup("");
    gchar *out = g_utf8_strdown(s, -1);
    return out;
}

static gchar *json_node_as_string(JsonNode *node) {
    if (!node) return g_strdup("");
    if (JSON_NODE_HOLDS_VALUE(node)) {
        if (json_node_get_value_type(node) == G_TYPE_STRING)
            return g_strdup(json_node_get_string(node));
        if (json_node_get_value_type(node) == G_TYPE_INT64)
            return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
        if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
            return g_strdup_printf("%g", json_node_get_double(node));
        if (json_node_get_value_type(node) == G_TYPE_BOOLEAN)
            return g_strdup(json_node_get_boolean(node) ? "true" : "false");
    }
    return g_strdup("");
}

static gchar *obj_string(JsonObject *o, const gchar *key) {
    if (!o || !json_object_has_member(o, key)) return g_strdup("");
    return json_node_as_string(json_object_get_member(o, key));
}

static gboolean obj_has(JsonObject *o, const gchar *key) {
    return o && json_object_has_member(o, key);
}

static gboolean obj_number(JsonObject *o, const gchar *key, gdouble *out) {
    if (!o || !json_object_has_member(o, key)) return FALSE;
    JsonNode *node = json_object_get_member(o, key);
    if (!node || !JSON_NODE_HOLDS_VALUE(node)) return FALSE;
    GType t = json_node_get_value_type(node);
    if (t == G_TYPE_INT64) { *out = (gdouble)json_node_get_int(node); return TRUE; }
    if (t == G_TYPE_DOUBLE) { *out = json_node_get_double(node); return TRUE; }
    if (t == G_TYPE_STRING) {
        const gchar *s = json_node_get_string(node);
        if (!s || !*s) return FALSE;
        gchar *end = NULL;
        gdouble v = g_ascii_strtod(s, &end);
        if (end && end != s) { *out = v; return TRUE; }
    }
    return FALSE;
}

static guint fnv1a(const gchar *s) {
    guint32 hash = 2166136261u;
    for (const gchar *p = s; *p; p++) {
        hash ^= (guchar)*p;
        hash *= 16777619u;
    }
    return (guint)hash;
}

/* ------------------------------------------------------------------ */
/* normalization                                                       */
/* ------------------------------------------------------------------ */

gdouble derive_channel(gdouble f) {
    if (f <= 0) return -1;
    if (f == 2484) return 14;
    if (f >= 2412 && f <= 2472) return floor((f - 2407) / 5.0 + 0.5);
    if (f >= 5000 && f <= 5900) return floor((f - 5000) / 5.0 + 0.5);
    if (f >= 5950 && f <= 7125) return floor((f - 5950) / 5.0 + 0.5);
    return -1;
}

const gchar *derive_band(gdouble f, gboolean has_frequency) {
    if (!has_frequency) return "Unknown band";
    if (f < 2500) return "2.4 GHz";
    if (f < 5950) return "5 GHz";
    return "6 GHz";
}

GPtrArray *extract_security_tags(const gchar *capabilities) {
    GPtrArray *tags = g_ptr_array_new_with_free_func(g_free);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const gchar *p = capabilities ? capabilities : "";

    while (*p) {
        if (*p != '[') { p++; continue; }
        const gchar *start = p + 1;
        const gchar *end = strchr(start, ']');
        if (!end) break;
        gchar *chunk = g_strndup(start, end - start);
        g_strstrip(chunk);
        gchar *upper = g_ascii_strup(chunk, -1);
        g_free(chunk);

        if (*upper) {
            if (strstr(upper, "WPA3") || strstr(upper, "SAE"))
                g_hash_table_add(seen, g_strdup("WPA3"));
            if (strstr(upper, "WPA2") || strstr(upper, "RSN"))
                g_hash_table_add(seen, g_strdup("WPA2"));
            if (g_str_has_prefix(upper, "WPA-") || g_strcmp0(upper, "WPA") == 0)
                g_hash_table_add(seen, g_strdup("WPA"));
            const gchar *tokens[] = { "WPS", "ESS", "MFPC", "PSK", "SAE", "TKIP", "CCMP", "RSN", "WEP", NULL };
            for (guint i = 0; tokens[i]; i++)
                if (strstr(upper, tokens[i]))
                    g_hash_table_add(seen, g_strdup(tokens[i]));
        }
        g_free(upper);
        p = end + 1;
    }

    if (g_hash_table_size(seen) == 0) {
        gchar *upper = g_ascii_strup(p, -1);
        if (!*p || strstr(upper, "OPEN")) g_hash_table_add(seen, g_strdup("OPEN"));
        else g_hash_table_add(seen, g_strdup("OPEN"));
        g_free(upper);
    }

    GList *keys = g_hash_table_get_keys(seen);
    keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
    for (GList *l = keys; l; l = l->next)
        g_ptr_array_add(tags, g_strdup((const gchar *)l->data));
    g_list_free(keys);
    g_hash_table_destroy(seen);
    return tags;
}


static gchar *normalize_mac(const gchar *value) {
    GString *out = g_string_new("");
    for (const gchar *p = value ? value : ""; *p; p++) {
        if (g_ascii_isxdigit(*p)) g_string_append_c(out, g_ascii_toupper(*p));
    }
    return g_string_free(out, FALSE);
}

static gint oui_cmp(gconstpointer a, gconstpointer b) {
    return strcmp(((const OuiEntry *)a)->prefix, ((const OuiEntry *)b)->prefix);
}

gchar *extra_lookup(const gchar *blob, const gchar *key) {
    if (!blob || !*blob || !key || !*key) return NULL;
    gchar **lines = g_strsplit(blob, "\n", -1);
    gchar *hit = NULL;
    gsize klen = strlen(key);
    for (guint i = 0; lines[i] && !hit; i++) {
        const gchar *line = g_strstrip(lines[i]);
        if (strncmp(line, key, klen) == 0 && line[klen] == ':') {
            const gchar *v = line + klen + 1;
            while (*v == ' ') v++;
            hit = g_strdup(v);
        }
    }
    g_strfreev(lines);
    return hit;
}

gchar *resolve_oui(const gchar *bssid) {
    gchar *mac = normalize_mac(bssid);
    if (strlen(mac) < 6) { g_free(mac); return g_strdup("—"); }
    gchar *oui = g_strndup(mac, 6);
    g_free(mac);
    return oui;
}

gchar *resolve_vendor(const gchar *bssid) {
    gchar *mac = normalize_mac(bssid);
    gsize mac_len = strlen(mac);
    if (mac_len >= 6) {
        /* The U/L bit means this address is locally administered (e.g. Wi-Fi
         * privacy randomization). It must not be attributed to an IEEE vendor. */
        if (g_ascii_xdigit_value(mac[1]) & 0x2) {
            g_free(mac);
            return g_strdup("Randomized MAC (locally administered)");
        }

        /* Longest-prefix match: MA-S and legacy IAB (36-bit), MA-M (28-bit),
         * then MA-L (24-bit). A short prefix must never shadow a narrower
         * assignment carved out of its address space. */
        const struct {
            guint length;
            const OuiEntry *entries;
            gsize count;
        } tables[] = {
            { 9, OUI_MAS_MAP, OUI_MAS_COUNT },
            { 9, OUI_IAB_MAP, OUI_IAB_COUNT },
            { 7, OUI_MAM_MAP, OUI_MAM_COUNT },
            { 6, OUI_MAL_MAP, OUI_MAL_COUNT }
        };
        for (guint i = 0; i < G_N_ELEMENTS(tables); i++) {
            if (mac_len < tables[i].length) continue;
            gchar prefix[10];
            memcpy(prefix, mac, tables[i].length);
            prefix[tables[i].length] = '\0';
            OuiEntry key = { prefix, NULL };
            const OuiEntry *hit = bsearch(&key, tables[i].entries,
                                          tables[i].count, sizeof(OuiEntry),
                                          oui_cmp);
            if (hit) {
                gchar *vendor = g_strdup(hit->vendor);
                g_free(mac);
                return vendor;
            }
        }
    }
    g_free(mac);
    return g_strdup("Unknown OUI");
}

gint64 parse_timestamp_ms(const gchar *raw) {
    if (!raw || !*raw) return 0;
    gchar *end = NULL;
    gdouble d = g_ascii_strtod(raw, &end);
    if (end && end != raw && *end == '\0') {
        gdouble a = fabs(d);
        if (a > 1e17) return (gint64)(d / 1e6);   /* nanoseconds */
        if (a > 1e14) return (gint64)(d / 1e3);   /* microseconds */
        if (a > 1e11) return (gint64)d;            /* milliseconds */
        return (gint64)(d * 1000.0);               /* seconds */
    }

    GDateTime *dt = g_date_time_new_from_iso8601(raw, NULL);
    if (!dt) {
        gchar *fixed = g_strdup(raw);
        for (gchar *q = fixed; *q; q++) if (*q == ' ') { *q = 'T'; break; }
        dt = g_date_time_new_from_iso8601(fixed, NULL);
        g_free(fixed);
    }
    if (!dt) return 0;
    gint64 ms = g_date_time_to_unix(dt) * 1000 + g_date_time_get_microsecond(dt) / 1000;
    g_date_time_unref(dt);
    return ms;
}

gchar *format_timestamp(gint64 timestamp_ms, const gchar *fallback) {
    if (timestamp_ms <= 0) return g_strdup(fallback && *fallback ? fallback : "—");
    GDateTime *dt = g_date_time_new_from_unix_local(timestamp_ms / 1000);
    gchar *out = g_date_time_format(dt, "%Y-%m-%d %H:%M:%S");
    g_date_time_unref(dt);
    return out;
}

/* ------------------------------------------------------------------ */
/* record / annotation lifecycle                                       */
/* ------------------------------------------------------------------ */

WifiRecord *record_new(void) {
    WifiRecord *r = g_new0(WifiRecord, 1);
    r->tags = g_ptr_array_new_with_free_func(g_free);
    r->annotation_ids = g_ptr_array_new_with_free_func(g_free);
    r->frequency = -1;
    r->channel = -1;
    r->level = 0;
    r->band = g_strdup("Unknown band");
    return r;
}

void record_free(gpointer p) {
    WifiRecord *r = p;
    if (!r) return;
    g_free(r->id); g_free(r->ssid); g_free(r->bssid); g_free(r->oui);
    g_free(r->vendor); g_free(r->capabilities); g_free(r->band);
    g_free(r->time_raw); g_free(r->source_file); g_free(r->extra);
    g_free(r->phy); g_free(r->country);
    g_free(r->wps_manufacturer); g_free(r->wps_model);
    g_ptr_array_free(r->tags, TRUE);
    g_ptr_array_free(r->annotation_ids, TRUE);
    g_free(r);
}

Annotation *annotation_new(void) {
    Annotation *a = g_new0(Annotation, 1);
    a->record_ids = g_ptr_array_new_with_free_func(g_free);
    return a;
}

void annotation_free(gpointer p) {
    Annotation *a = p;
    if (!a) return;
    g_free(a->id); g_free(a->text); g_free(a->time_raw); g_free(a->source_file);
    g_ptr_array_free(a->record_ids, TRUE);
    g_free(a);
}

void network_entry_free(gpointer p) {
    NetworkEntry *e = p;
    if (!e) return;
    g_free(e->bssid); g_free(e->ssid); g_free(e->oui); g_free(e->vendor);
    g_array_free(e->channels, TRUE);
    g_array_free(e->frequencies, TRUE);
    g_ptr_array_free(e->tags, TRUE);
    g_ptr_array_free(e->sources, TRUE);
    if (e->extra_lines) g_ptr_array_free(e->extra_lines, TRUE);
    g_free(e->extra);
    if (e->bws) g_ptr_array_free(e->bws, TRUE);
    if (e->phys) g_ptr_array_free(e->phys, TRUE);
    if (e->countries) g_ptr_array_free(e->countries, TRUE);
    if (e->wps_manus) g_ptr_array_free(e->wps_manus, TRUE);
    if (e->wps_models) g_ptr_array_free(e->wps_models, TRUE);
    if (e->gps_points) g_hash_table_destroy(e->gps_points);
    g_free(e);
}

/* Every GPS point a network was observed at counts once, however many scans
 * were taken there; the set mirrors the persistent network_gps table. The
 * table owns @key whether or not the point was new (g_hash_table_add keeps
 * the key it is given either way), so it is never freed here. */
static void network_entry_add_location(NetworkEntry *e, WifiRecord *r) {
    if (!e->gps_points) e->gps_points = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (g_hash_table_add(e->gps_points, g_strdup_printf("%.7f\x1f%.7f", r->latitude, r->longitude)))
        e->gps_count++;
}

static void network_entry_add_source(NetworkEntry *e, const gchar *source) {
    for (guint i = 0; i < e->sources->len; i++)
        if (g_strcmp0(g_ptr_array_index(e->sources, i), source) == 0) return;
    g_ptr_array_add(e->sources, g_strdup(source));
}

static void network_entry_add_tag(NetworkEntry *e, const gchar *tag) {
    for (guint i = 0; i < e->tags->len; i++)
        if (g_strcmp0(g_ptr_array_index(e->tags, i), tag) == 0) return;
    g_ptr_array_add(e->tags, g_strdup(tag));
}

static void network_entry_add_int(GArray *arr, gint value) {
    for (guint i = 0; i < arr->len; i++)
        if (g_array_index(arr, gint, i) == value) return;
    g_array_append_val(arr, value);
}

/* Merge the record's extra blob ("key: value\n" lines) into the network,
 * keeping unique non-empty lines so a BSSID seen many times carries one copy.
 * Volatile per-scan keys (seconds_elapsed, *_dbm, ...) are dropped here: they
 * are unique per row and would otherwise flood the blob with one line per scan. */
static void network_entry_add_extra(NetworkEntry *e, const gchar *extra) {
    if (!extra || !*extra) return;
    if (!e->extra_lines) e->extra_lines = g_ptr_array_new_with_free_func(g_free);
    gchar **lines = g_strsplit(extra, "\n", -1);
    for (guint i = 0; lines[i]; i++) {
        gchar *line = g_strdup(lines[i]);
        g_strstrip(line);
        if (!*line) { g_free(line); continue; }
        /* drop the volatile key line ("key: value") */
        gchar *colon = strchr(line, ':');
        if (colon) {
            gchar *key = g_strndup(line, colon - line);
            g_strstrip(key);
            gboolean volatile_key = !extra_key_is_stable(key);
            g_free(key);
            if (volatile_key) { g_free(line); continue; }
        }
        gboolean dup = FALSE;
        for (guint j = 0; j < e->extra_lines->len; j++)
            if (g_strcmp0(g_ptr_array_index(e->extra_lines, j), line) == 0) { dup = TRUE; break; }
        if (!dup) g_ptr_array_add(e->extra_lines, line); else g_free(line);
    }
    g_strfreev(lines);
}

static void network_entry_add_str(GPtrArray *arr, const gchar *value) {
    if (!value || !*value) return;
    for (guint i = 0; i < arr->len; i++)
        if (g_strcmp0(g_ptr_array_index(arr, i), value) == 0) return;
    g_ptr_array_add(arr, g_strdup(value));
}

/* Aggregate the stable rich-capture columns of one observation. */
static void network_entry_add_rich(NetworkEntry *e, WifiRecord *r) {
    if (r->has_bw_mhz) {
        e->has_bw = TRUE;
        e->bw_mhz = e->bw_mhz > 0 ? MAX(e->bw_mhz, r->bw_mhz) : r->bw_mhz;
    }
    if (r->has_stations) {
        e->has_stations = TRUE;
        e->stations_total += r->stations;
        e->stations = e->stations_total / (gint64)MAX(1, e->obs_count);
    }
    if (r->has_chan_util) {
        e->has_chan_util = TRUE;
        e->chan_util_pct = e->chan_util_samples
            ? (e->chan_util_pct * e->chan_util_samples + r->chan_util_pct) / (e->chan_util_samples + 1)
            : r->chan_util_pct;
        e->chan_util_samples++;
    }
    network_entry_add_str(e->phys, r->phy);
    network_entry_add_str(e->countries, r->country);
    network_entry_add_str(e->wps_manus, r->wps_manufacturer);
    network_entry_add_str(e->wps_models, r->wps_model);
}

gboolean record_has_annotation(WifiRecord *r) {
    return r && r->annotation_ids->len > 0;
}

gchar *record_annotation_text(Dataset *ds, WifiRecord *r) {
    GString *out = g_string_new("");
    for (guint i = 0; i < r->annotation_ids->len; i++) {
        const gchar *id = g_ptr_array_index(r->annotation_ids, i);
        for (guint j = 0; j < ds->annotations->len; j++) {
            Annotation *a = g_ptr_array_index(ds->annotations, j);
            if (g_strcmp0(a->id, id) == 0) {
                if (out->len) g_string_append(out, " · ");
                g_string_append(out, a->text);
                break;
            }
        }
    }
    return g_string_free(out, FALSE);
}

void dataset_attach_annotation(Dataset *ds, Annotation *ann, WifiRecord *rec) {
    if (!ds || !ann || !rec) return;
    for (guint i = 0; i < rec->annotation_ids->len; i++)
        if (g_strcmp0(g_ptr_array_index(rec->annotation_ids, i), ann->id) == 0) return;
    g_ptr_array_add(rec->annotation_ids, g_strdup(ann->id));
    for (guint i = 0; i < ann->record_ids->len; i++)
        if (g_strcmp0(g_ptr_array_index(ann->record_ids, i), rec->id) == 0) return;
    g_ptr_array_add(ann->record_ids, g_strdup(rec->id));
}

/* ------------------------------------------------------------------ */
/* dataset lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void metadata_node_free(gpointer p) {
    if (p) json_node_unref((JsonNode *)p);
}

Dataset *dataset_new(void) {
    Dataset *ds = g_new0(Dataset, 1);
    ds->records = g_ptr_array_new_with_free_func(record_free);
    ds->annotations = g_ptr_array_new_with_free_func(annotation_free);
    ds->metadata = g_ptr_array_new_with_free_func(metadata_node_free);
    ds->networks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, network_entry_free);
    ds->sources = g_ptr_array_new_with_free_func(g_free);
    ds->warnings = g_ptr_array_new_with_free_func(g_free);
    return ds;
}

void dataset_clear(Dataset *ds) {
    if (!ds) return;
    g_ptr_array_set_size(ds->records, 0);
    g_ptr_array_set_size(ds->annotations, 0);
    g_ptr_array_set_size(ds->metadata, 0);
    g_hash_table_remove_all(ds->networks);
    ds->networks_built = 0;
    g_ptr_array_set_size(ds->sources, 0);
    g_ptr_array_set_size(ds->warnings, 0);
    g_clear_pointer(&ds->record_keys, g_hash_table_destroy);
    ds->duplicate_records = 0;
    ds->manual_annotation_counter = 0;
    ds->location_pass_fixes = ds->location_pass_records = ds->location_pass_notes = G_MAXUINT;
}

void dataset_free(Dataset *ds) {
    if (!ds) return;
    g_ptr_array_free(ds->records, TRUE);
    g_ptr_array_free(ds->annotations, TRUE);
    g_ptr_array_free(ds->metadata, TRUE);
    g_hash_table_destroy(ds->networks);
    g_ptr_array_free(ds->sources, TRUE);
    g_ptr_array_free(ds->warnings, TRUE);
    g_clear_pointer(&ds->record_keys, g_hash_table_destroy);
    if (ds->locations) g_ptr_array_unref(ds->locations);
    g_free(ds);
}

Dataset *dataset_slice_new(Dataset *ds, guint from_index) {
    Dataset *out = dataset_new();
    g_ptr_array_free(out->records, TRUE);
    out->records = g_ptr_array_new(); /* shares WifiRecord pointers with ds */
    for (guint i = from_index; i < ds->records->len; i++)
        g_ptr_array_add(out->records, g_ptr_array_index(ds->records, i));
    dataset_build_networks(out);
    return out;
}

static void dataset_add_source(Dataset *ds, const gchar *source) {
    for (guint i = 0; i < ds->sources->len; i++)
        if (g_strcmp0(g_ptr_array_index(ds->sources, i), source) == 0) return;
    g_ptr_array_add(ds->sources, g_strdup(source));
}

static void dataset_add_warning(Dataset *ds, const gchar *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    gchar *msg = g_strdup_vprintf(fmt, args);
    va_end(args);
    g_ptr_array_add(ds->warnings, msg);
}

/* ------------------------------------------------------------------ */
/* JSON row handling                                                   */
/* ------------------------------------------------------------------ */

static gboolean row_is_wifi(JsonObject *o) {
    gchar *sensor = obj_string(o, "sensor");
    if (!*sensor) { g_free(sensor); sensor = obj_string(o, "type"); }
    gchar *low = lower_sdup(sensor);
    gboolean wifi = g_strcmp0(low, "wifi") == 0;
    g_free(low);
    g_free(sensor);
    if (wifi) return TRUE;
    if (!obj_has(o, "BSSID") && !obj_has(o, "bssid")) return FALSE;
    return obj_has(o, "frequency") || obj_has(o, "freq") || obj_has(o, "channel") ||
           obj_has(o, "SSID") || obj_has(o, "ssid");
}

static gboolean row_is_annotation(JsonObject *o) {
    gchar *sensor = obj_string(o, "sensor");
    if (!*sensor) { g_free(sensor); sensor = obj_string(o, "type"); }
    gchar *low = lower_sdup(sensor);
    gboolean ann = g_strcmp0(low, "annotation") == 0;
    g_free(low);
    g_free(sensor);
    if (ann) return TRUE;
    if (row_is_wifi(o)) return FALSE;
    return obj_has(o, "annotation") || obj_has(o, "note") || obj_has(o, "notes") ||
           obj_has(o, "label") || obj_has(o, "annotationText") || obj_has(o, "text");
}

static gboolean row_is_metadata(JsonObject *o) {
    gchar *sensor = obj_string(o, "sensor");
    if (!*sensor) { g_free(sensor); sensor = obj_string(o, "type"); }
    gchar *low = lower_sdup(sensor);
    gboolean meta = g_strcmp0(low, "metadata") == 0;
    g_free(low);
    g_free(sensor);
    if (meta) return TRUE;
    return obj_has(o, "device name") || obj_has(o, "recordingEpochTime") ||
           obj_has(o, "recording epoch time");
}

static gboolean row_is_location(JsonObject *o) {
    gchar *sensor = obj_string(o, "sensor");
    if (!*sensor) { g_free(sensor); sensor = obj_string(o, "type"); }
    gchar *low = lower_sdup(sensor);
    gboolean loc = g_strcmp0(low, "location") == 0 || g_strcmp0(low, "gps") == 0;
    g_free(low);
    g_free(sensor);
    if (loc) return TRUE;
    gboolean has_lat = obj_has(o, "latitude") || obj_has(o, "Latitude") || obj_has(o, "lat");
    gboolean has_lon = obj_has(o, "longitude") || obj_has(o, "Longitude") ||
                       obj_has(o, "lon") || obj_has(o, "lng");
    return has_lat && has_lon;
}

void location_fix_free(gpointer p) {
    LocationFix *f = p;
    if (!f) return;
    g_free(f->time_raw);
    g_free(f->source_file);
    g_free(f);
}

static gchar *obj_string_first(JsonObject *o, const gchar *a, const gchar *b, const gchar *c) {
    gchar *v = obj_string(o, a);
    if (!*v && b) { g_free(v); v = obj_string(o, b); }
    if (!*v && c) { g_free(v); v = obj_string(o, c); }
    return v;
}

static LocationFix *location_from_object(JsonObject *o, const gchar *source, guint row_index) {
    (void)row_index;
    gchar *lat_s = obj_string_first(o, "latitude", "Latitude", "lat");
    gchar *lon_s = obj_string_first(o, "longitude", "Longitude", "lon");
    if (!*lon_s) { g_free(lon_s); lon_s = obj_string(o, "lng"); }
    gchar *time_s = obj_string(o, "time");
    gdouble lat = g_ascii_strtod(lat_s, NULL);
    gdouble lon = g_ascii_strtod(lon_s, NULL);
    gint64 ts = parse_timestamp_ms(time_s);
    LocationFix *f = NULL;
    if (ts && lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0 &&
        (lat != 0.0 || lon != 0.0)) {
        f = g_new0(LocationFix, 1);
        f->timestamp_ms = ts;
        f->time_raw = g_strdup(time_s);
        f->latitude = lat;
        f->longitude = lon;
        f->source_file = g_strdup(source ? source : "");
        gchar *alt = obj_string(o, "altitude");
        if (*alt) { f->has_altitude = TRUE; f->altitude = g_ascii_strtod(alt, NULL); }
        g_free(alt);
        gchar *acc = obj_string_first(o, "horizontalAccuracy", "accuracy", NULL);
        if (*acc) f->h_accuracy = g_ascii_strtod(acc, NULL);
        g_free(acc);
        gchar *spd = obj_string(o, "speed");
        if (*spd) f->speed = g_ascii_strtod(spd, NULL);
        g_free(spd);
        gchar *brg = obj_string(o, "bearing");
        if (*brg) f->bearing = g_ascii_strtod(brg, NULL);
        g_free(brg);
    }
    g_free(lat_s); g_free(lon_s); g_free(time_s);
    return f;
}

static void dataset_stage_location(Dataset *ds, LocationFix *f) {
    if (!f) return;
    if (!ds->locations)
        ds->locations = g_ptr_array_new_with_free_func(location_fix_free);
    g_ptr_array_add(ds->locations, f);
    ds->location_staged++;
}

static gchar *annotation_text_of(JsonObject *o) {
    const gchar *keys[] = { "annotation", "annotationText", "text", "label", "note", "notes", "description", "value", NULL };
    for (guint i = 0; keys[i]; i++) {
        gchar *v = obj_string(o, keys[i]);
        if (*v) return v;
        g_free(v);
    }
    return g_strdup("");
}

static gchar *stable_record_id(const gchar *source, guint row_index,
                               const gchar *bssid, const gchar *time_raw) {
    gchar *input = g_strdup_printf("%s|%u|%s|%s", source ? source : "", row_index,
                                   bssid ? bssid : "", time_raw ? time_raw : "");
    guint hash = fnv1a(input);
    g_free(input);
    return g_strdup_printf("r-%08x-%u", hash, row_index);
}

/* rich-capture columns that must never merge into a per-BSSID blob:
 * unique per scan (seconds_elapsed, last_seen_ms, *_dbm signal columns). */
static gboolean extra_key_is_stable(const gchar *key) {
    return g_strcmp0(key, "seconds_elapsed") &&
           g_strcmp0(key, "last_seen_ms") &&
           g_strcmp0(key, "link_signal_dbm") &&
           g_strcmp0(key, "sta_signal_dbm") &&
           g_strcmp0(key, "sta_signal_chain0_dbm") &&
           g_strcmp0(key, "sta_signal_chain1_dbm") &&
           g_strcmp0(key, "sta_signal_avg_dbm") &&
           g_strcmp0(key, "sta_beacon_signal_avg_dbm");
}

/* every column without a dedicated field: values as lines, "1" flags joined */
static gchar *record_extra(JsonObject *o) {
    static const gchar *core[] = { "sensor", "time", "level", "frequency", "channel", "band",
        "capabilities", "securityTags", "BSSID", "SSID", "oui", "vendor", "annotationIds",
        "annotationText", "sourceFile", "bw_mhz", "phy", "country", "wps_manufacturer",
        "wps_model", "stations", "chan_util_pct", "link_signal_dbm", "sta_signal_dbm",
        "sta_signal_chain0_dbm", "sta_signal_chain1_dbm", "sta_signal_avg_dbm",
        "sta_beacon_signal_avg_dbm", "last_seen_ms", NULL };
    GString *values = g_string_new(""), *flags = g_string_new("");
    GList *keys = json_object_get_members(o);
    for (GList *k = keys; k; k = k->next) {
        const gchar *key = k->data;
        if (g_strv_contains(core, key)) continue;
        gchar *v = obj_string(o, key);
        if (g_str_has_prefix(key, "dot11")) {
            if (strcmp(v, "1") == 0)
                g_string_append_printf(flags, "%s%s", flags->len ? ", " : "", key);
            else if (*v && strcmp(v, "0") != 0) /* text, e.g. the network type */
                g_string_append_printf(values, "%s: %s\n", key, v);
        } else if (*v) {
            g_string_append_printf(values, "%s: %s\n", key, v);
        }
        g_free(v);
    }
    g_list_free(keys);
    if (flags->len) g_string_append_printf(values, "flags: %s", flags->str);
    g_string_free(flags, TRUE);
    return g_string_free(values, FALSE);
}

/* rich-capture columns parsed into real fields (columns exist when the source has them) */
static void record_parse_rich_fields(JsonObject *o, WifiRecord *r) {
    r->has_bw_mhz = obj_number(o, "bw_mhz", &r->bw_mhz);
    r->phy = obj_string(o, "phy");
    r->country = obj_string(o, "country");
    r->wps_manufacturer = obj_string(o, "wps_manufacturer");
    r->wps_model = obj_string(o, "wps_model");
    { gdouble v; if (obj_number(o, "stations", &v)) { r->has_stations = TRUE; r->stations = (gint)v; } else r->has_stations = FALSE; }
    r->has_chan_util = obj_number(o, "chan_util_pct", &r->chan_util_pct);
    r->has_link_signal_dbm = obj_number(o, "link_signal_dbm", &r->link_signal_dbm);
    r->has_sta_signal_dbm = obj_number(o, "sta_signal_dbm", &r->sta_signal_dbm);
    r->has_sta_signal_avg_dbm = obj_number(o, "sta_signal_avg_dbm", &r->sta_signal_avg_dbm);
    r->has_sta_beacon_avg_dbm = obj_number(o, "sta_beacon_signal_avg_dbm", &r->sta_beacon_avg_dbm);
    r->has_sta_chain0_dbm = obj_number(o, "sta_signal_chain0_dbm", &r->sta_chain0_dbm);
    r->has_sta_chain1_dbm = obj_number(o, "sta_signal_chain1_dbm", &r->sta_chain1_dbm);
    r->has_seconds_elapsed = obj_number(o, "seconds_elapsed", &r->seconds_elapsed);
}

/* undo iw's \xHH SSID escaping; NULL = keep the escaped text */
static gchar *decode_iw_ssid(const gchar *s) {
    GString *out = g_string_new("");
    gboolean only_nul = TRUE;
    for (const gchar *p = s; *p;) {
        if (p[0] == '\\' && p[1] == 'x' && g_ascii_isxdigit(p[2]) && g_ascii_isxdigit(p[3])) {
            gchar c = (gchar)(g_ascii_xdigit_value(p[2]) * 16 + g_ascii_xdigit_value(p[3]));
            if (c) only_nul = FALSE;
            g_string_append_c(out, c);
            p += 4;
        } else {
            only_nul = FALSE;
            g_string_append_c(out, *p++);
        }
    }
    if (only_nul) { g_string_assign(out, "<hidden SSID>"); return g_string_free(out, FALSE); }
    gboolean ok = g_utf8_validate(out->str, out->len, NULL); /* also rejects NUL */
    for (const gchar *p = out->str; ok && *p; p = g_utf8_next_char(p))
        if (g_unichar_iscntrl(g_utf8_get_char(p))) ok = FALSE;
    return g_string_free(out, !ok);
}

static WifiRecord *record_from_object(JsonObject *o, const gchar *source, guint row_index) {
    WifiRecord *r = record_new();

    gchar *ssid = obj_string(o, "SSID");
    if (!*ssid) { g_free(ssid); ssid = obj_string(o, "ssid"); }
    if (!*ssid) { g_free(ssid); ssid = obj_string(o, "network"); }
    if (!*ssid) { g_free(ssid); ssid = obj_string(o, "name"); }
    if (!*ssid) { g_free(ssid); ssid = g_strdup("<hidden SSID>"); }
    if (obj_has(o, "bw_mhz") && obj_has(o, "phy")) { /* wifi2csv capture */
        gchar *decoded = decode_iw_ssid(ssid);
        if (decoded) { g_free(ssid); ssid = decoded; }
    }
    r->ssid = ssid;

    gchar *bssid = obj_string(o, "BSSID");
    if (!*bssid) { g_free(bssid); bssid = obj_string(o, "bssid"); }
    if (!*bssid) { g_free(bssid); bssid = obj_string(o, "mac"); }
    r->bssid = lower_sdup(bssid);
    g_free(bssid);

    r->capabilities = obj_string(o, "capabilities");
    if (!*r->capabilities) { g_free(r->capabilities); r->capabilities = obj_string(o, "security"); }
    if (!*r->capabilities) { g_free(r->capabilities); r->capabilities = obj_string(o, "tags"); }

    r->has_frequency = obj_number(o, "frequency", &r->frequency);
    if (!r->has_frequency) r->has_frequency = obj_number(o, "freq", &r->frequency);
    if (!r->has_frequency) r->frequency = -1;

    gdouble channel = 0;
    if (obj_number(o, "channel", &channel) && channel > 0) {
        r->has_channel = TRUE;
        r->channel = channel;
    } else {
        r->channel = derive_channel(r->frequency);
        r->has_channel = r->channel > 0;
    }

    r->has_level = obj_number(o, "level", &r->level);
    if (!r->has_level) r->has_level = obj_number(o, "rssi", &r->level);
    if (!r->has_level) r->has_level = obj_number(o, "signal", &r->level);

    r->time_raw = obj_string(o, "time");
    if (!*r->time_raw) { g_free(r->time_raw); r->time_raw = obj_string(o, "timestamp"); }
    if (!*r->time_raw) { g_free(r->time_raw); r->time_raw = obj_string(o, "time_ns"); }
    r->timestamp_ms = parse_timestamp_ms(r->time_raw);

    gchar *band = obj_string(o, "band");
    g_free(r->band);
    if (*band) r->band = band; else { g_free(band); r->band = g_strdup(derive_band(r->frequency, r->has_frequency)); }

    r->tags = extract_security_tags(r->capabilities);
    if (obj_has(o, "securityTags") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(o, "securityTags"))) {
        g_ptr_array_set_size(r->tags, 0);
        JsonArray *arr = json_node_get_array(json_object_get_member(o, "securityTags"));
        for (guint i = 0; i < json_array_get_length(arr); i++) {
            JsonNode *n = json_array_get_element(arr, i);
            g_ptr_array_add(r->tags, json_node_as_string(n));
        }
    }

    r->extra = record_extra(o);
    record_parse_rich_fields(o, r);
    r->phy = r->phy ? r->phy : g_strdup("");
    r->country = r->country ? r->country : g_strdup("");
    r->wps_manufacturer = r->wps_manufacturer ? r->wps_manufacturer : g_strdup("");
    r->wps_model = r->wps_model ? r->wps_model : g_strdup("");
    r->oui = resolve_oui(r->bssid);
    r->vendor = resolve_vendor(r->bssid);
    r->source_file = sdup(source);
    r->row_index = row_index;
    r->id = stable_record_id(source, row_index, r->bssid, r->time_raw);

    gchar *ids = obj_string(o, "annotationIds");
    if (*ids) {
        gchar **parts = g_strsplit(ids, "|", -1);
        for (guint i = 0; parts[i]; i++) {
            gchar *t = g_strdup(parts[i]);
            g_strstrip(t);
            if (*t) g_ptr_array_add(r->annotation_ids, t); else g_free(t);
        }
        g_strfreev(parts);
    }
    g_free(ids);
    return r;
}

static gchar *annotation_content_id(const gchar *text, const gchar *time_raw) {
    gchar *input = g_strdup_printf("%s|%s", time_raw ? time_raw : "", text ? text : "");
    gchar *id = g_strdup_printf("a-%08x", fnv1a(input));
    g_free(input);
    return id;
}

static Annotation *annotation_from_object(JsonObject *o, const gchar *source, guint row_index) {
    Annotation *a = annotation_new();
    a->text = annotation_text_of(o);
    if (!*a->text) { g_free(a->text); a->text = g_strdup("Untitled annotation"); }
    a->time_raw = obj_string(o, "time");
    if (!*a->time_raw) { g_free(a->time_raw); a->time_raw = obj_string(o, "timestamp"); }
    if (!*a->time_raw) { g_free(a->time_raw); a->time_raw = obj_string(o, "time_ns"); }
    a->timestamp_ms = parse_timestamp_ms(a->time_raw);
    a->source_file = sdup(source);

    gchar *id = obj_string(o, "id");
    if (*id) a->id = id;
    else {
        g_free(id);
        /* content-based id: the same note exported as JSON, CSV or inside a ZIP
         * gets the same id and is stored only once */
        (void)row_index;
        a->id = annotation_content_id(a->text, a->time_raw);
    }

    if (obj_has(o, "recordIds") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(o, "recordIds"))) {
        JsonArray *arr = json_node_get_array(json_object_get_member(o, "recordIds"));
        a->explicit_records = TRUE;
        for (guint i = 0; i < json_array_get_length(arr); i++) {
            gchar *rid = json_node_as_string(json_array_get_element(arr, i));
            if (*rid) g_ptr_array_add(a->record_ids, rid); else g_free(rid);
        }
    }
    return a;
}

static void add_metadata_object(Dataset *ds, JsonObject *o) {
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(node, json_object_ref(o));
    g_ptr_array_add(ds->metadata, node);
}

static gchar *record_dedupe_key(const WifiRecord *r) {
    return g_strdup_printf("%s|%s|%g|%g|%s", r->time_raw ? r->time_raw : "",
                           r->bssid ? r->bssid : "", r->frequency,
                           r->has_level ? r->level : 0.0, r->ssid ? r->ssid : "");
}

/* Sensor Logger exports every session twice (JSON + ZIP) and the TAR bundle
 * carries both; importing more than one of them must not double the data.
 * An observation identical in time, BSSID, frequency, level and SSID is the
 * same scan result and is stored once. Returns TRUE when stored. */
static gboolean dataset_add_record_unique(Dataset *ds, WifiRecord *r) {
    if (!ds->record_keys) {
        ds->record_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        for (guint i = 0; i < ds->records->len; i++)
            g_hash_table_add(ds->record_keys, record_dedupe_key(g_ptr_array_index(ds->records, i)));
    }
    if (!g_hash_table_add(ds->record_keys, record_dedupe_key(r))) {
        ds->duplicate_records++;
        record_free(r);
        return FALSE;
    }
    g_ptr_array_add(ds->records, r);
    return TRUE;
}

/* Adds @a unless an annotation with the same id is already stored.
 * Returns TRUE when it was added (ownership taken either way). */
static gboolean dataset_add_annotation_unique(Dataset *ds, Annotation *a) {
    for (guint i = 0; i < ds->annotations->len; i++) {
        Annotation *o = g_ptr_array_index(ds->annotations, i);
        if (g_strcmp0(o->id, a->id) == 0) { annotation_free(a); return FALSE; }
    }
    g_ptr_array_add(ds->annotations, a);
    return TRUE;
}

static gint cmp_gint64(gconstpointer a, gconstpointer b) {
    gint64 x = *(const gint64 *)a, y = *(const gint64 *)b;
    return (x > y) - (x < y);
}

static void attach_range_annotations(Dataset *ds, guint first_annotation) {
    /* burst timestamps = distinct scan instants, sorted + deduped */
    GArray *bursts = g_array_new(FALSE, FALSE, sizeof(gint64));
    for (guint j = 0; j < ds->records->len; j++) {
        WifiRecord *r = g_ptr_array_index(ds->records, j);
        if (r->timestamp_ms) g_array_append_val(bursts, r->timestamp_ms);
    }
    g_array_sort(bursts, cmp_gint64);
    guint w = 0;
    for (guint j = 0; j < bursts->len; j++) {
        gint64 t = g_array_index(bursts, gint64, j);
        if (w == 0 || g_array_index(bursts, gint64, w - 1) != t)
            g_array_index(bursts, gint64, w++) = t;
    }
    g_array_set_size(bursts, w);

    for (guint i = first_annotation; i < ds->annotations->len; i++) {
        Annotation *a = g_ptr_array_index(ds->annotations, i);
        if (!a->timestamp_ms) continue;
        if (a->explicit_records) {
            for (guint j = 0; j < ds->records->len; j++) {
                WifiRecord *r = g_ptr_array_index(ds->records, j);
                for (guint k = 0; k < a->record_ids->len; k++)
                    if (g_strcmp0(g_ptr_array_index(a->record_ids, k), r->id) == 0) {
                        dataset_attach_annotation(ds, a, r);
                        break;
                    }
            }
            continue;
        }
        /* nearest scan burst within 2 min; attach the note to that whole burst */
        guint lo = 0, hi = bursts->len;
        while (lo < hi) {
            guint mid = (lo + hi) / 2;
            if (g_array_index(bursts, gint64, mid) < a->timestamp_ms) lo = mid + 1; else hi = mid;
        }
        gint64 best = 0, bd = G_MAXINT64;
        for (guint k = (lo ? lo - 1 : 0); k < bursts->len && k <= lo; k++) {
            gint64 t = g_array_index(bursts, gint64, k);
            gint64 d = llabs(t - a->timestamp_ms);
            if (d < bd) { bd = d; best = t; }
        }
        if (!best || bd > 120000) continue;
        for (guint j = 0; j < ds->records->len; j++) {
            WifiRecord *r = g_ptr_array_index(ds->records, j);
            if (r->timestamp_ms == best) dataset_attach_annotation(ds, a, r);
        }
    }
    g_array_unref(bursts);
}

static gint location_fix_cmp(gconstpointer a, gconstpointer b) {
    const LocationFix *x = *(LocationFix *const *)a;
    const LocationFix *y = *(LocationFix *const *)b;
    if (x->timestamp_ms < y->timestamp_ms) return -1;
    if (x->timestamp_ms > y->timestamp_ms) return 1;
    return 0;
}

/* Index of the first fix with timestamp >= t (ds->locations sorted by time). */
static guint location_lower_bound(Dataset *ds, gint64 t) {
    guint lo = 0, hi = ds->locations->len;
    while (lo < hi) {
        guint mid = (lo + hi) / 2;
        LocationFix *f = g_ptr_array_index(ds->locations, mid);
        if (f->timestamp_ms < t) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* Positions are kept with 7 decimals (~1 cm): far below any GPS accuracy, and
 * it gives every scan stamped from one fix the same point identity. */
static gdouble round_coord(gdouble v) {
    return round(v * 1e7) / 1e7;
}

/* A lone fix counts as the scan position only this close to the scan (the
 * rule the first GPS support shipped with). */
#define GPS_NEAREST_MS 5000
/* Default of $WIFI_ATLAS_GPS_WINDOW_MS: how far from a scan the fixes before
 * and after it may lie for the scan position to be interpolated between them. */
#define GPS_DEFAULT_WINDOW_MS 30000

static guint gps_window_ms(void) {
    const gchar *env = g_getenv("WIFI_ATLAS_GPS_WINDOW_MS");
    guint64 v = env ? g_ascii_strtoull(env, NULL, 10) : 0;
    return (v > 0 && v <= 600000) ? (guint)v : GPS_DEFAULT_WINDOW_MS;
}

typedef struct {
    gdouble latitude, longitude;
    gdouble accuracy;        /* metres, 0 = unknown */
    gboolean interpolated;   /* estimated between two fixes rather than taken from one */
    gint64 fix_ms;           /* epoch ms of the fix used; 0 when interpolated */
    gboolean has_altitude;
    gdouble altitude;
} ScanPosition;

/* Where the device was when the scan at @t ran:
 *  - the fix taken at @t or the nearest fix within GPS_NEAREST_MS, as is;
 *  - otherwise a time-weighted point between the fixes just before and just
 *    after @t, when both lie within @window_ms (interpolated = TRUE);
 *  - otherwise no position (FALSE). Fixes that contribute are marked used so
 *    the trail keeps them. */
static gboolean locate_scan(Dataset *ds, gint64 t, guint window_ms, ScanPosition *pos) {
    if (!ds->locations || !ds->locations->len || !t) return FALSE;
    guint lo = location_lower_bound(ds, t);
    LocationFix *prev = lo ? g_ptr_array_index(ds->locations, lo - 1) : NULL;
    LocationFix *next = lo < ds->locations->len ? g_ptr_array_index(ds->locations, lo) : NULL;
    gint64 d_prev = prev ? t - prev->timestamp_ms : G_MAXINT64;
    gint64 d_next = next ? next->timestamp_ms - t : G_MAXINT64;

    LocationFix *one = NULL;
    if (d_next == 0) one = next;
    else if (d_prev <= GPS_NEAREST_MS || d_next <= GPS_NEAREST_MS) one = d_prev <= d_next ? prev : next;
    if (one) {
        pos->latitude = round_coord(one->latitude);
        pos->longitude = round_coord(one->longitude);
        pos->accuracy = one->h_accuracy;
        pos->interpolated = FALSE;
        pos->fix_ms = one->timestamp_ms;
        pos->has_altitude = one->has_altitude;
        pos->altitude = one->altitude;
        one->used = TRUE;
        return TRUE;
    }
    if (d_prev <= (gint64)window_ms && d_next <= (gint64)window_ms) {
        gdouble w = (gdouble)d_prev / (gdouble)(d_prev + d_next);
        pos->latitude = round_coord(prev->latitude + w * (next->latitude - prev->latitude));
        pos->longitude = round_coord(prev->longitude + w * (next->longitude - prev->longitude));
        pos->accuracy = MAX(prev->h_accuracy, next->h_accuracy);
        pos->interpolated = TRUE;
        pos->fix_ms = 0;
        pos->has_altitude = prev->has_altitude && next->has_altitude;
        pos->altitude = pos->has_altitude ? prev->altitude + w * (next->altitude - prev->altitude) : 0.0;
        prev->used = next->used = TRUE;
        return TRUE;
    }
    return FALSE;
}

/* Every scan and note gets the position of the device at its own time (see
 * locate_scan); the fixes that contributed are kept, unused ones are pruned
 * once the import completes. The pass re-estimates every record because
 * fixes may have been staged after an earlier pass; it is skipped entirely
 * when neither records nor fixes changed since the previous one. */
static void attach_range_locations(Dataset *ds) {
    if (!ds->locations || !ds->locations->len) return;
    if (ds->location_pass_fixes == ds->location_staged &&
        ds->location_pass_records == ds->records->len &&
        ds->location_pass_notes == ds->annotations->len) return;
    g_ptr_array_sort(ds->locations, location_fix_cmp);
    guint window = gps_window_ms();
    ScanPosition pos;
    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        if (!r->timestamp_ms) continue;
        if (locate_scan(ds, r->timestamp_ms, window, &pos)) {
            r->has_location = TRUE;
            r->latitude = pos.latitude;
            r->longitude = pos.longitude;
            r->loc_accuracy = pos.accuracy;
            r->loc_interpolated = pos.interpolated;
            r->loc_fix_ms = pos.fix_ms;
            r->has_altitude = pos.has_altitude;
            r->altitude = pos.altitude;
        }
    }
    for (guint i = 0; i < ds->annotations->len; i++) {
        Annotation *a = g_ptr_array_index(ds->annotations, i);
        if (!a->timestamp_ms) continue;
        if (locate_scan(ds, a->timestamp_ms, window, &pos)) {
            a->has_location = TRUE;
            a->latitude = pos.latitude;
            a->longitude = pos.longitude;
            a->loc_accuracy = pos.accuracy;
        }
    }
    ds->location_pass_fixes = ds->location_staged;
    ds->location_pass_records = ds->records->len;
    ds->location_pass_notes = ds->annotations->len;
}

static void dataset_prune_locations(Dataset *ds) {
    if (!ds->locations) return;
    guint w = 0;
    for (guint i = 0; i < ds->locations->len; i++) {
        LocationFix *f = g_ptr_array_index(ds->locations, i);
        if (f->used) {
            if (w != i) g_ptr_array_index(ds->locations, w) = f;
            w++;
        } else {
            location_fix_free(f);
        }
    }
    for (guint i = w; i < ds->locations->len; i++)
        g_ptr_array_index(ds->locations, i) = NULL;
    g_ptr_array_set_size(ds->locations, w);
}

static void parse_json_rows(Dataset *ds, JsonArray *rows, const gchar *source,
                            ParseCounts *counts, guint first_annotation) {
    for (guint i = 0; i < json_array_get_length(rows); i++) {
        JsonNode *node = json_array_get_element(rows, i);
        if (!node || !JSON_NODE_HOLDS_OBJECT(node)) continue;
        JsonObject *o = json_node_get_object(node);
        if (row_is_wifi(o)) {
            dataset_add_record_unique(ds, record_from_object(o, source, i));
            counts->records++;
        } else if (row_is_annotation(o)) {
            if (dataset_add_annotation_unique(ds, annotation_from_object(o, source, i)))
                counts->annotations++;
        } else if (row_is_metadata(o)) {
            add_metadata_object(ds, o);
            counts->metadata++;
        } else if (row_is_location(o)) {
            dataset_stage_location(ds, location_from_object(o, source, i));
        }
    }
    attach_range_annotations(ds, first_annotation);
    attach_range_locations(ds);
}

static void parse_json_text(Dataset *ds, const gchar *text, gssize length,
                            const gchar *source, ParseCounts *counts) {
    JsonParser *parser = json_parser_new();
    GError *error = NULL;
    if (!json_parser_load_from_data(parser, text, length, &error)) {
        dataset_add_warning(ds, "%s: %s", source, error ? error->message : "invalid JSON");
        if (error) g_error_free(error);
        g_object_unref(parser);
        return;
    }
    JsonNode *root = json_parser_get_root(parser);
    guint first_annotation = ds->annotations->len;

    if (JSON_NODE_HOLDS_ARRAY(root)) {
        parse_json_rows(ds, json_node_get_array(root), source, counts, first_annotation);
    } else if (JSON_NODE_HOLDS_OBJECT(root)) {
        JsonObject *obj = json_node_get_object(root);
        const gchar *keys[] = { "records", "wifiRecords", "data", NULL };
        for (guint i = 0; keys[i]; i++) {
            if (obj_has(obj, keys[i]) && JSON_NODE_HOLDS_ARRAY(json_object_get_member(obj, keys[i]))) {
                parse_json_rows(ds, json_node_get_array(json_object_get_member(obj, keys[i])),
                                source, counts, first_annotation);
                break;
            }
        }
        if (obj_has(obj, "annotations") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(obj, "annotations"))) {
            parse_json_rows(ds, json_node_get_array(json_object_get_member(obj, "annotations")),
                            source, counts, first_annotation);
        }
        if (obj_has(obj, "metadata") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(obj, "metadata"))) {
            JsonArray *meta = json_node_get_array(json_object_get_member(obj, "metadata"));
            for (guint i = 0; i < json_array_get_length(meta); i++) {
                JsonNode *n = json_array_get_element(meta, i);
                if (n && JSON_NODE_HOLDS_OBJECT(n)) {
                    add_metadata_object(ds, json_node_get_object(n));
                    counts->metadata++;
                }
            }
        }
    } else {
        dataset_add_warning(ds, "%s: unsupported JSON structure", source);
    }
    g_object_unref(parser);
}

/* ------------------------------------------------------------------ */
/* CSV parsing                                                         */
/* ------------------------------------------------------------------ */

static GPtrArray *csv_parse_rows(const gchar *text, gssize length) {
    GPtrArray *rows = g_ptr_array_new_with_free_func((GDestroyNotify)g_ptr_array_unref);
    GPtrArray *row = g_ptr_array_new_with_free_func(g_free);
    GString *cell = g_string_new("");
    gboolean in_quotes = FALSE;
    if (length < 0) length = (gssize)strlen(text);

    for (gssize i = 0; i < length; i++) {
        gunichar c = text[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < length && text[i + 1] == '"') { g_string_append_c(cell, '"'); i++; }
                else in_quotes = FALSE;
            } else {
                g_string_append_c(cell, c);
            }
            continue;
        }
        if (c == '"') {
            if (cell->len == 0) in_quotes = TRUE;   /* quote opens only at field start */
            else g_string_append_c(cell, '"');      /* stray mid-field quote is literal */
            continue;
        }
        if (c == ',') { g_ptr_array_add(row, g_string_free(cell, FALSE)); cell = g_string_new(""); continue; }
        if (c == '\r') {
            if (i + 1 < length && text[i + 1] == '\n') i++;
            g_ptr_array_add(row, g_string_free(cell, FALSE)); cell = g_string_new("");
            g_ptr_array_add(rows, row);
            row = g_ptr_array_new_with_free_func(g_free);
            continue;
        }
        if (c == '\n') {
            g_ptr_array_add(row, g_string_free(cell, FALSE)); cell = g_string_new("");
            g_ptr_array_add(rows, row);
            row = g_ptr_array_new_with_free_func(g_free);
            continue;
        }
        g_string_append_c(cell, c);
    }
    if (cell->len || row->len) {
        g_ptr_array_add(row, g_string_free(cell, FALSE));
        g_ptr_array_add(rows, row);
    } else {
        g_string_free(cell, TRUE);
        g_ptr_array_unref(row);
    }
    return rows;
}

static JsonObject *csv_row_object(GPtrArray *headers, GPtrArray *values) {
    JsonObject *o = json_object_new();
    for (guint i = 0; i < headers->len; i++) {
        const gchar *key = g_ptr_array_index(headers, i);
        const gchar *value = i < values->len ? g_ptr_array_index(values, i) : "";
        if (*key) json_object_set_string_member(o, key, value);
    }
    return o;
}

static void parse_csv_text(Dataset *ds, const gchar *text, gssize length,
                           const gchar *source, ParseCounts *counts,
                           gboolean annotation_only, gboolean metadata_only) {
    GPtrArray *rows = csv_parse_rows(text, length);
    if (rows->len == 0) { g_ptr_array_unref(rows); return; }

    GPtrArray *headers = g_ptr_array_index(rows, 0);
    GHashTable *index = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < headers->len; i++) {
        gchar *h = g_strdup(g_ptr_array_index(headers, i));
        g_strstrip(h);
        g_hash_table_insert(index, h, GUINT_TO_POINTER(i + 1));
    }

    for (guint r = 1; r < rows->len; r++) {
        GPtrArray *values = g_ptr_array_index(rows, r);
        gboolean empty = TRUE;
        for (guint c = 0; c < values->len; c++)
            if (*(const gchar *)g_ptr_array_index(values, c)) { empty = FALSE; break; }
        if (empty) continue;

        if (annotation_only) {
            const gchar *time = "", *note = "";
            for (guint i = 0; i < headers->len; i++) {
                const gchar *h = g_ptr_array_index(headers, i);
                const gchar *v = i < values->len ? g_ptr_array_index(values, i) : "";
                if (g_ascii_strcasecmp(h, "time") == 0 || g_ascii_strcasecmp(h, "timestamp") == 0) time = v;
                else if (g_ascii_strcasecmp(h, "text") == 0 || g_ascii_strcasecmp(h, "annotation") == 0 ||
                         g_ascii_strcasecmp(h, "note") == 0) note = v;
            }
            if (*note) {
                Annotation *a = annotation_new();
                a->text = g_strdup(note);
                a->time_raw = g_strdup(time);
                a->timestamp_ms = parse_timestamp_ms(time);
                a->source_file = g_strdup(source);
                a->id = annotation_content_id(a->text, a->time_raw);
                if (dataset_add_annotation_unique(ds, a))
                    counts->annotations++;
            }
            continue;
        }

        JsonObject *o = csv_row_object(headers, values);
        if (metadata_only || row_is_metadata(o)) {
            add_metadata_object(ds, o);
            counts->metadata++;
            continue;
        }
        if (row_is_wifi(o)) {
            dataset_add_record_unique(ds, record_from_object(o, source, r - 1));
            counts->records++;
        } else if (row_is_annotation(o)) {
            if (dataset_add_annotation_unique(ds, annotation_from_object(o, source, r - 1)))
                counts->annotations++;
        } else if (row_is_location(o)) {
            dataset_stage_location(ds, location_from_object(o, source, r - 1));
        }
        json_object_unref(o);
    }
    g_hash_table_destroy(index);
    g_ptr_array_unref(rows);
    attach_range_annotations(ds, ds->annotations->len - counts->annotations);
    attach_range_locations(ds);
}

/* ------------------------------------------------------------------ */
/* archive import                                                      */
/* ------------------------------------------------------------------ */

static gboolean has_suffix_ci(const gchar *name, const gchar *suffix) {
    gsize n = strlen(name), m = strlen(suffix);
    return n >= m && g_ascii_strcasecmp(name + n - m, suffix) == 0;
}

static gboolean is_archive_suffix(const gchar *path);

static void import_archive_member(Dataset *ds, const gchar *data, gsize length,
                                  const gchar *member, const gchar *source,
                                  ParseCounts *counts) {
    gchar *label = g_strdup_printf("%s :: %s", source, member);
    if (has_suffix_ci(member, "Annotation.csv")) {
        parse_csv_text(ds, data, (gssize)length, label, counts, TRUE, FALSE);
    } else if (has_suffix_ci(member, "Metadata.csv")) {
        parse_csv_text(ds, data, (gssize)length, label, counts, FALSE, TRUE);
    } else if (has_suffix_ci(member, ".csv")) {
        parse_csv_text(ds, data, (gssize)length, label, counts, FALSE, FALSE);
    } else if (has_suffix_ci(member, ".json")) {
        parse_json_text(ds, data, (gssize)length, label, counts);
    } else if (is_archive_suffix(member)) {
        /* TAR bundles hold <session>.zip next to <session>.json; identical
         * observations are dropped by the record dedupe */
        GError *nested_error = NULL;
        if (!dataset_import_archive_memory(ds, data, length, label, &nested_error)) {
            dataset_add_warning(ds, "%s: %s", label,
                                nested_error ? nested_error->message : "unreadable archive");
            if (nested_error) g_error_free(nested_error);
        } else {
            counts->records++; /* nested content counted by the nested call */
        }
    }
    g_free(label);
}

gboolean dataset_import_zip_memory(Dataset *ds, const gchar *data, gsize length,
                                   const gchar *source, GError **error) {
    return dataset_import_archive_memory(ds, data, length, source, error);
}

gboolean dataset_import_archive_memory(Dataset *ds, const gchar *data, gsize length,
                                       const gchar *source, GError **error) {
    struct archive *ar = archive_read_new();
    /* Sensor Logger containers: ZIP bundles and TAR bundles (optionally gzipped) */
    archive_read_support_format_zip(ar);
    archive_read_support_format_tar(ar);
    archive_read_support_filter_all(ar);
    if (archive_read_open_memory(ar, data, length) != ARCHIVE_OK) {
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED, "archive: %s",
                    archive_error_string(ar));
        archive_read_free(ar);
        return FALSE;
    }

    ParseCounts counts = { 0, 0, 0 };
    guint annotations_before = ds->annotations->len;
    struct archive_entry *entry;
    while (archive_read_next_header(ar, &entry) == ARCHIVE_OK) {
        const gchar *member = archive_entry_pathname(entry);
        if (!member || archive_entry_filetype(entry) != AE_IFREG ||
            (!has_suffix_ci(member, ".csv") && !has_suffix_ci(member, ".json") &&
             !is_archive_suffix(member))) {
            archive_read_data_skip(ar);
            continue;
        }
        GString *bytes = g_string_new("");
        const void *block;
        size_t size;
        la_int64_t offset;
        while (archive_read_data_block(ar, &block, &size, &offset) == ARCHIVE_OK)
            g_string_append_len(bytes, (const gchar *)block, (gssize)size);
        import_archive_member(ds, bytes->str, bytes->len, member, source, &counts);
        g_string_free(bytes, TRUE);
    }
    archive_read_free(ar);

    if (counts.records == 0 && counts.annotations == 0)
        dataset_add_warning(ds, "%s: no CSV or JSON members found", source);

    /* Member order inside a bundle is not guaranteed: when Annotation.csv is
     * stored before WiFi.csv the annotations had no records to attach to.
     * One final pass makes the attachment independent of member order. */
    attach_range_annotations(ds, annotations_before);
    /* notes read earlier (folder scan) may belong to records imported just now */
    attach_range_annotations(ds, 0);
    attach_range_locations(ds);
    dataset_prune_locations(ds);

    dataset_add_source(ds, source);
    dataset_build_networks(ds);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* public import entry points                                          */
/* ------------------------------------------------------------------ */

gboolean dataset_import_text(Dataset *ds, const gchar *text, gssize length,
                             const gchar *source, GError **error) {
    ParseCounts counts = { 0, 0, 0 };
    const gchar *p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '[' || *p == '{')
        parse_json_text(ds, text, length, source, &counts);
    else
        parse_csv_text(ds, text, length, source, &counts, FALSE, FALSE);

    if (counts.records == 0 && counts.annotations == 0) {
        dataset_add_warning(ds, "%s: no Wi-Fi rows were found", source);
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                    "%s: no Wi-Fi observations or annotations found", source);
        return FALSE;
    }
    attach_range_annotations(ds, 0);
    attach_range_locations(ds);
    dataset_prune_locations(ds);
    dataset_add_source(ds, source);
    dataset_build_networks(ds);
    return TRUE;
}

static gboolean is_archive_suffix(const gchar *path) {
    return has_suffix_ci(path, ".zip") || has_suffix_ci(path, ".tar") ||
           has_suffix_ci(path, ".tar.gz") || has_suffix_ci(path, ".tgz") ||
           has_suffix_ci(path, ".tar.xz");
}

/* wifi2csv raw log: rebuilt as CSV by tools/wifi2csv.sh, then imported */
static gboolean import_raw_log(Dataset *ds, const gchar *path, GError **error) {
    gchar *exe = g_file_read_link("/proc/self/exe", NULL);
    gchar *base = g_path_get_dirname(exe ? exe : ".");
    gchar *script = g_build_filename(base, "tools", "wifi2csv.sh", NULL);
    gchar *tmp = NULL, *text = NULL, *err_out = NULL;
    gsize len = 0;
    gint status = 0, fd = g_file_open_tmp("atlas-raw-XXXXXX.csv", &tmp, error);
    gboolean ok = fd >= 0;
    if (ok) {
        g_close(fd, NULL);
        gchar *argv[] = { "/bin/bash", script, "--from-raw", (gchar *)path, tmp, NULL };
        ok = g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL,
                          NULL, &err_out, &status, error) &&
             g_spawn_check_wait_status(status, error) &&
             g_file_get_contents(tmp, &text, &len, error);
        g_unlink(tmp);
    }
    if (ok) {
        gchar *source = g_strconcat(path, ".csv", NULL);
        ok = dataset_import_text(ds, text, (gssize)len, source, error);
        g_free(source);
    }
    g_free(exe); g_free(base); g_free(script); g_free(tmp); g_free(text); g_free(err_out);
    return ok;
}

gboolean dataset_import_file(Dataset *ds, const gchar *path, GError **error) {
    if (g_str_has_suffix(path, "_raw.txt")) return import_raw_log(ds, path, error);
    gchar *content = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &content, &length, error)) return FALSE;

    if (is_archive_suffix(path)) {
        gboolean ok = dataset_import_archive_memory(ds, content, length, path, error);
        g_free(content);
        return ok;
    }
    gboolean ok = dataset_import_text(ds, content, (gssize)length, path, error);
    g_free(content);
    return ok;
}

/* ------------------------------------------------------------------ */
/* annotation-only import (Logs folder scan)                           */
/* ------------------------------------------------------------------ */

gboolean dataset_import_annotations_file(Dataset *ds, const gchar *path,
                                         guint *added, GError **error) {
    Dataset *tmp = dataset_new();
    guint n = 0;
    gboolean ok = dataset_import_file(tmp, path, error);
    if (ok) {
        guint first = ds->annotations->len;
        while (tmp->annotations->len) {
            Annotation *a = g_ptr_array_steal_index(tmp->annotations, 0);
            /* attachments computed inside tmp point at tmp's records: drop them */
            g_ptr_array_set_size(a->record_ids, 0);
            if (dataset_add_annotation_unique(ds, a)) n++;
        }
        attach_range_annotations(ds, first);
        attach_range_locations(ds);
    }
    dataset_free(tmp);
    if (added) *added = n;
    return ok;
}

guint dataset_import_annotations_dir(Dataset *ds, const gchar *dir,
                                     GHashTable *scanned, guint *files_scanned) {
    guint total = 0, files = 0;
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) { if (files_scanned) *files_scanned = 0; return 0; }
    const gchar *name;
    while ((name = g_dir_read_name(d))) {
        if (!(is_archive_suffix(name) || has_suffix_ci(name, ".json") ||
              has_suffix_ci(name, ".csv")))
            continue;
        gchar *path = g_build_filename(dir, name, NULL);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR) &&
            !(scanned && g_hash_table_contains(scanned, path))) {
            guint added = 0;
            if (dataset_import_annotations_file(ds, path, &added, NULL)) {
                total += added;
                files++;
            }
            if (scanned) g_hash_table_add(scanned, g_strdup(path));
        }
        g_free(path);
    }
    g_dir_close(d);
    if (files_scanned) *files_scanned = files;
    return total;
}

/* ------------------------------------------------------------------ */
/* network catalog                                                     */
/* ------------------------------------------------------------------ */

static NetworkEntry *network_get_or_create(Dataset *ds, WifiRecord *r) {
    gchar *key = lower_sdup(r->bssid);
    NetworkEntry *e = g_hash_table_lookup(ds->networks, key);
    if (!e) {
        e = g_new0(NetworkEntry, 1);
        e->bssid = g_strdup(key);
        e->ssid = g_strdup(r->ssid);
        e->oui = g_strdup(r->oui);
        e->vendor = g_strdup(r->vendor);
        e->first_seen = r->timestamp_ms;
        e->last_seen = r->timestamp_ms;
        e->channels = g_array_new(FALSE, FALSE, sizeof(gint));
        e->frequencies = g_array_new(FALSE, FALSE, sizeof(gint));
        e->tags = g_ptr_array_new_with_free_func(g_free);
        e->sources = g_ptr_array_new_with_free_func(g_free);
        e->extra_lines = NULL;
        e->extra = NULL;
        e->bws = g_ptr_array_new_with_free_func(g_free);
        e->phys = g_ptr_array_new_with_free_func(g_free);
        e->countries = g_ptr_array_new_with_free_func(g_free);
        e->wps_manus = g_ptr_array_new_with_free_func(g_free);
        e->wps_models = g_ptr_array_new_with_free_func(g_free);
        g_hash_table_insert(ds->networks, g_strdup(key), e);
    }
    g_free(key);
    return e;
}

static void network_upsert_record(Dataset *ds, WifiRecord *r) {
    if (!r->bssid || !*r->bssid) return;
    NetworkEntry *e = network_get_or_create(ds, r);
    e->obs_count++;
    if (r->has_location) network_entry_add_location(e, r);
    if (r->ssid && g_strcmp0(r->ssid, "<hidden SSID>") != 0) {
        g_free(e->ssid);
        e->ssid = g_strdup(r->ssid);
    }
    if (r->timestamp_ms) {
        if (!e->first_seen || r->timestamp_ms < e->first_seen) e->first_seen = r->timestamp_ms;
        if (!e->last_seen || r->timestamp_ms > e->last_seen) e->last_seen = r->timestamp_ms;
        /* first/last position: that of the earliest/latest observation, when it has one
         * (the same rule the persistent database applies) */
        if (r->timestamp_ms == e->first_seen) {
            e->has_first_loc = r->has_location; e->first_lat = r->latitude; e->first_lon = r->longitude;
        }
        if (r->timestamp_ms == e->last_seen) {
            e->has_last_loc = r->has_location; e->last_lat = r->latitude; e->last_lon = r->longitude;
        }
    }
    if (r->has_level) {
        if (!e->has_level) {
            e->has_level = TRUE;
            e->min_level = e->max_level = r->level;
            e->sum_level = r->level;
        } else {
            if (r->level < e->min_level) e->min_level = r->level;
            if (r->level > e->max_level) e->max_level = r->level;
            e->sum_level += r->level;
        }
        e->level_samples++;
    }
    if (r->has_channel && r->channel > 0) network_entry_add_int(e->channels, (gint)r->channel);
    if (r->has_frequency) network_entry_add_int(e->frequencies, (gint)r->frequency);
    for (guint i = 0; i < r->tags->len; i++)
        network_entry_add_tag(e, g_ptr_array_index(r->tags, i));
    network_entry_add_source(e, r->source_file);
    network_entry_add_extra(e, r->extra);
    network_entry_add_rich(e, r);
}

/* Folds every record that is not in the catalog yet into ds->networks.
 * Records are append-only, so after an import this only touches the rows that
 * import added; rebuilding the whole table after every file made a bulk import
 * of N files cost N full passes over the growing dataset. */
void dataset_build_networks(Dataset *ds) {
    for (guint i = ds->networks_built; i < ds->records->len; i++)
        network_upsert_record(ds, g_ptr_array_index(ds->records, i));
    ds->networks_built = ds->records->len;
    /* materialise each network's merged extra blob */
    GHashTableIter it; gpointer v;
    g_hash_table_iter_init(&it, ds->networks);
    while (g_hash_table_iter_next(&it, NULL, &v)) {
        NetworkEntry *e = v;
        g_free(e->extra);
        e->extra = NULL;
        if (e->extra_lines && e->extra_lines->len) {
            GString *s = g_string_new("");
            for (guint i = 0; i < e->extra_lines->len; i++) {
                if (i) g_string_append_c(s, '\n');
                g_string_append(s, g_ptr_array_index(e->extra_lines, i));
            }
            e->extra = g_string_free(s, FALSE);
        }
    }
}

static gint network_compare(gconstpointer a, gconstpointer b) {
    const NetworkEntry *ea = *(NetworkEntry * const *)a;
    const NetworkEntry *eb = *(NetworkEntry * const *)b;
    if (ea->obs_count != eb->obs_count) return (gint)eb->obs_count - (gint)ea->obs_count;
    return g_strcmp0(ea->ssid, eb->ssid);
}

NetworkEntry **dataset_networks_sorted(Dataset *ds, guint *count) {
    guint n = g_hash_table_size(ds->networks);
    NetworkEntry **out = g_new(NetworkEntry *, n + 1);
    GHashTableIter iter;
    gpointer key, value;
    guint i = 0;
    g_hash_table_iter_init(&iter, ds->networks);
    while (g_hash_table_iter_next(&iter, &key, &value))
        out[i++] = value;
    qsort(out, n, sizeof(NetworkEntry *), network_compare);
    if (count) *count = n;
    out[n] = NULL;
    return out;
}

void network_entries_free(NetworkEntry **entries) {
    g_free(entries);
}

/* ------------------------------------------------------------------ */
/* aggregates / stats / tags                                           */
/* ------------------------------------------------------------------ */

static void aggregate_free(gpointer p) {
    Aggregate *a = p;
    if (!a) return;
    g_free(a->key);
    g_array_free(a->channels, TRUE);
    g_free(a->vendor);
    g_free(a);
}

GPtrArray *dataset_aggregate(Dataset *ds, gboolean by_bssid) {
    GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, aggregate_free);
    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        const gchar *key = by_bssid ? r->bssid : r->ssid;
        Aggregate *a = g_hash_table_lookup(map, key);
        if (!a) {
            a = g_new0(Aggregate, 1);
            a->key = g_strdup(key);
            a->channels = g_array_new(FALSE, FALSE, sizeof(gint));
            if (by_bssid) a->vendor = g_strdup(r->vendor);
            g_hash_table_insert(map, a->key, a);
        }
        a->count++;
        if (r->has_level && (!a->has_strongest || r->level > a->strongest)) {
            a->has_strongest = TRUE;
            a->strongest = r->level;
        }
        if (r->has_channel && r->channel > 0) {
            gboolean found = FALSE;
            for (guint c = 0; c < a->channels->len; c++)
                if (g_array_index(a->channels, gint, c) == (gint)r->channel) { found = TRUE; break; }
            if (!found) g_array_append_val(a->channels, (gint){ (gint)r->channel });
        }
        if (!by_bssid) a->vendor = NULL;
    }
    GPtrArray *out = g_ptr_array_new_with_free_func(aggregate_free);
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, map);
    while (g_hash_table_iter_next(&iter, &key, &value))
        g_ptr_array_add(out, value);
    g_hash_table_steal_all(map);
    g_hash_table_destroy(map);

    /* sort count desc, then key */
    for (guint i = 0; i + 1 < out->len; i++) {
        for (guint j = i + 1; j < out->len; j++) {
            Aggregate *a = g_ptr_array_index(out, i);
            Aggregate *b = g_ptr_array_index(out, j);
            if (b->count > a->count || (b->count == a->count && g_strcmp0(b->key, a->key) < 0)) {
                g_ptr_array_index(out, i) = b;
                g_ptr_array_index(out, j) = a;
            }
        }
    }
    for (guint i = 0; i < out->len; i++) {
        Aggregate *a = g_ptr_array_index(out, i);
        a->distinct_channels = a->channels->len;
    }
    return out;
}

DatasetStats dataset_stats(Dataset *ds) {
    DatasetStats s = { 0 };
    s.observations = ds->records->len;
    s.annotations = ds->annotations->len;
    s.sources = ds->sources->len;

    GHashTable *ssids = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    GHashTable *bssids = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    GHashTable *channels = g_hash_table_new(NULL, NULL);
    GHashTable *vendors = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);

    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        g_hash_table_add(ssids, r->ssid);
        g_hash_table_add(bssids, r->bssid);
        if (r->has_channel && r->channel > 0)
            g_hash_table_add(channels, GINT_TO_POINTER((gint)r->channel));
        if (r->annotation_ids->len > 0) s.annotated++;
        if (g_strcmp0(r->vendor, "Unknown OUI") != 0)
            g_hash_table_add(vendors, r->vendor);
    }
    s.ssids = g_hash_table_size(ssids);
    s.bssids = g_hash_table_size(bssids);
    s.channels = g_hash_table_size(channels);
    s.vendors = g_hash_table_size(vendors);
    g_hash_table_destroy(ssids);
    g_hash_table_destroy(bssids);
    g_hash_table_destroy(channels);
    g_hash_table_destroy(vendors);
    return s;
}

static gint tag_count_compare(gconstpointer a, gconstpointer b) {
    const TagCount *ta = *(TagCount * const *)a;
    const TagCount *tb = *(TagCount * const *)b;
    if (ta->count != tb->count) return (gint)tb->count - (gint)ta->count;
    return g_strcmp0(ta->tag, tb->tag);
}

GPtrArray *dataset_tag_counts(Dataset *ds) {
    GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        for (guint t = 0; t < r->tags->len; t++) {
            const gchar *tag = g_ptr_array_index(r->tags, t);
            guint *count = g_hash_table_lookup(map, tag);
            if (!count) {
                count = g_new(guint, 1);
                *count = 0;
                g_hash_table_insert(map, g_strdup(tag), count);
            }
            (*count)++;
        }
    }
    GPtrArray *out = g_ptr_array_new_with_free_func(tag_count_free);
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, map);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        TagCount *tc = g_new0(TagCount, 1);
        tc->tag = g_strdup((const gchar *)key);
        tc->count = *(guint *)value;
        tc->pct = ds->records->len ? (gdouble)tc->count * 100.0 / (gdouble)ds->records->len : 0;
        g_ptr_array_add(out, tc);
    }
    g_hash_table_destroy(map);
    qsort(out->pdata, out->len, sizeof(gpointer), tag_count_compare);
    return out;
}

void tag_count_free(gpointer p) {
    TagCount *tc = p;
    if (!tc) return;
    g_free(tc->tag);
    g_free(tc);
}

gchar *security_combo_text(GPtrArray *tags) {
    GString *out = g_string_new("");
    if (tags) {
        for (guint i = 0; i < tags->len; i++) {
            if (out->len) g_string_append(out, " + ");
            g_string_append(out, g_ptr_array_index(tags, i));
        }
    }
    if (!out->len) g_string_append(out, "—");
    return g_string_free(out, FALSE);
}

GPtrArray *dataset_tag_counts_networks(Dataset *ds) {
    GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    guint total = g_hash_table_size(ds->networks);
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, ds->networks);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        NetworkEntry *e = value;
        for (guint t = 0; t < e->tags->len; t++) {
            const gchar *tag = g_ptr_array_index(e->tags, t);
            guint *count = g_hash_table_lookup(map, tag);
            if (!count) {
                count = g_new(guint, 1);
                *count = 0;
                g_hash_table_insert(map, g_strdup(tag), count);
            }
            (*count)++;
        }
    }
    GPtrArray *out = g_ptr_array_new_with_free_func(tag_count_free);
    g_hash_table_iter_init(&iter, map);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        TagCount *tc = g_new0(TagCount, 1);
        tc->tag = g_strdup((const gchar *)key);
        tc->count = *(guint *)value;
        tc->pct = total ? (gdouble)tc->count * 100.0 / (gdouble)total : 0;
        g_ptr_array_add(out, tc);
    }
    g_hash_table_destroy(map);
    qsort(out->pdata, out->len, sizeof(gpointer), tag_count_compare);
    return out;
}

GPtrArray *dataset_combo_counts(Dataset *ds) {
    GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    guint total = g_hash_table_size(ds->networks);
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, ds->networks);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        NetworkEntry *e = value;
        gchar *combo = security_combo_text(e->tags);
        guint *count = g_hash_table_lookup(map, combo);
        if (!count) {
            count = g_new(guint, 1);
            *count = 0;
            g_hash_table_insert(map, combo, count);
        } else {
            g_free(combo);
        }
        (*count)++;
    }
    GPtrArray *out = g_ptr_array_new_with_free_func(tag_count_free);
    g_hash_table_iter_init(&iter, map);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        TagCount *tc = g_new0(TagCount, 1);
        tc->tag = g_strdup((const gchar *)key);
        tc->count = *(guint *)value;
        tc->pct = total ? (gdouble)tc->count * 100.0 / (gdouble)total : 0;
        g_ptr_array_add(out, tc);
    }
    g_hash_table_destroy(map);
    qsort(out->pdata, out->len, sizeof(gpointer), tag_count_compare);
    return out;
}

/* ------------------------------------------------------------------ */
/* sorting                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    gint key;
    gboolean ascending;
} SortContext;

static gint record_compare(gconstpointer pa, gconstpointer pb, gpointer user_data) {
    SortContext *ctx = user_data;
    WifiRecord *a = *(WifiRecord * const *)pa;
    WifiRecord *b = *(WifiRecord * const *)pb;
    gint result = 0;

    switch (ctx->key) {
    case SORT_SSID:
        result = g_utf8_collate(a->ssid ? a->ssid : "", b->ssid ? b->ssid : "");
        break;
    case SORT_BSSID:
        result = g_ascii_strcasecmp(a->bssid ? a->bssid : "", b->bssid ? b->bssid : "");
        break;
    case SORT_TAGS: {
        GString *ta = g_string_new("");
        GString *tb = g_string_new("");
        for (guint i = 0; i < a->tags->len; i++) {
            if (i) g_string_append_c(ta, ',');
            g_string_append(ta, g_ptr_array_index(a->tags, i));
        }
        for (guint i = 0; i < b->tags->len; i++) {
            if (i) g_string_append_c(tb, ',');
            g_string_append(tb, g_ptr_array_index(b->tags, i));
        }
        result = g_strcmp0(ta->str, tb->str);
        g_string_free(ta, TRUE);
        g_string_free(tb, TRUE);
        break;
    }
    case SORT_CHANNEL: {
        gdouble ca = a->has_channel ? a->channel : -1;
        gdouble cb = b->has_channel ? b->channel : -1;
        result = (ca < cb) ? -1 : (ca > cb) ? 1 : 0;
        break;
    }
    case SORT_FREQUENCY: {
        gdouble fa = a->has_frequency ? a->frequency : -1;
        gdouble fb = b->has_frequency ? b->frequency : -1;
        result = (fa < fb) ? -1 : (fa > fb) ? 1 : 0;
        break;
    }
    case SORT_LEVEL: {
        gdouble la = a->has_level ? a->level : 1000;
        gdouble lb = b->has_level ? b->level : 1000;
        result = (la < lb) ? -1 : (la > lb) ? 1 : 0;
        break;
    }
    case SORT_TIMESTAMP:
        result = (a->timestamp_ms < b->timestamp_ms) ? -1 :
                 (a->timestamp_ms > b->timestamp_ms) ? 1 : 0;
        break;
    case SORT_VENDOR:
        result = g_utf8_collate(a->vendor ? a->vendor : "", b->vendor ? b->vendor : "");
        break;
    default:
        result = 0;
    }
    if (!ctx->ascending) result = -result;
    return result;
}

void dataset_sort_records(GPtrArray *records, gint sort_key, gboolean ascending) {
    if (!records || records->len < 2) return;
    SortContext ctx = { sort_key, ascending };
    g_qsort_with_data(records->pdata, records->len, sizeof(gpointer), record_compare, &ctx);
}

/* ------------------------------------------------------------------ */
/* comparison                                                          */
/* ------------------------------------------------------------------ */

static gint compare_records_by_time(gconstpointer a, gconstpointer b, gpointer user_data) {
    (void)user_data;
    const WifiRecord *ra = *(WifiRecord * const *)a;
    const WifiRecord *rb = *(WifiRecord * const *)b;
    if (ra->timestamp_ms < rb->timestamp_ms) return -1;
    if (ra->timestamp_ms > rb->timestamp_ms) return 1;
    return 0;
}

static void strong_match_free(gpointer p) {
    StrongMatch *m = p;
    if (!m) return;
    g_free(m->bssid);
    g_free(m);
}

static void annotation_overlap_free(gpointer p) {
    AnnotationOverlap *o = p;
    if (!o) return;
    g_free(o->text_a);
    g_free(o->text_b);
    g_free(o);
}

CompareResult *compare_captures(Dataset *ds, const gchar *file_a, const gchar *file_b,
                                guint window_seconds) {
    CompareResult *result = g_new0(CompareResult, 1);
    result->file_a = g_strdup(file_a);
    result->file_b = g_strdup(file_b);
    result->window_seconds = window_seconds;
    result->common_bssids = g_ptr_array_new_with_free_func(g_free);
    result->strong_matches = g_ptr_array_new_with_free_func(strong_match_free);
    result->rare_matches = g_ptr_array_new_with_free_func(g_free);
    result->annotation_overlap = g_ptr_array_new_with_free_func(annotation_overlap_free);

    GPtrArray *a = g_ptr_array_new();
    GPtrArray *b = g_ptr_array_new();
    GPtrArray *ann_a = g_ptr_array_new();
    GPtrArray *ann_b = g_ptr_array_new();
    for (guint i = 0; i < ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(ds->records, i);
        if (g_strcmp0(r->source_file, file_a) == 0 && r->timestamp_ms)
            g_ptr_array_add(a, r);
        else if (g_strcmp0(r->source_file, file_b) == 0 && r->timestamp_ms)
            g_ptr_array_add(b, r);
    }
    for (guint i = 0; i < ds->annotations->len; i++) {
        Annotation *ann = g_ptr_array_index(ds->annotations, i);
        if (g_strcmp0(ann->source_file, file_a) == 0) g_ptr_array_add(ann_a, ann);
        else if (g_strcmp0(ann->source_file, file_b) == 0) g_ptr_array_add(ann_b, ann);
    }

    if (!a->len || !b->len) {
        result->jaccard = 0;
        result->verdict = "none";
        result->summary = g_strdup("One or both captures have no timed Wi-Fi rows.");
        g_ptr_array_free(a, TRUE); g_ptr_array_free(b, TRUE);
        g_ptr_array_free(ann_a, TRUE); g_ptr_array_free(ann_b, TRUE);
        return result;
    }

    g_qsort_with_data(a->pdata, a->len, sizeof(gpointer), compare_records_by_time, NULL);
    g_qsort_with_data(b->pdata, b->len, sizeof(gpointer), compare_records_by_time, NULL);

    GHashTable *set_a = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    GHashTable *set_b = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    GHashTable *union_set = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    GHashTable *count_a = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
    GHashTable *count_b = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
    for (guint i = 0; i < a->len; i++) {
        WifiRecord *r = g_ptr_array_index(a, i);
        g_hash_table_add(set_a, r->bssid);
        g_hash_table_add(union_set, r->bssid);
        guint *c = g_hash_table_lookup(count_a, r->bssid);
        if (!c) { c = g_new(guint, 1); *c = 0; g_hash_table_insert(count_a, r->bssid, c); }
        (*c)++;
    }
    for (guint i = 0; i < b->len; i++) {
        WifiRecord *r = g_ptr_array_index(b, i);
        g_hash_table_add(set_b, r->bssid);
        g_hash_table_add(union_set, r->bssid);
        guint *c = g_hash_table_lookup(count_b, r->bssid);
        if (!c) { c = g_new(guint, 1); *c = 0; g_hash_table_insert(count_b, r->bssid, c); }
        (*c)++;
    }

    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, set_a);
    while (g_hash_table_iter_next(&iter, &key, &value))
        if (g_hash_table_contains(set_b, key))
            g_ptr_array_add(result->common_bssids, g_strdup((const gchar *)key));

    guint union_size = g_hash_table_size(union_set);
    result->jaccard = union_size ? (gdouble)result->common_bssids->len / (gdouble)union_size : 0;

    GHashTable *strong_by_bssid = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    guint64 window_ms = (guint64)window_seconds * 1000;
    for (guint i = 0; i < a->len; i++) {
        WifiRecord *ra = g_ptr_array_index(a, i);
        if (!ra->has_level || ra->level > -65) continue;
        for (guint j = 0; j < b->len; j++) {
            WifiRecord *rb = g_ptr_array_index(b, j);
            if (g_strcmp0(rb->bssid, ra->bssid) != 0 || !rb->has_level || rb->level > -65) continue;
            guint64 delta = (guint64)llabs(ra->timestamp_ms - rb->timestamp_ms);
            if (delta <= window_ms) {
                StrongMatch *m = g_new0(StrongMatch, 1);
                m->bssid = g_strdup(ra->bssid);
                m->level_a = ra->level;
                m->level_b = rb->level;
                StrongMatch *prev = g_hash_table_lookup(strong_by_bssid, m->bssid);
                if (!prev || m->level_a + m->level_b > prev->level_a + prev->level_b) {
                    g_free(m->bssid);
                    m->bssid = g_strdup(ra->bssid);
                    g_hash_table_insert(strong_by_bssid, g_strdup(ra->bssid), m);
                } else {
                    g_free(m->bssid);
                    g_free(m);
                }
                break;
            }
        }
    }
    g_hash_table_iter_init(&iter, strong_by_bssid);
    while (g_hash_table_iter_next(&iter, &key, &value))
        g_ptr_array_add(result->strong_matches, value);
    g_hash_table_steal_all(strong_by_bssid);
    g_hash_table_destroy(strong_by_bssid);

    for (guint i = 0; i < result->common_bssids->len; i++) {
        const gchar *bssid = g_ptr_array_index(result->common_bssids, i);
        guint *ca = g_hash_table_lookup(count_a, bssid);
        guint *cb = g_hash_table_lookup(count_b, bssid);
        if (ca && cb && *ca <= 3 && *cb <= 3)
            g_ptr_array_add(result->rare_matches, g_strdup(bssid));
    }

    for (guint i = 0; i < ann_a->len; i++) {
        Annotation *aa = g_ptr_array_index(ann_a, i);
        if (!aa->timestamp_ms) continue;
        for (guint j = 0; j < ann_b->len; j++) {
            Annotation *ab = g_ptr_array_index(ann_b, j);
            if (!ab->timestamp_ms) continue;
            gint64 delta = llabs(aa->timestamp_ms - ab->timestamp_ms) / 1000;
            if (delta <= (gint64)window_seconds * 2) {
                AnnotationOverlap *ov = g_new0(AnnotationOverlap, 1);
                ov->text_a = g_strdup(aa->text);
                ov->text_b = g_strdup(ab->text);
                ov->delta_seconds = delta;
                g_ptr_array_add(result->annotation_overlap, ov);
            }
        }
    }

    if (result->jaccard >= 0.25 && result->strong_matches->len >= 5)
        result->verdict = "strong";
    else if (result->jaccard >= 0.12 && (result->strong_matches->len >= 2 || result->rare_matches->len >= 3))
        result->verdict = "possible";
    else if (result->common_bssids->len >= 8)
        result->verdict = "weak";
    else
        result->verdict = "none";

    if (g_strcmp0(result->verdict, "strong") == 0)
        result->summary = g_strdup_printf("Strong co-location evidence: %u shared BSSIDs (Jaccard %.2f), %u strong-signal matches, %u rare APs.",
                                          result->common_bssids->len, result->jaccard,
                                          result->strong_matches->len, result->rare_matches->len);
    else if (g_strcmp0(result->verdict, "possible") == 0)
        result->summary = g_strdup_printf("Possible same-route overlap: %u shared BSSIDs, %u strong matches, %u rare APs.",
                                          result->common_bssids->len, result->strong_matches->len, result->rare_matches->len);
    else if (g_strcmp0(result->verdict, "weak") == 0)
        result->summary = g_strdup_printf("Weak overlap only (%u shared BSSIDs). Not enough for confident same-route claim.",
                                          result->common_bssids->len);
    else
        result->summary = g_strdup("No meaningful co-location signal between the two captures.");

    g_hash_table_destroy(set_a);
    g_hash_table_destroy(set_b);
    g_hash_table_destroy(union_set);
    g_hash_table_destroy(count_a);
    g_hash_table_destroy(count_b);
    g_ptr_array_free(a, TRUE);
    g_ptr_array_free(b, TRUE);
    g_ptr_array_free(ann_a, TRUE);
    g_ptr_array_free(ann_b, TRUE);
    return result;
}

void compare_result_free(CompareResult *result) {
    if (!result) return;
    g_free(result->file_a);
    g_free(result->file_b);
    g_ptr_array_free(result->common_bssids, TRUE);
    g_ptr_array_free(result->strong_matches, TRUE);
    g_ptr_array_free(result->rare_matches, TRUE);
    g_ptr_array_free(result->annotation_overlap, TRUE);
    g_free(result->summary);
    g_free(result);
}

/* ------------------------------------------------------------------ */
/* export                                                              */
/* ------------------------------------------------------------------ */

static void builder_add_record(JsonBuilder *b, Dataset *ds, WifiRecord *r) {
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "sensor");
    json_builder_add_string_value(b, "WiFi");
    json_builder_set_member_name(b, "time");
    json_builder_add_string_value(b, r->time_raw);
    json_builder_set_member_name(b, "level");
    if (r->has_level) json_builder_add_double_value(b, r->level);
    else json_builder_add_string_value(b, "");
    json_builder_set_member_name(b, "frequency");
    if (r->has_frequency) json_builder_add_double_value(b, r->frequency);
    else json_builder_add_string_value(b, "");
    json_builder_set_member_name(b, "channel");
    if (r->has_channel) json_builder_add_double_value(b, r->channel);
    else json_builder_add_string_value(b, "");
    json_builder_set_member_name(b, "band");
    json_builder_add_string_value(b, r->band);
    json_builder_set_member_name(b, "capabilities");
    json_builder_add_string_value(b, r->capabilities);
    json_builder_set_member_name(b, "securityTags");
    GString *tags = g_string_new("");
    for (guint i = 0; i < r->tags->len; i++) {
        if (i) g_string_append_c(tags, '|');
        g_string_append(tags, g_ptr_array_index(r->tags, i));
    }
    json_builder_add_string_value(b, tags->str);
    g_string_free(tags, TRUE);
    json_builder_set_member_name(b, "BSSID");
    json_builder_add_string_value(b, r->bssid);
    json_builder_set_member_name(b, "SSID");
    json_builder_add_string_value(b, r->ssid);
    json_builder_set_member_name(b, "oui");
    json_builder_add_string_value(b, r->oui);
    json_builder_set_member_name(b, "vendor");
    json_builder_add_string_value(b, r->vendor);
    json_builder_set_member_name(b, "annotationIds");
    GString *ids = g_string_new("");
    for (guint i = 0; i < r->annotation_ids->len; i++) {
        if (i) g_string_append_c(ids, '|');
        g_string_append(ids, g_ptr_array_index(r->annotation_ids, i));
    }
    json_builder_add_string_value(b, ids->str);
    g_string_free(ids, TRUE);
    json_builder_set_member_name(b, "annotationText");
    gchar *ann_text = record_annotation_text(ds, r);
    json_builder_add_string_value(b, ann_text);
    g_free(ann_text);
    json_builder_set_member_name(b, "sourceFile");
    json_builder_add_string_value(b, r->source_file);
    json_builder_end_object(b);
}

static void builder_add_annotation(JsonBuilder *b, Annotation *a) {
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_string_value(b, a->id);
    json_builder_set_member_name(b, "text");
    json_builder_add_string_value(b, a->text);
    json_builder_set_member_name(b, "timeRaw");
    json_builder_add_string_value(b, a->time_raw);
    json_builder_set_member_name(b, "timestamp");
    if (a->timestamp_ms) json_builder_add_int_value(b, a->timestamp_ms);
    else json_builder_add_string_value(b, "");
    json_builder_set_member_name(b, "sourceFile");
    json_builder_add_string_value(b, a->source_file);
    json_builder_set_member_name(b, "recordIds");
    json_builder_begin_array(b);
    for (guint i = 0; i < a->record_ids->len; i++)
        json_builder_add_string_value(b, g_ptr_array_index(a->record_ids, i));
    json_builder_end_array(b);
    json_builder_end_object(b);
}

gchar *dataset_export_json(Dataset *ds, GPtrArray *filtered_records) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "format");
    json_builder_add_string_value(b, WIFI_ATLAS_FORMAT);

    GDateTime *now = g_date_time_new_now_local();
    gchar *exported = g_date_time_format(now, "%Y-%m-%dT%H:%M:%S%z");
    g_date_time_unref(now);
    json_builder_set_member_name(b, "exportedAt");
    json_builder_add_string_value(b, exported);
    g_free(exported);

    json_builder_set_member_name(b, "metadata");
    json_builder_begin_array(b);
    for (guint i = 0; i < ds->metadata->len; i++) {
        JsonNode *n = g_ptr_array_index(ds->metadata, i);
        if (n) json_builder_add_value(b, json_node_copy(n));
    }
    json_builder_end_array(b);

    json_builder_set_member_name(b, "records");
    json_builder_begin_array(b);
    for (guint i = 0; i < filtered_records->len; i++)
        builder_add_record(b, ds, g_ptr_array_index(filtered_records, i));
    json_builder_end_array(b);

    json_builder_set_member_name(b, "annotations");
    json_builder_begin_array(b);
    for (guint i = 0; i < ds->annotations->len; i++)
        builder_add_annotation(b, g_ptr_array_index(ds->annotations, i));
    json_builder_end_array(b);
    json_builder_end_object(b);

    JsonGenerator *gen = json_generator_new();
    JsonNode *root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    json_generator_set_pretty(gen, TRUE);
    gchar *text = json_generator_to_data(gen, NULL);
    json_node_free(root);
    g_object_unref(gen);
    g_object_unref(b);
    return text;
}

static gchar *csv_escape(const gchar *value) {
    const gchar *v = value ? value : "";
    if (!strchr(v, ',') && !strchr(v, '"') && !strchr(v, '\n'))
        return g_strdup(v);
    GString *out = g_string_new("\"");
    for (const gchar *p = v; *p; p++) {
        if (*p == '"') g_string_append(out, "\"\"");
        else g_string_append_c(out, *p);
    }
    g_string_append_c(out, '"');
    return g_string_free(out, FALSE);
}

gchar *dataset_export_csv(Dataset *ds, GPtrArray *filtered_records) {
    GString *out = g_string_new("");
    g_string_append(out, "sensor,time,seconds_elapsed,level,frequency,channel,band,capabilities,securityTags,BSSID,SSID,oui,vendor,annotationIds,annotationText,sourceFile\n");
    for (guint i = 0; i < filtered_records->len; i++) {
        WifiRecord *r = g_ptr_array_index(filtered_records, i);
        GString *tags = g_string_new("");
        for (guint t = 0; t < r->tags->len; t++) {
            if (t) g_string_append_c(tags, '|');
            g_string_append(tags, g_ptr_array_index(r->tags, t));
        }
        GString *ids = g_string_new("");
        for (guint t = 0; t < r->annotation_ids->len; t++) {
            if (t) g_string_append_c(ids, '|');
            g_string_append(ids, g_ptr_array_index(r->annotation_ids, t));
        }
        gchar *ann_text = record_annotation_text(ds, r);
        gchar *level = r->has_level ? g_strdup_printf("%g", r->level) : g_strdup("");
        gchar *freq = r->has_frequency ? g_strdup_printf("%g", r->frequency) : g_strdup("");
        gchar *chan = r->has_channel ? g_strdup_printf("%g", r->channel) : g_strdup("");
        gchar *caps = csv_escape(r->capabilities);
        gchar *ssid = csv_escape(r->ssid);
        gchar *ann = csv_escape(ann_text);
        g_string_append_printf(out, "WiFi,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n",
                               r->time_raw ? r->time_raw : "", "",
                               level, freq, chan, r->band, caps,
                               tags->str, r->bssid, ssid, r->oui, r->vendor,
                               ids->str, ann, r->source_file ? r->source_file : "");
        g_free(level); g_free(freq); g_free(chan);
        g_free(caps); g_free(ssid); g_free(ann); g_free(ann_text);
        g_string_free(tags, TRUE);
        g_string_free(ids, TRUE);
    }
    for (guint i = 0; i < ds->annotations->len; i++) {
        Annotation *a = g_ptr_array_index(ds->annotations, i);
        if (a->record_ids->len > 0) continue;
        gchar *text = csv_escape(a->text);
        gchar *source = csv_escape(a->source_file);
        g_string_append(out, "Annotation");
        for (guint k = 0; k < 12; k++) g_string_append_c(out, ',');
        g_string_append_printf(out, "%s,%s,%s\n", a->id, text, source);
        g_free(text);
        g_free(source);
    }
    return g_string_free(out, FALSE);
}

gboolean dataset_write_export(Dataset *ds, GPtrArray *filtered_records,
                              const gchar *path, gboolean csv, GError **error) {
    gchar *text = csv ? dataset_export_csv(ds, filtered_records)
                      : dataset_export_json(ds, filtered_records);
    gboolean ok = g_file_set_contents(path, text, -1, error);
    g_free(text);
    return ok;
}

/* ------------------------------------------------------------------ */
/* sample                                                              */
/* ------------------------------------------------------------------ */

const gchar *dataset_sample_json(void) {
    return "["
        "{\"sensor\":\"Metadata\",\"version\":\"3\",\"device name\":\"2201116SG\",\"recording epoch time\":\"1797058395678\",\"recording time\":\"2026-12-12_06-53-15\",\"recording timezone\":\"Asia/Novosibirsk\",\"platform\":\"android\",\"appVersion\":\"1.71\",\"device id\":\"53c2c924-cb1e-4caf-aab9-082ae1b85012\",\"sensors\":\"WiFi|Annotation\",\"sampleRateMs\":\"40000|\",\"standardisation\":\"false\",\"platform version\":\"33\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-69\",\"frequency\":\"2422\",\"capabilities\":\"[WPA2-PSK-TKIP+CCMP][RSN-PSK-TKIP+CCMP][ESS][WPS]\",\"BSSID\":\"cc:32:e5:2b:6c:1f\",\"SSID\":\"TP-Link_6C1F\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-82\",\"frequency\":\"5300\",\"capabilities\":\"[WPA-PSK-TKIP+CCMP][WPA2-PSK-TKIP+CCMP][RSN-PSK-TKIP+CCMP][ESS][WPS]\",\"BSSID\":\"54:c2:50:77:30:6a\",\"SSID\":\"RT-5GPON-3068\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-33\",\"frequency\":\"2437\",\"capabilities\":\"[WPA2-PSK-CCMP][RSN-PSK+SAE-CCMP][ESS][WPS]\",\"BSSID\":\"44:df:65:dc:55:52\",\"SSID\":\"Xiaomi_004C\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-76\",\"frequency\":\"2412\",\"capabilities\":\"[WPA2-PSK-CCMP][RSN-PSK-CCMP][ESS]\",\"BSSID\":\"74:9d:79:bd:6f:e2\",\"SSID\":\"RT-GPON-6FE2\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-88\",\"frequency\":\"5180\",\"capabilities\":\"[WPA2-PSK-TKIP+CCMP][RSN-PSK-TKIP+CCMP][ESS]\",\"BSSID\":\"cc:32:e5:bb:59:e1\",\"SSID\":\"TP-Link_59DF_5G\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-58\",\"frequency\":\"2462\",\"capabilities\":\"[WPA2-PSK-CCMP][RSN-PSK+SAE-CCMP][ESS][MFPC]\",\"BSSID\":\"44:df:65:dc:55:51\",\"SSID\":\"Xiaomi_004C\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-64\",\"frequency\":\"2462\",\"capabilities\":\"[WPA3-SAE-CCMP][RSN-SAE-CCMP][ESS][MFPC]\",\"BSSID\":\"a4:2b:8c:3a:11:09\",\"SSID\":\"Lab-6E\"},"
        "{\"sensor\":\"WiFi\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"level\":\"-91\",\"frequency\":\"5745\",\"capabilities\":\"[ESS]\",\"BSSID\":\"18:3a:2d:91:20:44\",\"SSID\":\"guest-open\"},"
        "{\"sensor\":\"Annotation\",\"time\":\"1797058395678000000\",\"seconds_elapsed\":\"0.000\",\"annotation\":\"North entrance — strong cluster\"}"
    "]";
}
