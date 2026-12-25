#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audio_pack.h"
#include "settings.h"
#include "sound_graph_store.h"
#include "web_internal.h"

typedef struct {
    char staged[160];
    char canonical[160];
    bool published;
} pack_file_t;

typedef struct {
    char backup_dir[96];
    char (*old_names)[PACK_JOURNAL_FILE_MAX];
    bool *old_moved;
    size_t old_count;
    char (*new_names)[PACK_JOURNAL_FILE_MAX];
    size_t new_count;
    pack_file_t *files;
    size_t file_count;
    char journal[160];
    bool journal_written;
    char old_selection[SG_ID_CAP];
    uint32_t old_selection_rev;
    bool old_selection_valid;
    char new_selection[SG_ID_CAP];
    bool new_selection_valid;
} pack_tx_t;

#define PACK_JOURNAL_MAGIC "AURAPKJ4"
/* v0.38 and older: the same layout with 64-byte old names. */
#define PACK_JOURNAL_MAGIC_V3 "AURAPKJ3"
#define PACK_JOURNAL_V3_NAME 64U
#define PACK_JOURNAL_PREPARED 1U
#define PACK_JOURNAL_COMMITTED 2U
#define PACK_JOURNAL_MAX_NAMES 600U
#define PACK_JOURNAL_PATH WEB_AUDIO_DIR "/.packjournal"
#define PACK_JOURNAL_TMP  PACK_JOURNAL_PATH ".tmp"
/* Track manifest (settings/track_manifest.c). A copy taken before the metadata
 * is rewritten travels in the backup directory under the same name, so both
 * the journal rollback and the orphan scan put it back. */
#define PACK_MANIFEST_NAME "tracks.txt"
#define PACK_MANIFEST_PATH WEB_AUDIO_DIR "/" PACK_MANIFEST_NAME
/* Per-file volumes travel with the backup in the same way. */
#define PACK_VOLUMES_NAME "volumes.txt"
#define PACK_MANIFEST_TMP  WEB_AUDIO_DIR "/.packmanifest.tmp"

typedef struct {
    char magic[8];
    uint32_t phase;
    uint32_t old_count;
    uint32_t new_count;
    char backup_dir[96];
    char old_selection[SG_ID_CAP];
    uint32_t old_selection_rev;
    uint32_t old_selection_valid;
    char new_selection[SG_ID_CAP];
    uint32_t new_selection_valid;
} pack_journal_hdr_t;

bool pack_journal_name_ok(const char *name);
bool pack_backup_cleanup(const char *backup_dir, char (*names)[PACK_JOURNAL_FILE_MAX],
                         size_t count);
