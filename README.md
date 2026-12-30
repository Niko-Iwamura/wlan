# Wi-Fi Report Atlas — GTK3 C edition

A local-first, single-binary WLAN log analyzer for Sensor Logger Wi-Fi captures,
written in plain C11 + GTK3 + JSON-GLib + libarchive + SQLite. No web view, no
server, no browser: this is the native Linux desktop tool.

## What it does

Point it at the exports produced by the Sensor Logger Android app — bare JSON
arrays, CSV, ZIP bundles (`WiFi.csv` / `Metadata.csv` / `Annotation.csv`) or the
TAR bundles the app produces (a tar of JSON+ZIP pairs, e.g. `2026-12-1.tar`) —
and it normalizes every scan into a workable evidence table.

### Import

- **JSON arrays**, **flat CSV**, **ZIP bundles** and **TAR bundles**
  (`.tar`, `.tar.gz`, `.tgz`) — multi-select, drag and drop onto the window,
  or pass files on the command line. `Ctrl+O` opens the chooser.
- Annotation rows (`sensor:"Annotation"` or `Annotation.csv`) and Metadata rows
  are recognized and kept. Attachment is independent of member order inside a
  bundle: a final pass attaches annotations to every observation within a
  ±2 minute window even when `Annotation.csv` is stored before `WiFi.csv`.
- **Filters** — free text, security tag (the *All tags* dropdown is repopulated
  after every import and keeps your selection), band, channel, annotation state.
- **Derived fields** — channel from frequency, band (2.4/5/6 GHz), security tags
  extracted from the capabilities string, OUI prefix and vendor from a bundled
  offline map (unknown OUIs stay explicitly labeled).

- **IEEE MAC registrants** — offline MA-L (24-bit), MA-M (28-bit), MA-S (36-bit)
  and legacy IAB (36-bit) registries, resolved longest-prefix-first. Locally
  administered addresses are identified as randomized; CID is excluded because
  it does not allocate MAC addresses. The registrant is the IEEE assignee, not
  necessarily the device manufacturer. Refresh with `make update-oui` (online).

### Analysis

- **Observation stream** — sortable by SSID, BSSID, security tags, channel,
  frequency, signal, vendor and capture time. With *Annotation breakers in
  stream* ticked, imported notes appear as highlighted separator rows while the
  stream is sorted by capture time.
- **Security ranking** — two dedicated panels:
  - *Security tags · single*: most common → rarest tags, ranked by how many
    networks carry the tag (plus raw observation counts) with a RAREST section;
  - *Security combos · per network*: the exact tag set a network broadcasts
    (`CCMP + ESS + PSK + RSN + WPA2` …), ranked the same way, so you can see
    which full security profiles dominate the air and which are exotic.
- **Stat cards** — observations, unique SSIDs, channels, annotated, OUI coverage.
- **SSID groups** and **BSSID / OUI groups** with occurrence counts, strongest
  signal and channel coverage; double-click a group to filter the stream.
- **Device / route compare** — pick two imported captures and run the
  co-location check (BSSID Jaccard, strong-signal matches ≤ -65 dBm within
  90 s, rare APs, annotation timing). Verdict: strong / possible / weak / none.
- **Map** — an OpenStreetMap tab (page 7): signal-coloured observation dots
  with a time-ordered trail, amber note markers, wheel zoom anchored on the
  pointer, drag to pan, *Fit data*, live scale bar and visible OSM
  attribution (click the credit for the licence page). Tiles download
  asynchronously, cache on disk for 30 days (revalidated with
  `If-Modified-Since`) and the tile source is configurable — see Extras.
- **Coverage area + router estimate** — clicking a network on the map draws
  the convex hull of the places it was heard plus a router estimate (below);
  right-click the map to place the real router yourself. The correction is
  kept in `routers.ini` (data directory) and *teaches the model*. Networks that
  announce 802.11u venue group 10 (vehicular) are excluded from both, and any
  other network can be hand-marked the same way from the click popover
  (*Mark as vehicular — no area, no router estimate* / *Restore …*). Hand
  marks persist in `~/.local/share/wifi-report-atlas/vehicles.ini` — a plain
  `[vehicular]` key-per-BSSID file you can edit by hand.
- **Aggregation on the map** — points that lie close together are drawn as one
  cluster marker instead of a pile of dots: coloured by the strongest signal
  in the cluster, labelled with its point count (`390·1153` = 390 positions of
  1 153 networks when several networks are mixed in), click it to list those
  networks. *Aggregate…* on the map toolbar sets it up:
  - *Radius* (metres, 0 = off): points within the radius of each other form a
    cluster, *at least N points*: smaller groups are drawn as single dots.
  - *All networks* / *Selected network only* / *Listed networks* (BSSIDs,
    comma separated) choose which points take part; the others stay as dots.
  - *Draw area*: left-click vertices on the map, double-click to finish,
    right-click to cancel. Every in-scope point inside a drawn polygon forms
    one cluster wherever it is in the area. *Remove last* / *Remove all* drop
    areas.
  - Everything is saved outside the database, in
    `~/.config/wifi-report-atlas/settings.ini` (`[map]`, keys
    `aggregate_radius_m`, `aggregate_min_points`, `aggregate_scope`,
    `aggregate_list`, `polygon_count`, `polygon_n = "lat lon;lat lon;…"`);
    `$WIFI_ATLAS_SETTINGS` points elsewhere. Clusters live on the map only —
    the DB keeps every point.
  - Marker size follows the label, and the clustering radius grows from your
    setting to whatever keeps neighbouring markers apart on screen (at least
    26 pixels), so the map stays readable at every zoom: zoomed out you see
    the whole city as a dozen clusters, zoomed in the radius shrinks back
    towards your setting. The popover states the radius actually in force
    ("Radius at this zoom: …"). Clustering 130 000 DB points takes about
    50 ms per pass (two or three passes per zoom change) and adds under 1 MB
    of memory (the application peaks at about 260 MB with the whole database
    on the map).
- **Router estimate that learns from your corrections** — the router marker is
  a probabilistic (Markov/grid) localization of the selected network: a
  belief over the cells around its observations, each observation casting a
  ring likelihood `RSSI = A − 10·n·log10(distance) + noise` around itself,
  smoothed by a random walk (signals from one router are correlated along a
  street), with the best cell blended against the second-best when two
  streets are equally likely (then the marker is **amber** and the popover
  says so). The grid is fed by at most 256 observations — the strongest 128
  plus an evenly spread share of the rest, in a fixed order so the result
  does not depend on how the database happens to be read (2 600 observations
  take about 40 ms). `A`, `n` and the noise spread are *learned*: every correction
  stores binned `(log-distance, RSSI)` statistics of that router's
  observations in `routers.ini` (`bins`, a few hundred numbers per router)
  and the model is refitted from all of them — nothing big is ever held in
  memory, so the learned part costs a few kB. A fit is only accepted with
  at least 30 samples and a physically plausible slope; until then, or when
  the corrections contradict each other, the built-in defaults are used and
  the popover says so (*built-in defaults…*). Correct routers with *All
  imports (DB)* on so the statistics cover every stored observation; after
  importing new data press *Retrain the router model from current points* in
  the network's popover. (The global `dlat`/`dlon` offsets of earlier
  releases are no longer read; `routers.ini` keeps them harmless.)

### Network database (SQLite stack)

Every import is merged into a persistent SQLite database — one row per
BSSID/SSID pair, across all files and sessions. A separate observation ledger
records each unique scan identity so re-imports do not inflate counts:

```
~/.local/share/wifi-report-atlas/networks.db     (override with $WIFI_ATLAS_DB)
```

Columns: `bssid, ssid, oui, vendor, security_tags` (`"A + B + C"` combo),
`channels, frequencies` (sorted lists), `sources`, `obs_count`, `signal_min`,
`signal_max`, `signal_avg` (with `signal_sum` / `signal_samples` for correct
merging), `first_seen` / `last_seen` (epoch ms) plus rendered
`first_seen_text` / `last_seen_text`. A `meta` table stamps the schema version
and update time.

- Merging is idempotent: a scan is keyed by BSSID, SSID, timestamp,
  frequency and signal level. Importing the same JSON/ZIP/TAR capture again,
  including in a later application session or under a different export filename,
  adds zero observations. Only previously unseen scans increment counts.
- Channels, frequencies, security tags and source names are maintained as
  sorted unique sets, not append-only lists. Existing databases containing
  repeated list entries are normalized in place on first open; observation
  rows and network counts are preserved.
- **Every GPS point a network was observed at** is kept in the `network_gps`
  table — one row per BSSID/SSID/point, across all files and sessions:

  ```
  bssid, ssid, latitude, longitude          PRIMARY KEY (without rowid)
  accuracy                                 metres, smallest seen there (NULL = unknown)
  interpolated                             1 = estimated between two GPS fixes
  observations                             located scans stamped at this exact point
  first_seen, last_seen                    epoch ms of those scans
  signal_min, signal_max, signal_avg       dBm over those scans
  ```

  Query it with the CLI (`make`'s tests do the same through the API):

  ```sh
  sqlite3 ~/.local/share/wifi-report-atlas/networks.db \
    "select latitude, longitude, observations, signal_avg from network_gps \
     where bssid = '44:df:65:dc:55:51' order by first_seen"   # where was this network seen
  sqlite3 networks.db "select bssid, ssid, observations from network_gps \
     where latitude between 55.04 and 55.05 and longitude between 82.93 and 82.94"  # what was seen here
  ```

  `observations` (the ledger) carries the same position per scan plus its
  provenance: `accuracy`, `altitude`, `fix_time_ms` (the GPS fix used) and
  `interpolated`. The Network DB tab shows the point count per network
  (`GPS PTS`) and the DB Overview card the located share of the ledger.
- **Positions of scans.** Sensor Logger interleaves `Location` rows with
  `WiFi` rows, so every scan gets the position of the device at its own
  time: the GPS fix taken at the scan, or the nearest fix within 5 s, as
  is; otherwise a time-weighted point between the fixes just before and
  just after the scan, when both lie within 30 s
  (`$WIFI_ATLAS_GPS_WINDOW_MS`); otherwise nothing. Interpolated points are
  flagged (`interpolated = 1`, `fix_time_ms` NULL) and keep the worse of the
  two fixes' accuracies. On captures with a 20 s GPS interval this locates
  88 % of scans where the nearest-fix-only rule located 58 %. Points are
  rounded to 7 decimals (~1 cm) so every scan stamped from one fix shares
  one point identity.
- Re-importing a capture never moves a stored position, but a ledger row
  that was stored *without* one (imports made before this release only
  counted a fix within 5 s) gets the position found for it now, and the
  corresponding `network_gps` row.
- Schema v6 migrates v5 files in place: the ledger gains its four GPS
  columns and `network_gps` is backfilled from the positions already in the
  ledger, so nothing has to be imported again. (Older files are still kept
  as `.v1.bak` and rebuilt as before.)
- The **Network DB** tab has a *Show persistent DB* switch that loads the table
  straight from SQLite (everything ever imported, not just this session) and an
  info bar with the live row count.
- **Export DB** writes a consistent copy anywhere (sqlite3 backup API) — open
  it with the CLI: `sqlite3 wifi-atlas-2026-12-12.db "select ssid, obs_count,
  security_tags from networks order by obs_count desc limit 20"`.

### Export

- **Export JSON** (`wifi-report-atlas/v1`) or **Export CSV** of the active
  (filtered) view with derived fields and annotations preserved.

## Building

```sh
sudo apt install gcc pkg-config libgtk-3-dev libjson-glib-dev \
                 libarchive-dev libsqlite3-dev libcurl4-openssl-dev
make
./wifi-report-atlas            # or: ./wifi-report-atlas capture1.json capture2.zip
make test TEST_LOG_DIR=../wlan/logs     # model + db test suite (needs the real logs)
make test-map                           # map projection tests (deterministic, offline)
make test-geo                           # clustering, settings and router localization
                                        # (synthetic data, deterministic, offline)
```

Runtime deps are the shared libraries above; `sqlite3` (any 3.x) is only needed
if you want to poke at exported databases from the shell.

## Extras

- `--snapshot out.png` (or `$WIFI_ATLAS_SNAPSHOT`) renders the window for 1.8 s
  and writes a PNG — used for the screenshots in `screenshots/`. On a Wayland
  session the grab reads the wrong display and produces a black frame: prefix
  the run with `GDK_BACKEND=x11` (Xvfb/Xwayland) to get a real capture.
- `$WIFI_ATLAS_START_PAGE` selects the initial tab (0 Observations, 1 SSID
  groups, 2 BSSID, 3 Network DB, 4 Compare, 5 Overview, 6 DB Overview, 7 Map).
- `$WIFI_ATLAS_TILE_URL` overrides the map tile template (must contain
  `{z}/{x}/{y}`) and `$WIFI_ATLAS_TILE_ATTRIBUTION` the corner credit. The
  default source is OSM France; per the OSMF tile policy the URL is never
  hard-coded — `tile.openstreetmap.org` blocks many networks (including some
  residential egress IPs) and forbids offline/bulk prefetching.
- A bundled sample dataset loads on first start so the UI is never empty.
- For screenshots and scripted runs, the map tab accepts
  `$WIFI_ATLAS_MAP_DB=1` (open with *All imports (DB)* on),
  `$WIFI_ATLAS_MAP_VIEW="lat,lon,zoom"`, `$WIFI_ATLAS_MAP_SELECT=<bssid>`
  and `$WIFI_ATLAS_MAP_AGGREGATE=1` (open the aggregation popover).
  `$WIFI_ATLAS_DEBUG_CLUSTERS=1` prints one line per clustering
  (points, clusters, radius in force, passes, milliseconds) and
  `$WIFI_ATLAS_DEBUG_MODEL=1` the fitted path-loss model; the same numbers
  appear in the aggregation and network popovers.

## Fixes in this revision

- Scans that fell between two GPS fixes were dropped when neither was
  within 5 s; they are now located by interpolation and recorded as GPS
  points in `network_gps` (see *Network database*).
- *All tags* was empty after import — the dropdown is now repopulated on every
  rebuild and preserves the active selection.
- Background transparency — the toplevel window uses an opaque background;
  panels no longer let the desktop bleed through on composited sessions.
- Redundant window controls — the header bar is installed via
  `gtk_window_set_titlebar()`, so window buttons are drawn exactly once (the
  header bar's own close button; the WM title bar is suppressed instead of
  duplicated).
- Oversized window — wrapped labels inside the ranking grids inflated the
  height-for-width minimum (~120 px per row); wrapping is now applied only
  where it is actually needed, and the window keeps its default height.
- Annotation attachment no longer depends on archive member order.
- Map zooming kept every tile it had ever shown in RAM; the in-memory tile
  cache is now capped (128 tiles ≈ 33 MB), which keeps the whole application
  under about 260 MB with a 130 000-point database on the map.
- Cluster markers are sized to their labels and kept apart on screen (see
  *Aggregation on the map*); the router estimate is computed for the whole
  database, not the session alone, and its marker is amber when the two most
  likely positions are about equally probable.

## Project layout

```
src/model.c|h   data model: import, normalization, aggregation, comparison, export
db.c|h      persistent SQLite network database
src/mapview.c|h OpenStreetMap tab: Web Mercator projection, tile cache, cairo renderer
src/geo.c|h     no-GTK geography: settings.ini, radius/polygon clustering, Markov
                router localization and the path-loss model learned from corrections
src/main.c      GTK3 UI
tests/          model_test.c, db_test.c, map_test.c, geo_test.c
data/           sample.json + map_sample.json (GPS walk fixture for the map tab)
screenshots/    rendered by `--snapshot`
```
