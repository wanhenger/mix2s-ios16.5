/* Invalidate pre-camera MobileGestalt caches once, before launchd starts clients. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "camera_ui_board.h"

int main(void)
{
    const char *camera_source="/polaris/camera-resources/CMCapture.framework";
    const char *camera_target="/System/Library/PrivateFrameworks/CMCapture.framework";
    if(geteuid()==0 && rear_camera_declared() &&
       access("/polaris/camera-resources/CMCapture.framework/D52g/AVCaptureSession.plist",R_OK)==0) {
        int mounted=mount("bindfs",camera_target,MNT_RDONLY,(void *)camera_source);
        printf("camera-ui: D52g camera configuration mount=%d errno=%d\n",mounted,mounted?errno:0);
        if(mounted) return 1;
    }
    static const char marker[] = "/private/var/db/hakios-camera-capabilities-v2";
    static const char *paths[] = {
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist",
        "/private/var/mobile/Library/Caches/com.apple.MobileGestalt.plist"
    };
    struct stat st;
    if (geteuid() != 0 || !rear_camera_declared()) return 0;
    if (lstat(marker, &st) == 0) return 0;
    unsigned saved = 0, failures = 0;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        const char *path = paths[i];
        if (lstat(path, &st) != 0) {
            if (errno != ENOENT) failures++;
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            printf("camera-ui: cache preparation skipped a non-regular file\n");
            failures++;
            continue;
        }
        char backup[512];
        int n = snprintf(backup, sizeof(backup), "%s.hakios-before-camera-v2", path);
        if (n < 0 || (size_t)n >= sizeof(backup)) {
            failures++;
            continue;
        }
        /* link fails if a backup already exists, preserving the original cache. */
        if (link(path, backup) != 0) {
            printf("camera-ui: cache backup failed index=%u errno=%d\n", i, errno);
            failures++;
            continue;
        }
        if (unlink(path) != 0) {
            printf("camera-ui: cache invalidation failed index=%u errno=%d\n", i, errno);
            failures++;
            continue;
        }
        saved++;
    }
    if (!failures) {
        int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            static const char text[] = "camera-rear=1; original cache preserved beside source\n";
            if (write(fd, text, sizeof(text) - 1) != sizeof(text) - 1 || fsync(fd) != 0) failures++;
            close(fd);
        } else failures++;
    }
    printf("camera-ui: cache preparation saved=%u failures=%u\n", saved, failures);
    sync();
    return failures ? 1 : 0;
}
