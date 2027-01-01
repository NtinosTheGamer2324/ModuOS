/*
 * setup.c -- ModuOS SETUP (classic GUI installer, mdw client built on guitk)
 *
 * Runs as a normal window under mdw: widgets come from lib_guitk, input and
 * cursor handling belong to mdw. Start mdw first (the installer ISO's
 * autostart does).
 *
 * When the Boot Configuration component is selected, setup runs
 * /Apps/grub-install.sqr after copying files to install GRUB on the target
 * disk (BIOS/MBR only).
 *
 * Wizard pages:
 *   1. Welcome
 *   2. Components    -- optional feature selection; Core System is required
 *   3. Destination   -- partition table editor (from mdparted_gui), mount /
 *                       unmount (from coreutils mount/umount), FS choice + label
 *   4. Summary       -- selected components, target summary, format checkbox
 *   5. Installing    -- [format ->] mount -> mkdirs -> copies, with progress
 *   6. Finish
 *
 * Launch arguments:
 *   --cannot-exit    Removes the title-bar minimize, maximize and close
 *                    buttons and disables the installer's own Quit/Close
 *                    actions.
 *
 * Engines are the same ones the console tools use:
 *   partitioning : vdrive_read_sector()/vdrive_write_sector() on the MBR
 *   formatting   : vfs_mkfs()  (same request the `mkfs` coreutil builds)
 *   mounting     : mount_drive() / unmount_slot() / list_mounts()
 *
 * Destructive disk actions (Wipe, Delete) need a typed "yes" in a modal popup
 * dialog. Formatting only happens from the Summary page with the Format box
 * ticked.
 *
 * The install runs synchronously inside the Install button callback. It keeps
 * the window painted through ui_pump(), which drops every input event except
 * resizes so nothing can be triggered while files are copying.
 *
 * Build note: dynamic app, same as mdwlogon (setup:fnt,windows,guitk in
 * DYNAMIC_APPS). The target needs windows.sqrl, fnt.sqrl and guitk.sqrl to
 * run it again after install.
 */
#include "libc/libc.h"
#include "libc/string.h"
#include "lib_guitk.h"
#include <stdint.h>

/* Target disk mount point */
static char g_disk_path[256] = "";

/* Directories to create on the target */
const char *mk_dirs[] = {
    "/appdata/",
    "/Apps/",
    "/Users/",
    "/ModuOS/",
    "/ModuOS/shared/",
    "/ModuOS/shared/assets/",
    "/ModuOS/shared/assets/fonts/",
    "/ModuOS/shared/assets/mouse/",
    "/ModuOS/shared/assets/wallpapers/",
    "/ModuOS/shared/boot/",
    "/ModuOS/shared/boot/bimg/",
    "/ModuOS/shared/certs/",
    "/ModuOS/shared/config/",
    "/ModuOS/shared/lib/",
    "/ModuOS/shared/pak/",
    "/ModuOS/shared/template/",
    "/ModuOS/shared/template/user/",
    "/ModuOS/shared/template/user/.config/",
    "/ModuOS/shared/template/user/Apps/",
    "/ModuOS/shared/template/user/Desktop/",
    "/ModuOS/shared/template/user/Documents/",
    "/ModuOS/shared/template/user/Downloads/",
    "/ModuOS/shared/template/user/Media/",

    "/ModuOS/System64/",
    "/ModuOS/System64/Apps/",
    "/ModuOS/System64/Auth/",
    "/ModuOS/System64/Auth/usr/",
    "/ModuOS/System64/Auth/usr/mdman/",
    "/ModuOS/System64/auto/",
    "/ModuOS/System64/boot/",
    "/ModuOS/System64/boot/grub/",
    "/ModuOS/System64/boot/krane/",
    "/ModuOS/System64/md/",
    "/ModuOS/System64/registry/",
    "/ModuOS/System64/ssh/",
};
int g_mkdirs = sizeof(mk_dirs) / sizeof(mk_dirs[0]);

/* Selectable installation components. Every cp_files entry belongs to one
 * bit; the Core System bit is always present and cannot be cleared from the
 * Components page. */
#define FEAT_CORE    (1u << 0)
#define FEAT_DESKTOP (1u << 1)
#define FEAT_NETWORK (1u << 2)
#define FEAT_DRIVERS (1u << 3)
#define FEAT_UTILS   (1u << 4)
#define FEAT_BOOT    (1u << 5)
#define FEAT_GAMES   (1u << 6)
#define FEAT_ALL     (FEAT_CORE | FEAT_DESKTOP | FEAT_GAMES | FEAT_NETWORK | \
                      FEAT_DRIVERS | FEAT_UTILS | FEAT_BOOT)

/* Files to copy from ISO root to target */
typedef struct {
    const char *src;
    const char *dst;
    unsigned    feat;
} cp_file_t;

const cp_file_t cp_files[] = {

    /* Desktop environment and applications */
    {"/Apps/", "/Apps/", FEAT_DESKTOP},

    /* Games (also listed explicitly so /Apps/ can skip them) */
    {"/Apps/bowling.sqr",      "/Apps/bowling.sqr",      FEAT_GAMES},
    {"/Apps/breakout.sqr",     "/Apps/breakout.sqr",     FEAT_GAMES},
    {"/Apps/dash3d.sqr",       "/Apps/dash3d.sqr",       FEAT_GAMES},
    {"/Apps/doomgeneric.sqr",  "/Apps/doomgeneric.sqr",  FEAT_GAMES},
    {"/Apps/fps3d.sqr",        "/Apps/fps3d.sqr",        FEAT_GAMES},
    {"/Apps/froggergfx.sqr",   "/Apps/froggergfx.sqr",   FEAT_GAMES},
    {"/Apps/golf3d.sqr",       "/Apps/golf3d.sqr",       FEAT_GAMES},
    {"/Apps/maze2d.sqr",       "/Apps/maze2d.sqr",       FEAT_GAMES},
    {"/Apps/mddino.sqr",       "/Apps/mddino.sqr",       FEAT_GAMES},
    {"/Apps/medemo.sqr",       "/Apps/medemo.sqr",       FEAT_GAMES},
    {"/Apps/minesgfx.sqr",     "/Apps/minesgfx.sqr",     FEAT_GAMES},
    {"/Apps/mygame.sqr",       "/Apps/mygame.sqr",       FEAT_GAMES},
    {"/Apps/neontank.sqr",     "/Apps/neontank.sqr",     FEAT_GAMES},
    {"/Apps/platformer.sqr",   "/Apps/platformer.sqr",   FEAT_GAMES},
    {"/Apps/pong.sqr",         "/Apps/pong.sqr",         FEAT_GAMES},
    {"/Apps/pool8.sqr",        "/Apps/pool8.sqr",        FEAT_GAMES},
    {"/Apps/racer3d.sqr",      "/Apps/racer3d.sqr",      FEAT_GAMES},
    {"/Apps/racergfx.sqr",     "/Apps/racergfx.sqr",     FEAT_GAMES},
    {"/Apps/raygfx.sqr",       "/Apps/raygfx.sqr",       FEAT_GAMES},
    {"/Apps/rays.sqr",         "/Apps/rays.sqr",         FEAT_GAMES},
    {"/Apps/shooter.sqr",      "/Apps/shooter.sqr",      FEAT_GAMES},
    {"/Apps/snakegfx.sqr",     "/Apps/snakegfx.sqr",     FEAT_GAMES},
    {"/Apps/spacewar.sqr",     "/Apps/spacewar.sqr",     FEAT_GAMES},
    {"/Apps/spacewar3d.sqr",   "/Apps/spacewar3d.sqr",   FEAT_GAMES},
    {"/Apps/teseraris.sqr",    "/Apps/teseraris.sqr",    FEAT_GAMES},

    {"/appdata/doom/",     "/appdata/doom/",     FEAT_GAMES},
    {"/appdata/mddino/",   "/appdata/mddino/",   FEAT_GAMES},
    {"/appdata/minesgfx/", "/appdata/minesgfx/", FEAT_GAMES},

    /* Shared assets */
    {"/ModuOS/shared/assets/bimg.ilib",
     "/ModuOS/shared/assets/bimg.ilib", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/icons.ilib",
     "/ModuOS/shared/assets/icons.ilib", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse.ilib",
     "/ModuOS/shared/assets/mouse.ilib", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/fonts/Terminus.fnt",
     "/ModuOS/shared/assets/fonts/Terminus.fnt", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/fonts/Unicode.fnt",
     "/ModuOS/shared/assets/fonts/Unicode.fnt", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/arrow.bmp",
     "/ModuOS/shared/assets/mouse/arrow.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/cross.bmp",
     "/ModuOS/shared/assets/mouse/cross.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/eraser.bmp",
     "/ModuOS/shared/assets/mouse/eraser.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/hand.bmp",
     "/ModuOS/shared/assets/mouse/hand.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/move.bmp",
     "/ModuOS/shared/assets/mouse/move.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/not-allowed.bmp",
     "/ModuOS/shared/assets/mouse/not-allowed.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/pencil.bmp",
     "/ModuOS/shared/assets/mouse/pencil.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/text.bmp",
     "/ModuOS/shared/assets/mouse/text.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/mouse/watch.bmp",
     "/ModuOS/shared/assets/mouse/watch.bmp", FEAT_DESKTOP},

    {"/ModuOS/shared/assets/wallpapers/MDWallpaper.bmp",
     "/ModuOS/shared/assets/wallpapers/MDWallpaper.bmp", FEAT_DESKTOP},

    /* Certificates */
    {"/ModuOS/shared/certs/cacert.pem",
     "/ModuOS/shared/certs/cacert.pem", FEAT_NETWORK},

    /* Registry */
    {"/ModuOS/System64/registry/reg.mreg",
     "/ModuOS/System64/registry/reg.mreg", FEAT_CORE},

    /* Shared libraries */
    {"/ModuOS/shared/lib/cfg.sqrl",
     "/ModuOS/shared/lib/cfg.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/guitk.sqrl",
     "/ModuOS/shared/lib/guitk.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/qrcode.sqrl",
     "/ModuOS/shared/lib/qrcode.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/crypto.sqrl",
     "/ModuOS/shared/lib/crypto.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/fnt.sqrl",
     "/ModuOS/shared/lib/fnt.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/ld-moduos.sqrl",
     "/ModuOS/shared/lib/ld-moduos.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/libc.sqrl",
     "/ModuOS/shared/lib/libc.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/mdwebkit.sqrl",
     "/ModuOS/shared/lib/mdwebkit.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/tls.sqrl",
     "/ModuOS/shared/lib/tls.sqrl", FEAT_CORE},

    {"/ModuOS/shared/lib/windows.sqrl",
     "/ModuOS/shared/lib/windows.sqrl", FEAT_CORE},

    /* System packages */
    {"/ModuOS/shared/pak/coreutils.pak",
     "/ModuOS/shared/pak/coreutils.pak", FEAT_UTILS},

    {"/ModuOS/shared/pak/minhwdrivers.pak",
     "/ModuOS/shared/pak/minhwdrivers.pak", FEAT_DRIVERS},

    /* System executables and configuration */
    {"/ModuOS/System64/automan.sqr",
     "/ModuOS/System64/automan.sqr", FEAT_CORE},

    {"/ModuOS/System64/initmod.tpk",
     "/ModuOS/System64/initmod.tpk", FEAT_CORE},

    {"/ModuOS/System64/mdsys.sqr",
     "/ModuOS/System64/mdsys.sqr", FEAT_CORE},

    {"/ModuOS/System64/pcname.txt",
     "/ModuOS/System64/pcname.txt", FEAT_CORE},

    /* Root account */
    {"/ModuOS/System64/Auth/usr/mdman/user.scf",
     "/ModuOS/System64/Auth/usr/mdman/user.scf", FEAT_CORE},

    /* Autostart */
    {"/ModuOS/System64/auto/automan.txt",
     "/ModuOS/System64/auto/automan.txt", FEAT_CORE},

    {"/ModuOS/System64/auto/autostart",
     "/ModuOS/System64/auto/autostart", FEAT_CORE},

    /* Boot loader and configurations */
    {"/Apps/grub-install.sqr",
     "/Apps/grub-install.sqr", FEAT_BOOT},

    {"/appdata/grub-install/",
     "/appdata/grub-install/", FEAT_BOOT},

    {"/ModuOS/System64/boot/grub/grub.cfg",
     "/ModuOS/System64/boot/grub/grub.cfg", FEAT_BOOT},

    {"/ModuOS/System64/boot/krane/krane.cfg",
     "/ModuOS/System64/boot/krane/krane.cfg", FEAT_BOOT},

    /* Kernel modules */
    {"/ModuOS/System64/md/",
     "/ModuOS/System64/md/", FEAT_DRIVERS},

    /* Network daemon */
    {"/ModuOS/System64/Apps/netd.sqr",
     "/ModuOS/System64/Apps/netd.sqr", FEAT_NETWORK},
};

/* Keep this after cp_files: its size is now known. */
int g_cpfiles = sizeof(cp_files) / sizeof(cp_files[0]);

typedef struct {
    unsigned    bit;
    const char *name;
    const char *short_name;
    const char *desc;
    int         required;
} feature_t;

static const feature_t g_features[] = {
    {FEAT_CORE, "Core System", "Core",
     "Required system libraries, startup files, registry and root account.", 1},
    {FEAT_DESKTOP, "Desktop and Applications", "Desktop",
     "Desktop environment, bundled applications, fonts, icons and wallpaper.", 0},
    {FEAT_GAMES, "Games", "Games",
     "Bundled games and their data files.", 0},
    {FEAT_NETWORK, "Networking", "Networking",
     "Network service and trusted root certificate store.", 0},
    {FEAT_DRIVERS, "Hardware Drivers", "Drivers",
     "Minimal driver package and loadable kernel modules.", 0},
    {FEAT_UTILS, "Command-line Utilities", "Utilities",
     "Core shell utilities used from the terminal.", 0},
    {FEAT_BOOT, "Boot Configuration", "Boot config",
     "GRUB boot loader installation and boot menu configuration files.", 0},
};
#define FEATURE_COUNT ((int)(sizeof(g_features) / sizeof(g_features[0])))

#define TOTAL_STEPS (g_total_steps)

#define GRUB_INSTALL_APP "/Apps/grub-install.sqr"
#define GRUB_INSTALL_DIR "/appdata/grub-install"

#define MAX_PARTS     4
#define MAX_DRIVES    16
#define SECTOR_SIZE   512
#define MB_SECTORS    2048u            /* 1 MiB in 512-byte sectors */

#define WIN_W   660
#define WIN_H   540

/* ModuOS standard theme colours (0xAARRGGBB). 0 = theme text colour. */
#define C_BG                WIN_RGB(30, 32, 44)
#define C_PANEL             WIN_RGB(38, 41, 56)
#define C_DEEP              WIN_RGB(20, 22, 32)
#define C_BORDER            WIN_RGB(70, 74, 96)
#define C_SELECT            WIN_RGB(60, 110, 230)
#define C_TEXT_DEFAULT      0u
#define C_TEXT_DIM          WIN_RGB(140, 148, 166)
#define C_ACCENT            WIN_RGB(111, 178, 255)
#define C_OK                WIN_RGB(95, 211, 127)
#define C_WARN              WIN_RGB(232, 196, 104)
#define C_ERR               WIN_RGB(224, 72, 63)

/* ModuOS squirrel logo colours (matches mdtaskbar). */
#define C_SQ_TAIL           WIN_RGB(196, 104, 48)
#define C_SQ_SHINE          WIN_RGB(240, 164, 86)
#define C_SQ_FUR            WIN_RGB(224, 132, 60)
#define C_SQ_CHEST          WIN_RGB(250, 222, 180)
#define C_SQ_EYE            WIN_RGB(20, 23, 29)
#define C_SQ_NUT            WIN_RGB(226, 180, 76)
#define C_SQ_CAP            WIN_RGB(140, 92, 52)

/* ---- Model ------------------------------------------------------- */

typedef struct {
    int      present;
    int      index;            /* 1..4 */
    uint64_t lba_start;
    uint64_t sectors;
    uint64_t size_mb;
    uint8_t  type_byte;
    char     fs[16];
    char     fstype[16];
    int      mounted;
    int      slot;
} part_t;

typedef struct {
    char     dev_path[128];
    char     model[48];
    char     type[24];
    char     serial[24];
    uint64_t capacity_mb;
    int      read_only;
    part_t   parts[MAX_PARTS];
} drive_t;

/* ---- KV parser (same approach as lsblk / mdparted) --------------- */

static char g_kv[4096];
static int  g_kv_len;

static void kv_load(int fd) {
    g_kv_len = 0;
    char tmp[256];
    ssize_t n;
    while ((n = read(fd, tmp, sizeof(tmp))) > 0) {
        if (g_kv_len + (int)n < (int)sizeof(g_kv) - 1) {
            memcpy(g_kv + g_kv_len, tmp, n);
            g_kv_len += (int)n;
        }
    }
    g_kv[g_kv_len] = '\0';
}

static int kv_get(const char *key, char *out, int out_sz) {
    const char *p = g_kv;
    int klen = strlen(key);
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, key, klen) == 0) {
            const char *q = p + klen;
            while (*q == ' ' || *q == ':' || *q == '\t') q++;
            int i = 0;
            while (*q && *q != '\n' && i < out_sz - 1) out[i++] = *q++;
            out[i] = '\0';
            return 1;
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    out[0] = '\0';
    return 0;
}

static uint64_t kv_get_u64(const char *key) {
    char tmp[32];
    kv_get(key, tmp, sizeof(tmp));
    uint64_t v = 0;
    for (int i = 0; tmp[i] >= '0' && tmp[i] <= '9'; i++) v = v * 10 + (uint64_t)(tmp[i] - '0');
    return v;
}

static int kv_get_int(const char *key) { return (int)kv_get_u64(key); }

static void kvkey(char *out, int sz, const char *pfx, int n, const char *sfx) {
    int i = 0;
    while (*pfx && i < sz - 1) out[i++] = *pfx++;
    if (i < sz - 1) out[i++] = (char)('0' + n);
    while (*sfx && i < sz - 1) out[i++] = *sfx++;
    out[i] = '\0';
}

/* ---- Tiny string helpers ----------------------------------------- */

static int sl(const char *s) { int n = 0; while (s[n]) n++; return n; }

static void scat(char *dst, int cap, const char *s) {
    int n = sl(dst);
    while (*s && n < cap - 1) dst[n++] = *s++;
    dst[n] = '\0';
}

static void scat_u(char *dst, int cap, uint64_t v) {
    char t[24];
    int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0 && n < (int)sizeof(t)) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    int d = sl(dst);
    for (int i = n - 1; i >= 0 && d < cap - 1; i--) dst[d++] = t[i];
    dst[d] = '\0';
}

static void sset(char *dst, int cap, const char *s) { dst[0] = '\0'; scat(dst, cap, s); }

static int str_eq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

static int starts_with(const char *s, const char *pfx) {
    while (*pfx) { if (*s != *pfx) return 0; s++; pfx++; }
    return 1;
}

static int parse_u(const char *s, uint64_t *out) {
    int any = 0;
    uint64_t v = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (uint64_t)(*s++ - '0'); any = 1; }
    *out = v;
    return any;
}

static void fmt_mb(uint64_t mb, char *out, int cap) {
    out[0] = '\0';
    if (mb == 0) { scat(out, cap, "<1M"); return; }
    if (mb < 1024) { scat_u(out, cap, mb); scat(out, cap, "M"); }
    else           { scat_u(out, cap, mb / 1024); scat(out, cap, "G"); }
}

static uint8_t vid_from_path(const char *path) {
    const char *p = path;
    while (*p) {
        if (strncmp(p, "vDrive", 6) == 0) {
            uint64_t v; parse_u(p + 6, &v);
            return (uint8_t)v;
        }
        p++;
    }
    return 0;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- UI state ---------------------------------------------------- */

typedef enum {
    PG_WELCOME = 0,
    PG_FEATURES,
    PG_DISK,
    PG_CONFIRM,
    PG_INSTALL,
    PG_DONE
} page_t;
typedef enum { FS_FAT32 = 0, FS_EXT2 = 1 } fs_choice_t;

#define LOG_LINES 5

static struct {
    page_t    page;
    drive_t   drives[MAX_DRIVES];
    int       ndrives, cur, sel_part;

    unsigned  features;
    fs_choice_t fs;
    int       do_format;
    char      f_size[16];
    char      f_label[16];

    /* install target (captured on Summary) */
    int       t_vid;
    int       t_part;          /* 0-based */

    char      log[LOG_LINES][96];
    uint32_t  log_col[LOG_LINES];
    int       log_count;

    /* progress page */
    char      phase[24];
    char      item[96];
    int       step, errors, dirs_done, copies_done, cp_total, total;
    int       failed_now;
    int       install_ok;
} ui;

static int g_total_steps = 1;
static int g_cannot_exit = 0;

static int feature_selected(unsigned bit) { return (ui.features & bit) != 0; }

static int selected_cp_count(void) {
    int n = 0;
    for (int i = 0; i < g_cpfiles; i++)
        if (feature_selected(cp_files[i].feat)) n++;
    return n;
}

static int feature_cp_count(unsigned bit) {
    int n = 0;
    for (int i = 0; i < g_cpfiles; i++)
        if (cp_files[i].feat == bit) n++;
    return n;
}

static drive_t *curd(void) { return &ui.drives[ui.cur]; }

static void log_refresh(void);

static void log_line(const char *text, uint32_t col) {
    if (ui.log_count == LOG_LINES) {
        for (int i = 1; i < LOG_LINES; i++) {
            sset(ui.log[i-1], sizeof(ui.log[0]), ui.log[i]);
            ui.log_col[i-1] = ui.log_col[i];
        }
        ui.log_count--;
    }
    sset(ui.log[ui.log_count], sizeof(ui.log[0]), text);
    ui.log_col[ui.log_count] = col;
    ui.log_count++;
    log_refresh();
}

/* ---- Drive / partition loading ----------------------------------- */

static void drive_load(drive_t *d) {
    for (int i = 0; i < MAX_PARTS; i++) d->parts[i].present = 0;

    int fd = open(d->dev_path, O_RDONLY, 0);
    if (fd < 0) return;
    kv_load(fd);
    close(fd);

    kv_get("model",  d->model,  sizeof(d->model));
    kv_get("type",   d->type,   sizeof(d->type));
    kv_get("serial", d->serial, sizeof(d->serial));
    d->capacity_mb = kv_get_u64("capacity_mb");
    d->read_only   = kv_get_int("read_only");

    /* Exact sector counts / type byte come from the MBR itself (that is
     * also what the mkfs coreutil reads), the KV blob only has MB. */
    uint8_t mbr[SECTOR_SIZE];
    int mbr_ok = (vdrive_read_sector(vid_from_path(d->dev_path), 0, mbr) == 0 &&
                  mbr[510] == 0x55 && mbr[511] == 0xAA);

    for (int p = 1; p <= MAX_PARTS; p++) {
        char key[40];
        kvkey(key, sizeof(key), "part", p, "_present");
        if (!kv_get_int(key)) { d->parts[p-1].present = 0; continue; }

        part_t *pt = &d->parts[p-1];
        pt->present = 1;
        pt->index   = p;
        kvkey(key, sizeof(key), "part", p, "_lba");     pt->lba_start = kv_get_u64(key);
        kvkey(key, sizeof(key), "part", p, "_mb");      pt->size_mb   = kv_get_u64(key);
        kvkey(key, sizeof(key), "part", p, "_fs");      kv_get(key, pt->fs,     sizeof(pt->fs));
        kvkey(key, sizeof(key), "part", p, "_fstype");  kv_get(key, pt->fstype, sizeof(pt->fstype));
        kvkey(key, sizeof(key), "part", p, "_mounted"); pt->mounted   = kv_get_int(key);
        kvkey(key, sizeof(key), "part", p, "_slot");    pt->slot      = kv_get_int(key);

        pt->sectors   = pt->size_mb * MB_SECTORS;
        pt->type_byte = 0;
        if (mbr_ok) {
            const uint8_t *e = mbr + 446 + (p - 1) * 16;
            uint32_t s = rd32(e + 12);
            if (s) pt->sectors = s;
            pt->type_byte = e[4];
        }
    }
}

static int enumerate_drives(void) {
    int count = 0;
    int dir = opendir("$/dev/");
    if (dir < 0) return 0;

    char entry[96];
    int is_dir_flag;
    uint32_t entry_size;

    while (readdir(dir, entry, sizeof(entry), &is_dir_flag, &entry_size) > 0) {
        if (is_dir_flag) continue;
        if (strncmp(entry, "vDrive", 6) != 0) continue;
        if (count >= MAX_DRIVES) break;

        char candidate[128];
        sset(candidate, sizeof(candidate), "$/dev/");
        scat(candidate, sizeof(candidate), entry);

        int seen = 0;   /* kernel may list each vDrive twice */
        for (int i = 0; i < count; i++)
            if (str_eq(ui.drives[i].dev_path, candidate)) { seen = 1; break; }
        if (seen) continue;

        sset(ui.drives[count].dev_path, sizeof(ui.drives[0].dev_path), candidate);
        drive_load(&ui.drives[count]);
        count++;
    }
    closedir(dir);
    return count;
}

/* ---- Free-space search (MBR, primary only, 1 MiB aligned) -------- */

/* Finds the largest free gap. Returns sectors, writes start LBA to *start. */
static uint64_t largest_gap(drive_t *d, uint64_t *start) {
    uint64_t cap = d->capacity_mb * (uint64_t)MB_SECTORS;
    uint64_t lba[MAX_PARTS], end[MAX_PARTS];
    int n = 0;
    for (int i = 0; i < MAX_PARTS; i++) {
        if (!d->parts[i].present) continue;
        lba[n] = d->parts[i].lba_start;
        end[n] = d->parts[i].lba_start + d->parts[i].sectors;
        n++;
    }
    for (int i = 1; i < n; i++) {           /* insertion sort by start */
        uint64_t a = lba[i], b = end[i];
        int j = i - 1;
        while (j >= 0 && lba[j] > a) { lba[j+1] = lba[j]; end[j+1] = end[j]; j--; }
        lba[j+1] = a; end[j+1] = b;
    }

    uint64_t cursor = MB_SECTORS, best = 0, best_start = 0;
    for (int i = 0; i <= n; i++) {
        uint64_t limit = (i < n) ? lba[i] : cap;
        if (limit > cursor && limit - cursor > best) { best = limit - cursor; best_start = cursor; }
        if (i < n && end[i] > cursor) {
            cursor = (end[i] + MB_SECTORS - 1) / MB_SECTORS * MB_SECTORS;
        }
    }
    *start = best_start;
    return best;
}

/* ---- Partition ops (same on-disk behaviour as mdparted) ---------- */

static int guard_writable(void) {
    if (curd()->read_only) { log_line("Drive is read-only.", C_ERR); return 0; }
    return 1;
}

static void do_wipe(void) {
    if (!guard_writable()) return;
    for (int i = 0; i < MAX_PARTS; i++)
        if (curd()->parts[i].present && curd()->parts[i].mounted) {
            log_line("A partition is mounted - unmount it first.", C_ERR);
            return;
        }

    uint8_t vid = vid_from_path(curd()->dev_path);
    uint8_t mbr[SECTOR_SIZE];
    if (vdrive_read_sector(vid, 0, mbr) < 0) { log_line("Failed to read MBR.", C_ERR); return; }

    memset(mbr + 446, 0, 64);        /* keep bootstrap code, clear entries */
    mbr[510] = 0x55; mbr[511] = 0xAA;

    if (vdrive_write_sector(vid, 0, mbr) < 0) { log_line("Failed to write MBR.", C_ERR); return; }
    log_line("Partition table cleared.", C_OK);
    drive_load(curd());
    ui.sel_part = -1;
}

static void do_mkpart(uint64_t start_lba, uint64_t sectors, uint8_t type_byte) {
    if (!guard_writable()) return;
    if (sectors == 0) { log_line("Size must be > 0.", C_ERR); return; }

    int slot = -1;
    for (int i = 0; i < MAX_PARTS; i++) if (!curd()->parts[i].present) { slot = i; break; }
    if (slot < 0) { log_line("MBR already has 4 primary partitions.", C_ERR); return; }

    uint8_t vid = vid_from_path(curd()->dev_path);
    uint8_t mbr[SECTOR_SIZE];
    if (vdrive_read_sector(vid, 0, mbr) < 0) { log_line("Failed to read MBR.", C_ERR); return; }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        memset(mbr + 446, 0, 64);
        mbr[510] = 0x55; mbr[511] = 0xAA;
    }

    uint32_t s = (uint32_t)start_lba, c = (uint32_t)sectors;
    uint8_t *e = mbr + 446 + slot * 16;
    e[0] = 0x00;
    e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;
    e[4] = type_byte;
    e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
    e[8]  = (uint8_t)s;        e[9]  = (uint8_t)(s >> 8);
    e[10] = (uint8_t)(s >> 16); e[11] = (uint8_t)(s >> 24);
    e[12] = (uint8_t)c;        e[13] = (uint8_t)(c >> 8);
    e[14] = (uint8_t)(c >> 16); e[15] = (uint8_t)(c >> 24);

    if (vdrive_write_sector(vid, 0, mbr) < 0) { log_line("Failed to write MBR.", C_ERR); return; }

    char m[96];
    sset(m, sizeof(m), "Created partition ");
    scat_u(m, sizeof(m), (uint64_t)(slot + 1));
    scat(m, sizeof(m), " (");
    scat_u(m, sizeof(m), sectors / MB_SECTORS);
    scat(m, sizeof(m), "M). It will be formatted at install time.");
    log_line(m, C_OK);

    drive_load(curd());
    ui.sel_part = slot;
}

static uint8_t fs_type_byte(void) { return ui.fs == FS_EXT2 ? 0x83 : 0x0B; }

static void act_new(int whole) {
    uint64_t start, gap = largest_gap(curd(), &start);
    if (gap < MB_SECTORS) { log_line("No free space (>= 1M) on this drive.", C_ERR); return; }

    uint64_t sectors;
    if (whole) {
        sectors = gap;
    } else {
        uint64_t mb;
        if (!parse_u(ui.f_size, &mb) || mb == 0) { log_line("Enter a size in MB first.", C_WARN); return; }
        sectors = mb * MB_SECTORS;
        if (sectors > gap) {
            char m[96];
            sset(m, sizeof(m), "Only ");
            scat_u(m, sizeof(m), gap / MB_SECTORS);
            scat(m, sizeof(m), "M free in the largest gap.");
            log_line(m, C_ERR);
            return;
        }
    }
    do_mkpart(start, sectors, fs_type_byte());
}

static void do_delete(int p0) {
    if (!guard_writable()) return;
    if (p0 < 0 || p0 >= MAX_PARTS) return;
    part_t *pt = &curd()->parts[p0];
    if (!pt->present) { log_line("No such partition.", C_ERR); return; }
    if (pt->mounted)  { log_line("Partition is mounted - unmount first.", C_ERR); return; }

    uint8_t vid = vid_from_path(curd()->dev_path);
    uint8_t mbr[SECTOR_SIZE];
    if (vdrive_read_sector(vid, 0, mbr) < 0) { log_line("Failed to read MBR.", C_ERR); return; }
    memset(mbr + 446 + p0 * 16, 0, 16);
    if (vdrive_write_sector(vid, 0, mbr) < 0) { log_line("Failed to write MBR.", C_ERR); return; }

    log_line("Partition removed.", C_OK);
    drive_load(curd());
    ui.sel_part = -1;
}

/* ---- Mount ops (coreutils mount/umount semantics) ---------------- */

static void do_mount(int p0) {
    part_t *pt = &curd()->parts[p0];
    if (!pt->present) { log_line("No such partition.", C_ERR); return; }
    if (pt->mounted)  { log_line("Already mounted.", C_WARN); return; }

    int r = mount_drive((int)vid_from_path(curd()->dev_path), (uint32_t)pt->lba_start, 0); /* 0 = autodetect */
    if (r < 0) { log_line("Mount failed (is it formatted?).", C_ERR); return; }

    char m[96];
    sset(m, sizeof(m), "Mounted at slot ");
    scat_u(m, sizeof(m), (uint64_t)r);
    scat(m, sizeof(m), ".");
    log_line(m, C_OK);
    drive_load(curd());
}

static void do_unmount(int p0) {
    part_t *pt = &curd()->parts[p0];
    if (!pt->present) { log_line("No such partition.", C_ERR); return; }
    if (!pt->mounted) { log_line("Not mounted.", C_WARN); return; }

    if (unmount_slot(pt->slot) < 0) { log_line("Unmount failed.", C_ERR); return; }
    log_line("Unmounted.", C_OK);
    drive_load(curd());
}

/* Work out the $/mnt/<name> directory a freshly mounted slot lives at. */
static int dir_exists(const char *path) {
    int fd = opendir(path);
    if (fd < 0) return 0;
    closedir(fd);
    return 1;
}

static int find_mount_path(int vid, int part1, int slot, char *out, int cap) {
    char cand[160];

    /* 1. the label list_mounts() reports is the mount name */
    fs_mount_info_t mi[MAX_MOUNTS];
    int n = list_mounts(mi, MAX_MOUNTS);
    for (int i = 0; i < n; i++) {
        if (mi[i].slot != slot || !mi[i].label[0]) continue;
        sset(cand, sizeof(cand), "$/mnt/");
        scat(cand, sizeof(cand), mi[i].label);
        if (dir_exists(cand)) { sset(out, cap, cand); return 1; }
    }

    /* 2. $/mnt/vDriveN-pX */
    char want[40];
    sset(want, sizeof(want), "vDrive");
    scat_u(want, sizeof(want), (uint64_t)vid);
    scat(want, sizeof(want), "-p");
    scat_u(want, sizeof(want), (uint64_t)part1);

    int dir = opendir("$/mnt");
    if (dir >= 0) {
        char name[128]; int isd; uint32_t sz;
        while (readdir(dir, name, sizeof(name), &isd, &sz) > 0) {
            if (starts_with(name, want)) {
                sset(out, cap, "$/mnt/");
                scat(out, cap, name);
                closedir(dir);
                return 1;
            }
        }
        closedir(dir);
    }

    sset(cand, sizeof(cand), "$/mnt/");
    scat(cand, sizeof(cand), want);
    if (dir_exists(cand)) { sset(out, cap, cand); return 1; }
    return 0;
}

/* ====================================================================
 *  Install engine (same mkdirs/copy logic as the console setup)
 * ==================================================================== */

static void ui_pump(void);

static void set_item(const char *phase, const char *item, int failed) {
    sset(ui.phase, sizeof(ui.phase), phase);
    sset(ui.item,  sizeof(ui.item),  item);
    ui.failed_now = failed;
    ui_pump();
}

static void err_log(const char *what, const char *path) {
    char m[96];
    sset(m, sizeof(m), what);
    scat(m, sizeof(m), path);
    log_line(m, C_ERR);
}

static void mkdirs(void) {
    char path[512];

    for (int i = 0; i < g_mkdirs; i++) {
        sset(path, sizeof(path), g_disk_path);
        scat(path, sizeof(path), mk_dirs[i]);

        int rc = mkdir(path);

        ui.step++;
        ui.dirs_done++;
        if (rc != 0) { ui.errors++; err_log("mkdir failed: ", mk_dirs[i]); }

        set_item("Directories", mk_dirs[i], rc != 0);
    }
}

/* Children with their own cp_files entry are copied by that entry instead. */
static int cp_has_explicit_entry(const char *src) {
    for (int i = 0; i < g_cpfiles; i++)
        if (str_eq(cp_files[i].src, src)) return 1;
    return 0;
}

int copy(const char *src, const char *dst) {
    int dir_fd = opendir(src);
    if (dir_fd >= 0) {
        mkdir(dst);

        char name_buf[256];
        int is_dir;
        uint32_t size;
        char sub_src[512];
        char sub_dst[512];
        int result = 0;

        while (1) {
            int rc = readdir(dir_fd, name_buf, sizeof(name_buf), &is_dir, &size);
            if (rc == 0) break;
            if (rc < 0) { result = 4; break; }

            if (name_buf[0] == '.' && (name_buf[1] == '\0' || (name_buf[1] == '.' && name_buf[2] == '\0'))) {
                continue;
            }

            strcpy(sub_src, src);
            if (sub_src[strlen(sub_src) - 1] != '/') strcat(sub_src, "/");
            strcat(sub_src, name_buf);

            if (cp_has_explicit_entry(sub_src))
                continue;

            strcpy(sub_dst, dst);
            if (sub_dst[strlen(sub_dst) - 1] != '/') strcat(sub_dst, "/");
            strcat(sub_dst, name_buf);

            int err = copy(sub_src, sub_dst);
            if (err != 0) {
                result = err;
                err_log("copy failed: ", sub_src);
            }
        }
        closedir(dir_fd);
        return result;
    }

    /* Plain file: show it, keep the window alive while we copy. */
    set_item("Copying", src, 0);

    int in = open(src, O_RDONLY, 0);
    if (in < 0) return 2;

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { close(in); return 3; }

    size_t buf_sz = 256 * 1024;
    char *buf = (char*)malloc(buf_sz);
    if (!buf) { buf_sz = 64 * 1024; buf = (char*)malloc(buf_sz); }
    if (!buf) { buf_sz = 16 * 1024; buf = (char*)malloc(buf_sz); }
    if (!buf) { close(in); close(out); return 6; }

    for (;;) {
        ssize_t rd = read(in, buf, buf_sz);
        if (rd == 0) break;
        if (rd < 0) { free(buf); close(in); close(out); return 4; }

        size_t off = 0;
        while (off < (size_t)rd) {
            ssize_t wr = write(out, buf + off, (size_t)rd - off);
            if (wr <= 0) { free(buf); close(in); close(out); return 5; }
            off += (size_t)wr;
        }
        ui_pump();   /* repaint between chunks of big files */
    }

    free(buf);
    close(in);
    if (close(out) != 0) return 5;
    return 0;
}

static int file_exists(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

/* Installer media boots into setup via autostart; the installed system gets
 * the normal startup script from autostart_instalee when it is present. */
static const char *install_autostart_src(const char *src) {
    if (str_eq(src, "/ModuOS/System64/auto/autostart") &&
        file_exists("/ModuOS/System64/auto/autostart_instalee"))
        return "/ModuOS/System64/auto/autostart_instalee";
    return src;
}

static void copies(void) {
    char path[512];

    for (int i = 0; i < g_cpfiles; i++) {
        if (!feature_selected(cp_files[i].feat)) continue;

        sset(path, sizeof(path), g_disk_path);
        scat(path, sizeof(path), cp_files[i].dst);

        int rc = copy(install_autostart_src(cp_files[i].src), path);

        ui.step++;
        ui.copies_done++;
        if (rc != 0) { ui.errors++; err_log("failed: ", cp_files[i].dst); }

        set_item("Copying", cp_files[i].dst, rc != 0);
    }
}

static int install_fail(const char *msg) {
    ui.errors++;
    log_line(msg, C_ERR);
    set_item("Failed", msg, 1);
    return 0;
}

static int install_has_bootloader(void) {
    return feature_selected(FEAT_BOOT) != 0;
}

static int install_total_steps(void) {
    return (ui.do_format ? 1 : 0) + 1 + g_mkdirs + selected_cp_count() +
           (install_has_bootloader() ? 1 : 0);
}

/* Runs grub-install as a child so the target disk gets its boot code and the
 * installer keeps ownership of its own stdout. Output is relayed to the
 * installer log; the raw wait status is returned for the caller to judge. */
static int run_grub_install(int vid, int part1, int *out_status) {
    char dev[32], part[16];
    int fds[2];

    sset(dev, sizeof(dev), "vDrive");
    scat_u(dev, sizeof(dev), (uint64_t)vid);
    part[0] = '\0';
    scat_u(part, sizeof(part), (uint64_t)part1);

    if (!file_exists(GRUB_INSTALL_APP)) {
        log_line("grub-install not found on the boot volume.", C_ERR);
        return -1;
    }
    if (pipe(fds) != 0) {
        log_line("Could not create pipe for grub-install.", C_ERR);
        return -1;
    }

    int pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        log_line("fork() failed while starting grub-install.", C_ERR);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        if (fds[1] != STDOUT_FILENO && fds[1] != STDERR_FILENO)
            close(fds[1]);

        char *argv[9];
        argv[0] = (char *)GRUB_INSTALL_APP;
        argv[1] = dev;
        argv[2] = (char *)"--part";
        argv[3] = part;
        argv[4] = (char *)"--dir";
        argv[5] = (char *)GRUB_INSTALL_DIR;
        argv[6] = (char *)"--yes";
        argv[7] = NULL;
        execve(GRUB_INSTALL_APP, argv, NULL);
        static const char err_msg[] = "grub-install: exec failed\n";
        write(STDERR_FILENO, err_msg, sizeof(err_msg) - 1);
        _exit(127);
    }
    close(fds[1]);

    char line[96];
    int line_len = 0;
    char buf[128];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c == '\n') {
                line[line_len] = '\0';
                if (line_len > 0) log_line(line, C_TEXT_DIM);
                line_len = 0;
            } else if (line_len < (int)sizeof(line) - 1) {
                line[line_len++] = c;
            }
        }
        ui_pump();
    }
    if (line_len > 0) {
        line[line_len] = '\0';
        log_line(line, C_TEXT_DIM);
    }
    close(fds[0]);

    int status = -1;
    pid_t wr;
    do {
        wr = waitpid(pid, &status, 0);
    } while (wr < 0 && errno == EINTR);
    if (wr < 0) return -1;
    *out_status = status;
    return 0;
}

/* Whole install: [unmount -> mkfs] -> mount -> mkdirs -> copies -> GRUB. */
static int run_install(void) {
    drive_t *d = curd();
    part_t  *pt = &d->parts[ui.t_part];
    int vid = ui.t_vid;

    ui.step = ui.errors = ui.dirs_done = ui.copies_done = 0;
    ui.cp_total = selected_cp_count();
    g_total_steps = install_total_steps();
    ui.total = g_total_steps;
    ui.log_count = 0;

    /* -- format -- */
    if (ui.do_format) {
        set_item("Formatting", ui.fs == FS_EXT2 ? "ext2" : "FAT32", 0);

        if (pt->mounted) {
            if (unmount_slot(pt->slot) < 0) return install_fail("Could not unmount target before format.");
            pt->mounted = 0;
        }

        vfs_mkfs_req_t req;
        memset(&req, 0, sizeof(req));
        strncpy(req.fs_name, ui.fs == FS_EXT2 ? "ext2" : "fat32", sizeof(req.fs_name) - 1);
        strncpy(req.label, ui.f_label[0] ? ui.f_label : "MODUOS", sizeof(req.label) - 1);
        req.vdrive_id = (int32_t)vid;
        req.start_lba = (uint32_t)pt->lba_start;
        req.sectors   = (uint32_t)pt->sectors;
        req.flags     = 0;
        req.fat32_sectors_per_cluster = 0;   /* kernel picks */

        int rc = vfs_mkfs(&req);
        if (rc == -10 && ui.fs == FS_FAT32) {
            /* >32GiB FAT32: same as `mkfs ... --force` */
            req.flags = VFS_MKFS_FLAG_FORCE;
            rc = vfs_mkfs(&req);
        }
        if (rc != 0) return install_fail("mkfs failed.");

        ui.step++;
        log_line("Formatted.", C_OK);
    }

    /* -- mount -- */
    set_item("Mounting", "target partition", 0);
    drive_load(d);
    pt = &d->parts[ui.t_part];

    int slot;
    if (pt->mounted) {
        slot = pt->slot;
    } else {
        slot = mount_drive(vid, (uint32_t)pt->lba_start, 0);
        if (slot < 0) return install_fail("Mount failed - is the partition formatted?");
    }
    if (!find_mount_path(vid, pt->index, slot, g_disk_path, sizeof(g_disk_path)))
        return install_fail("Could not locate the mount point under $/mnt.");

    ui.step++;
    {
        char m[96];
        sset(m, sizeof(m), "Target: ");
        scat(m, sizeof(m), g_disk_path);
        log_line(m, C_ACCENT);
    }

    /* -- files -- */
    mkdirs();
    copies();

    /* -- boot loader -- */
    if (install_has_bootloader()) {
        set_item("Boot loader", "GRUB", 0);
        int status = -1;
        int rc = run_grub_install(vid, pt->index, &status);
        ui.step++;
        if (rc != 0 || status != 0) {
            ui.errors++;
            log_line("GRUB boot loader installation failed.", C_ERR);
        } else {
            log_line("GRUB boot loader installed.", C_OK);
        }
    }

    set_item(ui.errors ? "Finished with errors" : "Finished", "", ui.errors != 0);
    return ui.errors == 0;
}

/* ====================================================================
 *  guitk front end
 * ==================================================================== */

#define LOG_VIEWS 3     /* disk, install and done pages each show the log */

static struct {
    tk_ui_t     *ui;
    tk_widget_t *header, *sidebar;
    tk_widget_t *pg_welcome, *pg_features, *pg_disk, *pg_confirm;
    tk_widget_t *pg_install, *pg_done;
    tk_widget_t *footer, *btn_back, *btn_next;

    tk_widget_t *f_chk[FEATURE_COUNT];
    tk_widget_t *f_summary;

    tk_widget_t *d_info, *d_detail, *d_list, *d_gap;
    tk_widget_t *d_prev, *d_next, *d_refresh, *d_new, *d_whole, *d_delete, *d_wipe;
    tk_widget_t *d_mount, *d_unmount, *d_fat32, *d_ext2, *d_size, *d_label;

    tk_widget_t *c_disk, *c_part, *c_fs, *c_boot, *c_features, *c_count;
    tk_widget_t *c_format, *c_note;
    tk_widget_t *i_phase, *i_bar, *i_item, *i_counts;
    tk_widget_t *n_title, *n_body;

    tk_widget_t *log_line_w[LOG_VIEWS][LOG_LINES];
} gw;

static int sel_ok(void) {
    return ui.sel_part >= 0 && curd()->parts[ui.sel_part].present;
}

static void set_fg_or_theme(tk_widget_t *w, uint32_t col) {
    if (col) tk_set_fg(w, col);
    else     tk_clear_colors(w);
}

/* ---- wizard chrome ------------------------------------------------- */

static int page_step(void) {
    switch (ui.page) {
    case PG_WELCOME:  return 0;
    case PG_FEATURES: return 1;
    case PG_DISK:     return 2;
    case PG_CONFIRM:  return 3;
    case PG_INSTALL:  return 4;
    case PG_DONE:     return 5;
    default:          return 0;
    }
}

static const char *page_title(void) {
    switch (ui.page) {
    case PG_WELCOME:  return "Welcome to ModuOS Setup";
    case PG_FEATURES: return "Choose Components";
    case PG_DISK:     return "Choose Destination";
    case PG_CONFIRM:  return "Ready to Install";
    case PG_INSTALL:  return "Installing ModuOS";
    case PG_DONE:     return ui.install_ok ? "Setup Complete" : "Setup Failed";
    default:          return "ModuOS Setup";
    }
}

static const char *page_subtitle(void) {
    switch (ui.page) {
    case PG_WELCOME:  return "Install the operating system on your computer.";
    case PG_FEATURES: return "Select the components to install.";
    case PG_DISK:     return "Select the target disk and partition.";
    case PG_CONFIRM:  return "Review the installation settings.";
    case PG_INSTALL:  return "Setup is installing files and the boot loader.";
    case PG_DONE:     return ui.install_ok ? "ModuOS has been installed successfully."
                                           : "Setup did not complete successfully.";
    default:          return "";
    }
}

/* ModuOS squirrel (with acorn), 16x16 pixel art; '.' is transparent. */
#define LOGO_SZ 16
static const char k_logo[LOGO_SZ][LOGO_SZ + 1] = {
    "..TTTT..........",
    ".TTHHTT.........",
    "TTHHHHTT..B.....",
    "TTHHTTTT..BB....",
    "TTHHTTTT.BBBB...",
    "TTHHTT...BBEBB..",
    "TTHHTT...BBBBBB.",
    "TTHHTT...BBBBB..",
    "TTHHTTT..BBB....",
    ".TTHHTT.BBCCB...",
    ".TTHHTTBBCCCKKK.",
    "..TTHTTBBCCBNNN.",
    "..TTTTBBBBCCNNN.",
    "...TTTBBBBCC.N..",
    "....TTBBBBB.....",
    "......BBBBBBB...",
};

static void draw_logo(win_t *win, int x, int y, int scale) {
    for (int row = 0; row < LOGO_SZ; row++) {
        for (int col = 0; col < LOGO_SZ; col++) {
            uint32_t c;
            switch (k_logo[row][col]) {
            case 'T': c = C_SQ_TAIL;  break;
            case 'H': c = C_SQ_SHINE; break;
            case 'B': c = C_SQ_FUR;   break;
            case 'C': c = C_SQ_CHEST; break;
            case 'E': c = C_SQ_EYE;   break;
            case 'N': c = C_SQ_NUT;   break;
            case 'K': c = C_SQ_CAP;   break;
            default:  continue;
            }
            win_fill_rect(win, x + col * scale, y + row * scale,
                          scale, scale, c);
        }
    }
}

static void draw_header(tk_widget_t *w, win_t *win, int x, int y, int cw, int ch,
                        void *user) {
    (void)w; (void)user;

    win_fill_rect(win, x, y, cw, ch, C_PANEL);
    win_fill_rect(win, x, y, cw, 1, C_BORDER);
    win_fill_rect(win, x, y + ch - 2, cw, 1, C_SELECT);
    win_fill_rect(win, x, y + ch - 1, cw, 1, C_BORDER);

    int ix = x + 12, iy = y + (ch - 34) / 2;
    win_fill_rect(win, ix, iy, 34, 34, C_DEEP);
    win_rect(win, ix, iy, 34, 34, C_BORDER);
    win_fill_rect(win, ix + 1, iy + 1, 32, 1, WIN_RGB(120, 160, 250));
    win_fill_rect(win, ix + 1, iy + 1, 1, 32, WIN_RGB(120, 160, 250));
    draw_logo(win, ix + 1, iy + 1, 2);

    win_text_scaled(win, x + 58, y + 12, page_title(), WIN_RGB(225, 228, 240), 2);
    win_text(win, x + 59, y + 35, page_subtitle(), C_TEXT_DIM);
}

static void draw_sidebar(tk_widget_t *w, win_t *win, int x, int y, int cw, int ch,
                         void *user) {
    static const char *const steps[] = {
        "Welcome", "Components", "Destination", "Summary", "Installing", "Finish"
    };
    (void)w; (void)user;

    win_fill_rect(win, x, y, cw, ch, C_DEEP);
    win_fill_rect(win, x, y, 1, ch, C_BORDER);
    win_fill_rect(win, x + cw - 1, y, 1, ch, C_BORDER);

    win_text(win, x + 12, y + 14, "ModuOS Setup", C_ACCENT);
    win_fill_rect(win, x + 12, y + 28, cw - 24, 1, C_BORDER);

    int cur = page_step();
    for (int i = 0; i < 6; i++) {
        int sy = y + 46 + i * 28;
        if (i == cur) {
            win_fill_rect(win, x + 7, sy - 4, cw - 14, 17, C_SELECT);
            win_fill_rect(win, x + 11, sy + 1, 8, 8, WIN_RGB(255, 255, 255));
            win_text(win, x + 25, sy, steps[i], WIN_RGB(255, 255, 255));
        } else {
            win_fill_rect(win, x + 13, sy + 2, 4, 4, C_BORDER);
            win_text(win, x + 25, sy, steps[i], C_TEXT_DIM);
        }
    }
}

/* ---- text helpers ------------------------------------------------ */

static void pad_to(char *dst, int cap, const char *s, int width) {
    int start = sl(dst);
    scat(dst, cap, s);
    while (sl(dst) - start < width && sl(dst) < cap - 1) scat(dst, cap, " ");
}

/* The list widget has one string per row, so the partition table is laid out
 * in fixed columns; this relies on the system font being monospace. */
static void fmt_row(char *out, int cap, const char *num, const char *lba,
                    const char *size, const char *fs, const char *mnt,
                    const char *slot) {
    out[0] = '\0';
    pad_to(out, cap, num, 4);
    pad_to(out, cap, lba, 12);
    pad_to(out, cap, size, 8);
    pad_to(out, cap, fs, 10);
    pad_to(out, cap, mnt, 9);
    scat(out, cap, slot);
}

static void part_row_text(drive_t *d, int i, char *out, int cap) {
    part_t *pt = &d->parts[i];
    char num[8], lba[24], size[16], slot[8];

    sset(num, sizeof(num), "");
    scat_u(num, sizeof(num), (uint64_t)(i + 1));
    if (!pt->present) { fmt_row(out, cap, num, "(free)", "", "", "", ""); return; }

    sset(lba, sizeof(lba), "");
    scat_u(lba, sizeof(lba), pt->lba_start);
    fmt_mb(pt->size_mb, size, sizeof(size));
    const char *fs_show = (pt->mounted && pt->fstype[0]) ? pt->fstype : (pt->fs[0] ? pt->fs : "-");
    if (pt->mounted) { sset(slot, sizeof(slot), ""); scat_u(slot, sizeof(slot), (uint64_t)pt->slot); }
    else             { sset(slot, sizeof(slot), "-"); }
    fmt_row(out, cap, num, lba, size, fs_show, pt->mounted ? "yes" : "no", slot);
}

static int selected_feature_count(void) {
    int n = 0;
    for (int i = 0; i < FEATURE_COUNT; i++)
        if (feature_selected(g_features[i].bit)) n++;
    return n;
}

/* Comma-separated short names, wrapped onto a second line if needed. */
static void feature_summary_text(char *out, int cap) {
    int first = 1, col = 0;
    out[0] = '\0';
    for (int i = 0; i < FEATURE_COUNT; i++) {
        if (!feature_selected(g_features[i].bit)) continue;
        const char *nm = g_features[i].short_name;
        int len = sl(nm);
        if (!first) {
            if (col + 2 + len > 56) {
                scat(out, cap, "\n              ");
                col = 14;
            } else {
                scat(out, cap, ", ");
                col += 2;
            }
        }
        scat(out, cap, nm);
        col += len;
        first = 0;
    }
    if (first) scat(out, cap, "(none)");
}

/* ---- view sync: model -> widgets ---------------------------------- */

static void log_refresh(void) {
    if (!gw.ui) return;
    for (int v = 0; v < LOG_VIEWS; v++) {
        for (int i = 0; i < LOG_LINES; i++) {
            tk_widget_t *l = gw.log_line_w[v][i];
            /* a single space keeps the row height when the line is unused */
            tk_set_text(l, i < ui.log_count ? ui.log[i] : " ");
            set_fg_or_theme(l, i < ui.log_count ? ui.log_col[i] : C_TEXT_DEFAULT);
        }
    }
}

static void sync_features(void) {
    char line[160];
    for (int i = 0; i < FEATURE_COUNT; i++) {
        if (gw.f_chk[i])
            tk_set_checked(gw.f_chk[i], feature_selected(g_features[i].bit));
    }
    sset(line, sizeof(line), "");
    scat_u(line, sizeof(line), (uint64_t)selected_feature_count());
    scat(line, sizeof(line), " of ");
    scat_u(line, sizeof(line), (uint64_t)FEATURE_COUNT);
    scat(line, sizeof(line), " components selected   ");
    scat_u(line, sizeof(line), (uint64_t)selected_cp_count());
    scat(line, sizeof(line), " items will be copied");
    tk_set_text(gw.f_summary, line);
}

static void sync_disk_buttons(void) {
    drive_t *d = curd();
    int ro = d->read_only;
    int ok = sel_ok();

    tk_set_enabled(gw.d_prev, ui.ndrives > 1);
    tk_set_enabled(gw.d_next, ui.ndrives > 1);
    tk_set_enabled(gw.d_new,    !ro);
    tk_set_enabled(gw.d_whole,  !ro);
    tk_set_enabled(gw.d_delete, !ro && ok);
    tk_set_enabled(gw.d_wipe,   !ro);
    tk_set_enabled(gw.d_mount,   ok && !d->parts[ui.sel_part].mounted);
    tk_set_enabled(gw.d_unmount, ok &&  d->parts[ui.sel_part].mounted);
}

static void sync_disk_rows(void) {
    drive_t *d = curd();
    char line[160], cap[16], fr[16];

    sset(line, sizeof(line), d->dev_path);
    scat(line, sizeof(line), "   ");
    scat(line, sizeof(line), d->model[0] ? d->model : "(unknown model)");
    tk_set_text(gw.d_info, line);

    fmt_mb(d->capacity_mb, cap, sizeof(cap));
    sset(line, sizeof(line), "type=");
    scat(line, sizeof(line), d->type[0] ? d->type : "?");
    scat(line, sizeof(line), "   capacity=");
    scat(line, sizeof(line), cap);
    scat(line, sizeof(line), "   read-only=");
    scat(line, sizeof(line), d->read_only ? "yes" : "no");
    tk_set_text(gw.d_detail, line);
    tk_set_fg(gw.d_detail, d->read_only ? C_WARN : C_TEXT_DIM);

    tk_list_clear(gw.d_list);
    for (int i = 0; i < MAX_PARTS; i++) {
        part_row_text(d, i, line, sizeof(line));
        tk_list_add(gw.d_list, line);
    }
    tk_list_select(gw.d_list, ui.sel_part);

    uint64_t gs, gap = largest_gap(d, &gs);
    fmt_mb(gap / MB_SECTORS, fr, sizeof(fr));
    sset(line, sizeof(line), "Largest free space: ");
    scat(line, sizeof(line), gap >= MB_SECTORS ? fr : "none");
    tk_set_text(gw.d_gap, line);

    tk_set_checked(gw.d_fat32, ui.fs == FS_FAT32);
    tk_set_checked(gw.d_ext2,  ui.fs == FS_EXT2);

    sync_disk_buttons();
}

static void sync_confirm(void) {
    drive_t *d = curd();
    part_t  *pt = &d->parts[ui.t_part];
    char line[320], names[160], t[24];

    sset(line, sizeof(line), "Disk:        ");
    scat(line, sizeof(line), d->dev_path);
    scat(line, sizeof(line), "   ");
    scat(line, sizeof(line), d->model);
    tk_set_text(gw.c_disk, line);

    sset(line, sizeof(line), "Partition:   #");
    scat_u(line, sizeof(line), (uint64_t)pt->index);
    scat(line, sizeof(line), "   start LBA ");
    scat_u(line, sizeof(line), pt->lba_start);
    scat(line, sizeof(line), "   size ");
    fmt_mb(pt->size_mb, t, sizeof(t));
    scat(line, sizeof(line), t);
    tk_set_text(gw.c_part, line);

    sset(line, sizeof(line), "Filesystem:  ");
    scat(line, sizeof(line), ui.do_format ? (ui.fs == FS_EXT2 ? "ext2 (new)" : "FAT32 (new)")
                                          : (pt->fstype[0] ? pt->fstype
                                                           : (pt->fs[0] ? pt->fs : "existing")));
    if (ui.do_format) {
        scat(line, sizeof(line), "   label ");
        scat(line, sizeof(line), ui.f_label[0] ? ui.f_label : "MODUOS");
    }
    tk_set_text(gw.c_fs, line);

    if (install_has_bootloader()) {
        sset(line, sizeof(line), "Boot loader: GRUB (BIOS/MBR) on vDrive");
        scat_u(line, sizeof(line), (uint64_t)ui.t_vid);
        scat(line, sizeof(line), ", partition ");
        scat_u(line, sizeof(line), (uint64_t)(ui.t_part + 1));
        scat(line, sizeof(line), ".");
    } else {
        sset(line, sizeof(line),
             "Boot loader: not installed (Boot Configuration not selected).");
    }
    tk_set_text(gw.c_boot, line);

    feature_summary_text(names, sizeof(names));
    sset(line, sizeof(line), "Components:  ");
    scat_u(line, sizeof(line), (uint64_t)selected_feature_count());
    scat(line, sizeof(line), " of ");
    scat_u(line, sizeof(line), (uint64_t)FEATURE_COUNT);
    scat(line, sizeof(line), " selected\n             ");
    scat(line, sizeof(line), names);
    tk_set_text(gw.c_features, line);

    sset(line, sizeof(line), "Target tree: ");
    scat_u(line, sizeof(line), (uint64_t)g_mkdirs);
    scat(line, sizeof(line), " directories and ");
    scat_u(line, sizeof(line), (uint64_t)selected_cp_count());
    scat(line, sizeof(line), " selected items.");
    tk_set_text(gw.c_count, line);

    tk_set_checked(gw.c_format, ui.do_format);
    if (ui.do_format) {
        tk_set_text(gw.c_note, "Everything currently on this partition will be erased.");
        tk_set_fg(gw.c_note, C_ERR);
    } else {
        tk_set_text(gw.c_note, "Existing files are kept; same-named files are overwritten.");
        tk_set_fg(gw.c_note, C_TEXT_DIM);
    }
}

static void sync_install(void) {
    char line[160];
    int percent = ui.total > 0 ? (ui.step * 100) / ui.total : 100;
    if (percent > 100) percent = 100;

    tk_set_text(gw.i_phase, ui.phase[0] ? ui.phase : "Starting");
    tk_set_fg(gw.i_phase, ui.failed_now ? C_ERR : C_ACCENT);

    tk_set_value(gw.i_bar, percent);
    tk_set_fg(gw.i_bar, ui.errors ? C_WARN : C_ACCENT);

    tk_set_text(gw.i_item, ui.item[0] ? ui.item : " ");
    set_fg_or_theme(gw.i_item, ui.failed_now ? C_ERR : C_TEXT_DEFAULT);

    sset(line, sizeof(line), "");
    scat_u(line, sizeof(line), (uint64_t)percent);
    scat(line, sizeof(line), "%   Step ");
    scat_u(line, sizeof(line), (uint64_t)ui.step);
    scat(line, sizeof(line), "/");
    scat_u(line, sizeof(line), (uint64_t)ui.total);
    scat(line, sizeof(line), "   DIR ");
    scat_u(line, sizeof(line), (uint64_t)ui.dirs_done);
    scat(line, sizeof(line), "/");
    scat_u(line, sizeof(line), (uint64_t)g_mkdirs);
    scat(line, sizeof(line), "   COPY ");
    scat_u(line, sizeof(line), (uint64_t)ui.copies_done);
    scat(line, sizeof(line), "/");
    scat_u(line, sizeof(line), (uint64_t)ui.cp_total);
    scat(line, sizeof(line), "   ERR ");
    scat_u(line, sizeof(line), (uint64_t)ui.errors);
    tk_set_text(gw.i_counts, line);
}

static void sync_done(void) {
    if (ui.install_ok) {
        tk_set_text(gw.n_title, "ModuOS setup completed successfully.");
        tk_set_fg(gw.n_title, C_OK);
        if (install_has_bootloader()) {
            tk_set_text(gw.n_body,
                        "ModuOS and the GRUB boot loader were installed.\n"
                        "Remove the installer media and restart the computer.");
        } else {
            tk_set_text(gw.n_body,
                        "ModuOS was installed without a boot loader.\n"
                        "Run grub-install later or boot from another boot loader.");
        }
    } else {
        char line[96];
        sset(line, sizeof(line), "Setup finished with ");
        scat_u(line, sizeof(line), (uint64_t)ui.errors);
        scat(line, sizeof(line), " error(s).");
        tk_set_text(gw.n_title, line);
        tk_set_fg(gw.n_title, C_ERR);
        tk_set_text(gw.n_body,
                    "Review the messages below.\n"
                    "Click Back to return to the destination page and try again.");
    }
}

static void sync_footer(void) {
    tk_set_visible(gw.btn_back, 1);
    tk_set_enabled(gw.btn_back, 1);
    tk_set_enabled(gw.btn_next, 1);

    switch (ui.page) {
    case PG_WELCOME:
        tk_set_text(gw.btn_back, "Quit");
        tk_set_enabled(gw.btn_back, !g_cannot_exit);
        tk_set_text(gw.btn_next, "Next >");
        break;
    case PG_FEATURES:
        tk_set_text(gw.btn_back, "< Back");
        tk_set_text(gw.btn_next, "Next >");
        break;
    case PG_DISK:
        tk_set_text(gw.btn_back, "< Back");
        tk_set_text(gw.btn_next, "Next >");
        tk_set_enabled(gw.btn_next, sel_ok() && !curd()->read_only);
        break;
    case PG_CONFIRM:
        tk_set_text(gw.btn_back, "< Back");
        tk_set_text(gw.btn_next, "Install");
        break;
    case PG_DONE:
        tk_set_text(gw.btn_next, "Close");
        tk_set_enabled(gw.btn_next, !g_cannot_exit);
        tk_set_text(gw.btn_back, "< Back");
        tk_set_visible(gw.btn_back, !ui.install_ok);
        break;
    default:
        break;
    }
}

static void sync_all(void) {
    tk_set_visible(gw.pg_welcome,  ui.page == PG_WELCOME);
    tk_set_visible(gw.pg_features, ui.page == PG_FEATURES);
    tk_set_visible(gw.pg_disk,     ui.page == PG_DISK);
    tk_set_visible(gw.pg_confirm,  ui.page == PG_CONFIRM);
    tk_set_visible(gw.pg_install,  ui.page == PG_INSTALL);
    tk_set_visible(gw.pg_done,     ui.page == PG_DONE);
    tk_set_visible(gw.footer,      ui.page != PG_INSTALL);

    switch (ui.page) {
    case PG_FEATURES: sync_features(); break;
    case PG_DISK:     sync_disk_rows(); break;
    case PG_CONFIRM:  sync_confirm();   break;
    case PG_INSTALL:  sync_install();   break;
    case PG_DONE:     sync_done();      break;
    default: break;
    }
    sync_footer();
    log_refresh();
    tk_invalidate(gw.header);
    tk_invalidate(gw.sidebar);
}

/* ---- actions ----------------------------------------------------- */

static void select_drive(int delta) {
    if (ui.ndrives <= 1) return;
    ui.cur = (ui.cur + delta + ui.ndrives) % ui.ndrives;
    ui.sel_part = -1;
    drive_load(curd());
}

static void go_confirm(void) {
    if (!sel_ok()) { log_line("Select a partition first.", C_WARN); return; }
    part_t *pt = &curd()->parts[ui.sel_part];
    if (curd()->read_only) { log_line("Drive is read-only.", C_ERR); return; }
    if (pt->fstype[0] && starts_with(pt->fstype, "ISO")) {
        log_line("That is the installer media.", C_ERR);
        return;
    }

    ui.t_vid  = (int)vid_from_path(curd()->dev_path);
    ui.t_part = ui.sel_part;
    /* Default: format only when the partition has no recognised filesystem. */
    ui.do_format = !(pt->fstype[0] || pt->fs[0]);
    ui.page = PG_CONFIRM;
}

/* Keeps the window painted during the install. Everything but resizes is
 * dropped: the buttons are hidden anyway, and a stray click must not do
 * anything while files are moving. */
static void ui_pump(void) {
    if (!gw.ui) return;
    win_t *w = tk_ui_window(gw.ui);
    win_event_t e;

    sync_install();
    while (win_alive(w) && win_poll(w, &e)) {
        if (e.type == WIN_EV_RESIZE) tk_ui_handle_event(gw.ui, &e);
    }
    tk_ui_draw(gw.ui);
}

static void start_install(void) {
    ui.page = PG_INSTALL;
    ui.log_count = 0;
    ui.install_ok = 0;
    ui.failed_now = 0;
    sset(ui.phase, sizeof(ui.phase), "Starting");
    ui.item[0] = '\0';
    ui.step = ui.errors = ui.dirs_done = ui.copies_done = 0;
    ui.cp_total = selected_cp_count();
    g_total_steps = install_total_steps();
    ui.total = g_total_steps;
    sync_all();
    ui_pump();

    ui.install_ok = run_install();
    ui.page = PG_DONE;
    sync_all();
}

/* Destructive actions ask for a typed confirmation in a modal popup window. */
static int confirm_typed_yes(const char *title, const char *prompt) {
    char field[16];
    field[0] = '\0';
    if (!tk_input_box(gw.ui, title, prompt, field, sizeof(field), 0))
        return 0;
    return str_eq(field, "yes");
}

/* ---- callbacks --------------------------------------------------- */

static void on_feature_toggle(tk_widget_t *w, void *user) {
    unsigned bit = (unsigned)(uintptr_t)user;
    if (tk_get_checked(w)) ui.features |= bit;
    else                   ui.features &= ~bit;
    ui.features |= FEAT_CORE;
    sync_features();
}

static void on_features_all(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    ui.features = FEAT_ALL;
    sync_features();
}

static void on_features_clear(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    ui.features = FEAT_CORE;
    sync_features();
}

static void on_back(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    switch (ui.page) {
    case PG_WELCOME:
        if (!g_cannot_exit) tk_ui_quit(gw.ui);
        return;
    case PG_FEATURES: ui.page = PG_WELCOME; break;
    case PG_DISK:     ui.page = PG_FEATURES; break;
    case PG_CONFIRM:  ui.page = PG_DISK; break;
    case PG_DONE:
        drive_load(curd());
        ui.log_count = 0;
        ui.page = PG_DISK;
        break;
    default: return;
    }
    sync_all();
}

static void on_next(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    switch (ui.page) {
    case PG_WELCOME:  ui.page = PG_FEATURES; break;
    case PG_FEATURES: ui.page = PG_DISK; break;
    case PG_DISK:     go_confirm(); break;
    case PG_CONFIRM:  start_install(); return;
    case PG_DONE:
        if (!g_cannot_exit) tk_ui_quit(gw.ui);
        return;
    default: return;
    }
    sync_all();
}

static void on_list_sel(tk_widget_t *w, void *user) {
    (void)user;
    ui.sel_part = tk_list_selected(w);
    sync_disk_buttons();
    sync_footer();
}

static void on_prev_drive(tk_widget_t *w, void *user) { (void)w; (void)user; select_drive(-1); sync_all(); }
static void on_next_drive(tk_widget_t *w, void *user) { (void)w; (void)user; select_drive(+1); sync_all(); }

static void on_refresh(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    drive_load(curd());
    log_line("Reloaded partition table.", C_TEXT_DIM);
    sync_all();
}

static void on_new(tk_widget_t *w, void *user)   { (void)w; (void)user; act_new(0); sync_all(); }
static void on_whole(tk_widget_t *w, void *user) { (void)w; (void)user; act_new(1); sync_all(); }

static void on_delete(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    if (!sel_ok()) { log_line("Select a partition first.", C_WARN); return; }
    if (confirm_typed_yes("Delete Partition",
            "Delete the selected partition?\n\n"
            "This cannot be undone. Type  yes  and click OK to confirm.")) {
        do_delete(ui.sel_part);
    } else {
        log_line("Cancelled - nothing was written.", C_TEXT_DIM);
    }
    sync_all();
}

static void on_wipe(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    if (confirm_typed_yes("Wipe Disk",
            "This will erase the partition table on this drive.\n\n"
            "All partitions will be removed. Type  yes  and click OK to confirm.")) {
        do_wipe();
    } else {
        log_line("Cancelled - nothing was written.", C_TEXT_DIM);
    }
    sync_all();
}

static void on_mount(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    if (sel_ok()) do_mount(ui.sel_part);
    sync_all();
}

static void on_unmount(tk_widget_t *w, void *user) {
    (void)w; (void)user;
    if (sel_ok()) do_unmount(ui.sel_part);
    sync_all();
}

static void on_fs_fat32(tk_widget_t *w, void *user) { (void)w; (void)user; ui.fs = FS_FAT32; }
static void on_fs_ext2(tk_widget_t *w, void *user)  { (void)w; (void)user; ui.fs = FS_EXT2; }

static void on_format_chk(tk_widget_t *w, void *user) {
    (void)user;
    ui.do_format = tk_get_checked(w);
    sync_confirm();
}

static void on_size_changed(tk_widget_t *w, void *user) {
    (void)user;
    const char *t = tk_get_text(w);
    char f[16];
    int n = 0;
    for (; *t && n < (int)sizeof(f) - 1; t++)
        if (*t >= '0' && *t <= '9') f[n++] = *t;
    f[n] = '\0';
    if (!str_eq(f, tk_get_text(w))) tk_set_text(w, f);
    sset(ui.f_size, sizeof(ui.f_size), f);
}

/* FAT labels are upper-case and cannot hold spaces. */
static void on_label_changed(tk_widget_t *w, void *user) {
    (void)user;
    const char *t = tk_get_text(w);
    char f[16];
    int n = 0;
    for (; *t && n < 11; t++) {
        char c = *t;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c <= ' ' || c >= 127) continue;
        f[n++] = c;
    }
    f[n] = '\0';
    if (!str_eq(f, tk_get_text(w))) tk_set_text(w, f);
    sset(ui.f_label, sizeof(ui.f_label), f);
}

/* ---- widget construction ----------------------------------------- */

static tk_widget_t *make_page(tk_widget_t *root) {
    tk_widget_t *p = tk_panel(root, TK_LAYOUT_VBOX);
    tk_set_layout(p, TK_LAYOUT_VBOX, 0, 8);
    tk_set_weight(p, 1);
    return p;
}

static tk_widget_t *make_row(tk_widget_t *parent) {
    tk_widget_t *r = tk_panel(parent, TK_LAYOUT_HBOX);
    tk_set_layout(r, TK_LAYOUT_HBOX, 0, 6);
    return r;
}

static tk_widget_t *make_group(tk_widget_t *parent, const char *title) {
    tk_widget_t *g = tk_panel(parent, TK_LAYOUT_VBOX);
    tk_set_layout(g, TK_LAYOUT_VBOX, 10, 4);
    tk_panel_set_border(g, 1);
    tk_set_text(g, title);
    return g;
}

static tk_widget_t *row_button(tk_widget_t *row, const char *text, tk_cb_t cb) {
    tk_widget_t *b = tk_button(row, text, cb, NULL);
    tk_set_weight(b, 1);
    return b;
}

static tk_widget_t *dim_label(tk_widget_t *parent, const char *text) {
    tk_widget_t *l = tk_label(parent, text);
    tk_set_fg(l, C_TEXT_DIM);
    return l;
}

static void make_log(tk_widget_t *parent, int view) {
    tk_separator(parent);
    for (int i = 0; i < LOG_LINES; i++)
        gw.log_line_w[view][i] = tk_label(parent, " ");
}

static void build_welcome(void) {
    tk_widget_t *p = gw.pg_welcome;
    dim_label(p, "This wizard installs ModuOS on a disk drive.");
    tk_widget_t *g = make_group(p, "Before you continue");
    tk_label(g, "- Choose which components to install.");
    tk_label(g, "- Create, delete and format disk partitions.");
    tk_label(g, "- Formatting a partition erases all data on it.");
    tk_label(g, "- Setup installs the GRUB boot loader on the target disk.");
    tk_label(g, "  Clear Boot Configuration to skip the boot loader.");
    tk_label(p, " ");
    tk_widget_t *w = tk_label(p, "Back up important data before continuing.");
    tk_set_fg(w, C_WARN);
}

static void build_features(void) {
    tk_widget_t *p = gw.pg_features;
    dim_label(p, "Select the components to include in this installation.");
    tk_widget_t *g = make_group(p, "Components");

    for (int i = 0; i < FEATURE_COUNT; i++) {
        char label[128], dbuf[176];
        sset(label, sizeof(label), g_features[i].name);
        scat(label, sizeof(label), " (");
        scat_u(label, sizeof(label), (uint64_t)feature_cp_count(g_features[i].bit));
        scat(label, sizeof(label), " items)");

        int required = g_features[i].required;
        tk_widget_t *c = tk_checkbox(g, label, 1,
            required ? NULL : on_feature_toggle,
            (void *)(uintptr_t)g_features[i].bit);
        if (required) tk_set_enabled(c, 0);
        gw.f_chk[i] = c;

        sset(dbuf, sizeof(dbuf), "       ");
        scat(dbuf, sizeof(dbuf), g_features[i].desc);
        tk_widget_t *d = tk_label(g, dbuf);
        tk_set_fg(d, C_TEXT_DIM);
    }

    gw.f_summary = tk_label(p, " ");
    tk_set_fg(gw.f_summary, C_ACCENT);

    tk_widget_t *r = make_row(p);
    tk_widget_t *all = tk_button(r, "Select All", on_features_all, NULL);
    tk_widget_t *clr = tk_button(r, "Clear Optional", on_features_clear, NULL);
    tk_set_size(all, 110, 0);
    tk_set_size(clr, 130, 0);
    tk_widget_t *sp = tk_label(r, " ");
    tk_set_weight(sp, 1);
}

static void build_disk(void) {
    tk_widget_t *p = gw.pg_disk;
    char cols[96];

    tk_widget_t *g = make_group(p, "Target disk");
    tk_widget_t *r = make_row(g);
    gw.d_info = tk_label(r, " ");
    tk_set_weight(gw.d_info, 1);
    tk_set_fg(gw.d_info, C_ACCENT);
    gw.d_prev = tk_button(r, "<", on_prev_drive, NULL);
    tk_set_size(gw.d_prev, 28, 0);
    gw.d_next = tk_button(r, ">", on_next_drive, NULL);
    tk_set_size(gw.d_next, 28, 0);
    gw.d_detail = tk_label(g, " ");

    g = make_group(p, "Partitions");
    fmt_row(cols, sizeof(cols), "#", "START LBA", "SIZE", "FS", "MOUNTED", "SLOT");
    dim_label(g, cols);
    gw.d_list = tk_list(g, on_list_sel, NULL);
    tk_set_size(gw.d_list, 0, 72);
    gw.d_gap = dim_label(g, " ");

    r = make_row(g);
    gw.d_refresh = row_button(r, "Refresh",  on_refresh);
    gw.d_new     = row_button(r, "New (MB)", on_new);
    gw.d_whole   = row_button(r, "Use Free", on_whole);
    gw.d_delete  = row_button(r, "Delete",   on_delete);
    gw.d_wipe    = row_button(r, "Wipe Disk", on_wipe);

    g = make_group(p, "Partition settings");
    r = make_row(g);
    gw.d_mount   = tk_button(r, "Mount",   on_mount,   NULL);
    gw.d_unmount = tk_button(r, "Unmount", on_unmount, NULL);
    tk_set_size(gw.d_mount,   78, 0);
    tk_set_size(gw.d_unmount, 78, 0);
    tk_widget_t *sp = tk_label(r, " ");
    tk_set_weight(sp, 1);
    dim_label(r, "Format as:");
    gw.d_ext2  = tk_radio(r, "ext2",  1, 1, on_fs_ext2,  NULL);
    gw.d_fat32 = tk_radio(r, "FAT32", 1, 0, on_fs_fat32, NULL);

    r = make_row(g);
    dim_label(r, "Size (MB):");
    gw.d_size = tk_textbox(r, "", 8, on_size_changed, NULL);
    tk_set_size(gw.d_size, 70, 0);
    dim_label(r, "Label:");
    gw.d_label = tk_textbox(r, "MODUOS", 11, on_label_changed, NULL);
    tk_set_size(gw.d_label, 120, 0);
    dim_label(r, "Select a partition.");

    make_log(p, 0);
}

static void build_confirm(void) {
    tk_widget_t *p = gw.pg_confirm;
    dim_label(p, "Review the settings below, then click Install to begin.");

    tk_widget_t *g = make_group(p, "Installation summary");
    gw.c_disk     = tk_label(g, " ");
    gw.c_part     = tk_label(g, " ");
    gw.c_fs       = tk_label(g, " ");
    gw.c_boot     = tk_label(g, " ");
    gw.c_features = tk_label(g, " ");
    gw.c_count    = dim_label(g, " ");

    g = make_group(p, "Partition options");
    gw.c_format = tk_checkbox(g,
        "Format the partition before installing (erases all data on it)",
        1, on_format_chk, NULL);
    gw.c_note = tk_label(g, " ");
}

static void build_install(void) {
    tk_widget_t *p = gw.pg_install;

    tk_widget_t *g = make_group(p, "Progress");
    gw.i_phase = tk_label(g, "Starting");
    tk_set_fg(gw.i_phase, C_ACCENT);
    gw.i_bar = tk_progress(g, 0, 100, 0);
    tk_set_size(gw.i_bar, 0, 18);
    gw.i_item = tk_label(g, " ");
    gw.i_counts = dim_label(g, " ");

    dim_label(p, "Setup is copying files. Do not turn off the computer.");
    make_log(p, 1);
}

static void build_done(void) {
    tk_widget_t *p = gw.pg_done;
    gw.n_title = tk_label(p, " ");
    gw.n_body  = tk_label(p, " ");
    make_log(p, 2);
}

static int build_ui(void) {
    unsigned wflags = g_cannot_exit ? WIN_FLAG_NO_BUTTONS : 0;

    gw.ui = tk_ui_create_window_flags("ModuOS Setup", WIN_W, WIN_H, wflags);
    if (!gw.ui) return 0;

    tk_widget_t *root = tk_ui_root(gw.ui);
    tk_set_layout(root, TK_LAYOUT_VBOX, 0, 0);
    tk_set_bg(root, C_BG);

    gw.header = tk_canvas(root, draw_header, NULL, NULL);
    tk_set_size(gw.header, 0, 54);

    tk_widget_t *body = tk_panel(root, TK_LAYOUT_HBOX);
    tk_set_layout(body, TK_LAYOUT_HBOX, 0, 0);
    tk_set_weight(body, 1);

    gw.sidebar = tk_canvas(body, draw_sidebar, NULL, NULL);
    tk_set_size(gw.sidebar, 140, 0);

    tk_widget_t *content = tk_panel(body, TK_LAYOUT_VBOX);
    tk_set_layout(content, TK_LAYOUT_VBOX, 12, 8);
    tk_set_weight(content, 1);

    gw.pg_welcome  = make_page(content);
    gw.pg_features = make_page(content);
    gw.pg_disk     = make_page(content);
    gw.pg_confirm  = make_page(content);
    gw.pg_install  = make_page(content);
    gw.pg_done     = make_page(content);

    build_welcome();
    build_features();
    build_disk();
    build_confirm();
    build_install();
    build_done();

    tk_separator(root);
    gw.footer = tk_panel(root, TK_LAYOUT_HBOX);
    tk_set_layout(gw.footer, TK_LAYOUT_HBOX, 10, 8);
    tk_widget_t *spacer = tk_label(gw.footer, " ");
    tk_set_weight(spacer, 1);
    gw.btn_back = tk_button(gw.footer, "Cancel", on_back, NULL);
    tk_set_size(gw.btn_back, 96, 0);
    gw.btn_next = tk_button(gw.footer, "Next >", on_next, NULL);
    tk_set_size(gw.btn_next, 96, 0);
    return 1;
}

/* ====================================================================
 *  Entry point
 * ==================================================================== */

int md_main(long argc, char **argv) {
    for (long i = 1; i < argc; i++) {
        if (argv[i] && str_eq(argv[i], "--cannot-exit"))
            g_cannot_exit = 1;
    }

    memset(&ui, 0, sizeof(ui));
    ui.page = PG_WELCOME;
    ui.sel_part = -1;
    ui.features = FEAT_ALL;
    ui.fs = FS_EXT2;
    ui.do_format = 1;
    sset(ui.f_size,  sizeof(ui.f_size),  "");
    sset(ui.f_label, sizeof(ui.f_label), "MODUOS");

    ui.ndrives = enumerate_drives();
    if (ui.ndrives == 0) {
        puts_raw("setup: no block devices found\n");
        return 1;
    }
    ui.cur = 0;

    if (!build_ui()) {
        puts_raw("setup: mdw not running\n");
        return 2;
    }

    sync_all();
    tk_ui_run(gw.ui);
    tk_ui_destroy(gw.ui);
    gw.ui = NULL;

    return ui.install_ok ? 0 : (ui.page == PG_DONE ? 1 : 0);
}
