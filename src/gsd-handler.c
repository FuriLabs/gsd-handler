/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "alsa.h"
#include "logind.h"
#include <gio/gio.h>
#include <stdio.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <hybris/properties/properties.h>

typedef struct {
    GSettings *settings_color;
    GSettings *settings_privacy;
    GSettings *settings_location;
    GMainLoop *main_loop;
    GDBusConnection *pq_connection;

    LogindMonitor *logind;
    gboolean night_light_pending;

    guint32 original_min_temperature;
    guint32 original_max_temperature;
    guint32 scale_min;
    guint32 scale_max;
} AppSettings;

static AppSettings *
init_app_settings()
{
    AppSettings* settings = malloc(sizeof(AppSettings));
    if (!settings)
        return NULL;

    settings->settings_color = NULL;
    settings->settings_privacy = NULL;
    settings->settings_location = NULL;
    settings->main_loop = NULL;
    settings->pq_connection = NULL;
    settings->logind = NULL;
    settings->night_light_pending = FALSE;

    GSettingsSchemaSource *schema_source = g_settings_schema_source_get_default();

    GSettingsSchema *color_schema = g_settings_schema_source_lookup(schema_source, "org.gnome.settings-daemon.plugins.color", TRUE);
    if (color_schema) {
        settings->settings_color = g_settings_new("org.gnome.settings-daemon.plugins.color");
        g_settings_schema_unref(color_schema);
    }

    GSettingsSchema *privacy_schema = g_settings_schema_source_lookup(schema_source, "org.gnome.desktop.privacy", TRUE);
    if (privacy_schema) {
        settings->settings_privacy = g_settings_new("org.gnome.desktop.privacy");
        g_settings_schema_unref(privacy_schema);
    }

    GSettingsSchema *location_schema = g_settings_schema_source_lookup(schema_source, "org.gnome.system.location", TRUE);
    if (location_schema) {
        settings->settings_location = g_settings_new("org.gnome.system.location");
        g_settings_schema_unref(location_schema);
    }

    settings->original_min_temperature = 1700;
    settings->original_max_temperature = 4700;
    settings->scale_min = 0;
    settings->scale_max = 1000;

    return settings;
}

static void
call_pq_method(AppSettings *settings,
               const gchar *method,
               int mode)
{
    if (!settings->pq_connection)
        return;

    GError *error = NULL;
    GVariant *result = g_dbus_connection_call_sync(settings->pq_connection,
                                                   "io.FuriOS.PQ",
                                                   "/io/FuriOS/PQ",
                                                   "io.FuriOS.PQ",
                                                   method,
                                                   g_variant_new("(i)", mode),
                                                   G_VARIANT_TYPE("()"),
                                                   G_DBUS_CALL_FLAGS_NONE,
                                                   -1,
                                                   NULL,
                                                   &error);
    if (!result) {
        g_warning("Failed to call %s: %s", method, error->message);
        g_error_free(error);
        return;
    }

    g_variant_unref(result);
}

static gboolean
screen_is_off(AppSettings *app_settings)
{
    return app_settings->logind &&
           logind_monitor_get_screen_state(app_settings->logind) == LOGIND_SCREEN_OFF;
}

static void
on_night_light_enabled(GSettings *settings,
                       gchar *key,
                       gpointer data)
{
    AppSettings *app_settings = (AppSettings*)data;
    gboolean night_light_enabled = g_settings_get_boolean(settings, key);
    g_debug("Current Night Light setting: %s", night_light_enabled ? "enabled" : "disabled");

    /* calling pq while the panel is off hangs the pq hal until pq-2-2 restarts */
    if (screen_is_off(app_settings)) {
        g_debug("Screen is off, deferring Night Light change");
        app_settings->night_light_pending = TRUE;
        return;
    }

    if (night_light_enabled)
        call_pq_method(app_settings, "EnableBlueLight", 1);
    else
        call_pq_method(app_settings, "EnableBlueLight", 0);
}

static void
on_night_light_temperature_changed(GSettings *settings,
                                   gchar *key,
                                   gpointer data)
{
    AppSettings *app_settings = (AppSettings*)data;
    gboolean night_light_enabled = g_settings_get_boolean(settings, "night-light-enabled");

    if (night_light_enabled) {
        if (screen_is_off(app_settings)) {
            g_debug("Screen is off, deferring Night Light temperature change");
            app_settings->night_light_pending = TRUE;
            return;
        }

        guint32 temperature = g_settings_get_uint(settings, key);

        guint32 reversed_temperature = app_settings->original_max_temperature -
                                     (temperature - app_settings->original_min_temperature);

        double scaled_temperature = (double)(reversed_temperature - app_settings->original_min_temperature) *
                                    (app_settings->scale_max - app_settings->scale_min) /
                                    (app_settings->original_max_temperature - app_settings->original_min_temperature) +
                                    app_settings->scale_min;
        scaled_temperature = scaled_temperature * 0.3;

        g_debug("Night Light temperature mapped: %.0f", scaled_temperature);
        call_pq_method(app_settings, "SetBlueLightStrength", (int)scaled_temperature);
    }
}

static void
on_logind_screen_changed(LogindScreenState state,
                         void *data)
{
    AppSettings *app_settings = data;

    if (state == LOGIND_SCREEN_OFF || !app_settings->night_light_pending)
        return;

    app_settings->night_light_pending = FALSE;
    g_debug("Screen is on, applying deferred Night Light change");
    on_night_light_enabled(app_settings->settings_color, "night-light-enabled", app_settings);
    on_night_light_temperature_changed(app_settings->settings_color, "night-light-temperature", app_settings);
}

static void
on_pq_name_appeared(GDBusConnection *connection,
                    const gchar *name,
                    const gchar *name_owner,
                    gpointer data)
{
    AppSettings *settings = data;

    g_set_object(&settings->pq_connection, connection);
    on_night_light_enabled(settings->settings_color, "night-light-enabled", settings);
    on_night_light_temperature_changed(settings->settings_color, "night-light-temperature", settings);
}

static void
on_pq_name_vanished(GDBusConnection *connection,
                    const gchar *name,
                    gpointer data)
{
    AppSettings *settings = data;

    g_clear_object(&settings->pq_connection);
}

static void
clear_directory(const char *path)
{
    DIR *dir = opendir(path);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;
            char full_path[512];
            snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
            remove(full_path);
        }
        closedir(dir);
        rmdir(path);
        g_debug("GStreamer cache cleared.");
    }
}

static void
on_privacy_setting_changed(GSettings *settings,
                           gchar *key,
                           gpointer data)
{
    AppSettings *app_settings = (AppSettings*)data;
    gboolean setting_value = g_settings_get_boolean(settings, key);
    g_debug("Privacy setting '%s' changed to: %s", key, setting_value ? "true" : "false");

    if (g_strcmp0(key, "disable-microphone") == 0) {
        set_capture_state("default", "Capture", setting_value ? 0 : 1);
    } else if (g_strcmp0(key, "disable-camera") == 0) {
        const char *prop_value = setting_value ? "1" : "0";
        int res = property_set("furios.disable.camera", prop_value);

        if (res != 0) {
            g_warning("Failed to set furios.disable.camera=%s (ret=%d)", prop_value, res);
            return;
        }

        if (!setting_value) {
            const char *home = g_getenv("HOME");
            if (home && *home) {
                char cache_dir[512];
                g_snprintf(cache_dir, sizeof(cache_dir),
                           "%s/.cache/gstreamer-1.0", home);
                clear_directory(cache_dir);
            }
        }

        g_debug("Camera privacy: furios.disable.camera=%s", prop_value);
    }
}

static GDBusConnection *
get_system_bus(GError **error)
{
    GDBusConnection *connection;

    connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, error);
    if (!connection) {
        g_prefix_error(error, "Failed connecting to D-Bus system bus: ");
        return NULL;
    }

    return connection;
}

static gboolean
start_systemd_service(const gchar *service_name, GError **error)
{
    g_autoptr(GDBusConnection) connection = NULL;
    g_autoptr(GVariant) start_result = NULL;

    connection = get_system_bus(error);
    if (!connection)
        return FALSE;

    start_result = g_dbus_connection_call_sync(connection,
                                               "org.freedesktop.systemd1",
                                               "/org/freedesktop/systemd1",
                                               "org.freedesktop.systemd1.Manager",
                                               "RestartUnit",
                                               g_variant_new("(ss)",
                                                             service_name,
                                                             "replace"),
                                               G_VARIANT_TYPE("(o)"),
                                               G_DBUS_CALL_FLAGS_NONE,
                                               -1,
                                               NULL,
                                               error);
    if (!start_result) {
        g_prefix_error(error, "Failed to restart %s service: ", service_name);
        return FALSE;
    }

    return TRUE;
}

static gboolean
stop_systemd_service(const gchar *service_name, GError **error)
{
    g_autoptr(GDBusConnection) connection = NULL;
    g_autoptr(GVariant) stop_result = NULL;

    connection = get_system_bus(error);
    if (!connection)
        return FALSE;

    stop_result = g_dbus_connection_call_sync(connection,
                                              "org.freedesktop.systemd1",
                                              "/org/freedesktop/systemd1",
                                              "org.freedesktop.systemd1.Manager",
                                              "StopUnit",
                                              g_variant_new("(ss)",
                                                            service_name,
                                                            "replace"),
                                              G_VARIANT_TYPE("(o)"),
                                              G_DBUS_CALL_FLAGS_NONE,
                                              -1,
                                              NULL,
                                              error);
    if (!stop_result) {
        g_prefix_error(error, "Failed to stop %s service: ", service_name);
        return FALSE;
    }

    return TRUE;
}

static void
on_location_setting_changed(GSettings *settings,
                            gchar *key,
                            gpointer data)
{
    AppSettings *app_settings = (AppSettings*)data;
    gboolean setting_value = g_settings_get_boolean(settings, key);
    g_debug("Location setting '%s' changed to: %s", key, setting_value ? "true" : "false");

    char service_state[PROP_VALUE_MAX];
    GError *error = NULL;

    if (setting_value) {
        if (property_get("init.svc.vendor.gnss-default", service_state, "running") &&
            strcmp(service_state, "stopped") == 0) {
            property_set("ctl.start", "vendor.gnss-default");
            g_debug("GNSS service started.");

            if (!start_systemd_service("geoclue.service", &error)) {
                g_warning("Failed to restart geoclue service: %s", error->message);
                g_clear_error(&error);
            }
        }
    } else {
        if (property_get("init.svc.vendor.gnss-default", service_state, "stopped") &&
            strcmp(service_state, "running") == 0) {
            property_set("ctl.stop", "vendor.gnss-default");
            g_debug("GNSS service stopped.");

            if (!stop_systemd_service("geoclue.service", &error)) {
                g_warning("Failed to stop geoclue service: %s", error->message);
                g_clear_error(&error);
            }
        }
    }
}

static void
cleanup_app_settings(AppSettings *settings)
{
    if (!settings)
        return;

    if (settings->settings_color)
        g_object_unref(settings->settings_color);
    if (settings->settings_privacy)
        g_object_unref(settings->settings_privacy);
    if (settings->settings_location)
        g_object_unref(settings->settings_location);
    if (settings->main_loop)
        g_main_loop_unref(settings->main_loop);
    g_clear_object(&settings->pq_connection);
    logind_monitor_free(settings->logind);

    free(settings);
}

int
main(int argc, char **argv)
{
    AppSettings *app_settings = init_app_settings();
    if (!app_settings) {
        g_printerr("Failed to initialize application settings\n");
        return 1;
    }

    guint pq_watch_id = 0;

    if (app_settings->settings_color) {
        app_settings->logind = logind_monitor_new(on_logind_screen_changed, app_settings);

        pq_watch_id = g_bus_watch_name(G_BUS_TYPE_SESSION,
                                       "io.FuriOS.PQ",
                                       G_BUS_NAME_WATCHER_FLAGS_NONE,
                                       on_pq_name_appeared,
                                       on_pq_name_vanished,
                                       app_settings,
                                       NULL);

        g_signal_connect(app_settings->settings_color, "changed::night-light-enabled",
                         G_CALLBACK(on_night_light_enabled), app_settings);
        g_signal_connect(app_settings->settings_color, "changed::night-light-temperature",
                         G_CALLBACK(on_night_light_temperature_changed), app_settings);
    }

    if (app_settings->settings_privacy) {
        g_signal_connect(app_settings->settings_privacy, "changed::disable-camera",
                         G_CALLBACK(on_privacy_setting_changed), app_settings);
        g_signal_connect(app_settings->settings_privacy, "changed::disable-microphone",
                         G_CALLBACK(on_privacy_setting_changed), app_settings);
        g_signal_connect(app_settings->settings_privacy, "changed::disable-sound-output",
                         G_CALLBACK(on_privacy_setting_changed), app_settings);
    }

    if (app_settings->settings_location)
        g_signal_connect(app_settings->settings_location, "changed::enabled",
                         G_CALLBACK(on_location_setting_changed), app_settings);

    app_settings->main_loop = g_main_loop_new(NULL, FALSE);
    if (app_settings->main_loop)
        g_main_loop_run(app_settings->main_loop);

    if (pq_watch_id)
        g_bus_unwatch_name(pq_watch_id);

    cleanup_app_settings(app_settings);
    return 0;
}
