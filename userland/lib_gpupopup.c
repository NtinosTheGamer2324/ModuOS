/* lib_gpupopup.c - MDW error dialog used by gpu3d_popup.h.
 * Separate object so games do not have to mix guitk with their own headers. */
#include "libc/libc.h"
#include "lib_guitk.h"

void gpu3d_popup_show(const char *title, const char *text) {
    printf("%s: %s\n", title, text);   /* still visible without mdw */
    tk_msgbox(NULL, title, text, TK_MB_OK | TK_MB_ICONERROR);
}
