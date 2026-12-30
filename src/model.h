/*
 * Wi-Fi Report Atlas — native GTK3 analyzer for Sensor Logger captures.
 * Data model, normalization, parsing, aggregation, comparison and export.
 */
#ifndef WIFI_ATLAS_MODEL_H
#define WIFI_ATLAS_MODEL_H

#include <glib.h>
#include <json-glib/json-glib.h>

#define WIFI_ATLAS_FORMAT "wifi-report-atlas/v1"

typedef struct {
    gint64 timestamp_ms;
    gchar *time_raw;
    gdouble latitude, longitude;
    gboolean has_altitude;
    gdouble altitude;
    gdouble h_accuracy;       /* metres, 0 = unknown */
    gdouble speed, bearing;
    gchar *source_file;
    gboolean used;            /* attached to a scan or note */
} LocationFix;

typedef struct {
    gchar *id;
    gchar *ssid;
    gchar *bssid;
    gchar *oui;
    gchar *vendor;
    gchar *capabilities;
    GPtrArray *tags;          /* gchar* */
    gboolean has_frequency;
    gdouble frequency;        /* MHz */
    gboolean has_channel;
    gdouble channel;
    gchar *band;
    gboolean has_level;
    gdouble level;            /* dBm */
    gchar *time_raw;
    gint64 timestamp_ms;      /* 0 when unknown */
    gchar *source_file;
    guint row_index;
    GPtrArray *annotation_ids; /* gchar* */
    gboolean has_location;
    gdouble latitude, longitude;
    gdouble loc_accuracy;     /* metres, 0 = unknown */
    gboolean loc_interpolated; /* position interpolated between the two bracketing GPS fixes */
    gint64 loc_fix_ms;        /* epoch ms of the GPS fix used; 0 when interpolated or unknown */
    gboolean has_altitude;
    gdouble altitude;         /* metres */
    gchar *extra;             /* other columns: "key: value" lines + set flags */
    /* rich-capture columns, parsed into real fields ("has" = column present) */
    gboolean has_bw_mhz; gdouble bw_mhz;
    gchar *phy;              /* "" when absent */
    gchar *country;          /* "" when absent */
    gchar *wps_manufacturer; /* "" when absent */
    gchar *wps_model;        /* "" when absent */
    gboolean has_stations; gint stations;
    gboolean has_chan_util; gdouble chan_util_pct;
    gboolean has_link_signal_dbm; gdouble link_signal_dbm;
    gboolean has_sta_signal_dbm; gdouble sta_signal_dbm;
    gboolean has_sta_signal_avg_dbm; gdouble sta_signal_avg_dbm;
    gboolean has_sta_beacon_avg_dbm; gdouble sta_beacon_avg_dbm;
    gboolean has_sta_chain0_dbm; gdouble sta_chain0_dbm;
    gboolean has_sta_chain1_dbm; gdouble sta_chain1_dbm;
    gboolean has_seconds_elapsed; gdouble seconds_elapsed;
} WifiRecord;

typedef struct {
    gchar *id;
    gchar *text;
    gchar *time_raw;
    gint64 timestamp_ms;
    gchar *source_file;
    GPtrArray *record_ids;    /* gchar* */
    gboolean explicit_records; /* rows were chosen by id (export / manual note): never re-attach by time */
    gboolean has_location;
    gdouble latitude, longitude;
    gdouble loc_accuracy;     /* metres, 0 = unknown */
} Annotation;

typedef struct {
    gchar *bssid;
    gchar *ssid;
    gchar *oui;
    gchar *vendor;
    gint64 first_seen;
    gint64 last_seen;
    guint obs_count;
    guint level_samples;      /* observations that carried a signal level */
    gboolean has_level;
    gdouble min_level;
    gdouble max_level;
    gdouble sum_level;
    GArray *channels;         /* gint */
    GArray *frequencies;      /* gint */
    GPtrArray *tags;          /* gchar* */
    GPtrArray *sources;       /* gchar* */
    GPtrArray *extra_lines;   /* unique "key: value" lines merged from records */
    gchar *extra;             /* joined extra_lines, ready for DB */
    /* per-BSSID aggregates of rich-capture columns (only stable keys merge) */
    GPtrArray *bws, *phys, *countries, *wps_manus, *wps_models;
    gboolean has_bw; gdouble bw_mhz;
    gboolean has_stations; gint stations;
    gboolean has_chan_util; gdouble chan_util_pct;
    gint64 stations_total, chan_util_samples; /* running sums while merging */
    gboolean has_first_loc;
    gdouble first_lat, first_lon;
    gboolean has_last_loc;
    gdouble last_lat, last_lon;
    GHashTable *gps_points;   /* set of "lat,lon" keys of located observations */
    guint gps_count;          /* distinct GPS points this network was observed at */
} NetworkEntry;

typedef struct {
    GPtrArray *records;       /* WifiRecord* */
    GPtrArray *annotations;   /* Annotation* */
    GPtrArray *metadata;      /* JsonNode* */
    GHashTable *networks;     /* bssid -> NetworkEntry* */
    guint networks_built;     /* records [0..networks_built) are folded into networks */
    GPtrArray *sources;       /* gchar* */
    GPtrArray *warnings;      /* gchar* */
    guint manual_annotation_counter;
    GHashTable *record_keys;   /* import-time dedupe set: time|bssid|freq|level|ssid */
    guint duplicate_records;   /* identical observations skipped (e.g. JSON + ZIP of one session) */
    GPtrArray *locations;     /* LocationFix* — staged at import, pruned to used fixes */
    guint location_staged;     /* fixes ever staged (monotonic) */
    guint location_pass_fixes;  /* snapshot of location_staged at the last attach pass */
    guint location_pass_records;/* ds->records->len at the last attach pass */
    guint location_pass_notes;  /* ds->annotations->len at the last attach pass */
} Dataset;

typedef struct {
    guint records;
    guint annotations;
    guint metadata;
} ParseCounts;

typedef struct {
    gchar *file_a;
    gchar *file_b;
    guint window_seconds;
    GPtrArray *common_bssids;    /* gchar* */
    gdouble jaccard;
    GPtrArray *strong_matches;   /* StrongMatch* */
    GPtrArray *rare_matches;     /* gchar* */
    GPtrArray *annotation_overlap; /* AnnotationOverlap* */
    const gchar *verdict;
    gchar *summary;
} CompareResult;

typedef struct {
    gchar *bssid;
    gdouble level_a;
    gdouble level_b;
} StrongMatch;

typedef struct {
    gchar *text_a;
    gchar *text_b;
    gint64 delta_seconds;
} AnnotationOverlap;

typedef struct {
    gchar *key;
    guint count;
    gboolean has_strongest;
    gdouble strongest;
    GArray *channels;         /* gint */
    gchar *vendor;            /* NULL for SSID groups */
    guint distinct_channels;
} Aggregate;

/* ---------- dataset lifecycle ---------- */
Dataset *dataset_new(void);
void dataset_free(Dataset *ds);
void dataset_clear(Dataset *ds);
/* View of records [from_index..end) owned by @ds (records are shared, not
 * copied). Used to feed only the freshly imported rows into the SQLite DB. */
Dataset *dataset_slice_new(Dataset *ds, guint from_index);

/* ---------- parsing / import ---------- */
gboolean dataset_import_text(Dataset *ds, const gchar *text, gssize length,
                             const gchar *source, GError **error);
gboolean dataset_import_file(Dataset *ds, const gchar *path, GError **error);
gboolean dataset_import_zip_memory(Dataset *ds, const gchar *data, gsize length,
                                   const gchar *source, GError **error);
/* Reads ONLY the annotations of a file (JSON / CSV / ZIP / TAR) into @ds and
 * attaches them to matching observations (±2 min). Notes already present
 * (same time + text) are skipped, so the same note exported as JSON and as
 * ZIP is stored once. *added = number of new notes. */
gboolean dataset_import_annotations_file(Dataset *ds, const gchar *path,
                                         guint *added, GError **error);
/* Scans every .json/.csv/.zip/.tar(.gz) in @dir for annotations. @scanned
 * (optional set of paths) makes repeated scans skip files already read.
 * Returns the number of new notes. */
guint dataset_import_annotations_dir(Dataset *ds, const gchar *dir,
                                     GHashTable *scanned, guint *files_scanned);
/* libarchive container import used for both ZIP and TAR Sensor Logger exports */
gboolean dataset_import_archive_memory(Dataset *ds, const gchar *data, gsize length,
                                       const gchar *source, GError **error);

/* ---------- normalization helpers (exposed for tests) ---------- */
gdouble derive_channel(gdouble frequency);
const gchar *derive_band(gdouble frequency, gboolean has_frequency);
GPtrArray *extract_security_tags(const gchar *capabilities);
gchar *resolve_oui(const gchar *bssid);
gchar *resolve_vendor(const gchar *bssid);
/* First "key: value" line in a blob (or NULL). Used to pull per-network rich
 * fields (bw_mhz, phy, country, ...) out of the merged extra blobs. */
gchar *extra_lookup(const gchar *blob, const gchar *key);
gint64 parse_timestamp_ms(const gchar *raw);
gchar *format_timestamp(gint64 timestamp_ms, const gchar *fallback);

/* ---------- aggregation ---------- */
void dataset_build_networks(Dataset *ds);
GPtrArray *dataset_aggregate(Dataset *ds, gboolean by_bssid);
NetworkEntry **dataset_networks_sorted(Dataset *ds, guint *count);
void network_entries_free(NetworkEntry **entries);

/* ---------- stats ---------- */
typedef struct {
    guint observations;
    guint ssids;
    guint bssids;
    guint channels;
    guint annotated;
    guint vendors;
    guint annotations;
    guint sources;
} DatasetStats;
DatasetStats dataset_stats(Dataset *ds);
GPtrArray *dataset_tag_counts(Dataset *ds); /* TagCount*, count = observations */
GPtrArray *dataset_tag_counts_networks(Dataset *ds); /* TagCount*, count = networks carrying tag */
GPtrArray *dataset_combo_counts(Dataset *ds); /* TagCount*, tag = "A + B + …" combo, count = networks */
typedef struct { gchar *tag; guint count; gdouble pct; } TagCount;
void tag_count_free(gpointer p);
/* canonical "A + B + C" text built from a sorted tag array */
gchar *security_combo_text(GPtrArray *tags);

/* ---------- comparison ---------- */
CompareResult *compare_captures(Dataset *ds, const gchar *file_a, const gchar *file_b,
                                guint window_seconds);
void compare_result_free(CompareResult *result);

/* ---------- export ---------- */
gchar *dataset_export_json(Dataset *ds, GPtrArray *filtered_records);
gchar *dataset_export_csv(Dataset *ds, GPtrArray *filtered_records);
gboolean dataset_write_export(Dataset *ds, GPtrArray *filtered_records,
                              const gchar *path, gboolean csv, GError **error);

/* ---------- sample ---------- */
const gchar *dataset_sample_json(void);

/* ---------- record helpers ---------- */
WifiRecord *record_new(void);
void record_free(gpointer p);
void location_fix_free(gpointer p);
Annotation *annotation_new(void);
void annotation_free(gpointer p);
void network_entry_free(gpointer p);
gboolean record_has_annotation(WifiRecord *r);
gchar *record_annotation_text(Dataset *ds, WifiRecord *r);
void dataset_attach_annotation(Dataset *ds, Annotation *ann, WifiRecord *rec);
void dataset_sort_records(GPtrArray *records, gint sort_key, gboolean ascending);

/* sort keys */
enum {
    SORT_SSID = 0,
    SORT_BSSID,
    SORT_TAGS,
    SORT_CHANNEL,
    SORT_FREQUENCY,
    SORT_LEVEL,
    SORT_TIMESTAMP,
    SORT_VENDOR,
    SORT_COUNT
};

#endif
