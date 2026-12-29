/* Projection unit tests for the OSM map view — no logs, no GTK loop. */
#include "mapview.h"
#include <math.h>
#include <stdio.h>

static int failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    } else {
        fprintf(stderr, "ok: %s\n", msg);
    }
}

static int near(double a, double b, double eps) { return fabs(a - b) < eps; }

int main(void) {
    double px, py, lat, lon;

    /* the origin sits on the exact centre of the 256px world at z0 */
    mv_ll2px(0, 0, 0, &px, &py);
    check(near(px, 128.0, 1e-9) && near(py, 128.0, 1e-9), "z0 (0,0) -> (128,128)");

    /* Novosibirsk reference values computed independently in Python */
    mv_ll2px(55.0466, 82.9382, 15, &px, &py);
    check(near(px, 6126904.133404, 1e-3), "z15 Novosibirsk x matches reference");
    check(near(py, 2651404.565867, 1e-3), "z15 Novosibirsk y matches reference");
    check((int)(px / 256) == 23933 && (int)(py / 256) == 10357,
          "z15 Novosibirsk tile = 23933/10357");

    mv_ll2px(55.0466, 82.9382, 17, &px, &py);
    check(near(px, 24507616.533618, 1e-2), "z17 Novosibirsk x matches reference");
    check(near(py, 10605618.263468, 1e-2), "z17 Novosibirsk y matches reference");

    /* round trip across zooms and hemispheres */
    static const struct { double lat, lon; } coords[] = {
        {55.0466, 82.9382}, {-33.8688, 151.2093}, {0.0, 0.0},
        {78.92, 15.65}, {-84.9, 179.9}
    };
    static const int zooms[] = { 2, 7, 11, 15, 18 };
    int roundtrip_ok = 1;
    for (unsigned zi = 0; zi < sizeof(zooms) / sizeof(zooms[0]); zi++) {
        for (unsigned ci = 0; ci < sizeof(coords) / sizeof(coords[0]); ci++) {
            mv_ll2px(coords[ci].lat, coords[ci].lon, zooms[zi], &px, &py);
            mv_px2ll(px, py, zooms[zi], &lat, &lon);
            if (!near(lat, coords[ci].lat, 1e-7) || !near(lon, coords[ci].lon, 1e-7))
                roundtrip_ok = 0;
        }
    }
    check(roundtrip_ok, "ll2px/px2ll round trip at z2..18");

    /* fit-zoom behaviour */
    check(mv_fit_zoom(-85, -180, 85, 180, 1000, 800) == 2, "world bbox fits at z2");
    check(mv_fit_zoom(-0.1, -0.1, 0.1, 0.1, 1000, 800) == 12, "0.2 deg bbox fits at z12");
    check(mv_fit_zoom(55.0465, 82.938, 55.0467, 82.9384, 1000, 800) == 18,
          "tiny bbox clamps to z18");
    check(mv_fit_zoom(-10, -10, 10, 10, 20, 20) == -1, "degenerate viewport -> -1");

    if (failures) {
        fprintf(stderr, "\n%d map projection test(s) FAILED\n", failures);
        return 1;
    }
    fprintf(stderr, "\nAll map projection tests passed\n");
    return 0;
}
