#ifndef CAMERA_QUICKLOOK_H
#define CAMERA_QUICKLOOK_H
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <dlfcn.h>
#include <unistd.h>
#include <string.h>

/* The socket carries a small, volatile copy of the shutter frame. No image
 * file or global IOSurface is created. Verify both endpoints before use. */
enum { QUICK_WIDTH = 96, QUICK_HEIGHT = 72 };
struct quick_frame {
	uint8_t bgra[QUICK_HEIGHT][QUICK_WIDTH][4];
};
static const struct sockaddr_un quick_address = {
	.sun_len = sizeof(struct sockaddr_un), .sun_family = AF_UNIX,
	.sun_path = "/private/var/tmp/hakios-camera-well.sock"
};

static inline bool
quick_peer(int fd, const char *expected)
{
	pid_t pid = 0;
	socklen_t size = sizeof(pid);
	char path[4096] = { 0 };
	int (*pidpath)(int, void *, uint32_t) = dlsym(RTLD_DEFAULT, "proc_pidpath");
	return pidpath && !getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) &&
	    pid > 0 && pidpath(pid, path, sizeof(path)) > 0 && !strcmp(path, expected);
}
#endif
