#include "moduos/kernel/user_identity.h"

#include "moduos/kernel/security/cap.h"
#include "moduos/kernel/process/process.h"
#include "moduos/kernel/process/process_new.h"

const char *user_identity_get(const struct process *proc) {
    if (!proc) return NULL;
    if (proc->uid == 0) return "root";
    return NULL;
}

int capable(uint64_t cap) {
    process_t *p = process_get_current();
    return p && (p->caps & cap) == cap;
}
