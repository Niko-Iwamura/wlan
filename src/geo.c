/*
 * Wi-Fi Report Atlas — geographic algorithms (implementation).
 */
#include "geo.h"
#include <glib/gstdio.h>

#include <math.h>
#include <string.h>

#define GEO_PI 3.14159265358979323846
#define M_PER_DEG_LAT 110574.0

/* ------------------------------------------------------------------ */
/* local metric projection: x east, y north, metres                    */
/* ------------------------------------------------------------------ */

typedef struct { gdouble lat0, lon0, kx, ky; } Proj;

static void proj_init(Proj *p, gdouble lat0, gdouble lon0) {
    p->lat0 = lat0;
    p->lon0 = lon0;
    p->kx = 111320.0 * cos(lat0 * GEO_PI / 180.0);
    p->ky = M_PER_DEG_LAT;
}

static void proj_xy(const Proj *p, gdouble lat, gdouble lon, gdouble *x, gdouble *y) {
    *x = (lon - p->lon0) * p->kx;
    *y = (lat - p->lat0) * p->ky;
}

static void proj_ll(const Proj *p, gdouble x, gdouble y, gdouble *lat, gdouble *lon) {
    *lat = p->lat0 + y / p->ky;
    *lon = p->lon0 + x / p->kx;
}

gdouble geo_distance_m(gdouble lat1, gdouble lon1, gdouble lat2, gdouble lon2) {
    gdouble dlat = (lat2 - lat1) * GEO_PI / 180.0;
    gdouble dlon = (lon2 - lon1) * GEO_PI / 180.0;
    gdouble a = sin(dlat / 2) * sin(dlat / 2) +
               cos(lat1 * GEO_PI / 180.0) * cos(lat2 * GEO_PI / 180.0) * sin(dlon / 2) * sin(dlon / 2);
    return 6371000.0 * 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
}

gdouble geo_log_distance(gdouble lat1, gdouble lon1, gdouble lat2, gdouble lon2) {
    return -10.0 * log10(MAX(geo_distance_m(lat1, lon1, lat2, lon2), 1.0));
}

/* ------------------------------------------------------------------ */
/* settings                                                            */
/* ------------------------------------------------------------------ */

gchar *settings_path(void) {
    const gchar *env = g_getenv("WIFI_ATLAS_SETTINGS");
    if (env && *env) return g_strdup(env);
    return g_build_filename(g_get_user_config_dir(), "wifi-report-atlas", "settings.ini", NULL);
}

GKeyFile *settings_load(void) {
    GKeyFile *kf = g_key_file_new();
    gchar *path = settings_path();
    g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
    g_free(path);
    return kf;
}

gboolean settings_store(GKeyFile *kf, gchar **error) {
    gchar *path = settings_path(), *dir = g_path_get_dirname(path);
    GError *e = NULL;
    g_mkdir_with_parents(dir, 0700);
    gboolean ok = g_key_file_save_to_file(kf, path, &e);
    if (!ok && error) *error = g_strdup(e ? e->message : "cannot save settings");
    if (e) g_error_free(e);
    g_free(dir);
    g_free(path);
    return ok;
}

/* ------------------------------------------------------------------ */
/* clustering                                                          */
/* ------------------------------------------------------------------ */

gboolean geo_point_in_polygon(gdouble lat, gdouble lon, const GArray *poly) {
    if (!poly || poly->len < 3) return FALSE;
    gboolean inside = FALSE;
    for (guint i = 0, j = poly->len - 1; i < poly->len; j = i++) {
        GeoPt a = g_array_index(poly, GeoPt, i), b = g_array_index(poly, GeoPt, j);
        if ((a.latitude > lat) != (b.latitude > lat) &&
            lon < (b.longitude - a.longitude) * (lat - a.latitude) / (b.latitude - a.latitude) + a.longitude)
            inside = !inside;
    }
    return inside;
}

/* one distinct position among the in-scope input points */
typedef struct { gdouble lat, lon; } PosKey;

typedef struct {
    PosKey k;
    guint idx;               /* index into the positions array */
    gdouble x, y;
    gboolean has_level;
    gdouble level;          /* strongest observation here */
    gint cluster;           /* running cluster index, -1 = none / dissolved */
} Pos;

/* a running cluster: positions are folded into running sums */
typedef struct {
    gdouble sum_x, sum_y;
    guint count;
    gint polygon;           /* -1 = radius cluster */
    gdouble lead_x, lead_y; /* radius clusters: the position that started it */
    gint cx, cy;            /* grid cell of the leader, where it is registered */
    gboolean dissolved;     /* too small: its points are drawn one by one */
    guint out;               /* index in the output array */
} Cl;

static guint pos_hash(gconstpointer p) {
    const PosKey *k = p;
    return (guint)(g_double_hash(&k->lat) * 31u + g_double_hash(&k->lon));
}

static gboolean pos_equal(gconstpointer a, gconstpointer b) {
    const PosKey *x = a, *y = b;
    return x->lat == y->lat && x->lon == y->lon;
}

static gint cmp_pos_xy(gconstpointer a, gconstpointer b, gpointer data) {
    Pos *const *base = data;   /* GPtrArray->pdata: array of Pos* */
    const Pos *p = base[*(const gint *)a], *q = base[*(const gint *)b];
    if (p->y != q->y) return p->y < q->y ? -1 : 1;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    return 0;
}

/* grid of radius-sized cells listing the clusters whose leader lies in them */
static guint64 cell_key(gint cx, gint cy) {
    return ((guint64)(guint)cx << 32) | (guint64)(guint)cy;
}

static GArray *cell_list(GHashTable *cells, gint cx, gint cy, gboolean create) {
    guint64 key = cell_key(cx, cy);
    GArray *list = g_hash_table_lookup(cells, &key);
    if (!list && create) {
        list = g_array_new(FALSE, FALSE, sizeof(gint));
        g_hash_table_insert(cells, g_memdup(&key, sizeof key), list);
    }
    return list;
}

static void array_unref(gpointer a) { g_array_free((GArray *)a, TRUE); }

static void cell_add(GHashTable *cells, gint cx, gint cy, gint idx) {
    g_array_append_val(cell_list(cells, cx, cy, TRUE), idx);
}

GPtrArray *geo_cluster(const GeoPoint *pts, guint n, const GeoClusterParams *p, gint **members) {
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    if (members) *members = g_new(gint, n ? n : 1);
    if (members) for (guint i = 0; i < n; i++) (*members)[i] = -1;
    if (!n || !pts) return out;

    const gchar *selected = p->selected ? p->selected : "";
    GPtrArray *positions = g_ptr_array_new_with_free_func(g_free);
    GHashTable *index = g_hash_table_new_full(pos_hash, pos_equal, NULL, NULL);
    GArray *inputs = g_array_new(FALSE, FALSE, sizeof(gint));   /* position index per in-scope input, else -1 */

    /* scope filter + dedup: one record per distinct position */
    for (guint i = 0; i < n; i++) {
        const GeoPoint *q = &pts[i];
        gboolean in = FALSE;
        switch (p->scope) {
        case GEO_SCOPE_ALL: in = TRUE; break;
        case GEO_SCOPE_SELECTED: in = q->key && *q->key && g_strcmp0(q->key, selected) == 0; break;
        case GEO_SCOPE_LIST: in = q->key && *q->key && p->list && g_hash_table_contains(p->list, q->key); break;
        }
        if (!in) { gint none = -1; g_array_append_val(inputs, none); continue; }
        PosKey k = { q->latitude, q->longitude };
        Pos *pos = g_hash_table_lookup(index, &k);
        if (!pos) {
            pos = g_new0(Pos, 1);
            pos->k = k;
            pos->idx = positions->len;
            pos->cluster = -1;
            g_ptr_array_add(positions, pos);
            g_hash_table_insert(index, &pos->k, pos);
        }
        if (q->has_level && (!pos->has_level || q->level > pos->level)) { pos->has_level = TRUE; pos->level = q->level; }
        gint pi = (gint)pos->idx;
        g_array_append_val(inputs, pi);
    }
    g_hash_table_destroy(index);
    guint np = positions->len;
    if (!np) { g_array_free(inputs, TRUE); g_ptr_array_free(positions, TRUE); return out; }

    /* metric projection around the mean position */
    gdouble mlat = 0, mlon = 0;
    for (guint i = 0; i < np; i++) {
        const Pos *pos = g_ptr_array_index(positions, i);
        mlat += pos->k.lat; mlon += pos->k.lon;
    }
    Proj pr;
    proj_init(&pr, mlat / np, mlon / np);
    for (guint i = 0; i < np; i++) {
        Pos *pos = g_ptr_array_index(positions, i);
        proj_xy(&pr, pos->k.lat, pos->k.lon, &pos->x, &pos->y);
    }

    GPtrArray *clusters = g_ptr_array_new_with_free_func(g_free);
    guint npoly = p->polygons ? p->polygons->len : 0;

    /* polygons: every in-scope position inside one belongs to that polygon's cluster */
    for (guint q = 0; q < npoly; q++) {
        GArray *poly = g_ptr_array_index(p->polygons, q);
        Cl *cl = NULL;
        for (guint i = 0; i < np; i++) {
            Pos *pos = g_ptr_array_index(positions, i);
            if (pos->cluster >= 0 || !geo_point_in_polygon(pos->k.lat, pos->k.lon, poly)) continue;
            if (!cl) {
                cl = g_new0(Cl, 1);
                cl->polygon = (gint)q;
                g_ptr_array_add(clusters, cl);
            }
            pos->cluster = (gint)clusters->len - 1;
            cl->sum_x += pos->x;
            cl->sum_y += pos->y;
            cl->count++;
        }
    }

    /* radius clustering: greedy leader with a grid of radius-sized cells. A
     * point joins the nearest leader within the radius, else starts a new
     * cluster. Leaders are pairwise farther apart than the radius by
     * construction, which is what keeps the markers drawn on them apart */
    if (p->radius_m > 0.0) {
        GArray *order = g_array_new(FALSE, FALSE, sizeof(gint));
        for (guint i = 0; i < np; i++) {
            const Pos *pos = g_ptr_array_index(positions, i);
            if (pos->cluster < 0) g_array_append_val(order, i);
        }
        g_array_sort_with_data(order, cmp_pos_xy, positions->pdata);

        GHashTable *cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, array_unref);
        gdouble cell = p->radius_m, radius2 = p->radius_m * p->radius_m;
        for (guint oi = 0; oi < order->len; oi++) {
            Pos *pos = g_ptr_array_index(positions, g_array_index(order, gint, oi));
            gint cx = (gint)floor(pos->x / cell), cy = (gint)floor(pos->y / cell);
            Cl *best = NULL;
            gint best_idx = -1;
            gdouble best_d = radius2;
            for (gint dy = -1; dy <= 1; dy++) {
                for (gint dx = -1; dx <= 1; dx++) {
                    GArray *list = cell_list(cells, cx + dx, cy + dy, FALSE);
                    if (!list) continue;
                    for (guint k = 0; k < list->len; k++) {
                        gint ci = g_array_index(list, gint, k);
                        Cl *cl = g_ptr_array_index(clusters, ci);
                        gdouble dx_ = cl->lead_x - pos->x, dy_ = cl->lead_y - pos->y;
                        gdouble d = dx_ * dx_ + dy_ * dy_;
                        if (d <= best_d) { best_d = d; best = cl; best_idx = ci; }
                    }
                }
            }
            if (best) {
                pos->cluster = best_idx;
                best->sum_x += pos->x;
                best->sum_y += pos->y;
                best->count++;
            } else {
                Cl *cl = g_new0(Cl, 1);
                cl->polygon = -1;
                cl->lead_x = cl->sum_x = pos->x;
                cl->lead_y = cl->sum_y = pos->y;
                cl->count = 1;
                cl->cx = cx;
                cl->cy = cy;
                g_ptr_array_add(clusters, cl);
                pos->cluster = (gint)clusters->len - 1;
                cell_add(cells, cx, cy, pos->cluster);
            }
        }
        g_hash_table_destroy(cells);
        g_array_free(order, TRUE);
    }

    /* small radius clusters dissolve; the others get an output slot */
    for (guint c = 0; c < clusters->len; c++) {
        Cl *cl = g_ptr_array_index(clusters, c);
        if (cl->polygon < 0 && cl->count < MAX(p->min_points, 1u)) cl->dissolved = TRUE;
    }
    for (guint i = 0; i < np; i++) {
        Pos *pos = g_ptr_array_index(positions, i);
        if (pos->cluster >= 0 && ((Cl *)g_ptr_array_index(clusters, pos->cluster))->dissolved) pos->cluster = -1;
    }
    GHashTable **keys = g_new0(GHashTable *, clusters->len + 1);
    for (guint c = 0; c < clusters->len; c++) {
        Cl *cl = g_ptr_array_index(clusters, c);
        cl->out = G_MAXUINT;
        if (cl->dissolved) continue;
        GeoCluster *gc = g_new0(GeoCluster, 1);
        proj_ll(&pr, cl->sum_x / cl->count, cl->sum_y / cl->count, &gc->latitude, &gc->longitude);
        if (cl->polygon >= 0) {
            gc->anchor_latitude = gc->latitude; gc->anchor_longitude = gc->longitude;
        } else {
            proj_ll(&pr, cl->lead_x, cl->lead_y, &gc->anchor_latitude, &gc->anchor_longitude);
        }
        gc->points = cl->count;
        gc->polygon = cl->polygon;
        gc->has_level = FALSE;
        cl->out = out->len;
        keys[cl->out] = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_ptr_array_add(out, gc);
    }
    /* member pass: spread, strongest level, networks, per-input membership */
    for (guint i = 0; i < n; i++) {
        gint pi = g_array_index(inputs, gint, i);
        if (pi < 0) continue;
        Pos *pos = g_ptr_array_index(positions, pi);
        if (pos->cluster < 0) continue;
        Cl *cl = g_ptr_array_index(clusters, pos->cluster);
        if (cl->dissolved) continue;
        GeoCluster *gc = g_ptr_array_index(out, cl->out);
        gdouble mx = cl->sum_x / cl->count, my = cl->sum_y / cl->count;
        gc->spread_m = MAX(gc->spread_m, hypot(pos->x - mx, pos->y - my));
        if (pos->has_level && (!gc->has_level || pos->level > gc->level)) { gc->has_level = TRUE; gc->level = pos->level; }
        const gchar *key = pts[i].key ? pts[i].key : "";
        if (g_hash_table_add(keys[cl->out], g_strdup(key))) gc->networks++;
        if (members) (*members)[i] = (gint)cl->out;
    }
    for (guint c = 0; c < out->len; c++) g_hash_table_destroy(keys[c]);
    g_free(keys);
    g_ptr_array_free(clusters, TRUE);
    g_ptr_array_free(positions, TRUE);
    g_array_free(inputs, TRUE);
    return out;
}

/* ------------------------------------------------------------------ */
/* path-loss learning                                                  */
/* ------------------------------------------------------------------ */

static gint xbin_of(gdouble x) {
    gint i = (gint)floor((x - XBIN_MIN) / XBIN_W);
    return CLAMP(i, 0, XBINS - 1);
}

static gdouble xbin_centre(gint i) {
    return XBIN_MIN + (i + 0.5) * XBIN_W;
}

/* fall back to the textbook parameters, keeping every sample */
static void pathloss_use_defaults(PathLoss *m) {
    m->a = -50.0;
    m->n = 3.0;
    m->sigma = 8.0;
}

/* zeroed bins + textbook values (used until corrections say otherwise) */
void pathloss_defaults(PathLoss *m) {
    memset(m, 0, sizeof *m);
    pathloss_use_defaults(m);
}

void pathloss_observe(PathLoss *m, gdouble x, gdouble y) {
    XBin *b = &m->bins[xbin_of(x)];
    b->count += 1;
    b->sum_y += y;
    b->sum_yy += y * y;
    if (b->count == 1 || y < b->min_y) b->min_y = y;
}

void pathloss_unobserve(PathLoss *m, gdouble x, gdouble y) {
    XBin *b = &m->bins[xbin_of(x)];
    if (b->count <= 0) return;
    b->count -= 1;
    b->sum_y -= y;
    b->sum_yy -= y * y;
    /* the bin minimum cannot be un-done exactly; refit uses the weakest
     * level only as a threshold, so a stale minimum is harmless */
}

void pathloss_add_observations(PathLoss *m, const GeoPoint *obs, guint n, gdouble lat, gdouble lon) {
    for (guint i = 0; i < n; i++)
        if (obs[i].has_level) pathloss_observe(m, geo_log_distance(obs[i].latitude, obs[i].longitude, lat, lon), obs[i].level);
}

void pathloss_remove_observations(PathLoss *m, const GeoPoint *obs, guint n, gdouble lat, gdouble lon) {
    for (guint i = 0; i < n; i++)
        if (obs[i].has_level) pathloss_unobserve(m, geo_log_distance(obs[i].latitude, obs[i].longitude, lat, lon), obs[i].level);
}

void pathloss_add(PathLoss *acc, const PathLoss *part) {
    for (gint i = 0; i < XBINS; i++) {
        const XBin *p = &part->bins[i];
        if (p->count <= 0) continue;
        XBin *b = &acc->bins[i];
        b->sum_y += p->sum_y;
        b->sum_yy += p->sum_yy;
        if (b->count <= 0 || p->min_y < b->min_y) b->min_y = p->min_y;
        b->count += p->count;
    }
}

void pathloss_sub(PathLoss *acc, const PathLoss *part) {
    for (gint i = 0; i < XBINS; i++) {
        const XBin *p = &part->bins[i];
        XBin *b = &acc->bins[i];
        if (p->count <= 0 || b->count <= 0) continue;
        b->sum_y -= p->sum_y;
        b->sum_yy -= p->sum_yy;
        b->count = MAX(0.0, b->count - p->count);
    }
}

/* one least-squares pass over the bins selected by @keep */
static gboolean fit_bins(const PathLoss *m, const gboolean *keep, gdouble *a, gdouble *n, gdouble *sigma) {
    gdouble s = 0, sx = 0, sxx = 0, sy = 0, sxy = 0, syy = 0;
    for (gint i = 0; i < XBINS; i++) {
        const XBin *b = &m->bins[i];
        if (b->count <= 0 || (keep && !keep[i])) continue;
        gdouble x = xbin_centre(i);
        s += b->count; sx += b->count * x; sxx += b->count * x * x;
        sy += b->sum_y; sxy += x * b->sum_y; syy += b->sum_yy;
    }
    if (s < 1.0) return FALSE;
    gdouble det = s * sxx - sx * sx;
    if (fabs(det) < 1e-9) return FALSE;
    *a = (sxx * sy - sx * sxy) / det;
    *n = (s * sxy - sx * sy) / det;
    gdouble var = (syy - *a * sy - *n * sxy) / s;
    *sigma = CLAMP(sqrt(MAX(var, 1.0)), 2.0, 20.0);
    return isfinite(*a) && isfinite(*n);
}

gboolean pathloss_fit(PathLoss *m) {
    gdouble total = 0;
    for (gint i = 0; i < XBINS; i++) total += m->bins[i].count;
    if (total < 30) { pathloss_use_defaults(m); return FALSE; }
    gdouble a, n, sigma;
    if (!fit_bins(m, NULL, &a, &n, &sigma) || n < 1.0 || n > 6.0 || a < -120.0 || a > 0.0) {
        pathloss_use_defaults(m);
        return FALSE;
    }
    /* the weakest level ever observed stands in for the detection threshold */
    gdouble lmin = 0;
    for (gint i = 0; i < XBINS; i++)
        if (m->bins[i].count > 0 && (lmin == 0 || m->bins[i].min_y < lmin)) lmin = m->bins[i].min_y;
    for (gint pass = 0; pass < 2; pass++) {
        gboolean keep[XBINS];
        for (gint i = 0; i < XBINS; i++) keep[i] = a + n * xbin_centre(i) > lmin + 2.0 * sigma;
        gdouble a2, n2, s2;
        if (!fit_bins(m, keep, &a2, &n2, &s2) || n2 < 1.0 || n2 > 6.0) break;
        a = a2; n = n2; sigma = s2;
    }
    m->a = a;
    m->n = n;
    m->sigma = sigma;
    return TRUE;
}

gchar *pathloss_bins_serialize(const PathLoss *m) {
    GString *s = g_string_new("");
    for (gint i = 0; i < XBINS; i++) {
        const XBin *b = &m->bins[i];
        if (b->count <= 0) continue;
        if (s->len) g_string_append_c(s, ';');
        g_string_append_printf(s, "%d:%g:%.2f:%.1f:%.1f", i, b->count, b->sum_y, b->sum_yy, b->min_y);
    }
    return g_string_free(s, FALSE);
}

void pathloss_bins_parse(PathLoss *m, const gchar *text) {
    for (gint i = 0; i < XBINS; i++) memset(&m->bins[i], 0, sizeof(XBin));
    if (!text) return;
    gchar **parts = g_strsplit(text, ";", -1);
    for (guint i = 0; parts[i]; i++) {
        if (!*parts[i]) continue;
        gint idx = 0;
        gdouble count = 0, sum_y = 0, sum_yy = 0, min_y = 0;
        if (sscanf(parts[i], "%d:%lf:%lf:%lf:%lf", &idx, &count, &sum_y, &sum_yy, &min_y) == 5 &&
            idx >= 0 && idx < XBINS && count > 0) {
            m->bins[idx].count = count;
            m->bins[idx].sum_y = sum_y;
            m->bins[idx].sum_yy = sum_yy;
            m->bins[idx].min_y = min_y;
        }
    }
    g_strfreev(parts);
}

/* ------------------------------------------------------------------ */
/* router localization                                                 */
/* ------------------------------------------------------------------ */

#define RLOC_MAX_OBS 256
#define RLOC_KEEP_STRONG 128
#define RLOC_CELLS_SIDE 160

typedef struct { gdouble x, y, level; } MObs;

/* strongest first; ties broken by position, so the sample does not depend on
 * the order the observations arrive in */
static gint cmp_level_desc(gconstpointer a, gconstpointer b, gpointer data) {
    const GeoPoint *base = data;   /* typed: arithmetic on a void pointer counts bytes */
    const GeoPoint *p = base + *(const gint *)a, *q = base + *(const gint *)b;
    gdouble la = p->has_level ? p->level : 1e9, lb = q->has_level ? q->level : 1e9;
    if (la != lb) return la < lb ? -1 : 1;
    if (p->latitude != q->latitude) return p->latitude < q->latitude ? -1 : 1;
    if (p->longitude != q->longitude) return p->longitude < q->longitude ? -1 : 1;
    return 0;
}

/* one random-walk step of a Markov chain on the grid: half the mass stays,
 * an eighth moves to each neighbour */
static void diffuse(gdouble *g, gint nx, gint ny) {
    gdouble *src = g_memdup(g, sizeof(gdouble) * (gsize)nx * ny);
    for (gint j = 0; j < ny; j++) {
        for (gint i = 0; i < nx; i++) {
            gdouble v = 0.5 * src[j * nx + i];
            if (i > 0) v += 0.125 * src[j * nx + i - 1];
            if (i + 1 < nx) v += 0.125 * src[j * nx + i + 1];
            if (j > 0) v += 0.125 * src[(j - 1) * nx + i];
            if (j + 1 < ny) v += 0.125 * src[(j + 1) * nx + i];
            g[j * nx + i] = v;
        }
    }
    g_free(src);
}

/* mass-weighted centroid of a (2r+1)² window around a cell */
static gdouble refine(const gdouble *g, gint nx, gint ny, gint ci, gint cj, gint r,
                      gdouble lo_x, gdouble lo_y, gdouble cell, gdouble *mx, gdouble *my) {
    gdouble mass = 0, sx = 0, sy = 0;
    for (gint j = MAX(0, cj - r); j <= MIN(ny - 1, cj + r); j++) {
        for (gint i = MAX(0, ci - r); i <= MIN(nx - 1, ci + r); i++) {
            gdouble w = g[j * nx + i];
            mass += w;
            sx += w * (lo_x + (i + 0.5) * cell);
            sy += w * (lo_y + (j + 0.5) * cell);
        }
    }
    if (mass > 0) { *mx = sx / mass; *my = sy / mass; }
    return mass;
}

gboolean geo_router_estimate(const GeoPoint *obs, guint n, const PathLoss *m, RouterEstimate *out) {
    if (!obs || !n || !m || !out) return FALSE;
    memset(out, 0, sizeof *out);

    /* centre and spread of the observations (signal weighted) */
    gdouble sw = 0, slat = 0, slon = 0, lmin = 0;
    for (guint i = 0; i < n; i++) {
        gdouble w = pow(10.0, (obs[i].has_level ? obs[i].level : -90.0) / 20.0);
        sw += w;
        slat += w * obs[i].latitude;
        slon += w * obs[i].longitude;
        if (obs[i].has_level && (lmin == 0 || obs[i].level < lmin)) lmin = obs[i].level;
    }
    if (!(sw > 0)) return FALSE;
    Proj pr;
    proj_init(&pr, slat / sw, slon / sw);

    /* sample down: the strongest observations plus a stride over the rest */
    MObs *mo = g_new(MObs, MIN(n, RLOC_MAX_OBS));
    guint nm = 0;
    if (n <= RLOC_MAX_OBS) {
        for (guint i = 0; i < n; i++) {
            proj_xy(&pr, obs[i].latitude, obs[i].longitude, &mo[i].x, &mo[i].y);
            mo[i].level = obs[i].has_level ? obs[i].level : NAN;
            nm++;
        }
    } else {
        gint *order = g_new(gint, n);
        for (guint i = 0; i < n; i++) order[i] = (gint)i;
        g_qsort_with_data(order, n, sizeof(gint), cmp_level_desc, (gpointer)obs);
        gboolean *take = g_new0(gboolean, n);
        for (guint i = 0; i < RLOC_KEEP_STRONG; i++) take[order[i]] = TRUE;
        guint stride = (n - RLOC_KEEP_STRONG) / (RLOC_MAX_OBS - RLOC_KEEP_STRONG) + 1;
        for (guint i = RLOC_KEEP_STRONG; i < n; i += stride) take[order[i]] = TRUE;
        for (guint i = 0; i < n; i++) {
            if (!take[i]) continue;
            proj_xy(&pr, obs[i].latitude, obs[i].longitude, &mo[nm].x, &mo[nm].y);
            mo[nm].level = obs[i].has_level ? obs[i].level : NAN;
            nm++;
            if (nm == RLOC_MAX_OBS) break;
        }
        g_free(take);
        g_free(order);
    }

    gdouble lo_x = mo[0].x, hi_x = mo[0].x, lo_y = mo[0].y, hi_y = mo[0].y;
    for (guint i = 1; i < nm; i++) {
        lo_x = MIN(lo_x, mo[i].x); hi_x = MAX(hi_x, mo[i].x);
        lo_y = MIN(lo_y, mo[i].y); hi_y = MAX(hi_y, mo[i].y);
    }
    /* pad by the ring radius of the weakest observation */
    gdouble pad = (lmin != 0) ? pow(10.0, (m->a - lmin) / (10.0 * m->n)) : 30.0;
    pad = CLAMP(pad, 10.0, 150.0) + 10.0;
    lo_x -= pad; lo_y -= pad; hi_x += pad; hi_y += pad;
    gdouble span = MAX(hi_x - lo_x, hi_y - lo_y);
    gdouble cell = MAX(2.0, span / RLOC_CELLS_SIDE);
    gint nx = (gint)ceil((hi_x - lo_x) / cell) + 1, ny = (gint)ceil((hi_y - lo_y) / cell) + 1;
    gsize cells = (gsize)nx * ny;
    gdouble *ll = g_new0(gdouble, cells);
    gdouble *dep = g_new0(gdouble, cells);

    /* measurement update: every observation scores every cell by the residual
     * of its RSSI against the log-distance model. Exact everywhere: a cell far
     * from all observations must never be able to beat a dense cluster of
     * observations that merely disagree, as a clipped floor would allow. */
    for (gsize c = 0; c < cells; c++) ll[c] = 0.0;
    for (guint k = 0; k < nm; k++) {
        gdouble ci = (gint)floor((mo[k].x - lo_x) / cell), cj = (gint)floor((mo[k].y - lo_y) / cell);
        gdouble wk = pow(10.0, (isnan(mo[k].level) ? -90.0 : mo[k].level) / 20.0);
        dep[(gsize)cj * nx + (gsize)ci] += wk;
        if (isnan(mo[k].level)) continue;
        gdouble scale = 10.0 * m->n / m->sigma, base = (mo[k].level - m->a) / m->sigma;
        for (gint j = 0; j < ny; j++) {
            gdouble yc = lo_y + (j + 0.5) * cell, dy = yc - mo[k].y;
            gdouble *row = &ll[(gsize)j * nx];
            for (gint i = 0; i < nx; i++) {
                gdouble dxc = lo_x + (i + 0.5) * cell - mo[k].x;
                gdouble d = dxc * dxc + dy * dy;
                gdouble res = base + scale * log10(MAX(sqrt(d), 0.25));
                row[i] -= 0.5 * res * res;
            }
        }
    }
    /* the deposit is a weak prior: it only matters where rings are silent */
    for (gsize c = 0; c < cells; c++) dep[c] *= 0.5;
    diffuse(dep, nx, ny);
    diffuse(dep, nx, ny);
    gdouble dmax = 0;
    for (gsize c = 0; c < cells; c++) dmax = MAX(dmax, dep[c]);
    if (dmax <= 0) dmax = 1;
    gdouble lmax = ll[0];
    for (gsize c = 1; c < cells; c++) lmax = MAX(lmax, ll[c]);
    gdouble *g = ll;
    for (gsize c = 0; c < cells; c++) g[c] = exp(ll[c] - lmax) + 0.02 * dep[c] / dmax;
    g_free(dep);
    /* motion model: a router does not move, but one diffusion step makes the
     * belief insensitive to the grid alignment */
    diffuse(g, nx, ny);

    /* mode 1 */
    gsize best = 0;
    for (gsize c = 1; c < cells; c++) if (g[c] > g[best]) best = c;
    gint bi = (gint)(best % (gsize)nx), bj = (gint)(best / (gsize)nx);
    gdouble m1x, m1y, m2x = 0, m2y = 0;
    gdouble mass1 = refine(g, nx, ny, bi, bj, 2, lo_x, lo_y, cell, &m1x, &m1y);
    /* mode 2: the best cell farther than 15 m from mode 1 */
    gsize second = G_MAXSIZE;
    gdouble gmax2 = 0;
    for (gsize c = 0; c < cells; c++) {
        gdouble xc = lo_x + ((gint)(c % (gsize)nx) + 0.5) * cell, yc = lo_y + ((gint)(c / (gsize)nx) + 0.5) * cell;
        if (hypot(xc - m1x, yc - m1y) <= 15.0) continue;
        if (g[c] > gmax2) { gmax2 = g[c]; second = c; }
    }
    gdouble mass2 = 0;
    if (second != G_MAXSIZE && gmax2 > 0) {
        gint si = (gint)(second % (gsize)nx), sj = (gint)(second / (gsize)nx);
        mass2 = refine(g, nx, ny, si, sj, 2, lo_x, lo_y, cell, &m2x, &m2y);
    }
    gdouble ratio = (mass1 > 0 && mass2 > 0) ? MIN(mass2 / mass1, 1.0) : 0.0;
    gdouble ex, ey;
    if (ratio >= 0.5) {
        ex = (m1x * mass1 + m2x * mass2) / (mass1 + mass2);
        ey = (m1y * mass1 + m2y * mass2) / (mass1 + mass2);
        out->confidence = 1.0 - ratio;          /* two sides nearly equally likely */
    } else {
        ex = m1x; ey = m1y;
        out->confidence = 1.0 - ratio / 2.0;
    }
    proj_ll(&pr, ex, ey, &out->latitude, &out->longitude);
    gdouble sq = 0, sw2 = 0;
    for (guint k = 0; k < nm; k++) {
        gdouble w = pow(10.0, (isnan(mo[k].level) ? -90.0 : mo[k].level) / 20.0);
        sq += w * ((mo[k].x - ex) * (mo[k].x - ex) + (mo[k].y - ey) * (mo[k].y - ey));
        sw2 += w;
    }
    out->spread_m = sw2 > 0 ? sqrt(sq / sw2) : 0.0;
    out->samples = n;
    g_free(g);
    g_free(mo);
    return TRUE;
}
