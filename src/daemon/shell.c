#include "shell.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "owe_spawn.h"
#include "strutil.h"
#include "yyjson.h"

#define BACKGROUND_PLUGIN "omarchy.background"
#define PLUGIN_LIST_MAX (1024 * 1024)

/* Prefer the first omarchy-shell on PATH, then the session Omarchy tree. */
static const char *shell_command(void) {
    static char resolved[PATH_MAX];
    const char *path = getenv("PATH");
    if (path) {
        const char *cursor = path;
        while (*cursor) {
            const char *end = strchr(cursor, ':');
            size_t len = end ? (size_t)(end - cursor) : strlen(cursor);
            char candidate[PATH_MAX];
            if (len > 0 && len < sizeof(candidate)) {
                snprintf(candidate, sizeof(candidate), "%.*s/omarchy-shell", (int)len, cursor);
                if (access(candidate, X_OK) == 0) {
                    snprintf(resolved, sizeof(resolved), "%s", candidate);
                    return resolved;
                }
            }
            cursor = end ? end + 1 : cursor + len;
        }
    }
    {
        const char *omarchy = getenv("OMARCHY_PATH");
        if (omarchy && *omarchy) {
            snprintf(resolved, sizeof(resolved), "%s/bin/omarchy-shell", omarchy);
            if (access(resolved, X_OK) == 0) {
                return resolved;
            }
        }
    }
    return "omarchy-shell";
}

bool owed_shell_reply_settles(bool enabled, const char *reply, const char *plugins) {
    bool stock_off = false;
    bool clone_on = false;
    size_t i, max;
    yyjson_val *plugin;
    yyjson_doc *doc;
    /* An older clone, or another background plugin: it cannot be suspended, so
     * it never hid itself either, and the renderer draws above it. */
    if (strstr(reply, "Function not found")) {
        return true;
    }
    if (!plugins || !strstr(reply, "Target not found")) {
        return false;
    }
    doc = yyjson_read(plugins, strlen(plugins), 0);
    yyjson_arr_foreach(yyjson_doc_get_root(doc), i, max, plugin) {
        const char *id = yyjson_get_str(yyjson_obj_get(plugin, "id"));
        const char *source = yyjson_get_str(yyjson_obj_get(plugin, "clonedFrom"));
        bool on = yyjson_get_bool(yyjson_obj_get(plugin, "enabled"));
        if (id && strcmp(id, BACKGROUND_PLUGIN) == 0) stock_off = !on;
        if (source && strcmp(source, BACKGROUND_PLUGIN) == 0 && on) clone_on = true;
    }
    yyjson_doc_free(doc);
    /* A plugin that is still loading starts with its still visible. */
    return enabled ? clone_on : stock_off;
}

int owed_shell_background_set(bool enabled) {
    char log[4096];
    const char *command = shell_command();
    char *suspend[] = { (char *)command, "background", "setSuspended",
                        (char *)(enabled ? "false" : "true"), NULL };
    /* omarchy-shell gives the shell 2 seconds to answer by default. A shell
     * that is still starting, as at login, can take longer, so let it use most
     * of the time this call waits for it. */
    setenv("OMARCHY_SHELL_IPC_TIMEOUT", "4s", 0);
    /* Prevent any fallback to qs ipc from blocking on qtengine/xdg-desktop-portal. */
    setenv("QT_QPA_PLATFORMTHEME", "", 1);
    setenv("QT_NO_XDG_DESKTOP_PORTAL", "1", 1);
    if (owe_spawn_capture(command, suspend, log, sizeof(log), 5000) != 0) {
        char *list[] = { (char *)command, "shell", "listPlugins", NULL };
        char *plugins = strstr(log, "Target not found") ? malloc(PLUGIN_LIST_MAX) : NULL;
        bool settled;
        if (plugins && owe_spawn_capture(command, list, plugins, PLUGIN_LIST_MAX, 5000) != 0) {
            plugins[0] = '\0';
        }
        settled = owed_shell_reply_settles(enabled, log, plugins);
        free(plugins);
        owe_trim(log);
        if (!settled) {
            OWE_WARN("shell background %s failed: %s", enabled ? "enable" : "disable",
                     log[0] ? log : "command failed");
            return -1;
        }
        OWE_INFO("the shell's background plugin was left alone: %s", log);
        return OWED_SHELL_LEFT_ALONE;
    }
    OWE_INFO("shell background %s", enabled ? "enabled" : "disabled");
    return 0;
}
