// uname.c - print system information.
// Same sources as zsfetch: registry first, sysinfo only for the kernel vendor.
#include "../libc/libc.h"
#include "../libc/string.h"
#include "../reg.h"


static void cfg_str(config_file_t *f, const char *sec, const char *key,
                    char *out, size_t n) {
    if (GetStringValue(sec, key, f, out, n) != 0) out[0] = 0;
}

int md_main(long argc, char **argv) {
    static const char flags[] = "snrvmo";
    int want[6] = {0};

    for (int i = 1; i < (int)argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1] || !strcmp(a, "--help") || !strcmp(a, "-h")) goto usage;
        for (int j = 1; a[j]; j++) {
            if (a[j] == 'a') { for (int k = 0; k < 6; k++) want[k] = 1; continue; }
            int k = 0;
            while (flags[k] && flags[k] != a[j]) k++;
            if (!flags[k]) goto usage;
            want[k] = 1;
        }
    }
    if (argc < 2) want[0] = 1;

    char kver[32] = "", host[64] = "", vendor[64] = "";
    config_file_t f;
    if (reg_open(&f) == 0) {
        cfg_str(&f, REG_KEY_VERSION, "KernelVersion", kver, sizeof(kver));
        cfg_str(&f, REG_KEY_NETWORK, "hostname", host, sizeof(host));
        CloseFile(&f);
    }

    md64api_sysinfo_data_u *info = (md64api_sysinfo_data_u *)malloc(sizeof(*info));
    if (info) {
        memset(info, 0, sizeof(*info));
        int fd = open("$/dev/md64api/sysinfo", O_RDONLY, 0);
        if (fd >= 0) {
            read(fd, info, sizeof(*info));
            close(fd);
            if (info->KernelVendor && info->KernelVendor[0])
                snprintf(vendor, sizeof(vendor), "%s", info->KernelVendor);
            if (!host[0] && info->pcname && info->pcname[0])
                snprintf(host, sizeof(host), "%s", info->pcname);
        }
        free(info);
    }

    const char *value[6] = {
        "mdsys",
        host[0] ? host : "moduos",
        kver[0] ? kver : "unknown",
        vendor[0] ? vendor : "unknown",
        "AMD64",
        "ModuOS",
    };
    int printed = 0;
    for (int k = 0; k < 6; k++) {
        if (!want[k]) continue;
        if (printed++) putchar(' ');
        puts_raw(value[k]);
    }
    putchar('\n');
    return 0;

usage:
    puts("usage: uname [-asnrvmo]");
    puts("  -s kernel  -n hostname  -r release  -v vendor  -m arch  -o OS  -a all");
    return 1;
}