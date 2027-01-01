#include "lib_guitk.h"

int md_main(long argc, char **argv) {
    tk_msgbox(NULL, "TEST", "TEST", TK_MB_OK | TK_MB_ICONERROR);
    tk_msgbox(NULL, "TEST", "TEST", TK_MB_OK | TK_MB_ICONWARNING);
    tk_msgbox(NULL, "TEST", "TEST", TK_MB_OK | TK_MB_ICONINFO);
    tk_msgbox(NULL, "TEST", "TEST", TK_MB_OK | TK_MB_ICONQUESTION);
    tk_msgbox(NULL, "TEST", "TEST", TK_MB_OK | TK_MB_ICONSUCCESS);
    return 0;
}