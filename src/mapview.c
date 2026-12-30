/*
 * Wi-Fi Report Atlas — OpenStreetMap tile map view.
 *
 * Implementation notes
 *  - Projection: standard slippy-map Web Mercator (EPSG:3857), doubles only.
 *  - Tile pipeline: draw handler enqueues missing tiles (deduped by an
 *    in-flight set) → 3 worker threads read the disk cache or fetch over
 *    libcurl (no UI thread blocking) → results land via g_idle_add() →
 *    queue_draw(). All tile *state* mutation happens on the GTK main loop,
 *    so the cache needs no locking; only the job queue is mutex-guarded.
 *  - Fetch etiquette (OSMF tile policy): descriptive User-Agent, never a
 *    Referer, only the tiles of the current viewport, a 30-day disk cache
 *    revalidated with If-Modified-Since, no bulk/prefetch features.
 */
#include "mapview.h"

#include <curl/curl.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <utime.h>

#define TILE            256
#define MAX_LAT         85.0511287798066
#define ZMIN            2
#define ZMAX            18
#define MEM_CACHE_TILES 128   /* 128 * 256 KiB = 33 MB: keeps the whole app under ~320 MB with a full database on the map */
#define TILE_TTL_SEC    (30 * 24 * 3600)
#define TILE_WORKERS    3
#define MAP_UA          "wifi-report-atlas/1.0 (WLAN capture analyzer; local desktop tool)"
#define DEFAULT_TILE_URL "https://a.tile.openstreetmap.fr/osmfr/{z}/{x}/{y}.png"
#define DEFAULT_ATTRIBUTION "© OpenStreetMap contributors"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    GdkPixbuf *pixbuf;         /* NULL when the tile failed to load */
    guint64 seq;               /* LRU tick */
} TileEntry;

typedef struct {
    MapView *mv;
    gint z, x, y;
} TileJob;

typedef struct {
    MapView *mv;
    gint z, x, y;
    gchar *data;               /* owned: handed to the stream, then freed */
    gsize len;
    gboolean failed;
} TileResult;

struct MapView {
    GtkWidget *widget;

    /* view state */
    gdouble center_lat, center_lon;
    gint zoom;
    gboolean dragging;
    gdouble drag_x, drag_y;

    /* overlays (main-thread only, handed over by the caller) */
    GPtrArray *points;         /* MapPoint*, time-sorted for the trail */
    GPtrArray *notes;          /* MapNote* */
    gboolean fitted_once;
    GHashTable *manual_vehicle; /* bssid set: hand-marked vehicular, lazy-loaded from vehicles.ini */

    /* tile state — mutated on the GTK main loop only, so no lock needed */
    GHashTable *tiles;         /* "z/x/y" -> TileEntry* */
    GHashTable *inflight;      /* "z/x/y" -> TRUE */
    guint64 seq;

    /* job queue — the only mutex-guarded part */
    GQueue *queue;             /* TileJob* */
    GPtrArray *workers;        /* GThread* */
    GMutex lock;
    GCond cond;
    gboolean quit;

    /* fetch configuration */
    gchar *url_template;       /* contains {z} {x} {y} */
    gchar *attribution;
    gchar *source_label;       /* "host/segment", shown in the corner chip */
    gchar *cache_dir;          /* ~/.cache/wifi-report-atlas/tiles/<slug> */

    /* click selection */
    gchar *selected;           /* BSSID whose area is shown, or NULL */
    GtkWidget *popover;
    gdouble press_x, press_y;

    /* aggregation: settings.ini (outside the database), clusters cached */
    GKeyFile *settings;
    GPtrArray *polygons;         /* GArray* of GeoPt */
    gdouble agg_radius;          /* metres, 0 = off */
    guint agg_min_points;
    GeoScope agg_scope;
    GHashTable *agg_list;        /* BSSIDs, owned strings */
    GPtrArray *clusters;         /* GeoCluster*, NULL when recomputation is due */
    gint *members;               /* per point: cluster index or -1 */
    guint clustered_points;
    gdouble agg_draw_radius;     /* radius the last clustering used (metres) */
    cairo_t *measure;             /* 1x1 surface: label metrics, as the drawn font has them */
    gboolean drawing;            /* polygon drawing mode */
    GArray *draft;               /* GeoPt vertices of the polygon being drawn */
    GtkWidget *agg_popover;

    /* router estimate: path-loss model learned from corrections + a cached
     * estimate for the selected network */
    PathLoss model;
    gchar *est_bssid;
    RouterEstimate est;
    gboolean est_valid, est_corrected, model_dirty, model_fitted;

    /* attribution hit box (widget coords), refreshed on every draw */
    gdouble attr_x0, attr_y0, attr_x1, attr_y1;
};

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

void map_point_free(gpointer p) {
    MapPoint *m = p;
    if (!m) return;
    g_free(m->bssid);
    g_free(m->ssid);
    g_free(m);
}

void map_note_free(gpointer p) {
    MapNote *n = p;
    if (!n) return;
    g_free(n->text);
    g_free(n);
}

static void array_unref(gpointer a) { g_array_free((GArray *)a, TRUE); }

/* observations of one network as a contiguous array (what geo.c expects) */
static GArray *router_observations(MapView *mv, const gchar *bssid);

static void obs_free(GArray *obs) {
    if (obs) g_array_free(obs, TRUE);
}

static gchar *tile_key(gint z, gint x, gint y) {
    return g_strdup_printf("%d/%d/%d", z, x, y);
}

static gchar *str_replace(const gchar *s, const gchar *token, const gchar *value) {
    GString *out = g_string_new("");
    const gchar *p = s;
    gsize tlen = strlen(token);
    while (*p) {
        const gchar *hit = strstr(p, token);
        if (!hit) { g_string_append(out, p); break; }
        g_string_append_len(out, p, (gssize)(hit - p));
        g_string_append(out, value);
        p = hit + tlen;
    }
    return g_string_free(out, FALSE);
}

static gchar *tile_url(MapView *mv, gint z, gint x, gint y) {
    gchar *sz = g_strdup_printf("%d", z);
    gchar *sx = g_strdup_printf("%d", x);
    gchar *sy = g_strdup_printf("%d", y);
    gchar *u1 = str_replace(mv->url_template, "{z}", sz);
    gchar *u2 = str_replace(u1, "{x}", sx);
    gchar *u3 = str_replace(u2, "{y}", sy);
    g_free(sz); g_free(sx); g_free(sy); g_free(u1); g_free(u2);
    return u3;
}

static gchar *tile_path(MapView *mv, gint z, gint x, gint y) {
    gchar *sz = g_strdup_printf("%d", z);
    gchar *sx = g_strdup_printf("%d", x);
    gchar *sy = g_strdup_printf("%d", y);
    gchar *sub = g_build_filename(mv->cache_dir, sz, sx, NULL);
    gchar *fname = g_strconcat(sy, ".png", NULL);
    gchar *path = g_build_filename(sub, fname, NULL);
    g_free(sz); g_free(sx); g_free(sy); g_free(sub); g_free(fname);
    return path;
}

/* "https://a.tile.openstreetmap.fr/osmfr/{z}..." -> "a.tile.openstreetmap.fr/osmfr" */
static gchar *derive_source_label(const gchar *url) {
    const gchar *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const gchar *zph = strstr(p, "{z}");
    if (!zph) return g_strndup(p, strcspn(p, "/"));
    const gchar *slash = zph;
    while (slash > p && *slash != '/') slash--;
    return g_strndup(p, (gsize)(slash - p));
}

static guint32 fnv32(const gchar *s) {
    guint32 h = 2166136261u;
    while (*s) { h ^= (guint8)*s++; h *= 16777619u; }
    return h;
}

void mv_ll2px(gdouble lat, gdouble lon, gint z, gdouble *px, gdouble *py) {
    gdouble s = (gdouble)(1u << z) * TILE;
    gdouble r = CLAMP(lat, -MAX_LAT, MAX_LAT) * M_PI / 180.0;
    *px = (lon + 180.0) / 360.0 * s;
    *py = (1.0 - asinh(tan(r)) / M_PI) / 2.0 * s;
}

void mv_px2ll(gdouble px, gdouble py, gint z, gdouble *lat, gdouble *lon) {
    gdouble s = (gdouble)(1u << z) * TILE;
    *lon = px / s * 360.0 - 180.0;
    *lat = atan(sinh(M_PI * (1.0 - 2.0 * py / s))) * 180.0 / M_PI;
}

gint mv_fit_zoom(gdouble min_lat, gdouble min_lon, gdouble max_lat,
                 gdouble max_lon, gint w, gint h) {
    if (w < 50 || h < 50) return -1;
    gdouble dlon = max_lon - min_lon;
    if (dlon < 1e-6) dlon = 1e-6;
    gdouble r1 = CLAMP(min_lat, -MAX_LAT, MAX_LAT) * M_PI / 180.0;
    gdouble r2 = CLAMP(max_lat, -MAX_LAT, MAX_LAT) * M_PI / 180.0;
    gdouble dasp = fabs(asinh(tan(r1)) - asinh(tan(r2)));
    if (dasp < 1e-9) dasp = 1e-9;
    gdouble z_lon = log2(w * 0.85 * 360.0 / ((gdouble)TILE * dlon));
    gdouble z_lat = log2(h * 0.85 * 2.0 * M_PI / ((gdouble)TILE * dasp));
    gint z = (gint)floor(MIN(z_lon, z_lat));
    return CLAMP(z, ZMIN, ZMAX);
}

/* ------------------------------------------------------------------ */
/* tile cache + workers                                                */
/* ------------------------------------------------------------------ */

static void tile_entry_free(gpointer p) {
    TileEntry *e = p;
    if (!e) return;
    if (e->pixbuf) g_object_unref(e->pixbuf);
    g_free(e);
}

static TileEntry *tile_get(MapView *mv, gint z, gint x, gint y) {
    gchar *key = tile_key(z, x, y);
    TileEntry *e = g_hash_table_lookup(mv->tiles, key);
    if (e) e->seq = ++mv->seq;          /* LRU touch */
    g_free(key);
    return e;
}

static void cache_evict_if_full(MapView *mv) {
    while (g_hash_table_size(mv->tiles) > MEM_CACHE_TILES) {
        gchar *oldest = NULL;
        guint64 oseq = G_MAXUINT64;
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, mv->tiles);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            TileEntry *te = v;
            if (te->seq < oseq) { oseq = te->seq; oldest = k; }
        }
        if (!oldest) break;
        g_hash_table_remove(mv->tiles, oldest);
    }
}

static void enqueue_tile(MapView *mv, gint z, gint x, gint y) {
    if (z < ZMIN || z > ZMAX) return;
    gchar *key = tile_key(z, x, y);
    if (g_hash_table_lookup(mv->tiles, key) ||
        g_hash_table_lookup(mv->inflight, key)) {
        g_free(key);
        return;
    }
    g_hash_table_replace(mv->inflight, key, GINT_TO_POINTER(TRUE));
    TileJob *job = g_new0(TileJob, 1);
    job->mv = mv; job->z = z; job->x = x; job->y = y;
    g_mutex_lock(&mv->lock);
    g_queue_push_tail(mv->queue, job);
    g_cond_signal(&mv->cond);
    g_mutex_unlock(&mv->lock);
}

static gboolean tile_result_idle(gpointer data);

static void deliver_tile(MapView *mv, gint z, gint x, gint y,
                         gchar *data, gsize len, gboolean failed) {
    TileResult *r = g_new0(TileResult, 1);
    r->mv = mv; r->z = z; r->x = x; r->y = y;
    r->data = data; r->len = len; r->failed = failed;
    g_idle_add(tile_result_idle, r);
}

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *user) {
    gsize bytes = size * nmemb;
    g_byte_array_append((GByteArray *)user, ptr, (guint)bytes);
    return bytes;
}

/* disk cache first, then the network (conditional on the stale mtime) */
static void process_job(MapView *mv, gint z, gint x, gint y) {
    if (mv->quit) return;
    gchar *path = tile_path(mv, z, x, y);
    gchar *data = NULL;
    gsize len = 0;
    gint64 known_mtime = 0;

    if (g_file_get_contents(path, &data, &len, NULL)) {
        struct stat st;
        if (stat(path, &st) == 0) known_mtime = (gint64)st.st_mtime;
        if (known_mtime > 0 &&
            (gint64)time(NULL) - known_mtime < TILE_TTL_SEC) {
            deliver_tile(mv, z, x, y, data, len, FALSE);
            g_free(path);
            return;
        }
        g_free(data);                    /* stale: revalidate below */
        data = NULL;
    }

    if (mv->quit) { g_free(path); return; }

    gchar *url = tile_url(mv, z, x, y);
    GByteArray *ba = g_byte_array_new();
    CURL *c = curl_easy_init();
    if (!c) {
        g_byte_array_unref(ba);
        deliver_tile(mv, z, x, y, NULL, 0, TRUE);
        g_free(url); g_free(path);
        return;
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, MAP_UA);
    /* no Referer on purpose — the OSMF policy forbids one from native apps */
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, ba);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 2L);
    if (known_mtime > 0) {
        curl_easy_setopt(c, CURLOPT_TIMECONDITION, CURL_TIMECOND_IFMODSINCE);
        curl_easy_setopt(c, CURLOPT_TIMEVALUE, (long)known_mtime);
    }
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);

    if (rc == CURLE_OK && code == 200 && ba->len > 0) {
        gchar *dir = g_path_get_dirname(path);
        g_mkdir_with_parents(dir, 0755);
        g_file_set_contents(path, (const gchar *)ba->data, (gssize)ba->len, NULL);
        g_free(dir);
        gchar *copy = g_memdup2(ba->data, ba->len);
        len = ba->len;
        g_byte_array_unref(ba);
        deliver_tile(mv, z, x, y, copy, len, FALSE);
    } else if (rc == CURLE_OK && code == 304 && known_mtime > 0) {
        struct utimbuf ut;
        ut.actime = ut.modtime = time(NULL);
        utime(path, &ut);                /* refresh the 30-day TTL */
        if (g_file_get_contents(path, &data, &len, NULL))
            deliver_tile(mv, z, x, y, data, len, FALSE);
        else
            deliver_tile(mv, z, x, y, NULL, 0, TRUE);
    } else {
        g_byte_array_unref(ba);
        deliver_tile(mv, z, x, y, NULL, 0, TRUE);
    }

    g_free(url);
    g_free(path);
}

static gpointer tile_worker(gpointer data) {
    MapView *mv = data;
    for (;;) {
        g_mutex_lock(&mv->lock);
        while (!mv->quit && g_queue_is_empty(mv->queue))
            g_cond_wait(&mv->cond, &mv->lock);
        if (mv->quit) { g_mutex_unlock(&mv->lock); break; }
        TileJob *job = g_queue_pop_head(mv->queue);
        g_mutex_unlock(&mv->lock);
        process_job(mv, job->z, job->x, job->y);
        g_free(job);
    }
    return NULL;
}

static gboolean tile_result_idle(gpointer data) {
    TileResult *r = data;
    MapView *mv = r->mv;
    GdkPixbuf *pb = NULL;

    if (!r->failed && r->data && r->len > 0) {
        GInputStream *in = g_memory_input_stream_new_from_data(r->data, r->len, g_free);
        r->data = NULL;                  /* the stream owns the bytes now */
        GError *err = NULL;
        pb = gdk_pixbuf_new_from_stream(in, NULL, &err);
        g_object_unref(in);
        if (err) { g_clear_error(&err); pb = NULL; }
    }
    g_free(r->data);

    TileEntry *e = g_new0(TileEntry, 1);
    e->pixbuf = pb;
    e->seq = ++mv->seq;
    gchar *key = tile_key(r->z, r->x, r->y);
    g_hash_table_replace(mv->tiles, key, e);
    g_hash_table_remove(mv->inflight, key);   /* lookup by value, key stays */
    cache_evict_if_full(mv);

    gtk_widget_queue_draw(mv->widget);
    g_free(r);
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* drawing                                                             */
/* ------------------------------------------------------------------ */

static void signal_color(gdouble dbm, gboolean has, gdouble *r, gdouble *g, gdouble *b) {
    if (!has) { *r = 0.45; *g = 0.55; *b = 0.75; return; }
    gdouble t = CLAMP((dbm + 90.0) / 50.0, 0.0, 1.0);   /* -90 dBm..-40 dBm */
    *r = 0.85 - 0.70 * t;
    *g = 0.25 + 0.45 * t;
    *b = 0.20 + 0.10 * t;
}

static void draw_trail_and_dots(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy) {
    /* trail: time-ordered polyline over the located scans */
    if (mv->points->len > 1) {
        gboolean started = FALSE;
        cairo_new_path(cr);
        for (guint i = 0; i < mv->points->len; i++) {
            MapPoint *p = g_ptr_array_index(mv->points, i);
            if (!p->timestamp_ms) continue;
            gdouble px, py;
            mv_ll2px(p->latitude, p->longitude, mv->zoom, &px, &py);
            if (!started) { cairo_move_to(cr, px - ox, py - oy); started = TRUE; }
            else cairo_line_to(cr, px - ox, py - oy);
        }
        if (started) {
            cairo_set_line_width(cr, 2.0);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
            cairo_set_source_rgba(cr, 0.16, 0.42, 0.85, 0.45);
            cairo_stroke(cr);
        }
    }

    /* observation dots, coloured by signal strength; one per 4 px cell, so a
     * whole database stays quick to pan */
    GHashTable *cells = g_hash_table_new(g_direct_hash, g_direct_equal);
    gint vw = gtk_widget_get_allocated_width(mv->widget);
    gint vh = gtk_widget_get_allocated_height(mv->widget);
    for (guint i = 0; i < mv->points->len; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        if (mv->members && mv->members[i] >= 0) continue;   /* drawn as a cluster */
        gdouble px, py;
        mv_ll2px(p->latitude, p->longitude, mv->zoom, &px, &py);
        gdouble sx = px - ox, sy = py - oy;
        if (sx < -12 || sy < -12 || sx > vw + 12 || sy > vh + 12) continue;
        guint cell = (guint)((sx + 12) / 4) << 16 | (guint)((sy + 12) / 4);
        if (!g_hash_table_add(cells, GUINT_TO_POINTER(cell + 1))) continue;
        gdouble r, g, b;
        signal_color(p->level, p->has_level, &r, &g, &b);
        cairo_new_path(cr);
        cairo_arc(cr, sx, sy, 4.6, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, r, g, b, 0.92);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
        cairo_set_line_width(cr, 1.2);
        cairo_stroke(cr);
    }

    g_hash_table_destroy(cells);

    /* notes: amber diamonds */
    for (guint i = 0; i < mv->notes->len; i++) {
        MapNote *n = g_ptr_array_index(mv->notes, i);
        gdouble px, py;
        mv_ll2px(n->latitude, n->longitude, mv->zoom, &px, &py);
        gdouble sx = px - ox, sy = py - oy;
        if (sx < -14 || sy < -14) continue;
        cairo_move_to(cr, sx, sy - 9);
        cairo_line_to(cr, sx + 9, sy);
        cairo_line_to(cr, sx, sy + 9);
        cairo_line_to(cr, sx - 9, sy);
        cairo_close_path(cr);
        cairo_set_source_rgb(cr, 0.96, 0.62, 0.10);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
        cairo_set_line_width(cr, 1.6);
        cairo_stroke(cr);
        cairo_new_path(cr);
        cairo_arc(cr, sx, sy, 1.8, 0, 2.0 * M_PI);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_fill(cr);
    }
}

/* corner chip + clickable attribution + scale bar */
static void draw_hud(MapView *mv, cairo_t *cr, gint w, gint h) {
    cairo_text_extents_t ext;

    /* top-left: zoom + source */
    gchar *info = g_strdup_printf("z%d · %s", mv->zoom, mv->source_label);
    cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 10.5);
    cairo_text_extents(cr, info, &ext);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.75);
    cairo_rectangle(cr, 6, 6, ext.width + 14, 18);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 0.25, 0.25, 0.25, 0.95);
    cairo_move_to(cr, 13 - ext.x_bearing, 6 + 12.5);
    cairo_show_text(cr, info);
    g_free(info);

    /* bottom-right: attribution (ODbL credit, clickable) */
    cairo_set_font_size(cr, 10);
    cairo_text_extents(cr, mv->attribution, &ext);
    gdouble aw = ext.width + 14, ah = 17;
    gdouble ax = w - aw - 8, ay = h - ah - 8;
    cairo_set_source_rgba(cr, 1, 1, 1, 0.78);
    cairo_rectangle(cr, ax, ay, aw, ah);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 0.2, 0.2, 0.2, 0.95);
    cairo_move_to(cr, ax + 7 - ext.x_bearing, ay + 12);
    cairo_show_text(cr, mv->attribution);
    mv->attr_x0 = ax; mv->attr_y0 = ay;
    mv->attr_x1 = ax + aw; mv->attr_y1 = ay + ah;

    /* bottom-left: scale bar */
    gdouble lat_r = CLAMP(mv->center_lat, -MAX_LAT, MAX_LAT) * M_PI / 180.0;
    gdouble mpp = 156543.03392 * cos(lat_r) / (gdouble)(1 << mv->zoom);
    if (mpp > 0 && isfinite(mpp)) {
        gdouble target = mpp * 110.0;
        if (target > 0) {
            gdouble mag = pow(10.0, floor(log10(target)));
            gdouble nice = mag;
            if (2 * mag <= target) nice = 2 * mag;
            if (5 * mag <= target) nice = 5 * mag;
            if (10 * mag <= target) nice = 10 * mag;
            gdouble pxlen = nice / mpp;
            gchar *label = nice >= 1000.0
                ? g_strdup_printf("%g km", nice / 1000.0)
                : g_strdup_printf("%g m", nice);
            cairo_set_font_size(cr, 10);
            cairo_text_extents(cr, label, &ext);
            gdouble strip_w = pxlen + ext.width + 26;
            gdouble sx0 = 8, sy0 = h - 30;
            cairo_set_source_rgba(cr, 1, 1, 1, 0.75);
            cairo_rectangle(cr, sx0, sy0, strip_w, 22);
            cairo_fill(cr);
            gdouble by = h - 16;
            cairo_set_source_rgba(cr, 0.2, 0.2, 0.2, 0.9);
            cairo_set_line_width(cr, 2.0);
            cairo_move_to(cr, sx0 + 8, by);
            cairo_line_to(cr, sx0 + 8 + pxlen, by);
            cairo_move_to(cr, sx0 + 8, by - 5);
            cairo_line_to(cr, sx0 + 8, by + 1);
            cairo_move_to(cr, sx0 + 8 + pxlen, by - 5);
            cairo_line_to(cr, sx0 + 8 + pxlen, by + 1);
            cairo_stroke(cr);
            cairo_move_to(cr, sx0 + 16 + pxlen, by + 3.5);
            cairo_show_text(cr, label);
            g_free(label);
        }
    }

    /* empty state */
    if (!mv->points->len && !mv->notes->len) {
        cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 16);
        const gchar *t1 = "No location data in scope";
        cairo_text_extents(cr, t1, &ext);
        gdouble x1 = (w - ext.width) / 2 - ext.x_bearing;
        gdouble y1 = h / 2.0 - 6;
        cairo_set_source_rgba(cr, 1, 1, 1, 0.8);
        cairo_rectangle(cr, x1 - 14, y1 - 18, ext.width + 28, 50);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.3, 0.3, 0.3, 0.95);
        cairo_move_to(cr, x1, y1);
        cairo_show_text(cr, t1);
        cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 11.5);
        const gchar *t2 = "Import a capture recorded with GPS";
        cairo_text_extents(cr, t2, &ext);
        gdouble x2 = (w - ext.width) / 2 - ext.x_bearing;
        cairo_move_to(cr, x2, y1 + 18);
        cairo_show_text(cr, t2);
    }
}

static void draw_selection(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy);
static void draw_router(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy);
static gboolean router_position(MapView *mv, gdouble *lat, gdouble *lon, gboolean *corrected);
static void agg_recompute(MapView *mv);
static void draw_polygons(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy);
static void draw_clusters(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy);
static gchar *cluster_label(const GeoCluster *c);
static gdouble cluster_radius(MapView *mv, const GeoCluster *c, cairo_text_extents_t *ext);

static gboolean on_map_draw(GtkWidget *w, cairo_t *cr, gpointer data) {
    MapView *mv = data;
    gint W = gtk_widget_get_allocated_width(w);
    gint H = gtk_widget_get_allocated_height(w);

    cairo_set_source_rgb(cr, 0.94, 0.94, 0.92);
    cairo_paint(cr);
    if (W < 40 || H < 40) return FALSE;

    gdouble cx, cy;
    mv_ll2px(mv->center_lat, mv->center_lon, mv->zoom, &cx, &cy);
    gdouble ox = cx - W / 2.0, oy = cy - H / 2.0;

    gint n = 1 << mv->zoom;
    gint tx0 = (gint)floor(ox / TILE), tx1 = (gint)floor((ox + W) / TILE);
    gint ty0 = (gint)floor(oy / TILE), ty1 = (gint)floor((oy + H) / TILE);

    for (gint ty = ty0; ty <= ty1; ty++) {
        if (ty < 0 || ty >= n) continue;
        for (gint tx = tx0; tx <= tx1; tx++) {
            gdouble dx = (gdouble)tx * TILE - ox;
            gdouble dy = (gdouble)ty * TILE - oy;
            gint fx = tx % n;
            if (fx < 0) fx += n;

            TileEntry *e = tile_get(mv, mv->zoom, fx, ty);
            if (e && e->pixbuf) {
                gdk_cairo_set_source_pixbuf(cr, e->pixbuf, dx, dy);
                cairo_paint(cr);
                continue;
            }

            /* progressive parent upscaling: reuse the cached (z-1) tile */
            gboolean painted = FALSE;
            if (mv->zoom > ZMIN) {
                TileEntry *p = tile_get(mv, mv->zoom - 1, fx >> 1, ty >> 1);
                if (p && p->pixbuf) {
                    gdouble pdx = (gdouble)(tx & ~1) * TILE - ox;
                    gdouble pdy = (gdouble)(ty & ~1) * TILE - oy;
                    cairo_save(cr);
                    cairo_translate(cr, pdx, pdy);
                    cairo_scale(cr, 2.0, 2.0);
                    gdk_cairo_set_source_pixbuf(cr, p->pixbuf, 0, 0);
                    cairo_paint(cr);
                    cairo_restore(cr);
                    painted = TRUE;
                }
            }
            if (!painted) {
                cairo_set_source_rgb(cr, 0.90, 0.90, 0.88);
                cairo_rectangle(cr, dx, dy, TILE, TILE);
                cairo_fill(cr);
                cairo_set_source_rgba(cr, 0, 0, 0, 0.06);
                cairo_rectangle(cr, dx, dy, TILE, TILE);
                cairo_stroke(cr);
            }
            enqueue_tile(mv, mv->zoom, fx, ty);
        }
    }

    draw_selection(mv, cr, ox, oy);
    draw_polygons(mv, cr, ox, oy);
    draw_trail_and_dots(mv, cr, ox, oy);
    draw_clusters(mv, cr, ox, oy);
    draw_router(mv, cr, ox, oy);
    draw_hud(mv, cr, W, H);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* selection: coverage area + router estimate                          */
/* ------------------------------------------------------------------ */

/* corrections: one group per BSSID with the true position (lat, lon) and the
 * error of the raw estimate at that time (dlat, dlon) */
static gchar *routers_path(void) {
    return g_build_filename(g_get_user_data_dir(), "wifi-report-atlas", "routers.ini", NULL);
}

static GKeyFile *routers_load(void) {
    GKeyFile *k = g_key_file_new();
    gchar *path = routers_path();
    g_key_file_load_from_file(k, path, G_KEY_FILE_NONE, NULL);
    g_free(path);
    return k;
}

static void routers_save(GKeyFile *k) {
    gchar *path = routers_path(), *dir = g_path_get_dirname(path);
    GError *error = NULL;
    g_mkdir_with_parents(dir, 0700);
    if (!g_key_file_save_to_file(k, path, &error)) {
        g_warning("cannot save %s: %s", path, error->message);
        g_clear_error(&error);
    }
    g_free(dir);
    g_free(path);
}

/* hand-marked vehicular networks: [vehicular] in vehicles.ini, one key per
 * BSSID ("true"). Independent of the 802.11u venue table in the database, so
 * any network can be excluded from the coverage polygon and the router
 * estimate without touching the import data. */
static gchar *vehicles_path(void) {
    return g_build_filename(g_get_user_data_dir(), "wifi-report-atlas", "vehicles.ini", NULL);
}

/* the set is loaded once and kept in the view; NULL in the table = value */
static GHashTable *manual_vehicles(MapView *mv) {
    if (!mv->manual_vehicle) {
        mv->manual_vehicle = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        GKeyFile *k = g_key_file_new();
        gchar *path = vehicles_path();
        g_key_file_load_from_file(k, path, G_KEY_FILE_NONE, NULL);
        gsize n = 0;
        gchar **keys = g_key_file_get_keys(k, "vehicular", &n, NULL);
        for (gsize i = 0; i < n; i++)
            g_hash_table_add(mv->manual_vehicle, g_strdup(keys[i]));
        g_strfreev(keys);
        g_key_file_free(k);
        g_free(path);
    }
    return mv->manual_vehicle;
}

static void vehicles_persist(MapView *mv) {
    GKeyFile *k = g_key_file_new();
    GHashTableIter it;
    gpointer bssid;
    g_hash_table_iter_init(&it, mv->manual_vehicle);
    while (g_hash_table_iter_next(&it, &bssid, NULL))
        g_key_file_set_boolean(k, "vehicular", (const gchar *)bssid, TRUE);
    gchar *path = vehicles_path(), *dir = g_path_get_dirname(path);
    GError *error = NULL;
    g_mkdir_with_parents(dir, 0700);
    if (!g_key_file_save_to_file(k, path, &error)) {
        g_warning("cannot save %s: %s", path, error->message);
        g_clear_error(&error);
    }
    g_free(dir);
    g_free(path);
    g_key_file_free(k);
}

static void vehicle_mark(MapView *mv, const gchar *bssid, gboolean on) {
    if (!bssid || !*bssid) return;
    GHashTable *set = manual_vehicles(mv);
    if (on) g_hash_table_add(set, g_strdup(bssid));
    else g_hash_table_remove(set, bssid);
    vehicles_persist(mv);
    gtk_widget_queue_draw(mv->widget);
}

/* from the data itself: 802.11u venue group 10 (vehicular) */
static gboolean is_auto_vehicle(MapView *mv, const gchar *bssid) {
    for (guint i = 0; i < mv->points->len; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        if (p->vehicle && g_strcmp0(p->bssid, bssid) == 0) return TRUE;
    }
    return FALSE;
}

/* excluded from coverage polygon + router estimate: announced as vehicular
 * or hand-marked by the user in vehicles.ini */
static gboolean is_vehicle(MapView *mv, const gchar *bssid) {
    if (bssid && *bssid && g_hash_table_contains(manual_vehicles(mv), bssid)) return TRUE;
    return is_auto_vehicle(mv, bssid);
}

typedef struct { gdouble x, y; } Pt;

static gint cmp_pt(const void *a, const void *b, gpointer data) {
    (void)data;
    const Pt *p = a, *q = b;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    return p->y < q->y ? -1 : p->y > q->y;
}

static gdouble cross(Pt o, Pt a, Pt b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

/* convex hull (monotone chain) of the selected network's observations */
static void draw_selection(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy) {
    if (!mv->selected || is_vehicle(mv, mv->selected)) return;
    GArray *a = g_array_new(FALSE, FALSE, sizeof(Pt));
    for (guint i = 0; i < mv->points->len; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        if (g_strcmp0(p->bssid, mv->selected) != 0) continue;
        Pt q;
        mv_ll2px(p->latitude, p->longitude, mv->zoom, &q.x, &q.y);
        q.x -= ox; q.y -= oy;
        g_array_append_val(a, q);
    }
    guint n = a->len;
    if (n) {
        g_array_sort_with_data(a, cmp_pt, NULL);
        Pt *p = (Pt *)a->data, *h = g_new(Pt, 2 * n + 1);
        guint k = 0;
        for (guint i = 0; i < n; i++) {
            while (k >= 2 && cross(h[k - 2], h[k - 1], p[i]) <= 0) k--;
            h[k++] = p[i];
        }
        for (guint i = n - 1, lower = k + 1; i > 0; i--) {
            while (k >= lower && cross(h[k - 2], h[k - 1], p[i - 1]) <= 0) k--;
            h[k++] = p[i - 1];
        }
        cairo_new_path(cr);
        for (guint i = 0; i < k; i++) cairo_line_to(cr, h[i].x, h[i].y);
        cairo_close_path(cr);
        cairo_set_source_rgba(cr, 1.0, 0.35, 0.25, 0.35);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.85, 0.2, 0.15, 0.9);
        cairo_set_line_width(cr, 2.0);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_stroke(cr);
        g_free(h);
    }
    g_array_free(a, TRUE);
}

/* drawn last: blue = estimate, green = your correction */
static void draw_router(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy) {
    gdouble lat, lon, x, y;
    gboolean corrected;
    if (!mv->selected || is_vehicle(mv, mv->selected) ||
        !router_position(mv, &lat, &lon, &corrected)) return;
    mv_ll2px(lat, lon, mv->zoom, &x, &y);
    x -= ox; y -= oy;
    cairo_new_path(cr);
    cairo_arc(cr, x, y, 10, 0, 2.0 * M_PI);
    if (corrected) cairo_set_source_rgb(cr, 0.1, 0.6, 0.25);                      /* green: your correction */
    else if (mv->est.confidence < 0.6) cairo_set_source_rgb(cr, 0.95, 0.62, 0.10); /* amber: two sides, a coin flip */
    else cairo_set_source_rgb(cr, 0.15, 0.3, 0.8);                                /* blue: model estimate */
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12);
    cairo_move_to(cr, x - 4, y + 4);
    cairo_show_text(cr, "R");
}

/* ------------------------------------------------------------------ */
/* click popover                                                       */
/* ------------------------------------------------------------------ */

static void on_network_clicked(GtkButton *b, gpointer data) {
    MapView *mv = data;
    const gchar *bssid = g_object_get_data(G_OBJECT(b), "bssid");
    gboolean same = g_strcmp0(mv->selected, bssid) == 0;
    g_free(mv->selected);
    mv->selected = same ? NULL : g_strdup(bssid);
    if (mv->agg_scope == GEO_SCOPE_SELECTED || mv->polygons->len) agg_recompute(mv);
    gtk_widget_hide(mv->popover);
    gtk_widget_queue_draw(mv->widget);
}

static void on_forget_clicked(GtkButton *b, gpointer data) {
    (void)b;
    MapView *mv = data;
    GKeyFile *k = routers_load();
    if (mv->selected && g_key_file_remove_group(k, mv->selected, NULL)) routers_save(k);
    g_key_file_free(k);
    mv->model_dirty = TRUE;
    g_clear_pointer(&mv->est_bssid, g_free);
    gtk_widget_hide(mv->popover);
    gtk_widget_queue_draw(mv->widget);
}

/* mark / unmark the selected network as vehicular ("on" in the object data) */
static void on_vehicle_clicked(GtkButton *b, gpointer data) {
    MapView *mv = data;
    gboolean on = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "on"));
    vehicle_mark(mv, mv->selected, on);
    gtk_widget_hide(mv->popover);
}

static void popover_label(GtkWidget *box, const gchar *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 44);
    gtk_label_set_selectable(GTK_LABEL(l), TRUE);
    gtk_box_pack_start(GTK_BOX(box), l, FALSE, FALSE, 0);
}

/* notes under the pointer, plus the networks heard at (or near) that spot;
 * a click on a cluster lists that cluster's networks */
static void estimate_refresh(MapView *mv);
static void on_retrain_clicked(GtkButton *b, gpointer data);

static void show_popover(MapView *mv, gdouble x, gdouble y) {
    gint W = gtk_widget_get_allocated_width(mv->widget);
    gint H = gtk_widget_get_allocated_height(mv->widget);
    gdouble cx, cy;
    mv_ll2px(mv->center_lat, mv->center_lon, mv->zoom, &cx, &cy);
    gdouble mx = cx - W / 2.0 + x, my = cy - H / 2.0 + y;

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(box), 8);
    gboolean note_hit = FALSE, any = FALSE;
    for (guint i = 0; i < mv->notes->len; i++) {
        MapNote *n = g_ptr_array_index(mv->notes, i);
        gdouble px, py;
        mv_ll2px(n->latitude, n->longitude, mv->zoom, &px, &py);
        if (hypot(px - mx, py - my) > 11) continue;
        popover_label(box, n->text);
        note_hit = any = TRUE;
    }

    /* around a note also offer networks within about 15 m */
    gdouble mpp = 156543.03392 * cos(mv->center_lat * M_PI / 180.0) / (gdouble)(1 << mv->zoom);
    gdouble radius = note_hit ? MAX(11.0, 15.0 / mpp) : 8.0;
    GHashTable *best = g_hash_table_new(g_str_hash, g_str_equal);
    GPtrArray *found = g_ptr_array_new();
    gint hit_cluster = -1;
    if (mv->clusters) {
        /* topmost first: the areas' markers, then radius clusters in reverse draw order */
        for (gint stage = 1; stage >= 0 && hit_cluster < 0; stage--)
        for (guint i = mv->clusters->len; i-- > 0 && hit_cluster < 0;) {
            GeoCluster *c = g_ptr_array_index(mv->clusters, i);
            if ((c->polygon >= 0) != (stage == 1)) continue;
            gdouble px, py;
            mv_ll2px(c->anchor_latitude, c->anchor_longitude, mv->zoom, &px, &py);
            if (hypot(px - mx, py - my) <= cluster_radius(mv, c, NULL) + 4) hit_cluster = (gint)i;
        }
    }
    for (guint i = 0; i < mv->points->len; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        if (!p->bssid) continue;
        if (hit_cluster >= 0) {
            if (!mv->members || mv->members[i] != hit_cluster) continue;
        } else {
            gdouble px, py;
            mv_ll2px(p->latitude, p->longitude, mv->zoom, &px, &py);
            if (hypot(px - mx, py - my) > radius) continue;
        }
        if (g_hash_table_add(best, p->bssid)) g_ptr_array_add(found, p);
    }
    if (hit_cluster >= 0) {
        GeoCluster *c = g_ptr_array_index(mv->clusters, hit_cluster);
        gchar *head = g_strdup_printf("Cluster: %u point%s, %u network%s%s:", c->points, c->points == 1 ? "" : "s",
                                      c->networks, c->networks == 1 ? "" : "s",
                                      c->polygon >= 0 ? " (inside an area)" : "");
        popover_label(box, head);
        g_free(head);
    }
    if (found->len) {
        any = TRUE;
        GHashTable *manual = manual_vehicles(mv);
        popover_label(box, "Show / hide coverage area:");
        GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        for (guint i = 0; i < found->len; i++) {
            MapPoint *p = g_ptr_array_index(found, i);
            gboolean mark_v = p->bssid && g_hash_table_contains(manual, p->bssid);
            gchar *text = g_strdup_printf("%s  %s%s", p->ssid && *p->ssid ? p->ssid : "(hidden)", p->bssid,
                                          p->vehicle ? "  · vehicle, no area" :
                                          mark_v ? "  · marked vehicle, no area" : "");
            GtkWidget *b = gtk_button_new_with_label(text);
            g_free(text);
            /* announced vehicles stay inert; hand-marked ones stay clickable so
             * they can be selected again and restored */
            gtk_widget_set_sensitive(b, !p->vehicle || mark_v);
            g_object_set_data_full(G_OBJECT(b), "bssid", g_strdup(p->bssid), g_free);
            g_signal_connect(b, "clicked", G_CALLBACK(on_network_clicked), mv);
            gtk_box_pack_start(GTK_BOX(list), b, FALSE, FALSE, 0);
        }
        GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
        gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(scroll), 300);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 240);
        gtk_container_add(GTK_CONTAINER(scroll), list);
        gtk_box_pack_start(GTK_BOX(box), scroll, FALSE, FALSE, 0);
    }
    g_ptr_array_free(found, TRUE);
    g_hash_table_destroy(best);

    if (mv->selected) {
        gboolean auto_v = is_auto_vehicle(mv, mv->selected);
        gboolean manual_v = g_hash_table_contains(manual_vehicles(mv), mv->selected);
        if (auto_v) {
            popover_label(box, "Vehicular by 802.11u venue (group 10): coverage area and "
                               "router estimate are excluded automatically.");
        } else if (manual_v) {
            popover_label(box, "Marked vehicular by hand: no coverage area, no router "
                               "estimate. Stored in vehicles.ini.");
            GtkWidget *restore = gtk_button_new_with_label("Restore coverage area + router estimate");
            g_signal_connect(restore, "clicked", G_CALLBACK(on_vehicle_clicked), mv);
            g_object_set_data(G_OBJECT(restore), "on", GINT_TO_POINTER(FALSE));
            gtk_box_pack_start(GTK_BOX(box), restore, FALSE, FALSE, 0);
        } else {
            GtkWidget *mark = gtk_button_new_with_label("Mark as vehicular — no area, no router estimate");
            g_signal_connect(mark, "clicked", G_CALLBACK(on_vehicle_clicked), mv);
            g_object_set_data(G_OBJECT(mark), "on", GINT_TO_POINTER(TRUE));
            gtk_box_pack_start(GTK_BOX(box), mark, FALSE, FALSE, 0);
        }
        if (!auto_v && !manual_v) {
            estimate_refresh(mv);
            if (mv->est_valid) {
                if (manual_v || mv->est_corrected) {
                    popover_label(box, "Router position: your correction (green).");
                } else {
                    gchar *info = g_strdup_printf("Router estimate (blue) from %u observations: %.0f %% confident, "
                                                  "observations spread %.0f m%s",
                                                  mv->est.samples, mv->est.confidence * 100.0, mv->est.spread_m,
                                                  mv->est.confidence < 0.6 ? "; amber = both sides of the street equally likely" : "");
                    popover_label(box, info);
                    g_free(info);
                }
            }
            gchar *model = g_strdup_printf("Path-loss model: %.0f dBm at 1 m, exponent %.2f, spread %.1f dB — %s",
                                          mv->model.a, mv->model.n, mv->model.sigma,
                                          mv->model_fitted ? "fitted from your corrections"
                                                           : "built-in defaults (not enough consistent corrections yet)");
            popover_label(box, model);
            g_free(model);
            popover_label(box, "Right-click the map to set where this router really is: that also teaches the model.");
            GtkWidget *retrain = gtk_button_new_with_label("Retrain the router model from current points");
            g_signal_connect(retrain, "clicked", G_CALLBACK(on_retrain_clicked), mv);
            gtk_box_pack_start(GTK_BOX(box), retrain, FALSE, FALSE, 0);
            GtkWidget *forget = gtk_button_new_with_label("Forget my router correction");
            g_signal_connect(forget, "clicked", G_CALLBACK(on_forget_clicked), mv);
            gtk_box_pack_start(GTK_BOX(box), forget, FALSE, FALSE, 0);
        }
    }

    if (mv->popover) gtk_widget_destroy(mv->popover);
    mv->popover = NULL;
    if (!any && !mv->selected) { gtk_widget_destroy(box); return; }
    mv->popover = gtk_popover_new(mv->widget);
    g_signal_connect(mv->popover, "destroy", G_CALLBACK(gtk_widget_destroyed), &mv->popover);
    GdkRectangle at = { (gint)x, (gint)y, 1, 1 };
    gtk_popover_set_pointing_to(GTK_POPOVER(mv->popover), &at);
    gtk_container_add(GTK_CONTAINER(mv->popover), box);
    gtk_widget_show_all(mv->popover);
}


/* ------------------------------------------------------------------ */
/* aggregation: radius + polygon clusters from settings.ini            */
/* ------------------------------------------------------------------ */

#define AGG_DEFAULT_RADIUS 20.0
#define AGG_DEFAULT_MIN_POINTS 3
/* clusters are kept at least this far apart on screen: when zoomed out, the
 * radius grows from the setting to this many pixels so markers never pile up;
 * zoomed in, the setting governs. Should markers still overlap (dense areas
 * at close zoom), the radius widens further, pass by pass, until they don't */
#define AGG_MIN_PX_SEP 26.0
#define AGG_SEPARATION_PASSES 4

static void agg_recompute(MapView *mv);

static GArray *polygon_parse(const gchar *text) {
    GArray *poly = g_array_new(FALSE, FALSE, sizeof(GeoPt));
    gchar **parts = g_strsplit_set(text, ";|", -1);
    for (guint i = 0; parts[i]; i++) {
        GeoPt v;
        if (sscanf(parts[i], " %lf %lf", &v.latitude, &v.longitude) == 2)
            g_array_append_val(poly, v);
    }
    g_strfreev(parts);
    if (poly->len < 3) { g_array_free(poly, TRUE); return NULL; }
    return poly;
}

static gchar *polygon_text(const GArray *poly) {
    GString *s = g_string_new("");
    for (guint i = 0; i < poly->len; i++) {
        GeoPt v = g_array_index(poly, GeoPt, i);
        if (i) g_string_append_c(s, ';');
        g_string_append_printf(s, "%.7f %.7f", v.latitude, v.longitude);
    }
    return g_string_free(s, FALSE);
}

static void polygons_free(MapView *mv) {
    if (mv->polygons) g_ptr_array_unref(mv->polygons);
    mv->polygons = g_ptr_array_new_with_free_func(array_unref);
}

static const gchar *scope_text(GeoScope scope) {
    return scope == GEO_SCOPE_SELECTED ? "selected" : scope == GEO_SCOPE_LIST ? "list" : "all";
}

static GeoScope scope_of(const gchar *text) {
    if (text && g_str_has_prefix(text, "selected")) return GEO_SCOPE_SELECTED;
    if (text && g_str_has_prefix(text, "list")) return GEO_SCOPE_LIST;
    return GEO_SCOPE_ALL;
}

static void agg_list_set(MapView *mv, const gchar *text) {
    if (mv->agg_list) g_hash_table_unref(mv->agg_list);
    mv->agg_list = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gchar **parts = g_strsplit_set(text ? text : "", ",; \t", -1);
    for (guint i = 0; parts[i]; i++) {
        gchar *k = g_strdup(parts[i]);
        g_strstrip(k);
        if (*k) g_hash_table_add(mv->agg_list, k); else g_free(k);
    }
    g_strfreev(parts);
}

static gchar *agg_list_text(MapView *mv) {
    GString *s = g_string_new("");
    GList *keys = g_list_sort(g_hash_table_get_keys(mv->agg_list), (GCompareFunc)g_strcmp0);
    for (GList *l = keys; l; l = l->next) {
        if (s->len) g_string_append_c(s, ',');
        g_string_append(s, l->data);
    }
    g_list_free(keys);
    return g_string_free(s, FALSE);
}

/* settings.ini, [map]: aggregate_* keys and polygon_<n> = "lat lon;lat lon;…" */
static void agg_load(MapView *mv) {
    if (!mv->settings) mv->settings = settings_load();
    GKeyFile *k = mv->settings;
    mv->agg_radius = g_key_file_has_key(k, "map", "aggregate_radius_m", NULL)
        ? CLAMP(g_key_file_get_double(k, "map", "aggregate_radius_m", NULL), 0.0, 5000.0) : AGG_DEFAULT_RADIUS;
    mv->agg_min_points = g_key_file_has_key(k, "map", "aggregate_min_points", NULL)
        ? (guint)CLAMP(g_key_file_get_integer(k, "map", "aggregate_min_points", NULL), 1, 10000) : AGG_DEFAULT_MIN_POINTS;
    mv->agg_scope = scope_of(g_key_file_get_string(k, "map", "aggregate_scope", NULL));
    agg_list_set(mv, g_key_file_get_string(k, "map", "aggregate_list", NULL));
    polygons_free(mv);
    gint count = g_key_file_get_integer(k, "map", "polygon_count", NULL);
    for (gint i = 0; i < count; i++) {
        gchar *name = g_strdup_printf("polygon_%d", i);
        gchar *text = g_key_file_get_string(k, "map", name, NULL);
        g_free(name);
        if (!text) continue;
        GArray *poly = polygon_parse(text);
        g_free(text);
        if (poly) g_ptr_array_add(mv->polygons, poly);
    }
}

static void agg_store(MapView *mv) {
    GKeyFile *k = mv->settings;
    g_key_file_set_double(k, "map", "aggregate_radius_m", mv->agg_radius);
    g_key_file_set_integer(k, "map", "aggregate_min_points", (gint)mv->agg_min_points);
    g_key_file_set_string(k, "map", "aggregate_scope", scope_text(mv->agg_scope));
    gchar *list = agg_list_text(mv);
    g_key_file_set_string(k, "map", "aggregate_list", list);
    g_free(list);
    for (gint i = 0; i < 1000; i++) {
        gchar *name = g_strdup_printf("polygon_%d", i);
        gboolean had = g_key_file_remove_key(k, "map", name, NULL);
        g_free(name);
        if (!had && i > (gint)mv->polygons->len) break;
    }
    for (guint i = 0; i < mv->polygons->len; i++) {
        gchar *name = g_strdup_printf("polygon_%u", i);
        gchar *text = polygon_text(g_ptr_array_index(mv->polygons, i));
        g_key_file_set_string(k, "map", name, text);
        g_free(text);
        g_free(name);
    }
    g_key_file_set_integer(k, "map", "polygon_count", (gint)mv->polygons->len);
    gchar *error = NULL;
    if (!settings_store(k, &error)) {
        g_warning("cannot save settings: %s", error);
        g_free(error);
    }
}

/* metres per pixel at the current zoom */
static gdouble metres_per_pixel(MapView *mv) {
    return 156543.03392 * cos(CLAMP(mv->center_lat, -85.0, 85.0) * M_PI / 180.0) / (gdouble)(1 << mv->zoom);
}

/* the radius in force: the setting, or AGG_MIN_PX_SEP pixels when that is wider */
static gdouble agg_effective_radius(MapView *mv) {
    if (mv->agg_radius <= 0.0) return 0.0;
    return MAX(mv->agg_radius, AGG_MIN_PX_SEP * metres_per_pixel(mv));
}

/* the clustering radius in pixels that would keep every marker clear of its
 * neighbours: cluster anchors are more than a radius apart, so the widest
 * overlapping pair just needs r_i + r_j + 6. 0 when nothing overlaps.
 * Polygon clusters are left out: their anchor is the area's own, so widening
 * the radius would not move them */
static gdouble agg_overlap_radius_px(MapView *mv, const GPtrArray *clusters) {
    guint k = clusters->len;
    if (k < 2) return 0.0;
    gdouble *px = g_new(gdouble, k), *py = g_new(gdouble, k), *pr = g_new(gdouble, k);
    gdouble rmax = 0.0;
    for (guint i = 0; i < k; i++) {
        GeoCluster *c = g_ptr_array_index(clusters, i);
        mv_ll2px(c->anchor_latitude, c->anchor_longitude, mv->zoom, &px[i], &py[i]);
        pr[i] = c->polygon >= 0 ? -1.0 : cluster_radius(mv, c, NULL);
        if (pr[i] > rmax) rmax = pr[i];
    }
    gdouble need = 0.0;
    if (rmax <= 0.0) { g_free(px); g_free(py); g_free(pr); return 0.0; }
    gdouble cell = 2.0 * rmax + 8.0;
    /* buckets of one marker each: a pair within r_i + r_j + 6 sits in a neighbouring bucket */
    GHashTable *cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, array_unref);
    for (guint i = 0; i < k; i++) {
        if (pr[i] < 0.0) continue;
        gint64 key = ((gint64)(gint)floor(px[i] / cell) << 32) | (gint64)(guint32)(gint)floor(py[i] / cell);
        GArray *a = g_hash_table_lookup(cells, &key);
        if (!a) {
            a = g_array_new(FALSE, FALSE, sizeof(guint));
            g_hash_table_insert(cells, g_memdup(&key, sizeof key), a);
        }
        g_array_append_val(a, i);
    }
    for (guint i = 0; i < k; i++) {
        if (pr[i] < 0.0) continue;
        gdouble cx = floor(px[i] / cell), cy = floor(py[i] / cell);
        for (gint dx = -1; dx <= 1; dx++) for (gint dy = -1; dy <= 1; dy++) {
            gint64 key = ((gint64)(gint)(cx + dx) << 32) | (gint64)(guint32)(gint)(cy + dy);
            GArray *a = g_hash_table_lookup(cells, &key);
            if (!a) continue;
            for (guint t = 0; t < a->len; t++) {
                guint j = g_array_index(a, guint, t);
                if (j <= i) continue;
                gdouble sep = pr[i] + pr[j] + 6.0;
                if (hypot(px[i] - px[j], py[i] - py[j]) < sep) need = MAX(need, sep);
            }
        }
    }
    g_hash_table_destroy(cells);
    g_free(px); g_free(py); g_free(pr);
    return need;
}

/* cluster the current points; cheap enough to redo on every change
 * (120k rows over 7k positions take ~15 ms), so it also follows zoom */
static void agg_recompute(MapView *mv) {
    if (mv->clusters) { g_ptr_array_unref(mv->clusters); mv->clusters = NULL; }
    g_free(mv->members);
    mv->members = NULL;
    mv->clustered_points = 0;
    guint n = mv->points->len;
    if (!n) return;
    GeoPoint *gp = g_new(GeoPoint, n);
    for (guint i = 0; i < n; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        gp[i].latitude = p->latitude;
        gp[i].longitude = p->longitude;
        gp[i].key = p->bssid;
        gp[i].has_level = p->has_level;
        gp[i].level = p->level;
    }
    GeoClusterParams params = { agg_effective_radius(mv), mv->agg_min_points, mv->agg_scope, mv->selected, mv->agg_list, mv->polygons };
    gdouble mpp = metres_per_pixel(mv);
    gint64 t0 = g_get_monotonic_time();
    guint passes = 0;
    for (gint pass = 0; ; pass++) {
        passes++;
        gint *members = NULL;
        mv->agg_draw_radius = params.radius_m;
        mv->clusters = geo_cluster(gp, n, &params, &members);
        mv->members = members;
        if (params.radius_m <= 0.0 || pass >= AGG_SEPARATION_PASSES - 1) break;
        gdouble need_px = agg_overlap_radius_px(mv, mv->clusters);
        if (need_px <= 0.0) break;
        /* markers overlap: widen and cluster again (merging makes markers grow,
         * so the next pass may need a little more) */
        params.radius_m = MAX(need_px * mpp, params.radius_m * 1.1);
        g_ptr_array_unref(mv->clusters);
        mv->clusters = NULL;
        g_free(mv->members);
        mv->members = NULL;
    }
    mv->clustered_points = 0;
    for (guint i = 0; i < n; i++) if (mv->members[i] >= 0) mv->clustered_points++;
    g_free(gp);
    if (g_getenv("WIFI_ATLAS_DEBUG_CLUSTERS"))
        g_print("clustering: %u points -> %u clusters (%u drawn alone), radius %.0f m at zoom %u, %u pass%s, %.0f ms\n",
                n, mv->clusters->len, n - mv->clustered_points, mv->agg_draw_radius, mv->zoom,
                passes, passes == 1 ? "" : "es", (g_get_monotonic_time() - t0) / 1000.0);
}

guint map_view_cluster_count(MapView *mv) { return mv->clusters ? mv->clusters->len : 0; }

guint map_view_unclustered_count(MapView *mv) {
    return mv->points->len - mv->clustered_points;
}

static void draw_polygons(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy) {
    for (guint q = 0; q <= mv->polygons->len; q++) {
        GArray *poly = q < mv->polygons->len ? g_ptr_array_index(mv->polygons, q) : mv->draft;
        if (!poly || poly->len < 2) continue;
        gboolean draft = q == mv->polygons->len;
        cairo_new_path(cr);
        for (guint i = 0; i < poly->len; i++) {
            GeoPt v = g_array_index(poly, GeoPt, i);
            gdouble x, y;
            mv_ll2px(v.latitude, v.longitude, mv->zoom, &x, &y);
            if (i) cairo_line_to(cr, x - ox, y - oy); else cairo_move_to(cr, x - ox, y - oy);
        }
        if (!draft && poly->len >= 3) cairo_close_path(cr);
        if (draft) {
            double dashes[] = { 6.0, 4.0 };
            cairo_set_dash(cr, dashes, 2, 0);
        }
        cairo_set_source_rgba(cr, 0.58, 0.15, 0.72, draft ? 0.9 : 0.8);
        cairo_set_line_width(cr, draft ? 1.6 : 2.0);
        cairo_stroke_preserve(cr);
        cairo_set_dash(cr, NULL, 0, 0);
        if (!draft && poly->len >= 3) {
            cairo_set_source_rgba(cr, 0.70, 0.35, 0.85, 0.10);
            cairo_fill(cr);
        }
        for (guint i = 0; i < poly->len; i++) {
            GeoPt v = g_array_index(poly, GeoPt, i);
            gdouble x, y;
            mv_ll2px(v.latitude, v.longitude, mv->zoom, &x, &y);
            cairo_new_path(cr);
            cairo_arc(cr, x - ox, y - oy, 3, 0, 2.0 * M_PI);
            cairo_set_source_rgb(cr, 0.58, 0.15, 0.72);
            cairo_fill(cr);
        }
    }
}

/* "points", or "points·networks" when the cluster mixes several networks */
static gchar *cluster_label(const GeoCluster *c) {
    return c->networks > 1 && c->networks != c->points
        ? g_strdup_printf("%u·%u", c->points, c->networks) : g_strdup_printf("%u", c->points);
}

/* the label's metrics in the map font (created on demand, never freed
 * before the view: one 1x1 surface) */
static cairo_t *measure_context(MapView *mv) {
    if (!mv->measure) {
        cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
        mv->measure = cairo_create(s);
        cairo_surface_destroy(s);
    }
    cairo_select_font_face(mv->measure, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(mv->measure, 10.5);
    return mv->measure;
}

/* marker radius: grows with the point count and never narrower than its
 * label, whatever the font; @ext (optional) gets the label's metrics */
static gdouble cluster_radius(MapView *mv, const GeoCluster *c, cairo_text_extents_t *ext) {
    gchar *label = cluster_label(c);
    cairo_text_extents_t e;
    cairo_text_extents(measure_context(mv), label, &e);
    g_free(label);
    if (ext) *ext = e;
    return MAX(8.0 + 2.5 * MIN(log2((gdouble)MAX(c->points, 1u)), 4.0), e.width / 2.0 + 5.0);
}

/* one marker per cluster: sized by its point count, coloured by the
 * strongest signal, labelled with the count */
static void draw_clusters(MapView *mv, cairo_t *cr, gdouble ox, gdouble oy) {
    if (!mv->clusters) return;
    gint vw = gtk_widget_get_allocated_width(mv->widget);
    gint vh = gtk_widget_get_allocated_height(mv->widget);
    /* radius clusters first, then the areas' own markers on top of them */
    for (gint stage = 0; stage < 2; stage++)
    for (guint i = 0; i < mv->clusters->len; i++) {
        GeoCluster *c = g_ptr_array_index(mv->clusters, i);
        if ((c->polygon >= 0) != (stage == 1)) continue;
        gdouble x, y;
        mv_ll2px(c->anchor_latitude, c->anchor_longitude, mv->zoom, &x, &y);
        gdouble sx = x - ox, sy = y - oy;
        if (sx < -40 || sy < -40 || sx > vw + 40 || sy > vh + 40) continue;
        gchar *label = cluster_label(c);
        cairo_text_extents_t ext;
        /* the marker grows with the count, and never narrower than its label */
        gdouble r = cluster_radius(mv, c, &ext);
        cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 10.5);
        gdouble cr_, cg, cb;
        signal_color(c->level, c->has_level, &cr_, &cg, &cb);
        /* a new path: the previous label left its anchor point, and an arc
         * would draw a line to it */
        cairo_new_path(cr);
        cairo_arc(cr, sx, sy, r, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, cr_, cg, cb, 0.92);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
        cairo_set_line_width(cr, 1.4);
        cairo_stroke(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_move_to(cr, sx - ext.width / 2.0 - ext.x_bearing, sy + 3.8);
        cairo_show_text(cr, label);
        g_free(label);
    }
}

/* the aggregate popover: radius, minimum size, scope, polygons */
static void agg_popover_destroy(gpointer data, GObject *obj) {
    (void)data;
    MapView *mv = g_object_get_data(obj, "mv");
    if (mv) mv->agg_popover = NULL;
}

static void agg_apply(MapView *mv, gboolean store) {
    if (store) agg_store(mv);
    agg_recompute(mv);
    gtk_widget_queue_draw(mv->widget);
}

static void on_agg_radius_changed(GtkSpinButton *sb, gpointer data) {
    MapView *mv = data;
    mv->agg_radius = gtk_spin_button_get_value(sb);
    agg_apply(mv, TRUE);
}

static void on_agg_min_changed(GtkSpinButton *sb, gpointer data) {
    MapView *mv = data;
    mv->agg_min_points = (guint)gtk_spin_button_get_value_as_int(sb);
    agg_apply(mv, TRUE);
}

static void on_agg_scope_changed(GtkComboBoxText *cb, gpointer data) {
    MapView *mv = data;
    mv->agg_scope = (GeoScope)gtk_combo_box_get_active(GTK_COMBO_BOX(cb));
    agg_apply(mv, TRUE);
}

static void on_agg_list_activated(GtkEntry *e, gpointer data) {
    MapView *mv = data;
    agg_list_set(mv, gtk_entry_get_text(e));
    agg_apply(mv, TRUE);
}

static void on_agg_draw_clicked(GtkButton *b, gpointer data) {
    (void)b;
    MapView *mv = data;
    mv->drawing = TRUE;
    if (mv->draft) g_array_free(mv->draft, TRUE);
    mv->draft = g_array_new(FALSE, FALSE, sizeof(GeoPt));
    if (mv->popover) gtk_widget_hide(mv->popover);
    gtk_widget_queue_draw(mv->widget);
}

static void on_agg_cancel_clicked(GtkButton *b, gpointer data) {
    (void)b;
    MapView *mv = data;
    mv->drawing = FALSE;
    if (mv->draft) g_array_free(mv->draft, TRUE);
    mv->draft = NULL;
    gtk_widget_queue_draw(mv->widget);
}

static void on_agg_remove_last_clicked(GtkButton *b, gpointer data) {
    (void)b;
    MapView *mv = data;
    if (mv->polygons->len) {
        g_ptr_array_remove_index(mv->polygons, mv->polygons->len - 1);
        agg_apply(mv, TRUE);
    }
}

static void on_agg_remove_all_clicked(GtkButton *b, gpointer data) {
    (void)b;
    MapView *mv = data;
    if (mv->polygons->len) {
        polygons_free(mv);
        agg_apply(mv, TRUE);
    }
}

static gboolean on_aggregate_clicked(GtkButton *b, gpointer data) {
    MapView *mv = data;
    if (mv->agg_popover) { gtk_widget_destroy(mv->agg_popover); mv->agg_popover = NULL; }
    if (!mv->settings) agg_load(mv);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 8);

    popover_label(box, "Points this close to each other are drawn as one cluster:");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("Radius (m, 0 = off)"), FALSE, FALSE, 0);
    GtkWidget *radius = gtk_spin_button_new_with_range(0, 500, 5);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(radius), mv->agg_radius);
    g_signal_connect(radius, "value-changed", G_CALLBACK(on_agg_radius_changed), mv);
    gtk_box_pack_start(GTK_BOX(row), radius, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("at least"), FALSE, FALSE, 0);
    GtkWidget *minp = gtk_spin_button_new_with_range(1, 100, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(minp), mv->agg_min_points);
    g_signal_connect(minp, "value-changed", G_CALLBACK(on_agg_min_changed), mv);
    gtk_box_pack_start(GTK_BOX(row), minp, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("points"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);

    GtkWidget *scope = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(scope), "All networks");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(scope), "Selected network only");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(scope), "Listed networks");
    gtk_combo_box_set_active(GTK_COMBO_BOX(scope), (gint)mv->agg_scope);
    g_signal_connect(scope, "changed", G_CALLBACK(on_agg_scope_changed), mv);
    gtk_box_pack_start(GTK_BOX(box), scope, FALSE, FALSE, 0);

    GtkWidget *list = gtk_entry_new();
    gchar *list_text = agg_list_text(mv);
    gtk_entry_set_text(GTK_ENTRY(list), list_text);
    g_free(list_text);
    gtk_entry_set_placeholder_text(GTK_ENTRY(list), "BSSIDs to aggregate, comma separated (scope: listed networks)");
    gtk_widget_set_hexpand(list, TRUE);
    g_signal_connect(list, "activate", G_CALLBACK(on_agg_list_activated), mv);
    gtk_box_pack_start(GTK_BOX(box), list, FALSE, FALSE, 0);

    popover_label(box, "Areas: every in-scope point inside a drawn polygon forms one cluster.");
    GtkWidget *areas = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *draw = gtk_button_new_with_label("Draw area");
    gtk_widget_set_tooltip_text(draw, "Left-click vertices on the map, double-click to finish, right-click to cancel");
    g_signal_connect(draw, "clicked", G_CALLBACK(on_agg_draw_clicked), mv);
    gtk_box_pack_start(GTK_BOX(areas), draw, FALSE, FALSE, 0);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel drawing");
    g_signal_connect(cancel, "clicked", G_CALLBACK(on_agg_cancel_clicked), mv);
    gtk_box_pack_start(GTK_BOX(areas), cancel, FALSE, FALSE, 0);
    GtkWidget *last = gtk_button_new_with_label("Remove last");
    g_signal_connect(last, "clicked", G_CALLBACK(on_agg_remove_last_clicked), mv);
    gtk_box_pack_start(GTK_BOX(areas), last, FALSE, FALSE, 0);
    GtkWidget *all = gtk_button_new_with_label("Remove all");
    g_signal_connect(all, "clicked", G_CALLBACK(on_agg_remove_all_clicked), mv);
    gtk_box_pack_start(GTK_BOX(areas), all, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), areas, FALSE, FALSE, 0);

    if (!mv->clusters) agg_recompute(mv);
    guint nclusters = mv->clusters ? mv->clusters->len : 0;
    gchar *summary = g_strdup_printf("%u area%s · %u cluster%s · %u single point%s",
                                    mv->polygons->len, mv->polygons->len == 1 ? "" : "s",
                                    nclusters, nclusters == 1 ? "" : "s",
                                    map_view_unclustered_count(mv), map_view_unclustered_count(mv) == 1 ? "" : "s");
    popover_label(box, summary);
    g_free(summary);
    if (mv->agg_radius > 0.0 && mv->agg_draw_radius > mv->agg_radius + 0.5) {
        gchar *wide = g_strdup_printf("Radius at this zoom: %.0f m, so that markers stay apart",
                                      mv->agg_draw_radius);
        popover_label(box, wide);
        g_free(wide);
    }
    gchar *path = settings_path();
    gchar *where = g_strdup_printf("Saved in %s (not in the database)", path);
    popover_label(box, where);
    g_free(where);
    g_free(path);

    mv->agg_popover = gtk_popover_new(GTK_WIDGET(b));
    g_object_set_data(G_OBJECT(mv->agg_popover), "mv", mv);
    g_signal_connect(mv->agg_popover, "destroy", G_CALLBACK(agg_popover_destroy), NULL);
    gtk_container_add(GTK_CONTAINER(mv->agg_popover), box);
    gtk_widget_show_all(mv->agg_popover);
    return FALSE;
}

static gboolean open_aggregate_once(gpointer data) {
    GtkWidget *b = *(GtkWidget **)data;
    MapView *mv = g_object_get_data(G_OBJECT(b), "map-view");
    on_aggregate_clicked(GTK_BUTTON(b), mv);
    return G_SOURCE_REMOVE;
}

GtkWidget *map_view_aggregate_button(MapView *mv) {
    g_return_val_if_fail(mv != NULL, NULL);
    GtkWidget *b = gtk_button_new_with_label("Aggregate…");
    gchar *path = settings_path();
    gchar *tip = g_strdup_printf("Merge nearby points into one cluster on the map; radius, scope and areas are saved in %s",
                                path);
    gtk_widget_set_tooltip_text(b, tip);
    g_free(tip);
    g_free(path);
    g_object_set_data(G_OBJECT(b), "map-view", mv);
    g_signal_connect(b, "clicked", G_CALLBACK(on_aggregate_clicked), mv);
    /* $WIFI_ATLAS_MAP_AGGREGATE=1 opens the controls at start (snapshots) */
    if (g_getenv("WIFI_ATLAS_MAP_AGGREGATE")) {
        GtkWidget **holder = g_new(GtkWidget *, 1);
        *holder = b;
        g_timeout_add_full(G_PRIORITY_DEFAULT_IDLE, 900, open_aggregate_once, holder, g_free);
    }
    return b;
}

/* a double-click or Escape ends polygon drawing; returns TRUE when the event
 * was consumed by the drawing mode */
static gboolean drawing_press(MapView *mv, GdkEventButton *ev) {
    if (!mv->drawing) return FALSE;
    if (ev->button == 3) {
        on_agg_cancel_clicked(NULL, mv);
        return TRUE;
    }
    if (ev->button != 1) return FALSE;
    if (ev->type == GDK_2BUTTON_PRESS || ev->type == GDK_DOUBLE_BUTTON_PRESS) {
        if (mv->draft && mv->draft->len >= 3) {
            g_ptr_array_add(mv->polygons, mv->draft);
            mv->draft = NULL;
            agg_apply(mv, TRUE);
        } else {
            on_agg_cancel_clicked(NULL, mv);
        }
        mv->drawing = FALSE;
        return TRUE;
    }
    if (ev->type != GDK_BUTTON_PRESS) return FALSE;
    gdouble cx, cy, lat, lon;
    mv_ll2px(mv->center_lat, mv->center_lon, mv->zoom, &cx, &cy);
    mv_px2ll(cx - gtk_widget_get_allocated_width(mv->widget) / 2.0 + ev->x,
             cy - gtk_widget_get_allocated_height(mv->widget) / 2.0 + ev->y, mv->zoom, &lat, &lon);
    GeoPt v = { lat, lon };
    if (!mv->draft) mv->draft = g_array_new(FALSE, FALSE, sizeof(GeoPt));
    g_array_append_val(mv->draft, v);
    gtk_widget_queue_draw(mv->widget);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* router estimate: Markov/grid localization, learned from corrections   */
/* ------------------------------------------------------------------ */

/* routers.ini: one group per corrected BSSID with the true position and the
 * binned (log-distance, RSSI) statistics of its observations, which the
 * path-loss model is fitted from. */

/* contiguous array of GeoPoint: the selected network's observations */
static GArray *router_observations(MapView *mv, const gchar *bssid) {
    GArray *obs = g_array_new(FALSE, FALSE, sizeof(GeoPoint));
    for (guint i = 0; i < mv->points->len; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        if (g_strcmp0(p->bssid, bssid) == 0) {
            GeoPoint o = { p->latitude, p->longitude, NULL, p->has_level,
                           p->level_avg != 0.0 ? p->level_avg : p->level };
            g_array_append_val(obs, o);
        }
    }
    return obs;
}

/* the path-loss model = all corrected routers' statistics; refitted once */
static void model_load(MapView *mv) {
    GKeyFile *k = routers_load();
    pathloss_defaults(&mv->model);
    gchar **groups = g_key_file_get_groups(k, NULL);
    for (guint i = 0; groups[i]; i++) {
        gchar *bins = g_key_file_get_string(k, groups[i], "bins", NULL);
        if (!bins) continue;
        PathLoss part;
        pathloss_defaults(&part);
        pathloss_bins_parse(&part, bins);
        pathloss_add(&mv->model, &part);
        g_free(bins);
    }
    g_strfreev(groups);
    g_key_file_free(k);
    gboolean fitted = pathloss_fit(&mv->model);
    if (g_getenv("WIFI_ATLAS_DEBUG_MODEL")) {
        gdouble samples = 0;
        for (gint i = 0; i < XBINS; i++) samples += mv->model.bins[i].count;
        g_printerr("router model: %.1f dBm at 1 m, exponent %.2f, spread %.1f dB, %s (%.0f samples)\n",
                   mv->model.a, mv->model.n, mv->model.sigma, fitted ? "fitted from corrections" : "defaults", samples);
    }
    mv->model_fitted = fitted;
    mv->model_dirty = FALSE;
    g_clear_pointer(&mv->est_bssid, g_free);
    mv->est_valid = FALSE;
}

static void estimate_refresh(MapView *mv) {
    if (mv->model_dirty) model_load(mv);
    if (mv->est_bssid && g_strcmp0(mv->est_bssid, mv->selected) == 0) return;
    g_clear_pointer(&mv->est_bssid, g_free);
    mv->est_valid = FALSE;
    if (!mv->selected) return;
    mv->est_bssid = g_strdup(mv->selected);
    GKeyFile *k = routers_load();
    if (g_key_file_has_group(k, mv->selected)) {
        mv->est_corrected = TRUE;
        mv->est.latitude = g_key_file_get_double(k, mv->selected, "lat", NULL);
        mv->est.longitude = g_key_file_get_double(k, mv->selected, "lon", NULL);
        mv->est.confidence = 1.0;
        mv->est_valid = TRUE;
    } else {
        mv->est_corrected = FALSE;
        GArray *obs = router_observations(mv, mv->selected);
        mv->est_valid = obs->len >= 1 && geo_router_estimate((const GeoPoint *)obs->data, obs->len, &mv->model, &mv->est);
        if (g_getenv("WIFI_ATLAS_DEBUG_MODEL"))
            g_printerr("router %s: %u observations -> %s %.6f,%.6f confidence %.2f, spread %.0f m\n",
                       mv->selected, obs->len, mv->est_valid ? "estimate" : "none",
                       mv->est.latitude, mv->est.longitude, mv->est.confidence, mv->est.spread_m);
        obs_free(obs);
    }
    g_key_file_free(k);
}

static gboolean router_position(MapView *mv, gdouble *lat, gdouble *lon, gboolean *corrected) {
    estimate_refresh(mv);
    if (!mv->est_valid) return FALSE;
    *lat = mv->est.latitude;
    *lon = mv->est.longitude;
    *corrected = mv->est_corrected;
    return TRUE;
}

/* the observation statistics of every corrected router that has points in
 * scope; used when a correction is made and on demand (retrain) */
static void correction_statistics(GKeyFile *k, MapView *mv, const gchar *bssid) {
    GArray *obs = router_observations(mv, bssid);
    if (obs->len) {
        PathLoss part;
        pathloss_defaults(&part);
        pathloss_add_observations(&part, (const GeoPoint *)obs->data, obs->len,
                                  g_key_file_get_double(k, bssid, "lat", NULL), g_key_file_get_double(k, bssid, "lon", NULL));
        gchar *bins = pathloss_bins_serialize(&part);
        g_key_file_set_string(k, bssid, "bins", bins);
        g_free(bins);
        g_key_file_set_integer(k, bssid, "samples", (gint)obs->len);
    }
    obs_free(obs);
}

static void set_correction(MapView *mv, gdouble lat, gdouble lon) {
    if (!mv->selected) return;
    GArray *obs = router_observations(mv, mv->selected);
    if (!obs->len) { obs_free(obs); return; }
    obs_free(obs);
    GKeyFile *k = routers_load();
    g_key_file_set_double(k, mv->selected, "lat", lat);
    g_key_file_set_double(k, mv->selected, "lon", lon);
    correction_statistics(k, mv, mv->selected);
    routers_save(k);
    g_key_file_free(k);
    mv->model_dirty = TRUE;
    gtk_widget_queue_draw(mv->widget);
}

static void on_retrain_clicked(GtkButton *b, gpointer data) {
    (void)b;
    MapView *mv = data;
    GKeyFile *k = routers_load();
    gchar **groups = g_key_file_get_groups(k, NULL);
    for (guint i = 0; groups[i]; i++)
        if (g_key_file_has_key(k, groups[i], "lat", NULL)) correction_statistics(k, mv, groups[i]);
    g_strfreev(groups);
    routers_save(k);
    g_key_file_free(k);
    mv->model_dirty = TRUE;
    gtk_widget_queue_draw(mv->widget);
}

/* ------------------------------------------------------------------ */
/* input                                                               */
/* ------------------------------------------------------------------ */

static void set_drag_cursor(GtkWidget *w, gboolean grabbing) {
    GdkWindow *win = gtk_widget_get_window(w);
    if (!win) return;
    GdkCursor *c = gdk_cursor_new_from_name(gtk_widget_get_display(w),
                                            grabbing ? "grabbing" : "grab");
    if (c) { gdk_window_set_cursor(win, c); g_object_unref(c); }
}

static void on_map_realize(GtkWidget *w, gpointer data) {
    (void)data;
    set_drag_cursor(w, FALSE);
}

static gboolean on_map_button_press(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    MapView *mv = data;
    if (drawing_press(mv, ev)) return TRUE;
    if (ev->type != GDK_BUTTON_PRESS) return FALSE;
    if (ev->button == 3 && mv->selected && !is_vehicle(mv, mv->selected)) {
        gdouble cx, cy, lat, lon;
        mv_ll2px(mv->center_lat, mv->center_lon, mv->zoom, &cx, &cy);
        mv_px2ll(cx - gtk_widget_get_allocated_width(w) / 2.0 + ev->x,
                 cy - gtk_widget_get_allocated_height(w) / 2.0 + ev->y,
                 mv->zoom, &lat, &lon);
        set_correction(mv, lat, lon);
        return TRUE;
    }
    if (ev->button != 1) return FALSE;
    /* clicking the attribution opens the ODbL credit page */
    if (ev->x >= mv->attr_x0 && ev->x <= mv->attr_x1 &&
        ev->y >= mv->attr_y0 && ev->y <= mv->attr_y1) {
        gtk_show_uri_on_window(GTK_WINDOW(gtk_widget_get_toplevel(w)),
                               "https://www.openstreetmap.org/copyright",
                               ev->time, NULL);
        return TRUE;
    }
    mv->dragging = TRUE;
    mv->press_x = ev->x;
    mv->press_y = ev->y;
    mv->drag_x = ev->x;
    mv->drag_y = ev->y;
    set_drag_cursor(w, TRUE);
    return TRUE;
}

static gboolean on_map_button_release(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    MapView *mv = data;
    if (mv->drawing) return FALSE;
    if (ev->button != 1) return FALSE;
    if (mv->dragging) {
        mv->dragging = FALSE;
        set_drag_cursor(w, FALSE);
        /* a press that did not move is a click, not a pan */
        if (hypot(ev->x - mv->press_x, ev->y - mv->press_y) < 5)
            show_popover(mv, ev->x, ev->y);
    }
    return TRUE;
}

static gboolean on_map_motion(GtkWidget *w, GdkEventMotion *ev, gpointer data) {
    MapView *mv = data;
    if (mv->drawing) return FALSE;
    if (!mv->dragging) return FALSE;
    gdouble dx = ev->x - mv->drag_x;
    gdouble dy = ev->y - mv->drag_y;
    mv->drag_x = ev->x;
    mv->drag_y = ev->y;
    if (dx == 0 && dy == 0) return TRUE;

    gdouble cx, cy;
    mv_ll2px(mv->center_lat, mv->center_lon, mv->zoom, &cx, &cy);
    cx -= dx;
    cy -= dy;
    mv_px2ll(cx, cy, mv->zoom, &mv->center_lat, &mv->center_lon);
    while (mv->center_lon > 180.0) mv->center_lon -= 360.0;
    while (mv->center_lon < -180.0) mv->center_lon += 360.0;
    mv->center_lat = CLAMP(mv->center_lat, -MAX_LAT, MAX_LAT);
    gtk_widget_queue_draw(w);
    return TRUE;
}

static gboolean on_map_scroll(GtkWidget *w, GdkEventScroll *ev, gpointer data) {
    MapView *mv = data;
    gint dz = 0;
    if (ev->direction == GDK_SCROLL_SMOOTH) {
        if (ev->delta_y < -0.01) dz = 1;
        else if (ev->delta_y > 0.01) dz = -1;
    } else if (ev->direction == GDK_SCROLL_UP) {
        dz = 1;
    } else if (ev->direction == GDK_SCROLL_DOWN) {
        dz = -1;
    }
    if (!dz) return FALSE;

    gint nz = CLAMP(mv->zoom + dz, ZMIN, ZMAX);
    if (nz == mv->zoom) return TRUE;

    gint W = gtk_widget_get_allocated_width(w);
    gint H = gtk_widget_get_allocated_height(w);
    if (mv->agg_radius > 0.0) agg_recompute(mv);   /* the pixel separation rule follows zoom */
    /* keep the geographic point under the pointer fixed on screen */
    gdouble cx, cy;
    mv_ll2px(mv->center_lat, mv->center_lon, mv->zoom, &cx, &cy);
    gdouble ox = cx - W / 2.0, oy = cy - H / 2.0;
    gdouble glat, glon;
    mv_px2ll(ox + ev->x, oy + ev->y, mv->zoom, &glat, &glon);

    mv->zoom = nz;
    gdouble nx, ny;
    mv_ll2px(glat, glon, nz, &nx, &ny);
    mv_px2ll(nx - ev->x + W / 2.0, ny - ev->y + H / 2.0, nz,
             &mv->center_lat, &mv->center_lon);
    gtk_widget_queue_draw(w);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

GtkWidget *map_view_new(MapView **out) {
    static gboolean curl_ready = FALSE;
    if (!curl_ready) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        curl_ready = TRUE;
    }

    MapView *mv = g_new0(MapView, 1);
    g_mutex_init(&mv->lock);
    g_cond_init(&mv->cond);
    mv->queue = g_queue_new();
    mv->workers = g_ptr_array_new();
    mv->tiles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, tile_entry_free);
    mv->inflight = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    mv->points = g_ptr_array_new_with_free_func(map_point_free);
    mv->notes = g_ptr_array_new_with_free_func(map_note_free);
    mv->zoom = 3;
    mv->attr_x0 = mv->attr_y0 = mv->attr_x1 = mv->attr_y1 = -1;
    agg_load(mv);
    pathloss_defaults(&mv->model);
    mv->model_dirty = TRUE;

    const gchar *url = g_getenv("WIFI_ATLAS_TILE_URL");
    mv->url_template = (url && *url) ? g_strdup(url) : g_strdup(DEFAULT_TILE_URL);
    const gchar *attr = g_getenv("WIFI_ATLAS_TILE_ATTRIBUTION");
    mv->attribution = (attr && *attr) ? g_strdup(attr) : g_strdup(DEFAULT_ATTRIBUTION);
    mv->source_label = derive_source_label(mv->url_template);

    gchar *slug = g_strdup_printf("%08x", fnv32(mv->url_template));
    mv->cache_dir = g_build_filename(g_get_user_cache_dir(),
                                     "wifi-report-atlas", "tiles", slug, NULL);
    g_mkdir_with_parents(mv->cache_dir, 0755);
    g_free(slug);

    for (guint i = 0; i < TILE_WORKERS; i++)
        g_ptr_array_add(mv->workers,
                        g_thread_new("wifi-map-tile", tile_worker, mv));

    GtkWidget *area = gtk_drawing_area_new();
    gtk_widget_add_events(area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK |
                                GDK_SMOOTH_SCROLL_MASK);
    mv->widget = area;
    g_signal_connect(area, "draw", G_CALLBACK(on_map_draw), mv);
    g_signal_connect(area, "realize", G_CALLBACK(on_map_realize), mv);
    g_signal_connect(area, "button-press-event", G_CALLBACK(on_map_button_press), mv);
    g_signal_connect(area, "button-release-event", G_CALLBACK(on_map_button_release), mv);
    g_signal_connect(area, "motion-notify-event", G_CALLBACK(on_map_motion), mv);
    g_signal_connect(area, "scroll-event", G_CALLBACK(on_map_scroll), mv);

    if (out) *out = mv;
    return area;
}

static gint cmp_point_time(gconstpointer a, gconstpointer b) {
    const MapPoint *x = *(MapPoint *const *)a;
    const MapPoint *y = *(MapPoint *const *)b;
    gint64 ta = x->timestamp_ms ? x->timestamp_ms : G_MAXINT64;
    gint64 tb = y->timestamp_ms ? y->timestamp_ms : G_MAXINT64;
    if (ta < tb) return -1;
    if (ta > tb) return 1;
    return 0;
}

void map_view_set_points(MapView *mv, GPtrArray *points, GPtrArray *notes) {
    if (mv->points) g_ptr_array_free(mv->points, TRUE);
    if (mv->notes) g_ptr_array_free(mv->notes, TRUE);
    mv->points = points ? points : g_ptr_array_new_with_free_func(map_point_free);
    mv->notes = notes ? notes : g_ptr_array_new_with_free_func(map_note_free);
    g_ptr_array_sort(mv->points, cmp_point_time);
    agg_recompute(mv);
    g_clear_pointer(&mv->est_bssid, g_free);
    mv->est_valid = FALSE;

    if (!mv->fitted_once && (mv->points->len || mv->notes->len)) {
        gint W = gtk_widget_get_allocated_width(mv->widget);
        gint H = gtk_widget_get_allocated_height(mv->widget);
        if (W >= 50 && H >= 50) {       /* retry on the next rebuild otherwise */
            map_view_fit(mv);
            /* $WIFI_ATLAS_MAP_VIEW="lat,lon,zoom": a fixed view (snapshots, tests) */
            const gchar *view = g_getenv("WIFI_ATLAS_MAP_VIEW");
            gdouble lat, lon;
            gint zoom;
            if (view && sscanf(view, " %lf , %lf , %d", &lat, &lon, &zoom) == 3) {
                mv->center_lat = CLAMP(lat, -MAX_LAT, MAX_LAT);
                mv->center_lon = lon;
                mv->zoom = CLAMP(zoom, ZMIN, ZMAX);
            }
            agg_recompute(mv);
            mv->fitted_once = TRUE;
        }
    }
    /* $WIFI_ATLAS_MAP_SELECT=<bssid>: start with a network selected */
    if (!mv->selected && mv->points->len) {
        const gchar *pick = g_getenv("WIFI_ATLAS_MAP_SELECT");
        if (pick && *pick) {
            for (guint i = 0; i < mv->points->len && !mv->selected; i++)
                if (g_strcmp0(((MapPoint *)g_ptr_array_index(mv->points, i))->bssid, pick) == 0) mv->selected = g_strdup(pick);
            if (mv->selected && mv->agg_scope == GEO_SCOPE_SELECTED) agg_recompute(mv);
        }
    }
    gtk_widget_queue_draw(mv->widget);
}

void map_view_fit(MapView *mv) {
    gdouble min_lat = 90, max_lat = -90, min_lon = 180, max_lon = -180;
    guint n = 0;

    for (guint i = 0; i < mv->points->len; i++) {
        MapPoint *p = g_ptr_array_index(mv->points, i);
        min_lat = MIN(min_lat, p->latitude); max_lat = MAX(max_lat, p->latitude);
        min_lon = MIN(min_lon, p->longitude); max_lon = MAX(max_lon, p->longitude);
        n++;
    }
    for (guint i = 0; i < mv->notes->len; i++) {
        MapNote *note = g_ptr_array_index(mv->notes, i);
        min_lat = MIN(min_lat, note->latitude); max_lat = MAX(max_lat, note->latitude);
        min_lon = MIN(min_lon, note->longitude); max_lon = MAX(max_lon, note->longitude);
        n++;
    }
    if (!n) return;

    gint W = gtk_widget_get_allocated_width(mv->widget);
    gint H = gtk_widget_get_allocated_height(mv->widget);
    gint z = mv_fit_zoom(min_lat, min_lon, max_lat, max_lon, W, H);
    if (z < 0) return;
    mv->zoom = z;

    gdouble ax, ay, bx, by;
    mv_ll2px(max_lat, min_lon, z, &ax, &ay);
    mv_ll2px(min_lat, max_lon, z, &bx, &by);
    mv_px2ll((ax + bx) / 2.0, (ay + by) / 2.0, z, &mv->center_lat, &mv->center_lon);
    if (mv->agg_radius > 0.0) agg_recompute(mv);
    gtk_widget_queue_draw(mv->widget);
}

void map_view_zoom(MapView *mv, gint delta) {
    mv->zoom = CLAMP(mv->zoom + delta, ZMIN, ZMAX);
    if (mv->agg_radius > 0.0) agg_recompute(mv);
    gtk_widget_queue_draw(mv->widget);
}

void map_view_refresh(MapView *mv) {
    gtk_widget_queue_draw(mv->widget);
}

guint map_view_point_count(MapView *mv) { return mv->points->len; }
guint map_view_note_count(MapView *mv) { return mv->notes->len; }

void map_view_free(MapView *mv) {
    if (!mv) return;

    g_mutex_lock(&mv->lock);
    mv->quit = TRUE;
    g_cond_broadcast(&mv->cond);
    g_mutex_unlock(&mv->lock);

    if (mv->workers) {
        for (guint i = 0; i < mv->workers->len; i++)
            g_thread_join(g_ptr_array_index(mv->workers, i));
        g_ptr_array_free(mv->workers, TRUE);
    }
    gpointer job;
    while ((job = g_queue_pop_head(mv->queue)) != NULL) g_free(job);
    g_queue_free(mv->queue);
    g_hash_table_destroy(mv->tiles);
    g_hash_table_destroy(mv->inflight);
    g_ptr_array_free(mv->points, TRUE);
    g_ptr_array_free(mv->notes, TRUE);
    if (mv->manual_vehicle) g_hash_table_destroy(mv->manual_vehicle);
    if (mv->settings) g_key_file_free(mv->settings);
    if (mv->polygons) g_ptr_array_unref(mv->polygons);
    if (mv->clusters) g_ptr_array_unref(mv->clusters);
    g_free(mv->members);
    if (mv->measure) cairo_destroy(mv->measure);
    if (mv->draft) g_array_free(mv->draft, TRUE);
    if (mv->agg_list) g_hash_table_unref(mv->agg_list);
    g_free(mv->est_bssid);
    g_free(mv->url_template);
    g_free(mv->attribution);
    g_free(mv->source_label);
    g_free(mv->cache_dir);
    g_free(mv->selected);
    g_mutex_clear(&mv->lock);
    g_cond_clear(&mv->cond);
    g_free(mv);
}
