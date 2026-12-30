/*
 * Wi-Fi Report Atlas — geographic algorithms, no GTK.
 *
 *  - settings kept outside the database ($WIFI_ATLAS_SETTINGS, else
 *    ~/.config/wifi-report-atlas/settings.ini)
 *  - map aggregation: points within a radius collapse into one cluster, a
 *    polygon collapses the points inside it, by network scope
 *  - router localization: Markov/grid localization (a belief over cells,
 *    updated by a log-distance RSSI model and smoothed by a random walk),
 *    whose path-loss parameters are learned from the user's corrections.
 */
#ifndef WIFI_ATLAS_GEO_H
#define WIFI_ATLAS_GEO_H

#include <glib.h>

/* ------------------------------------------------------------------ */
/* settings                                                            */
/* ------------------------------------------------------------------ */

gchar *settings_path(void);
/* Empty key file when missing; never NULL. */
GKeyFile *settings_load(void);
gboolean settings_store(GKeyFile *kf, gchar **error);

/* ------------------------------------------------------------------ */
/* clustering                                                          */
/* ------------------------------------------------------------------ */

typedef struct { gdouble latitude, longitude; } GeoPt;

typedef enum { GEO_SCOPE_ALL = 0, GEO_SCOPE_SELECTED, GEO_SCOPE_LIST } GeoScope;

typedef struct {
    gdouble radius_m;        /* 0 = no radius clustering */
    guint min_points;        /* fewer points than this in a cluster: drawn one by one */
    GeoScope scope;
    const gchar *selected;   /* BSSID for GEO_SCOPE_SELECTED (may be NULL) */
    GHashTable *list;        /* BSSIDs for GEO_SCOPE_LIST (may be NULL) */
    GPtrArray *polygons;     /* GArray* of GeoPt; in-scope points inside one form a single cluster */
} GeoClusterParams;

/* one observation location; @key identifies the network (BSSID), may be NULL */
typedef struct {
    gdouble latitude, longitude;
    const gchar *key;
    gboolean has_level;
    gdouble level;
} GeoPoint;

typedef struct {
    gdouble latitude, longitude;   /* mean of the member positions */
    gdouble anchor_latitude, anchor_longitude;   /* where to draw it: the position
                                                  * that started the cluster (radius
                                                  * clusters), the mean (polygons) */
    guint points;                  /* distinct positions */
    guint networks;                /* distinct networks among them */
    gboolean has_level;
    gdouble level;                 /* strongest member level */
    gdouble spread_m;               /* farthest member from the centre */
    gint polygon;                  /* -1 = radius cluster, else index into @polygons */
} GeoCluster;

/* Aggregates @pts. Returns GeoCluster* sorted by points desc (caller frees
 * with g_ptr_array_free(arr, TRUE)); *@members (optional out) gets one entry
 * per input point: cluster index or -1 for a point drawn on its own (free
 * with g_free). Positions are deduplicated first, so memory is one record
 * per distinct position. */
GPtrArray *geo_cluster(const GeoPoint *pts, guint n, const GeoClusterParams *p, gint **members);

gboolean geo_point_in_polygon(gdouble lat, gdouble lon, const GArray *poly);

/* ------------------------------------------------------------------ */
/* router localization                                                 */
/* ------------------------------------------------------------------ */

/* RSSI = a - 10 n log10(d) + N(0, sigma). The parameters are fitted from
 * corrections: every corrected router contributes (x = -10 log10 d_true,
 * y = RSSI) pairs, kept as sufficient statistics per x bin so a router can
 * be folded in and out exactly and the whole model stays a few hundred
 * numbers. */
#define XBIN_W 0.5             /* bin width in x = -10 log10 d */
#define XBIN_MIN (-30.0)        /* 1 km */
#define XBINS 120               /* down to 1 mm */

typedef struct { gdouble count, sum_y, sum_yy, min_y; } XBin;

typedef struct {
    gdouble a, n, sigma;
    XBin bins[XBINS];
} PathLoss;

void pathloss_defaults(PathLoss *m);
void pathloss_observe(PathLoss *m, gdouble x, gdouble y);
void pathloss_unobserve(PathLoss *m, gdouble x, gdouble y);
/* folds the observations of one corrected router (all with a signal reading) */
void pathloss_add_observations(PathLoss *m, const GeoPoint *obs, guint n, gdouble lat, gdouble lon);
void pathloss_remove_observations(PathLoss *m, const GeoPoint *obs, guint n, gdouble lat, gdouble lon);
void pathloss_add(PathLoss *acc, const PathLoss *part);
void pathloss_sub(PathLoss *acc, const PathLoss *part);
/* Refits a, n, sigma. Two passes drop the x bins whose model-predicted level
 * is within 2 sigma of the weakest observed level: observations near the
 * detection threshold are a biased sample (only lucky positive noise
 * survives there) and would flatten the exponent. Returns FALSE while there
 * are too few samples to trust (the defaults are kept). */
gboolean pathloss_fit(PathLoss *m);
/* compact text form of the bins ("index:count:sum_y:sum_yy:min_y;...") for
 * routers.ini, and back */
gchar *pathloss_bins_serialize(const PathLoss *m);
void pathloss_bins_parse(PathLoss *m, const gchar *text);

typedef struct {
    gdouble latitude, longitude;
    gdouble confidence;   /* 0..1: 0.5 = two equally likely sides, 1 = unambiguous */
    gdouble spread_m;     /* how far the observations reach around their centre */
    guint samples;        /* observations used */
} RouterEstimate;

/* Markov/grid localization of one network from its observations. */
gboolean geo_router_estimate(const GeoPoint *obs, guint n, const PathLoss *m, RouterEstimate *out);

/* x of the path-loss model: -10 log10 of the distance in metres */
gdouble geo_log_distance(gdouble lat1, gdouble lon1, gdouble lat2, gdouble lon2);
/* distance in metres (local approximation) */
gdouble geo_distance_m(gdouble lat1, gdouble lon1, gdouble lat2, gdouble lon2);

#endif
