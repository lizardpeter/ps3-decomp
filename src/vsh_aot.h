#ifndef PS3_VSH_AOT_H
#define PS3_VSH_AOT_H

#include "lv2_boot.h"

struct boot_thread {
    uint64_t r[32];
    uint64_t pc, lr;
    uint32_t cr;
};

#ifdef __cplusplus
extern "C" {
#endif

/* What a restart from inside VSH starts again; the arguments must stay valid. */
void vsh_aot_command_line(char *const *arguments);
bool vsh_aot_verify_image(struct guest_image *image);
bool vsh_aot_run(struct boot_thread *thread, struct guest_image *image, struct lv2_boot *lv2,
                 const char *flash_root, const char *flash2_root, const char *flash3_root,
                 const char *hdd0_root);

#ifdef __cplusplus
}
#endif

#endif
