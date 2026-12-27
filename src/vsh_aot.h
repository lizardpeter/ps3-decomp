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
                 const char *hdd0_root, const char *usb0_root, const char *bdvd_root);

#ifdef __cplusplus
}

struct ppu_context;
/* A translated function and its address on the PS3. Each table ends with an entry without code, the list of tables
 * with a null pointer. */
struct vsh_function {
    uint32_t address;
    void (*code)(ppu_context *);
};
extern const vsh_function *const vsh_function_tables[];
#endif

#endif
