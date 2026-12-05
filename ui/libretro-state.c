/*
 * The core's savestates: the machine's state as QEMU's migration stream
 * (the CPU, every device and all of the guest's RAM, the GPU's pending work
 * flushed into it when the machine stops), written into the frontend's
 * buffer and read back from it, so RetroArch's state files and slots hold
 * the whole state. The same stream xemu's snapshots write, here into
 * memory instead of the HDD image (after parallel-xbox's
 * ui/libretro-state.c, NNshi).
 *
 * The HDD's contents are not in it: a state would otherwise carry every
 * write the game made to the disk (its cache partitions alone are 2.25 GB).
 * The game's cache image (xbox-split's "game" child) gets a qcow2 internal
 * snapshot instead, and the state keeps its name: loading the state takes
 * the cache image back to it, so the cache matches the machine (NNshi).
 * A snapshot costs nearly nothing when made; the image keeps the old
 * version of each cluster changed after it. A state saved while the disk
 * has not been written since the last snapshot names that one again
 * (rewind saves every frame), and only LR_DISK_SNAPSHOTS are kept, those
 * saved or loaded last: a state whose snapshot is gone is not loaded.
 * RetroArch saves a state for Undo Load State right before every load; the
 * snapshot that save made is deleted by the load, so loading one state over
 * and over no longer pushes the others' snapshots out (NNshi). Undo Load
 * State then has no snapshot and is refused. The common image
 * (dashboard, saved games, F:) is not snapshotted.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "qapi/error.h"
#include "qemu/yank.h"
#include "exec/cpu-common.h"
#include "exec/target_page.h"
#include "io/channel-buffer.h"
#include "migration/qemu-file.h"
#include "migration/savevm.h"
#include "migration/migration.h"
#include "migration/global_state.h"
#include "system/runstate.h"
#include "system/system.h"
#include "block/block.h"
#include "block/snapshot.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "libretro-state.h"

/*
 * The state: a header, then the migration stream. Little-endian.
 */
#define LR_STATE_MAGIC   "XEMUSTAT"
#define LR_STATE_VERSION 1

typedef struct LRStateHeader {
    char magic[8];
    uint32_t version;
    uint32_t reserved;
    uint64_t stream_len;
} LRStateHeader;

/* hdr.reserved: LR_STATE_DISK_SNAPSHOT says the stream is followed by
 * the name of the game cache image's snapshot (LR_DISK_NAME_LEN bytes) */
#define LR_STATE_DISK_SNAPSHOT 1u
#define LR_DISK_NAME_LEN 32
#define LR_DISK_PREFIX "lrstate-"
#define LR_DISK_SNAPSHOTS 5

BlockDriverState *xbox_split_game_bs(BlockDriverState *bs);
extern int64_t xemu_hdd_last_write_us; /* hw/ide/core.c */

/* The snapshot the cache image is at: made or loaded last, and the disk's
 * last write then; a state saved with no write since names it again */
static char disk_snap_name[LR_DISK_NAME_LEN];
static int64_t disk_snap_write_us;
static BlockDriverState *disk_snap_bs;

/* retro_run calls since the core started: a state saved with none since
 * and loaded right after was RetroArch's undo save before the load */
static uint64_t lr_frames;

void lr_state_frame(void)
{
    qatomic_inc(&lr_frames);
}

/* The snapshot the last save made, if it made one (a new snapshot is named
 * only by that state), with the frame count and time then */
static char undo_snap_name[LR_DISK_NAME_LEN];
static uint64_t undo_snap_frames;
static int64_t undo_snap_us;
#define LR_UNDO_SAVE_US (2 * G_USEC_PER_SEC)

/* When each snapshot was last saved or loaded, this session; one never used
 * since the core started counts from when it was made */
#define LR_DISK_USED_MAX 32
static struct {
    char name[LR_DISK_NAME_LEN];
    int64_t us;
} disk_used[LR_DISK_USED_MAX];

static void disk_snapshot_used(const char *name)
{
    int at = 0;
    for (int i = 0; i < LR_DISK_USED_MAX; i++) {
        if (!strcmp(disk_used[i].name, name)) {
            at = i;
            break;
        }
        if (disk_used[i].us < disk_used[at].us) {
            at = i;
        }
    }
    pstrcpy(disk_used[at].name, LR_DISK_NAME_LEN, name);
    disk_used[at].us = g_get_real_time();
}

static int64_t disk_snapshot_used_us(const QEMUSnapshotInfo *sn)
{
    for (int i = 0; i < LR_DISK_USED_MAX; i++) {
        if (disk_used[i].name[0] && !strcmp(disk_used[i].name, sn->name)) {
            return disk_used[i].us;
        }
    }
    return sn->date_sec * G_USEC_PER_SEC + sn->date_nsec / 1000;
}

static BlockDriverState *lr_game_disk(void)
{
    DriveInfo *hdd = drive_get(IF_IDE, 0, 0);
    BlockBackend *blk = hdd ? blk_by_legacy_dinfo(hdd) : NULL;
    return blk ? xbox_split_game_bs(blk_bs(blk)) : NULL;
}

static bool disk_snapshot_exists(BlockDriverState *bs, const char *name)
{
    QEMUSnapshotInfo sn;
    GRAPH_RDLOCK_GUARD_MAINLOOP();
    return bdrv_snapshot_find(bs, &sn, name) >= 0;
}

char lr_state_note[160];

/* The core's snapshots of the cache image, oldest first; *n of them */
static QEMUSnapshotInfo *disk_snapshots_list(BlockDriverState *bs, int *n)
{
    QEMUSnapshotInfo *sn = NULL;
    int all;
    {
        GRAPH_RDLOCK_GUARD_MAINLOOP();
        all = bdrv_snapshot_list(bs, &sn);
    }
    int k = 0;
    for (int i = 0; i < all; i++) {
        if (!strncmp(sn[i].name, LR_DISK_PREFIX, strlen(LR_DISK_PREFIX))) {
            sn[k++] = sn[i];
        }
    }
    for (int i = 1; i < k; i++) {
        for (int j = i; j > 0 &&
             (sn[j].date_sec < sn[j - 1].date_sec ||
              (sn[j].date_sec == sn[j - 1].date_sec &&
               sn[j].date_nsec < sn[j - 1].date_nsec)); j--) {
            QEMUSnapshotInfo t = sn[j];
            sn[j] = sn[j - 1];
            sn[j - 1] = t;
        }
    }
    *n = k;
    return sn;
}

static void disk_snapshot_time(const QEMUSnapshotInfo *sn, char *buf,
                               size_t len)
{
    time_t t = sn->date_sec;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, len, "%H:%M:%S", &tm);
}

/* Debugging lost snapshots (NNshi): which of the kept ones a state names,
 * numbered from the oldest, into lr_state_note, and every kept one into the
 * log. what: "saved", "loaded" */
static void disk_snapshots_note(BlockDriverState *bs, const char *name,
                                const char *what, bool made)
{
    int n = 0, at = 0;
    QEMUSnapshotInfo *sn = disk_snapshots_list(bs, &n);
    char when[16] = "?";
    GString *all = g_string_new(NULL);

    for (int i = 0; i < n; i++) {
        char t[16];
        disk_snapshot_time(&sn[i], t, sizeof(t));
        g_string_append_printf(all, " #%d %s (%s)", i + 1, sn[i].name, t);
        if (!strcmp(sn[i].name, name)) {
            at = i + 1;
            memcpy(when, t, sizeof(when));
        }
    }
    if (at) {
        snprintf(lr_state_note, sizeof(lr_state_note),
                 "State %s: game cache snapshot #%d of %d (%s, made %s)",
                 what, at, n, made ? "new" : "existing", when);
    } else {
        snprintf(lr_state_note, sizeof(lr_state_note),
                 "State %s: its game cache snapshot %s is not among the %d "
                 "kept", what, name, n);
    }
    lr_state_log("[xemu] %s; the state names %s; kept, oldest first:%s\n",
                 lr_state_note, name, all->str);
    g_string_free(all, true);
    g_free(sn);
}

/* Of the core's own snapshots, the keep used last stay; keep never
 * deletes this one (the state being saved or loaded) */
static void disk_snapshots_trim(BlockDriverState *bs, int keep,
                                const char *keep_name)
{
    QEMUSnapshotInfo *sn = NULL;
    GRAPH_RDLOCK_GUARD_MAINLOOP();
    int n = bdrv_snapshot_list(bs, &sn);

    for (;;) {
        int count = 0, oldest = -1;
        for (int i = 0; i < n; i++) {
            if (!sn[i].name[0] || strncmp(sn[i].name, LR_DISK_PREFIX,
                                          strlen(LR_DISK_PREFIX))) {
                continue;
            }
            count++;
            if (!strcmp(sn[i].name, keep_name)) {
                continue;
            }
            if (oldest < 0 || disk_snapshot_used_us(&sn[i]) <
                              disk_snapshot_used_us(&sn[oldest])) {
                oldest = i;
            }
        }
        if (count <= keep || oldest < 0) {
            break;
        }
        Error *err = NULL;
        lr_state_log("[xemu] game cache snapshot %s deleted (more than %d "
                     "kept, it was used longest ago)\n", sn[oldest].name,
                     keep);
        if (bdrv_snapshot_delete(bs, NULL, sn[oldest].name, &err) < 0) {
            error_free(err);
            break;
        }
        sn[oldest].name[0] = '\0';
    }
    g_free(sn);
}

/* The name for this state's snapshot of the cache image, made now if the
 * disk was written since the last one; false on failure (errp) */
static bool disk_snapshot_for_state(BlockDriverState *bs, char *name,
                                    Error **errp)
{
    const int64_t last_write = qatomic_read(&xemu_hdd_last_write_us);

    if (bs == disk_snap_bs && disk_snap_name[0] &&
        last_write == disk_snap_write_us &&
        disk_snapshot_exists(bs, disk_snap_name)) {
        memcpy(name, disk_snap_name, LR_DISK_NAME_LEN);
        undo_snap_name[0] = '\0';
        disk_snapshot_used(name);
        disk_snapshots_note(bs, name, "saved", false);
        return true;
    }

    QEMUSnapshotInfo sn = { 0 };
    const int64_t now_us = g_get_real_time();
    snprintf(sn.name, sizeof(sn.name), LR_DISK_PREFIX "%" PRIx64,
             (uint64_t)now_us);
    sn.date_sec = now_us / 1000000;
    sn.date_nsec = (now_us % 1000000) * 1000;
    sn.vm_clock_nsec = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    int ret;
    {
        GRAPH_RDLOCK_GUARD_MAINLOOP();
        ret = bdrv_snapshot_create(bs, &sn);
    }
    if (ret < 0) {
        error_setg_errno(errp, -ret, "the game cache's snapshot failed");
        return false;
    }
    disk_snapshot_used(sn.name);
    /* one more than kept: if this is RetroArch's undo save, the state it
     * loads next may be the one used longest ago */
    disk_snapshots_trim(bs, LR_DISK_SNAPSHOTS + 1, sn.name);

    memset(name, 0, LR_DISK_NAME_LEN);
    pstrcpy(name, LR_DISK_NAME_LEN, sn.name);
    memcpy(undo_snap_name, name, LR_DISK_NAME_LEN);
    undo_snap_frames = qatomic_read(&lr_frames);
    undo_snap_us = g_get_real_time();
    memcpy(disk_snap_name, name, LR_DISK_NAME_LEN);
    disk_snap_write_us = last_write;
    disk_snap_bs = bs;
    disk_snapshots_note(bs, name, "saved", true);
    return true;
}

/* Room for everything but RAM: the devices' sections, about 5.5 MB in
 * parallel-xbox (the GPU 4.3 MB, the APU 1.1 MB), nearly all of it arrays
 * of fixed size */
#define LR_STATE_DEVICES_MAX (8 * 1024 * 1024)

int qemu_savevm_state_libretro(QEMUFile *f, Error **errp);

static int lr_state_ram_bound(RAMBlock *rb, void *opaque)
{
    size_t *sum = opaque;
    uint64_t pages = DIV_ROUND_UP(qemu_ram_get_used_length(rb),
                                  qemu_target_page_size());

    /* each page as its header and its data, at worst; and the block's id
     * where the stream turns to it */
    *sum += pages * (qemu_target_page_size() + 16) + 512;
    return 0;
}

size_t lr_state_size(void)
{
    size_t sum = sizeof(LRStateHeader) + LR_STATE_DEVICES_MAX +
                 LR_DISK_NAME_LEN;

    RCU_READ_LOCK_GUARD();
    foreach_not_ignored_block(lr_state_ram_bound, &sum);
    return sum;
}

bool lr_state_save(void *data, size_t size, Error **errp)
{
    LRStateHeader hdr;
    QIOChannelBuffer *bioc;
    QEMUFile *f;
    RunState saved_state = runstate_get();
    size_t stream_len = 0;
    int ret, ret2;

    lr_state_note[0] = '\0';
    if (size < sizeof(hdr)) {
        error_setg(errp, "no room for the state's header");
        return false;
    }

    global_state_store();
    /* The GPU halts and puts what it drew back in the guest's RAM. With the
     * frontend paused the machine is already stopped, and vm_stop() then
     * tells the devices nothing: nv2a neither wrote its surfaces back nor
     * took the FIFO lock its post_save releases, and releasing a lock nobody
     * held hung its thread, and RetroArch with it (NNshi: saving from the
     * paused quick menu). The devices are told directly; the run state stays
     * PAUSED, which has no transition to SAVE_VM. */
    if (runstate_is_live(saved_state)) {
        vm_stop(RUN_STATE_SAVE_VM);
    } else {
        vm_state_notify(false, RUN_STATE_SAVE_VM);
    }
    bdrv_drain_all_begin();

    bioc = qio_channel_buffer_new(size - sizeof(hdr));
    f = qemu_file_new_output(QIO_CHANNEL(bioc));
    ret = qemu_savevm_state_libretro(f, errp);
    ret2 = qemu_fflush(f);
    if (ret == 0 && ret2 < 0) {
        error_setg_errno(errp, -ret2, "writing the state failed");
        ret = ret2;
    }
    if (ret == 0) {
        stream_len = bioc->usage;
        if (stream_len > size - sizeof(hdr)) {
            error_setg(errp, "the state (%zu bytes) is bigger than the "
                       "frontend's buffer (%zu)", stream_len,
                       size - sizeof(hdr));
            ret = -ENOSPC;
        } else {
            memcpy((uint8_t *)data + sizeof(hdr), bioc->data, stream_len);
        }
    }
    qemu_fclose(f);
    object_unref(OBJECT(bioc));

    /* the game cache's snapshot, with the disk drained: what the machine
     * has written is in it, and nothing it writes next */
    BlockDriverState *game = lr_game_disk();
    char disk_name[LR_DISK_NAME_LEN] = { 0 };
    if (ret == 0 && game) {
        if (stream_len + LR_DISK_NAME_LEN > size - sizeof(hdr)) {
            error_setg(errp, "no room for the game cache's snapshot name");
            ret = -ENOSPC;
        } else if (!disk_snapshot_for_state(game, disk_name, errp)) {
            ret = -EIO;
        }
    }

    bdrv_drain_all_end();
    vm_resume(saved_state);

    if (ret == 0) {
        memcpy(hdr.magic, LR_STATE_MAGIC, sizeof(hdr.magic));
        hdr.version = cpu_to_le32(LR_STATE_VERSION);
        hdr.reserved = cpu_to_le32(game ? LR_STATE_DISK_SNAPSHOT : 0);
        hdr.stream_len = cpu_to_le64(stream_len);
        memcpy(data, &hdr, sizeof(hdr));
        /* the frontend's buffer is as big as the state can get: the rest
         * is zero, not whatever was in it */
        memset((uint8_t *)data + sizeof(hdr) + stream_len, 0,
               size - sizeof(hdr) - stream_len);
        if (game) {
            memcpy((uint8_t *)data + sizeof(hdr) + stream_len, disk_name,
                   LR_DISK_NAME_LEN);
        }
    }
    return ret == 0;
}

/* The snapshot of RetroArch's undo save just before a load (saved with no
 * frame since, moments ago) goes, unless the load takes the machine back to
 * it; whether the load worked or not: a refused load left it, one more than
 * kept, and the next save or load deleted the snapshot used longest ago for
 * it (NNshi saw the number jump after a refused load) */
static void drop_undo_snapshot(BlockDriverState *game, const char *loading)
{
    if (game && undo_snap_name[0] &&
        (!loading || strcmp(undo_snap_name, loading)) &&
        qatomic_read(&lr_frames) == undo_snap_frames &&
        g_get_real_time() - undo_snap_us < LR_UNDO_SAVE_US) {
        Error *err = NULL;
        int dret;
        {
            GRAPH_RDLOCK_GUARD_MAINLOOP();
            dret = bdrv_snapshot_delete(game, NULL, undo_snap_name, &err);
        }
        if (dret < 0) {
            error_free(err);
        } else {
            lr_state_log("[xemu] game cache snapshot %s deleted (made by "
                         "RetroArch's undo save right before this load)\n",
                         undo_snap_name);
            if (!strcmp(disk_snap_name, undo_snap_name)) {
                disk_snap_name[0] = '\0';
            }
        }
    }
    undo_snap_name[0] = '\0';
}

void lr_state_load_refused(void)
{
    drop_undo_snapshot(lr_game_disk(), NULL);
}

static bool state_load(const void *data, size_t size, Error **errp);

bool lr_state_load(const void *data, size_t size, Error **errp)
{
    if (state_load(data, size, errp)) {
        return true;
    }
    drop_undo_snapshot(lr_game_disk(), NULL);
    return false;
}

static bool state_load(const void *data, size_t size, Error **errp)
{
    MigrationIncomingState *mis = migration_incoming_get_current();
    LRStateHeader hdr;
    QIOChannelBuffer *bioc;
    QEMUFile *f;
    bool was_running = runstate_is_running();
    uint64_t len;
    int ret;

    lr_state_note[0] = '\0';
    if (size < sizeof(hdr)) {
        error_setg(errp, "not a state of this core");
        return false;
    }
    memcpy(&hdr, data, sizeof(hdr));
    len = le64_to_cpu(hdr.stream_len);
    if (memcmp(hdr.magic, LR_STATE_MAGIC, sizeof(hdr.magic)) != 0) {
        error_setg(errp, "not a state of this core (states of earlier "
                   "builds were kept in the HDD image)");
        return false;
    }
    if (le32_to_cpu(hdr.version) != LR_STATE_VERSION ||
        len > size - sizeof(hdr)) {
        error_setg(errp, "the state is of another version or cut short");
        return false;
    }

    /* The game cache's snapshot: checked before the machine stops */
    char disk_name[LR_DISK_NAME_LEN] = { 0 };
    BlockDriverState *game = NULL;
    if (le32_to_cpu(hdr.reserved) & LR_STATE_DISK_SNAPSHOT) {
        if (len + LR_DISK_NAME_LEN > size - sizeof(hdr)) {
            error_setg(errp, "the state is cut short");
            return false;
        }
        memcpy(disk_name, (const uint8_t *)data + sizeof(hdr) + len,
               LR_DISK_NAME_LEN);
        disk_name[LR_DISK_NAME_LEN - 1] = '\0';
        game = lr_game_disk();
        if (!game) {
            error_setg(errp, "the state is of a game, and no game cache "
                       "image is attached");
            return false;
        }
        if (!disk_snapshot_exists(game, disk_name)) {
            disk_snapshots_note(game, disk_name, "not loaded", false);
            error_setg(errp, "the game cache's snapshot of this state is "
                       "gone (only the last %d are kept, or the cache was "
                       "deleted)", LR_DISK_SNAPSHOTS);
            return false;
        }
    }

    vm_stop(RUN_STATE_RESTORE_VM);
    bdrv_drain_all_begin();
    if (game) {
        if (bdrv_snapshot_goto(game, disk_name, errp) < 0) {
            bdrv_drain_all_end();
            if (was_running) {
                vm_start();
            }
            return false;
        }
        memcpy(disk_snap_name, disk_name, LR_DISK_NAME_LEN);
        disk_snap_write_us = qatomic_read(&xemu_hdd_last_write_us);
        disk_snap_bs = game;
        disk_snapshot_used(disk_name);
        /* the snapshot of RetroArch's undo save just before this load:
         * saved with no frame since, moments ago */
        drop_undo_snapshot(game, disk_name);
        disk_snapshots_trim(game, LR_DISK_SNAPSHOTS, disk_name);
        disk_snapshots_note(game, disk_name, "loaded", false);
    }
    qemu_system_reset(SHUTDOWN_CAUSE_SNAPSHOT_LOAD);

    bioc = qio_channel_buffer_new(len);
    memcpy(bioc->data, (const uint8_t *)data + sizeof(hdr), len);
    bioc->usage = len;
    f = qemu_file_new_input(QIO_CHANNEL(bioc));
    object_unref(OBJECT(bioc)); /* the file holds the channel now */
    mis->from_src_file = f;
    /* as load_snapshot() has it: migration_incoming_state_destroy()
     * unregisters the migration's yank instance, and asserted when the
     * load had not registered one (the crash on every load, NNshi) */
    if (!yank_register_instance(MIGRATION_YANK_INSTANCE, errp)) {
        mis->from_src_file = NULL;
        qemu_fclose(f);
        bdrv_drain_all_end();
        if (was_running) {
            vm_start();
        }
        return false;
    }
    ret = qemu_loadvm_state(f, errp);
    /* closes f, as load_snapshot() has it */
    migration_incoming_state_destroy();

    bdrv_drain_all_end();
    if (was_running) {
        vm_start();
    }
    return ret == 0;
}
