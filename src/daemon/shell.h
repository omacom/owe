#pragma once

#include <stdbool.h>

/* Ask the Omarchy shell to draw its background, or to stop drawing it. This
 * never changes which background plugin is enabled: that is the user's choice.
 * Returns 0 when the shell did it, OWED_SHELL_LEFT_ALONE when there is nothing
 * to ask it for, and -1 when it has to be asked again. */
#define OWED_SHELL_LEFT_ALONE 1
int owed_shell_background_set(bool enabled);

/* Whether a refused request needs no retry. `reply` is the shell's error and
 * `plugins` its listPlugins answer, or NULL. */
bool owed_shell_reply_settles(bool enabled, const char *reply, const char *plugins);
