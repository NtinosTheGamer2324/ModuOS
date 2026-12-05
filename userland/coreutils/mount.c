#include "../libc/libc.h"
#include "../libc/string.h"

int md_main(long argc, char** argv) {
    if (argc != 3) {
        printf("Usage: mount <vdrive> <lba>\n");
        return 1;
    }

    int vdrive = atoi(argv[1]);
    uint32_t lba = (uint32_t)atoi(argv[2]);

    // there are no internal kernel FSes so pass 0 for FS since it will get resolved automatically.
    int slot = mount_drive(vdrive, lba, 0);
    if (slot < 0) {
        printf("Mount failed: %d\n", slot);
        return 1;
    }

    printf("Mounted slot %d\n", slot);
    return 0;
}
