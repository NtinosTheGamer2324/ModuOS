#include "../libc/libc.h"
#include "../libc/string.h"
#include "../userctl_ipc.h"

int md_main(long argc, char **argv) {
    if (argc != 3) { puts("chown <file> <username>   give a file or folder to a user (admin only)"); return 1; }
    uctl_shm_t *shm = uctl_attach();
    if (!shm) { puts("chown: userctl is not available"); return 1; }
    /* Ids are handed out in order; gid matches uid for normal accounts. */
    for (uint32_t id = 0; id < 256; id++) {
        char name[64];
        if (uctl_name_of_uid(shm, id, name, sizeof(name)) != 0 || strcmp(name, argv[2]) != 0) continue;
        if (chown(argv[1], id, id) != 0) { printf("chown: cannot change %s (are you admin?)\n", argv[1]); return 1; }
        printf("%s now belongs to %s\n", argv[1], name);
        return 0;
    }
    printf("chown: no user called %s\n", argv[2]);
    return 1;
}
