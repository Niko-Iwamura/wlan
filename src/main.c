/*
 * Wi-Fi Report Atlas — native GTK3 WLAN log analyzer.
 *
 * Builds on the Sensor Logger JSON/CSV/ZIP workflow and preserves the
 * observation stream, group views, network catalog, annotations and
 * route comparison of the original report workbench.
 */
#include "model.h"
#include "db.h"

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
    VIEW_COUNT
};

enum {
    OBS_SSID, OBS_BSSID, OBS_TAGS, OBS_CHANNEL, OBS_FREQUENCY, OBS_SIGNAL,
    OBS_BAND, OBS_VENDOR, OBS_TIME, OBS_BG, OBS_POINTER, OBS_N
};

enum {
    AGG_KEY, AGG_COUNT, AGG_STRONGEST, AGG_CHANNELS, AGG_EXTRA, AGG_N
};

enum {
    NET_BSSID, NET_SSID, NET_OBS, NET_RANGE, NET_CHANNELS, NET_TAGS,
    NET_FIRST, NET_VENDOR, NET_N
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
    GtkWidget *breaker_toggle;

    GtkWidget *status_label;
    GtkWidget *scope_label;
    GtkWidget *sources_label;
    GtkWidget *warning_label;

    GtkWidget *notebook;
    GtkWidget *rail_buttons[VIEW_COUNT];

    GtkWidget *tree_obs;
    GtkWidget *tree_ssid;
    GtkWidget *tree_bssid;
    GtkWidget *tree_network;
    GtkListStore *store_obs;
    GtkListStore *store_ssid;
    GtkListStore *store_bssid;
    GtkListStore *store_network;

    GtkWidget *stat_value[5];
    GtkWidget *stat_sub[5];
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

    GtkWidget *compare_a;
    GtkWidget *compare_b;
    GtkWidget *compare_output;

    WifiRecord *selected;
    Annotation *editing_annotation;
    Annotation *selected_note;

    gchar *snapshot_path;
} App;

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

static void on_destroy(GtkWidget *widget, gpointer data) {
    (void)widget;
    (void)data;
    gtk_main_quit();
}

/* ------------------------------------------------------------------ */
/* filtering / sorting                                                 */
/* ------------------------------------------------------------------ */

static gboolean record_matches(App *app, WifiRecord *r) {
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
    gtk_list_store_set(app->store_obs, &iter,
                       OBS_SSID, text,
                       OBS_BSSID, "",
                       OBS_TAGS, "annotation",
                       OBS_CHANNEL, "",
                       OBS_FREQUENCY, "",
                       OBS_SIGNAL, "",
                       OBS_BAND, "",
                       OBS_VENDOR, "",
                       OBS_TIME, ann->time_raw ? ann->time_raw : "",
                       OBS_BG, "#251f3f",
                       OBS_POINTER, NULL,
                       -1);
    g_free(text);
    g_free(meta);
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
                           OBS_BG, NULL,
                           OBS_POINTER, r,
                           -1);
        g_free(tags);
        g_free(channel);
        g_free(freq);
        g_free(signal);
        g_free(time);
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

static void rebuild_networks(App *app) {
    gtk_list_store_clear(app->store_network);

    gboolean from_db = app->db_toggle &&
        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app->db_toggle));

    if (from_db) {
        guint count = 0;
        gchar *error = NULL;
        GPtrArray *rows = wifi_db_load_networks(app->db_path, &count, &error);
        if (error) {
            set_status(app, "DB: %s", error);
            g_free(error);
        }
        for (guint i = 0; i < rows->len; i++) {
            DbNetwork *n = g_ptr_array_index(rows, i);
            gchar *range = n->has_signal
                ? g_strdup_printf("%g … %g (avg %.1f)", n->signal_min, n->signal_max,
                                  n->signal_avg ? n->signal_avg : 0)
                : g_strdup("—");
            gchar *tags = n->security_tags && *n->security_tags
                ? g_strdup(n->security_tags) : g_strdup("—");
            GtkTreeIter iter;
            gtk_list_store_append(app->store_network, &iter);
            gtk_list_store_set(app->store_network, &iter,
                               NET_BSSID, n->bssid,
                               NET_SSID, *n->ssid ? n->ssid : "<hidden SSID>",
                               NET_OBS, n->obs_count,
                               NET_RANGE, range,
                               NET_CHANNELS, *n->channels ? n->channels : "—",
                               NET_TAGS, tags,
                               NET_FIRST, n->first_seen_text && *n->first_seen_text
                                   ? n->first_seen_text : "—",
                               NET_VENDOR, n->vendor,
                               -1);
            g_free(range);
            g_free(tags);
        }
        g_ptr_array_unref(rows);
        return;
    }

    guint count = 0;
    NetworkEntry **entries = dataset_networks_sorted(app->ds, &count);
    for (guint i = 0; i < count; i++) {
        NetworkEntry *e = entries[i];
        gchar *range;
        if (e->has_level)
            range = g_strdup_printf("%g … %g (avg %.1f)", e->min_level, e->max_level,
                                    e->level_samples
                                        ? e->sum_level / (gdouble)e->level_samples
                                        : 0.0);
        else
            range = g_strdup("—");
        gchar *channels = channels_join(e->channels, 8);
        gchar *tags = tags_join(e->tags, 4, TRUE);
        gchar *first = format_timestamp(e->first_seen, "");
        GtkTreeIter iter;
        gtk_list_store_append(app->store_network, &iter);
        gtk_list_store_set(app->store_network, &iter,
                           NET_BSSID, e->bssid,
                           NET_SSID, e->ssid,
                           NET_OBS, e->obs_count,
                           NET_RANGE, range,
                           NET_CHANNELS, channels,
                           NET_TAGS, tags,
                           NET_FIRST, first,
                           NET_VENDOR, e->vendor,
                           -1);
        g_free(range);
        g_free(channels);
        g_free(tags);
        g_free(first);
    }
    network_entries_free(entries);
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
    gchar *title = g_strdup_printf("<b>%s</b>\n<span size=\"smaller\" foreground=\"#8fa3b8\">%s</span>",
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

static void rebuild_compare_sources(App *app) {
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(app->compare_a));
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(app->compare_b));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->compare_a), "— select —");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->compare_b), "— select —");
    for (guint i = 0; i < app->ds->sources->len; i++) {
        const gchar *source = g_ptr_array_index(app->ds->sources, i);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->compare_a), source);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app->compare_b), source);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->compare_a), 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->compare_b), 0);
}

static void combo_ellipsize(GtkWidget *combo) {
    GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(combo));
    if (cells) {
        g_object_set(cells->data,
                     "ellipsize", PANGO_ELLIPSIZE_END,
                     "width-chars", 18,
                     "max-width-chars", 30,
                     NULL);
        g_list_free(cells);
    }
}

static void run_compare(App *app) {
    gchar *a = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->compare_a));
    gchar *b = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(app->compare_b));
    if (!a || !b || g_str_has_prefix(a, "—") || g_str_has_prefix(b, "—") ||
        g_strcmp0(a, b) == 0) {
        set_status(app, "Pick two different source files to compare.");
        g_free(a);
        g_free(b);
        return;
    }
    CompareResult *result = compare_captures(app->ds, a, b, 90);
    GString *out = g_string_new("");
    g_string_append_printf(out, "%s — %s\n\n", result->verdict, result->summary);
    g_string_append_printf(out, "Jaccard %.3f · %u shared BSSIDs · %u strong matches · %u rare APs\n",
                           result->jaccard, result->common_bssids->len,
                           result->strong_matches->len, result->rare_matches->len);
    if (result->annotation_overlap->len) {
        g_string_append(out, "\nAnnotation proximity\n");
        for (guint i = 0; i < MIN(result->annotation_overlap->len, 8); i++) {
            AnnotationOverlap *ov = g_ptr_array_index(result->annotation_overlap, i);
            g_string_append_printf(out, "  %s  ↔  %s  (%" G_GINT64_FORMAT "s)\n",
                                   ov->text_a, ov->text_b, ov->delta_seconds);
        }
    }
    if (result->strong_matches->len) {
        g_string_append(out, "\nStrong-signal matches (≤ -65 dBm within 90 s)\n");
        for (guint i = 0; i < MIN(result->strong_matches->len, 12); i++) {
            StrongMatch *m = g_ptr_array_index(result->strong_matches, i);
            g_string_append_printf(out, "  %s   %g / %g dBm\n", m->bssid, m->level_a, m->level_b);
        }
    }
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->compare_output));
    gtk_text_buffer_set_text(buffer, out->str, -1);
    g_string_free(out, TRUE);
    set_status(app, "Comparison complete: %s", result->verdict);
    compare_result_free(result);
    g_free(a);
    g_free(b);
}

/* ------------------------------------------------------------------ */
/* view switching / full rebuild                                       */
/* ------------------------------------------------------------------ */

static void populate_tag_combo(App *app);

static void update_rail_buttons(App *app) {
    DatasetStats stats = dataset_stats(app->ds);
    const gchar *labels[VIEW_COUNT];
    labels[VIEW_OBSERVATIONS] = g_strdup_printf("Observation stream   %u", app->filtered->len);
    labels[VIEW_SSIDS] = g_strdup_printf("SSID groups   %u", stats.ssids);
    labels[VIEW_BSSIDS] = g_strdup_printf("BSSID / OUI groups   %u", stats.bssids);
    labels[VIEW_NETWORKS] = g_strdup_printf("Network catalog   %u", stats.bssids);
    labels[VIEW_COMPARE] = g_strdup("Device / route compare");
    for (gint i = 0; i < VIEW_COUNT; i++) {
        gtk_button_set_label(GTK_BUTTON(app->rail_buttons[i]), labels[i]);
        g_free((gchar *)labels[i]);
        if (i == app->view) add_class(app->rail_buttons[i], "rail-active");
        else gtk_style_context_remove_class(gtk_widget_get_style_context(app->rail_buttons[i]),
                                            "rail-active");
    }
}

static void app_set_view(App *app, gint view) {
    app->view = view;
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), view);
    update_rail_buttons(app);
    rebuild_view(app);
    if (view != VIEW_OBSERVATIONS) {
        app->selected = NULL;
        update_inspector(app);
    }
    if (view == VIEW_COMPARE) rebuild_compare_sources(app);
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
    update_rail_buttons(app);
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
    rebuild_compare_sources(app);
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
    app->selected = NULL;
    app->editing_annotation = NULL;
    app->selected_note = NULL;
    g_ptr_array_set_size(app->filtered, 0);
    gtk_list_store_clear(app->store_obs);
    dataset_clear(app->ds);
}

static void import_path(App *app, const gchar *path) {
    GError *error = NULL;
    drop_sample_if_only(app, path);
    guint records_before = app->ds->records->len;
    guint dup_before = app->ds->duplicate_records;
    if (!dataset_import_file(app->ds, path, &error)) {
        gchar *message = g_strdup_printf("Could not import %s:\n%s", path,
                                         error ? error->message : "unknown error");
        GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(app->window),
                                                   GTK_DIALOG_DESTROY_WITH_PARENT,
                                                   GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                                   "%s", message);
        gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
        g_free(message);
        if (error) g_error_free(error);
        return;
    }

    /* merge only the rows that came from THIS file into the persistent DB */
    guint db_networks = 0;
    if (app->db_path && app->ds->records->len > records_before) {
        Dataset *delta = dataset_slice_new(app->ds, records_before);
        gchar *db_error = NULL;
        if (wifi_db_upsert_dataset(app->db_path, delta, &db_error)) {
            wifi_db_stats(app->db_path, &db_networks, NULL, NULL);
        } else if (db_error) {
            set_status(app, "DB: %s", db_error);
            g_free(db_error);
        }
        dataset_free(delta);
    }

    /* read the notes of every other export next to this file too */
    guint dup_new = app->ds->duplicate_records - dup_before;
    guint notes_new = 0;
    {
        gchar *canon = g_canonicalize_filename(path, NULL);
        gchar *dir = g_path_get_dirname(canon);
        if (!app->scanned)
            app->scanned = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_hash_table_add(app->scanned, canon);   /* table owns canon */
        notes_new = scan_annotation_dir(app, dir, NULL);
        g_free(dir);
    }
    GString *extra_s = g_string_new("");
    if (dup_new) g_string_append_printf(extra_s, " · %u duplicate observations skipped", dup_new);
    if (notes_new) g_string_append_printf(extra_s, " · +%u notes read from folder", notes_new);
    gchar *extra = g_string_free(extra_s, FALSE);

    rebuild_all(app);
    update_inspector(app);
    if (db_networks)
        set_status(app, "Imported %s — %u observations, %u annotations · DB now holds %u networks%s",
                   path, app->ds->records->len, app->ds->annotations->len, db_networks, extra);
    else
        set_status(app, "Imported %s — %u observations, %u annotations%s",
                   path, app->ds->records->len, app->ds->annotations->len, extra);
    g_free(extra);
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
        for (GSList *p = files; p; p = p->next) {
            import_path(app, (const gchar *)p->data);
            g_free(p->data);
        }
        g_slist_free(files);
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

static void on_compare_run(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    run_compare(app);
}

static void on_page_switch(GtkNotebook *notebook, GtkWidget *page, guint page_num,
                           gpointer data) {
    (void)notebook;
    (void)page;
    App *app = data;
    if ((gint)page_num != app->view) {
        app->view = (gint)page_num;
        update_rail_buttons(app);
        rebuild_view(app);
        if (app->view != VIEW_OBSERVATIONS) {
            app->selected = NULL;
            update_inspector(app);
        }
        if (app->view == VIEW_COMPARE) rebuild_compare_sources(app);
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
        for (guint i = 0; uris[i]; i++) {
            GError *error = NULL;
            gchar *path = g_filename_from_uri(uris[i], NULL, &error);
            if (path) {
                import_path(app, path);
                ok = TRUE;
                g_free(path);
            } else if (error) {
                g_error_free(error);
            }
        }
        g_strfreev(uris);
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

static void on_rail_view_clicked(GtkButton *button, gpointer data) {
    App *app = data;
    for (gint v = 0; v < VIEW_COUNT; v++) {
        if (GTK_WIDGET(button) == app->rail_buttons[v]) {
            app_set_view(app, v);
            return;
        }
    }
}

static GtkWidget *build_rail(App *app) {
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *rail = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    add_class(rail, "rail");
    gtk_container_set_border_width(GTK_CONTAINER(rail), 12);

    gtk_box_pack_start(GTK_BOX(rail), kicker_new("WORKSPACE"), FALSE, FALSE, 0);

    GtkWidget *import_button = gtk_button_new_with_label("Import reports");
    add_class(import_button, "primary");
    gtk_widget_set_margin_top(import_button, 6);
    gtk_widget_set_margin_bottom(import_button, 4);
    g_signal_connect(import_button, "clicked", G_CALLBACK(on_import_clicked), app);
    gtk_box_pack_start(GTK_BOX(rail), import_button, FALSE, FALSE, 0);

    GtkWidget *sample_button = gtk_button_new_with_label("Load sample dataset");
    g_signal_connect(sample_button, "clicked", G_CALLBACK(on_sample_clicked), app);
    gtk_box_pack_start(GTK_BOX(rail), sample_button, FALSE, FALSE, 0);

    GtkWidget *scan_button = gtk_button_new_with_label("Read notes from folder…");
    gtk_widget_set_tooltip_text(scan_button,
        "Reads the annotations of every JSON / CSV / ZIP / TAR export in a folder "
        "(e.g. Logs/) and attaches them to matching observations");
    g_signal_connect(scan_button, "clicked", G_CALLBACK(on_scan_folder_clicked), app);
    gtk_box_pack_start(GTK_BOX(rail), scan_button, FALSE, FALSE, 0);

    app->sources_label = label_new("No source loaded", "muted small", 0);
    gtk_widget_set_margin_top(app->sources_label, 6);
    gtk_box_pack_start(GTK_BOX(rail), app->sources_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(rail), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
                       FALSE, FALSE, 10);

    GtkWidget *filter_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkWidget *filter_title = kicker_new("FILTERS");
    gtk_box_pack_start(GTK_BOX(filter_head), filter_title, TRUE, TRUE, 0);
    GtkWidget *reset = gtk_button_new_with_label("Reset");
    add_class(reset, "link");
    g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_filters), app);
    gtk_box_pack_end(GTK_BOX(filter_head), reset, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rail), filter_head, FALSE, FALSE, 0);

    app->search_entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->search_entry), "SSID, BSSID, vendor, tag…");
    g_signal_connect(app->search_entry, "search-changed", G_CALLBACK(on_filter_changed), app);
    gtk_widget_set_margin_top(app->search_entry, 6);
    gtk_box_pack_start(GTK_BOX(rail), app->search_entry, FALSE, FALSE, 0);

    app->tag_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->tag_combo, 200, -1);
    gtk_box_pack_start(GTK_BOX(rail), app->tag_combo, FALSE, FALSE, 0);

    app->band_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->band_combo, 200, -1);
    gtk_box_pack_start(GTK_BOX(rail), app->band_combo, FALSE, FALSE, 0);

    app->channel_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->channel_entry), "Channel (e.g. 36)");
    g_signal_connect(app->channel_entry, "changed", G_CALLBACK(on_filter_changed), app);
    gtk_box_pack_start(GTK_BOX(rail), app->channel_entry, FALSE, FALSE, 0);

    app->annotation_combo = gtk_combo_box_text_new();
    gtk_widget_set_size_request(app->annotation_combo, 200, -1);
    gtk_box_pack_start(GTK_BOX(rail), app->annotation_combo, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(rail), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL),
                       FALSE, FALSE, 10);
    gtk_box_pack_start(GTK_BOX(rail), kicker_new("ANALYSIS"), FALSE, FALSE, 0);

    for (gint i = 0; i < VIEW_COUNT; i++) {
        app->rail_buttons[i] = gtk_button_new_with_label("");
        add_class(app->rail_buttons[i], "rail-btn");
        gtk_widget_set_margin_top(app->rail_buttons[i], 2);
        g_signal_connect(app->rail_buttons[i], "clicked",
                         G_CALLBACK(on_rail_view_clicked), app);
        gtk_box_pack_start(GTK_BOX(rail), app->rail_buttons[i], FALSE, FALSE, 0);
    }

    app->breaker_toggle = gtk_check_button_new_with_label("Annotation breakers in stream");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->breaker_toggle), TRUE);
    gtk_widget_set_margin_top(app->breaker_toggle, 8);
    g_signal_connect(app->breaker_toggle, "toggled", G_CALLBACK(on_breaker_toggled), app);
    gtk_box_pack_start(GTK_BOX(rail), app->breaker_toggle, FALSE, FALSE, 0);

    GtkWidget *footer = label_new("Offline OUI map · 14 prefixes", "muted small", 0);
    gtk_widget_set_margin_top(footer, 10);
    gtk_box_pack_end(GTK_BOX(rail), footer, FALSE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(scrolled), rail);
    gtk_widget_set_size_request(scrolled, 265, -1);
    return scrolled;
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

static GtkWidget *build_observation_page(App *app) {
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_ALWAYS, GTK_POLICY_AUTOMATIC);
    app->store_obs = gtk_list_store_new(OBS_N,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_POINTER);
    app->tree_obs = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->store_obs));
    gtk_tree_view_set_headers_clickable(GTK_TREE_VIEW(app->tree_obs), TRUE);
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(app->tree_obs), TRUE);

    GtkCellRenderer *ssid_renderer = gtk_cell_renderer_text_new();
    g_object_set(ssid_renderer, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    GtkTreeViewColumn *ssid_column = gtk_tree_view_column_new_with_attributes(
        "SSID", ssid_renderer, "text", OBS_SSID, "cell-background", OBS_BG, NULL);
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
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "OUI / VENDOR", OBS_VENDOR, 135, TRUE, SORT_VENDOR);
    add_column(app, GTK_TREE_VIEW(app->tree_obs), "CAPTURED", OBS_TIME, 150, TRUE, SORT_TIMESTAMP);

    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->tree_obs));
    g_signal_connect(selection, "changed", G_CALLBACK(on_obs_selection_changed), app);

    gtk_container_add(GTK_CONTAINER(scrolled), app->tree_obs);
    return scrolled;
}

static GtkWidget *build_group_page(App *app, gboolean by_bssid) {
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    GtkListStore *store = gtk_list_store_new(AGG_N,
        G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    if (by_bssid) app->store_bssid = store;
    else app->store_ssid = store;

    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(view), TRUE);
    add_column(app, GTK_TREE_VIEW(view), by_bssid ? "BSSID" : "SSID", AGG_KEY, 190, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(view), "OCCURRENCES", AGG_COUNT, 100, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(view), "STRONGEST", AGG_STRONGEST, 110, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(view), "CHANNEL COVERAGE", AGG_CHANNELS, 190, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(view), by_bssid ? "VENDOR" : "SIGNATURE", AGG_EXTRA, 180, FALSE, 0);
    g_signal_connect(view, "row-activated", G_CALLBACK(on_group_activated), app);
    if (by_bssid) app->tree_bssid = view;
    else app->tree_ssid = view;
    gtk_container_add(GTK_CONTAINER(scrolled), view);
    return scrolled;
}

static GtkWidget *build_network_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);

    /* persistent SQLite info bar */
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
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_ALWAYS, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    app->store_network = gtk_list_store_new(NET_N,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    app->tree_network = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->store_network));
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(app->tree_network), TRUE);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "BSSID", NET_BSSID, 145, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "SSID", NET_SSID, 160, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "OBS", NET_OBS, 60, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "SIGNAL RANGE", NET_RANGE, 190, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "CHANNELS", NET_CHANNELS, 150, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "SECURITY TAGS", NET_TAGS, 220, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "FIRST SEEN", NET_FIRST, 150, FALSE, 0);
    add_column(app, GTK_TREE_VIEW(app->tree_network), "VENDOR", NET_VENDOR, 170, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(scrolled), app->tree_network);
    gtk_box_pack_start(GTK_BOX(box), scrolled, TRUE, TRUE, 0);
    return box;
}

static GtkWidget *build_compare_page(App *app) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);

    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *label_a = gtk_label_new("Capture A");
    GtkWidget *label_b = gtk_label_new("Capture B");
    app->compare_a = gtk_combo_box_text_new();
    app->compare_b = gtk_combo_box_text_new();
    combo_ellipsize(app->compare_a);
    combo_ellipsize(app->compare_b);
    GtkWidget *run = gtk_button_new_with_label("Run co-location check");
    add_class(run, "primary");
    g_signal_connect(run, "clicked", G_CALLBACK(on_compare_run), app);
    gtk_widget_set_hexpand(app->compare_a, TRUE);
    gtk_widget_set_hexpand(app->compare_b, TRUE);
    gtk_box_pack_start(GTK_BOX(controls), label_a, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), app->compare_a, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(controls), label_b, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), app->compare_b, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(controls), run, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), controls, FALSE, FALSE, 0);

    GtkWidget *hint = label_new_wrap("Pick two imported captures and run the check. It combines BSSID overlap, "
                                    "strong-signal co-visibility (≤ -65 dBm within 90 s), rare APs and annotation timing.",
                                    "muted", 0);
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);

    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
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

    app->annotation_attach_button = gtk_button_new_with_label("Attach existing note");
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

static void setup_settings(void) {
    /* classic scrollbars: overlay scrollbars hide until hover, which makes wide
     * tables look clipped in screenshots and remote sessions */
    GtkSettings *settings = gtk_settings_get_default();
    g_object_set(settings, "gtk-overlay-scrolling", FALSE, NULL);
}

static void setup_css(void) {
    GtkCssProvider *provider = gtk_css_provider_new();
    const gchar *css =
        /* opaque toplevel background: the window must never be see-through
         * (with a compositor a transparent window lets the desktop bleed in) */
        "window { background: #0d141d; color: #d8e0ea; }\n"
        "label { color: #d8e0ea; }\n"
        "headerbar { background: #111822; border-bottom: 1px solid #22303d; color: #eef5f9; }\n"
        "headerbar .title, headerbar .subtitle { color: #eef5f9; }\n"
        "headerbar .subtitle { opacity: 0.65; font-size: 11px; }\n"
        "headerbar button.titlebutton { background: transparent; background-image: none; "
        "border-color: transparent; color: #c4d0da; padding: 4px 6px; }\n"
        "headerbar button.titlebutton:hover { background: #16222e; "
        "background-image: none; color: #eef5f9; }\n"
        ".rail { background: #0e151e; border-right: 1px solid #1d2a36; }\n"
        ".inspector { background: #0e151e; border-left: 1px solid #1d2a36; }\n"
        ".db-bar { background: #0f1720; border: 1px solid #1e2c3a; border-radius: 4px; "
        "padding: 6px 8px; }\n"
        ".statusbar { background: #0b1017; border-top: 1px solid #1d2a36; }\n"
        ".kicker { color: #6f8296; font-size: 10px; font-weight: 700; letter-spacing: 1px; }\n"
        ".panel { background: #111a24; border: 1px solid #1e2c3a; border-radius: 4px; }\n"
        ".panel-heading { color: #eef5f9; font-size: 15px; font-weight: 700; }\n"
        "scrolledwindow.tile, scrolledwindow.tile viewport { background: #111a24; "
        "border: 1px solid #1e2c3a; border-radius: 4px; }\n"
        "scrolledwindow.tile .panel { border: none; }\n"
        "paned > separator { background-color: #1e2c3a; background-image: none; "
        "min-width: 6px; min-height: 6px; }\n"
        "paned > separator:hover { background-color: #2f5a63; }\n"
        ".stat-card { background: #111a24; border: 1px solid #1e2c3a; border-radius: 4px; padding: 9px 11px; }\n"
        ".stat-label { color: #6f8296; font-size: 10px; letter-spacing: 1px; }\n"
        ".stat-value { color: #55d6c2; font-size: 21px; font-weight: 700; }\n"
        ".stat-sub { color: #8fa3b8; font-size: 11px; }\n"
        "button { background: #16222e; background-image: none; color: #e6eef6; "
        "border: 1px solid #263746; border-radius: 3px; padding: 6px 10px; }\n"
        "button:hover { background: #1d2d3b; background-image: none; }\n"
        "button:active, button:checked { background: #1d4a4e; background-image: none; }\n"
        "button:disabled { opacity: 0.55; }\n"
        ".primary { background: #1d6f68; background-image: none; border-color: #2f9e93; color: #eafffb; }\n"
        ".primary:hover { background: #24877e; background-image: none; }\n"
        ".link { background: transparent; background-image: none; border-color: transparent; "
        "color: #55d6c2; padding: 0 4px; }\n"
        ".rail-btn { background: transparent; background-image: none; "
        "border: 1px solid transparent; color: #e6eef6; "
        "padding: 7px 9px; border-radius: 3px; }\n"
        ".rail-btn:hover { background: #16222e; background-image: none; }\n"
        ".rail-active { background: #16333a; background-image: none; "
        "border-color: #55d6c2; color: #ffffff; font-weight: 700; }\n"
        "entry, textview text { background: #0d141d; color: #d8e0ea; "
        "caret-color: #55d6c2; border: 1px solid #263746; border-radius: 3px; padding: 4px 6px; }\n"
        "combobox button, combobox entry { background: #0d141d; background-image: none; "
        "color: #d8e0ea; border: 1px solid #263746; border-radius: 3px; }\n"
        "checkbutton { color: #c4d0da; }\n"
        "treeview { background: #0f1720; color: #c4d0da; }\n"
        "treeview header button { background: #131d27; background-image: none; color: #8fa3b8; "
        "border-right: 1px solid #1e2c3a; }\n"
        "treeview:selected { background: #1d4a4e; }\n"
        "notebook header.top { background: #0d141d; }\n"
        "notebook tab { background: #0d141d; color: #8fa3b8; padding: 4px 12px; "
        "border: 1px solid #1e2c3a; }\n"
        "notebook tab:checked { background: #111a24; color: #55d6c2; font-weight: 700; "
        "border-bottom: 2px solid #55d6c2; }\n"
        "progressbar trough { background: #0b1017; border-radius: 3px; }\n"
        "progressbar progress { background: #55d6c2; border-radius: 3px; min-height: 6px; }\n"
        "progressbar text { color: #dfe8f0; }\n"
        ".band-5 progress { background: #9b8cff; }\n"
        ".band-6 progress { background: #7bd88f; }\n"
        ".band-unknown progress { background: #6f8296; }\n"
        "scrollbar { background: #0b1017; background-image: none; border: none; "
        "box-shadow: none; }\n"
        "scrollbar trough { background: #131d27; background-image: none; "
        "border: none; box-shadow: none; "
        "min-height: 12px; min-width: 12px; }\n"
        "scrollbar slider { background: #4d6a80; background-image: none; border: none; "
        "box-shadow: none; border-radius: 5px; "
        "min-width: 22px; min-height: 22px; margin: 2px; }\n"
        "scrollbar slider:hover { background: #55d6c2; }\n"
        "scrollbar, scrollbar * { -GtkScrollbar-has-backward-stepper: false; "
        "-GtkScrollbar-has-forward-stepper: false; }\n"
        "separator { background: #1d2a36; min-height: 1px; }\n"
        "tooltip { background: #131d27; color: #d8e0ea; border-radius: 3px; }\n"
        ".tag-chip { color: #9b8cff; font-weight: 700; }\n"
        ".tag-chip-rare { color: #6f8296; font-weight: 700; }\n"
        ".combo-chip { color: #55d6c2; font-weight: 700; font-size: 12px; }\n"
        ".combo-chip-rare { color: #6f8296; font-weight: 700; font-size: 12px; }\n"
        ".rank { color: #6f8296; font-size: 11px; }\n"
        ".mono { font-family: monospace; }\n"
        ".muted { color: #8fa3b8; }\n"
        ".small { font-size: 11px; }\n"
        ".note-text { color: #e6eef6; }\n"
        ".note-meta { color: #6f8296; font-size: 10px; }\n"
        ".inspector-title { color: #eef5f9; font-size: 16px; font-weight: 700; }\n"
        ".inspector-details { color: #c4d0da; font-size: 12px; }\n"
        "list, listbox { background: transparent; }\n"
        "list row, listbox row { padding: 2px; }\n"
        "list row:selected, listbox row:selected { background: #1d4a4e; }\n"
        ".warning { color: #e8b74a; }\n";
    gtk_css_provider_load_from_data(provider, css, -1, NULL);
    GdkScreen *screen = gdk_screen_get_default();
    gtk_style_context_add_provider_for_screen(screen, GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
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
}

static void on_import_accel(GtkAccelGroup *group, GObject *acceleratable,
                            guint keyval, GdkModifierType mods, gpointer data) {
    (void)group; (void)acceleratable; (void)keyval; (void)mods;
    on_import_clicked(NULL, data);
}

/* GtkPaned keeps a position only when it is set after the widget knows its
 * size: every paned gets its own one-shot "size-allocate" that sets the split
 * as a percentage of the paned's own extent. */
static void on_paned_first_allocate(GtkWidget *w, GdkRectangle *a, gpointer data) {
    if (g_object_get_data(G_OBJECT(w), "init")) return;
    gboolean vertical = gtk_orientable_get_orientation(GTK_ORIENTABLE(w)) == GTK_ORIENTATION_VERTICAL;
    gint extent = vertical ? a->height : a->width;
    if (extent < (vertical ? 300 : 120)) return;
    g_object_set_data(G_OBJECT(w), "init", GINT_TO_POINTER(1));
    gint percent = GPOINTER_TO_INT(data);
    gint pos = extent * percent / 100;
    if (vertical) pos = CLAMP(pos, 280, 340);   /* tiles + stat cards, rest for the tables */
    gtk_paned_set_position(GTK_PANED(w), pos);
}

static void build_ui(App *app) {
    app->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app->window), APP_TITLE);
    gtk_window_set_default_size(GTK_WINDOW(app->window), 1440, 860);
    gtk_window_set_position(GTK_WINDOW(app->window), GTK_WIN_POS_CENTER);
    g_signal_connect(app->window, "destroy", G_CALLBACK(on_destroy), NULL);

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

    /* Single set of window controls: this header bar REPLACES the
     * WM title bar (gtk_window_set_titlebar), so close/minimize are drawn
     * exactly once. Never pack a header bar as a plain child — that produced
     * a duplicate set of window buttons under SSD environments. */
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), APP_TITLE);
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header), APP_SUBTITLE);
    GtkWidget *import_button = gtk_button_new_with_label("Import");
    g_signal_connect(import_button, "clicked", G_CALLBACK(on_import_clicked), app);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), import_button);
    GtkWidget *sample_button = gtk_button_new_with_label("Sample");
    g_signal_connect(sample_button, "clicked", G_CALLBACK(on_sample_clicked), app);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), sample_button);
    GtkWidget *export_db = gtk_button_new_with_label("Export DB");
    g_signal_connect(export_db, "clicked", G_CALLBACK(on_export_db_clicked), app);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), export_db);
    GtkWidget *export_csv = gtk_button_new_with_label("Export CSV");
    g_object_set_data(G_OBJECT(export_csv), "csv", GINT_TO_POINTER(1));
    g_signal_connect(export_csv, "clicked", G_CALLBACK(on_export_clicked), app);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), export_csv);
    GtkWidget *export_json = gtk_button_new_with_label("Export JSON");
    g_signal_connect(export_json, "clicked", G_CALLBACK(on_export_clicked), app);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), export_json);
    gtk_widget_show_all(header);
    gtk_window_set_titlebar(GTK_WINDOW(app->window), header);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_pack_start(GTK_BOX(root), body, TRUE, TRUE, 0);

    GtkWidget *rail = build_rail(app);
    gtk_box_pack_start(GTK_BOX(body), rail, FALSE, FALSE, 0);

    GtkWidget *center = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(center), 10);
    gtk_box_pack_start(GTK_BOX(body), center, TRUE, TRUE, 0);

    GtkWidget *stats = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(stats), build_stat_card(app, 0, "OBSERVATIONS"), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(stats), build_stat_card(app, 1, "UNIQUE SSIDs"), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(stats), build_stat_card(app, 2, "CHANNELS SEEN"), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(stats), build_stat_card(app, 3, "ANNOTATED"), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(stats), build_stat_card(app, 4, "OUI COVERAGE"), TRUE, TRUE, 0);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_pack_start(GTK_BOX(top), stats, FALSE, FALSE, 0);

    /* the four tiles sit in nested GtkPaned: drag the handles to resize */
    GtkWidget *tile_tag = build_panel(app, "SECURITY TAGS · SINGLE", "Most common / rarest",
                                      &app->tag_grid, &app->tag_footer);
    GtkWidget *tile_combo = build_panel(app, "SECURITY COMBOS · PER NETWORK", "Profiles on the air",
                                        &app->combo_grid, &app->combo_footer);
    GtkWidget *tile_band = build_panel(app, "SPECTRUM", "Band distribution",
                                       &app->band_grid, &app->band_footer);
    GtkWidget *tile_chan = build_panel(app, "CHANNELS · PER BAND AND OVERALL", "Most common / rarest",
                                       &app->chan_grid, &app->chan_footer);
    GtkWidget *p3 = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    GtkWidget *p2 = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    GtkWidget *p1 = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_pack1(GTK_PANED(p3), tile_band, TRUE, TRUE);
    gtk_paned_pack2(GTK_PANED(p3), tile_chan, TRUE, TRUE);
    gtk_paned_pack1(GTK_PANED(p2), tile_combo, TRUE, TRUE);
    gtk_paned_pack2(GTK_PANED(p2), p3, TRUE, TRUE);
    gtk_paned_pack1(GTK_PANED(p1), tile_tag, TRUE, TRUE);
    gtk_paned_pack2(GTK_PANED(p1), p2, TRUE, TRUE);
    gtk_paned_set_wide_handle(GTK_PANED(p1), TRUE);
    gtk_paned_set_wide_handle(GTK_PANED(p2), TRUE);
    gtk_paned_set_wide_handle(GTK_PANED(p3), TRUE);
    /* tags 27 % · combos 30 % · bands 16 % · channels 27 % */
    g_signal_connect(p1, "size-allocate", G_CALLBACK(on_paned_first_allocate), GINT_TO_POINTER(27));
    g_signal_connect(p2, "size-allocate", G_CALLBACK(on_paned_first_allocate), GINT_TO_POINTER(41));
    g_signal_connect(p3, "size-allocate", G_CALLBACK(on_paned_first_allocate), GINT_TO_POINTER(37));
    gtk_box_pack_start(GTK_BOX(top), p1, TRUE, TRUE, 0);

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
    g_signal_connect(app->notebook, "switch-page", G_CALLBACK(on_page_switch), app);
    /* vertical handle: tiles above, tables below */
    GtkWidget *vpaned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    gtk_paned_set_wide_handle(GTK_PANED(vpaned), TRUE);
    g_signal_connect(vpaned, "size-allocate", G_CALLBACK(on_paned_first_allocate), GINT_TO_POINTER(36));
    gtk_paned_pack1(GTK_PANED(vpaned), top, FALSE, TRUE);
    gtk_paned_pack2(GTK_PANED(vpaned), app->notebook, TRUE, FALSE);
    gtk_box_pack_start(GTK_BOX(center), vpaned, TRUE, TRUE, 0);

    GtkWidget *inspector = build_inspector(app);
    gtk_box_pack_start(GTK_BOX(body), inspector, FALSE, FALSE, 0);

    GtkWidget *status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    add_class(status, "statusbar");
    gtk_container_set_border_width(GTK_CONTAINER(status), 4);
    app->status_label = label_new("Ready.", "muted small", 0);
    gtk_widget_set_hexpand(app->status_label, TRUE);
    app->scope_label = label_new("", "mono small", 0);
    app->warning_label = label_new("", "warning small", 0);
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

    g_signal_connect(app->tag_combo, "changed", G_CALLBACK(on_filter_changed), app);
    g_signal_connect(app->band_combo, "changed", G_CALLBACK(on_filter_changed), app);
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
    setup_settings();
    setup_css();

    App *app = g_new0(App, 1);
    app->ds = dataset_new();
    app->filtered = g_ptr_array_new();
    app->sort_key = SORT_TIMESTAMP;
    app->sort_ascending = FALSE;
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
        for (int i = 1; i < argc; i++)
            import_path(app, argv[i]);
        rebuild_all(app);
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
