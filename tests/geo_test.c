/* Wi-Fi Report Atlas — tests for geo.c: settings, clustering, router localization. */
#include "geo.h"
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void array_unref(gpointer a) { g_array_free((GArray *)a, TRUE); }

static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); failures++; }
    else fprintf(stderr, "ok: %s\n", msg);
}

static void check_near(gdouble got, gdouble want, gdouble tol, const char *msg) {
    if (fabs(got - want) <= tol) fprintf(stderr, "ok: %s (%.4g)\n", msg, got);
    else { fprintf(stderr, "FAIL: %s (got %.6g, want %.6g ± %g)\n", msg, got, want, tol); failures++; }
}

/* ---------- helpers ---------- */

#define NO_LEVEL 1e9          /* a level no radio reports: "no signal reading" */
#define CL(i) ((GeoCluster *)cl->pdata[i])

static GeoPoint pt(double lat, double lon, const char *key, double level) {
    GeoPoint p = { lat, lon, key, level != NO_LEVEL, level };
    return p;
}

/* ---------- settings ---------- */

static void test_settings(void) {
    gchar *dir = g_dir_make_tmp("atlas-geo-XXXXXX", NULL);
    gchar *path = g_build_filename(dir, "sub", "settings.ini", NULL);
    g_setenv("WIFI_ATLAS_SETTINGS", path, TRUE);
    check(g_strcmp0(settings_path(), path) == 0, "$WIFI_ATLAS_SETTINGS selects the settings file");
    GKeyFile *kf = settings_load();
    g_key_file_set_double(kf, "map", "radius", 12.5);
    g_key_file_set_string(kf, "map", "polygon_0", "55.1 82.1;55.2 82.1");
    g_key_file_set_integer(kf, "map", "polygons", 1);
    gchar *error = NULL;
    check(settings_store(kf, &error), "settings stored outside the database");
    if (error) { fprintf(stderr, "  err: %s\n", error); g_free(error); }
    g_key_file_free(kf);
    kf = settings_load();
    check(g_key_file_get_double(kf, "map", "radius", NULL) == 12.5, "radius survives a reload");
    check(g_strcmp0(g_key_file_get_string(kf, "map", "polygon_0", NULL), "55.1 82.1;55.2 82.1") == 0,
          "polygon survives a reload");
    g_key_file_free(kf);
    g_unsetenv("WIFI_ATLAS_SETTINGS");
    g_remove(path);
    g_rmdir(g_path_get_dirname(path));
    g_free(path);
    /* default: the XDG config dir, never the database */
    g_setenv("XDG_CONFIG_HOME", dir, TRUE);
    gchar *def = settings_path();
    check(g_str_has_suffix(def, "/wifi-report-atlas/settings.ini") && g_str_has_prefix(def, dir),
          "default settings path is ~/.config/wifi-report-atlas/settings.ini");
    g_free(def);
    g_unsetenv("XDG_CONFIG_HOME");
    g_free(dir);
}

/* ---------- geometry ---------- */

static void test_geometry(void) {
    check_near(geo_distance_m(55.0, 82.0, 55.001, 82.0), 111.2, 0.6, "0.001° latitude is about 111 m");
    check_near(geo_distance_m(55.0, 82.0, 55.0, 82.001), 111.32 * cos(55.0 * M_PI / 180.0), 0.6,
               "0.001° longitude at 55°N is about 64 m");
    check_near(geo_log_distance(55.0, 82.0, 55.0, 82.0), -0.0, 1e-9, "log-distance at <= 1 m is 0");
    GArray *square = g_array_new(FALSE, FALSE, sizeof(GeoPt));
    GeoPt v[] = { { 55.0, 82.0 }, { 55.0, 82.01 }, { 55.01, 82.01 }, { 55.01, 82.0 } };
    g_array_append_vals(square, v, 4);
    check(geo_point_in_polygon(55.005, 82.005, square), "interior point is inside a square");
    check(!geo_point_in_polygon(55.02, 82.005, square), "point north of the square is outside");
    check(!geo_point_in_polygon(54.99, 82.02, square), "diagonal point is outside");
    g_array_free(square, TRUE);
}

/* ---------- clustering ---------- */

static void cluster_case(void) {
    /* two networks heard at six spots within ~10 m of each other, plus one far away */
    GeoPoint pts[9];
    const char *b1 = "aa:00:00:00:00:01", *b2 = "aa:00:00:00:00:02";
    for (int i = 0; i < 4; i++) pts[i] = pt(55.00000 + i * 0.00004, 82.00000 + i * 0.00002, b1, -60 - i);
    for (int i = 0; i < 2; i++) pts[4 + i] = pt(55.00003 - i * 0.00004, 82.00007 + i * 0.00002, b2, -70 - i);
    pts[6] = pt(55.00400, 82.00400, b1, -50);
    pts[7] = pt(55.00000, 82.00000, b2, -80);        /* same position as pts[0]: one distinct spot */
    pts[8] = pt(55.0, 83.0, b2, NO_LEVEL);           /* no signal, far away */
    GeoClusterParams p = { 20.0, 2, GEO_SCOPE_ALL, NULL, NULL, NULL };
    gint *members = NULL;
    GPtrArray *cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 1 && CL(0)->points == 6 && CL(0)->networks == 2,
          "six nearby spots of two networks form one cluster, positions deduplicated");
    check(CL(0)->has_level && CL(0)->level == -60, "cluster carries the strongest level");
    check(members[0] == 0 && members[7] == 0, "both inputs at one position join the cluster");
    check(members[6] == -1 && members[8] == -1, "lonely points stay on their own");
    GeoCluster c = *CL(0);
    check(fabs(c.latitude - 55.00007) < 1e-4 && fabs(c.longitude - 82.00005) < 1e-4,
          "cluster centre is the mean of its members");
    check(c.spread_m < 20.0, "cluster spread is below the radius");
    g_ptr_array_unref(cl);

    p.scope = GEO_SCOPE_SELECTED;
    p.selected = b1;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 1 && CL(0)->points == 4 && CL(0)->networks == 1 && members[4] == -1 && members[7] == -1,
          "selected-network scope clusters only that network");
    g_ptr_array_unref(cl);

    GHashTable *list = g_hash_table_new(g_str_hash, g_str_equal);
    g_hash_table_add(list, (gpointer)b2);
    p.scope = GEO_SCOPE_LIST;
    p.list = list;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 1 && CL(0)->points == 3 && members[0] == -1 && members[7] == 0,
          "list scope clusters the listed networks only");
    g_ptr_array_unref(cl);
    g_hash_table_destroy(list);

    p.scope = GEO_SCOPE_ALL;
    p.list = NULL;
    p.radius_m = 0.0;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 0, "radius 0 switches clustering off");
    g_ptr_array_unref(cl);
    p.radius_m = 20.0;
    p.min_points = 10;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 0, "clusters below min_points dissolve");
    g_ptr_array_unref(cl);

    /* polygon: everything of the first network inside forms one cluster */
    p.min_points = 2;
    GArray *poly = g_array_new(FALSE, FALSE, sizeof(GeoPt));
    GeoPt w[] = { { 54.999, 81.999 }, { 54.999, 82.001 }, { 55.0006, 82.001 }, { 55.0006, 81.999 } };
    g_array_append_vals(poly, w, 4);
    GPtrArray *polys = g_ptr_array_new_with_free_func(array_unref);
    g_ptr_array_add(polys, poly);
    p.polygons = polys;
    p.radius_m = 0.0;
    p.scope = GEO_SCOPE_SELECTED;
    p.selected = b1;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 1 && CL(0)->polygon == 0 && CL(0)->points == 4 &&
          members[3] == 0 && members[6] == -1,
          "polygon collapses the in-scope points inside it into one cluster");
    g_ptr_array_unref(cl);
    p.scope = GEO_SCOPE_ALL;
    p.radius_m = 20.0;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 1 && CL(0)->points == 6 && CL(0)->polygon == 0,
          "polygon cluster wins over radius clustering inside it");
    g_ptr_array_unref(cl);
    g_ptr_array_unref(polys);
    p.polygons = NULL;
    /* polygon alone (radius off) still aggregates */
    p.polygons = polys = g_ptr_array_new_with_free_func(array_unref);
    poly = g_array_new(FALSE, FALSE, sizeof(GeoPt));
    g_array_append_vals(poly, w, 4);
    g_ptr_array_add(polys, poly);
    p.radius_m = 0.0;
    cl = geo_cluster(pts, 9, &p, &members);
    check(cl->len == 1 && CL(0)->polygon == 0, "polygon aggregates with radius clustering off");
    g_ptr_array_unref(cl);
    g_ptr_array_unref(polys);
    g_free(members);

    /* determinism: shuffled input, same clusters */
    GeoPoint shuffled[9];
    GRand *r = g_rand_new_with_seed(3);
    for (int i = 8; i >= 0; i--) { int j = g_rand_int_range(r, 0, i + 1); shuffled[i] = pts[j]; pts[j] = pts[i]; }
    g_rand_free(r);
    GeoClusterParams q = { 20.0, 2, GEO_SCOPE_ALL, NULL, NULL, NULL };
    GPtrArray *a = geo_cluster(shuffled, 9, &q, NULL);
    check(a->len == 1 && fabs(((GeoCluster *)a->pdata[0])->latitude - c.latitude) < 1e-9,
          "clustering does not depend on input order");
    g_ptr_array_unref(a);
}

static void cluster_scale(void) {
    /* 120k (network, point) rows over 7k distinct spots: the size of a real database */
    guint n = 120000, spots = 7199;
    GeoPoint *pts = g_new(GeoPoint, n);
    static const char *keys[] = { "b1", "b2", "b3", "b4", "b5" };
    GRand *r = g_rand_new_with_seed(1);
    /* 7199 distinct spots around 300 hotspots (street corners and the like):
     * every hotspot's spots lie within ~15 m of its centre */
    for (guint i = 0; i < n; i++) {
        guint s = (i * 7919u) % spots, h = s % 300;
        pts[i] = pt(55.0 + (h / 20) * 0.0018 + (s % 7) * 1.1e-5,
                    82.0 + (h % 20) * 0.0031 + (s % 11) * 0.9e-5,
                    keys[i % 5], -50 - (int)(s % 40));
    }
    gint64 t0 = g_get_monotonic_time();
    GeoClusterParams p = { 25.0, 2, GEO_SCOPE_ALL, NULL, NULL, NULL };
    GPtrArray *cl = geo_cluster(pts, n, &p, NULL);
    gint64 ms = (g_get_monotonic_time() - t0) / 1000;
    guint sum = 0;
    for (guint i = 0; i < cl->len; i++) sum += CL(i)->points;
    fprintf(stderr, "  %u rows -> %u clusters covering %u spots in %" G_GINT64_FORMAT " ms\n",
            n, cl->len, sum, ms);
    fprintf(stderr, "  %u hotspots expected\n", 300u);
    check(cl->len > 150 && cl->len < 700 && sum == spots,
          "120k rows over 7199 spots around 300 hotspots aggregate into a few hundred clusters");
    check(ms < 1500, "clustering 120k rows is well under two seconds");
    g_ptr_array_unref(cl);
    g_rand_free(r);
    g_free(pts);
}

/* ---------- router localization on a known world ---------- */

/* a world calibrated differently from the app's defaults (-50 dBm at 1 m,
 * n = 3): open-air line of sight to the routers. This is what corrections teach. */
#define WORLD_A (-42.0)
#define WORLD_N 3.2
#define WORLD_SIGMA 7.0

typedef struct { GArray *obs; gdouble rx, ry; } Case;

/* standard normal deviate (Box-Muller) from two uniforms */
static gdouble g_normal(GRand *r) {
    gdouble u1 = g_rand_double_range(r, 1e-12, 1.0), u2 = g_rand_double(r);
    return sqrt(-2.0 * log(u1)) * cos(2 * G_PI * u2);
}

static gdouble rssi_at(gdouble d, GRand *r) {
    return WORLD_A - 10 * WORLD_N * log10(MAX(d, 1.0)) + g_normal(r) * WORLD_SIGMA;
}

/* observations every 5 m along a street, router 5..40 m off it */
static Case make_case(GRand *r, gboolean second_street) {
    Case c = { g_array_new(FALSE, FALSE, sizeof(GeoPoint)), 0, 0 };
    gdouble x0 = g_rand_double_range(r, 0, 400), y0 = g_rand_double_range(r, 0, 400);
    gdouble ang = g_rand_double_range(r, 0, 2 * G_PI), len = g_rand_double_range(r, 90, 240);
    gdouble dx = cos(ang), dy = sin(ang);
    guint j = (guint)g_rand_int_range(r, 8, (gint)(len / 5) - 8);
    gdouble off = g_rand_double_range(r, 5, 40) * (g_rand_boolean(r) ? 1 : -1);
    c.rx = x0 + j * 5 * dx - off * dy;
    c.ry = y0 + j * 5 * dy + off * dx;
    gdouble lanes[2] = { 0, 0 };
    guint nl = 1;
    if (second_street) { lanes[1] = g_rand_double_range(r, 50, 90) * (g_rand_boolean(r) ? 1 : -1); nl = 2; }
    for (guint l = 0; l < nl; l++) {
        for (gdouble t = 0; t < len; t += 5) {
            gdouble x = x0 + t * dx - lanes[l] * dy + g_normal(r) * 6, y = y0 + t * dy + lanes[l] * dx + g_normal(r) * 6;
            gdouble lvl = rssi_at(hypot(x - c.rx, y - c.ry), r);
            if (lvl < -95) continue;
            GeoPoint o = { 55.0 + y / 110574.0, 82.0 + x / (111320.0 * cos(55.0 * G_PI / 180.0)), "b", -99, lvl };
            g_array_append_val(c.obs, o);
        }
    }
    return c;
}

static gdouble err_m(gdouble lat, gdouble lon, const Case *c) {
    gdouble x = (lon - 82.0) * 111320.0 * cos(55.0 * G_PI / 180.0), y = (lat - 55.0) * 110574.0;
    return hypot(x - c->rx, y - c->ry);
}

static gdouble centroid(const Case *c, gdouble *lat, gdouble *lon) {
    gdouble sw = 0, sl = 0, so = 0;
    for (guint i = 0; i < c->obs->len; i++) {
        const GeoPoint *o = &g_array_index(c->obs, GeoPoint, i);
        gdouble w = pow(10.0, o->level / 20.0);
        sw += w; sl += w * o->latitude; so += w * o->longitude;
    }
    *lat = sl / sw; *lon = so / sw;
    return err_m(*lat, *lon, c);
}

static void test_router(void) {
    GRand *r = g_rand_new_with_seed(11);
    enum { N = 240 };
    Case *cases = g_new(Case, N);
    for (guint k = 0; k < N; k++) cases[k] = make_case(r, k % 2 == 0);

    PathLoss model;
    pathloss_defaults(&model);
    gdouble e_cen = 0, e_def = 0, conf_two = 0, conf_one = 0;
    guint n_two = 0, n_one = 0;
    gint64 t0 = g_get_monotonic_time();
    for (guint k = 0; k < N; k++) {
        RouterEstimate est;
        gdouble lat, lon;
        e_cen += centroid(&cases[k], &lat, &lon);
        gboolean ok = geo_router_estimate((const GeoPoint *)cases[k].obs->data, cases[k].obs->len, &model, &est);
        if (!ok) { fprintf(stderr, "FAIL: estimate returned FALSE for case %u\n", k); failures++; continue; }
        e_def += err_m(est.latitude, est.longitude, &cases[k]);
        if (k % 2 == 0) { conf_two += est.confidence; n_two++; } else { conf_one += est.confidence; n_one++; }
    }
    gint64 ms = (g_get_monotonic_time() - t0) / 1000;
    gdouble max_ms = (gdouble)ms / N;
    e_cen /= N; e_def /= N; conf_two /= n_two; conf_one /= n_one;
    fprintf(stderr, "  mean error over %d routers: signal-weighted centroid %.1f m, grid localization %.1f m; "
                    "avg confidence: two streets %.2f, one street %.2f; avg %.0f ms per estimate\n",
            N, e_cen, e_def, conf_two, conf_one, max_ms);
    check(e_def < e_cen * 0.95, "grid localization beats the signal-weighted centroid on average");
    check(conf_two > conf_one, "two-sided coverage yields a more confident estimate than one street");
    check(max_ms < 100, "one estimate takes a few milliseconds");

    /* self-learning: 40 corrected routers teach the path-loss model */
    PathLoss learned;
    pathloss_defaults(&learned);
    for (guint k = 0; k < 40; k++) {
        const Case *c = &cases[k];
        pathloss_add_observations(&learned, (const GeoPoint *)c->obs->data, c->obs->len,
                                  55.0 + c->ry / 110574.0, 82.0 + c->rx / (111320.0 * cos(55.0 * M_PI / 180.0)));
    }
    gdouble total = 0;
    for (gint i = 0; i < XBINS; i++) total += learned.bins[i].count;
    check(total > 300, "40 corrections accumulate enough (log-distance, RSSI) pairs");
    check(pathloss_fit(&learned), "path-loss model is fitted once enough samples exist");
    /* (a, n) are only identifiable together over the sampled range: the
     * threshold-aware refit recovers both because it ignores the truncated far bins */
    check_near(learned.a, WORLD_A, 6.0, "learned RSSI at 1 m is close to the world");
    check(learned.n > 2.4 && learned.n < 4.2, "learned exponent is close to the world (truncation did not flatten it)");
    check(learned.sigma > 2.0 && learned.sigma < 15.0, "learned shadowing spread is sane");
    gdouble e_learn = 0;
    for (guint k = 40; k < N; k++) {
        RouterEstimate est;
        if (geo_router_estimate((const GeoPoint *)cases[k].obs->data, cases[k].obs->len, &learned, &est))
            e_learn += err_m(est.latitude, est.longitude, &cases[k]);
    }
    e_learn /= N - 40;
    gdouble e_def_rest = 0, e_cen_rest = 0;
    for (guint k = 40; k < N; k++) {
        RouterEstimate est;
        if (geo_router_estimate((const GeoPoint *)cases[k].obs->data, cases[k].obs->len, &model, &est))
            e_def_rest += err_m(est.latitude, est.longitude, &cases[k]);
        gdouble lat, lon;
        e_cen_rest += centroid(&cases[k], &lat, &lon);
    }
    e_def_rest /= N - 40;
    e_cen_rest /= N - 40;
    fprintf(stderr, "  held-out routers (%d): signal-weighted centroid %.1f m, default model %.1f m, learned model %.1f m "
                    "(learned a=%.1f n=%.2f sigma=%.1f; world a=%.0f n=%.1f)\n",
            N - 40, e_cen_rest, e_def_rest, e_learn, learned.a, learned.n, learned.sigma, WORLD_A, WORLD_N);
    check(e_learn < e_def_rest * 0.95, "learned model beats the default on held-out routers");
    check(e_learn < e_cen_rest, "learned model beats the signal-weighted centroid on held-out routers");

    /* bins survive routers.ini, and routers fold in and out exactly */
    {
        gchar *text = pathloss_bins_serialize(&learned);
        PathLoss parsed;
        pathloss_defaults(&parsed);
        pathloss_bins_parse(&parsed, text);
        gdouble t2 = 0, dsum = 0;
        for (gint i = 0; i < XBINS; i++) {
            t2 += parsed.bins[i].count;
            dsum += fabs(parsed.bins[i].sum_y - learned.bins[i].sum_y);
        }
        check(fabs(t2 - total) < 1e-6 && dsum < 0.05 * total, "binned statistics survive the routers.ini text form");
        g_free(text);
        PathLoss whole, part1, part2;
        pathloss_defaults(&part1);
        pathloss_defaults(&part2);
        for (guint k = 0; k < 20; k++) {
            const Case *c = &cases[k];
            pathloss_add_observations(&part1, (const GeoPoint *)c->obs->data, c->obs->len,
                                      55.0 + c->ry / 110574.0, 82.0 + c->rx / (111320.0 * cos(55.0 * M_PI / 180.0)));
        }
        for (guint k = 20; k < 40; k++) {
            const Case *c = &cases[k];
            pathloss_add_observations(&part2, (const GeoPoint *)c->obs->data, c->obs->len,
                                      55.0 + c->ry / 110574.0, 82.0 + c->rx / (111320.0 * cos(55.0 * M_PI / 180.0)));
        }
        pathloss_defaults(&whole);
        pathloss_add(&whole, &part1);
        pathloss_add(&whole, &part2);
        gdouble diff = 0;
        for (gint i = 0; i < XBINS; i++) diff += fabs(whole.bins[i].sum_yy - learned.bins[i].sum_yy) + fabs(whole.bins[i].count - learned.bins[i].count);
        check(diff < 1e-3, "per-router bins add up to the whole model");
        pathloss_sub(&whole, &part2);
        gdouble left = 0;
        for (gint i = 0; i < XBINS; i++) left += whole.bins[i].count;
        gdouble want = 0;
        for (gint i = 0; i < XBINS; i++) want += part1.bins[i].count;
        check(fabs(left - want) < 1e-6, "forgetting a router removes exactly its samples");
    }

    /* too few samples keep the defaults */
    PathLoss few;
    pathloss_defaults(&few);
    pathloss_observe(&few, -10, -70);
    check(!pathloss_fit(&few) && few.a == -50.0 && few.n == 3.0, "too few samples keep the defaults");

    /* ambiguity: a perfectly symmetric single street produces a low-confidence midpoint */
    {
        GArray *obs = g_array_new(FALSE, FALSE, sizeof(GeoPoint));
        for (gdouble t = -60; t <= 60; t += 4) {
            gdouble lvl = WORLD_A - 10 * WORLD_N * log10(hypot(t, 20.0));   /* no noise */
            GeoPoint o = { 55.0, 82.0 + t / (111320.0 * cos(55.0 * G_PI / 180.0)), "b", -99, lvl };
            g_array_append_val(obs, o);
        }
        RouterEstimate est;
        check(geo_router_estimate((const GeoPoint *)obs->data, obs->len, &model, &est),
              "symmetric case estimates");
        check(est.confidence <= 0.5 + 1e-9, "symmetric observations on one street are flagged ambiguous");
        gdouble on_street = est.latitude - 55.0;
        check(fabs(on_street) * 110574.0 < 6.0, "ambiguous estimate sits on the street, not on a guessed side");
        g_array_free(obs, TRUE);
    }
    /* more observations than the estimator keeps (256): the strongest plus a
     * stride. The sample must not depend on the heap layout (a comparator that
     * indexed bytes instead of records once made it so) nor on the input order */
    {
        GRand *rr = g_rand_new_with_seed(5);
        gdouble rx = 25.0, ry = 212.0;                    /* the router */
        GArray *obs = g_array_new(FALSE, FALSE, sizeof(GeoPoint));
        for (guint pass = 0; pass < 2; pass++)
        for (gdouble t = 0; t < 50; t += 0.3) {            /* one street, 8 m away from it, walked twice */
            gdouble x = t + g_normal(rr) * 6, y = 220 + g_normal(rr) * 6;
            gdouble lvl = rssi_at(hypot(x - rx, y - ry), rr);
            if (lvl < -95) continue;
            GeoPoint o = { 55.0 + y / 110574.0, 82.0 + x / (111320.0 * cos(55.0 * G_PI / 180.0)), "b", -99, lvl };
            g_array_append_val(obs, o);
        }
        Case c = { obs, rx, ry };
        check(obs->len > 256, "sampled case has more observations than the estimator keeps");
        RouterEstimate e1, e2, e3;
        check(geo_router_estimate((const GeoPoint *)obs->data, obs->len, &model, &e1), "sampled case estimates");
        geo_router_estimate((const GeoPoint *)obs->data, obs->len, &model, &e2);
        check(e1.latitude == e2.latitude && e1.longitude == e2.longitude && e1.confidence == e2.confidence,
              "same observations, same estimate");
        gdouble err1 = err_m(e1.latitude, e1.longitude, &c);
        check(err1 < 25.0, "sampled estimate is as good as a kept-whole one");
        for (guint i = 0; i < obs->len / 2; i++) {          /* reversed input order */
            GeoPoint t_ = g_array_index(obs, GeoPoint, i);
            g_array_index(obs, GeoPoint, i) = g_array_index(obs, GeoPoint, obs->len - 1 - i);
            g_array_index(obs, GeoPoint, obs->len - 1 - i) = t_;
        }
        check(geo_router_estimate((const GeoPoint *)obs->data, obs->len, &model, &e3), "reversed case estimates");
        gdouble drift = hypot((e3.latitude - e1.latitude) * 110574.0, (e3.longitude - e1.longitude) * 111320.0 * cos(55.0 * G_PI / 180.0));
        fprintf(stderr, "  %u observations: error %.1f m, drift on reversed input %.6f m\n", obs->len, err1, drift);
        check(drift < 1e-3, "estimate does not depend on the order of the observations");
        g_array_free(obs, TRUE);
        g_rand_free(rr);
    }
    for (guint k = 0; k < N; k++) g_array_free(cases[k].obs, TRUE);
    g_free(cases);
    g_rand_free(r);
}

int main(void) {
    test_settings();
    test_geometry();
    cluster_case();
    cluster_scale();
    test_router();
    fprintf(stderr, failures ? "\n%d FAILURES\n" : "\nALL GEO TESTS PASSED\n", failures);
    return failures ? 1 : 0;
}
