#ifndef PS3_VSH_CONFIG_H
#define PS3_VSH_CONFIG_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vsh_config {
    char config_path[512];

    /* [paths] */
    char vsh_path[512];
    char dev_flash[512];
    char dev_flash2[512];
    char dev_flash3[512];
    char dev_hdd0[512];
    char dev_usb0[512];
    char dev_bdvd[512];

    /* [display] (-1 = unset, 0 = false, 1 = true) */
    int window;
    char size[64];
    int fullscreen;
    char aspect[32];
    char fps[32];
    int vsync;
    char display[32];
    char renderer[32];

    /* [performance] (-1 = unset, 0 = false, 1 = true) */
    int show_fps;
    int parallel_ppu;

    /* [network] (-1 = unset, 0 = false, 1 = true) */
    int internet;
};

/* Returns the process-wide active configuration instance. */
struct vsh_config *vsh_config_active(void);

/* Resets all fields to unset defaults and config_path to "ps3-vsh.ini". */
void vsh_config_init(struct vsh_config *cfg);

/* Loads settings from an INI file into cfg. Returns true if the file was opened and parsed. */
bool vsh_config_load(struct vsh_config *cfg, const char *path);

/* Writes cfg to an INI file at path. Returns true on success. */
bool vsh_config_save(const struct vsh_config *cfg, const char *path);

#ifdef __cplusplus
}
#endif

#endif
