#include "telemetry.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define GPS_DEVICE "/dev/ttyS6"
#define GPS_MAX_AGE_SECONDS 90

static pthread_t gps_thread;
static bool gps_thread_started = false;
static volatile bool gps_stop = false;
static pthread_mutex_t gps_lock = PTHREAD_MUTEX_INITIALIZER;
static bool gps_valid = false;
static double gps_latitude = 0;
static double gps_longitude = 0;
static time_t gps_received_at = 0;

static time_t monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static bool read_int_file(const char *path, int *value)
{
    FILE *file = fopen(path, "r");
    if (!file) return false;
    int result = fscanf(file, "%d", value);
    fclose(file);
    return result == 1;
}

static void read_battery(struct telemetry_snapshot *snapshot)
{
    int percent;
    if (read_int_file("/sys/class/power_supply/battery/capacity", &percent) &&
        percent >= 0 && percent <= 100) {
        snapshot->battery_valid = true;
        snapshot->battery_percent = percent;
    }
    FILE *file = fopen("/sys/class/power_supply/battery/status", "r");
    if (!file) return;
    char status[32] = {0};
    if (fgets(status, sizeof(status), file)) {
        if (strncmp(status, "Charging", 8) == 0 ||
            strncmp(status, "Full", 4) == 0) {
            snapshot->charging_valid = true;
            snapshot->charging = true;
        } else if (strncmp(status, "Discharging", 11) == 0 ||
                   strncmp(status, "Not charging", 12) == 0) {
            snapshot->charging_valid = true;
            snapshot->charging = false;
        }
    }
    fclose(file);
}

static bool nmea_coordinate(const char *text, const char *hemisphere,
                            int degree_digits, double *result)
{
    if (!text || !hemisphere || strlen(text) <= (size_t)degree_digits + 1 ||
        strlen(hemisphere) != 1) return false;
    char degree_text[4] = {0};
    memcpy(degree_text, text, (size_t)degree_digits);
    char *end = NULL;
    long degrees = strtol(degree_text, &end, 10);
    if (!end || *end != '\0') return false;
    double minutes = strtod(text + degree_digits, &end);
    if (!end || *end != '\0' || minutes < 0 || minutes >= 60) return false;
    char hemi = hemisphere[0];
    if (degree_digits == 2 && hemi != 'N' && hemi != 'S') return false;
    if (degree_digits == 3 && hemi != 'E' && hemi != 'W') return false;
    double coordinate = degrees + minutes / 60.0;
    if (coordinate > (degree_digits == 2 ? 90.0 : 180.0)) return false;
    *result = (hemi == 'S' || hemi == 'W') ? -coordinate : coordinate;
    return true;
}

static void handle_nmea_line(char *line)
{
    if (line[0] != '$') return;
    char *star = strchr(line, '*');
    if (!star || strlen(star + 1) < 2) return;
    unsigned char checksum = 0;
    for (char *cursor = line + 1; cursor < star; cursor++)
        checksum ^= (unsigned char)*cursor;
    char checksum_text[3] = {star[1], star[2], 0};
    char *end = NULL;
    long expected = strtol(checksum_text, &end, 16);
    if (!end || *end != '\0' || expected != checksum) return;
    *star = '\0';

    char *fields[16] = {0};
    int count = 0;
    fields[count++] = line;
    for (char *cursor = line; *cursor && count < 16; cursor++) {
        if (*cursor == ',') {
            *cursor = '\0';
            fields[count++] = cursor + 1;
        }
    }
    if (strlen(fields[0]) < 6 || strcmp(fields[0] + strlen(fields[0]) - 3, "RMC") != 0 ||
        count < 7) return;

    double latitude = 0, longitude = 0;
    bool valid = strcmp(fields[2], "A") == 0 &&
                 nmea_coordinate(fields[3], fields[4], 2, &latitude) &&
                 nmea_coordinate(fields[5], fields[6], 3, &longitude);
    pthread_mutex_lock(&gps_lock);
    gps_valid = valid;
    if (valid) {
        gps_latitude = latitude;
        gps_longitude = longitude;
        gps_received_at = monotonic_seconds();
    }
    pthread_mutex_unlock(&gps_lock);
}

static void *gps_reader(void *arg)
{
    (void)arg;
    int fd = open(GPS_DEVICE, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct termios previous, settings;
    if (tcgetattr(fd, &previous) != 0) {
        close(fd);
        return NULL;
    }
    settings = previous;
    cfmakeraw(&settings);
    cfsetispeed(&settings, B9600);
    cfsetospeed(&settings, B9600);
    if (tcsetattr(fd, TCSANOW, &settings) != 0) {
        close(fd);
        return NULL;
    }

    char line[128] = {0};
    size_t length = 0;
    while (!gps_stop) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(fd, &readfds);
        struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
        int ready = select(fd + 1, &readfds, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;
        char buffer[256];
        ssize_t bytes = read(fd, buffer, sizeof(buffer));
        if (bytes < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            break;
        }
        for (ssize_t i = 0; i < bytes; i++) {
            unsigned char ch = (unsigned char)buffer[i];
            if (ch == '\n') {
                line[length] = '\0';
                handle_nmea_line(line);
                length = 0;
            } else if (ch != '\r') {
                if (length + 1 < sizeof(line)) line[length++] = (char)ch;
                else length = 0;
            }
        }
    }
    tcsetattr(fd, TCSANOW, &previous);
    close(fd);
    return NULL;
}

int init_telemetry(void)
{
    if (gps_thread_started) return 0;
    gps_stop = false;
    if (pthread_create(&gps_thread, NULL, gps_reader, NULL) != 0) return -1;
    gps_thread_started = true;
    return 0;
}

void deinit_telemetry(void)
{
    if (!gps_thread_started) return;
    gps_stop = true;
    pthread_join(gps_thread, NULL);
    gps_thread_started = false;
}

void telemetry_get_snapshot(struct telemetry_snapshot *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    read_battery(snapshot);
    pthread_mutex_lock(&gps_lock);
    time_t age = monotonic_seconds() - gps_received_at;
    if (gps_valid && gps_received_at && age >= 0 &&
        age <= GPS_MAX_AGE_SECONDS) {
        snapshot->location_valid = true;
        snapshot->latitude = gps_latitude;
        snapshot->longitude = gps_longitude;
    }
    pthread_mutex_unlock(&gps_lock);
}
