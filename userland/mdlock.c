/* mdlock.c - lock the screen of the current session.
 *
 * Takes the mdw lock surface (WM_FLAG_LOCK), shows a password box, and only
 * lets go of the screen when the password of the user this process runs as is
 * accepted by userctl. Put "/Apps/mdlock.sqr" into the Start menu's k_apps[].
 *
 * Safety rules, in the order they matter:
 *   1. Never lock unless we are sure we can unlock: the account lookup and the
 *      random token must both succeed BEFORE the screen is taken.
 *   2. The identity is getuid(), not $USER, and the password must belong to a
 *      LOGIN that returns that same uid.
 *   3. If this process dies, mdw keeps the screen locked (fail closed). Recover
 *      from a text console (chvt) or the dev quit shortcut, see
 *      WM_LOCK_ALLOW_QUIT in mdw.c.
 */
#include "libc/libc.h"
#include "libc/string.h"
#include "windows.h"
#include "lib_guitk.h"
#include "userctl_ipc.h"

#define URANDOM_PATH "$/dev/md64api/urandom"

static tk_ui_t     *ui;
static win_t       *win;
static tk_widget_t *txt_pass;
static tk_widget_t *lbl_status;

static uctl_shm_t *shm;
static uint32_t    token[4];
static uint64_t    my_uid;
static char        my_name[UCTL_NAME_MAX];

static int      fails;
static uint64_t blocked_until;

static int read_token(uint32_t t[4])
{
    int fd = open(URANDOM_PATH, O_RDONLY, 0);
    if (fd < 0) return -1;
    uint8_t *p = (uint8_t *)t;
    size_t done = 0;
    while (done < 16) {
        ssize_t n = read(fd, p + done, 16 - done);
        if (n <= 0) { close(fd); uctl_scrub(t, 16); return -1; }
        done += (size_t)n;
    }
    close(fd);
    if (!(t[0] | t[1] | t[2] | t[3])) return -1;   /* mdw refuses an all-zero token */
    return 0;
}

static void set_status(const char *msg)
{
    tk_set_text(lbl_status, msg);
    tk_set_fg(lbl_status, WIN_RED);
}

static void on_unlock(tk_widget_t *w, void *user)
{
    (void)w; (void)user;

    if (win_time_ms() < blocked_until) {
        set_status("Too many attempts - wait a moment");
        tk_set_text(txt_pass, "");
        return;
    }

    uctl_request_t  req;
    uctl_response_t resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.cmd = UCTL_CMD_LOGIN;
    strlcpy(req.arg_user, my_name, sizeof(req.arg_user));
    strlcpy(req.arg_pass, tk_get_text(txt_pass), sizeof(req.arg_pass));

    int rc = uctl_call(shm, &req, &resp);
    uctl_scrub(&req, sizeof(req));
    tk_set_text(txt_pass, "");

    if (rc != 0 || resp.uid != my_uid) {
        fails++;
        if (fails >= 3) {                       /* 1.5s, 3s, 4.5s ... capped at 10s */
            uint64_t d = (uint64_t)(fails - 2) * 1500;
            if (d > 10000) d = 10000;
            blocked_until = win_time_ms() + d;
        }
        set_status("Wrong password");
        tk_focus(txt_pass);
        return;
    }

    if (win_unlock(win, token) != 0) {
        set_status("Unlock failed");
        return;
    }
    uctl_scrub(token, sizeof(token));
    tk_ui_quit(ui);
}

static void build_ui(void)
{
    tk_widget_t *root = tk_ui_root(ui);
    tk_set_layout(root, TK_LAYOUT_VBOX, 0, 0);

    tk_set_weight(tk_label(root, ""), 1);                      /* top spacer */

    tk_widget_t *row = tk_panel(root, TK_LAYOUT_HBOX);
    tk_set_layout(row, TK_LAYOUT_HBOX, 0, 0);
    tk_set_weight(tk_label(row, ""), 1);

    tk_widget_t *box = tk_panel(row, TK_LAYOUT_VBOX);
    tk_set_layout(box, TK_LAYOUT_VBOX, 18, 10);
    tk_panel_set_border(box, 1);
    tk_set_size(box, 340, 0);

    tk_widget_t *title = tk_label(box, "Locked");
    tk_set_align(title, TK_ALIGN_CENTER);
    tk_set_text_scale(title, 2);

    char who[UCTL_NAME_MAX + 16];
    snprintf(who, sizeof(who), "%s", my_name);
    tk_widget_t *lbl_user = tk_label(box, who);
    tk_set_align(lbl_user, TK_ALIGN_CENTER);

    txt_pass = tk_textbox(box, "", UCTL_PASS_MAX - 1, NULL, NULL);
    tk_textbox_set_hint(txt_pass, "Password");
    tk_textbox_set_password(txt_pass, 1);
    tk_set_activate(txt_pass, on_unlock);

    tk_widget_t *btn = tk_button(box, "Unlock", on_unlock, NULL);
    (void)btn;

    lbl_status = tk_label(box, "");
    tk_set_align(lbl_status, TK_ALIGN_CENTER);

    tk_set_weight(tk_label(row, ""), 1);
    tk_set_weight(tk_label(root, ""), 1);                      /* bottom spacer */
}

int md_main(long argc, char **argv)
{
    (void)argc; (void)argv;

    /* 1. Be certain we can unlock before taking the screen. */
    my_uid = (uint64_t)getuid();
    shm = uctl_attach();
    if (!shm || uctl_name_of_uid(shm, my_uid, my_name, sizeof(my_name)) != 0) {
        printf("mdlock: cannot look up this account - not locking\n");
        return 1;
    }
    if (read_token(token) != 0) {
        printf("mdlock: no random source - not locking\n");
        return 1;
    }

    /* 2. Take the screen. NULL = already locked, no free window slot, or an
     *    mdw without lock support. */
    win = win_open_lock("Locked", token);
    if (!win) {
        printf("mdlock: could not take the lock (already locked / mdw too old / no free slot)\n");
        uctl_scrub(token, sizeof(token));
        return 1;
    }

    ui = tk_ui_create(win);          /* we keep owning win: never win_close() a lock */
    if (!ui) {
        win_unlock(win, token);
        uctl_scrub(token, sizeof(token));
        return 1;
    }
    build_ui();
    tk_focus(txt_pass);

    tk_ui_run(ui);
    tk_ui_destroy(ui);
    uctl_scrub(token, sizeof(token));
    return 0;
}