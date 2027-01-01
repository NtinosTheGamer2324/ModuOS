// zsfetch.c - system information fetch for ModuOS
//
//   zsfetch                 logo on the left, info on the right
//   zsfetch --no-logo       info only
//   zsfetch --big-logo      the full "ModuOS" banner above the info
//   zsfetch --no-bar        no memory bar
//   zsfetch --no-color      plain text
//   zsfetch --no-sysinfo    never touch $/dev/md64api/sysinfo
//   zsfetch -h              help
//
// Where the data comes from (MD64API is the last resort, not the first):
//   /ModuOS/System64/registry/   OS + kernel version, hostname, shell, theme,
//                                timezone, DNS  (lib_cfg)
//   CPUID                        CPU brand, vendor, hypervisor (ring 3 safe)
//   md_cpu_count()               online CPUs
//   time_ms()                    uptime
//   $/proc                       process count
//   $/dev/md64api/ram/lower+upper  boot-time RAM size (multiboot)
//   userctl                      current user name (same as whoami)
//
// $/dev/md64api/sysinfo is only read for what nothing else can tell us:
// used RAM, GPU, disk model, board/BIOS, TPM/Secure Boot, kernel vendor and
// the RTC date. If it is missing, or --no-sysinfo is given, those lines are
// simply left out.
//
// Build: needs lib_cfg, so build.sh must list it:  zsfetch:cfg
#include "libc/libc.h"
#include "libc/string.h"
#include "reg.h"
#include "userctl_ipc.h"


#define ESC "\x1b"
#define RESET  ESC "[0m"
#define BOLD   ESC "[1m"

typedef struct {
    int color;
    int logo;       /* 0 none, 1 small side logo, 2 big banner */
    int bar;
    int sysinfo;    /* allow reading $/dev/md64api/sysinfo */
} opts_t;

/* ---- small helpers ------------------------------------------------------ */

static const char *nz(const char *s) { return (s && s[0]) ? s : ""; }

static int has(const char *s) { return s && s[0]; }

/* Reads a decimal number from a devfs text node (ram/lower, ram/upper).
 * Returns 0 and leaves *out untouched on failure. */
static int read_dev_u64(const char *path, unsigned long long *out) {
    int fd = open(path, 0, 0);
    if (fd < 0) return 0;
    char buf[32];
    long n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    *out = strtoull(buf, NULL, 10);
    return 1;
}

/* Boot-time RAM in KB from multiboot meminfo: lower + upper + the 1 MB hole. */
static unsigned long long boot_ram_kb(void) {
    unsigned long long lo = 0, up = 0;
    int a = read_dev_u64("$/dev/md64api/ram/lower", &lo);
    int b = read_dev_u64("$/dev/md64api/ram/upper", &up);
    if (!a && !b) return 0;
    return lo + up + 1024ULL;
}

/* ---- registry ----------------------------------------------------------- */

typedef struct {
    char osver[32], kver[32];
    char hostname[64], shell[128], theme[32], tz[48], dns[48];
} sysconf_t;

static void cfg_str(config_file_t *f, const char *sec, const char *key,
                    char *out, size_t n) {
    out[0] = 0;
    if (GetStringValue(sec, key, f, out, n) != 0) out[0] = 0;
}

/* Missing file or keys just leave the fields empty. */
static void load_sysconf(sysconf_t *c) {
    memset(c, 0, sizeof(*c));
    config_file_t f;
    if (reg_open(&f) != 0) return;
    cfg_str(&f, REG_KEY_VERSION,  "OSVersion",     c->osver,    sizeof(c->osver));
    cfg_str(&f, REG_KEY_VERSION,  "KernelVersion", c->kver,     sizeof(c->kver));
    cfg_str(&f, REG_KEY_ENVIRONMENT,   "shell",         c->shell,    sizeof(c->shell));
    cfg_str(&f, REG_KEY_APPEARANCE,   "theme",         c->theme,    sizeof(c->theme));
    cfg_str(&f, REG_KEY_REGIONAL, "Timezone",      c->tz,       sizeof(c->tz));
    cfg_str(&f, REG_KEY_NETWORK,  "hostname",      c->hostname, sizeof(c->hostname));
    cfg_str(&f, REG_KEY_NETWORK,  "DNSserver",     c->dns,      sizeof(c->dns));
    CloseFile(&f);
}

/* ---- CPUID -------------------------------------------------------------- */

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    __asm__ volatile ("cpuid"
                      : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                      : "a"(leaf), "c"(sub));
}

static void cpu_brand(char *out, size_t n) {
    uint32_t r[4];
    char raw[49];
    out[0] = 0;

    cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000004u) {
        for (uint32_t i = 0; i < 3; i++) {
            cpuid(0x80000002u + i, 0, r);
            memcpy(raw + i * 16, r, 16);
        }
        raw[48] = 0;
        /* trim leading spaces and collapse runs of spaces */
        size_t o = 0;
        int sp = 1;
        for (size_t i = 0; raw[i] && o + 1 < n; i++) {
            if (raw[i] == ' ') { if (!sp) out[o++] = ' '; sp = 1; }
            else { out[o++] = raw[i]; sp = 0; }
        }
        while (o && out[o - 1] == ' ') o--;
        out[o] = 0;
    }
    if (!out[0]) {                          /* no brand string: use the vendor */
        cpuid(0, 0, r);
        char v[13];
        memcpy(v, &r[1], 4); memcpy(v + 4, &r[3], 4); memcpy(v + 8, &r[2], 4);
        v[12] = 0;
        snprintf(out, n, "%s", v);
    }
}

/* Returns a hypervisor name, or NULL on bare metal. */
static const char *hypervisor_name(void) {
    uint32_t r[4];
    cpuid(1, 0, r);
    if (!(r[2] & (1u << 31))) return NULL;

    cpuid(0x40000000u, 0, r);
    char v[13];
    memcpy(v, &r[1], 4); memcpy(v + 4, &r[2], 4); memcpy(v + 8, &r[3], 4);
    v[12] = 0;

    if (!strcmp(v, "KVMKVMKVM"))      return "KVM";
    if (!strcmp(v, "TCGTCGTCGTCG"))   return "QEMU (TCG)";
    if (!strcmp(v, "VMwareVMware"))   return "VMware";
    if (!strcmp(v, "VBoxVBoxVBox"))   return "VirtualBox";
    if (!strcmp(v, "Microsoft Hv"))   return "Hyper-V";
    if (!strcmp(v, "XenVMMXenVMM"))   return "Xen";
    return "unknown hypervisor";
}

/* ---- misc --------------------------------------------------------------- */

static int count_procs(void) {
    int dir = opendir("$/proc");
    if (dir < 0) return -1;
    int n = 0, is_dir = 0;
    unsigned int size = 0;
    char name[64];
    while (readdir(dir, name, sizeof(name), &is_dir, &size) > 0)
        if (!strncmp(name, "pid", 3)) n++;
    closedir(dir);
    return n;
}

static void current_user(char *out, size_t n) {
    char name[UCTL_NAME_MAX];
    int uid = geteuid();
    uctl_shm_t *shm = uctl_attach();
    if (shm && uctl_name_of_uid(shm, (uint64_t)uid, name, sizeof(name)) == 0) {
        snprintf(out, n, "%s", name);
        return;
    }
    const char *u = getenv("USER");
    if (u && u[0]) snprintf(out, n, "%s", u);
    else           snprintf(out, n, "%d", uid);
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* "1536 MiB" / "3.5 GiB" style size from MiB. */
static void fmt_mib(unsigned long long mib, char *out, size_t n) {
    if (mib >= 1024ULL) {
        unsigned long long tenths = (mib * 10ULL) / 1024ULL;
        snprintf(out, n, "%llu.%llu GiB", tenths / 10ULL, tenths % 10ULL);
    } else {
        snprintf(out, n, "%llu MiB", mib);
    }
}

static void fmt_uptime(unsigned long long secs, char *out, size_t n) {
    unsigned long long d = secs / 86400ULL;
    unsigned long long h = (secs % 86400ULL) / 3600ULL;
    unsigned long long m = (secs % 3600ULL) / 60ULL;
    unsigned long long s = secs % 60ULL;
    if (d)      snprintf(out, n, "%llu d, %llu h, %llu min", d, h, m);
    else if (h) snprintf(out, n, "%llu h, %llu min", h, m);
    else if (m) snprintf(out, n, "%llu min, %llu s", m, s);
    else        snprintf(out, n, "%llu s", s);
}

static void fmt_bar(char *out, size_t n, unsigned long long used,
                    unsigned long long total, int width) {
    if (n < (size_t)width + 3) { if (n) out[0] = 0; return; }
    int filled = total ? (int)((used * (unsigned long long)width) / total) : 0;
    if (filled > width) filled = width;
    size_t p = 0;
    out[p++] = '[';
    for (int i = 0; i < width; i++) out[p++] = (i < filled) ? '#' : '-';
    out[p++] = ']';
    out[p] = 0;
}

/* ---- output engine ------------------------------------------------------ */

#define KEY_W 9     /* key column width inside the right-hand block */

static const char *g_logo[16];
static int         g_logo_n;
static int         g_logo_w;
static int         g_row;        /* next logo row to print on the left */
static opts_t      g_o;

static void spaces(int n) { while (n-- > 0) putchar(' '); }

static void left_column(void) {
    if (g_o.logo != 1) return;
    if (g_row < g_logo_n) {
        if (g_o.color) puts_raw(ESC "[35m");
        puts_raw(g_logo[g_row]);
        if (g_o.color) puts_raw(RESET);
        spaces(g_logo_w - (int)strlen(g_logo[g_row]));
    } else {
        spaces(g_logo_w);
    }
    spaces(3);
    g_row++;
}

static void line_plain(const char *text) {
    left_column();
    if (text && text[0]) puts_raw(text);
    putchar('\n');
}

static void line_kv(const char *key, const char *val) {
    if (!has(val)) return;
    left_column();
    if (g_o.color) puts_raw(ESC "[1;36m");
    puts_raw(key);
    if (g_o.color) puts_raw(RESET);
    spaces(KEY_W - (int)strlen(key));
    puts_raw(val);
    putchar('\n');
}

static void line_header(const char *user, const char *host) {
    left_column();
    if (g_o.color) puts_raw(BOLD ESC "[35m");
    puts_raw(user);
    if (g_o.color) puts_raw(RESET "@" BOLD ESC "[35m"); else puts_raw("@");
    puts_raw(host);
    if (g_o.color) puts_raw(RESET);
    putchar('\n');

    /* underline, same length as user@host */
    left_column();
    int len = (int)strlen(user) + 1 + (int)strlen(host);
    for (int i = 0; i < len; i++) putchar('-');
    putchar('\n');
}

static void line_palette(void) {
    if (!g_o.color) return;
    line_plain("");
    left_column();
    for (int c = 40; c <= 47; c++) printf(ESC "[%dm  ", c);
    puts_raw(RESET "\n");
    left_column();
    for (int c = 100; c <= 107; c++) printf(ESC "[%dm  ", c);
    puts_raw(RESET "\n");
}

/* ---- main --------------------------------------------------------------- */

static void usage(void) {
    printf("Usage: zsfetch [options]\n");
    printf("  --no-logo    info only\n");
    printf("  --big-logo   full ModuOS banner above the info\n");
    printf("  --no-bar     hide the memory bar\n");
    printf("  --no-color   plain text, no ANSI colors\n");
    printf("  --no-sysinfo do not read $/dev/md64api/sysinfo\n");
    printf("  -h, --help   this help\n");
}

int md_main(long argc, char **argv) {
    g_o.color = 1;
    g_o.logo  = 1;
    g_o.bar   = 1;
    g_o.sysinfo = 1;

    for (long i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!a) continue;
        if      (!strcmp(a, "--no-logo"))  g_o.logo = 0;
        else if (!strcmp(a, "--big-logo")) g_o.logo = 2;
        else if (!strcmp(a, "--no-bar"))   g_o.bar = 0;
        else if (!strcmp(a, "--no-sysinfo")) g_o.sysinfo = 0;
        else if (!strcmp(a, "--no-color") || !strcmp(a, "--no-colour")) g_o.color = 0;
        else if (!strcmp(a, "--color"))    g_o.color = 1;       /* old flag, now default */
        else if (!strcmp(a, "--no-features")) { /* old flag: features are no longer shown */ }
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else { usage(); return 1; }
    }

    sysconf_t cfg;
    load_sysconf(&cfg);

    /* Optional: only for fields nothing else can provide. */
    md64api_sysinfo_data_u *info = NULL;
    if (g_o.sysinfo) {
        info = (md64api_sysinfo_data_u *)malloc(sizeof(*info));
        if (info) {
            memset(info, 0, sizeof(*info));
            int sfd = open("$/dev/md64api/sysinfo", 0, 0);
            if (sfd >= 0) { read(sfd, info, sizeof(*info)); close(sfd); }
            else          { free(info); info = NULL; }
        }
    }

    static const char *small[] = {
        "$$\\      $$\\ $$$$$$$\\  ",
        "$$$\\    $$$ |$$  __$$\\ ",
        "$$$$\\  $$$$ |$$ |  $$ |",
        "$$\\$$\\$$ $$ |$$ |  $$ |",
        "$$ \\$$$  $$ |$$ |  $$ |",
        "$$ |\\$  /$$ |$$ |  $$ |",
        "$$ | \\_/ $$ |$$$$$$$  |",
        "\\__|     \\__|\\_______/",
    };
    g_logo_n = (int)(sizeof(small) / sizeof(small[0]));
    for (int i = 0; i < g_logo_n; i++) g_logo[i] = small[i];
    g_logo_w = 0;
    for (int i = 0; i < g_logo_n; i++) {
        int w = (int)strlen(g_logo[i]);
        if (w > g_logo_w) g_logo_w = w;
    }

    if (g_o.logo == 2) {
        static const char *big[] = {
            "      $$\\      $$\\                 $$\\            $$$$$$\\   $$$$$$\\  ",
            "      $$$\\    $$$ |                $$ |          $$  __$$\\ $$  __$$\\ ",
            "      $$$$\\  $$$$ | $$$$$$\\   $$$$$$$ |$$\\   $$\\ $$ /  $$ |$$ /  \\__|",
            "      $$\\$$\\$$ $$ |$$  __$$\\ $$  __$$ |$$ |  $$ |$$ |  $$ |\\$$$$$$\\  ",
            "      $$ \\$$$  $$ |$$ /  $$ |$$ /  $$ |$$ |  $$ |$$ |  $$ | \\____$$\\ ",
            "      $$ |\\$  /$$ |$$ |  $$ |$$ |  $$ |$$ |  $$ |$$ |  $$ |$$\\   $$ |",
            "      $$ | \\_/ $$ |\\$$$$$$  |\\$$$$$$$ |\\$$$$$$  | $$$$$$  |\\$$$$$$  |",
            "      \\__|     \\__| \\______/  \\_______| \\______/  \\______/  \\______/ ",
        };
        for (int i = 0; i < (int)(sizeof(big) / sizeof(big[0])); i++) {
            if (g_o.color) puts_raw(ESC "[35m");
            puts_raw(big[i]);
            if (g_o.color) puts_raw(RESET);
            putchar('\n');
        }
        putchar('\n');
    }

    char b[192], t1[32], t2[32], t3[32], user[48];

    /* identity */
    current_user(user, sizeof(user));
    line_header(user, has(cfg.hostname) ? cfg.hostname
                      : (info && has(info->pcname)) ? info->pcname : "moduos");

    /* OS / kernel (registry) */
    snprintf(b, sizeof(b), "ModuOS %s%sAMD64", nz(cfg.osver), has(cfg.osver) ? " " : "");
    line_kv("OS", b);

    b[0] = 0;
    if (has(cfg.kver)) snprintf(b, sizeof(b), "mdsys-%s", cfg.kver);
    if (info && has(info->KernelVendor)) {
        size_t l = strlen(b);
        snprintf(b + l, sizeof(b) - l, "%s(%s)", l ? " " : "", info->KernelVendor);
    }
    line_kv("Kernel", b);

    fmt_uptime(time_ms() / 1000ULL, b, sizeof(b));
    line_kv("Uptime", b);

    {
        int np = count_procs();
        if (np >= 0) { snprintf(b, sizeof(b), "%d running", np); line_kv("Procs", b); }
    }

    if (has(cfg.shell)) line_kv("Shell", base_name(cfg.shell));
    line_kv("Theme", cfg.theme);
    line_kv("TZ", cfg.tz);
    line_kv("DNS", cfg.dns);
    if (info) line_kv("Console", info->kconsole);

    if (info && info->rtc_year) {
        snprintf(b, sizeof(b), "%04u-%02u-%02u %02u:%02u:%02u",
                 (unsigned)info->rtc_year, (unsigned)info->rtc_month, (unsigned)info->rtc_day,
                 (unsigned)info->rtc_hour, (unsigned)info->rtc_minute, (unsigned)info->rtc_second);
        line_kv("Date", b);
    }

    /* CPU (CPUID + md_cpu_count) */
    {
        char brand[64];
        cpu_brand(brand, sizeof(brand));
        unsigned n = md_cpu_count();
        snprintf(b, sizeof(b), "%s (%u CPU%s online)", brand, n, n == 1 ? "" : "s");
        line_kv("CPU", b);
    }

    if (info) {
        line_kv("GPU", info->gpu_name);
        line_kv("Driver", info->gpu_driver);
    }

    /* Memory: total from ram/lower+upper; "used" only if sysinfo is there. */
    {
        unsigned long long total = boot_ram_kb() / 1024ULL;          /* MiB */
        int have_used = 0;
        unsigned long long used = 0;

        if (info && info->sys_total_ram) {
            total = info->sys_total_ram;
            used = (info->sys_total_ram > info->sys_available_ram)
                   ? info->sys_total_ram - info->sys_available_ram : 0;
            have_used = 1;
        }
        if (total) {
            fmt_mib(total, t2, sizeof(t2));
            if (have_used) {
                fmt_mib(used, t1, sizeof(t1));
                unsigned pct = (unsigned)((used * 100ULL) / total);
                if (g_o.bar) {
                    char bar[24];
                    fmt_bar(bar, sizeof(bar), used, total, 10);
                    snprintf(b, sizeof(b), "%s / %s (%u%%) %s", t1, t2, pct, bar);
                } else {
                    snprintf(b, sizeof(b), "%s / %s (%u%%)", t1, t2, pct);
                }
            } else {
                snprintf(b, sizeof(b), "%s total", t2);
            }
            line_kv("Memory", b);

            unsigned long long boot_mib = boot_ram_kb() / 1024ULL;
            if (have_used && boot_mib && boot_mib != total) {
                fmt_mib(boot_mib, t3, sizeof(t3));
                snprintf(b, sizeof(b), "%s (boot map, ram/lower+upper)", t3);
                line_kv("Boot RAM", b);
            }
        }
    }

    if (info) line_kv("Disk", info->primary_disk_model);

    /* platform */
    if (info) {
        line_kv("Board", info->motherboard_model);
        if (has(info->bios_vendor)) {
            snprintf(b, sizeof(b), "%s%s%s", info->bios_vendor,
                     has(info->bios_version) ? " " : "", nz(info->bios_version));
            line_kv("BIOS", b);
        }
        if (info->tpm_version > 0)
            line_kv("TPM", info->tpm_version == 2 ? "2.0" : "1.2");
        if (info->secure_boot_enabled)
            line_kv("SecBoot", "enabled");
    }
    {
        const char *hv = hypervisor_name();
        if (hv) line_kv("VM", hv);
    }

    line_palette();

    /* let the small logo finish if the info block was shorter than it */
    while (g_o.logo == 1 && g_row < g_logo_n) line_plain("");

    if (info) free(info);
    return 0;
}