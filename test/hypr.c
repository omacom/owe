#include "../src/daemon/hypr.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

int main(void) {
    char runtime[] = "/tmp/owe-hypr-XXXXXX";
    char oversized[PATH_MAX + 1];
    struct owed_hypr h = {0};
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

    rmdir("hypr/live");
    rmdir("hypr");
    rmdir(runtime);
}
