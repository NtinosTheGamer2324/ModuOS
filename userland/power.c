
#include "libc/libc.h"

#define POWER_SHUTDOWN 0
#define POWER_REBOOT 1

int md_main(long argc, char **argv) {
    if (argc < 2) {
        printf("usage: power <type>\n");
        printf("possible: shutdown, reboot\n");
        return -EINVAL;
    }

    if (!(capget() & CAP_POWER)) {
        printf("Permission denied\n");
        return -EPERM;
    }

    int action;

    if (strcmp(argv[1], "shutdown") == 0) {
        action = POWER_SHUTDOWN;
        printf("Shutting down...\n");
    } else if (strcmp(argv[1], "reboot") == 0) {
        action = POWER_REBOOT;
        printf("Rebooting...\n");
    } else {
        printf("I did not quite catch that: %s\n", argv[1]);
        return -EINVAL;
    }

    int fd = open("$/dev/power", O_RDWR);

    if (fd < 0) {
        printf("Failed to open power device\n");
        return fd;
    }

    int result = invoke(fd, &action, sizeof(action), NULL, 0);

    close(fd);

    if (result < 0) {
        printf("Power operation failed: %d\n", result);
        return result;
    }

    return 0;
}
