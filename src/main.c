/*
 * Wi-Fi Report Atlas — native GTK3 WLAN log analyzer.
 *
 * Builds on the Sensor Logger JSON/CSV/ZIP workflow and preserves the
 * observation stream, group views, network catalog, annotations and
 * route comparison of the original report workbench.
 */
#include "model.h"
#include "db.h"
#include "mapview.h"

#include <gdk/gdk.h>
#include <gdk/gdkkeysyms.h>
#include <gtk/gtk.h>
#include <string.h>

#define APP_TITLE "Wi-Fi Report Atlas"
#define APP_SUBTITLE "WLAN capture analyzer · local only"

enum {
    VIEW_OBSERVATIONS = 0,
    VIEW_SSIDS,
    VIEW_BSSIDS,
    VIEW_NETWORKS,
    VIEW_COMPARE,
    VIEW_OVERVIEW,
    VIEW_DB_OVERVIEW,
    VIEW_MAP,
    VIEW_COUNT
};

enum {
    OBS_SSID, OBS_BSSID, OBS_TAGS, OBS_CHANNEL, OBS_FREQUENCY, OBS_SIGNAL,
    OBS_BAND, OBS_VENDOR, OBS_TIME, OBS_POSITION, OBS_BG, OBS_POINTER,
    OBS_BW, OBS_PHY, OBS_COUNTRY, OBS_WPS, OBS_N
};

enum {
    AGG_KEY, AGG_COUNT, AGG_STRONGEST, AGG_CHANNELS, AGG_EXTRA, AGG_N
};

enum {
    NET_BSSID, NET_SSID, NET_OBS, NET_RANGE, NET_CHANNELS, NET_TAGS,
    NET_FIRST, NET_VENDOR, NET_FIRST_POS, NET_LAST_POS, NET_EXTRA,
    NET_BW, NET_PHY, NET_COUNTRY, NET_WPS, NET_GPS, NET_N
};

typedef struct {
    GtkWidget *window;
    Dataset *ds;
    GPtrArray *filtered;

    gint sort_key;
    gboolean sort_ascending;
    gchar *query;
    gchar *tag_filter;
    gchar *band_filter;
    gint channel_filter;
    gint annotation_filter;
    gint view;
    gboolean breakers;

    gchar *db_path;
    GtkWidget *db_toggle;
    GtkWidget *db_info;
    GtkWidget *db_export_button;

    GtkWidget *search_entry;
    GtkWidget *tag_combo;
    GtkWidget *band_combo;
    GtkWidget *channel_entry;
    GtkWidget *annotation_combo;
    GtkWidget *source_combo;
    gchar *source_filter;
    GtkWidget *compare_list;
    GtkWidget *db_search, *db_min_obs, *db_gps, *db_tag;
    GtkWidget *db_stat[4];
    GtkWidget *breaker_toggle;

    GtkWidget *status_label;
    GtkWidget *scope_label;
    GtkWidget *sources_label;
    GtkWidget *warning_label;

    GtkWidget *notebook;

    GtkWidget *tree_obs;
    GtkWidget *tree_ssid;
    GtkWidget *tree_bssid;
    GtkWidget *tree_network;
    GtkListStore *store_obs;
    GtkListStore *store_ssid;
    GtkListStore *store_bssid;
    GtkListStore *store_network;
    guint network_load_source;
    guint db_filter_source;
    gboolean network_sort_suspended;
    gint network_sort_id;
    GtkSortType network_sort_order;

    GtkWidget *stat_value[5];
    GtkWidget *stat_sub[5];
    GtkWidget *db_overview_stat_value[5];
    GtkWidget *db_overview_stat_sub[5];
    GtkWidget *db_overview_tag_grid;
    GtkWidget *db_overview_tag_footer;
    GtkWidget *db_overview_combo_grid;
    GtkWidget *db_overview_combo_footer;
    GtkWidget *db_overview_band_grid;
    GtkWidget *db_overview_band_footer;
    GtkWidget *db_overview_chan_grid;
    GtkWidget *db_overview_chan_footer;
    GtkWidget *tag_grid;
    GtkWidget *tag_footer;
    GtkWidget *combo_grid;
    GtkWidget *combo_footer;
    GtkWidget *band_grid;
    GtkWidget *band_footer;

    GtkWidget *chan_grid;
    GtkWidget *chan_footer;
    GtkTreeViewColumn *sec_column;
    GHashTable *scanned;       /* canonical paths already scanned for annotations */
    gchar *logs_dir;

    GtkWidget *inspector_title;
    GtkWidget *inspector_details;
    GtkWidget *annotation_entry;
    GtkWidget *annotation_save_button;
    GtkWidget *annotation_attach_button;
    GtkWidget *attached_list;
    GtkWidget *attached_hint;
    GtkWidget *notes_search;
    GtkWidget *notes_list;
    GtkWidget *notes_hint;

    GtkWidget *compare_output;

    WifiRecord *selected;
    Annotation *editing_annotation;
    Annotation *selected_note;

    GtkWidget *map_area;
    GtkWidget *map_status;
    GtkWidget *map_db;          /* toggle: draw the persistent DB */
    MapView *map;

    gchar *snapshot_path;
} App;

typedef struct {
    App *app;
    WifiDbNetworkReader *reader;
    guint loaded;
    guint observations;
    guint vendors;
    guint gps;
    gboolean eof;
} DbNetworkLoad;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static void add_class(GtkWidget *widget, const gchar *name) {
    GtkStyleContext *ctx = gtk_widget_get_style_context(widget);
    gtk_style_context_add_class(ctx, name);
}

static GtkWidget *label_new(const gchar *text, const gchar *css, gfloat xalign) {
    GtkWidget *label = gtk_label_new(text);
    if (css) add_class(label, css);
    gtk_label_set_xalign(GTK_LABEL(label), xalign);
    /* no wrap here: wrapped labels inside a GtkGrid inflate its
     * height-for-width minimum to ~120px per row. wrap is enabled
     * explicitly on the few labels that really need it. */
    return label;
}

static GtkWidget *label_new_wrap(const gchar *text, const gchar *css, gfloat xalign) {
    GtkWidget *label = label_new(text, css, xalign);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    return label;
}

static GtkWidget *kicker_new(const gchar *text) {
    GtkWidget *label = gtk_label_new(text);
    add_class(label, "kicker");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    return label;
}

static void clear_container(GtkContainer *container) {
    GList *children = gtk_container_get_children(container);
    for (GList *l = children; l; l = l->next)
        gtk_container_remove(container, GTK_WIDGET(l->data));
    g_list_free(children);
}

static gchar *tags_join(GPtrArray *tags, guint max, gboolean more_suffix) {
    GString *out = g_string_new("");
    guint limit = max ? MIN(max, tags->len) : tags->len;
    for (guint i = 0; i < limit; i++) {
        if (out->len) g_string_append(out, " · ");
        g_string_append(out, g_ptr_array_index(tags, i));
    }
    if (more_suffix && tags->len > limit)
        g_string_append_printf(out, " +%u", tags->len - limit);
    if (!out->len) g_string_append(out, "—");
    return g_string_free(out, FALSE);
}

static gchar *channels_join(GArray *channels, guint max) {
    GString *out = g_string_new("");
    guint limit = max ? MIN(max, channels->len) : channels->len;
    for (guint i = 0; i < limit; i++) {
        if (out->len) g_string_append_c(out, ' ');
        g_string_append_printf(out, "%d", g_array_index(channels, gint, i));
    }
    if (!out->len) g_string_append(out, "—");
    return g_string_free(out, FALSE);
}

static gchar *signal_text(gboolean has_level, gdouble level) {
    return has_level ? g_strdup_printf("%g dBm", level) : g_strdup("—");
}

static void set_status(App *app, const gchar *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    gchar *text = g_strdup_vprintf(fmt, args);
    va_end(args);
    gtk_label_set_text(GTK_LABEL(app->status_label), text);
    g_free(text);
}

static void set_visible(GtkWidget *widget, gboolean visible) {
    gtk_widget_set_visible(widget, visible);
}

static void cancel_db_network_load(App *app);

static void on_destroy(GtkWidget *widget, gpointer data) {
    (void)widget;
    App *app = data;
    if (app->db_filter_source) {
        g_source_remove(app->db_filter_source);
        app->db_filter_source = 0;
    }
    cancel_db_network_load(app);
    gtk_main_quit();
}

/* ------------------------------------------------------------------ */
/* filtering / sorting                                                 */
/* ------------------------------------------------------------------ */

static gboolean record_matches(App *app, WifiRecord *r) {
    if (app->source_filter && *app->source_filter &&
        (!r->source_file || !strstr(r->source_file, app->source_filter)))
        return FALSE;
    if (app->query && *app->query) {
        GString *hay = g_string_new("");
        g_string_append_printf(hay, "%s %s %s %s %s %s", r->ssid, r->bssid, r->vendor,
                               r->capabilities, r->band,
                               r->has_channel ? g_strdup_printf("%g", r->channel) : "");
        gchar *low = g_utf8_strdown(hay->str, -1);
        gboolean found = strstr(low, app->query) != NULL;
        g_free(low);
        g_string_free(hay, TRUE);
        if (!found) return FALSE;
    }
    if (app->tag_filter && g_strcmp0(app->tag_filter, "all") != 0) {
        gboolean found = FALSE;
        for (guint i = 0; i < r->tags->len; i++)
            if (g_strcmp0(g_ptr_array_index(r->tags, i), app->tag_filter) == 0) { found = TRUE; break; }
        if (!found) return FALSE;
    }
    if (app->band_filter && g_strcmp0(app->band_filter, "all") != 0 &&
        g_strcmp0(r->band, app->band_filter) != 0) return FALSE;
    if (app->channel_filter > 0 &&
        (!r->has_channel || (gint)r->channel != app->channel_filter)) return FALSE;
    if (app->annotation_filter == 1 && r->annotation_ids->len == 0) return FALSE;
    if (app->annotation_filter == 2 && r->annotation_ids->len > 0) return FALSE;
    return TRUE;
}

static void rebuild_filtered(App *app) {
    g_ptr_array_set_size(app->filtered, 0);
    for (guint i = 0; i < app->ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->ds->records, i);
        if (record_matches(app, r)) g_ptr_array_add(app->filtered, r);
    }
    dataset_sort_records(app->filtered, app->sort_key, app->sort_ascending);
}

static void reselect_record(App *app) {
    if (!app->selected || app->view != VIEW_OBSERVATIONS) return;
    GtkTreeModel *model = GTK_TREE_MODEL(app->store_obs);
    GtkTreeIter iter;
    gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
    while (valid) {
        WifiRecord *r = NULL;
        gtk_tree_model_get(model, &iter, OBS_POINTER, &r, -1);
        if (r == app->selected) {
            GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->tree_obs));
            gtk_tree_selection_select_iter(sel, &iter);
            return;
        }
        valid = gtk_tree_model_iter_next(model, &iter);
    }
}

/* ------------------------------------------------------------------ */
/* view rebuild                                                        */
/* ------------------------------------------------------------------ */

/* "/home/x/Logs/a.zip :: WiFi.csv" -> "a.zip › WiFi.csv" (plain text) */
static gchar *source_short(const gchar *source) {
    if (!source || !*source) return g_strdup("—");
    gchar **parts = g_strsplit(source, " :: ", -1);
    gchar *base = g_path_get_basename(parts[0]);
    GString *out = g_string_new(base);
    for (guint i = 1; parts[i]; i++) g_string_append_printf(out, " › %s", parts[i]);
    g_free(base);
    g_strfreev(parts);
    return g_string_free(out, FALSE);
}

static void append_breaker_row(App *app, Annotation *ann) {
    GtkTreeIter iter;
    gtk_list_store_append(app->store_obs, &iter);
    gchar *text = g_strdup_printf("NOTE  %s", ann->text);
    gchar *meta = g_strdup_printf("%s · %s", ann->source_file ? ann->source_file : "manual",
                                  ann->time_raw ? ann->time_raw : "");
    (void)meta;
    gchar *pos = ann->has_location ? g_strdup_printf("%.5f, %.5f", ann->latitude, ann->longitude) : g_strdup("—");
    gchar *when = format_timestamp(ann->timestamp_ms, ann->time_raw);
    gtk_list_store_set(app->store_obs, &iter,
                       OBS_SSID, text,
                       OBS_BSSID, "",
                       OBS_TAGS, "annotation",
                       OBS_CHANNEL, "",
                       OBS_FREQUENCY, "",
                       OBS_SIGNAL, "",
                       OBS_BAND, "",
                       OBS_VENDOR, "",
                       OBS_TIME, when,
                       OBS_POSITION, pos,
                       OBS_BW, "",
                       OBS_PHY, "",
                       OBS_COUNTRY, "",
                       OBS_WPS, "",
                       OBS_BG, NULL,
                       OBS_POINTER, NULL,
                       -1);
    g_free(text);
    g_free(meta);
    g_free(pos);
    g_free(when);
}

static void rebuild_observations(App *app) {
    gtk_list_store_clear(app->store_obs);

    GPtrArray *anns = NULL;
    if (app->breakers && app->sort_key == SORT_TIMESTAMP) {
        anns = g_ptr_array_new();
        for (guint i = 0; i < app->ds->annotations->len; i++) {
            Annotation *a = g_ptr_array_index(app->ds->annotations, i);
            if (a->timestamp_ms) g_ptr_array_add(anns, a);
        }
        /* sort annotations in the same direction as the stream */
        for (guint i = 0; i + 1 < anns->len; i++) {
            for (guint j = i + 1; j < anns->len; j++) {
                Annotation *a = g_ptr_array_index(anns, i);
                Annotation *b = g_ptr_array_index(anns, j);
                gboolean swap = app->sort_ascending ? (a->timestamp_ms > b->timestamp_ms)
                                                    : (a->timestamp_ms < b->timestamp_ms);
                if (swap) {
                    g_ptr_array_index(anns, i) = b;
                    g_ptr_array_index(anns, j) = a;
                }
            }
        }
    }

    guint ai = 0;
    PangoLayout *sec_layout = gtk_widget_create_pango_layout(app->tree_obs, NULL);
    GHashTable *sec_seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gint sec_width = 0;
    for (guint i = 0; i < app->filtered->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->filtered, i);
        if (anns) {
            while (ai < anns->len) {
                Annotation *a = g_ptr_array_index(anns, ai);
                gboolean insert = app->sort_ascending
                    ? a->timestamp_ms <= r->timestamp_ms
                    : a->timestamp_ms >= r->timestamp_ms;
                if (!insert) break;
                append_breaker_row(app, a);
                ai++;
            }
        }
        GtkTreeIter iter;
        gtk_list_store_append(app->store_obs, &iter);
        gchar *tags = tags_join(r->tags, 0, FALSE);
        if (!g_hash_table_contains(sec_seen, tags)) {
            gint w = 0;
            g_hash_table_add(sec_seen, g_strdup(tags));
            pango_layout_set_text(sec_layout, tags, -1);
            pango_layout_get_pixel_size(sec_layout, &w, NULL);
            if (w > sec_width) sec_width = w;
        }
        gchar *channel = r->has_channel ? g_strdup_printf("%g", r->channel) : g_strdup("—");
        gchar *freq = r->has_frequency ? g_strdup_printf("%g MHz", r->frequency) : g_strdup("—");
        gchar *signal = signal_text(r->has_level, r->level);
        gchar *time = format_timestamp(r->timestamp_ms, r->time_raw);
        gchar *position = r->has_location ? g_strdup_printf("%.5f, %.5f", r->latitude, r->longitude) : g_strdup("—");
        gchar *bw = r->has_bw_mhz ? g_strdup_printf("%g MHz", r->bw_mhz) : g_strdup("—");
        gchar *phy = (r->phy && *r->phy) ? g_strdup(r->phy) : g_strdup("—");
        gchar *country = (r->country && *r->country) ? g_strdup(r->country) : g_strdup("—");
        gchar *wps = (r->wps_manufacturer && *r->wps_manufacturer && r->wps_model && *r->wps_model)
            ? g_strdup_printf("%s %s", r->wps_manufacturer, r->wps_model)
            : ((r->wps_manufacturer && *r->wps_manufacturer) ? g_strdup(r->wps_manufacturer)
            : ((r->wps_model && *r->wps_model) ? g_strdup(r->wps_model) : g_strdup("—")));
        gtk_list_store_set(app->store_obs, &iter,
                           OBS_SSID, r->ssid,
                           OBS_BSSID, *r->bssid ? r->bssid : "—",
                           OBS_TAGS, tags,
                           OBS_CHANNEL, channel,
                           OBS_FREQUENCY, freq,
                           OBS_SIGNAL, signal,
                           OBS_BAND, r->band,
                           OBS_VENDOR, r->vendor,
                           OBS_TIME, time,
                           OBS_POSITION, position,
                           OBS_BW, bw,
                           OBS_PHY, phy,
                           OBS_COUNTRY, country,
                           OBS_WPS, wps,
                           OBS_BG, NULL,
                           OBS_POINTER, r,
                           -1);
        g_free(tags);
        g_free(channel);
        g_free(freq);
        g_free(signal);
        g_free(time);
        g_free(position);
        g_free(bw);
        g_free(phy);
        g_free(country);
        g_free(wps);
    }
    /* the SECURITY column is as wide as the longest full tag list */
    if (sec_width > 0)
        gtk_tree_view_column_set_min_width(app->sec_column, sec_width + 28);
    g_object_unref(sec_layout);
    g_hash_table_destroy(sec_seen);
    if (anns) {
        while (ai < anns->len) {
            append_breaker_row(app, g_ptr_array_index(anns, ai));
            ai++;
        }
        g_ptr_array_free(anns, TRUE);
    }
    reselect_record(app);
}

static void rebuild_groups(App *app, gboolean by_bssid) {
    GtkListStore *store = by_bssid ? app->store_bssid : app->store_ssid;
    gtk_list_store_clear(store);
    GPtrArray *aggregates = dataset_aggregate(app->ds, by_bssid);
    for (guint i = 0; i < aggregates->len; i++) {
        Aggregate *a = g_ptr_array_index(aggregates, i);
        GtkTreeIter iter;
        gtk_list_store_append(store, &iter);
        gchar *strongest = a->has_strongest ? g_strdup_printf("%g dBm", a->strongest) : g_strdup("—");
        gchar *channels = channels_join(a->channels, 8);
        gchar *extra = by_bssid ? g_strdup(a->vendor ? a->vendor : "Unknown OUI")
                                : g_strdup_printf("%u channels", a->distinct_channels);
        gtk_list_store_set(store, &iter,
                           AGG_KEY, a->key,
                           AGG_COUNT, a->count,
                           AGG_STRONGEST, strongest,
                           AGG_CHANNELS, channels,
                           AGG_EXTRA, extra,
                           -1);
        g_free(strongest);
        g_free(channels);
        g_free(extra);
    }
    g_ptr_array_unref(aggregates);
}

static void rebuild_all(App *app);
static void rebuild_networks(App *app);

static gboolean db_row_matches(App *app, const gchar *ssid, const gchar *bssid,
                               const gchar *vendor, const gchar *tags,
                               guint obs, gboolean has_gps);

static void restore_network_sort(App *app) {
    if (!app->network_sort_suspended || !app->tree_network) return;
    GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(app->tree_network));
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                         app->network_sort_id,
                                         app->network_sort_order);
    app->network_sort_suspended = FALSE;
}

static void cancel_db_network_load(App *app) {
    if (!app->network_load_source) return;
    DbNetworkLoad *load = g_object_get_data(G_OBJECT(app->window), "db-network-load");
    g_source_remove(app->network_load_source);
    app->network_load_source = 0;
    g_object_set_data(G_OBJECT(app->window), "db-network-load", NULL);
    if (load) {
        wifi_db_network_reader_close(load->reader);
        g_free(load);
    }
    restore_network_sort(app);
}

static void append_db_network_row(App *app, DbNetwork *n) {
    gchar *range = n->has_signal
        ? g_strdup_printf("%g … %g (avg %.1f)", n->signal_min, n->signal_max, n->signal_avg)
        : g_strdup("—");
    gchar *tags = n->security_tags && *n->security_tags ? g_strdup(n->security_tags) : g_strdup("—");
    gchar *fpos = n->has_first_loc ? g_strdup_printf("%.5f, %.5f", n->first_lat, n->first_lon) : g_strdup("—");
    gchar *lpos = n->has_last_loc ? g_strdup_printf("%.5f, %.5f", n->last_lat, n->last_lon) : g_strdup("—");
    gchar *extra_one = n->extra && *n->extra ? g_strdup(n->extra) : g_strdup("—");
    gchar *bw = extra_lookup(n->network_extra, "bw_mhz");
    gchar *phy = extra_lookup(n->network_extra, "phy");
    gchar *country = extra_lookup(n->network_extra, "country");
    gchar *wps = extra_lookup(n->network_extra, "wps_manufacturer");
    gchar *wpsm = extra_lookup(n->network_extra, "wps_model");
    gchar *wps_text = wps && wpsm && *wps && *wpsm ? g_strdup_printf("%s %s", wps, wpsm)
        : (wps && *wps ? g_strdup(wps) : (wpsm && *wpsm ? g_strdup(wpsm) : NULL));
    GtkTreeIter iter;
    gtk_list_store_append(app->store_network, &iter);
    gtk_list_store_set(app->store_network, &iter,
                       NET_BSSID, n->bssid,
                       NET_SSID, *n->ssid ? n->ssid : "<hidden SSID>",
                       NET_OBS, n->obs_count,
                       NET_RANGE, range,
                       NET_CHANNELS, *n->channels ? n->channels : "—",
                       NET_TAGS, tags,
                       NET_FIRST, n->first_seen_text && *n->first_seen_text ? n->first_seen_text : "—",
                       NET_VENDOR, n->vendor,
                       NET_FIRST_POS, fpos,
                       NET_LAST_POS, lpos,
                       NET_EXTRA, extra_one,
                       NET_BW, bw && *bw ? bw : "—",
                       NET_PHY, phy && *phy ? phy : "—",
                       NET_COUNTRY, country && *country ? country : "—",
                       NET_WPS, wps_text ? wps_text : "—",
                       NET_GPS, n->gps_count,
                       -1);
    g_free(range); g_free(tags); g_free(fpos); g_free(lpos); g_free(extra_one);
    g_free(bw); g_free(phy); g_free(country); g_free(wps); g_free(wpsm); g_free(wps_text);
}

static gboolean load_db_network_batch(gpointer data) {
    DbNetworkLoad *load = data;
    App *app = load->app;
    gint64 deadline = g_get_monotonic_time() + 8000;
    gchar *error = NULL;

    while (g_get_monotonic_time() < deadline) {
        DbNetwork *n = wifi_db_network_reader_next(load->reader, &error);
        if (error) break;
        if (!n) {
            load->eof = TRUE;
            break;
        }
        load->loaded++;
        load->observations += n->obs_count;
        if (n->vendor && *n->vendor && g_strcmp0(n->vendor, "Unknown OUI") != 0 &&
            !g_str_has_prefix(n->vendor, "Randomized")) load->vendors++;
        if (n->gps_count) load->gps++;
        if (db_row_matches(app, n->ssid, n->bssid, n->vendor, n->security_tags,
                           n->obs_count, n->gps_count > 0)) {
            append_db_network_row(app, n);
        }
        db_network_free(n);
    }

    gboolean done = error != NULL || load->eof;
    /* count up while loading ("…" = not final), never leave the session totals */
    const guint totals[4] = { load->loaded, load->observations, load->vendors, load->gps };
    for (guint i = 0; i < 4; i++) {
        if (!app->db_stat[i]) continue;
        gchar *val = g_strdup_printf(done ? "%u" : "%u…", totals[i]);
        gtk_label_set_text(GTK_LABEL(app->db_stat[i]), val);
        g_free(val);
    }
    if (error) {
        set_status(app, "DB: %s", error);
        g_free(error);
    }
    if (done) {
        app->network_load_source = 0;
        g_object_set_data(G_OBJECT(app->window), "db-network-load", NULL);
        wifi_db_network_reader_close(load->reader);
        restore_network_sort(app);
        g_free(load);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static gboolean rebuild_networks_timeout(gpointer data) {
    App *app = data;
    app->db_filter_source = 0;
    rebuild_networks(app);
    return G_SOURCE_REMOVE;
}

static void on_db_filter_changed(GtkWidget *w, gpointer data) {
    (void)w;
    App *app = data;
    if (app->db_filter_source) g_source_remove(app->db_filter_source);
    app->db_filter_source = g_timeout_add(180, rebuild_networks_timeout, app);
}

static gboolean db_row_matches(App *app, const gchar *ssid, const gchar *bssid,
                               const gchar *vendor, const gchar *tags,
                               guint obs, gboolean has_gps) {
    if (app->db_min_obs &&
        obs < (guint)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->db_min_obs))) return FALSE;
    if (app->db_gps && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app->db_gps)) && !has_gps) return FALSE;
    if (app->db_tag) {
        gchar *t = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->db_tag));
        gboolean ok = !t || !*t || g_strcmp0(t, "All tags") == 0 || (tags && strstr(tags, t));
        g_free(t);
        if (!ok) return FALSE;
    }
    if (app->db_search) {
        const gchar *q = gtk_entry_get_text(GTK_ENTRY(app->db_search));
        if (q && *q) {
            gchar *hay = g_strdup_printf("%s %s %s %s", ssid ? ssid : "", bssid ? bssid : "",
                                         vendor ? vendor : "", tags ? tags : "");
            gchar *low = g_utf8_strdown(hay, -1);
            gchar *ql = g_utf8_strdown(q, -1);
            gboolean found = strstr(low, ql) != NULL;
            g_free(hay); g_free(low); g_free(ql);
            if (!found) return FALSE;
        }
    }
    return TRUE;
}

static void on_source_changed(GtkWidget *w, gpointer data) {
    (void)w;
    App *app = data;
    gchar *sel = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->source_combo));
    g_free(app->source_filter);
    app->source_filter = sel;
    rebuild_all(app);
}

static void populate_source_combo(App *app) {
    if (!app->source_combo) return;
    gchar *keep = g_strdup(app->source_filter ? app->source_filter : "");
    g_signal_handlers_block_by_func(app->source_combo, (gpointer)on_source_changed, app);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(app->source_combo));
    for (guint i = 0; i < app->ds->sources->len; i++) {
        gchar *base = g_path_get_basename(g_ptr_array_index(app->ds->sources, i));
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->source_combo), base);
        g_free(base);
    }
    gint n = app->ds->sources->len;
    gint active = n ? n - 1 : -1;
    for (gint i = 0; i < n; i++) {
        gchar *t = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->source_combo));
        (void)t;
        GtkTreeModel *m = gtk_combo_box_get_model(GTK_COMBO_BOX(app->source_combo));
        GtkTreeIter it; gchar *text = NULL;
        gtk_tree_model_iter_nth_child(m, &it, NULL, i);
        gtk_tree_model_get(m, &it, 0, &text, -1);
        if (keep && *keep && g_strcmp0(text, keep) == 0) active = i;
        g_free(text);
    }
    if (n) gtk_combo_box_set_active(GTK_COMBO_BOX(app->source_combo), active);
    g_signal_handlers_unblock_by_func(app->source_combo, (gpointer)on_source_changed, app);
    gchar *sel = n ? gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->source_combo)) : NULL;
    g_free(app->source_filter);
    app->source_filter = sel;
    g_free(keep);
}

static void populate_compare_list(App *app) {
    if (!app->compare_list) return;
    GList *ch = gtk_container_get_children(GTK_CONTAINER(app->compare_list));
    for (GList *l = ch; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(ch);
    for (guint i = 0; i < app->ds->sources->len; i++) {
        const gchar *s = g_ptr_array_index(app->ds->sources, i);
        gchar *base = g_path_get_basename(s);
        GtkWidget *cb = gtk_check_button_new_with_label(base);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cb), TRUE);
        g_object_set_data_full(G_OBJECT(cb), "src", g_strdup(s), g_free);
        gtk_list_box_insert(GTK_LIST_BOX(app->compare_list), cb, -1);
        g_free(base);
    }
    gtk_widget_show_all(app->compare_list);
}

static void populate_db_tag_combo(App *app) {
    if (!app->db_tag || !app->tag_combo) return;
    gchar *keep = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->db_tag));
    g_signal_handlers_block_by_func(app->db_tag, (gpointer)on_db_filter_changed, app);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(app->db_tag));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->db_tag), "All tags");
    GtkTreeModel *m = gtk_combo_box_get_model(GTK_COMBO_BOX(app->tag_combo));
    gint n = gtk_tree_model_iter_n_children(m, NULL);
    gint active = 0;
    for (gint i = 1; i < n; i++) {
        GtkTreeIter it; gchar *text = NULL;
        gtk_tree_model_iter_nth_child(m, &it, NULL, i);
        gtk_tree_model_get(m, &it, 0, &text, -1);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->db_tag), text);
        if (keep && g_strcmp0(text, keep) == 0) active = i;
        g_free(text);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->db_tag), active);
    g_signal_handlers_unblock_by_func(app->db_tag, (gpointer)on_db_filter_changed, app);
    g_free(keep);
}

static void on_compare_run(GtkButton *b, gpointer data) {
    (void)b;
    App *app = data;
    GPtrArray *sel = g_ptr_array_new();
    GList *ch = gtk_container_get_children(GTK_CONTAINER(app->compare_list));
    for (GList *l = ch; l; l = l->next)
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(l->data)))
            g_ptr_array_add(sel, (gpointer)g_object_get_data(G_OBJECT(l->data), "src"));
    g_list_free(ch);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->compare_output));
    gtk_text_buffer_set_text(buf, "", -1);
    if (sel->len < 2) {
        gtk_text_buffer_set_text(buf, "Select at least two captures to compare.", -1);
        g_ptr_array_free(sel, TRUE);
        return;
    }
    GtkTextIter end;
    for (guint i = 0; i < sel->len; i++)
        for (guint j = i + 1; j < sel->len; j++) {
            CompareResult *r = compare_captures(app->ds, g_ptr_array_index(sel, i),
                                                g_ptr_array_index(sel, j), 90);
            if (!r) continue;
            gchar *ba = g_path_get_basename(g_ptr_array_index(sel, i));
            gchar *bb = g_path_get_basename(g_ptr_array_index(sel, j));
            gchar *block = g_strdup_printf("%s  ×  %s\nverdict: %s | jaccard %.3f | common %u | strong %u | rare %u\n%s\n\n",
                                           ba, bb, r->verdict, r->jaccard,
                                           r->common_bssids->len, r->strong_matches->len,
                                           r->rare_matches->len, r->summary);
            g_free(ba); g_free(bb);
            gtk_text_buffer_get_end_iter(buf, &end);
            gtk_text_buffer_insert(buf, &end, block, -1);
            g_free(block);
            compare_result_free(r);
        }
    g_ptr_array_free(sel, TRUE);
}

static void rebuild_networks(App *app) {
    if (app->db_filter_source) {
        g_source_remove(app->db_filter_source);
        app->db_filter_source = 0;
    }
    cancel_db_network_load(app);
    gtk_list_store_clear(app->store_network);
    gboolean from_db = app->db_toggle &&
        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app->db_toggle));
    guint n_net = 0, n_obs = 0, n_vend = 0, n_gps = 0;

    if (from_db) {
        gchar *error = NULL;
        WifiDbNetworkReader *reader = wifi_db_network_reader_open(app->db_path, &error);
        if (!reader) {
            set_status(app, "DB: %s", error ? error : "could not open database");
            g_free(error);
            return;
        }
        DbNetworkLoad *load = g_new0(DbNetworkLoad, 1);
        load->app = app;
        load->reader = reader;
        GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(app->tree_network));
        if (!gtk_tree_sortable_get_sort_column_id(GTK_TREE_SORTABLE(model),
                                                  &app->network_sort_id,
                                                  &app->network_sort_order)) {
            app->network_sort_id = GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID;
            app->network_sort_order = GTK_SORT_ASCENDING;
        }
        app->network_sort_suspended = TRUE;
        gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(model),
                                             GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID,
                                             GTK_SORT_ASCENDING);
        g_object_set_data(G_OBJECT(app->window), "db-network-load", load);
        for (guint i = 0; i < 4; i++)
            if (app->db_stat[i]) gtk_label_set_text(GTK_LABEL(app->db_stat[i]), "0…");
        app->network_load_source = g_idle_add(load_db_network_batch, load);
        return;
    } else {
        guint count = 0;
        NetworkEntry **entries = dataset_networks_sorted(app->ds, &count);
        for (guint i = 0; i < count; i++) {
            NetworkEntry *e = entries[i];
            n_net++; n_obs += e->obs_count;
            if (e->vendor && *e->vendor && g_strcmp0(e->vendor, "Unknown OUI") != 0 &&
                !g_str_has_prefix(e->vendor, "Randomized")) n_vend++;
            if (e->gps_count) n_gps++;
            gchar *tagstr = tags_join(e->tags, 0, FALSE);
            if (!db_row_matches(app, e->ssid, e->bssid, e->vendor, tagstr,
                                e->obs_count, e->gps_count > 0)) { g_free(tagstr); continue; }
            gchar *range = e->has_level
                ? g_strdup_printf("%g … %g (avg %.1f)", e->min_level, e->max_level,
                                  e->level_samples ? e->sum_level / (gdouble)e->level_samples : 0.0)
                : g_strdup("—");
            gchar *channels = channels_join(e->channels, 8);
            gchar *first = format_timestamp(e->first_seen, "");
            gchar *fpos = e->has_first_loc ? g_strdup_printf("%.5f, %.5f", e->first_lat, e->first_lon) : g_strdup("—");
            gchar *lpos = e->has_last_loc ? g_strdup_printf("%.5f, %.5f", e->last_lat, e->last_lon) : g_strdup("—");
            gchar *extra_one = e->extra && *e->extra ? g_strdup(e->extra) : g_strdup("—");
            gchar *bw = e->has_bw ? g_strdup_printf("%g", e->bw_mhz) : NULL;
            gchar *phy = e->phys && e->phys->len ? g_strdup((gchar *)g_ptr_array_index(e->phys, 0)) : NULL;
            gchar *country = e->countries && e->countries->len ? g_strdup((gchar *)g_ptr_array_index(e->countries, 0)) : NULL;
            gchar *wps_text = NULL;
            if (e->wps_manus && e->wps_manus->len && e->wps_models && e->wps_models->len)
                wps_text = g_strdup_printf("%s %s", (gchar *)g_ptr_array_index(e->wps_manus, 0),
                                           (gchar *)g_ptr_array_index(e->wps_models, 0));
            else if (e->wps_manus && e->wps_manus->len)
                wps_text = g_strdup((gchar *)g_ptr_array_index(e->wps_manus, 0));
            else if (e->wps_models && e->wps_models->len)
                wps_text = g_strdup((gchar *)g_ptr_array_index(e->wps_models, 0));
            GtkTreeIter iter;
            gtk_list_store_append(app->store_network, &iter);
            gtk_list_store_set(app->store_network, &iter,
                               NET_BSSID, e->bssid,
                               NET_SSID, e->ssid,
                               NET_OBS, e->obs_count,
                               NET_RANGE, range,
                               NET_CHANNELS, channels,
                               NET_TAGS, tagstr,
                               NET_FIRST, first,
                               NET_VENDOR, e->vendor,
                               NET_FIRST_POS, fpos,
                               NET_LAST_POS, lpos,
                               NET_EXTRA, extra_one,
                               NET_BW, bw ? bw : "—",
                               NET_PHY, phy ? phy : "—",
                               NET_COUNTRY, country ? country : "—",
                               NET_WPS, wps_text ? wps_text : "—",
                               NET_GPS, e->gps_count,
                               -1);
            g_free(range); g_free(channels); g_free(first); g_free(tagstr); g_free(fpos); g_free(lpos); g_free(extra_one);
            g_free(bw); g_free(phy); g_free(country); g_free(wps_text);
        }
        network_entries_free(entries);
    }
    gchar *vals[4] = { g_strdup_printf("%u", n_net), g_strdup_printf("%u", n_obs),
                       g_strdup_printf("%u", n_vend), g_strdup_printf("%u", n_gps) };
    for (guint i = 0; i < 4; i++) {
        if (app->db_stat[i]) gtk_label_set_text(GTK_LABEL(app->db_stat[i]), vals[i]);
        g_free(vals[i]);
    }
}

static void refresh_db_info(App *app) {
    if (!app->db_path) return;
    guint networks = 0;
    gchar *updated = NULL;
    if (wifi_db_stats(app->db_path, &networks, &updated, NULL)) {
        GString *safe = g_string_new("");
        g_string_append_printf(safe, "SQLite · %s — %u network%s on record", app->db_path,
                               networks, networks == 1 ? "" : "s");
        if (updated && *updated) {
            g_string_append(safe, ", updated ");
            g_string_append(safe, updated);
        }
        gtk_label_set_text(GTK_LABEL(app->db_info), safe->str);
        gtk_widget_set_tooltip_text(app->db_info, safe->str);
        g_string_free(safe, TRUE);
    } else {
        gtk_label_set_text(GTK_LABEL(app->db_info), "SQLite · no database yet");
    }
    g_free(updated);
}

static void on_db_toggle_toggled(GtkWidget *widget, gpointer data) {
    App *app = data;
    if (!app->db_toggle || !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget))) {
        rebuild_networks(app);
        return;
    }
    guint networks = 0;
    gchar *error = NULL;
    if (!wifi_db_stats(app->db_path, &networks, NULL, &error)) {
        set_status(app, "DB: %s", error ? error : "unavailable");
        g_free(error);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(widget), FALSE);
        return;
    }
    rebuild_networks(app);
    set_status(app, "Network DB: showing %u networks from the persistent database.", networks);
}

static void on_export_db_clicked(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    GDateTime *now = g_date_time_new_now_local();
    gchar *date = g_date_time_format(now, "%Y-%m-%d");
    g_date_time_unref(now);
    gchar *name = g_strdup_printf("wifi-atlas-%s.db", date);
    g_free(date);

    GtkWidget *dialog = gtk_file_chooser_dialog_new("Export SQLite database",
        GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_SAVE,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), name);
    g_free(name);
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "SQLite database");
    gtk_file_filter_add_pattern(filter, "*.db");
    gtk_file_filter_add_pattern(filter, "*.sqlite");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        gchar *error = NULL;
        if (wifi_db_export(app->db_path, path, &error)) {
            guint networks = 0;
            wifi_db_stats(path, &networks, NULL, NULL);
            set_status(app, "Exported SQLite database to %s (%u networks) — open with: sqlite3 %s",
                       path, networks, path);
        } else {
            GtkWidget *warn = gtk_message_dialog_new(GTK_WINDOW(app->window),
                GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                "Export failed:\n%s", error ? error : "unknown error");
            gtk_dialog_run(GTK_DIALOG(warn));
            gtk_widget_destroy(warn);
            g_free(error);
        }
        g_free(path);
    }
    gtk_widget_destroy(dialog);
}

static void rebuild_db_overview(App *app);

/* Map tab: collect the located observations + notes currently in scope.
 * The map keeps copies, so this runs on every rebuild without touching
 * record lifetimes; the first non-empty payload auto-fits the viewport. */
static void add_db_map_point(const gchar *bssid, const gchar *ssid, gdouble lat, gdouble lon,
                             gboolean has_level, gdouble level, gdouble avg, gpointer data) {
    MapPoint *p = g_new0(MapPoint, 1); /* timestamp 0: no walking trail */
    p->latitude = lat;
    p->longitude = lon;
    p->has_level = has_level;
    p->level = level;
    p->level_avg = avg;
    p->bssid = g_strdup(bssid);
    p->ssid = g_strdup(ssid);
    g_ptr_array_add(data, p);
}

static void mark_vehicles(App *app, GPtrArray *pts) {
    GHashTable *set = wifi_db_load_vehicles(app->db_path);
    for (guint i = 0; i < app->ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->ds->records, i);
        gchar *group = extra_lookup(r->extra, "venue_group");
        if (g_strcmp0(group, "10") == 0) g_hash_table_add(set, g_strdup(r->bssid));
        g_free(group);
    }
    for (guint i = 0; i < pts->len; i++) {
        MapPoint *p = g_ptr_array_index(pts, i);
        p->vehicle = p->bssid && g_hash_table_contains(set, p->bssid);
    }
    g_hash_table_unref(set);
}

static void rebuild_map(App *app) {
    GPtrArray *pts = g_ptr_array_new_with_free_func(map_point_free);
    gboolean from_db = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app->map_db));
    if (from_db) {
        gchar *error = NULL;
        if (!wifi_db_each_gps_point(app->db_path, add_db_map_point, pts, &error)) {
            set_status(app, "DB: %s", error ? error : "could not read database");
            g_free(error);
        }
    }
    for (guint i = 0; !from_db && i < app->filtered->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->filtered, i);
        if (!r->has_location) continue;
        MapPoint *p = g_new0(MapPoint, 1);
        p->latitude = r->latitude;
        p->longitude = r->longitude;
        p->has_level = r->has_level;
        p->level = r->level;
        p->level_avg = r->has_level ? r->level : 0.0;
        p->timestamp_ms = r->timestamp_ms;
        p->bssid = g_strdup(r->bssid);
        p->ssid = g_strdup(r->ssid);
        g_ptr_array_add(pts, p);
    }
    GPtrArray *notes = g_ptr_array_new_with_free_func(map_note_free);
    guint located_notes = 0;
    for (guint i = 0; i < app->ds->annotations->len; i++) {
        Annotation *a = g_ptr_array_index(app->ds->annotations, i);
        if (!a->has_location) continue;
        MapNote *n = g_new0(MapNote, 1);
        n->latitude = a->latitude;
        n->longitude = a->longitude;
        n->text = g_strdup(a->text ? a->text : "");
        g_ptr_array_add(notes, n);
        located_notes++;
    }
    guint located = pts->len;
    mark_vehicles(app, pts);
    map_view_set_points(app->map, pts, notes);   /* takes ownership (and clusters) */
    guint clusters = map_view_cluster_count(app->map);

    gchar *msg = g_strdup_printf("%u located observation%s · %u note%s · %u of %u in scope",
                                 located, located == 1 ? "" : "s",
                                 located_notes, located_notes == 1 ? "" : "s",
                                 app->filtered->len, app->ds->records->len);
    if (from_db) {
        g_free(msg);
        msg = g_strdup_printf("%u DB points (all imports, filters not applied) · %u session note%s",
                              located, located_notes, located_notes == 1 ? "" : "s");
    }
    if (clusters) {
        gchar *with_clusters = g_strdup_printf("%s · %u aggregated into %u cluster%s", msg,
                                               located - map_view_unclustered_count(app->map), clusters,
                                               clusters == 1 ? "" : "s");
        g_free(msg);
        msg = with_clusters;
    }
    gtk_label_set_text(GTK_LABEL(app->map_status), msg);
    g_free(msg);
}

static void rebuild_view(App *app) {
    switch (app->view) {
    case VIEW_SSIDS:
        rebuild_groups(app, FALSE);
        break;
    case VIEW_BSSIDS:
        rebuild_groups(app, TRUE);
        break;
    case VIEW_NETWORKS:
        rebuild_networks(app);
        break;
    case VIEW_OVERVIEW:
        break;
    case VIEW_DB_OVERVIEW:
        rebuild_db_overview(app);
        break;
    case VIEW_MAP:
        rebuild_map(app);
        break;
    case VIEW_OBSERVATIONS:
    default:
        rebuild_observations(app);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* stats / insight panels                                              */
/* ------------------------------------------------------------------ */

static void set_stat(App *app, guint index, const gchar *value, const gchar *sub) {
    gtk_label_set_text(GTK_LABEL(app->stat_value[index]), value);
    gtk_label_set_text(GTK_LABEL(app->stat_sub[index]), sub);
}

static void rebuild_stats(App *app) {
    DatasetStats stats = dataset_stats(app->ds);
    gchar *obs = g_strdup_printf("%u", stats.observations);
    gchar *obs_sub = g_strdup_printf("%u in current scope", app->filtered->len);
    gchar *ssid = g_strdup_printf("%u", stats.ssids);
    gchar *ssid_sub = g_strdup_printf("%u distinct BSSIDs", stats.bssids);
    gchar *channels = g_strdup_printf("%u", stats.channels);
    gchar *annotated = g_strdup_printf("%u", stats.annotated);
    gchar *ann_sub = g_strdup_printf("%u notes in workspace", stats.annotations);
    gchar *oui = g_strdup_printf("%u%%", stats.bssids
        ? (guint)((gdouble)stats.vendors / (gdouble)stats.bssids * 100.0 + 0.5) : 0);
    gchar *oui_sub = g_strdup_printf("%u vendors resolved", stats.vendors);
    set_stat(app, 0, obs, obs_sub);
    set_stat(app, 1, ssid, ssid_sub);
    set_stat(app, 2, channels, "derived from frequency");
    set_stat(app, 3, annotated, ann_sub);
    set_stat(app, 4, oui, oui_sub);
    g_free(obs); g_free(obs_sub); g_free(ssid); g_free(ssid_sub);
    g_free(channels); g_free(annotated); g_free(ann_sub); g_free(oui); g_free(oui_sub);
}

/* one ranked row inside a security panel grid */
static void attach_rank_row(GtkWidget *grid, guint row, guint rank, const gchar *label_text,
                            const gchar *chip_css, gdouble pct, const gchar *count_text,
                            const gchar *sub_text) {
    gchar *rank_text = g_strdup_printf("%02u", rank);
    GtkWidget *rank_label = label_new(rank_text, "rank", 0);
    GtkWidget *chip = label_new(label_text, chip_css, 0);
    gtk_label_set_ellipsize(GTK_LABEL(chip), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(chip, FALSE);
    gtk_widget_set_valign(chip, GTK_ALIGN_CENTER);

    GtkWidget *bar = gtk_progress_bar_new();
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), MIN(pct, 100.0) / 100.0);
    gchar *pct_text = g_strdup_printf("%.1f%%", pct);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), pct_text);
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(bar), TRUE);
    gtk_widget_set_hexpand(bar, TRUE);
    gtk_widget_set_valign(bar, GTK_ALIGN_CENTER);
    g_free(pct_text);

    GtkWidget *count_label = label_new(count_text, "mono", 1);
    GtkWidget *sub_label = sub_text ? label_new(sub_text, "muted small", 1) : NULL;

    gtk_grid_attach(GTK_GRID(grid), rank_label, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), chip, 1, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), bar, 2, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), count_label, 3, row, 1, 1);
    if (sub_label) gtk_grid_attach(GTK_GRID(grid), sub_label, 4, row, 1, 1);
    g_free(rank_text);
}

static void attach_rarest_head(GtkWidget *grid, guint row) {
    GtkWidget *head = label_new("RAREST", "kicker", 0);
    gtk_widget_set_margin_top(head, 4);
    gtk_grid_attach(GTK_GRID(grid), head, 0, row, 5, 1);
}

/* Single security tags ranked across networks: each row shows how many
 * networks carry the tag, how many raw observations carry it, plus a
 * RAREST section when there are more tags than the common section. */
static void rebuild_tag_panel(App *app) {
    clear_container(GTK_CONTAINER(app->tag_grid));

    GPtrArray *net_counts = dataset_tag_counts_networks(app->ds);
    GPtrArray *obs_counts = dataset_tag_counts(app->ds);
    guint n = net_counts->len;

    if (!n) {
        GtkWidget *empty = label_new("Import a capture to rank security tags.", "muted", 0);
        gtk_grid_attach(GTK_GRID(app->tag_grid), empty, 0, 0, 5, 1);
    } else {
        guint common = MIN(4, n);
        guint rarest = n > common ? MIN(2, n - common) : 0;
        guint row = 0;
        for (guint i = 0; i < common; i++, row++) {
            TagCount *tc = g_ptr_array_index(net_counts, i);
            guint obs = 0;
            for (guint j = 0; j < obs_counts->len; j++) {
                TagCount *oc = g_ptr_array_index(obs_counts, j);
                if (g_strcmp0(oc->tag, tc->tag) == 0) { obs = oc->count; break; }
            }
            gchar *nets_text = g_strdup_printf("%u nets", tc->count);
            gchar *obs_text = g_strdup_printf("%u obs", obs);
            attach_rank_row(app->tag_grid, row, i + 1, tc->tag, "tag-chip", tc->pct,
                            nets_text, obs_text);
            g_free(nets_text);
            g_free(obs_text);
        }
        if (rarest) {
            attach_rarest_head(app->tag_grid, row++);
            for (guint k = 0; k < rarest; k++, row++) {
                TagCount *tc = g_ptr_array_index(net_counts, n - 1 - k);
                guint obs = 0;
                for (guint j = 0; j < obs_counts->len; j++) {
                    TagCount *oc = g_ptr_array_index(obs_counts, j);
                    if (g_strcmp0(oc->tag, tc->tag) == 0) { obs = oc->count; break; }
                }
                gchar *nets_text = g_strdup_printf("%u nets", tc->count);
                gchar *obs_text = g_strdup_printf("%u obs", obs);
                attach_rank_row(app->tag_grid, row, n - k, tc->tag, "tag-chip-rare", tc->pct,
                                nets_text, obs_text);
                g_free(nets_text);
                g_free(obs_text);
            }
        }
    }
    gtk_widget_show_all(app->tag_grid);

    if (n) {
        TagCount *most = g_ptr_array_index(net_counts, 0);
        TagCount *least = g_ptr_array_index(net_counts, n - 1);
        guint networks = g_hash_table_size(app->ds->networks);
        gchar *footer = g_strdup_printf(
            "Most common  %s (%u)   ·   Rarest  %s (%u)   ·   %u tags / %u networks",
            most->tag, most->count, least->tag, least->count, n, networks);
        gtk_label_set_text(GTK_LABEL(app->tag_footer), footer);
        g_free(footer);
    } else {
        gtk_label_set_text(GTK_LABEL(app->tag_footer),
                           "Most common  —   ·   Rarest  —");
    }
    g_ptr_array_unref(net_counts);
    g_ptr_array_unref(obs_counts);
}

/* Full security combos (the tag set a network broadcasts), ranked by how
 * many networks carry that exact combo. */
static void rebuild_combo_panel(App *app) {
    clear_container(GTK_CONTAINER(app->combo_grid));

    GPtrArray *combos = dataset_combo_counts(app->ds);
    guint n = combos->len;

    if (!n) {
        GtkWidget *empty = label_new("Import a capture to profile security combos.", "muted", 0);
        gtk_grid_attach(GTK_GRID(app->combo_grid), empty, 0, 0, 5, 1);
    } else {
        guint common = MIN(4, n);
        guint rarest = n > common ? MIN(2, n - common) : 0;
        guint row = 0;
        for (guint i = 0; i < common; i++, row++) {
            TagCount *tc = g_ptr_array_index(combos, i);
            gchar *nets_text = g_strdup_printf("%u nets", tc->count);
            attach_rank_row(app->combo_grid, row, i + 1, tc->tag, "combo-chip", tc->pct,
                            nets_text, NULL);
            g_free(nets_text);
        }
        if (rarest) {
            attach_rarest_head(app->combo_grid, row++);
            for (guint k = 0; k < rarest; k++, row++) {
                TagCount *tc = g_ptr_array_index(combos, n - 1 - k);
                gchar *nets_text = g_strdup_printf("%u nets", tc->count);
                attach_rank_row(app->combo_grid, row, n - k, tc->tag, "combo-chip-rare", tc->pct,
                                nets_text, NULL);
                g_free(nets_text);
            }
        }
    }
    gtk_widget_show_all(app->combo_grid);

    if (n) {
        TagCount *most = g_ptr_array_index(combos, 0);
        TagCount *least = g_ptr_array_index(combos, n - 1);
        gchar *footer = g_strdup_printf(
            "Most common  %s (%u)   ·   Rarest  %s (%u)   ·   %u profiles",
            most->tag, most->count, least->tag, least->count, n);
        gtk_label_set_text(GTK_LABEL(app->combo_footer), footer);
        g_free(footer);
    } else {
        gtk_label_set_text(GTK_LABEL(app->combo_footer), "No networks yet.");
    }
    g_ptr_array_unref(combos);
}

static void rebuild_band_panel(App *app) {
    clear_container(GTK_CONTAINER(app->band_grid));
    const gchar *bands[] = { "2.4 GHz", "5 GHz", "6 GHz", "Unknown band" };
    const gchar *colors[] = { "band-24", "band-5", "band-6", "band-unknown" };
    for (guint i = 0; i < G_N_ELEMENTS(bands); i++) {
        guint count = 0;
        for (guint r = 0; r < app->ds->records->len; r++) {
            WifiRecord *rec = g_ptr_array_index(app->ds->records, r);
            if (g_strcmp0(rec->band, bands[i]) == 0) count++;
        }
        gdouble pct = app->ds->records->len
            ? (gdouble)count * 100.0 / (gdouble)app->ds->records->len : 0;
        gchar *count_text = g_strdup_printf("%u", count);
        gchar *pct_text = g_strdup_printf("%.1f%%", pct);

        GtkWidget *band_label = label_new(bands[i], "mono", 0);
        GtkWidget *bar = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), MIN(pct, 100.0) / 100.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), pct_text);
        gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(bar), TRUE);
        gtk_widget_set_hexpand(bar, TRUE);
        add_class(bar, colors[i]);
        GtkWidget *count_label = label_new(count_text, "mono", 1);

        gtk_grid_attach(GTK_GRID(app->band_grid), band_label, 0, i, 1, 1);
        gtk_grid_attach(GTK_GRID(app->band_grid), bar, 1, i, 1, 1);
        gtk_grid_attach(GTK_GRID(app->band_grid), count_label, 2, i, 1, 1);
        g_free(count_text);
        g_free(pct_text);
    }
    gtk_widget_show_all(app->band_grid);
    DatasetStats stats = dataset_stats(app->ds);
    gchar *footer = g_strdup_printf("OUI resolved  %u vendors   ·   annotations  %u",
                                    stats.vendors, stats.annotations);
    gtk_label_set_text(GTK_LABEL(app->band_footer), footer);
    g_free(footer);
}

/* ------------------------------------------------------------------ */
/* inspector                                                           */
/* ------------------------------------------------------------------ */

/* ---- channels: most common / rarest, per band and overall ---- */
typedef struct {
    gchar *band;
    gdouble channel;
    guint obs;
    GHashTable *bssids;       /* distinct networks seen on this channel */
} ChanStat;

static void chan_stat_free(gpointer p) {
    ChanStat *c = p;
    g_free(c->band);
    g_hash_table_destroy(c->bssids);
    g_free(c);
}

static inline guint chan_nets(const ChanStat *c) { return g_hash_table_size(c->bssids); }

/* most common = most networks (then most observations, then lowest channel);
 * rarest = fewest networks (then fewest observations, then lowest channel) */
static void channel_extremes(GHashTable *stats, const gchar *band,
                             ChanStat **most, ChanStat **rare, guint *rare_tied,
                             guint *channels) {
    *most = *rare = NULL;
    *rare_tied = 0;
    *channels = 0;
    GHashTableIter it;
    gpointer v;
    g_hash_table_iter_init(&it, stats);
    while (g_hash_table_iter_next(&it, NULL, &v)) {
        ChanStat *c = v;
        if (band && g_strcmp0(c->band, band) != 0) continue;
        (*channels)++;
        if (!*most) { *most = *rare = c; continue; }
        guint n = chan_nets(c), mn = chan_nets(*most), rn = chan_nets(*rare);
        if (n > mn || (n == mn && (c->obs > (*most)->obs ||
            (c->obs == (*most)->obs && c->channel < (*most)->channel)))) *most = c;
        if (n < rn || (n == rn && (c->obs < (*rare)->obs ||
            (c->obs == (*rare)->obs && c->channel < (*rare)->channel)))) *rare = c;
    }
    if (*rare) {
        guint rn = chan_nets(*rare);
        g_hash_table_iter_init(&it, stats);
        while (g_hash_table_iter_next(&it, NULL, &v)) {
            ChanStat *c = v;
            if (band && g_strcmp0(c->band, band) != 0) continue;
            if (chan_nets(c) == rn) (*rare_tied)++;
        }
        if (*rare_tied) (*rare_tied)--;
    }
}

static void rebuild_channel_panel(App *app) {
    clear_container(GTK_CONTAINER(app->chan_grid));

    GHashTable *stats = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, chan_stat_free);
    for (guint i = 0; i < app->ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->ds->records, i);
        if (!r->has_channel) continue;
        gchar *key = g_strdup_printf("%s|%g", r->band, r->channel);
        ChanStat *c = g_hash_table_lookup(stats, key);
        if (!c) {
            c = g_new0(ChanStat, 1);
            c->band = g_strdup(r->band);
            c->channel = r->channel;
            c->bssids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
            g_hash_table_insert(stats, key, c);
        } else {
            g_free(key);
        }
        c->obs++;
        g_hash_table_add(c->bssids, g_strdup(r->bssid));
    }

    if (g_hash_table_size(stats) == 0) {
        gtk_grid_attach(GTK_GRID(app->chan_grid),
                        label_new("Import a capture to rank channels.", "muted", 0), 0, 0, 3, 1);
        gtk_label_set_text(GTK_LABEL(app->chan_footer), "Most common  —   ·   Rarest  —");
    } else {
        gtk_grid_attach(GTK_GRID(app->chan_grid), label_new("", "kicker", 0), 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(app->chan_grid), label_new("MOST COMMON", "kicker", 0), 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(app->chan_grid), label_new("RAREST", "kicker", 0), 2, 0, 1, 1);

        const gchar *scopes[] = { NULL, "2.4 GHz", "5 GHz", "6 GHz" };
        for (guint s_i = 0; s_i < G_N_ELEMENTS(scopes); s_i++) {
            ChanStat *most, *rare;
            guint tied, channels;
            channel_extremes(stats, scopes[s_i], &most, &rare, &tied, &channels);
            gboolean overall = scopes[s_i] == NULL;
            gtk_grid_attach(GTK_GRID(app->chan_grid),
                            label_new(overall ? "Overall" : scopes[s_i], "mono", 0),
                            0, s_i + 1, 1, 1);
            for (gint k = 0; k < 2; k++) {
                ChanStat *c = k == 0 ? most : rare;
                GtkWidget *w;
                if (!c) {
                    w = label_new("—", "muted", 0);
                } else {
                    guint n = chan_nets(c);
                    gchar *text = g_strdup_printf("ch %g%s%s%s · %u net%s · %u obs",
                        c->channel,
                        overall ? " (" : "", overall ? c->band : "", overall ? ")" : "",
                        n, n == 1 ? "" : "s", c->obs);
                    if (k == 1 && tied) {
                        gchar *more = g_strdup_printf("%s · +%u tied", text, tied);
                        g_free(text);
                        text = more;
                    }
                    w = label_new(text, k == 0 ? "tag-chip" : "tag-chip-rare", 0);
                    gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
                    gtk_widget_set_tooltip_text(w, text);
                    g_free(text);
                }
                gtk_widget_set_halign(w, GTK_ALIGN_START);
                gtk_grid_attach(GTK_GRID(app->chan_grid), w, k + 1, s_i + 1, 1, 1);
            }
        }
        gchar *footer = g_strdup_printf(
            "%u channels · ranked by distinct networks (BSSIDs), then observations",
            g_hash_table_size(stats));
        gtk_label_set_text(GTK_LABEL(app->chan_footer), footer);
        g_free(footer);
    }
    gtk_widget_show_all(app->chan_grid);
    g_hash_table_destroy(stats);
}


typedef struct {
    gchar *network_key;
    gchar *band;
    gdouble channel;
} DbOverviewChannelKey;

static void set_db_overview_stat(App *app, guint index,
                                 const gchar *value, const gchar *sub) {
    gtk_label_set_text(GTK_LABEL(app->db_overview_stat_value[index]), value);
    gtk_label_set_text(GTK_LABEL(app->db_overview_stat_sub[index]), sub);
}

static gint db_tag_count_compare(gconstpointer a, gconstpointer b) {
    const TagCount *aa = *(TagCount * const *)a;
    const TagCount *bb = *(TagCount * const *)b;
    if (aa->count != bb->count) return aa->count > bb->count ? -1 : 1;
    return g_strcmp0(aa->tag, bb->tag);
}

static void db_add_channel_coverage(GHashTable *stats, const gchar *band,
                                    gdouble channel, const DbNetwork *network) {
    if (channel <= 0) return;
    gchar *key = g_strdup_printf("%s|%g", band ? band : "Unknown band", channel);
    ChanStat *entry = g_hash_table_lookup(stats, key);
    if (!entry) {
        entry = g_new0(ChanStat, 1);
        entry->band = g_strdup(band ? band : "Unknown band");
        entry->channel = channel;
        entry->bssids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_hash_table_insert(stats, key, entry);
    } else {
        g_free(key);
    }

    /* The DB primary key is BSSID + SSID, so keep those distinct here too. */
    gchar *network_key = g_strdup_printf("%s|%s", network->bssid, network->ssid);
    if (g_hash_table_add(entry->bssids, network_key))
        entry->obs++;
    else
        g_free(network_key);
}

static void db_render_ranked_tags(GtkWidget *grid, GtkWidget *footer,
                                  GHashTable *counts, guint network_count,
                                  gboolean aggregate_profiles) {
    clear_container(GTK_CONTAINER(grid));
    GPtrArray *ranked = g_ptr_array_new();
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, counts);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        g_ptr_array_add(ranked, value);
    g_ptr_array_sort(ranked, db_tag_count_compare);

    const guint n = ranked->len;
    if (!n) {
        gtk_grid_attach(GTK_GRID(grid),
            label_new("No persistent network records yet.", "muted", 0), 0, 0, 5, 1);
        gtk_label_set_text(GTK_LABEL(footer), "No database records.");
    } else {
        const guint common = MIN(4, n);
        const guint rarest = n > common ? MIN(2, n - common) : 0;
        guint row = 0;
        for (guint i = 0; i < common; i++, row++) {
            TagCount *tc = g_ptr_array_index(ranked, i);
            gchar *count_text = g_strdup_printf("%u network%s", tc->count,
                                                   tc->count == 1 ? "" : "s");
            attach_rank_row(grid, row, i + 1, tc->tag,
                            aggregate_profiles ? "combo-chip" : "tag-chip",
                            tc->pct, count_text, NULL);
            g_free(count_text);
        }
        if (rarest) {
            attach_rarest_head(grid, row++);
            for (guint k = 0; k < rarest; k++, row++) {
                TagCount *tc = g_ptr_array_index(ranked, n - 1 - k);
                gchar *count_text = g_strdup_printf("%u network%s", tc->count,
                                                   tc->count == 1 ? "" : "s");
                attach_rank_row(grid, row, n - k, tc->tag,
                                aggregate_profiles ? "combo-chip-rare" : "tag-chip-rare",
                                tc->pct, count_text, NULL);
                g_free(count_text);
            }
        }

        TagCount *most = g_ptr_array_index(ranked, 0);
        TagCount *least = g_ptr_array_index(ranked, n - 1);
        gchar *text = g_strdup_printf(
            "Most common  %s (%u)   ·   Rarest  %s (%u)   ·   %u %s",
            most->tag, most->count, least->tag, least->count, n,
            aggregate_profiles ? "aggregate profiles" : "tags");
        gtk_label_set_text(GTK_LABEL(footer), text);
        g_free(text);
    }
    gtk_widget_show_all(grid);
    g_ptr_array_free(ranked, TRUE);
    (void)network_count;
}

static void rebuild_db_overview(App *app) {
    guint network_count = 0;
    gchar *error = NULL;
    GPtrArray *networks = wifi_db_load_networks(app->db_path, &network_count, &error);

    if (error) {
        set_status(app, "DB overview: %s", error);
        g_free(error);
    }

    GHashTable *ssids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GHashTable *registrants = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GHashTable *tag_counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                   (GDestroyNotify)tag_count_free);
    GHashTable *profiles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GHashTable *channel_stats = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                       chan_stat_free);
    guint64 observation_count = 0;
    guint hidden_networks = 0;
    guint resolved_networks = 0;
    guint band_counts[4] = { 0, 0, 0, 0 };
    const gchar *bands[] = { "2.4 GHz", "5 GHz", "6 GHz", "Unknown band" };
    const gchar *band_css[] = { "band-24", "band-5", "band-6", "band-unknown" };

    for (guint i = 0; i < networks->len; i++) {
        DbNetwork *network = g_ptr_array_index(networks, i);

        if (network->ssid && *network->ssid)
            g_hash_table_add(ssids, g_strdup(network->ssid));
        else
            hidden_networks++;

        if (network->vendor && *network->vendor &&
            g_strcmp0(network->vendor, "Unknown OUI") != 0 &&
            !g_str_has_prefix(network->vendor, "Randomized")) {
            resolved_networks++;
            g_hash_table_add(registrants, g_strdup(network->vendor));
        }

        /* Tags in networks.security_tags are the unique tags accumulated over
         * that network's observation history, not a simultaneous per-scan suite. */
        gchar **tags = g_strsplit(network->security_tags ? network->security_tags : "",
                                  " + ", -1);
        GHashTable *seen_tags = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        for (guint t = 0; tags[t]; t++) {
            g_strstrip(tags[t]);
            if (!*tags[t] || !g_hash_table_add(seen_tags, g_strdup(tags[t]))) continue;
            TagCount *tc = g_hash_table_lookup(tag_counts, tags[t]);
            if (!tc) {
                tc = g_new0(TagCount, 1);
                tc->tag = g_strdup(tags[t]);
                g_hash_table_insert(tag_counts, g_strdup(tags[t]), tc);
            }
            tc->count++;
        }
        g_hash_table_destroy(seen_tags);
        g_strfreev(tags);

        const gchar *profile = network->security_tags && *network->security_tags
            ? network->security_tags : "No recorded tags";
        guint old_profile_count = GPOINTER_TO_UINT(g_hash_table_lookup(profiles, profile));
        g_hash_table_replace(profiles, g_strdup(profile),
                             GUINT_TO_POINTER(old_profile_count + 1));

        GHashTable *network_bands =
            g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        gboolean had_frequency = FALSE;
        if (network->frequencies && *network->frequencies) {
            gchar **frequencies = g_strsplit(network->frequencies, " ", -1);
            for (guint f = 0; frequencies[f]; f++) {
                gchar *end = NULL;
                gdouble mhz = g_ascii_strtod(frequencies[f], &end);
                if (end == frequencies[f] || (end && *end) || mhz <= 0) continue;
                had_frequency = TRUE;
                const gchar *band = derive_band(mhz, TRUE);
                for (guint b = 0; b < G_N_ELEMENTS(bands); b++) {
                    if (g_strcmp0(band, bands[b]) == 0 &&
                        g_hash_table_add(network_bands, g_strdup(band)))
                        band_counts[b]++;
                }
                gdouble channel = derive_channel(mhz);
                if (channel > 0)
                    db_add_channel_coverage(channel_stats, band, channel, network);
            }
            g_strfreev(frequencies);
        }

        /* Older / incomplete DB rows may have a channel but no frequency. */
        if (!had_frequency) {
            if (g_hash_table_add(network_bands, g_strdup("Unknown band")))
                band_counts[3]++;
            gchar **channels = g_strsplit(network->channels ? network->channels : "", " ", -1);
            for (guint c = 0; channels[c]; c++) {
                gchar *end = NULL;
                gdouble channel = g_ascii_strtod(channels[c], &end);
                if (end == channels[c] || (end && *end) || channel <= 0) continue;
                db_add_channel_coverage(channel_stats, "Unknown band", channel, network);
            }
            g_strfreev(channels);
        }
        g_hash_table_destroy(network_bands);
    }

    gchar *ledger_error = NULL;
    if (!wifi_db_observation_count(app->db_path, &observation_count, &ledger_error)) {
        set_status(app, "DB overview ledger: %s",
                   ledger_error ? ledger_error : "unavailable");
        g_free(ledger_error);
    }

    guint64 gps_points = 0, located_rows = 0;
    wifi_db_gps_stats(app->db_path, &gps_points, &located_rows, NULL);

    const guint ssid_count = g_hash_table_size(ssids);
    const guint channel_count = g_hash_table_size(channel_stats);
    const guint registrant_count = g_hash_table_size(registrants);
    gchar *networks_text = g_strdup_printf("%u", network_count);
    gchar *observations_text = g_strdup_printf("%" G_GUINT64_FORMAT, observation_count);
    gchar *ssid_text = g_strdup_printf("%u", ssid_count);
    gchar *channels_text = g_strdup_printf("%u", channel_count);
    gchar *oui_text;
    guint oui_percent = network_count
        ? (guint)((gdouble)resolved_networks * 100.0 / network_count + 0.5) : 0;
    oui_text = g_strdup_printf("%u%%", oui_percent);
    gchar *hidden_text = g_strdup_printf("%u hidden network entries", hidden_networks);
    gchar *oui_sub = g_strdup_printf("%u registrants · %u network entries resolved",
                                      registrant_count, resolved_networks);
    gchar *obs_sub = g_strdup_printf("deduplicated ledger rows · %" G_GUINT64_FORMAT " with a GPS position · %"
                                     G_GUINT64_FORMAT " GPS points", located_rows, gps_points);
    set_db_overview_stat(app, 0, networks_text, "persistent BSSID / SSID records");
    set_db_overview_stat(app, 1, observations_text, obs_sub);
    set_db_overview_stat(app, 2, ssid_text, hidden_text);
    set_db_overview_stat(app, 3, channels_text, "distinct band / channel pairs");
    set_db_overview_stat(app, 4, oui_text, oui_sub);
    g_free(networks_text); g_free(observations_text); g_free(ssid_text);
    g_free(channels_text); g_free(oui_text); g_free(hidden_text); g_free(oui_sub);
    g_free(obs_sub);

    if (network_count) {
        GHashTableIter tag_iter;
        gpointer value;
        g_hash_table_iter_init(&tag_iter, tag_counts);
        while (g_hash_table_iter_next(&tag_iter, NULL, &value)) {
            TagCount *tc = value;
            tc->pct = (gdouble)tc->count * 100.0 / network_count;
        }
    }
    db_render_ranked_tags(app->db_overview_tag_grid, app->db_overview_tag_footer,
                          tag_counts, network_count, FALSE);

    GHashTable *profile_counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                        (GDestroyNotify)tag_count_free);
    GHashTableIter profile_iter;
    gpointer key, value;
    g_hash_table_iter_init(&profile_iter, profiles);
    while (g_hash_table_iter_next(&profile_iter, &key, &value)) {
        TagCount *tc = g_new0(TagCount, 1);
        tc->tag = g_strdup(key);
        tc->count = GPOINTER_TO_UINT(value);
        tc->pct = network_count ? (gdouble)tc->count * 100.0 / network_count : 0;
        g_hash_table_insert(profile_counts, g_strdup(key), tc);
    }
    db_render_ranked_tags(app->db_overview_combo_grid, app->db_overview_combo_footer,
                          profile_counts, network_count, TRUE);

    clear_container(GTK_CONTAINER(app->db_overview_band_grid));
    for (guint b = 0; b < G_N_ELEMENTS(bands); b++) {
        gdouble pct = network_count
            ? (gdouble)band_counts[b] * 100.0 / network_count : 0.0;
        gchar *count_text = g_strdup_printf("%u", band_counts[b]);
        gchar *pct_text = g_strdup_printf("%.1f%%", pct);
        GtkWidget *band_label = label_new(bands[b], "mono", 0);
        GtkWidget *bar = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), MIN(pct, 100.0) / 100.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), pct_text);
        gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(bar), TRUE);
        gtk_widget_set_hexpand(bar, TRUE);
        add_class(bar, band_css[b]);
        GtkWidget *count_label = label_new(count_text, "mono", 1);
        gtk_grid_attach(GTK_GRID(app->db_overview_band_grid), band_label, 0, b, 1, 1);
        gtk_grid_attach(GTK_GRID(app->db_overview_band_grid), bar, 1, b, 1, 1);
        gtk_grid_attach(GTK_GRID(app->db_overview_band_grid), count_label, 2, b, 1, 1);
        g_free(count_text); g_free(pct_text);
    }
    gchar *band_footer = g_strdup("Network counts; a network can appear in more than one band.");
    gtk_label_set_text(GTK_LABEL(app->db_overview_band_footer), band_footer);
    g_free(band_footer);
    gtk_widget_show_all(app->db_overview_band_grid);

    clear_container(GTK_CONTAINER(app->db_overview_chan_grid));
    if (g_hash_table_size(channel_stats) == 0) {
        gtk_grid_attach(GTK_GRID(app->db_overview_chan_grid),
            label_new("No channel information in the persistent database.", "muted", 0),
            0, 0, 3, 1);
        gtk_label_set_text(GTK_LABEL(app->db_overview_chan_footer), "No channel coverage recorded.");
    } else {
        gtk_grid_attach(GTK_GRID(app->db_overview_chan_grid),
                        label_new("", "kicker", 0), 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(app->db_overview_chan_grid),
                        label_new("MOST COMMON", "kicker", 0), 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(app->db_overview_chan_grid),
                        label_new("RAREST", "kicker", 0), 2, 0, 1, 1);
        const gchar *scopes[] = { NULL, "2.4 GHz", "5 GHz", "6 GHz" };
        for (guint s_i = 0; s_i < G_N_ELEMENTS(scopes); s_i++) {
            ChanStat *most, *rare;
            guint tied, channels;
            channel_extremes(channel_stats, scopes[s_i], &most, &rare, &tied, &channels);
            gboolean overall = scopes[s_i] == NULL;
            gtk_grid_attach(GTK_GRID(app->db_overview_chan_grid),
                label_new(overall ? "Overall" : scopes[s_i], "mono", 0), 0, s_i + 1, 1, 1);
            for (guint k = 0; k < 2; k++) {
                ChanStat *c = k == 0 ? most : rare;
                GtkWidget *w;
                if (!c) {
                    w = label_new("—", "muted", 0);
                } else {
                    guint n = chan_nets(c);
                    gchar *text = g_strdup_printf("ch %g%s%s%s · %u network%s",
                        c->channel, overall ? " (" : "", overall ? c->band : "",
                        overall ? ")" : "", n, n == 1 ? "" : "s");
                    if (k == 1 && tied) {
                        gchar *more = g_strdup_printf("%s · +%u tied", text, tied);
                        g_free(text);
                        text = more;
                    }
                    w = label_new(text, k == 0 ? "tag-chip" : "tag-chip-rare", 0);
                    gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
                    gtk_widget_set_tooltip_text(w, text);
                    g_free(text);
                }
                gtk_widget_set_halign(w, GTK_ALIGN_START);
                gtk_grid_attach(GTK_GRID(app->db_overview_chan_grid), w, k + 1, s_i + 1, 1, 1);
            }
        }
        gchar *footer = g_strdup_printf(
            "%u band / channel pairs · ranked by distinct BSSID / SSID records",
            g_hash_table_size(channel_stats));
        gtk_label_set_text(GTK_LABEL(app->db_overview_chan_footer), footer);
        g_free(footer);
    }
    gtk_widget_show_all(app->db_overview_chan_grid);

    g_hash_table_destroy(ssids);
    g_hash_table_destroy(registrants);
    g_hash_table_destroy(tag_counts);
    g_hash_table_destroy(profiles);
    g_hash_table_destroy(profile_counts);
    g_hash_table_destroy(channel_stats);
    g_ptr_array_unref(networks);
}

static GtkWidget *list_box_row_for_note(App *app, Annotation *ann, gboolean attached) {
    (void)app;
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_set_border_width(GTK_CONTAINER(box), 4);
    GtkWidget *text_label = label_new_wrap(ann->text, "note-text", 0);
    GtkWidget *meta_label;
    if (attached)
    {
        gchar *short_src = g_strcmp0(ann->source_file, "manual") == 0
            ? g_strdup("manual") : source_short(ann->source_file);
        meta_label = label_new(short_src, "note-meta", 0);
        gtk_label_set_ellipsize(GTK_LABEL(meta_label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_widget_set_tooltip_text(meta_label, ann->source_file);
        g_free(short_src);
    }
    else {
        gchar *meta = ann->record_ids->len
            ? g_strdup_printf("%u rows", ann->record_ids->len) : g_strdup("unattached");
        meta_label = label_new(meta, "note-meta", 0);
        g_free(meta);
    }
    gtk_box_pack_start(GTK_BOX(box), text_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), meta_label, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(row), box);
    gtk_widget_show_all(row);
    g_object_set_data(G_OBJECT(row), "annotation", ann);
    return row;
}

static void rebuild_attached_notes(App *app) {
    clear_container(GTK_CONTAINER(app->attached_list));
    guint count = 0;
    if (app->selected) {
        for (guint i = 0; i < app->selected->annotation_ids->len; i++) {
            const gchar *id = g_ptr_array_index(app->selected->annotation_ids, i);
            for (guint j = 0; j < app->ds->annotations->len; j++) {
                Annotation *ann = g_ptr_array_index(app->ds->annotations, j);
                if (g_strcmp0(ann->id, id) == 0) {
                    gtk_list_box_insert(GTK_LIST_BOX(app->attached_list),
                                        list_box_row_for_note(app, ann, TRUE), -1);
                    count++;
                    break;
                }
            }
        }
    }
    set_visible(app->attached_hint, count == 0);
    gchar *title = g_strdup_printf("ANNOTATIONS  %u", count);
    gtk_label_set_text(GTK_LABEL(g_object_get_data(G_OBJECT(app->attached_list), "heading")), title);
    g_free(title);
}

static void rebuild_workspace_notes(App *app) {
    clear_container(GTK_CONTAINER(app->notes_list));
    const gchar *query = gtk_entry_get_text(GTK_ENTRY(app->notes_search));
    gchar *needle = g_utf8_strdown(query ? query : "", -1);
    guint count = 0;
    for (guint i = 0; i < app->ds->annotations->len; i++) {
        Annotation *ann = g_ptr_array_index(app->ds->annotations, i);
        if (*needle) {
            gchar *low = g_utf8_strdown(ann->text ? ann->text : "", -1);
            gboolean match = strstr(low, needle) != NULL;
            g_free(low);
            if (!match) continue;
        }
        gtk_list_box_insert(GTK_LIST_BOX(app->notes_list),
                            list_box_row_for_note(app, ann, FALSE), -1);
        count++;
        if (count >= 80) break;
    }
    g_free(needle);
    set_visible(app->notes_hint, count == 0);
    gchar *title = g_strdup_printf("WORKSPACE NOTES  %u", app->ds->annotations->len);
    gtk_label_set_text(GTK_LABEL(g_object_get_data(G_OBJECT(app->notes_list), "heading")), title);
    g_free(title);
}

static void update_inspector(App *app) {
    if (!app->selected) {
        gtk_label_set_markup(GTK_LABEL(app->inspector_title), "<b>No selection</b>");
        gtk_label_set_text(GTK_LABEL(app->inspector_details),
                           "Select a row in the observation stream to inspect its derived fields and attach an annotation.");
        gtk_widget_set_sensitive(app->annotation_entry, FALSE);
        gtk_widget_set_sensitive(app->annotation_save_button, FALSE);
        gtk_widget_set_sensitive(app->annotation_attach_button, FALSE);
        rebuild_attached_notes(app);
        return;
    }
    WifiRecord *r = app->selected;
    gchar *escaped_ssid = g_markup_escape_text(r->ssid, -1);
    gchar *escaped_bssid = g_markup_escape_text(r->bssid, -1);
    gchar *title = g_strdup_printf("<b>%s</b>\n<span size=\"smaller\">%s</span>",
                                   escaped_ssid, escaped_bssid);
    gtk_label_set_markup(GTK_LABEL(app->inspector_title), title);
    g_free(escaped_ssid);
    g_free(escaped_bssid);
    g_free(title);

    gchar *time = format_timestamp(r->timestamp_ms, r->time_raw);
    gchar *tags = tags_join(r->tags, 0, FALSE);
    gchar *caps = g_markup_escape_text(r->capabilities && *r->capabilities
                                       ? r->capabilities : "No capability string", -1);
    gchar *channel = r->has_channel ? g_strdup_printf("%g", r->channel) : g_strdup("—");
    gchar *freq = r->has_frequency ? g_strdup_printf("%g MHz", r->frequency) : g_strdup("—");
    gchar *src_plain = source_short(r->source_file);
    gchar *src_esc = g_markup_escape_text(src_plain, -1);
    gchar *tags_esc = g_markup_escape_text(tags, -1);
    gchar *vendor_esc = g_markup_escape_text(r->vendor ? r->vendor : "", -1);
    gchar *oui_esc = g_markup_escape_text(r->oui ? r->oui : "", -1);
    gchar *details = g_strdup_printf(
        "<b>Channel</b>  %s %s\n"
        "<b>Frequency</b>  %s\n"
        "<b>Captured</b>  %s\n"
        "<b>OUI / Vendor</b>  %s · %s\n"
        "<b>Tags</b>  %s\n"
        "<b>Capabilities</b>  %s\n"
        "<b>Source</b>  %s",
        channel, r->band, freq, time, oui_esc, vendor_esc, tags_esc, caps, src_esc);
    if (r->extra && *r->extra) {
        gchar *extra_esc = g_markup_escape_text(r->extra, -1);
        gchar *full = g_strconcat(details, "\n", extra_esc, NULL);
        g_free(extra_esc);
        g_free(details);
        details = full;
    }
    gtk_label_set_markup(GTK_LABEL(app->inspector_details), details);
    gtk_widget_set_tooltip_text(app->inspector_details, r->source_file);
    g_free(src_plain);
    g_free(src_esc);
    g_free(tags_esc);
    g_free(vendor_esc);
    g_free(oui_esc);
    g_free(channel);
    g_free(freq);
    g_free(time);
    g_free(tags);
    g_free(caps);
    g_free(details);

    gtk_widget_set_sensitive(app->annotation_entry, TRUE);
    gtk_widget_set_sensitive(app->annotation_save_button, TRUE);
    gtk_widget_set_sensitive(app->annotation_attach_button, TRUE);
    rebuild_attached_notes(app);
}

/* ------------------------------------------------------------------ */
/* compare view                                                        */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* view switching / full rebuild                                       */
/* ------------------------------------------------------------------ */

static void populate_tag_combo(App *app);

static void app_set_view(App *app, gint view) {
    app->view = view;
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), view);
    rebuild_view(app);
    if (view != VIEW_OBSERVATIONS) {
        app->selected = NULL;
        update_inspector(app);
    }
}

static void rebuild_all(App *app) {
    populate_tag_combo(app);
    rebuild_filtered(app);
    rebuild_stats(app);
    rebuild_tag_panel(app);
    rebuild_combo_panel(app);
    rebuild_band_panel(app);
    rebuild_channel_panel(app);
    rebuild_view(app);
    refresh_db_info(app);
    gchar *scope = g_strdup_printf("%u of %u observations in scope",
                                   app->filtered->len, app->ds->records->len);
    gtk_label_set_text(GTK_LABEL(app->scope_label), scope);
    g_free(scope);
    gchar *sources = g_strdup_printf("%u source%s loaded · %u metadata",
                                     app->ds->sources->len,
                                     app->ds->sources->len == 1 ? "" : "s",
                                     app->ds->metadata->len);
    gtk_label_set_text(GTK_LABEL(app->sources_label), sources);
    g_free(sources);
    if (app->ds->warnings->len) {
        gtk_label_set_text(GTK_LABEL(app->warning_label),
                           g_ptr_array_index(app->ds->warnings, app->ds->warnings->len - 1));
        set_visible(app->warning_label, TRUE);
    } else {
        set_visible(app->warning_label, FALSE);
    }
    rebuild_workspace_notes(app);
}

/* ------------------------------------------------------------------ */
/* actions                                                             */
/* ------------------------------------------------------------------ */

/* scans @dir for annotations (JSON/CSV/ZIP/TAR) that were not read yet */
static guint scan_annotation_dir(App *app, const gchar *dir, guint *files) {
    if (files) *files = 0;
    if (!dir || !g_file_test(dir, G_FILE_TEST_IS_DIR)) return 0;
    if (!app->scanned)
        app->scanned = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gchar *canon = g_canonicalize_filename(dir, NULL);
    guint added = dataset_import_annotations_dir(app->ds, canon, app->scanned, files);
    g_free(app->logs_dir);
    app->logs_dir = canon;
    return added;
}

/* the built-in sample is only a placeholder: real data replaces it */
static void drop_sample_if_only(App *app, const gchar *path) {
    if (app->ds->sources->len != 1) return;
    if (g_strcmp0(g_ptr_array_index(app->ds->sources, 0), "Sensor Logger sample.json") != 0) return;
    if (g_strcmp0(path, "Sensor Logger sample.json") == 0) return;
    g_ptr_array_set_size(app->filtered, 0);
    gtk_list_store_clear(app->store_obs);
    /* reset after the clear: removing rows can select another one */
    app->selected = NULL;
    app->editing_annotation = NULL;
    app->selected_note = NULL;
    dataset_clear(app->ds);
    /* nothing may keep showing freed sample data while imports are running */
    rebuild_all(app);
    update_inspector(app);
}

/* Parses one file and merges only the rows it added into the persistent DB.
 * FALSE is returned (and a line appended to @failures) when the file could not
 * be imported. *added / *dups accumulate the session deltas; the first DB error
 * is kept in @db_error for the caller to report. */
static gboolean import_one_file(App *app, const gchar *path, GString *failures,
                                guint *added, guint *dups, gchar **db_error) {
    GError *error = NULL;
    guint before = app->ds->records->len, dup = app->ds->duplicate_records;
    if (!dataset_import_file(app->ds, path, &error)) {
        g_string_append_printf(failures, "%s: %s\n", path,
                               error ? error->message : "unknown error");
        g_clear_error(&error);
        return FALSE;
    }
    *added += app->ds->records->len - before;
    *dups += app->ds->duplicate_records - dup;
    if (app->db_path && app->ds->records->len > before) {
        Dataset *delta = dataset_slice_new(app->ds, before);
        gchar *err = NULL;
        if (!wifi_db_upsert_dataset(app->db_path, delta, &err) && !*db_error)
            *db_error = err ? err : g_strdup("unknown error"); /* first error is reported */
        else
            g_free(err);
        dataset_free(delta);
    }
    return TRUE;
}

/* Imports every path in @paths as one batch: the note scan of the surrounding
 * folders, the UI rebuild and the status line run once after the last file.
 * (They used to run per file, so a 37-file selection rebuilt the whole window
 * 37 times and re-parsed every sibling export.) */
static void import_paths(App *app, const gchar **paths, guint n_paths) {
    if (!n_paths) return;
    drop_sample_if_only(app, paths[0]);
    if (!app->scanned)
        app->scanned = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    GString *failures = g_string_new("");
    GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free); /* folders to scan for notes */
    gchar *db_error = NULL;
    guint added = 0, dups = 0, imported = 0;
    for (guint i = 0; i < n_paths; i++) {
        if (!import_one_file(app, paths[i], failures, &added, &dups, &db_error)) continue;
        imported++;
        gchar *canon = g_canonicalize_filename(paths[i], NULL);
        gchar *dir = g_path_get_dirname(canon);
        g_hash_table_add(app->scanned, canon);   /* table owns canon */
        gboolean known = FALSE;
        for (guint d = 0; d < dirs->len && !known; d++)
            known = g_strcmp0(g_ptr_array_index(dirs, d), dir) == 0;
        if (known) g_free(dir); else g_ptr_array_add(dirs, dir);
    }

    if (imported) {
        /* read the notes of every other export next to the imported files too */
        guint notes_new = 0;
        for (guint d = 0; d < dirs->len; d++)
            notes_new += scan_annotation_dir(app, g_ptr_array_index(dirs, d), NULL);

        GString *extra = g_string_new("");
        if (dups) g_string_append_printf(extra, " · %u duplicate observations skipped", dups);
        if (notes_new) g_string_append_printf(extra, " · +%u notes read from folder", notes_new);
        if (db_error) g_string_append_printf(extra, " · DB: %s", db_error);
        if (failures->len)
            g_string_append_printf(extra, " · %u file%s failed", n_paths - imported,
                                   n_paths - imported == 1 ? "" : "s");
        guint db_networks = 0;
        if (app->db_path && added && !db_error)
            wifi_db_stats(app->db_path, &db_networks, NULL, NULL);

        rebuild_all(app);
        update_inspector(app);
        if (imported != 1)
            set_status(app, db_networks
                ? "Imported %u files — %u observations (+%u), %u annotations · DB now holds %u networks%s"
                : "Imported %u files — %u observations (+%u), %u annotations%s",
                imported, app->ds->records->len, added, app->ds->annotations->len, db_networks, extra->str);
        else if (db_networks)
            set_status(app, "Imported %s — %u observations, %u annotations · DB now holds %u networks%s",
                       paths[0], app->ds->records->len, app->ds->annotations->len, db_networks, extra->str);
        else
            set_status(app, "Imported %s — %u observations, %u annotations%s",
                       paths[0], app->ds->records->len, app->ds->annotations->len, extra->str);
        g_string_free(extra, TRUE);
    }
    g_ptr_array_unref(dirs);

    if (failures->len) {
        gchar *message = g_strdup_printf("Could not import %u file%s:\n%s",
                                         n_paths - imported, n_paths - imported == 1 ? "" : "s",
                                         failures->str);
        GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(app->window),
                                                   GTK_DIALOG_DESTROY_WITH_PARENT,
                                                   GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                                   "%s", message);
        gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
        g_free(message);
    }
    g_string_free(failures, TRUE);
    g_free(db_error);
}

static void import_path(App *app, const gchar *path) {
    import_paths(app, &path, 1);
}

/* ---------- live capture (tools/wifi2csv.sh through pkexec) ---------- */
static GSubprocess *capture_proc;
static gchar *capture_csv;
static guint capture_timer;
static GtkWidget *capture_button;
static GtkWidget *capture_spin;       /* seconds between scans, 0 = back to back */
static GtkWidget *capture_count;      /* number of scans, 0 = until Stop */
static GtkWidget *capture_iface;      /* wireless interface */
static GtkWidget *capture_dir;        /* output folder */
static GFileMonitor *capture_monitor; /* auto-import when the CSV grows */

static void capture_lock(gboolean running) {
    GtkWidget *w[] = { capture_spin, capture_count, capture_iface, capture_dir };
    for (guint i = 0; i < G_N_ELEMENTS(w); i++) gtk_widget_set_sensitive(w[i], !running);
}

static void capture_load(App *app) {
    gchar *text = NULL;
    if (capture_csv && g_file_get_contents(capture_csv, &text, NULL, NULL)) {
        const gchar *nl = strchr(text, '\n');
        if (nl && nl[1]) import_path(app, capture_csv); /* more than the header */
    }
    g_free(text);
}

static gboolean capture_tick(gpointer data) {
    capture_timer = 0;
    capture_load(data);
    return G_SOURCE_REMOVE;
}

static void capture_changed(GFileMonitor *m, GFile *file, GFile *other,
                            GFileMonitorEvent event, gpointer data) {
    (void)m; (void)file; (void)other; (void)event;
    if (!capture_timer) /* short delay so a whole scan is on disk */
        capture_timer = g_timeout_add_seconds(1, capture_tick, data);
}

static void capture_done(GObject *src, GAsyncResult *res, gpointer data) {
    App *app = data;
    GError *error = NULL;
    gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &error);
    if (capture_timer) { g_source_remove(capture_timer); capture_timer = 0; }
    g_clear_object(&capture_monitor);
    capture_load(app);
    capture_lock(FALSE);
    gtk_button_set_label(GTK_BUTTON(capture_button), "Record");
    gtk_widget_set_sensitive(capture_button, TRUE);
    if (ok) set_status(app, "Capture saved: %s", capture_csv);
    else set_status(app, "Capture failed: %s", error->message);
    g_clear_error(&error);
    g_clear_object(&capture_proc);
}

static void on_capture_clicked(GtkButton *button, gpointer data) {
    App *app = data;
    if (capture_proc) { /* closing stdin asks the script to stop */
        g_output_stream_close(g_subprocess_get_stdin_pipe(capture_proc), NULL, NULL);
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        set_status(app, "Stopping capture…");
        return;
    }
    gchar *exe = g_file_read_link("/proc/self/exe", NULL);
    gchar *base = g_path_get_dirname(exe ? exe : ".");
    gchar *script = g_build_filename(base, "tools", "wifi2csv.sh", NULL);
    gchar *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(capture_dir));
    gchar *iface = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(capture_iface));
    if (!dir || !iface) {
        set_status(app, "%s", dir ? "No wireless interface found" : "Choose an output folder");
        g_free(exe); g_free(base); g_free(script); g_free(dir); g_free(iface);
        return;
    }
    GDateTime *now = g_date_time_new_now_local();
    gchar *name = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S_WLAN.csv");
    g_free(capture_csv);
    capture_csv = g_build_filename(dir, name, NULL);
    gchar *interval = g_strdup_printf("%d",
        gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(capture_spin)));
    gchar *count = g_strdup_printf("%d",
        gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(capture_count)));
    GError *error = NULL;
    capture_proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE, &error,
        "pkexec", "/bin/bash", script, interval, capture_csv, count, "stdin-stop", iface, NULL);
    if (capture_proc) {
        gtk_button_set_label(button, "Stop");
        set_status(app, "Recording to %s", capture_csv);
        capture_lock(TRUE);
        GFile *csv = g_file_new_for_path(capture_csv);
        capture_monitor = g_file_monitor_file(csv, G_FILE_MONITOR_NONE, NULL, NULL);
        if (capture_monitor)
            g_signal_connect(capture_monitor, "changed", G_CALLBACK(capture_changed), app);
        g_object_unref(csv);
        g_subprocess_wait_check_async(capture_proc, NULL, capture_done, app);
    } else {
        set_status(app, "Capture failed: %s", error->message);
        g_clear_error(&error);
    }
    g_date_time_unref(now);
    g_free(exe); g_free(base); g_free(script); g_free(dir); g_free(name); g_free(interval);
    g_free(count); g_free(iface);
}

/* ---------- bulk import screen ---------- */
enum { BULK_ON, BULK_PATH, BULK_RESULT, BULK_COLS };

static void bulk_add(GtkListStore *store, const gchar *path) {
    GtkTreeModel *m = GTK_TREE_MODEL(store);
    GtkTreeIter it;
    for (gboolean ok = gtk_tree_model_get_iter_first(m, &it); ok; ok = gtk_tree_model_iter_next(m, &it)) {
        gchar *have = NULL;
        gtk_tree_model_get(m, &it, BULK_PATH, &have, -1);
        gboolean same = g_strcmp0(have, path) == 0;
        g_free(have);
        if (same) return;
    }
    gtk_list_store_insert_with_values(store, NULL, -1, BULK_ON, TRUE, BULK_PATH, path, BULK_RESULT, "", -1);
}

static gboolean bulk_supported(const gchar *name) {
    static const gchar *ext[] = { "_raw.txt", ".csv", ".json", ".zip", ".tar", ".tar.gz", ".tgz", ".tar.xz" };
    if (g_ascii_strcasecmp(name, "Metadata.csv") == 0) return FALSE;
    gchar *low = g_ascii_strdown(name, -1);
    gboolean ok = FALSE;
    for (guint i = 0; i < G_N_ELEMENTS(ext); i++) ok = ok || g_str_has_suffix(low, ext[i]);
    g_free(low);
    return ok;
}

static void bulk_choose(GtkWindow *parent, GtkListStore *store, gboolean folder) {
    GtkWidget *d = gtk_file_chooser_dialog_new(folder ? "Add a folder" : "Add files", parent,
        folder ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN,
        "Cancel", GTK_RESPONSE_CANCEL, "Add", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(d), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        GSList *picked = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(d));
        for (GSList *p = picked; p; p = p->next) {
            if (!folder) { bulk_add(store, p->data); continue; }
            GDir *dir = g_dir_open(p->data, 0, NULL);
            GList *names = NULL;
            for (const gchar *n; dir && (n = g_dir_read_name(dir));)
                if (bulk_supported(n)) names = g_list_prepend(names, g_build_filename(p->data, n, NULL));
            if (dir) g_dir_close(dir);
            names = g_list_sort(names, (GCompareFunc)g_strcmp0);
            for (GList *l = names; l; l = l->next) bulk_add(store, l->data);
            g_list_free_full(names, g_free);
        }
        g_slist_free_full(picked, g_free);
    }
    gtk_widget_destroy(d);
}

static void bulk_toggled(GtkCellRendererToggle *cell, gchar *row, gpointer data) {
    (void)cell;
    GtkTreeIter it;
    gboolean on;
    if (g_object_get_data(G_OBJECT(data), "busy")) return;
    if (!gtk_tree_model_get_iter_from_string(data, &it, row)) return;
    gtk_tree_model_get(data, &it, BULK_ON, &on, -1);
    gtk_list_store_set(data, &it, BULK_ON, !on, -1);
}

/* while importing: the table scrolls, but the dialog cannot be changed or closed */
static void bulk_set_busy(GtkWidget *dialog, GtkListStore *store, gboolean busy) {
    const gint responses[] = { 1, 2, GTK_RESPONSE_APPLY, GTK_RESPONSE_CLOSE };
    for (guint i = 0; i < G_N_ELEMENTS(responses); i++)
        gtk_dialog_set_response_sensitive(GTK_DIALOG(dialog), responses[i], !busy);
    g_object_set_data(G_OBJECT(store), "busy", GINT_TO_POINTER(busy));
}

static gboolean bulk_delete_event(GtkWidget *dialog, GdkEvent *event, gpointer store) {
    (void)dialog;
    (void)event;
    return g_object_get_data(G_OBJECT(store), "busy") != NULL;
}

static void bulk_run(App *app, GtkWidget *dialog, GtkListStore *store) {
    GtkTreeModel *m = GTK_TREE_MODEL(store);
    GtkTreeIter it;
    guint done = 0, failed = 0;
    bulk_set_busy(dialog, store, TRUE);
    for (gboolean ok = gtk_tree_model_get_iter_first(m, &it); ok; ok = gtk_tree_model_iter_next(m, &it)) {
        gboolean on;
        gchar *path = NULL;
        gtk_tree_model_get(m, &it, BULK_ON, &on, BULK_PATH, &path, -1);
        if (!on) { g_free(path); continue; }
        gtk_list_store_set(store, &it, BULK_RESULT, "Importing…", -1);
        while (gtk_events_pending()) gtk_main_iteration();

        drop_sample_if_only(app, path);
        guint before = app->ds->records->len, dup = app->ds->duplicate_records;
        GError *error = NULL;
        gchar *result;
        if (!dataset_import_file(app->ds, path, &error)) {
            result = g_strdup_printf("Failed: %s", error ? error->message : "unknown error");
            g_clear_error(&error);
            failed++;
        } else {
            result = g_strdup_printf("%u added, %u duplicates", app->ds->records->len - before,
                                     app->ds->duplicate_records - dup);
            done++;
            if (app->db_path && app->ds->records->len > before) {
                Dataset *delta = dataset_slice_new(app->ds, before);
                gchar *db_error = NULL;
                if (!wifi_db_upsert_dataset(app->db_path, delta, &db_error)) {
                    gchar *full = g_strdup_printf("%s (DB: %s)", result, db_error ? db_error : "error");
                    g_free(result);
                    result = full;
                }
                g_free(db_error);
                dataset_free(delta);
            }
        }
        /* a finished row is unticked so a second Import does not repeat it */
        gtk_list_store_set(store, &it, BULK_ON, FALSE, BULK_RESULT, result, -1);
        g_free(result);
        g_free(path);
    }
    rebuild_all(app);
    update_inspector(app);
    set_status(app, "Bulk import: %u files imported, %u failed", done, failed);
    bulk_set_busy(dialog, store, FALSE);
}

static void on_bulk_clicked(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    GtkWidget *dialog = gtk_dialog_new_with_buttons("Bulk import", GTK_WINDOW(app->window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "Add files…", 1, "Add folder…", 2, "Import selected", GTK_RESPONSE_APPLY,
        "Close", GTK_RESPONSE_CLOSE, NULL);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 900, 500);
    GtkListStore *store = gtk_list_store_new(BULK_COLS, G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_STRING);
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    GtkCellRenderer *toggle = gtk_cell_renderer_toggle_new();
    g_signal_connect(toggle, "toggled", G_CALLBACK(bulk_toggled), store);
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(view), -1, "", toggle, "active", BULK_ON, NULL);
    const gchar *titles[] = { "File", "Result" };
    for (guint i = 0; i < 2; i++) {
        GtkCellRenderer *text = gtk_cell_renderer_text_new();
        g_object_set(text, "ellipsize", i ? PANGO_ELLIPSIZE_END : PANGO_ELLIPSIZE_START, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(titles[i], text,
            "text", i ? BULK_RESULT : BULK_PATH, NULL);
        gtk_tree_view_column_set_expand(col, TRUE);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(view), col);
    }
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), view);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), scroll, TRUE, TRUE, 0);
    g_signal_connect(dialog, "delete-event", G_CALLBACK(bulk_delete_event), store);
    gtk_widget_show_all(dialog);
    for (gint r; (r = gtk_dialog_run(GTK_DIALOG(dialog))) > 0 || r == GTK_RESPONSE_APPLY;) {
        if (r == GTK_RESPONSE_APPLY) bulk_run(app, dialog, store);
        else bulk_choose(GTK_WINDOW(dialog), store, r == 2);
    }
    gtk_widget_destroy(dialog);
    g_object_unref(store);
}

static void on_import_clicked(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    GtkWidget *dialog = gtk_file_chooser_dialog_new("Import Sensor Logger reports",
        GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_OPEN,
        "Cancel", GTK_RESPONSE_CANCEL, "Import", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), TRUE);

    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Sensor Logger reports (JSON, CSV, ZIP, TAR)");
    gtk_file_filter_add_pattern(filter, "*.json");
    gtk_file_filter_add_pattern(filter, "*.csv");
    gtk_file_filter_add_pattern(filter, "*_raw.txt");
    gtk_file_filter_add_pattern(filter, "*.zip");
    gtk_file_filter_add_pattern(filter, "*.tar");
    gtk_file_filter_add_pattern(filter, "*.tar.gz");
    gtk_file_filter_add_pattern(filter, "*.tgz");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
    GtkFileFilter *all = gtk_file_filter_new();
    gtk_file_filter_set_name(all, "All files");
    gtk_file_filter_add_pattern(all, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), all);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dialog));
        guint n = g_slist_length(files);
        const gchar **paths = g_new(const gchar *, n ? n : 1);
        guint i = 0;
        for (GSList *p = files; p; p = p->next) paths[i++] = p->data;
        import_paths(app, paths, n);   /* one rebuild + note scan for the whole selection */
        g_free(paths);
        g_slist_free_full(files, g_free);
    }
    gtk_widget_destroy(dialog);
}

static void on_sample_clicked(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    GError *error = NULL;
    if (dataset_import_text(app->ds, dataset_sample_json(), -1,
                            "Sensor Logger sample.json", &error)) {
        rebuild_all(app);
        update_inspector(app);
        set_status(app, "Sample dataset loaded — %u observations", app->ds->records->len);
    } else {
        set_status(app, "Could not load sample: %s", error ? error->message : "unknown");
        if (error) g_error_free(error);
    }
}

static void on_scan_folder_clicked(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Read annotations from folder", GTK_WINDOW(app->window),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Read", GTK_RESPONSE_ACCEPT, NULL);
    if (app->logs_dir) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), app->logs_dir);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (app->scanned) g_hash_table_remove_all(app->scanned);  /* explicit: re-read everything */
        guint files = 0;
        guint added = scan_annotation_dir(app, dir, &files);
        rebuild_all(app);
        update_inspector(app);
        set_status(app, "Read %u files in %s — %u new notes", files, dir, added);
        g_free(dir);
    }
    gtk_widget_destroy(dialog);
}

static void on_export_clicked(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    gboolean csv = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "csv")) != 0;
    GDateTime *now = g_date_time_new_now_local();
    gchar *date = g_date_time_format(now, "%Y-%m-%d");
    g_date_time_unref(now);
    gchar *name = g_strdup_printf("wifi-atlas-%s.%s", date, csv ? "csv" : "json");
    g_free(date);

    GtkWidget *dialog = gtk_file_chooser_dialog_new("Export active view",
        GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_SAVE,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), name);
    g_free(name);
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, csv ? "CSV report" : "JSON report");
    gtk_file_filter_add_pattern(filter, csv ? "*.csv" : "*.json");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        GError *error = NULL;
        if (dataset_write_export(app->ds, app->filtered, path, csv, &error)) {
            set_status(app, "Exported %u observations to %s", app->filtered->len, path);
        } else {
            set_status(app, "Export failed: %s", error ? error->message : "unknown");
            if (error) g_error_free(error);
        }
        g_free(path);
    }
    gtk_widget_destroy(dialog);
}

static void on_filter_changed(GtkWidget *widget, gpointer data) {
    (void)widget;
    App *app = data;
    g_free(app->query);
    app->query = g_utf8_strdown(gtk_entry_get_text(GTK_ENTRY(app->search_entry)), -1);

    gchar *tag = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->tag_combo));
    g_free(app->tag_filter);
    app->tag_filter = g_strdup(tag && g_strcmp0(tag, "All tags") != 0 ? tag : "all");
    g_free(tag);

    gchar *band = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->band_combo));
    g_free(app->band_filter);
    app->band_filter = g_strdup(band && g_strcmp0(band, "All bands") != 0 ? band : "all");
    g_free(band);

    const gchar *channel = gtk_entry_get_text(GTK_ENTRY(app->channel_entry));
    app->channel_filter = atoi(channel);

    app->annotation_filter = gtk_combo_box_get_active(GTK_COMBO_BOX(app->annotation_combo));
    rebuild_all(app);
    update_inspector(app);
}

static void on_reset_filters(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    gtk_entry_set_text(GTK_ENTRY(app->search_entry), "");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->tag_combo), 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->band_combo), 0);
    gtk_entry_set_text(GTK_ENTRY(app->channel_entry), "");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->annotation_combo), 0);
    on_filter_changed(NULL, app);
}


static GtkTreeViewColumn *add_column(App *app, GtkTreeView *view,
                                      const gchar *title, gint id, gint min_width,
                                      gboolean sortable, gint sort_key);

static gint compare_group_signal(GtkTreeModel *model,
                                 GtkTreeIter *a, GtkTreeIter *b,
                                 gpointer user_data) {
    (void)user_data;
    gchar *signal_a = NULL, *signal_b = NULL;
    gtk_tree_model_get(model, a, AGG_STRONGEST, &signal_a, -1);
    gtk_tree_model_get(model, b, AGG_STRONGEST, &signal_b, -1);

    gchar *end_a = NULL, *end_b = NULL;
    gdouble value_a = signal_a ? g_ascii_strtod(signal_a, &end_a) : 0.0;
    gdouble value_b = signal_b ? g_ascii_strtod(signal_b, &end_b) : 0.0;
    gboolean valid_a = end_a && end_a != signal_a;
    gboolean valid_b = end_b && end_b != signal_b;

    gint result;
    if (valid_a != valid_b)
        result = valid_a ? -1 : 1; /* missing signal sorts after measured values */
    else if (!valid_a)
        result = 0;
    else
        result = (value_a > value_b) - (value_a < value_b);

    g_free(signal_a);
    g_free(signal_b);
    return result;
}

static GtkTreeViewColumn *add_group_sort_column(App *app, GtkTreeView *view,
                                                const gchar *title, gint model_column,
                                                gint min_width) {
    GtkTreeViewColumn *column = add_column(app, view, title, model_column,
                                           min_width, FALSE, 0);
    gtk_tree_view_column_set_sort_column_id(column, model_column);
    gtk_tree_view_column_set_clickable(column, TRUE);
    return column;
}

static void on_sort_column(GtkTreeViewColumn *column, gpointer data) {
    App *app = data;
    gint key = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(column), "sort-key"));
    if (key == app->sort_key) app->sort_ascending = !app->sort_ascending;
    else { app->sort_key = key; app->sort_ascending = TRUE; }

    GList *columns = gtk_tree_view_get_columns(GTK_TREE_VIEW(app->tree_obs));
    for (GList *l = columns; l; l = l->next) {
        GtkTreeViewColumn *col = GTK_TREE_VIEW_COLUMN(l->data);
        gint col_key = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(col), "sort-key"));
        gtk_tree_view_column_set_sort_indicator(col, col_key == app->sort_key);
        if (col_key == app->sort_key)
            gtk_tree_view_column_set_sort_order(col, app->sort_ascending
                ? GTK_SORT_ASCENDING : GTK_SORT_DESCENDING);
    }
    g_list_free(columns);
    rebuild_all(app);
}

static void on_obs_selection_changed(GtkTreeSelection *selection, gpointer data) {
    App *app = data;
    GtkTreeModel *model;
    GtkTreeIter iter;
    if (gtk_tree_selection_get_selected(selection, &model, &iter)) {
        WifiRecord *record = NULL;
        gtk_tree_model_get(model, &iter, OBS_POINTER, &record, -1);
        if (record) {
            app->selected = record;
            app->editing_annotation = NULL;
            gtk_entry_set_text(GTK_ENTRY(app->annotation_entry), "");
            gtk_button_set_label(GTK_BUTTON(app->annotation_save_button), "Save note");
            update_inspector(app);
        }
    }
}

static void on_group_activated(GtkTreeView *view, GtkTreePath *path, GtkTreeViewColumn *column,
                               gpointer data) {
    (void)column;
    App *app = data;
    GtkTreeModel *model = gtk_tree_view_get_model(view);
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(model, &iter, path)) return;
    gchar *key = NULL;
    gtk_tree_model_get(model, &iter, AGG_KEY, &key, -1);
    if (!key) return;
    gtk_entry_set_text(GTK_ENTRY(app->search_entry), key);
    on_filter_changed(NULL, app);
    app_set_view(app, VIEW_OBSERVATIONS);
    g_free(key);
}

static void on_note_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    App *app = data;
    Annotation *ann = g_object_get_data(G_OBJECT(row), "annotation");
    if (!ann) return;
    app->editing_annotation = ann;
    gtk_entry_set_text(GTK_ENTRY(app->annotation_entry), ann->text ? ann->text : "");
    gtk_button_set_label(GTK_BUTTON(app->annotation_save_button), "Update note");
}

static void on_workspace_note_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    App *app = data;
    Annotation *ann = g_object_get_data(G_OBJECT(row), "annotation");
    if (!ann) return;
    app->selected_note = ann;
    if (ann->record_ids->len == 0) {
        set_status(app, "Note is not attached to any observation.");
        return;
    }
    const gchar *id = g_ptr_array_index(ann->record_ids, 0);
    WifiRecord *target = NULL;
    for (guint i = 0; i < app->ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->ds->records, i);
        if (g_strcmp0(r->id, id) == 0) { target = r; break; }
    }
    if (!target) return;
    app->selected = target;
    app_set_view(app, VIEW_OBSERVATIONS);
    update_inspector(app);
    reselect_record(app);
}

static void on_save_note(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    const gchar *text = gtk_entry_get_text(GTK_ENTRY(app->annotation_entry));
    if (!text || !*text) {
        set_status(app, "Enter annotation text first.");
        return;
    }
    if (app->editing_annotation) {
        g_free(app->editing_annotation->text);
        app->editing_annotation->text = g_strdup(text);
        set_status(app, "Annotation updated.");
    } else {
        Annotation *ann = annotation_new();
        ann->id = g_strdup_printf("a-manual-%u", ++app->ds->manual_annotation_counter);
        ann->text = g_strdup(text);
        ann->source_file = g_strdup("manual");
        ann->explicit_records = TRUE;
        GDateTime *now = g_date_time_new_now_local();
        ann->timestamp_ms = g_date_time_to_unix(now) * 1000;
        g_date_time_unref(now);
        g_ptr_array_add(app->ds->annotations, ann);
        if (app->selected) dataset_attach_annotation(app->ds, ann, app->selected);
        set_status(app, "Annotation saved.");
    }
    app->editing_annotation = NULL;
    gtk_entry_set_text(GTK_ENTRY(app->annotation_entry), "");
    gtk_button_set_label(GTK_BUTTON(app->annotation_save_button), "Save note");
    rebuild_all(app);
    update_inspector(app);
}

static void on_attach_existing(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    if (!app->selected) return;
    for (guint i = 0; i < app->ds->annotations->len; i++) {
        Annotation *ann = g_ptr_array_index(app->ds->annotations, i);
        gboolean attached = FALSE;
        for (guint j = 0; j < app->selected->annotation_ids->len; j++)
            if (g_strcmp0(g_ptr_array_index(app->selected->annotation_ids, j), ann->id) == 0)
                attached = TRUE;
        if (!attached) {
            dataset_attach_annotation(app->ds, ann, app->selected);
            set_status(app, "Attached note: %s", ann->text);
            rebuild_all(app);
            update_inspector(app);
            return;
        }
    }
    set_status(app, "Every workspace note is already attached to this observation.");
}

static void on_notes_search_changed(GtkWidget *widget, gpointer data) {
    (void)widget;
    App *app = data;
    rebuild_workspace_notes(app);
}

static void on_breaker_toggled(GtkWidget *widget, gpointer data) {
    App *app = data;
    app->breakers = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget));
    rebuild_view(app);
    if (app->breakers && app->sort_key != SORT_TIMESTAMP)
        set_status(app, "Annotation breakers appear while the stream is sorted by capture time (click CAPTURED).");
}



static void on_page_switch(GtkNotebook *notebook, GtkWidget *page, guint page_num,
                           gpointer data) {
    (void)notebook;
    (void)page;
    App *app = data;
    if ((gint)page_num != app->view) {
        app->view = (gint)page_num;
        rebuild_view(app);
        if (app->view != VIEW_OBSERVATIONS) {
            app->selected = NULL;
            update_inspector(app);
        }
        }
}

/* ------------------------------------------------------------------ */
/* drag and drop                                                       */
/* ------------------------------------------------------------------ */

static void on_drag_data_received(GtkWidget *widget, GdkDragContext *context,
                                  gint x, gint y, GtkSelectionData *data,
                                  guint info, guint time, gpointer user_data) {
    (void)widget; (void)x; (void)y; (void)info;
    App *app = user_data;
    gchar **uris = gtk_selection_data_get_uris(data);
    gboolean ok = FALSE;
    if (uris) {
        GPtrArray *paths = g_ptr_array_new(); /* gchar* from g_filename_from_uri */
        for (guint i = 0; uris[i]; i++) {
            GError *error = NULL;
            gchar *path = g_filename_from_uri(uris[i], NULL, &error);
            if (path) {
                g_ptr_array_add(paths, path);
                ok = TRUE;
            } else if (error) {
                g_error_free(error);
            }
        }
        g_strfreev(uris);
        if (paths->len)
            import_paths(app, (const gchar **)paths->pdata, paths->len);
        for (guint i = 0; i < paths->len; i++) g_free(g_ptr_array_index(paths, i));
        g_ptr_array_free(paths, TRUE);
    }
    gtk_drag_finish(context, ok, FALSE, time);
}

/* ------------------------------------------------------------------ */
/* widget construction                                                 */
/* ------------------------------------------------------------------ */

static GtkTreeViewColumn *add_column(App *app, GtkTreeView *view, const gchar *title,
                                     gint id, gint min_width, gboolean sortable,
                                     gint sort_key) {
    GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
    g_object_set(renderer, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    GtkTreeViewColumn *column = gtk_tree_view_column_new_with_attributes(
        title, renderer, "text", id, NULL);
    g_object_set_data(G_OBJECT(column), "copy-model-column", GINT_TO_POINTER(id + 1));
    gtk_tree_view_column_set_resizable(column, TRUE);
    gtk_tree_view_column_set_min_width(column, min_width);
    if (sortable) {
        gtk_tree_view_column_set_clickable(column, TRUE);
        g_object_set_data(G_OBJECT(column), "sort-key", GINT_TO_POINTER(sort_key));
        g_signal_connect(column, "clicked", G_CALLBACK(on_sort_column), app);
    }
    gtk_tree_view_append_column(view, column);
    return column;
}


static void append_tsv_field(GString *out, const gchar *text) {
    for (const gchar *p = text ? text : ""; *p; p++) {
        if (*p == '\t' || *p == '\n' || *p == '\r')
            g_string_append_c(out, ' ');
        else
            g_string_append_c(out, *p);
    }
}

static gchar *tree_value_to_string(GtkTreeModel *model, GtkTreeIter *iter, gint column) {
    GValue value = G_VALUE_INIT;
    gtk_tree_model_get_value(model, iter, column, &value);

    gchar *text = NULL;
    if (G_VALUE_HOLDS_STRING(&value)) {
        text = g_value_dup_string(&value);
    } else {
        GValue converted = G_VALUE_INIT;
        g_value_init(&converted, G_TYPE_STRING);
        if (g_value_transform(&value, &converted))
            text = g_value_dup_string(&converted);
        g_value_unset(&converted);
    }
    if (!text) text = g_strdup("");
    g_value_unset(&value);
    return text;
}

static void append_tree_row_tsv(GString *out, GtkTreeModel *model, GtkTreeIter *iter,
                                GPtrArray *columns) {
    for (guint i = 0; i < columns->len; i++) {
        if (i) g_string_append_c(out, '\t');
        gint model_column = GPOINTER_TO_INT(g_ptr_array_index(columns, i)) - 1;
        gchar *value = tree_value_to_string(model, iter, model_column);
        append_tsv_field(out, value);
        g_free(value);
    }
    g_string_append_c(out, '\n');
}

static void on_copy_table_clicked(GtkButton *button, gpointer data) {
    (void)button;
    GtkTreeView *view = GTK_TREE_VIEW(data);
    GtkTreeModel *model = gtk_tree_view_get_model(view);
    if (!model) return;

    GPtrArray *columns = g_ptr_array_new();
    GList *view_columns = gtk_tree_view_get_columns(view);
    GString *text = g_string_new("");

    for (GList *l = view_columns; l; l = l->next) {
        GtkTreeViewColumn *column = GTK_TREE_VIEW_COLUMN(l->data);
        gpointer encoded = g_object_get_data(G_OBJECT(column), "copy-model-column");
        if (!gtk_tree_view_column_get_visible(column) || !encoded) continue;
        if (columns->len) g_string_append_c(text, '\t');
        append_tsv_field(text, gtk_tree_view_column_get_title(column));
        g_ptr_array_add(columns, encoded);
    }
    g_list_free(view_columns);

    if (columns->len == 0) {
        g_string_free(text, TRUE);
        g_ptr_array_free(columns, TRUE);
        return;
    }
    g_string_append_c(text, '\n');

    GtkTreeSelection *selection = gtk_tree_view_get_selection(view);
    GtkTreeModel *selected_model = NULL;
    GList *selected_rows = gtk_tree_selection_get_selected_rows(selection, &selected_model);

    if (selected_rows && selected_model == model) {
        for (GList *l = selected_rows; l; l = l->next) {
            GtkTreeIter iter;
            if (gtk_tree_model_get_iter(model, &iter, (GtkTreePath *)l->data)) {
                append_tree_row_tsv(text, model, &iter, columns);
            }
        }
    } else {
        GtkTreeIter iter;
        gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
        while (valid) {
            append_tree_row_tsv(text, model, &iter, columns);
            valid = gtk_tree_model_iter_next(model, &iter);
        }
    }

    g_list_free_full(selected_rows, (GDestroyNotify)gtk_tree_path_free);
    GtkClipboard *clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(clipboard, text->str, (gint)text->len);

    g_string_free(text, TRUE);
    g_ptr_array_free(columns, TRUE);
}

static GtkWidget *table_copy_button(GtkTreeView *view) {
    GtkWidget *button = gtk_button_new_with_label("Copy table");
    gtk_widget_set_tooltip_text(button,
        "Copy selected row(s), or the entire displayed table when nothing is selected, as tab-separated text");
    g_signal_connect(button, "clicked", G_CALLBACK(on_copy_table_clicked), view);
    return button;
}

/* one check item per view column; toggling shows/hides it */
static void on_column_toggled(GtkCheckMenuItem *item, gpointer data) {
    GtkTreeViewColumn *col = GTK_TREE_VIEW_COLUMN(data);
    gtk_tree_view_column_set_visible(col, gtk_check_menu_item_get_active(item));
}

static void build_column_menu(GtkMenu *menu, GtkTreeView *view) {
    GList *cols = gtk_tree_view_get_columns(view);
    for (GList *l = cols; l; l = l->next) {
        GtkTreeViewColumn *col = GTK_TREE_VIEW_COLUMN(l->data);
        const gchar *title = gtk_tree_view_column_get_title(col);
        if (!title || !*title) continue;
        GtkWidget *item = gtk_check_menu_item_new_with_label(title);
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item),
                                       gtk_tree_view_column_get_visible(col));
        g_signal_connect(item, "toggled", G_CALLBACK(on_column_toggled), col);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    g_list_free(cols);
}

static GtkWidget *table_columns_button(GtkTreeView *view) {
    GtkWidget *button = gtk_menu_button_new();
    gtk_button_set_label(GTK_BUTTON(button), "Columns");
    gtk_widget_set_tooltip_text(button, "Show or hide table columns");
    GtkWidget *menu = gtk_menu_new();
    build_column_menu(GTK_MENU(menu), view);
    gtk_widget_show_all(menu);
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(button), menu);
    return button;
}

static GtkWidget *table_toolbar(GtkTreeView *view) {
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(bar), 4);
    GtkWidget *hint = gtk_label_new("Select rows to copy only those; otherwise copies the whole table.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_widget_set_hexpand(hint, TRUE);
    gtk_box_pack_start(GTK_BOX(bar), hint, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(bar), table_columns_button(view), FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), table_copy_button(view), FALSE, FALSE, 0);
    return bar;
}

static GtkWidget *build_stat_card(App *app, guint index, const gchar *title) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    add_class(box, "stat-card");
    gtk_widget_set_hexpand(box, TRUE);
    GtkWidget *label = label_new(title, "stat-label", 0);
    app->stat_value[index] = label_new("0", "stat-value", 0);
    app->stat_sub[index] = label_new("", "stat-sub", 0);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), app->stat_value[index], FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), app->stat_sub[index], FALSE, FALSE, 0);
    return box;
}

static GtkWidget *build_panel(App *app, const gchar *kicker, const gchar *heading,
                              GtkWidget **grid_out, GtkWidget **footer_out) {
    (void)app;
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    add_class(box, "panel");
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_widget_set_hexpand(box, TRUE);

    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    GtkWidget *kick = kicker_new(kicker);
    gtk_label_set_ellipsize(GTK_LABEL(kick), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(head), kick, FALSE, FALSE, 0);
    GtkWidget *h = label_new(heading, "panel-heading", 0);
    gtk_label_set_ellipsize(GTK_LABEL(h), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(head), h, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), head, FALSE, FALSE, 0);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 5);
    gtk_widget_set_hexpand(grid, TRUE);
    gtk_box_pack_start(GTK_BOX(box), grid, TRUE, TRUE, 0);

    GtkWidget *footer = label_new_wrap("", "muted small", 0);
    gtk_label_set_ellipsize(GTK_LABEL(footer), PANGO_ELLIPSIZE_END);
    gtk_widget_set_margin_top(footer, 4);
    gtk_box_pack_start(GTK_BOX(box), footer, FALSE, FALSE, 0);

    if (grid_out) *grid_out = grid;
    if (footer_out) *footer_out = footer;

    /* the whole tile lives in a scrolled window: its minimum size no longer
     * depends on the content, so the GtkPaned handles can shrink it freely */
    GtkWidget *outer = gtk_scrolled_window_new(NULL, NULL);
    add_class(outer, "tile");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(outer),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(outer), TRUE);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(outer), 90);
    gtk_container_add(GTK_CONTAINER(outer), box);
    return outer;
}

static GtkWidget *build_overview_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);

    GtkWidget *stats = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(stats), 8);
    gtk_grid_set_row_spacing(GTK_GRID(stats), 8);
    const gchar *titles[] = {
        "Observations", "Unique SSIDs", "Channels seen", "Annotated", "OUI coverage"
    };
    for (guint i = 0; i < G_N_ELEMENTS(titles); i++) {
        GtkWidget *frame = gtk_frame_new(NULL);
        gtk_container_add(GTK_CONTAINER(frame), build_stat_card(app, i, titles[i]));
        gtk_widget_set_hexpand(frame, TRUE);
        gtk_grid_attach(GTK_GRID(stats), frame, i, 0, 1, 1);
    }
    gtk_box_pack_start(GTK_BOX(box), stats, FALSE, FALSE, 0);

    GtkWidget *panels = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(panels), 8);
    gtk_grid_set_row_spacing(GTK_GRID(panels), 8);

    GtkWidget *tiles[] = {
        build_panel(app, "Security tags", "Most common / rarest",
                    &app->tag_grid, &app->tag_footer),
        build_panel(app, "Security combinations", "Profiles on the air",
                    &app->combo_grid, &app->combo_footer),
        build_panel(app, "Spectrum", "Band distribution",
                    &app->band_grid, &app->band_footer),
        build_panel(app, "Channels", "Most common / rarest",
                    &app->chan_grid, &app->chan_footer)
    };
    for (guint i = 0; i < G_N_ELEMENTS(tiles); i++) {
        GtkWidget *frame = gtk_frame_new(NULL);
        gtk_container_add(GTK_CONTAINER(frame), tiles[i]);
        gtk_widget_set_hexpand(frame, TRUE);
        gtk_widget_set_vexpand(frame, TRUE);
        gtk_grid_attach(GTK_GRID(panels), frame, i % 2, i / 2, 1, 1);
    }
    gtk_widget_set_vexpand(panels, TRUE);
    gtk_box_pack_start(GTK_BOX(box), panels, TRUE, TRUE, 0);
    return box;
}


static GtkWidget *build_db_overview_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);

    GtkWidget *hint = label_new_wrap(
        "Persistent database · all imports · independent of the Network DB table filters.",
        "muted", 0);
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);

    GtkWidget *stats = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(stats), 8);
    gtk_grid_set_row_spacing(GTK_GRID(stats), 8);
    const gchar *titles[] = {
        "Networks", "Observations", "Unique SSIDs", "Channels", "OUI coverage"
    };
    for (guint i = 0; i < G_N_ELEMENTS(titles); i++) {
        GtkWidget *frame = gtk_frame_new(NULL);
        GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        add_class(card, "stat-card");
        gtk_container_set_border_width(GTK_CONTAINER(card), 8);
        GtkWidget *title = label_new(titles[i], "stat-label", 0);
        app->db_overview_stat_value[i] = label_new("0", "stat-value", 0);
        app->db_overview_stat_sub[i] = label_new("", "stat-sub", 0);
        gtk_box_pack_start(GTK_BOX(card), title, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(card), app->db_overview_stat_value[i], FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(card), app->db_overview_stat_sub[i], FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(frame), card);
        gtk_widget_set_hexpand(frame, TRUE);
        gtk_grid_attach(GTK_GRID(stats), frame, i, 0, 1, 1);
    }
    gtk_box_pack_start(GTK_BOX(box), stats, FALSE, FALSE, 0);

    GtkWidget *panels = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(panels), 8);
    gtk_grid_set_row_spacing(GTK_GRID(panels), 8);
    GtkWidget *tiles[] = {
        build_panel(app, "DATABASE SECURITY TAGS", "Networks carrying each recorded tag",
                    &app->db_overview_tag_grid, &app->db_overview_tag_footer),
        build_panel(app, "AGGREGATE TAG PROFILES", "Per-network accumulated tag sets",
                    &app->db_overview_combo_grid, &app->db_overview_combo_footer),
        build_panel(app, "SPECTRUM", "Network coverage by band",
                    &app->db_overview_band_grid, &app->db_overview_band_footer),
        build_panel(app, "CHANNELS", "Most common / rarest across stored networks",
                    &app->db_overview_chan_grid, &app->db_overview_chan_footer)
    };
    for (guint i = 0; i < G_N_ELEMENTS(tiles); i++) {
        GtkWidget *frame = gtk_frame_new(NULL);
        gtk_container_add(GTK_CONTAINER(frame), tiles[i]);
        gtk_widget_set_hexpand(frame, TRUE);
        gtk_widget_set_vexpand(frame, TRUE);
        gtk_grid_attach(GTK_GRID(panels), frame, i % 2, i / 2, 1, 1);
    }
    gtk_widget_set_vexpand(panels, TRUE);
    gtk_box_pack_start(GTK_BOX(box), panels, TRUE, TRUE, 0);
    return box;
}

static void on_map_fit_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = data;
    map_view_fit(app->map);
}

static void on_map_zoom_in_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = data;
    map_view_zoom(app->map, 1);
}

static void on_map_zoom_out_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = data;
    map_view_zoom(app->map, -1);
}

/* OpenStreetMap tab: toolbar + full-bleed tile canvas */
static void on_map_db_toggled(GtkToggleButton *button, gpointer data) {
    (void)button;
    App *app = data;
    rebuild_map(app);
    map_view_fit(app->map);
}

static GtkWidget *build_map_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(bar), 8);

    GtkWidget *fit = gtk_button_new_with_label("Fit data");
    gtk_widget_set_tooltip_text(fit,
        "Zoom and centre the map onto every located observation and note in scope");
    g_signal_connect(fit, "clicked", G_CALLBACK(on_map_fit_clicked), app);
    gtk_box_pack_start(GTK_BOX(bar), fit, FALSE, FALSE, 0);

    GtkWidget *zout = gtk_button_new_with_label("−");
    gtk_widget_set_tooltip_text(zout, "Zoom out");
    g_signal_connect(zout, "clicked", G_CALLBACK(on_map_zoom_out_clicked), app);
    gtk_box_pack_start(GTK_BOX(bar), zout, FALSE, FALSE, 0);

    GtkWidget *zin = gtk_button_new_with_label("+");
    gtk_widget_set_tooltip_text(zin, "Zoom in");
    g_signal_connect(zin, "clicked", G_CALLBACK(on_map_zoom_in_clicked), app);
    gtk_box_pack_start(GTK_BOX(bar), zin, FALSE, FALSE, 0);

    app->map_db = gtk_check_button_new_with_label("All imports (DB)");
    g_signal_connect(app->map_db, "toggled", G_CALLBACK(on_map_db_toggled), app);
    gtk_box_pack_start(GTK_BOX(bar), app->map_db, FALSE, FALSE, 0);


    app->map_status = label_new("", "muted small", 1);
    gtk_widget_set_hexpand(app->map_status, TRUE);
    gtk_box_pack_end(GTK_BOX(bar), app->map_status, TRUE, TRUE, 0);

    gtk_box_pack_start(GTK_BOX(box), bar, FALSE, FALSE, 0);

    app->map_area = map_view_new(&app->map);
    gtk_widget_set_hexpand(app->map_area, TRUE);
    gtk_widget_set_vexpand(app->map_area, TRUE);
    gtk_box_pack_start(GTK_BOX(box), app->map_area, TRUE, TRUE, 0);

    /* aggregation: radius / scope / drawn areas, kept in settings.ini. The
     * view must exist first, so the button goes into the toolbar afterwards. */
    {
        GtkWidget *aggregate = map_view_aggregate_button(app->map);
        gtk_box_pack_start(GTK_BOX(bar), aggregate, FALSE, FALSE, 0);
        gtk_box_reorder_child(GTK_BOX(bar), aggregate, 4);   /* after "All imports (DB)" */
    }
    /* $WIFI_ATLAS_MAP_DB=1 starts with every import on the map (snapshots, tests) */
    if (app->db_path && g_getenv("WIFI_ATLAS_MAP_DB"))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->map_db), TRUE);
    return box;
}

static GtkWidget *build_observation_page(App *app) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_ALWAYS, GTK_POLICY_AUTOMATIC);
    app->store_obs = gtk_list_store_new(OBS_N,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_POINTER,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    app->tree_obs = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->store_obs));
    gtk_tree_view_set_headers_clickable(GTK_TREE_VIEW(app->tree_obs), TRUE);
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(app->tree_obs), TRUE);

    GtkCellRenderer *ssid_renderer = gtk_cell_renderer_text_new();
    g_object_set(ssid_renderer, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    GtkTreeViewColumn *ssid_column = gtk_tree_view_column_new_with_attributes(
        "SSID", ssid_renderer, "text", OBS_SSID, "cell-background", OBS_BG, NULL);
    g_object_set_data(G_OBJECT(ssid_column), "copy-model-column", GINT_TO_POINTER(OBS_SSID + 1));
    gtk_tree_view_column_set_resizable(ssid_column, TRUE);
    gtk_tree_view_column_set_min_width(ssid_column, 130);
    gtk_tree_view_column_set_clickable(ssid_column, TRUE);
    g_object_set_data(G_OBJECT(ssid_column), "sort-key", GINT_TO_POINTER(SORT_SSID));
    g_signal_connect(ssid_column, "clicked", G_CALLBACK(on_sort_column), app);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->tree_obs), ssid_column);

    add_column(app, GTK_TREE_VIEW(app->tree_obs), "BSSID", OBS_BSSID, 125, TRUE, SORT_BSSID);
    app->sec_column = add_column(app, GTK_TREE_VIEW(app->tree_obs), "SECURITY", OBS_TAGS, 140, TRUE, SORT_TAGS);
    {
        /* full text, never "CCMP · ESS · PSK +5" */
        GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(app->sec_column));
        for (GList *c = cells; c; c = c->next)
            g_object_set(c->data, "ellipsize", PANGO_ELLIPSIZE_NONE, NULL);
        g_list_free(cells);
    }
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "CHANNEL", OBS_CHANNEL, 75, TRUE, SORT_CHANNEL);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "FREQUENCY", OBS_FREQUENCY, 95, TRUE, SORT_FREQUENCY);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "SIGNAL", OBS_SIGNAL, 85, TRUE, SORT_LEVEL);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "BAND", OBS_BAND, 85, FALSE, 0);
    GtkTreeViewColumn *vendor_column = add_column(app, GTK_TREE_VIEW(app->tree_obs),
                                                    "OUI REGISTRANT", OBS_VENDOR, 150, TRUE, SORT_VENDOR);
    gtk_tree_view_column_set_widget(vendor_column, gtk_label_new("OUI REGISTRANT"));
    gtk_widget_set_tooltip_text(gtk_tree_view_column_get_widget(vendor_column),
        "IEEE registration holder for the address block; not necessarily the device manufacturer.");
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "CAPTURED", OBS_TIME, 150, TRUE, SORT_TIMESTAMP);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "POSITION", OBS_POSITION, 170, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "BW", OBS_BW, 80, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "PHY", OBS_PHY, 75, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "COUNTRY", OBS_COUNTRY, 90, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "WPS", OBS_WPS, 180, FALSE, 0);

    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->tree_obs));
    g_signal_connect(selection, "changed", G_CALLBACK(on_obs_selection_changed), app);

    gtk_container_add(GTK_CONTAINER(scrolled), app->tree_obs);
    gtk_box_pack_start(GTK_BOX(page), table_toolbar(GTK_TREE_VIEW(app->tree_obs)), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), scrolled, TRUE, TRUE, 0);
    return page;
}

static GtkWidget *build_group_page(App *app, gboolean by_bssid) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    GtkListStore *store = gtk_list_store_new(AGG_N,
        G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    if (by_bssid) app->store_bssid = store;
    else app->store_ssid = store;

    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(view), TRUE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)),
                                GTK_SELECTION_MULTIPLE);

    /* Sort is provided by the GtkListStore itself, so rebuilding/filtering the
     * table preserves the user's selected sort column and direction. */
    gtk_tree_sortable_set_sort_func(GTK_TREE_SORTABLE(store), AGG_STRONGEST,
                                    compare_group_signal, NULL, NULL);

    add_group_sort_column(app, GTK_TREE_VIEW(view),
                          by_bssid ? "BSSID" : "SSID", AGG_KEY, 190);
    add_group_sort_column(app, GTK_TREE_VIEW(view), "OCCURRENCES", AGG_COUNT, 100);
    add_group_sort_column(app, GTK_TREE_VIEW(view), "STRONGEST", AGG_STRONGEST, 110);
    add_group_sort_column(app, GTK_TREE_VIEW(view), "CHANNEL COVERAGE", AGG_CHANNELS, 190);
    add_group_sort_column(app, GTK_TREE_VIEW(view),
                          by_bssid ? "OUI REGISTRANT" : "SIGNATURE", AGG_EXTRA, 180);
    g_signal_connect(view, "row-activated", G_CALLBACK(on_group_activated), app);
    if (by_bssid) app->tree_bssid = view;
    else app->tree_ssid = view;
    gtk_container_add(GTK_CONTAINER(scrolled), view);
    gtk_box_pack_start(GTK_BOX(page), table_toolbar(GTK_TREE_VIEW(view)), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), scrolled, TRUE, TRUE, 0);
    return page;
}

static GtkWidget *build_network_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);

    GtkWidget *ov = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    add_class(ov, "db-bar");
    gtk_container_set_border_width(GTK_CONTAINER(ov), 8);
    const gchar *titles[4] = { "Networks", "Observations", "OUI registrants", "With GPS" };
    for (guint i = 0; i < 4; i++) {
        GtkWidget *cell = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_box_pack_start(GTK_BOX(cell), label_new(titles[i], "stat-label", 0), FALSE, FALSE, 0);
        app->db_stat[i] = label_new("0", "stat-value", 0);
        gtk_box_pack_start(GTK_BOX(cell), app->db_stat[i], FALSE, FALSE, 0);
        gtk_widget_set_hexpand(cell, TRUE);
        gtk_box_pack_start(GTK_BOX(ov), cell, TRUE, TRUE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), ov, FALSE, FALSE, 0);

    GtkWidget *fr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(fr), 6);
    app->db_search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->db_search), "Filter SSID, BSSID, OUI registrant, tag");
    gtk_widget_set_hexpand(app->db_search, TRUE);
    g_signal_connect(app->db_search, "search-changed", G_CALLBACK(on_db_filter_changed), app);
    gtk_box_pack_start(GTK_BOX(fr), app->db_search, TRUE, TRUE, 0);
    app->db_min_obs = gtk_spin_button_new_with_range(0, 1000000, 1);
    gtk_widget_set_tooltip_text(app->db_min_obs, "Minimum observations");
    g_signal_connect(app->db_min_obs, "value-changed", G_CALLBACK(on_db_filter_changed), app);
    gtk_box_pack_start(GTK_BOX(fr), app->db_min_obs, FALSE, FALSE, 0);
    app->db_gps = gtk_check_button_new_with_label("GPS only");
    g_signal_connect(app->db_gps, "toggled", G_CALLBACK(on_db_filter_changed), app);
    gtk_box_pack_start(GTK_BOX(fr), app->db_gps, FALSE, FALSE, 0);
    app->db_tag = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->db_tag), "All tags");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->db_tag), 0);
    g_signal_connect(app->db_tag, "changed", G_CALLBACK(on_db_filter_changed), app);
    gtk_box_pack_start(GTK_BOX(fr), app->db_tag, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), fr, FALSE, FALSE, 0);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    add_class(bar, "db-bar");
    app->db_toggle = gtk_check_button_new_with_label("Show persistent DB (all imports)");
    g_signal_connect(app->db_toggle, "toggled", G_CALLBACK(on_db_toggle_toggled), app);
    gtk_box_pack_start(GTK_BOX(bar), app->db_toggle, FALSE, FALSE, 0);
    app->db_info = label_new("SQLite · no database yet", "muted small", 0);
    gtk_label_set_ellipsize(GTK_LABEL(app->db_info), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand(app->db_info, TRUE);
    gtk_box_pack_start(GTK_BOX(bar), app->db_info, TRUE, TRUE, 0);
    app->db_export_button = gtk_button_new_with_label("Export DB…");
    g_signal_connect(app->db_export_button, "clicked", G_CALLBACK(on_export_db_clicked), app);
    gtk_box_pack_end(GTK_BOX(bar), app->db_export_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), bar, FALSE, FALSE, 0);

    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled), GTK_POLICY_ALWAYS, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    app->store_network = gtk_list_store_new(NET_N,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_UINT);
    GtkTreeModel *net_sort = gtk_tree_model_sort_new_with_model(GTK_TREE_MODEL(app->store_network));
    app->tree_network = gtk_tree_view_new_with_model(net_sort);
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(app->tree_network), TRUE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(app->tree_network)),
                                GTK_SELECTION_MULTIPLE);
    {
        const struct { const gchar *title; gint col; gint width; } ncols[] = {
            { "BSSID", NET_BSSID, 145 }, { "SSID", NET_SSID, 160 }, { "OBS", NET_OBS, 60 },
            { "GPS PTS", NET_GPS, 70 },
            { "SIGNAL RANGE", NET_RANGE, 190 }, { "CHANNELS", NET_CHANNELS, 150 },
            { "SECURITY TAGS", NET_TAGS, 220 }, { "FIRST SEEN", NET_FIRST, 150 },
            { "OUI REGISTRANT", NET_VENDOR, 170 }, { "FIRST POS", NET_FIRST_POS, 150 },
            { "LAST POS", NET_LAST_POS, 150 }, { "EXTRA", NET_EXTRA, 260 },
            { "BW", NET_BW, 80 }, { "PHY", NET_PHY, 80 },
            { "COUNTRY", NET_COUNTRY, 90 }, { "WPS", NET_WPS, 170 },
        };
        for (guint i = 0; i < G_N_ELEMENTS(ncols); i++) {
            /* one line per row: EXTRA holds multi-line text */
            GtkCellRenderer *cell = gtk_cell_renderer_text_new();
            g_object_set(cell, "single-paragraph-mode", TRUE, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
            GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(
                ncols[i].title, cell, "text", ncols[i].col, NULL);
            g_object_set_data(G_OBJECT(col), "copy-model-column",
                              GINT_TO_POINTER(ncols[i].col + 1));
            gtk_tree_view_column_set_resizable(col, TRUE);
            gtk_tree_view_column_set_min_width(col, ncols[i].width);
            gtk_tree_view_column_set_sort_column_id(col, ncols[i].col);
            gtk_tree_view_append_column(GTK_TREE_VIEW(app->tree_network), col);
        }
    }
    gtk_container_add(GTK_CONTAINER(scrolled), app->tree_network);
    gtk_box_pack_end(GTK_BOX(bar), table_columns_button(GTK_TREE_VIEW(app->tree_network)),
                     FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), table_copy_button(GTK_TREE_VIEW(app->tree_network)),
                     FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), scrolled, TRUE, TRUE, 0);
    return box;
}

static GtkWidget *build_compare_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    GtkWidget *hint = label_new_wrap("Tick any number of imported captures; the co-location check runs for every pair "
                                     "(BSSID overlap, strong-signal co-visibility ≤ -65 dBm within 90 s, rare APs, annotation timing).",
                                     "muted", 0);
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);
    GtkWidget *sl = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sl), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(sl, -1, 130);
    app->compare_list = gtk_list_box_new();
    gtk_container_add(GTK_CONTAINER(sl), app->compare_list);
    gtk_box_pack_start(GTK_BOX(box), sl, FALSE, FALSE, 0);
    GtkWidget *run = gtk_button_new_with_label("Run co-location check on selected");
    add_class(run, "primary");
    g_signal_connect(run, "clicked", G_CALLBACK(on_compare_run), app);
    gtk_box_pack_start(GTK_BOX(box), run, FALSE, FALSE, 0);
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    app->compare_output = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app->compare_output), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app->compare_output), GTK_WRAP_WORD);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(app->compare_output), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(app->compare_output), 8);
    gtk_container_add(GTK_CONTAINER(scrolled), app->compare_output);
    gtk_box_pack_start(GTK_BOX(box), scrolled, TRUE, TRUE, 0);
    return box;
}

static GtkWidget *build_inspector(App *app) {
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    add_class(box, "inspector");
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);

    gtk_box_pack_start(GTK_BOX(box), kicker_new("INSPECTOR"), FALSE, FALSE, 0);
    app->inspector_title = label_new("<b>No selection</b>", "inspector-title", 0);
    gtk_label_set_use_markup(GTK_LABEL(app->inspector_title), TRUE);
    gtk_box_pack_start(GTK_BOX(box), app->inspector_title, FALSE, FALSE, 0);

    app->inspector_details = label_new_wrap("", "inspector-details", 0);
    gtk_label_set_use_markup(GTK_LABEL(app->inspector_details), TRUE);
    gtk_box_pack_start(GTK_BOX(box), app->inspector_details, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
                       FALSE, FALSE, 2);

    app->attached_list = gtk_list_box_new();
    gtk_widget_set_size_request(app->attached_list, -1, 90);
    g_signal_connect(app->attached_list, "row-activated", G_CALLBACK(on_note_row_activated), app);

    GtkWidget *attached_heading = gtk_label_new("ANNOTATIONS  0");
    add_class(attached_heading, "kicker");
    gtk_label_set_xalign(GTK_LABEL(attached_heading), 0);
    g_object_set_data(G_OBJECT(app->attached_list), "heading", attached_heading);
    gtk_box_pack_start(GTK_BOX(box), attached_heading, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), app->attached_list, FALSE, FALSE, 0);
    app->attached_hint = label_new("No annotation attached.", "muted small", 0);
    gtk_box_pack_start(GTK_BOX(box), app->attached_hint, FALSE, FALSE, 0);

    GtkWidget *note_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->annotation_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->annotation_entry), "Add a field note…");
    gtk_widget_set_hexpand(app->annotation_entry, TRUE);
    g_signal_connect(app->annotation_entry, "activate", G_CALLBACK(on_save_note), app);
    app->annotation_save_button = gtk_button_new_with_label("Save note");
    g_signal_connect(app->annotation_save_button, "clicked", G_CALLBACK(on_save_note), app);
    gtk_box_pack_start(GTK_BOX(note_row), app->annotation_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(note_row), app->annotation_save_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), note_row, FALSE, FALSE, 0);

    app->annotation_attach_button = gtk_button_new_with_label("Attach note…");
    g_signal_connect(app->annotation_attach_button, "clicked", G_CALLBACK(on_attach_existing), app);
    gtk_box_pack_start(GTK_BOX(box), app->annotation_attach_button, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
                       FALSE, FALSE, 2);

    app->notes_list = gtk_list_box_new();
    gtk_widget_set_size_request(app->notes_list, -1, 110);
    g_signal_connect(app->notes_list, "row-activated",
                     G_CALLBACK(on_workspace_note_activated), app);

    GtkWidget *notes_heading = gtk_label_new("WORKSPACE NOTES  0");
    add_class(notes_heading, "kicker");
    gtk_label_set_xalign(GTK_LABEL(notes_heading), 0);
    g_object_set_data(G_OBJECT(app->notes_list), "heading", notes_heading);
    gtk_box_pack_start(GTK_BOX(box), notes_heading, FALSE, FALSE, 0);

    app->notes_search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->notes_search), "Search notes…");
    g_signal_connect(app->notes_search, "search-changed",
                     G_CALLBACK(on_notes_search_changed), app);
    gtk_box_pack_start(GTK_BOX(box), app->notes_search, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(box), app->notes_list, TRUE, TRUE, 0);
    app->notes_hint = label_new("No notes match.", "muted small", 0);
    gtk_box_pack_start(GTK_BOX(box), app->notes_hint, FALSE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(scrolled), box);
    gtk_widget_set_size_request(scrolled, 330, -1);
    return scrolled;
}

static void populate_tag_combo(App *app) {
    /* remember the active tag so a rebuild does not reset the filter */
    gchar *keep = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->tag_combo));
    if (keep && (g_strcmp0(keep, "All tags") == 0 || !*keep)) {
        g_free(keep);
        keep = NULL;
    }

    /* repopulating must not re-enter the filter pipeline */
    g_signal_handlers_block_by_func(app->tag_combo, (gpointer)on_filter_changed, app);

    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(app->tag_combo));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->tag_combo), "All tags");
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *tags = NULL;
    for (guint i = 0; i < app->ds->records->len; i++) {
        WifiRecord *r = g_ptr_array_index(app->ds->records, i);
        for (guint t = 0; t < r->tags->len; t++) {
            const gchar *tag = g_ptr_array_index(r->tags, t);
            if (!g_hash_table_contains(seen, tag)) {
                g_hash_table_add(seen, g_strdup(tag));
                tags = g_list_insert_sorted(tags, g_strdup(tag), (GCompareFunc)g_strcmp0);
            }
        }
    }
    for (GList *l = tags; l; l = l->next)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->tag_combo), l->data);
    g_list_free_full(tags, g_free);
    g_hash_table_destroy(seen);

    /* restore selection: keep the tag if it still exists, else All tags */
    gint active = 0;
    if (keep) {
        gint n = gtk_tree_model_iter_n_children(
            gtk_combo_box_get_model(GTK_COMBO_BOX(app->tag_combo)), NULL);
        for (gint i = 1; i < n; i++) {
            GtkTreeIter it;
            gtk_tree_model_iter_nth_child(
                gtk_combo_box_get_model(GTK_COMBO_BOX(app->tag_combo)), &it, NULL, i);
            gchar *text = NULL;
            gtk_tree_model_get(gtk_combo_box_get_model(GTK_COMBO_BOX(app->tag_combo)),
                               &it, 0, &text, -1);
            if (text && g_strcmp0(text, keep) == 0) {
                active = i;
                if (text) g_free(text);
                break;
            }
            if (text) g_free(text);
        }
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->tag_combo), active);
    g_signal_handlers_unblock_by_func(app->tag_combo, (gpointer)on_filter_changed, app);

    /* keep app->tag_filter in sync with the restored selection */
    g_free(app->tag_filter);
    if (active > 0 && keep) {
        app->tag_filter = g_strdup(keep);
    } else {
        app->tag_filter = g_strdup("all");
    }
    g_free(keep);
    populate_source_combo(app);
    populate_compare_list(app);
    populate_db_tag_combo(app);
}

static void on_import_accel(GtkAccelGroup *group, GObject *acceleratable,
                            guint keyval, GdkModifierType mods, gpointer data) {
    (void)group; (void)acceleratable; (void)keyval; (void)mods;
    on_import_clicked(NULL, data);
}

/* GtkPaned keeps a position only when it is set after the widget knows its
 * size: every paned gets its own one-shot "size-allocate" that sets the split
 * as a percentage of the paned's own extent. */
static void build_ui(App *app) {
    app->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app->window), APP_TITLE);
    gtk_window_set_default_size(GTK_WINDOW(app->window), 1440, 860);
    gtk_window_set_position(GTK_WINDOW(app->window), GTK_WIN_POS_CENTER);
    g_signal_connect(app->window, "destroy", G_CALLBACK(on_destroy), app);

    GtkTargetEntry targets[] = { { (gchar *)"text/uri-list", 0, 0 } };
    gtk_drag_dest_set(app->window, GTK_DEST_DEFAULT_ALL, targets,
                      G_N_ELEMENTS(targets), GDK_ACTION_COPY);
    g_signal_connect(app->window, "drag-data-received",
                     G_CALLBACK(on_drag_data_received), app);

    GtkAccelGroup *accel = gtk_accel_group_new();
    gtk_window_add_accel_group(GTK_WINDOW(app->window), accel);
    GClosure *import_closure = g_cclosure_new(G_CALLBACK(on_import_accel), app, NULL);
    gtk_accel_group_connect(accel, GDK_KEY_o, GDK_CONTROL_MASK, GTK_ACCEL_VISIBLE, import_closure);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app->window), root);

    /* Use the desktop's normal GTK theme; the header bar is the only custom chrome. */
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), APP_TITLE);
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header), APP_SUBTITLE);

    GtkWidget *import_button = gtk_button_new_with_label("Import");
    g_signal_connect(import_button, "clicked", G_CALLBACK(on_import_clicked), app);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), import_button);
    GtkWidget *bulk_button = gtk_button_new_with_label("Bulk import");
    g_signal_connect(bulk_button, "clicked", G_CALLBACK(on_bulk_clicked), app);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), bulk_button);

    GtkWidget *sample_button = gtk_button_new_with_label("Sample");
    g_signal_connect(sample_button, "clicked", G_CALLBACK(on_sample_clicked), app);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), sample_button);

    GtkWidget *export_button = gtk_menu_button_new();
    gtk_button_set_label(GTK_BUTTON(export_button), "Export");
    GtkWidget *export_menu = gtk_menu_new();

    GtkWidget *export_json = gtk_menu_item_new_with_label("Export JSON…");
    g_signal_connect(export_json, "activate", G_CALLBACK(on_export_clicked), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(export_menu), export_json);

    GtkWidget *export_csv = gtk_menu_item_new_with_label("Export CSV…");
    g_object_set_data(G_OBJECT(export_csv), "csv", GINT_TO_POINTER(1));
    g_signal_connect(export_csv, "activate", G_CALLBACK(on_export_clicked), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(export_menu), export_csv);

    gtk_widget_show_all(export_menu);
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(export_button), export_menu);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), export_button);

    gtk_widget_show_all(header);
    gtk_window_set_titlebar(GTK_WINDOW(app->window), header);

    /* Keep filters in one compact, ordinary GTK toolbar instead of a side rail. */
    GtkWidget *filters = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(filters), 8);

    GtkWidget *filter_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->search_entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->search_entry),
                                   "Search SSID, BSSID, OUI registrant or tag");
    gtk_entry_set_width_chars(GTK_ENTRY(app->search_entry), 24);
    gtk_widget_set_hexpand(app->search_entry, TRUE);
    gtk_box_pack_start(GTK_BOX(filter_row), app->search_entry, TRUE, TRUE, 0);

    app->tag_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->tag_combo, 140, -1);
    gtk_widget_set_tooltip_text(app->tag_combo, "Filter by security tag");
    gtk_box_pack_start(GTK_BOX(filter_row), app->tag_combo, FALSE, FALSE, 0);

    app->band_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->band_combo, 120, -1);
    gtk_widget_set_tooltip_text(app->band_combo, "Filter by frequency band");
    gtk_box_pack_start(GTK_BOX(filter_row), app->band_combo, FALSE, FALSE, 0);

    app->channel_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->channel_entry), "Channel");
    gtk_entry_set_width_chars(GTK_ENTRY(app->channel_entry), 8);
    gtk_widget_set_tooltip_text(app->channel_entry, "Filter by channel number");
    gtk_box_pack_start(GTK_BOX(filter_row), app->channel_entry, FALSE, FALSE, 0);

    app->annotation_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->annotation_combo, 175, -1);
    gtk_widget_set_tooltip_text(app->annotation_combo, "Filter by annotation state");
    gtk_box_pack_start(GTK_BOX(filter_row), app->annotation_combo, FALSE, FALSE, 0);

    app->source_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->source_combo, 200, -1);
    gtk_widget_set_tooltip_text(app->source_combo, "Capture shown in Observations");
    g_signal_connect(app->source_combo, "changed", G_CALLBACK(on_source_changed), app);
    gtk_box_pack_start(GTK_BOX(filter_row), app->source_combo, FALSE, FALSE, 0);

    GtkWidget *reset = gtk_button_new_with_label("Reset");
    gtk_widget_set_tooltip_text(reset, "Clear all filters");
    g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_filters), app);
    gtk_box_pack_start(GTK_BOX(filter_row), reset, FALSE, FALSE, 0);
    GtkWidget *capture_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    capture_button = gtk_button_new_with_label("Record");
    g_signal_connect(capture_button, "clicked", G_CALLBACK(on_capture_clicked), app);
    gtk_box_pack_start(GTK_BOX(capture_row), capture_button, FALSE, FALSE, 0);

    capture_iface = gtk_combo_box_text_new();
    GDir *sysdir = g_dir_open("/sys/class/net", 0, NULL);
    for (const gchar *n; sysdir && (n = g_dir_read_name(sysdir));) {
        gchar *wl = g_build_filename("/sys/class/net", n, "wireless", NULL);
        if (g_file_test(wl, G_FILE_TEST_IS_DIR))
            gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(capture_iface), n);
        g_free(wl);
    }
    if (sysdir) g_dir_close(sysdir);
    gtk_combo_box_set_active(GTK_COMBO_BOX(capture_iface), 0);
    capture_spin = gtk_spin_button_new_with_range(0, 3600, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(capture_spin), 20);
    gtk_widget_set_tooltip_text(capture_spin, "Seconds to wait between scans (0 = back to back)");
    capture_count = gtk_spin_button_new_with_range(0, 100000, 1);
    gtk_widget_set_tooltip_text(capture_count, "Number of scans (0 = until Stop)");
    capture_dir = gtk_file_chooser_button_new("Output folder", GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER);
    gchar *out_dir = g_build_filename(g_get_home_dir(), "tmp", "WLAN_wardriving", NULL);
    g_mkdir_with_parents(out_dir, 0755);
    gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(capture_dir), out_dir);
    g_free(out_dir);
    const gchar *labels[] = { "Interface", "Pause (s)", "Scans", "Save to" };
    GtkWidget *fields[] = { capture_iface, capture_spin, capture_count, capture_dir };
    for (guint i = 0; i < G_N_ELEMENTS(fields); i++) {
        gtk_box_pack_start(GTK_BOX(capture_row), gtk_label_new(labels[i]), FALSE, FALSE, 4);
        gtk_box_pack_start(GTK_BOX(capture_row), fields[i], i == 3, i == 3, 0);
    }
    gtk_box_pack_start(GTK_BOX(filters), capture_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(filters), filter_row, FALSE, FALSE, 0);

    GtkWidget *filter_options = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app->breaker_toggle = gtk_check_button_new_with_label("Annotation breakers in stream");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->breaker_toggle), TRUE);
    g_signal_connect(app->breaker_toggle, "toggled",
                     G_CALLBACK(on_breaker_toggled), app);
    gtk_box_pack_start(GTK_BOX(filter_options), app->breaker_toggle, FALSE, FALSE, 0);

    GtkWidget *scan_button = gtk_button_new_with_label("Read notes…");
    gtk_widget_set_tooltip_text(scan_button,
        "Read annotations from a folder of Sensor Logger exports");
    g_signal_connect(scan_button, "clicked", G_CALLBACK(on_scan_folder_clicked), app);
    gtk_box_pack_start(GTK_BOX(filter_options), scan_button, FALSE, FALSE, 0);

    app->sources_label = gtk_label_new("No source loaded");
    gtk_label_set_xalign(GTK_LABEL(app->sources_label), 0);
    gtk_widget_set_hexpand(app->sources_label, TRUE);
    gtk_box_pack_end(GTK_BOX(filter_options), app->sources_label, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(filters), filter_options, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), filters, FALSE, FALSE, 0);

    app->notebook = gtk_notebook_new();
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_observation_page(app),
                             gtk_label_new("Observations"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_group_page(app, FALSE),
                             gtk_label_new("SSID groups"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_group_page(app, TRUE),
                             gtk_label_new("BSSID / OUI"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_network_page(app),
                             gtk_label_new("Network DB"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_compare_page(app),
                             gtk_label_new("Compare"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_overview_page(app),
                             gtk_label_new("Overview"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_db_overview_page(app),
                             gtk_label_new("DB Overview"));
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), build_map_page(app),
                             gtk_label_new("Map"));
    g_signal_connect(app->notebook, "switch-page", G_CALLBACK(on_page_switch), app);

    GtkWidget *inspector = build_inspector(app);
    GtkWidget *workspace = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_pack1(GTK_PANED(workspace), app->notebook, TRUE, FALSE);
    GtkWidget *inspector_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(inspector_scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(inspector_scroll), inspector);
    gtk_paned_pack2(GTK_PANED(workspace), inspector_scroll, FALSE, FALSE);
    gtk_paned_set_position(GTK_PANED(workspace), 1100);
    gtk_box_pack_start(GTK_BOX(root), workspace, TRUE, TRUE, 0);

    GtkWidget *status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(status), 6);
    app->status_label = gtk_label_new("Ready.");
    gtk_label_set_xalign(GTK_LABEL(app->status_label), 0);
    gtk_widget_set_hexpand(app->status_label, TRUE);
    app->scope_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app->scope_label), 1);
    app->warning_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app->warning_label), 1);
    gtk_box_pack_start(GTK_BOX(status), app->status_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(status), app->scope_label, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(status), app->warning_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), status, FALSE, FALSE, 0);

    populate_tag_combo(app);

    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->band_combo), "All bands");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->band_combo), "2.4 GHz");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->band_combo), "5 GHz");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->band_combo), "6 GHz");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->band_combo), "Unknown band");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->band_combo), 0);

    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->annotation_combo), "All observations");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->annotation_combo), "Annotated only");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->annotation_combo), "Unannotated only");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->annotation_combo), 0);

    g_signal_connect(app->search_entry, "search-changed",
                     G_CALLBACK(on_filter_changed), app);
    g_signal_connect(app->tag_combo, "changed", G_CALLBACK(on_filter_changed), app);
    g_signal_connect(app->band_combo, "changed", G_CALLBACK(on_filter_changed), app);
    g_signal_connect(app->channel_entry, "changed", G_CALLBACK(on_filter_changed), app);
    g_signal_connect(app->annotation_combo, "changed", G_CALLBACK(on_filter_changed), app);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static gboolean snapshot_timeout(gpointer data) {
    App *app = data;
    GdkWindow *win = gtk_widget_get_window(app->window);
    if (win) {
        gint w = gdk_window_get_width(win);
        gint h = gdk_window_get_height(win);
        GdkPixbuf *pb = gdk_pixbuf_get_from_window(win, 0, 0, w, h);
        GError *error = NULL;
        if (pb) {
            gdk_pixbuf_save(pb, app->snapshot_path, "png", &error, NULL);
            g_object_unref(pb);
        }
        if (error) {
            g_printerr("snapshot: %s\n", error->message);
            g_error_free(error);
        } else {
            g_print("snapshot: wrote %s (%dx%d)\n", app->snapshot_path, w, h);
        }
    } else {
        g_printerr("snapshot: window has no GdkWindow\n");
    }
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}


static gchar *app_db_path(void) {
    const gchar *override = g_getenv("WIFI_ATLAS_DB");
    if (override && *override) return g_strdup(override);
    return g_build_filename(g_get_user_data_dir(), "wifi-report-atlas", "networks.db", NULL);
}

int main(int argc, char **argv) {
    /* pull --snapshot PATH out of argv before GTK sees it */
    gchar *snapshot_path = NULL;
    {
        const gchar *env_snap = g_getenv("WIFI_ATLAS_SNAPSHOT");
        if (env_snap && *env_snap) snapshot_path = g_strdup(env_snap);
    }
    for (int i = 1; i < argc; i++) {
        if (g_strcmp0(argv[i], "--snapshot") == 0) {
            if (i + 1 < argc) {
                g_free(snapshot_path);
                snapshot_path = g_strdup(argv[i + 1]);
                for (int k = i; k + 2 <= argc; k++) argv[k] = argv[k + 2];
                argc -= 2;
                argv[argc] = NULL;
            }
            break;
        }
    }

    gtk_init(&argc, &argv);

    App *app = g_new0(App, 1);
    app->ds = dataset_new();
    app->filtered = g_ptr_array_new();
    app->sort_key = SORT_TIMESTAMP;
    app->sort_ascending = TRUE;
    app->query = g_strdup("");
    app->tag_filter = g_strdup("all");
    app->band_filter = g_strdup("all");
    app->breakers = TRUE;
    app->snapshot_path = snapshot_path;
    app->db_path = app_db_path();
    {
        gchar *dir = g_path_get_dirname(app->db_path);
        g_mkdir_with_parents(dir, 0700);
        g_free(dir);
    }

    build_ui(app);
    gtk_widget_show_all(app->window);
    set_visible(app->warning_label, FALSE);

    const gchar *start_page = g_getenv("WIFI_ATLAS_START_PAGE");
    if (start_page && *start_page) app_set_view(app, atoi(start_page));

    if (argc > 1) {
        import_paths(app, (const gchar **)(argv + 1), (guint)(argc - 1));
    } else {
        GError *error = NULL;
        if (dataset_import_text(app->ds, dataset_sample_json(), -1,
                                "Sensor Logger sample.json", &error)) {
            rebuild_all(app);
            update_inspector(app);
            set_status(app, "Sample dataset loaded — import your Sensor Logger reports to begin.");
        } else {
            if (error) g_error_free(error);
        }
    }

    /* notes of all exports in the Logs folder are read at startup:
     * $WIFI_ATLAS_LOGS, else ./Logs, else <binary dir>/Logs */
    {
        const gchar *env_logs = g_getenv("WIFI_ATLAS_LOGS");
        gchar *cwd = g_get_current_dir();
        gchar *cand[3] = { env_logs && *env_logs ? g_strdup(env_logs) : NULL,
                           g_build_filename(cwd, "Logs", NULL), NULL };
        gchar *exe = g_file_read_link("/proc/self/exe", NULL);
        if (exe) {
            gchar *exe_dir = g_path_get_dirname(exe);
            cand[2] = g_build_filename(exe_dir, "Logs", NULL);
            g_free(exe_dir);
            g_free(exe);
        }
        for (guint i = 0; i < 3; i++) {
            if (cand[i] && g_file_test(cand[i], G_FILE_TEST_IS_DIR)) {
                guint files = 0;
                guint added = scan_annotation_dir(app, cand[i], &files);
                if (added) {
                    rebuild_all(app);
                    update_inspector(app);
                    set_status(app, "Read %u new notes from %u files in %s", added, files, cand[i]);
                }
                break;
            }
        }
        for (guint i = 0; i < 3; i++) g_free(cand[i]);
        g_free(cwd);
    }

    if (app->snapshot_path)
        g_timeout_add(1800, snapshot_timeout, app);

    gtk_main();

    map_view_free(app->map);
    g_ptr_array_free(app->filtered, TRUE);
    dataset_free(app->ds);
    g_free(app->query);
    g_free(app->tag_filter);
    g_free(app->band_filter);
    g_free(app->db_path);
    g_free(app->logs_dir);
    if (app->scanned) g_hash_table_destroy(app->scanned);
    g_free(app->snapshot_path);
    g_free(app);
    return 0;
}
