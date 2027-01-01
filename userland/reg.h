// reg.h - ModuOS registry: location and read access.
//
// The registry is one lib_cfg file. Keys are sections ("Session/Autostart/App1"),
// values are the key=value lines inside them.
//
// Reading: any program opens the file with reg_open() and uses the lib_cfg
// getters. Writing: never directly; send requests to regsvc (reg_ipc.h).
// regsvc rewrites the whole file on every change, so comments are not kept.
//
// The registry is userland only. The kernel does not read it.

#pragma once
#include "lib_cfg.h"

#define REG_DIR       "/ModuOS/System64/registry"
#define REG_FILE      REG_DIR "/reg.mreg"
#define REG_FILE_NEW  REG_DIR "/reg.mreg.new"
#define REG_FILE_OLD  REG_DIR "/reg.mreg.old"

/* Base layout */
#define REG_KEY_VERSION      "System/Version"       /* OSVersion, KernelVersion */
#define REG_KEY_ENVIRONMENT  "System/Environment"   /* shell, path */
#define REG_KEY_REGIONAL     "System/Regional"      /* Timezone */
#define REG_KEY_NETWORK      "System/Network"       /* hostname, DNSserver */
#define REG_KEY_APPEARANCE   "System/Appearance"    /* theme */
#define REG_KEY_AUTOSTART    "Session/Autostart"    /* App1..App16: path, args */
#define REG_KEY_HOTKEYS      "Session/Hotkeys"      /* "SUPER + R"="/Apps/x.sqr" */
#define REG_KEY_FILETYPES    "Software/FileTypes"   /* extension -> command */

/* Opens the registry for reading; close with CloseFile(). Returns 0 on success.
 * Falls back to the previous copy in case regsvc is in the middle of swapping
 * files (or was interrupted while doing so). */
static inline int reg_open(config_file_t *out) {
    if (OpenFile(REG_FILE, out) == 0) return 0;
    if (OpenFile(REG_FILE_OLD, out) == 0) return 0;
    return OpenFile(REG_FILE, out);
}
