// usercaps.c - show or change an account's capabilities.
//
//   usercaps <user>                      show
//   usercaps <user> power,mount          set exactly these ("none", "all")
//
// Setting needs CAP_USERADMIN; without it you are asked for an admin login.
// Changes apply at the user's next login.
#include "libc/libc.h"
#include "libc/string.h"
#include "userctl_ipc.h"

static const struct { const char *name; uint64_t bit; } k_caps[] = {
    {"setuid", CAP_SETUID},       {"kill", CAP_KILL},
    {"rawdisk", CAP_RAWDISK},     {"mount", CAP_MOUNT},
    {"power", CAP_POWER},         {"service", CAP_SERVICE},
    {"ipc_owner", CAP_IPC_OWNER}, {"net_raw", CAP_NET_RAW},
    {"useradmin", CAP_USERADMIN},{"fs_override", CAP_FS_OVERRIDE},  {"fd_inject", CAP_FD_INJECT},
};
#define NCAPS (sizeof(k_caps) / sizeof(k_caps[0]))

static int parse_caps(char *list, uint64_t *out) {
    *out = 0;
    if (strcmp(list, "none") == 0) return 0;
    if (strcmp(list, "all") == 0) { *out = CAP_ALL; return 0; }
    for (char *t = strtok(list, ","); t; t = strtok(NULL, ",")) {
        size_t i = 0;
        while (i < NCAPS && strcmp(t, k_caps[i].name) != 0) i++;
        if (i == NCAPS) { printf("usercaps: unknown capability '%s'\n", t); return -1; }
        *out |= k_caps[i].bit;
    }
    return 0;
}

int md_main(long argc, char **argv) {
    if (argc < 2 || argc > 3) {
        printf("usage: usercaps <user> [cap,cap,...|none|all]\ncapabilities:");
        for (size_t i = 0; i < NCAPS; i++) printf(" %s", k_caps[i].name);
        printf("\n");
        return 2;
    }

    uctl_shm_t *shm = uctl_attach();
    if (!shm) { printf("usercaps: userctl is not available\n"); return 1; }

    uctl_request_t req;
    uctl_response_t resp;
    memset(&req, 0, sizeof(req));
    strlcpy(req.arg_user, argv[1], sizeof(req.arg_user));

    if (argc == 2) {
        req.cmd = UCTL_CMD_GETCAPS;
    } else {
        req.cmd = UCTL_CMD_SETCAPS;
        if (parse_caps(argv[2], &req.intarg) != 0) return 2;
        if (!(capget() & CAP_USERADMIN)) {
            char line[UCTL_PASS_MAX];
            printf("Admin username: ");
            if (!fgets(line, sizeof(line), stdin)) return 1;
            line[strcspn(line, "\r\n")] = 0;
            strlcpy(req.admin_user, line, sizeof(req.admin_user));
            printf("Admin password (visible): ");
            if (!fgets(line, sizeof(line), stdin)) return 1;
            line[strcspn(line, "\r\n")] = 0;
            strlcpy(req.admin_pass, line, sizeof(req.admin_pass));
            uctl_scrub(line, sizeof(line));
        }
    }

    int rc = uctl_call(shm, &req, &resp);
    uctl_scrub(&req, sizeof(req));
    if (rc != 0) { printf("usercaps: failed (%d)\n", rc); return 1; }

    if (argc == 2) {
        printf("%s:", argv[1]);
        for (size_t i = 0; i < NCAPS; i++)
            if (resp.caps & k_caps[i].bit) printf(" %s", k_caps[i].name);
        printf("%s\n", resp.caps ? "" : " (none)");
    } else {
        printf("usercaps: updated; applies at next login\n");
    }
    return 0;
}
