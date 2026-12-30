/*
 * Stub/bridge functions for xemu symbols referenced by core code.
 * Provides libretro input bridge and stubs for UI/snapshot functions.
 *
 * Copyright (c) 2025
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>

typedef struct QEMUFile QEMUFile;

#include "hw/qdev-core.h"
#include "qapi/error.h"
#include "monitor/qdev.h"
#include "qobject/qdict.h"
#include "qemu/option.h"
#include "qemu/config-file.h"
#include "qemu/atomic.h"
#include "qemu/thread.h"

#include "xemu-input.h"
#include "xemu-settings.h"
#include "libretro.h"
#include <math.h>

/* ========================================================================= */
/* xemu error/notification stubs                                             */
/* ========================================================================= */

void xemu_queue_error_message(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[xemu-libretro] ERROR: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

void xemu_queue_notification(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[xemu-libretro] NOTIFY: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* The Tovarichtch fork's warning: in the core, a notification like any */
void xemu_queue_notification_warning(const char *msg)
{
    xemu_queue_notification("%s", msg);
}

/* ========================================================================= */
/* Libretro input bridge                                                     */
/* ========================================================================= */

/* Libretro callbacks — set by libretro.c */
extern retro_input_state_t input_state_cb;
void libretro_input_stick(unsigned port, unsigned index, int16_t *x, int16_t *y);

/* Static controller states for 4 Xbox ports */
static ControllerState libretro_controllers[4];
static bool libretro_controllers_inited = false;

ControllerStateList available_controllers =
    QTAILQ_HEAD_INITIALIZER(available_controllers);
ControllerState *bound_controllers[4] = { NULL, NULL, NULL, NULL };
const char *bound_drivers[4] = {
    "usb-xbox-gamepad", "usb-xbox-gamepad",
    "usb-xbox-gamepad", "usb-xbox-gamepad"
};

int *g_keyboard_scancode_map[25] = { NULL };

static void libretro_controllers_ensure_init(void)
{
    if (libretro_controllers_inited) return;
    libretro_controllers_inited = true;

    for (int i = 0; i < 4; i++) {
        memset(&libretro_controllers[i], 0, sizeof(ControllerState));
        libretro_controllers[i].type = INPUT_DEVICE_SDL_GAMEPAD;
        libretro_controllers[i].name = "RetroPad";
        libretro_controllers[i].bound = i;
        libretro_controllers[i].peripheral_types[0] = PERIPHERAL_NONE;
        libretro_controllers[i].peripheral_types[1] = PERIPHERAL_NONE;
        bound_controllers[i] = &libretro_controllers[i];
    }
}

/* The content is the dashboard (no disc): ui/libretro.c sets it at each
 * load. */
bool libretro_input_dashboard;

ControllerState *xemu_input_get_bound(int index)
{
    libretro_controllers_ensure_init();
    if (index < 0 || index >= 4) return NULL;
    /* The pads sit on the Xbox's USB ports 3, 4, 1 and 2 for players 1 to
     * 4, as on the console, where games number them so. xemu-dashboard
     * reads only the first pad it finds, the one on USB port 1, which was
     * player 3: neither of the first two players could control it (NNshi).
     * With the dashboard, the pads take the players in USB port order, so
     * the one it finds is player 1's. */
    if (libretro_input_dashboard) {
        index = (index + 2) % 4;
    }
    return bound_controllers[index];
}

int xemu_input_get_test_mode(void)
{
    return 0;
}

/* One pad, asked of the frontend: on retro_run's thread only */
static void read_pad(int port, ControllerState *state)
{
    state->gp.buttons = 0;
    memset(state->gp.axis, 0, sizeof(state->gp.axis));

    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B))
        state->gp.buttons |= CONTROLLER_BUTTON_A;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A))
        state->gp.buttons |= CONTROLLER_BUTTON_B;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y))
        state->gp.buttons |= CONTROLLER_BUTTON_X;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X))
        state->gp.buttons |= CONTROLLER_BUTTON_Y;

    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L))
        state->gp.buttons |= CONTROLLER_BUTTON_WHITE;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R))
        state->gp.buttons |= CONTROLLER_BUTTON_BLACK;

    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT))
        state->gp.buttons |= CONTROLLER_BUTTON_BACK;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START))
        state->gp.buttons |= CONTROLLER_BUTTON_START;

    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3))
        state->gp.buttons |= CONTROLLER_BUTTON_LSTICK;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3))
        state->gp.buttons |= CONTROLLER_BUTTON_RSTICK;

    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP))
        state->gp.buttons |= CONTROLLER_BUTTON_DPAD_UP;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN))
        state->gp.buttons |= CONTROLLER_BUTTON_DPAD_DOWN;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT))
        state->gp.buttons |= CONTROLLER_BUTTON_DPAD_LEFT;
    if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT))
        state->gp.buttons |= CONTROLLER_BUTTON_DPAD_RIGHT;

    int16_t lt = input_state_cb(port, RETRO_DEVICE_ANALOG,
                                RETRO_DEVICE_INDEX_ANALOG_BUTTON,
                                RETRO_DEVICE_ID_JOYPAD_L2);
    if (lt == 0 && input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2))
        lt = 0x7FFF;
    state->gp.axis[CONTROLLER_AXIS_LTRIG] = lt;

    int16_t rt = input_state_cb(port, RETRO_DEVICE_ANALOG,
                                RETRO_DEVICE_INDEX_ANALOG_BUTTON,
                                RETRO_DEVICE_ID_JOYPAD_R2);
    if (rt == 0 && input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2))
        rt = 0x7FFF;
    state->gp.axis[CONTROLLER_AXIS_RTRIG] = rt;

    int16_t x, y;
    libretro_input_stick(port, RETRO_DEVICE_INDEX_ANALOG_LEFT, &x, &y);
    state->gp.axis[CONTROLLER_AXIS_LSTICK_X] = x;
    state->gp.axis[CONTROLLER_AXIS_LSTICK_Y] = -y;
    libretro_input_stick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, &x, &y);
    state->gp.axis[CONTROLLER_AXIS_RSTICK_X] = x;
    state->gp.axis[CONTROLLER_AXIS_RSTICK_Y] = -y;
}

/* The pads as retro_run last read them, for the emulation thread, on which
 * the guest asks for them. The frontend is not asked from there: with
 * RetroArch's Polling Behavior on Late, its default, the first
 * input_state_cb of a frame polls all of its input, so that poll ran on the
 * emulation thread, at times together with the one in retro_run, and with
 * the lock held that the vCPU needs for every device access. */
static ControllerState pads[4];
static QemuSpin pads_lock;

/* What is read from the pad; the motors in the same struct are the guest's */
static void copy_pad(ControllerState *to, const ControllerState *from)
{
    to->gp.buttons = from->gp.buttons;
    memcpy(to->gp.axis, from->gp.axis, sizeof(to->gp.axis));
}

/* On retro_run's thread, after the frontend's input poll */
void libretro_input_read_pads(void)
{
    static ControllerState now[4];

    if (!input_state_cb) return;

    for (int port = 0; port < 4; port++) {
        read_pad(port, &now[port]);
    }
    qemu_spin_lock(&pads_lock);
    for (int port = 0; port < 4; port++) {
        copy_pad(&pads[port], &now[port]);
    }
    qemu_spin_unlock(&pads_lock);
}

void xemu_input_update_controller(ControllerState *state)
{
    if (!state) return;

    int port = state->bound;
    if (port < 0 || port >= 4) return;

    qemu_spin_lock(&pads_lock);
    copy_pad(state, &pads[port]);
    qemu_spin_unlock(&pads_lock);
}

/* Controls > Analog Dead Zone and Rumble, per player (ui/libretro.c sets
 * them; players 3 and 4 have neither option, and keep no dead zone and their
 * rumble) */
int libretro_deadzone_percent[4] = { 0, 0, 0, 0 };
bool libretro_rumble_enabled[4] = { true, true, true, true };

/* A stick through its player's Analog Dead Zone: a push inside it reads as
 * none and the rest is scaled up to full, as one stick rather than per axis,
 * so diagonals keep their direction. The Xbox pads and the Chihiro's controls
 * read it alike (NNshi: OutRun 2 stops at a drive board error when the left
 * stick is touched during its test). */
void libretro_input_stick(unsigned port, unsigned index, int16_t *x, int16_t *y)
{
    const int raw_x = input_state_cb(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_X);
    const int raw_y = input_state_cb(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_Y);
    const int percent = port < 4 ? libretro_deadzone_percent[port] : 0;
    *x = (int16_t)MAX(raw_x, -32767);
    *y = (int16_t)MAX(raw_y, -32767);
    if (percent <= 0) {
        return;
    }
    const float dead = 32767.0f * percent / 100.0f;
    const float magnitude = sqrtf((float)raw_x * raw_x + (float)raw_y * raw_y);
    if (magnitude <= dead) {
        *x = *y = 0;
        return;
    }
    float scale = (magnitude - dead) / (32767.0f - dead) * 32767.0f / magnitude;
    float fx = raw_x * scale, fy = raw_y * scale;
    /* -32767, not -32768: the Y axes are turned over (-y) for the pad, and
     * -(-32768) does not fit in 16 bits; it came back as -32768, the stick
     * at full the other way. A push past the dead zone that was not straight
     * along an axis is longer than 32767 and reached -32768 up or left, so
     * forward on the left stick read as full backward now and then, with any
     * dead zone (NNshi, JSRF, Baldur's Gate: Dark Alliance) */
    *x = (int16_t)(fx > 32767.0f ? 32767.0f : fx < -32767.0f ? -32767.0f : fx);
    *y = (int16_t)(fy > 32767.0f ? 32767.0f : fy < -32767.0f ? -32767.0f : fy);
}

/* The pad's motors as the guest last set them, on the emulation thread
 * (xid.c); retro_run hands them to RetroArch's rumble interface on its own
 * thread (libretro_input_apply_rumble). Left is the heavy motor, right the
 * light one, as standalone maps them to SDL. */
static uint32_t libretro_rumble[4];

void xemu_input_update_rumble(ControllerState *state)
{
    if (!state || state->bound < 0 || state->bound >= 4) {
        return;
    }
    qatomic_set(&libretro_rumble[state->bound],
                ((uint32_t)state->gp.rumble_l << 16) | state->gp.rumble_r);
}

/* A Chihiro drive board's force feedback (libretro-chihiro.c), for a port
 * with no Xbox pad behind it */
void libretro_input_set_rumble(unsigned port, uint16_t strong, uint16_t weak)
{
    if (port < 4) {
        qatomic_set(&libretro_rumble[port], ((uint32_t)strong << 16) | weak);
    }
}

/* What RetroArch's motors were last set to */
static uint32_t rumble_applied[4];

void libretro_input_apply_rumble(retro_set_rumble_state_t set_rumble_state)
{
    uint32_t *applied = rumble_applied;

    if (!set_rumble_state) {
        return;
    }
    for (unsigned port = 0; port < 4; port++) {
        /* Controls > Rumble off: none from the Xbox pad nor a Chihiro's
         * force feedback */
        const uint32_t want = libretro_rumble_enabled[port] ? qatomic_read(&libretro_rumble[port]) : 0;
        if (want == applied[port]) {
            continue;
        }
        set_rumble_state(port, RETRO_RUMBLE_STRONG, (uint16_t)(want >> 16));
        set_rumble_state(port, RETRO_RUMBLE_WEAK, (uint16_t)want);
        applied[port] = want;
    }
}

/* A game closing: its motors stop, and the next game starts with them off.
 * The values the guest last set stayed, as the machine and this file live on
 * to the next game, which then started rumbling where the last one stopped
 * (NNshi) */
void libretro_input_stop_rumble(retro_set_rumble_state_t set_rumble_state)
{
    for (unsigned port = 0; port < 4; port++) {
        qatomic_set(&libretro_rumble[port], 0);
        if (set_rumble_state) {
            set_rumble_state(port, RETRO_RUMBLE_STRONG, 0);
            set_rumble_state(port, RETRO_RUMBLE_WEAK, 0);
        }
        rumble_applied[port] = 0;
    }
}

void libretro_input_create_xid_devices(void)
{
    static const int port_map[4] = { 3, 4, 1, 2 };

    libretro_controllers_ensure_init();

    /* A Chihiro has no Xbox pads: its USB ports carry the media board's QC
     * and SC devices, and a hub put on one of them aborted the process at
     * the first Chihiro boot (NNshi). Standalone's xemu_input_bind skips
     * them the same way; the cabinet's controls go through JVS. */
    if (xemu_chihiro_mode()) {
        return;
    }

    for (int i = 0; i < 4; i++) {
        char *tmp;

        QDict *usbhub_qdict = qdict_new();
        qdict_put_str(usbhub_qdict, "driver", "usb-hub");
        tmp = g_strdup_printf("1.%d", port_map[i]);
        qdict_put_str(usbhub_qdict, "port", tmp);
        qdict_put_int(usbhub_qdict, "ports", 3);
        QemuOpts *usbhub_opts = qemu_opts_from_qdict(
            qemu_find_opts("device"), usbhub_qdict, &error_abort);
        DeviceState *usbhub_dev = qdev_device_add(usbhub_opts, &error_abort);
        g_free(tmp);

        QDict *qdict = qdict_new();
        qdict_put_str(qdict, "driver", "usb-xbox-gamepad");

        tmp = g_strdup_printf("libretro_gamepad_%d", i);
        qdict_put_str(qdict, "id", tmp);
        g_free(tmp);

        qdict_put_int(qdict, "index", i);
        tmp = g_strdup_printf("1.%d.1", port_map[i]);
        qdict_put_str(qdict, "port", tmp);
        g_free(tmp);

        QemuOpts *opts = qemu_opts_from_qdict(
            qemu_find_opts("device"), qdict, &error_abort);
        DeviceState *dev = qdev_device_add(opts, &error_abort);

        qobject_unref(usbhub_qdict);
        object_unref(OBJECT(usbhub_dev));
        qobject_unref(qdict);
        if (dev) object_unref(OBJECT(dev));

        libretro_controllers[i].device = usbhub_dev;
    }

}

void xemu_input_init(void) {}
void xemu_input_process_sdl_events(const SDL_Event *event) { (void)event; }
void xemu_input_update_controllers(void) {}
void xemu_input_update_sdl_kbd_controller_state(ControllerState *state) { (void)state; }
void xemu_input_update_sdl_controller_state(ControllerState *state) { (void)state; }
void xemu_input_bind(int index, ControllerState *state, int save)
{
    (void)index; (void)state; (void)save;
}
bool xemu_input_bind_xmu(int player_index, int peripheral_port_index,
                         const char *filename, bool is_rebind)
{
    (void)player_index; (void)peripheral_port_index;
    (void)filename; (void)is_rebind;
    return false;
}
void xemu_input_rebind_xmu(int port) { (void)port; }
void xemu_input_unbind_xmu(int player_index, int peripheral_port_index)
{
    (void)player_index; (void)peripheral_port_index;
}
int xemu_input_get_controller_default_bind_port(ControllerState *state, int start)
{
    (void)state; (void)start;
    return -1;
}
void xemu_save_peripheral_settings(int player_index, int peripheral_index,
                                   int peripheral_type,
                                   const char *peripheral_parameter)
{
    (void)player_index; (void)peripheral_index;
    (void)peripheral_type; (void)peripheral_parameter;
}
void xemu_input_set_test_mode(int enabled) { (void)enabled; }
void xemu_input_reset_input_mapping(ControllerState *state) { (void)state; }

/* ========================================================================= */
/* xemu snapshot stubs                                                       */
/* ========================================================================= */

void xemu_snapshots_mark_dirty(void)
{
}

bool xemu_snapshots_offset_extra_data(QEMUFile *f)
{
    (void)f;
    return true;
}

void xemu_snapshots_save_extra_data(QEMUFile *f)
{
    (void)f;
}
