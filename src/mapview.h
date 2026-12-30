/*
 * Wi-Fi Report Atlas — OpenStreetMap tile map view (GTK3 + cairo + libcurl).
 *
 * A custom slippy-map widget: Web Mercator projection, async tile downloads
 * with a memory + disk cache, signal-coloured observation dots, note markers
 * and visible OSM attribution. The tile source is configurable through
 * $WIFI_ATLAS_TILE_URL (a template containing {z}/{x}/{y}) because the OSMF
 * policy explicitly recommends against hard-coded tile URLs — and because
 * tile.openstreetmap.org is unreachable from some networks.
 */
#ifndef WIFI_ATLAS_MAPVIEW_H
#define WIFI_ATLAS_MAPVIEW_H

#include <glib.h>
#include <gtk/gtk.h>

#include "geo.h"

typedef struct {
    gdouble latitude, longitude;
    gboolean has_level;
    gdouble level;             /* dBm, colours the dot (the strongest heard at a DB point) */
    gdouble level_avg;         /* mean level at a DB point (what the router model learns from); 0 = none */
    gint64 timestamp_ms;       /* 0 = unknown; draws the trail in time order */
    gchar *bssid, *ssid;       /* owned; may be NULL */
    gboolean vehicle;          /* moves: no area or router estimate */
} MapPoint;

typedef struct {
    gdouble latitude, longitude;
    gchar *text;               /* owned by the map once set */
} MapNote;

typedef struct MapView MapView;

/* Creates the drawing area; *out receives the controller. The caller owns
 * both: free with map_view_free() after gtk_main() returns. */
GtkWidget *map_view_new(MapView **out);

/* Replace the overlays. Takes ownership of @points (MapPoint*, free with
 * map_point_free) and @notes (MapNote*, free with map_note_free). The points
 * are re-sorted by time for the trail; on first non-empty data the view
 * auto-fits onto everything. */
void map_view_set_points(MapView *mv, GPtrArray *points, GPtrArray *notes);

void map_view_fit(MapView *mv);              /* zoom/centre onto all overlays */
void map_view_zoom(MapView *mv, gint delta); /* centre-anchored +1 / -1 */
void map_view_refresh(MapView *mv);
guint map_view_point_count(MapView *mv);
guint map_view_note_count(MapView *mv);
void map_view_free(MapView *mv);

/* Map aggregation. Points within a radius (or inside a drawn polygon) are
 * drawn as one cluster; the scope, radius and polygons live in settings.ini
 * outside the database. The button opens the controls in a popover; add it to
 * the toolbar. Clustering is cached: it recomputes when points, the selected
 * network or the settings change. */
GtkWidget *map_view_aggregate_button(MapView *mv);
guint map_view_cluster_count(MapView *mv);
/* number of points currently shown as single dots (not clustered) */
guint map_view_unclustered_count(MapView *mv);

void map_point_free(gpointer p);
void map_note_free(gpointer p);

/* projection — exposed for tests (standard slippy-map / EPSG:3857 math) */
void mv_ll2px(gdouble lat, gdouble lon, gint z, gdouble *px, gdouble *py);
void mv_px2ll(gdouble px, gdouble py, gint z, gdouble *lat, gdouble *lon);
/* zoom that fits the bbox into a w×h viewport (clamped to 2..18,
 * -1 only when the viewport is degenerate) */
gint mv_fit_zoom(gdouble min_lat, gdouble min_lon, gdouble max_lat,
                 gdouble max_lon, gint w, gint h);

#endif
