/* Small SNTP client for this port's Wi-Fi network. No TLS or RTC trust bypasses.
 * Public endpoints: https://www.alibabacloud.com/help/en/ecs/user-guide/alibaba-cloud-ntp-server/
 */
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NTP_DELTA 2208988800ULL
static FILE *logfile;
static double monotonic_seconds(void)
{
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC, &value);
    return value.tv_sec + value.tv_nsec / 1e9;
}
static uint32_t read32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void write32(unsigned char *p, uint32_t value)
{
    p[0] = value >> 24; p[1] = value >> 16; p[2] = value >> 8; p[3] = value;
}
/* Validate the response belongs to our connected UDP request before using its time. */
static int decode(const unsigned char *reply, size_t bytes, const unsigned char *token,
                  double roundtrip, struct timeval *value)
{
    if (bytes < 48 || (reply[0] & 7) != 4 || ((reply[0] >> 3) & 7) < 3 ||
        ((reply[0] >> 3) & 7) > 4 || (reply[0] >> 6) == 3 || reply[1] == 0 || reply[1] > 15 ||
        memcmp(reply + 24, token, 8) || roundtrip < 0 || roundtrip > 3.0) return 0;
    uint64_t ntp = read32(reply + 40);
    if (ntp == 0 && read32(reply + 44) == 0) return 0;
    if (ntp < NTP_DELTA) ntp += 1ULL << 32; /* NTP era after February 2036. */
    uint64_t seconds = ntp - NTP_DELTA;
    if (seconds < 1704067200ULL || seconds >= 4102444800ULL) return 0;
    double fraction = read32(reply + 44) / 4294967296.0 + roundtrip / 2;
    value->tv_sec = (time_t)seconds + (time_t)fraction;
    value->tv_usec = (int)((fraction - (time_t)fraction) * 1000000);
    return 1;
}
static uint32_t wifi_address(void)
{
    struct ifaddrs *list = NULL;
    uint32_t result = 0;
    if (getifaddrs(&list)) return 0;
    for (struct ifaddrs *a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || strcmp(a->ifa_name, "en0") || a->ifa_addr->sa_family != AF_INET ||
            !(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_RUNNING)) continue;
        uint32_t raw = ((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr;
        if (raw && (ntohl(raw) >> 16) != 0xa9fe) result = raw;
    }
    freeifaddrs(list);
    return result;
}
static int sample(const char *server, struct timeval *value, double *delay)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *addresses = NULL;
    int error = getaddrinfo(server, "123", &hints, &addresses);
    if (error) { fprintf(logfile, "ntp: server=%s DNS error=%d\n", server, error); return 0; }
    int success = 0;
    unsigned tried = 0;
    for (struct addrinfo *a = addresses; a && tried++ < 2 && !success; a = a->ai_next) {
        int fd = socket(a->ai_family, SOCK_DGRAM, 0);
        if (fd < 0) continue;
        struct timeval timeout = {3, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        unsigned char request[48] = {0}, reply[512];
        request[0] = 0x23; /* NTP v4 client */
        write32(request + 40, (uint32_t)((uint64_t)time(NULL) + NTP_DELTA));
        write32(request + 44, arc4random());
        double start = monotonic_seconds();
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 && send(fd, request, sizeof(request), 0) == sizeof(request)) {
            ssize_t count = recv(fd, reply, sizeof(reply), 0);
            double elapsed = monotonic_seconds() - start;
            if (count >= 0 && decode(reply, (size_t)count, request + 40, elapsed, value)) {
                *delay = elapsed; success = 1;
            }
        }
        close(fd);
    }
    freeaddrinfo(addresses);
    fprintf(logfile, "ntp: server=%s valid=%d\n", server, success);
    return success;
}
int main(void)
{
    if (getuid() != 0) return 1;
    logfile = fopen("/private/var/tmp/hakios-network-time.log", "w");
    if (!logfile) return 2;
    setvbuf(logfile, NULL, _IOLBF, 0);
    fprintf(logfile, "network-time: waiting for Wi-Fi IPv4; retry=30s resync=1800s timezone=Asia/Shanghai\n");
    const char *servers[] = {"ntp.aliyun.com", "ntp1.aliyun.com", "ntp2.aliyun.com"};
    uint32_t previous = 0;
    double next = 0;
    for (;;) {
        uint32_t address = wifi_address();
        double now = monotonic_seconds();
        if (!address) { previous = 0; next = 0; sleep(5); continue; }
        if (address != previous) { previous = address; next = 0; }
        if (now >= next) {
            struct timeval chosen = {0}, before, after;
            double best_delay = 4, sampled_at = 0;
            const char *selected = NULL;
            for (unsigned i = 0; i < sizeof(servers) / sizeof(servers[0]); i++) {
                struct timeval value;
                double delay;
                if (sample(servers[i], &value, &delay) && delay < best_delay) {
                    chosen = value; best_delay = delay;
                    sampled_at = monotonic_seconds(); selected = servers[i];
                }
            }
            int result = -1;
            if (selected) {
                double advance = monotonic_seconds() - sampled_at;
                int64_t usec = (int64_t)chosen.tv_sec * 1000000 + chosen.tv_usec + (int64_t)(advance * 1000000);
                chosen.tv_sec = (time_t)(usec / 1000000); chosen.tv_usec = (int)(usec % 1000000);
                gettimeofday(&before, NULL);
                result = settimeofday(&chosen, NULL);
                gettimeofday(&after, NULL);
                time_t date = after.tv_sec;
                struct tm local;
                char display[128];
                tzset(); localtime_r(&date, &local);
                strftime(display, sizeof(display), "%Y-%m-%d %H:%M:%S %Z %z", &local);
                fprintf(logfile, "network-time: sync server=%s result=%d errno=%d rtt_ms=%.2f before=%lld after=%lld local=%s\n",
                        selected, result, result ? errno : 0, best_delay * 1000,
                        (long long)before.tv_sec, (long long)after.tv_sec, display);
            }
            fflush(logfile); fsync(fileno(logfile));
            next = monotonic_seconds() + (result == 0 ? 1800 : 30);
        }
        sleep(5);
    }
}
