#include "vsh_config.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static struct vsh_config g_active_config;

struct vsh_config *vsh_config_active(void)
{
    return &g_active_config;
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_size)
        len = dst_size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static char *trim_whitespace(char *s)
{
    while (*s && isspace((unsigned char)*s))
        ++s;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    return s;
}

static int parse_bool_value(const char *val)
{
    if (!val || !val[0])
        return -1;
    if (!strcmp(val, "1") || !strcmp(val, "true") || !strcmp(val, "TRUE") || !strcmp(val, "True")
        || !strcmp(val, "yes") || !strcmp(val, "YES") || !strcmp(val, "on") || !strcmp(val, "ON"))
        return 1;
    if (!strcmp(val, "0") || !strcmp(val, "false") || !strcmp(val, "FALSE") || !strcmp(val, "False")
        || !strcmp(val, "no") || !strcmp(val, "NO") || !strcmp(val, "off") || !strcmp(val, "OFF"))
        return 0;
    return -1;
}

static void normalize_key(char *dst, size_t dst_size, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '-')
            dst[j++] = '_';
        else
            dst[j++] = (char)tolower(c);
    }
    dst[j] = '\0';
}

void vsh_config_init(struct vsh_config *cfg)
{
    if (!cfg)
        return;
    memset(cfg, 0, sizeof(*cfg));
    copy_str(cfg->config_path, sizeof(cfg->config_path), "ps3-vsh.ini");
    cfg->window = -1;
    cfg->fullscreen = -1;
    cfg->vsync = -1;
    cfg->show_fps = -1;
    cfg->parallel_ppu = -1;
    cfg->internet = -1;
}

bool vsh_config_load(struct vsh_config *cfg, const char *path)
{
    if (!cfg || !path || !path[0])
        return false;
    FILE *fp = fopen(path, "r");
    if (!fp)
        return false;

    copy_str(cfg->config_path, sizeof(cfg->config_path), path);

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *p = trim_whitespace(line);
        if (!p[0] || p[0] == '#' || p[0] == ';' || p[0] == '[')
            continue;

        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';

        char *raw_key = trim_whitespace(p);
        char *val = trim_whitespace(eq + 1);

        /* Strip optional surrounding quotes */
        size_t vlen = strlen(val);
        if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"')
                          || (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            ++val;
        }

        char key[64];
        normalize_key(key, sizeof(key), raw_key);

        if (!strcmp(key, "vsh") || !strcmp(key, "vsh_elf") || !strcmp(key, "vsh_path")) {
            copy_str(cfg->vsh_path, sizeof(cfg->vsh_path), val);
        } else if (!strcmp(key, "dev_flash")) {
            copy_str(cfg->dev_flash, sizeof(cfg->dev_flash), val);
        } else if (!strcmp(key, "dev_flash2")) {
            copy_str(cfg->dev_flash2, sizeof(cfg->dev_flash2), val);
        } else if (!strcmp(key, "dev_flash3")) {
            copy_str(cfg->dev_flash3, sizeof(cfg->dev_flash3), val);
        } else if (!strcmp(key, "dev_hdd0")) {
            copy_str(cfg->dev_hdd0, sizeof(cfg->dev_hdd0), val);
        } else if (!strcmp(key, "dev_usb0") || !strcmp(key, "dev_usb000")) {
            copy_str(cfg->dev_usb0, sizeof(cfg->dev_usb0), val);
        } else if (!strcmp(key, "dev_bdvd")) {
            copy_str(cfg->dev_bdvd, sizeof(cfg->dev_bdvd), val);
        } else if (!strcmp(key, "window")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->window = b;
        } else if (!strcmp(key, "size") || !strcmp(key, "window_size")) {
            copy_str(cfg->size, sizeof(cfg->size), val);
        } else if (!strcmp(key, "fullscreen")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->fullscreen = b;
        } else if (!strcmp(key, "aspect")) {
            copy_str(cfg->aspect, sizeof(cfg->aspect), val);
        } else if (!strcmp(key, "fps") || !strcmp(key, "refresh")) {
            copy_str(cfg->fps, sizeof(cfg->fps), val);
        } else if (!strcmp(key, "vsync")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->vsync = b;
        } else if (!strcmp(key, "display")) {
            copy_str(cfg->display, sizeof(cfg->display), val);
        } else if (!strcmp(key, "renderer")) {
            copy_str(cfg->renderer, sizeof(cfg->renderer), val);
        } else if (!strcmp(key, "show_fps")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->show_fps = b;
        } else if (!strcmp(key, "parallel_ppu")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->parallel_ppu = b;
        } else if (!strcmp(key, "single_ppu")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->parallel_ppu = b ? 0 : 1;
        } else if (!strcmp(key, "internet")) {
            int b = parse_bool_value(val);
            if (b >= 0)
                cfg->internet = b;
        }
    }

    fclose(fp);
    return true;
}

bool vsh_config_save(const struct vsh_config *cfg, const char *path)
{
    if (!cfg || !path || !path[0])
        return false;
    FILE *fp = fopen(path, "w");
    if (!fp)
        return false;

    fprintf(fp,
            "# PlayStation 3 4.93 VSH native configuration (ps3-vsh.ini)\n"
            "# CLI flags override values set here. Press F6 in-window to save live display settings.\n"
            "\n"
            "[paths]\n"
            "vsh = %s\n"
            "dev_flash = %s\n"
            "dev_flash2 = %s\n"
            "dev_flash3 = %s\n"
            "dev_hdd0 = %s\n"
            "dev_usb0 = %s\n"
            "dev_bdvd = %s\n"
            "\n"
            "[display]\n"
            "window = %s\n"
            "size = %s\n"
            "fullscreen = %s\n"
            "aspect = %s\n"
            "fps = %s\n"
            "vsync = %s\n"
            "display = %s\n"
            "renderer = %s\n"
            "\n"
            "[performance]\n"
            "show_fps = %s\n"
            "parallel_ppu = %s\n"
            "\n"
            "[network]\n"
            "internet = %s\n",
            cfg->vsh_path,
            cfg->dev_flash,
            cfg->dev_flash2,
            cfg->dev_flash3,
            cfg->dev_hdd0,
            cfg->dev_usb0,
            cfg->dev_bdvd,
            cfg->window == 1 ? "true" : "false",
            cfg->size[0] ? cfg->size : "",
            cfg->fullscreen == 1 ? "true" : "false",
            cfg->aspect[0] ? cfg->aspect : "fit",
            cfg->fps[0] ? cfg->fps : "auto",
            cfg->vsync == 0 ? "false" : "true",
            cfg->display[0] ? cfg->display : "",
            cfg->renderer[0] ? cfg->renderer : "",
            cfg->show_fps == 1 ? "true" : "false",
            cfg->parallel_ppu == 0 ? "false" : "true",
            cfg->internet == 1 ? "true" : "false");

    fclose(fp);
    return true;
}
