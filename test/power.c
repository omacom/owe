#include "../src/daemon/power.c"
#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static int attempts, closes, reads, profile_reads, changes, property_result, profile_result;
static const char *profile_value = "balanced";
static sd_bus_message_handler_t late_reply;
static sd_bus_message *late_call;
int sd_bus_open_system(sd_bus **bus) { *bus = NULL; attempts++; return -ECONNREFUSED; }
int sd_bus_process(sd_bus *bus, sd_bus_message **message) {
    (void)bus; (void)message; return -ECONNRESET;
}
sd_bus *sd_bus_close_unref(sd_bus *bus) { (void)bus; closes++; return NULL; }
void owed_app_on_policy_changed(void) { changes++; }

int sd_bus_get_property_trivial(sd_bus *bus, const char *destination, const char *path,
                                const char *interface, const char *member, sd_bus_error *error,
                                char type, void *ret) {
    (void)bus; (void)error;
    CHECK(!strcmp(destination, "org.freedesktop.UPower") && !strcmp(interface, destination));
    CHECK(!strcmp(path, "/org/freedesktop/UPower") && !strcmp(member, "OnBattery") && type == 'b');
    reads++;
    if (property_result >= 0) *(int *)ret = true;
    return property_result;
}

int sd_bus_get_property_string(sd_bus *bus, const char *destination, const char *path,
                               const char *interface, const char *member, sd_bus_error *error,
                               char **ret) {
    (void)bus; (void)error;
    CHECK(!strcmp(destination, "org.freedesktop.UPower.PowerProfiles") && !strcmp(interface, destination));
    CHECK(!strcmp(path, "/org/freedesktop/UPower/PowerProfiles") && !strcmp(member, "ActiveProfile"));
    profile_reads++;
    if (profile_result >= 0) {
        *ret = strdup(profile_value);
        CHECK(*ret != NULL);
    }
    return profile_result;
}

int sd_bus_call_async(sd_bus *bus, sd_bus_slot **slot, sd_bus_message *m,
                      sd_bus_message_handler_t callback, void *userdata, uint64_t usec) {
    (void)bus; (void)slot; (void)userdata;
    CHECK(usec == UINT64_MAX && !late_call);
    late_call = sd_bus_message_ref(m);
    late_reply = callback;
    return 0;
}

static void check_late_battery_reply(sd_bus *bus) {
    struct owed_power power = {.system = bus};
    sd_bus_message *reply = NULL;
    int before = changes;
    property_result = -ETIMEDOUT;
    CHECK(!refresh_battery(&power) && !owed_power_on_battery(&power) && late_call);
    CHECK(sd_bus_message_seal(late_call, 2, 0) >= 0);
    CHECK(sd_bus_message_new_method_return(late_call, &reply) >= 0);
    CHECK(sd_bus_message_append(reply, "v", "b", 1) >= 0);
    CHECK(sd_bus_message_seal(reply, 3, 0) >= 0 && sd_bus_message_rewind(reply, true) >= 0);
    CHECK(late_reply(reply, &power, NULL) == 0);
    CHECK(owed_power_on_battery(&power) && changes == before + 1);
    sd_bus_message_unref(reply);
    sd_bus_message_unref(late_call);
    late_call = NULL;
    late_reply = NULL;
}

static void check_power_profile_owner_change(sd_bus *bus) {
    struct owed_power power = {.system = bus};
    sd_bus_message *message = NULL;
    int before = changes;
    profile_result = 0;
    profile_value = "power-saver";
    CHECK(sd_bus_message_new_signal(bus, &message, "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus", "NameOwnerChanged") >= 0);
    CHECK(sd_bus_message_append(message, "sss", "org.freedesktop.UPower.PowerProfiles", "", ":1.4") >= 0);
    CHECK(sd_bus_message_seal(message, 4, 0) >= 0 && sd_bus_message_rewind(message, true) >= 0);
    CHECK(owner_changed(message, &power, NULL) == 0);
    CHECK(profile_reads == 1 && changes == before + 1 && owed_power_power_saver(&power));
    sd_bus_message_unref(message);

    /* A vanished owner leaves the current value alone until a new owner takes over. */
    message = NULL;
    CHECK(sd_bus_message_new_signal(bus, &message, "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus", "NameOwnerChanged") >= 0);
    CHECK(sd_bus_message_append(message, "sss", "org.freedesktop.UPower.PowerProfiles", ":1.4", "") >= 0);
    CHECK(sd_bus_message_seal(message, 5, 0) >= 0 && sd_bus_message_rewind(message, true) >= 0);
    CHECK(owner_changed(message, &power, NULL) == 0);
    CHECK(profile_reads == 1 && changes == before + 1 && owed_power_power_saver(&power));
    sd_bus_message_unref(message);

    /* A restarted daemon in balanced mode clears power_saver. */
    profile_value = "balanced";
    message = NULL;
    CHECK(sd_bus_message_new_signal(bus, &message, "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus", "NameOwnerChanged") >= 0);
    CHECK(sd_bus_message_append(message, "sss", "org.freedesktop.UPower.PowerProfiles", "", ":1.5") >= 0);
    CHECK(sd_bus_message_seal(message, 6, 0) >= 0 && sd_bus_message_rewind(message, true) >= 0);
    CHECK(owner_changed(message, &power, NULL) == 0);
    CHECK(profile_reads == 2 && changes == before + 2 && !owed_power_power_saver(&power));
    sd_bus_message_unref(message);
}

static void check_late_power_profile_reply(sd_bus *bus) {
    struct owed_power power = {.system = bus};
    sd_bus_message *reply = NULL;
    int before = changes;
    profile_result = -ETIMEDOUT;
    CHECK(!refresh_power_profile(&power) && !owed_power_power_saver(&power) && late_call);
    CHECK(sd_bus_message_seal(late_call, 7, 0) >= 0);
    CHECK(sd_bus_message_new_method_return(late_call, &reply) >= 0);
    CHECK(sd_bus_message_append(reply, "v", "s", "power-saver") >= 0);
    CHECK(sd_bus_message_seal(reply, 8, 0) >= 0 && sd_bus_message_rewind(reply, true) >= 0);
    CHECK(late_reply(reply, &power, NULL) == 0);
    CHECK(owed_power_power_saver(&power) && changes == before + 1);
    sd_bus_message_unref(reply);

    reply = NULL;
    CHECK(sd_bus_message_new_method_return(late_call, &reply) >= 0);
    CHECK(sd_bus_message_append(reply, "v", "s", "balanced") >= 0);
    CHECK(sd_bus_message_seal(reply, 9, 0) >= 0 && sd_bus_message_rewind(reply, true) >= 0);
    CHECK(late_reply(reply, &power, NULL) == 0);
    CHECK(!owed_power_power_saver(&power) && changes == before + 2);
    sd_bus_message_unref(reply);
    sd_bus_message_unref(late_call);
    late_call = NULL;
    late_reply = NULL;
    profile_result = 0;
}

static void send_profile_changed(sd_bus *bus, struct owed_power *power, const char *profile, uint64_t cookie) {
    sd_bus_message *m = NULL;
    CHECK(sd_bus_message_new_signal(bus, &m, "/org/freedesktop/UPower/PowerProfiles",
                                    "org.freedesktop.DBus.Properties", "PropertiesChanged") >= 0);
    CHECK(sd_bus_message_append(m, "s", "org.freedesktop.UPower.PowerProfiles") >= 0);
    CHECK(sd_bus_message_open_container(m, 'a', "{sv}") >= 0);
    CHECK(sd_bus_message_append(m, "{sv}", "PerformanceDegraded", "s", "") >= 0);
    CHECK(sd_bus_message_append(m, "{sv}", "ActiveProfile", "s", profile) >= 0);
    CHECK(sd_bus_message_close_container(m) >= 0);
    CHECK(sd_bus_message_append(m, "as", 0) >= 0);
    CHECK(sd_bus_message_seal(m, cookie, 0) >= 0 && sd_bus_message_rewind(m, true) >= 0);
    CHECK(properties(m, power, NULL) == 0);
    sd_bus_message_unref(m);
}

static void check_power_profile_properties(sd_bus *bus) {
    struct owed_power power = {.system = bus};
    int before = changes;
    send_profile_changed(bus, &power, "power-saver", 10);
    CHECK(owed_power_power_saver(&power) && changes == before + 1);
    send_profile_changed(bus, &power, "performance", 11);
    CHECK(!owed_power_power_saver(&power) && changes == before + 2);
    /* Transitions between non-power-saver profiles must not trigger recomputes. */
    send_profile_changed(bus, &power, "balanced", 12);
    CHECK(!owed_power_power_saver(&power) && changes == before + 2);
}

static void check_battery_owner_change(void) {
    int pair[2];
    sd_bus *bus = NULL;
    sd_bus_message *message = NULL;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    CHECK(sd_bus_new(&bus) >= 0);
    CHECK(sd_bus_set_fd(bus, pair[0], pair[0]) >= 0);
    CHECK(sd_bus_start(bus) >= 0);
    CHECK(sd_bus_set_method_call_timeout(bus, 1000) >= 0);
    struct owed_power power = {.system = bus};
    CHECK(sd_bus_message_new_signal(bus, &message, "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus", "NameOwnerChanged") >= 0);
    CHECK(sd_bus_message_append(message, "sss", "org.freedesktop.UPower", "", ":1.3") >= 0);
    CHECK(sd_bus_message_seal(message, 1, 0) >= 0 && sd_bus_message_rewind(message, true) >= 0);
    CHECK(owner_changed(message, &power, NULL) == 0);
    CHECK(reads == 1 && changes == 1 && owed_power_on_battery(&power));
    sd_bus_message_unref(message);
    check_late_battery_reply(bus);
    check_power_profile_owner_change(bus);
    check_late_power_profile_reply(bus);
    check_power_profile_properties(bus);
    sd_bus_close(bus);
    sd_bus_unref(bus);
    close(pair[1]);
}

int main(void) {
    struct owed_power p = {.system = (sd_bus *)(uintptr_t)1};
    CHECK(owed_power_poll(&p) == -1);
    CHECK(closes == 1 && !p.system && owed_power_fd_system(&p) == -1);
    CHECK(owed_power_poll(&p) == 0 && attempts == 0);
    p.retry_at_ms = 0;
    CHECK(owed_power_poll(&p) == 0 && attempts == 1);
    CHECK(owed_power_poll(&p) == 0 && attempts == 1);
    puts("disconnected system bus is removed from poll and reconnects with backoff");
    check_battery_owner_change();
}
