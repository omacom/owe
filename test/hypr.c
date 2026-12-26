#include "../src/daemon/hypr.c"

#include <pthread.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static int policy_changes;
void owed_app_on_policy_changed(void) { policy_changes++; }

struct mock_hypr {
    int req_fd;
    pthread_mutex_t mu;
    const char *layers_json;
    int layers_requests;
    bool stop;
};

static void *mock_hypr_req_thread(void *arg) {
    struct mock_hypr *m = arg;
    for (;;) {
        int cfd = accept(m->req_fd, NULL, NULL);
        if (cfd < 0) break;
        pthread_mutex_lock(&m->mu);
        bool stop = m->stop;
        const char *layers = m->layers_json;
        pthread_mutex_unlock(&m->mu);
        if (stop) {
            close(cfd);
            break;
        }
        char req[128] = {0};
        ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
        const char *reply = "[]";
        if (n > 0) {
            if (strcmp(req, "j/layers") == 0) {
                pthread_mutex_lock(&m->mu);
                m->layers_requests++;
                pthread_mutex_unlock(&m->mu);
                reply = layers;
            } else if (strcmp(req, "j/monitors") == 0) {
                reply = "[{\"name\":\"DP-1\",\"disabled\":false,\"dpmsStatus\":true,"
                        "\"activeWorkspace\":{\"id\":1}}]";
            } else if (strcmp(req, "j/clients") == 0) {
                reply = "[]";
            } else if (strncmp(req, "j/getoption ", 12) == 0) {
                reply = "{\"int\":1}";
            }
        }
        (void)!send(cfd, reply, strlen(reply), MSG_NOSIGNAL);
        close(cfd);
    }
    return NULL;
}

static void send_event_and_poll(struct owed_hypr *h, int ev_client_fd, const char *line) {
    CHECK(send(ev_client_fd, line, strlen(line), MSG_NOSIGNAL) == (ssize_t)strlen(line));
    for (int i = 0; i < 50; i++) {
        int r = owed_hypr_poll(h);
        if (r > 0) return;
        usleep(1000);
    }
    CHECK(!"expected owed_hypr_poll to observe layer event");
}

int main(void) {
    char runtime[] = "/tmp/owe-hypr-XXXXXX";
    char oversized[PATH_MAX + 1];
    struct owed_hypr h = {0};
    CHECK(setenv("OWE_DRM_DPMS", "0", 1) == 0);
    CHECK(mkdtemp(runtime) && chdir(runtime) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", runtime, 1) == 0);
    CHECK(mkdir("hypr", 0700) == 0);
    CHECK(mkdir("hypr/live", 0700) == 0);

    CHECK(setenv("HYPRLAND_INSTANCE_SIGNATURE", "stale", 1) == 0);
    resolve_sock_dir(&h);
    CHECK(!h.sock_dir[0]);

    int fd = owe_ipc_listen("hypr/live/.socket2.sock");
    CHECK(fd >= 0);
    resolve_sock_dir(&h);
    char live[sizeof(runtime) + sizeof("/hypr/live")];
    snprintf(live, sizeof(live), "%s/hypr/live", runtime);
    CHECK(strcmp(h.sock_dir, live) == 0);
    close(fd);
    CHECK(unlink("hypr/live/.socket2.sock") == 0);

    memset(oversized, 'x', PATH_MAX);
    oversized[PATH_MAX] = '\0';
    CHECK(setenv("HYPRLAND_INSTANCE_SIGNATURE", oversized, 1) == 0);
    resolve_sock_dir(&h);
    CHECK(!h.sock_dir[0]);

    /* Real Hyprland socket round-trip for openlayer/closelayer and j/layers. */
    CHECK(setenv("HYPRLAND_INSTANCE_SIGNATURE", "live", 1) == 0);
    int ev_srv = owe_ipc_listen("hypr/live/.socket2.sock");
    int req_srv = owe_ipc_listen("hypr/live/.socket.sock");
    CHECK(ev_srv >= 0 && req_srv >= 0);

    const char *layers_empty =
        "{\"DP-1\":{\"levels\":{\"0\":[{\"namespace\":\"owe-background\"}],"
        "\"3\":[{\"namespace\":\"omarchy-notifications\"}]}}}";
    const char *layers_screensaver =
        "{\"DP-1\":{\"levels\":{\"0\":[{\"namespace\":\"owe-background\"}]}},"
        "\"DP-2\":{\"levels\":{\"3\":[{\"namespace\":\"org.omarchy.screensaver\"}]}}}";
    const char *layers_preview_only =
        "{\"DP-1\":{\"levels\":{\"3\":[{\"namespace\":\"org.omarchy.screensaver-look\"}]}}}";

    struct mock_hypr mock = {.req_fd = req_srv, .layers_json = layers_empty};
    pthread_mutex_init(&mock.mu, NULL);
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, mock_hypr_req_thread, &mock) == 0);

    struct owed_hypr *live_h = owed_hypr_new();
    CHECK(live_h && owed_hypr_event_fd(live_h) >= 0);
    int ev_cli = accept(ev_srv, NULL, NULL);
    CHECK(ev_cli >= 0);
    CHECK(!owed_hypr_screensaver(live_h));

    int before = policy_changes;
    pthread_mutex_lock(&mock.mu);
    mock.layers_json = layers_screensaver;
    pthread_mutex_unlock(&mock.mu);
    send_event_and_poll(live_h, ev_cli, "openlayer>>org.omarchy.screensaver\n");
    CHECK(owed_hypr_screensaver(live_h));
    CHECK(policy_changes == before + 1);

    /* Unrelated layer events do not query j/layers or re-trigger policy. */
    pthread_mutex_lock(&mock.mu);
    int reqs_before = mock.layers_requests;
    pthread_mutex_unlock(&mock.mu);
    const char *unrelated = "openlayer>>omarchy-notifications\ncloselayer>>omarchy-notifications\n";
    CHECK(send(ev_cli, unrelated, strlen(unrelated), MSG_NOSIGNAL) == (ssize_t)strlen(unrelated));
    usleep(5000);
    CHECK(owed_hypr_poll(live_h) == 0);
    pthread_mutex_lock(&mock.mu);
    int reqs_after = mock.layers_requests;
    pthread_mutex_unlock(&mock.mu);
    CHECK(reqs_after == reqs_before);
    CHECK(owed_hypr_screensaver(live_h));
    CHECK(policy_changes == before + 1);

    /* Closing screensaver resumes; similarly prefixed namespaces must not match. */
    pthread_mutex_lock(&mock.mu);
    mock.layers_json = layers_preview_only;
    pthread_mutex_unlock(&mock.mu);
    send_event_and_poll(live_h, ev_cli, "closelayer>>org.omarchy.screensaver\n");
    CHECK(!owed_hypr_screensaver(live_h));
    CHECK(policy_changes == before + 2);

    /* Refresh picks up a screensaver that was already open before reconnect. */
    pthread_mutex_lock(&mock.mu);
    mock.layers_json = layers_screensaver;
    pthread_mutex_unlock(&mock.mu);
    owed_hypr_refresh(live_h);
    CHECK(owed_hypr_screensaver(live_h));
    CHECK(policy_changes == before + 3);

    /* A failed close query must not leave playback paused until the next event. */
    pthread_mutex_lock(&mock.mu);
    mock.layers_json = "";
    pthread_mutex_unlock(&mock.mu);
    send_event_and_poll(live_h, ev_cli, "closelayer>>org.omarchy.screensaver\n");
    CHECK(owed_hypr_screensaver(live_h));
    pthread_mutex_lock(&mock.mu);
    mock.layers_json = layers_empty;
    pthread_mutex_unlock(&mock.mu);
    owed_hypr_tick(live_h);
    CHECK(!owed_hypr_screensaver(live_h));
    CHECK(policy_changes == before + 4);

    owed_hypr_free(live_h);
    close(ev_cli);
    close(ev_srv);

    pthread_mutex_lock(&mock.mu);
    mock.stop = true;
    pthread_mutex_unlock(&mock.mu);
    int wake = owe_ipc_connect("hypr/live/.socket.sock");
    if (wake >= 0) close(wake);
    pthread_join(tid, NULL);
    pthread_mutex_destroy(&mock.mu);
    close(req_srv);

    CHECK(unlink("hypr/live/.socket.sock") == 0);
    CHECK(unlink("hypr/live/.socket2.sock") == 0);
    rmdir("hypr/live");
    rmdir("hypr");
    rmdir(runtime);
    return 0;
}
