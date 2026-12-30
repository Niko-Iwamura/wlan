/*
 * Wi-Fi Report Atlas — persistent SQLite network database.
 *
 * Every imported capture is merged into a single SQLite file (default
 * ~/.local/share/wifi-report-atlas/networks.db), one row per BSSID/SSID pair.
 * Observation identities are kept in a ledger so re-importing the same scan
 * does not increment counts. Tags, channels, frequencies and sources are sets.
 * Every GPS point a network was observed at is kept in network_gps (one row
 * per BSSID/SSID/point, see wifi_db_load_network_gps). The file can be
 * exported anywhere and inspected with the sqlite3 CLI.
 */
#ifndef WIFI_ATLAS_DB_H
#define WIFI_ATLAS_DB_H

#include "model.h"

typedef struct {
    gchar *bssid;
    gchar *ssid;
    gchar *oui;
    gchar *vendor;
    gchar *security_tags;    /* "A + B + C" */
    gchar *channels;         /* "1 6 11" */
    gchar *frequencies;      /* "2412 2437 5745" */
    gchar *sources;          /* "file.json | other.zip" */
    gchar *extra;            /* merged "key: value" lines from rich captures */
    gchar *network_extra;    /* per-BSSID rich fields: bw_mhz/phy/country/wps lines */
    guint obs_count;
    gboolean has_signal;
    gdouble signal_min;
    gdouble signal_max;
    gdouble signal_avg;
    gdouble signal_sum;      /* internal, for merging */
    guint signal_samples;    /* internal, for merging */
    gboolean has_seen;
    gint64 first_seen;       /* epoch ms */
    gint64 last_seen;        /* epoch ms */
    gchar *first_seen_text;
    gchar *last_seen_text;
    gboolean has_first_loc;
    gdouble first_lat, first_lon;
    gboolean has_last_loc;
    gdouble last_lat, last_lon;
    guint gps_count;         /* distinct GPS points in network_gps */
} DbNetwork;

void db_network_free(gpointer p);

/* One GPS point a network was observed at (network_gps row). */
typedef struct {
    gdouble latitude, longitude;
    gdouble accuracy;        /* metres, 0 = unknown */
    gboolean interpolated;   /* estimated between two fixes, not a fix itself */
    guint observations;      /* located observations stamped at this exact point */
    gboolean has_seen;
    gint64 first_seen, last_seen; /* epoch ms */
    gboolean has_signal;
    gdouble signal_min, signal_max, signal_avg;
} DbGpsPoint;

void db_gps_point_free(gpointer p);

typedef struct WifiDbNetworkReader WifiDbNetworkReader;

/* Open a forward-only reader for the persistent network table. Each call to
 * next returns one owned DbNetwork, NULL at EOF, or NULL with *error set. */
WifiDbNetworkReader *wifi_db_network_reader_open(const gchar *path,
                                                  gchar **error);
DbNetwork *wifi_db_network_reader_next(WifiDbNetworkReader *reader,
                                       gchar **error);
void wifi_db_network_reader_close(WifiDbNetworkReader *reader);

/* Merge every network of @ds into the database at @path (creates the file and
 * schema on first use). Merging is additive: obs counts add up, first/last
 * seen widen, channels/tags/sources union. Returns FALSE with *error set on
 * failure (caller frees with g_free). */
gboolean wifi_db_upsert_dataset(const gchar *path, Dataset *ds, gchar **error);

/* All rows ordered by obs_count desc. Caller frees the array (elements via
 * db_network_free). */
GPtrArray *wifi_db_load_networks(const gchar *path, guint *count, gchar **error);

/* Quick stats for the info bar. @networks/@updated_at may be NULL. */
gboolean wifi_db_stats(const gchar *path, guint *networks, gchar **updated_at,
                       gchar **error);
/* Exact number of deduplicated rows in the persistent observation ledger. */
gboolean wifi_db_observation_count(const gchar *path, guint64 *observations,
                                   gchar **error);
/* GPS coverage of the database: distinct (network, point) rows in network_gps
 * and ledger rows that carry a position. Any argument may be NULL. */
gboolean wifi_db_gps_stats(const gchar *path, guint64 *points,
                           guint64 *located_observations, gchar **error);
/* Every GPS point @bssid (any SSID when @ssid is NULL, one SSID otherwise)
 * was observed at, ordered by first_seen. Caller unrefs the array (elements
 * via db_gps_point_free). Returns an empty array when there are none. */
GPtrArray *wifi_db_load_network_gps(const gchar *path, const gchar *bssid,
                                   const gchar *ssid, gchar **error);

/* Every (network, point) pair of the database, read-only, for the map.
 * has_level is FALSE when the point has no signal reading; @level is the
 * strongest and @avg the mean level heard at that point. */
typedef void (*WifiDbPointFunc)(const gchar *bssid, const gchar *ssid, gdouble lat, gdouble lon,
                                gboolean has_level, gdouble level, gdouble avg, gpointer data);
gboolean wifi_db_each_gps_point(const gchar *path, WifiDbPointFunc fn, gpointer data,
                                gchar **error);

/* BSSIDs that announce 802.11u venue group 10 (vehicular). Caller unrefs. */
GHashTable *wifi_db_load_vehicles(const gchar *path);

/* Consistent copy of the live database (sqlite3 backup API). */
gboolean wifi_db_export(const gchar *src_path, const gchar *dest_path, gchar **error);

#endif
