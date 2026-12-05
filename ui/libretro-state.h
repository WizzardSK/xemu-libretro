/*
 * The core's savestates (libretro-state.c)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef UI_LIBRETRO_STATE_H
#define UI_LIBRETRO_STATE_H

/* The most a state can take for the machine as built */
size_t lr_state_size(void);
/* The emulation thread, under the BQL */
bool lr_state_save(void *data, size_t size, Error **errp);
bool lr_state_load(const void *data, size_t size, Error **errp);
/* A load refused before lr_state_load: drops the snapshot of RetroArch's
 * undo save made just before it */
void lr_state_load_refused(void);
/* What the last save or load did with the game cache's snapshots, for a
 * notification ("" when the state has none); read after either returns */
extern char lr_state_note[160];
/* retro_run, every call: tells RetroArch's undo save before a load from
 * a state the player saved */
void lr_state_frame(void);
/* libretro.c: a line in RetroArch's log */
void lr_state_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

#endif
