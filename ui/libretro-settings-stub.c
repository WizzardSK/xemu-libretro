/*
 * Minimal xemu settings stub for libretro core build.
 * Provides g_config and stub functions without toml++/SDL dependencies.
 *
 * Copyright (c) 2025
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "block/chd-disc.h"
#include "ui/libretro.h"
#include "xemu-config.h"
#include "xemu-settings.h"

struct config g_config;

static char settings_base_path[4096] = "";
static char settings_path[4096] = "";
static char settings_eeprom_path[4096] = "";

void libretro_settings_set_base_path(const char *path)
{
    if (path) {
        snprintf(settings_base_path, sizeof(settings_base_path), "%s", path);
    }
}

void xemu_settings_set_path(const char *path)
{
    if (path) {
        snprintf(settings_path, sizeof(settings_path), "%s", path);
    }
}

const char *xemu_settings_get_base_path(void)
{
    return settings_base_path;
}

/* Shader caches by renderer and machine (NNshi): <base>opengl/ or
 * <base>vulkan/, with chihiro/ inside for a Chihiro game. A session runs one
 * renderer and one machine (switching either needs a restart), so a cache is
 * never shared between them. */
static bool settings_cache_chihiro;

void libretro_settings_set_cache_chihiro(bool chihiro)
{
    settings_cache_chihiro = chihiro;
}

const char *xemu_settings_get_cache_path(bool vulkan)
{
    static char path[2][4200];
    char *p = path[vulkan ? 1 : 0];
    snprintf(p, sizeof(path[0]), "%s%s/%s", settings_base_path,
             vulkan ? "vulkan" : "opengl",
             settings_cache_chihiro ? "chihiro/" : "");
    if (settings_base_path[0]) {
        g_mkdir_with_parents(p, 0755);
    }
    return p;
}

const char *xemu_settings_get_path(void)
{
    return settings_path;
}

const char *xemu_settings_get_default_eeprom_path(void)
{
    return settings_eeprom_path;
}

const char *xemu_settings_get_error_message(void)
{
    return NULL;
}

bool xemu_settings_load(void)
{
    /* In libretro mode, config is populated directly from core options */
    return true;
}

void xemu_settings_save(void)
{
    /* No-op in libretro mode */
}

void add_net_nat_forward_ports(int host, int guest, CONFIG_NET_NAT_FORWARD_PORTS_PROTOCOL protocol)
{
    (void)host; (void)guest; (void)protocol;
}

void remove_net_nat_forward_ports(unsigned int index)
{
    (void)index;
}

bool xemu_settings_load_gamepad_mapping(const char *guid, GamepadMappings **mapping)
{
    (void)guid; (void)mapping;
    return false;
}

void xemu_settings_reset_controller_mapping(const char *guid)
{
    (void)guid;
}

void xemu_settings_reset_keyboard_mapping(void)
{
}

/* The machine and the image, as the Tovarichtch fork's ui/xemu-settings.cc
 * decides them: an Xbox disc (XISO, or a Redump image's game partition)
 * boots an Xbox, any other image a Chihiro. In the core the image is the
 * loaded content (sys.files.dvd_path). */
/* ui/libretro.c: the frontend's VFS, if it has one - a saf:// or content://
 * path (Android's Play Store RetroArch) can only be read through it */
extern struct retro_vfs_interface *xemu_libretro_vfs;

bool xemu_media_is_xbox_disc(const char *path)
{
    static const char magic[] = "MICROSOFT*XBOX*MEDIA";
    static const long partitions[] = { 0, 0x18300000 };
    if (!path || !path[0] || g_file_test(path, G_FILE_TEST_IS_DIR)) {
        return false;
    }
    /* A CHD holds the image compressed: its sectors are read through libchdr
     * (block/chd-disc.c), the same places in them. This runs before the block
     * layer is up. */
    if (chd_disc_path_is_chd(path)) {
        ChdDiscFile *chd = chd_disc_file_open(path);
        bool disc = false;
        for (int i = 0; chd && i < 2 && !disc; i++) {
            char buf[sizeof(magic) - 1];
            disc = chd_disc_file_read(chd, partitions[i] + 0x10000, buf,
                                      sizeof(buf)) &&
                   memcmp(buf, magic, sizeof(buf)) == 0;
        }
        chd_disc_file_close(chd);
        return disc;
    }
    /* Through the VFS: fopen cannot open such a path, and the image was
     * taken for a Chihiro game, which hung at the Xbox logo */
    if (strstr(path, "://")) {
        struct retro_vfs_file_handle *h = xemu_libretro_vfs
            ? xemu_libretro_vfs->open(path, RETRO_VFS_FILE_ACCESS_READ,
                                      RETRO_VFS_FILE_ACCESS_HINT_NONE)
            : NULL;
        bool disc = false;
        for (int i = 0; h && i < 2 && !disc; i++) {
            char buf[sizeof(magic) - 1];
            /* RetroArch's seek returns 0 rather than the position: only a
             * negative value is an error */
            disc = xemu_libretro_vfs->seek(h, partitions[i] + 0x10000,
                                           RETRO_VFS_SEEK_POSITION_START) >= 0 &&
                   xemu_libretro_vfs->read(h, buf, sizeof(buf)) == (int64_t)sizeof(buf) &&
                   memcmp(buf, magic, sizeof(buf)) == 0;
        }
        if (h) {
            xemu_libretro_vfs->close(h);
        }
        return disc;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    bool disc = false;
    for (int i = 0; i < 2 && !disc; i++) {
        char buf[sizeof(magic) - 1];
        disc = fseek(f, partitions[i] + 0x10000, SEEK_SET) == 0 &&
               fread(buf, 1, sizeof(buf), f) == sizeof(buf) &&
               memcmp(buf, magic, sizeof(buf)) == 0;
    }
    fclose(f);
    return disc;
}

static int chihiro_mode_asked = -1;
static int chihiro_mode = -1;
static char *chihiro_image;

void xemu_chihiro_mode_ask(bool chihiro)
{
    chihiro_mode_asked = chihiro;
}

/* Decided again for each content: the core stays loaded between contents,
 * and the image a Chihiro booted (its game's region, its shader seeds) is
 * the new content's, not the last one's. Xbox and Chihiro are never mixed:
 * retro_load_game refuses the other machine's content. */
void libretro_chihiro_mode_reset(void)
{
    chihiro_mode_asked = -1;
    chihiro_mode = -1;
    g_free(chihiro_image);
    chihiro_image = NULL;
}

const char *xemu_chihiro_image(void)
{
    if (!chihiro_image) {
        const char *path = g_config.sys.files.dvd_path;
        chihiro_image = g_strdup(path ? path : "");
    }
    return chihiro_image;
}

bool xemu_chihiro_mode(void)
{
    if (chihiro_mode < 0) {
        const char *image = xemu_chihiro_image();
        if (chihiro_mode_asked >= 0) {
            chihiro_mode = chihiro_mode_asked;
        } else if (image && image[0]) {
            chihiro_mode = !xemu_media_is_xbox_disc(image);
        } else {
            chihiro_mode = g_config.sys.default_machine ==
                           CONFIG_SYS_DEFAULT_MACHINE_CHIHIRO;
        }
    }
    return chihiro_mode;
}

/* Debug mode: XEMU_DEBUG_MODE=1 or 0, else perf.debug_mode */
bool xemu_debug_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("XEMU_DEBUG_MODE");
        mode = e && e[0] ? e[0] != '0' : g_config.perf.debug_mode;
    }
    return mode;
}
