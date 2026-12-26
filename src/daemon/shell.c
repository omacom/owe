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

static bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool owed_shell_reply_accepted(const char *reply) {
    const char *start;
    const char *end;
    size_t len;
    if (!reply) {
        return true;
    }
    start = reply;
    while (*start && is_ascii_space(*start)) {
        start++;
    }
    end = start + strlen(start);
    while (end > start && is_ascii_space(end[-1])) {
        end--;
    }
    len = (size_t)(end - start);
    return len == 0 || (len == 2 && memcmp(start, "ok", 2) == 0);
}

static void shell_prepare_env(void) {
    /* omarchy-shell gives the shell 2 seconds to answer by default. A shell
     * that is still starting, as at login, can take longer to switch a
     * plugin, so let it use most of the time this call waits for it. */
    setenv("OMARCHY_SHELL_IPC_TIMEOUT", "4s", 0);
    /* Prevent any fallback to qs ipc from blocking on qtengine/xdg-desktop-portal. */
    setenv("QT_QPA_PLATFORMTHEME", "", 1);
    setenv("QT_NO_XDG_DESKTOP_PORTAL", "1", 1);
}

static bool shell_reply_unreachable(const char *reply) {
    if (!reply || !*reply) {
        return false;
    }
    return strstr(reply, "not running") != NULL ||
           strstr(reply, "not responding") != NULL ||
           strstr(reply, "not ready") != NULL;
}

enum owed_shell_plugin_state owed_shell_plugin_list_state(const char *reply) {
    yyjson_doc *doc;
    yyjson_val *root;
    size_t idx, max;
    yyjson_val *item;
    enum owed_shell_plugin_state state = OWE_SHELL_PLUGIN_DISABLED;

    if (!reply || !*reply) {
        return OWE_SHELL_PLUGIN_UNKNOWN;
    }
    doc = yyjson_read(reply, strlen(reply), 0);
    if (!doc) {
        return OWE_SHELL_PLUGIN_UNKNOWN;
    }
    root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return OWE_SHELL_PLUGIN_UNKNOWN;
    }
    yyjson_arr_foreach(root, idx, max, item) {
        yyjson_val *id;
        yyjson_val *enabled;
        if (!yyjson_is_obj(item)) {
            continue;
        }
        id = yyjson_obj_get(item, "id");
        if (!yyjson_equals_str(id, "omarchy.background")) {
            continue;
        }
        /* Ignore `active`: Omarchy only sets it for bar options, so it is
         * always false for service plugins like omarchy.background. */
        enabled = yyjson_obj_get(item, "enabled");
        if (yyjson_is_bool(enabled) && yyjson_get_bool(enabled)) {
            state = OWE_SHELL_PLUGIN_ENABLED;
        } else {
            state = OWE_SHELL_PLUGIN_DISABLED;
        }
        break;
    }
    yyjson_doc_free(doc);
    return state;
}

int owed_shell_plugin_set(bool enabled, bool *used_plugin_enable) {
    char log[4096];
    const char *command = shell_command();
    char *argv[] = { (char *)command, "shell", "setPluginEnabled", "omarchy.background",
                     (char *)(enabled ? "true" : "false"), NULL };
    char *suspend[] = { (char *)command, "background", "setSuspended",
                        (char *)(enabled ? "false" : "true"), NULL };
    if (used_plugin_enable) {
        *used_plugin_enable = false;
    }
    shell_prepare_env();
    /* setSuspended is intentionally void (empty stdout with exit 0). */
    if (owe_spawn_capture(command, suspend, log, sizeof(log), 5000) == 0 &&
        owed_shell_reply_accepted(log)) {
        OWE_INFO("shell background %s", enabled ? "enabled" : "disabled");
        return 0;
    }
    /* setPluginEnabled prints "unknown" and exits 0 if the shell's plugin scan
     * has not registered omarchy.background yet, so check stdout too. */
    if (owe_spawn_capture(command, argv, log, sizeof(log), 5000) != 0 ||
        !owed_shell_reply_accepted(log)) {
        owe_trim(log);
        OWE_WARN("shell background %s failed: %s", enabled ? "enable" : "disable",
                 log[0] ? log : "command failed");
        return -1;
    }
    if (used_plugin_enable) {
        *used_plugin_enable = true;
    }
    OWE_INFO("shell background %s", enabled ? "enabled" : "disabled");
    return 0;
}

enum owed_shell_verify_result owed_shell_background_verify(void) {
    const size_t list_cap = 65536;
    char *list_buf = malloc(list_cap);
    char log[4096];
    const char *command = shell_command();
    char *list[] = { (char *)command, "shell", "listPlugins", NULL };
    char *suspend[] = { (char *)command, "background", "setSuspended", "false", NULL };

    shell_prepare_env();
    if (list_buf) {
        int rc = owe_spawn_capture(command, list, list_buf, list_cap, 5000);
        if (rc == 0) {
            enum owed_shell_plugin_state state = owed_shell_plugin_list_state(list_buf);
            free(list_buf);
            if (state == OWE_SHELL_PLUGIN_ENABLED) {
                return OWE_SHELL_VERIFY_OK;
            }
            if (state == OWE_SHELL_PLUGIN_DISABLED) {
                return OWE_SHELL_VERIFY_DISABLED;
            }
        } else {
            bool unreachable = shell_reply_unreachable(list_buf);
            free(list_buf);
            if (unreachable) {
                return OWE_SHELL_VERIFY_UNREACHABLE;
            }
        }
    }
    /* Fallback when listPlugins is unavailable or returns non-JSON: a void
     * exit-0 setSuspended proves the background target is loaded. */
    if (owe_spawn_capture(command, suspend, log, sizeof(log), 5000) == 0 &&
        owed_shell_reply_accepted(log)) {
        return OWE_SHELL_VERIFY_OK;
    }
    if (shell_reply_unreachable(log)) {
        return OWE_SHELL_VERIFY_UNREACHABLE;
    }
    return OWE_SHELL_VERIFY_DISABLED;
}
