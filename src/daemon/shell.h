#pragma once

#include <stdbool.h>

enum owed_shell_plugin_state {
    OWE_SHELL_PLUGIN_UNKNOWN = -1,
    OWE_SHELL_PLUGIN_DISABLED = 0,
    OWE_SHELL_PLUGIN_ENABLED = 1,
};

enum owed_shell_verify_result {
    OWE_SHELL_VERIFY_UNREACHABLE = -1,
    OWE_SHELL_VERIFY_DISABLED = 0,
    OWE_SHELL_VERIFY_OK = 1,
};

/* Enable or disable the Omarchy shell background plugin. Returns 0 when the
 * shell accepted the change. When used_plugin_enable is non-NULL, sets it to
 * true if the change went through setPluginEnabled instead of setSuspended. */
int owed_shell_plugin_set(bool enabled, bool *used_plugin_enable);

/* Verify that the running shell has its background enabled. */
enum owed_shell_verify_result owed_shell_background_verify(void);

/* Reports whether a shell plugin command reply indicates acceptance (empty
 * output or "ok" after trimming ASCII whitespace). */
bool owed_shell_reply_accepted(const char *reply);

/* Parses `omarchy-shell shell listPlugins` JSON output for omarchy.background's
 * `enabled` field, ignoring `active` (bar options only). */
enum owed_shell_plugin_state owed_shell_plugin_list_state(const char *reply);
