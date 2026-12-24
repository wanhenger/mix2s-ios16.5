/* Apply this device's requested display timezone before launchd starts clients. */
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
extern char **environ;

int main(void)
{
    const char *target = "/var/db/timezone/zoneinfo/Asia/Shanghai";
    const char *path = "/private/var/db/timezone/localtime";
    const char *temp = "/private/var/db/timezone/.hakios-localtime";
    FILE *log = fopen("/private/var/tmp/hakios-timezone.log", "w");
    int result = 1;
    struct stat st;
    char old[512] = {0};
    ssize_t n = readlink(path, old, sizeof(old) - 1);
    if (n >= 0) old[n] = 0;
    if (getpid() == 1 && getuid() == 0 && stat(target, &st) == 0 && S_ISREG(st.st_mode)) {
        if (strcmp(old, target) == 0) result = 0;
        else {
            unlink(temp);
            if (symlink(target, temp) == 0 && rename(temp, path) == 0) result = 0;
            else unlink(temp);
        }
    }
    tzset();
    time_t now = time(NULL);
    struct tm local;
    char display[128] = {0};
    localtime_r(&now, &local);
    strftime(display, sizeof(display), "%Y-%m-%d %H:%M:%S %Z %z", &local);
    if (log) {
        fprintf(log, "timezone: pid=%d uid=%d previous=%s target=%s result=%d errno=%d\n",
                getpid(), getuid(), old, target, result, result ? errno : 0);
        fprintf(log, "timezone: local=%s utc_offset=%ld\n", display, (long)local.tm_gmtoff);
        fflush(log); fsync(fileno(log)); fclose(log);
    }
    sync();
    char *args[] = {"/polaris/bin/mount_webkit", NULL};
    execve(args[0], args, environ);
    return 127;
}
