#pragma once

#include <stdbool.h>

struct owed_supervisor;

struct owed_supervisor *owed_supervisor_new(const char *daemon_socket);
void owed_supervisor_free(struct owed_supervisor *s);

/* Spawns the renderer without waiting for its socket so daemon init can overlap. */
int owed_supervisor_prewarm(struct owed_supervisor *s);
/* Returns 0 when the renderer has its socket, 1 while a slow renderer still
 * starts, and -1 on failure. */
int owed_supervisor_ensure_running(struct owed_supervisor *s);
/* Returns 1 once a renderer that was still starting has its socket. */
int owed_supervisor_poll_start(struct owed_supervisor *s);
bool owed_supervisor_starting(struct owed_supervisor *s);
void owed_supervisor_reap(struct owed_supervisor *s);
void owed_supervisor_stop(struct owed_supervisor *s);

int owed_supervisor_send(struct owed_supervisor *s, const char *line, char *reply,
                         unsigned long reply_len);
/* Returns -1 when the renderer did not answer, which a renderer that died of
 * the file does not either, and OWED_LOAD_REJECTED when it refused the load. */
#define OWED_LOAD_REJECTED 1
int owed_supervisor_load(struct owed_supervisor *s, const char *path, const char *kind,
                         const char *from, bool hold);
int owed_supervisor_pause(struct owed_supervisor *s);
int owed_supervisor_resume(struct owed_supervisor *s);
int owed_supervisor_feed_start(struct owed_supervisor *s);
int owed_supervisor_feed_stop(struct owed_supervisor *s);
int owed_supervisor_stop_render(struct owed_supervisor *s);
int owed_supervisor_intro_show(struct owed_supervisor *s);
int owed_supervisor_fade(struct owed_supervisor *s, int ms);
int owed_render_is_alive(struct owed_supervisor *s);
