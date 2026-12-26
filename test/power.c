#include "../src/daemon/power.c"
#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static int attempts, closes, process_result, property_result, reads, changes;
int sd_bus_open_system(sd_bus **bus) { *bus = NULL; attempts++; return -ECONNREFUSED; }
int sd_bus_process(sd_bus *bus, sd_bus_message **message) {
    (void)bus; (void)message; return process_result;
}
int sd_bus_get_property_trivial(sd_bus *bus, const char *destination, const char *path,
                                const char *interface, const char *member, sd_bus_error *error,
                                char type, void *ret) {
    (void)bus; (void)error;
    CHECK(!strcmp(destination, "org.freedesktop.UPower") && !strcmp(interface, destination));
    CHECK(!strcmp(path, "/org/freedesktop/UPower") && !strcmp(member, "OnBattery") && type == 'b');
    reads++;
    if (property_result >= 0) *(int *)ret = 1;
    return property_result;
}
sd_bus *sd_bus_close_unref(sd_bus *bus) { (void)bus; closes++; return NULL; }
void owed_app_on_policy_changed(void) { changes++; }

static void check_signal_cancels_retry(void) {
    /* Build real messages on a private socket pair without a system bus. */
    int pair[2];
    sd_bus *bus = NULL;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    CHECK(sd_bus_new(&bus) >= 0);
    CHECK(sd_bus_set_fd(bus, pair[0], pair[0]) >= 0);
    CHECK(sd_bus_start(bus) >= 0);
    process_result = 0;
    property_result = -ETIMEDOUT;
    for (int value = 0; value <= 1; value++) {
        struct owed_power p = {.system = bus};
        sd_bus_message *m = NULL;
        int before = changes;
        CHECK(!read_battery(&p, true) && owed_power_retry_at_ms(&p) > 0);
        int initial_reads = reads;
        CHECK(sd_bus_message_new_signal(bus, &m, "/org/freedesktop/UPower",
                                        "org.freedesktop.DBus.Properties", "PropertiesChanged") >= 0);
        CHECK(sd_bus_message_append(m, "sa{sv}as", "org.freedesktop.UPower", 1,
                                    "OnBattery", "b", value, 0) >= 0);
        CHECK(sd_bus_message_seal(m, 1, 0) >= 0 && sd_bus_message_rewind(m, true) >= 0);
        CHECK(properties(m, &p, NULL) == 0);
        CHECK(!owed_power_retry_at_ms(&p) && owed_power_on_battery(&p) == value);
        CHECK(owed_power_poll(&p) == 0 && reads == initial_reads && changes == before + value);
        sd_bus_message_unref(m);
    }
    sd_bus_close(bus);
    sd_bus_unref(bus);
    close(pair[1]);
}

int main(void) {
    struct owed_power p = {.system = (sd_bus *)(uintptr_t)1};
    property_result = -ETIMEDOUT;
    int64_t start = power_now_ms();
    CHECK(!read_battery(&p, true) && owed_power_retry_at_ms(&p) >= start + 1000);
    CHECK(owed_power_poll(&p) == 0 && reads == 1 && !attempts);
    p.retry_at_ms = 1;
    property_result = 0;
    CHECK(owed_power_poll(&p) == 0 && reads == 2 && changes == 1 && owed_power_on_battery(&p));
    CHECK(!owed_power_retry_at_ms(&p) && !attempts);

    /* A second timeout preserves the last reading and ends the retry. */
    property_result = -ETIMEDOUT;
    CHECK(!read_battery(&p, true));
    p.retry_at_ms = 1;
    CHECK(owed_power_poll(&p) == 0 && !owed_power_retry_at_ms(&p) && reads == 4);
    CHECK(owed_power_poll(&p) == 0 && reads == 4 && changes == 1 && owed_power_on_battery(&p));
    property_result = -ENOENT;
    CHECK(!read_battery(&p, true) && !owed_power_retry_at_ms(&p));

    /* A disconnect supersedes a battery retry that was already due. */
    p.retry_at_ms = 1;
    process_result = -ECONNRESET;
    CHECK(owed_power_poll(&p) == -1);
    CHECK(reads == 5 && changes == 1 && owed_power_retry_at_ms(&p) > power_now_ms());
    CHECK(closes == 1 && !p.system && owed_power_fd_system(&p) == -1);
    CHECK(owed_power_poll(&p) == 0 && attempts == 0);
    p.retry_at_ms = 0;
    CHECK(owed_power_poll(&p) == 0 && attempts == 1);
    CHECK(owed_power_poll(&p) == 0 && attempts == 1);
    puts("disconnected system bus is removed from poll and reconnects with backoff");
    check_signal_cancels_retry();
}
